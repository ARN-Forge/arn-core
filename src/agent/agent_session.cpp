#include "arn/core/agent/agent_session.hpp"
#include "arn/core/provider/chat_model_provider.hpp"
#include "arn/core/tool/tool_executor.hpp"
#include "providers/provider_utils.hpp"

#include <mutex>
#include <optional>
#include <stop_token>
#include <utility>

namespace arn::core {

namespace {

ApiResult session_failure(Error error) {
    ApiResult result;
    result.ok = false;
    result.message = error.message;
    result.cancelled = error.code == ErrorCode::canceled;
    result.error = std::move(error);
    return result;
}

ApiResult session_failure(ErrorCode code, std::string message) {
    return session_failure(make_error(code, std::move(message)));
}

// A failed turn as a session result. Custom providers may not set
// ModelTurn::error; their failure is then classified from the old fields.
ApiResult turn_failed(ModelTurn& turn) {
    if (turn.error)
        return session_failure(std::move(*turn.error));
    return session_failure(turn.cancelled ? ErrorCode::canceled : ErrorCode::provider_error,
                           std::move(turn.error_message));
}

// Removes the key from text that may echo request data (exception messages).
std::string redact(std::string text, std::string_view secret) {
    if (secret.empty())
        return text;
    for (std::size_t pos = 0; (pos = text.find(secret, pos)) != std::string::npos; pos += 10)
        text.replace(pos, secret.size(), "[redacted]");
    return text;
}

} // namespace

// Locking model
// -------------
// `mutex` guards the session's own fields and is only held for short reads and
// writes, never across a network call or a user callback.
// `turn_mutex` serializes turns and guards an older provider's history and the
// provider's model catalog. prompt() holds it for the whole turn;
// reset_session(), import_conversation(), model_capabilities(), set_provider()
// and configure_provider() take it too, so they wait for an in-flight turn, and
// a provider is never swapped while a turn is still using it.
// `history_mutex` guards the session-owned history's structure and its
// committed length. Only the turn thread (holding turn_mutex) or a writer
// holding turn_mutex modifies the history, always under history_mutex; the
// turn thread reads it without the lock. history(), session_entries() and
// export_conversation() read the committed part under history_mutex only, so
// they do not wait for model requests, tool calls or confirmations.
// Lock order: turn_mutex, then mutex, then history_mutex. No user callback runs
// while mutex or history_mutex is held.
// cancel_active_request() takes neither lock while a turn is active.
struct AgentSession::Impl {
    AgentConfig config;
    std::shared_ptr<const ToolRegistry> tools;
    ConfirmationFn confirm_handler;
    std::shared_ptr<IModelProvider> owned_provider;
    IModelProvider* provider{nullptr};
    std::string api_key;
    std::string active_model;
    std::vector<std::string> available_models;
    mutable std::mutex mutex;
    mutable std::mutex turn_mutex;
    std::atomic<IModelProvider*> active_provider_{nullptr};
    // Session-owned conversation, used with stateless providers (ChatModelProvider).
    // Conversation messages only: the system instruction is sent separately
    // (ChatRequest::system_instruction), and each request sends the window of
    // this history chosen by ContextBuilder. See the locking model above.
    std::vector<ChatMessage> history;
    // history[0, committed) is the conversation as of the last completed turn;
    // an in-flight turn appends after it. Guarded by history_mutex.
    std::size_t committed{0};
    mutable std::mutex history_mutex;
    // Metadata of the last imported conversation, kept for the next export.
    // Guarded by history_mutex.
    ConversationMetadata conversation_metadata;

    // Appends to the session-owned history (turn thread only).
    void append(ChatMessage message) {
        std::lock_guard lock(history_mutex);
        history.push_back(std::move(message));
    }

    explicit Impl(AgentConfig cfg) : config(std::move(cfg)) {}

    ApiResult configure_provider(std::shared_ptr<IModelProvider> prov,
                                 std::string key,
                                 const std::atomic_bool* cancel) {
        std::lock_guard turn(turn_mutex);
        ApiResult result = session_failure(ErrorCode::invalid_argument, "Provider cannot be null.");
        std::vector<std::string> models;
        std::string preferred;
        // The model-list request runs without the state lock, so getters and
        // setters stay responsive. It does hold turn_mutex: the provider may be
        // the one already in use, and list_models() updates its catalog.
        if (prov) {
            result = prov->list_models(key, cancel);
            if (result.ok) {
                models = result.models;
                preferred = prov->preferred_model(models);
            }
        }
        std::lock_guard lock(mutex);
        owned_provider = std::move(prov);
        provider = owned_provider.get();
        api_key = std::move(key);
        available_models = std::move(models);
        active_model = std::move(preferred);
        return result;
    }

