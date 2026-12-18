#include "arn/core/provider/chat_model_provider.hpp"
#include "provider_utils.hpp"

#include <utility>

namespace arn::core {

ChatModelProvider::ChatModelProvider(GenerationSettings defaults) : generation_(defaults) {}
ChatModelProvider::~ChatModelProvider() = default;
ChatModelProvider::ChatModelProvider(ChatModelProvider&&) noexcept = default;
ChatModelProvider& ChatModelProvider::operator=(ChatModelProvider&&) noexcept = default;

bool ChatModelProvider::set_generation_settings(const GenerationSettings& settings, std::string* error) {
    auto problem = validate_generation_settings(settings);
    if (!problem.empty()) {
        if (error)
            *error = std::move(problem);
        return false;
    }
    generation_ = settings;
    return true;
}

Result<ChatResponse> ChatModelProvider::chat_with_cancel_flag(const ChatRequest& request,
                                                              const StreamCallbacks& callbacks,
                                                              const std::atomic_bool* cancel) {
    const std::string provider(name());
    if (cancel && cancel->load())
        return fail(detail::canceled_error(provider));
    // A missing key is refused before anything is sent, for every provider.
    if (request.api_key.empty() && requires_api_key())
        return fail(detail::provider_failure(ErrorCode::authentication,
                                             provider + " requires an API key; none is set.", provider));
    const GenerationSettings& generation = request.generation ? *request.generation : generation_;
    if (const auto problem = validate_generation_settings(generation); !problem.empty())
        return fail(detail::provider_failure(ErrorCode::invalid_argument,
                                             "Invalid generation settings: " + problem + ".", provider));
    return complete(request, generation, callbacks, cancel);
}

Result<ChatResponse> ChatModelProvider::chat(const ChatRequest& request, const StreamCallbacks& callbacks,
                                             std::stop_token stop) {
    // httplib observes the flag; cancel_active_request() also wakes a read that
    // waits on a silent connection. Runs at once if stop was already requested.
    std::atomic_bool cancel{false};
    std::stop_callback on_stop(stop, [this, &cancel] {
        cancel.store(true);
        cancel_active_request();
    });
    return chat_with_cancel_flag(request, callbacks, &cancel);
}

// ---- Older stateful API ----------------------------------------------------------

namespace {

ModelTurn to_turn(Result<ChatResponse>& response, std::vector<ChatMessage>& history) {
    if (!response)
        return detail::turn_failure(std::move(response.error()));
    ModelTurn turn;
    turn.ok = true;
    turn.text = response->message.text;
    turn.tool_calls = response->message.tool_calls;
    history.push_back(std::move(response->message));
    return turn;
}

} // namespace

ModelTurn ChatModelProvider::legacy_request(const std::string& api_key, const std::string& model,
                                            const ToolRegistry& tools, const StreamCallbacks& callbacks,
                                            const std::atomic_bool* cancel) {
    const auto definitions = tools.definitions();
    const ChatRequest request{.model = model,
                              .messages = legacy_history_,
                              .tools = definitions,
                              .generation = std::nullopt,
                              .api_key = api_key};
    auto response = chat_with_cancel_flag(request, callbacks, cancel);
    return to_turn(response, legacy_history_);
}

ModelTurn ChatModelProvider::start_turn(const std::string& api_key, const std::string& model,
                                        const std::string& system_instruction,
                                        const std::string& user_prompt, const ToolRegistry& tools,
                                        const StreamCallbacks& callbacks,
                                        const std::atomic_bool* cancel_requested) {
    const std::string provider(name());
    // Refusals before any history change, as before: a refused turn leaves no trace.
    if (cancel_requested && cancel_requested->load())
        return detail::turn_failure(detail::canceled_error(provider));
    if (api_key.empty() && requires_api_key())
        return detail::turn_failure(detail::provider_failure(
            ErrorCode::authentication, provider + " requires an API key; none is set.", provider));

    if (!system_instruction.empty()) {
        if (legacy_history_.empty())
            legacy_history_.push_back(ChatMessage::system_message(system_instruction));
        else if (legacy_history_.front().role == Role::system)
            legacy_history_.front().text = system_instruction; // the latest instruction applies
    }
    legacy_history_.push_back(ChatMessage::user_message(user_prompt));
    return legacy_request(api_key, model, tools, callbacks, cancel_requested);
}

ModelTurn ChatModelProvider::continue_turn(const std::string& api_key, const std::string& model,
                                           const std::string& /*system_instruction*/,
                                           const std::vector<ToolResponse>& tool_responses,
                                           const ToolRegistry& tools, const StreamCallbacks& callbacks,
                                           const std::atomic_bool* cancel_requested) {
    const std::string provider(name());
    if (cancel_requested && cancel_requested->load())
        return detail::turn_failure(detail::canceled_error(provider));
    if (api_key.empty() && requires_api_key())
        return detail::turn_failure(detail::provider_failure(
            ErrorCode::authentication, provider + " requires an API key; none is set.", provider));
    for (const auto& response : tool_responses)
        legacy_history_.push_back(ChatMessage::tool_message(response.call_id, response.name, response.result));
    return legacy_request(api_key, model, tools, callbacks, cancel_requested);
}

void ChatModelProvider::trim_history(std::size_t max_entries) {
    // Keeps tool calls and their results together; see detail::trim_messages.
    detail::trim_messages(legacy_history_, max_entries);
}

void ChatModelProvider::reset_session() {
    legacy_history_.clear();
}

std::size_t ChatModelProvider::session_entries() const noexcept {
    return legacy_history_.size();
}

} // namespace arn::core