    void set_provider(IModelProvider* prov, std::string key) {
        std::lock_guard turn(turn_mutex);
        std::lock_guard lock(mutex);
        owned_provider.reset();
        provider = prov;
        api_key = std::move(key);
    }

    // Provider pointer for operations that already hold turn_mutex (the
    // provider cannot be swapped then).
    IModelProvider* current_provider() const {
        std::lock_guard lock(mutex);
        return provider;
    }

    // The key of the current configuration, for redacting exception messages.
    std::string current_key() const {
        std::lock_guard lock(mutex);
        return api_key;
    }

    // One turn. `cancel` is the flag providers and httplib observe; `tool_stop`
    // is handed to tools through ToolContext::stop_token. When
    // `capture_tool_exceptions` is true (send()), an exception from a tool ends
    // the turn with ErrorCode::tool_execution; otherwise it propagates as before.
    ApiResult prompt(std::string_view text,
                     const StreamCallbacks& callbacks,
                     const std::atomic_bool* cancel,
                     std::stop_token tool_stop = {},
                     bool capture_tool_exceptions = false) {
        std::lock_guard turn_lock(turn_mutex);

        // Snapshot the settings for this turn; later changes apply to the next turn.
        IModelProvider* turn_provider = nullptr;
        std::string key;
        std::string model;
        AgentConfig turn_config;
        std::shared_ptr<const ToolRegistry> turn_tools;
        ConfirmationFn turn_confirm;
        {
            std::lock_guard lock(mutex);
            turn_provider = provider;
            key = api_key;
            model = active_model;
            turn_config = config;
            turn_tools = tools;
            turn_confirm = confirm_handler;
        }

        if (!turn_provider)
            return session_failure(ErrorCode::invalid_configuration, "Select a provider first.");
        // Only providers configured for credential-free use may run without a key.
        if (key.empty() && turn_provider->requires_api_key())
            return session_failure(ErrorCode::authentication, "No API key is set.");
        if (model.empty())
            return session_failure(ErrorCode::invalid_configuration, "No model is selected.");
        if (cancel && cancel->load())
            return session_failure(ErrorCode::canceled, "Request cancelled.");

        // Publish before any provider work so a concurrent cancel_active_request()
        // never has to wait for this turn.
        active_provider_.store(turn_provider, std::memory_order_release);
        struct ActiveGuard {
            std::atomic<IModelProvider*>& target;
            ~ActiveGuard() { target.store(nullptr, std::memory_order_release); }
        } guard{active_provider_};

        static const ToolRegistry empty_registry;
        const ToolRegistry& registry = turn_tools ? *turn_tools : empty_registry;
        const ToolPolicy tool_policy = turn_config.tool_policy ? std::move(*turn_config.tool_policy)
                                                               : ToolPolicy::compatible();

        // Stateless providers: the session owns the history and sends it whole.
        // Older providers: they keep their own history, as before.
        ChatModelProvider* chat = turn_provider->chat_model_provider();
        std::span<const ToolDefinition> definitions;
        std::optional<std::size_t> model_window;
        std::optional<GenerationSettings> generation = turn_config.generation;
        if (chat) {
            // Retention of the stored history (entry count, whole turns).
            {
                std::lock_guard lock(history_mutex);
                detail::trim_messages(history, turn_config.max_history_entries);
                committed = history.size();
            }
            definitions = registry.definition_list(); // no copy; the registry outlives the turn
            if (!turn_config.context.max_context_tokens)
                model_window = turn_provider->model_capabilities(model).context_window;
            // The provider's defaults are what will be used; make them explicit
            // so the output reserve accounts for their max_tokens.
            if (!generation)
                generation = chat->generation_settings();
        } else {
            turn_provider->trim_history(turn_config.max_history_entries);
        }

        // A failed or cancelled prompt leaves the session history exactly as it
        // was before the prompt (no dangling user message or tool call).
        struct Rollback {
            Impl* owner;
            std::size_t size;
            bool committed{false};
            ~Rollback() {
                if (!owner)
                    return;
                std::lock_guard lock(owner->history_mutex);
                if (!committed)
                    owner->history.erase(owner->history.begin() + static_cast<std::ptrdiff_t>(size),
                                         owner->history.end());
                owner->committed = owner->history.size();
            }
        } rollback{chat ? this : nullptr, history.size()};

        // One stateless request: the system instruction, the tools and the
        // newest whole turns of the history that fit the token budget.
        const ContextBuilder context_builder(turn_config.context);
        const auto ask_model = [&]() -> ModelTurn {
            auto built = context_builder.build(ContextInput{.model = model,
                                                            .system_instruction = turn_config.system_instruction,
                                                            .history = history,
                                                            .tools = definitions,
                                                            .generation = generation,
                                                            .api_key = key,
                                                            .model_context_window = model_window});
            if (!built)
                return detail::turn_failure(std::move(built.error()));
            auto response = chat->chat_with_cancel_flag(built->request, callbacks, cancel);
            if (!response)
                return detail::turn_failure(std::move(response.error()));
            ModelTurn result;
            result.ok = true;
            result.text = response->message.text;
            result.tool_calls = response->message.tool_calls;
            append(std::move(response->message));
            return result;
        };

        ModelTurn turn;
        if (chat) {
            append(ChatMessage::user_message(std::string(text)));
            turn = ask_model();
        } else {
            turn = turn_provider->start_turn(
                key, model, turn_config.system_instruction,
                std::string(text), registry, callbacks, cancel);
        }

        if (cancel && cancel->load(std::memory_order_relaxed))
            return session_failure(ErrorCode::canceled, "Request cancelled.");
        if (!turn.ok)
            return turn_failed(turn);

        int round = 0;
        while (!turn.tool_calls.empty()) {
            if (++round > turn_config.max_tool_rounds) {
                return session_failure(ErrorCode::resource_exhausted, "Stopped after too many tool calls.");
            }

            std::vector<ToolResponse> responses;
            responses.reserve(turn.tool_calls.size());

            // Every call goes through the shared pipeline: arguments, lookup,
            // schema, policy, confirmation, cancellation, execution. A call is
            // executed at most once; nothing is retried.
            const ToolExecutionOptions tool_options{.policy = &tool_policy,
                                                    .confirm = turn_confirm,
                                                    .stop = tool_stop,
                                                    .cancel = cancel,
                                                    .on_progress = callbacks.on_progress,
                                                    .capture_exceptions = capture_tool_exceptions};
            for (const auto& call : turn.tool_calls) {
                auto outcome = execute_tool_call(registry, call, tool_options);
                switch (outcome.status) {
                case ToolCallStatus::canceled:
                    return session_failure(ErrorCode::canceled, "Request cancelled.");
                case ToolCallStatus::exception: {
                    // Ends the prompt (send() only; prompt() lets exceptions propagate).
                    Error error = std::move(*outcome.error);
                    error.message = redact(std::move(error.message), key);
                    return session_failure(std::move(error));
                }
                default:
                    break;
                }
                // Everything else (including denials and invalid arguments) is
                // reported to the model for this call id; it may recover.
                responses.push_back(ToolResponse{
                    .call_id = call.id,
                    .name = call.name,
                    .result = std::move(outcome.result)
                });
            }

            if (cancel && cancel->load())
                return session_failure(ErrorCode::canceled, "Request cancelled.");

            if (chat) {
                for (auto& response : responses)
                    append(ChatMessage::tool_message(std::move(response.call_id),
                                                     std::move(response.name),
                                                     std::move(response.result)));
                turn = ask_model();
            } else {
                turn = turn_provider->continue_turn(
                    key, model, turn_config.system_instruction,
                    responses, registry, callbacks, cancel);
            }

            if (cancel && cancel->load(std::memory_order_relaxed))
                return session_failure(ErrorCode::canceled, "Request cancelled.");
            if (!turn.ok)
                return turn_failed(turn);
        }

        rollback.committed = true;
        return {true, std::move(turn.text)};
    }
};

AgentSession::AgentSession(AgentConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}

AgentSession::~AgentSession() = default;

AgentSession::AgentSession(AgentSession&&) noexcept = default;
AgentSession& AgentSession::operator=(AgentSession&&) noexcept = default;

void AgentSession::set_system_instruction(std::string instruction) {
    std::lock_guard lock(impl_->mutex);
    impl_->config.system_instruction = std::move(instruction);
}

const std::string& AgentSession::system_instruction() const noexcept {
    return impl_->config.system_instruction;
}

void AgentSession::set_tools(std::shared_ptr<const ToolRegistry> tools) {
    std::lock_guard lock(impl_->mutex);
    impl_->tools = std::move(tools);
}

const ToolRegistry* AgentSession::tools() const noexcept {
    std::lock_guard lock(impl_->mutex);
    return impl_->tools.get();
}

void AgentSession::set_confirmation_handler(ConfirmationFn confirm_handler) {
    std::lock_guard lock(impl_->mutex);
    impl_->confirm_handler = std::move(confirm_handler);
}

const ConfirmationFn& AgentSession::confirmation_handler() const noexcept {
    return impl_->confirm_handler;
}

ApiResult AgentSession::configure_provider(std::shared_ptr<IModelProvider> provider,
                                           std::string api_key,
                                           const std::atomic_bool* cancel) {
    return impl_->configure_provider(std::move(provider), std::move(api_key), cancel);
}

ApiResult AgentSession::configure_provider(ProviderType type,
                                           const std::string& api_key,
                                           const std::atomic_bool* cancel) {
    auto prov = create_provider(type);
    if (!prov)
        return {false, "Select a provider first."};
    return configure_provider(std::move(prov), api_key, cancel);
}

void AgentSession::set_provider(IModelProvider* provider, std::string api_key) {
    impl_->set_provider(provider, std::move(api_key));
}

std::vector<std::string> AgentSession::available_models() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->available_models;
}

std::string AgentSession::preferred_model() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->provider ? impl_->provider->preferred_model(impl_->available_models) : std::string{};
}

void AgentSession::select_model(std::string model) {
    std::lock_guard lock(impl_->mutex);
    impl_->active_model = std::move(model);
}

std::string AgentSession::active_model() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->active_model;
}

ModelCapabilities AgentSession::model_capabilities() const {
    // Reads the provider's catalog, which configure_provider() rewrites.
    std::lock_guard turn(impl_->turn_mutex);
    std::lock_guard lock(impl_->mutex);
    return impl_->provider ? impl_->provider->model_capabilities(impl_->active_model) : ModelCapabilities{};
}

ApiResult AgentSession::prompt(std::string_view text,
                               const StreamCallbacks& callbacks,
                               const std::atomic_bool* cancel) {
    return impl_->prompt(text, callbacks, cancel);
}

Result<std::string> AgentSession::send(std::string_view text,
                                       const StreamCallbacks& callbacks,
                                       std::stop_token stop) {
    // httplib observes this flag (Request::interrupt). A stop request sets it
    // and calls cancel_active_request(), which also wakes a read blocked on a
    // silent connection: the flag alone cannot do that on Linux or macOS.
    // The callback runs at once if stop was already requested.
    std::atomic_bool cancel{false};
    std::stop_callback on_stop(stop, [this, &cancel] {
        cancel.store(true);
        cancel_active_request();
    });
    try {
        auto result = impl_->prompt(text, callbacks, &cancel, stop, /*capture_tool_exceptions=*/true);
        if (result.ok)
            return std::move(result.message);
        if (result.error)
            return fail(std::move(*result.error));
        return fail(ErrorCode::internal, std::move(result.message));
    } catch (const std::exception& exception) {
        // A provider or a callback threw. Never let a key escape through the text.
        return fail(ErrorCode::internal,
                    "Unexpected failure: " + redact(exception.what(), impl_->current_key()));
    } catch (...) {
        return fail(ErrorCode::internal, "Unexpected failure.");
    }
}

void AgentSession::cancel_active_request() {
    auto* active = impl_->active_provider_.load(std::memory_order_acquire);
    if (active) {
        active->cancel_active_request();
    } else {
        // No turn is running; the state lock is only ever held briefly.
        std::lock_guard lock(impl_->mutex);
        if (impl_->provider)
            impl_->provider->cancel_active_request();
    }
}

void AgentSession::reset_session() {
    std::lock_guard turn(impl_->turn_mutex);
    {
        std::lock_guard lock(impl_->history_mutex);
        impl_->history.clear();
        impl_->committed = 0;
        impl_->conversation_metadata = {};
    }
    if (auto* provider = impl_->current_provider())
        provider->reset_session();
}

std::size_t AgentSession::session_entries() const noexcept {
    auto* provider = impl_->current_provider();
    if (provider && !provider->chat_model_provider()) {
        // An older provider keeps its own history; it changes during a turn.
        std::lock_guard turn(impl_->turn_mutex);
        provider = impl_->current_provider();
        if (provider && !provider->chat_model_provider())
            return provider->session_entries();
    }
    std::lock_guard lock(impl_->history_mutex);
    return impl_->committed;
}

std::vector<ChatMessage> AgentSession::history() const {
    std::lock_guard lock(impl_->history_mutex);
    return {impl_->history.begin(), impl_->history.begin() + static_cast<std::ptrdiff_t>(impl_->committed)};
}

namespace {

Error legacy_history_error() {
    return make_error(ErrorCode::invalid_configuration,
                      "The active provider keeps its own conversation history, which cannot be exported or "
                      "imported; use a built-in (ChatModelProvider) provider.");
}

} // namespace

Result<Conversation> AgentSession::export_conversation(std::string id) const {
    // Copies only, under the short locks; it does not wait for an in-flight
    // prompt and exports the conversation as of the last completed turn.
    std::lock_guard lock(impl_->mutex);
    if (impl_->provider && !impl_->provider->chat_model_provider())
        return fail(legacy_history_error());
    std::lock_guard history_lock(impl_->history_mutex);
    Conversation conversation{
        .id = std::move(id),
        .system_instruction = impl_->config.system_instruction,
        .messages = {impl_->history.begin(), impl_->history.begin() + static_cast<std::ptrdiff_t>(impl_->committed)},
        .metadata = impl_->conversation_metadata};
    if (!impl_->active_model.empty())
        conversation.metadata.model = impl_->active_model;
    return conversation;
}

Result<void> AgentSession::import_conversation(Conversation conversation) {
    // Everything is validated before anything is replaced.
    if (auto valid = validate_history(conversation.messages); !valid)
        return valid;
    if (!conversation.metadata.custom.is_object() && !conversation.metadata.custom.is_null())
        return fail(ErrorCode::invalid_argument, "ConversationMetadata::custom must be a JSON object.");
    std::lock_guard turn(impl_->turn_mutex);
    std::lock_guard lock(impl_->mutex);
    if (impl_->provider && !impl_->provider->chat_model_provider())
        return fail(legacy_history_error());
    // Non-throwing moves only from here on: the session changes completely or not at all.
    std::lock_guard history_lock(impl_->history_mutex);
    impl_->history.swap(conversation.messages);
    impl_->committed = impl_->history.size();
    impl_->config.system_instruction.swap(conversation.system_instruction);
    impl_->conversation_metadata = std::move(conversation.metadata);
    return {};
}

Result<void> AgentSession::save_conversation(IConversationStore& store, std::string id) const {
    if (auto valid = validate_conversation_id(id); !valid)
        return valid;
    auto conversation = export_conversation(std::move(id));
    if (!conversation)
        return fail(std::move(conversation.error()));
    return store.save(*conversation); // no session lock held during I/O
}

Result<void> AgentSession::restore_conversation(IConversationStore& store, std::string_view id) {
    auto conversation = store.load(id); // no session lock held during I/O
    if (!conversation)
        return fail(std::move(conversation.error()));
    return import_conversation(std::move(*conversation));
}

void AgentSession::set_tool_policy(std::optional<ToolPolicy> policy) {
    std::lock_guard lock(impl_->mutex);
    impl_->config.tool_policy = std::move(policy);
}

Result<void> AgentSession::set_generation_settings(std::optional<GenerationSettings> settings) {
    if (settings) {
        if (auto problem = validate_generation_settings(*settings); !problem.empty())
            return fail(ErrorCode::invalid_argument, "Invalid generation settings: " + problem + ".");
    }
    std::lock_guard lock(impl_->mutex);
    impl_->config.generation = settings;
    return {};
}

ProviderType AgentSession::active_provider() const noexcept {
    std::lock_guard lock(impl_->mutex);
    return impl_->provider ? impl_->provider->type() : ProviderType::none;
}

IModelProvider* AgentSession::provider() const noexcept {
    std::lock_guard lock(impl_->mutex);
    return impl_->provider;
}

const AgentConfig& AgentSession::config() const noexcept {
    return impl_->config;
}

} // namespace arn::core
