/**
 * @file agent_session.hpp
 * @brief High-level orchestration engine for multi-turn AI agent sessions.
 */

#pragma once

#include <atomic>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "arn/core/confirmation/confirmation_request.hpp"
#include "arn/core/context/context_manager.hpp"
#include "arn/core/error.hpp"
#include "arn/core/model/chat_model.hpp"
#include "arn/core/persistence/conversation_store.hpp"
#include "arn/core/provider/generation_settings.hpp"

#include <optional>
#include "arn/core/provider/model_provider.hpp"
#include "arn/core/tool/tool_permissions.hpp"
#include "arn/core/tool/tool_registry.hpp"

namespace arn::core {

/**
 * @brief Configuration parameters for an AgentSession.
 */
struct AgentConfig {
    /// System prompt or instructions guiding model behavior across turns.
    std::string system_instruction;
    /// Maximum consecutive rounds of tool calls allowed within a single user prompt turn (default 12).
    int max_tool_rounds{12};
    /// Retention limit of the stored history: before each prompt, whole oldest
    /// turns are removed until at most this many messages remain (default 40).
    /// Independent of `context`, which decides what one request contains.
    std::size_t max_history_entries{40};
    /// Sampling settings sent with every request; unset uses the provider's defaults.
    /// Applies to built-in providers (ChatModelProvider); older custom providers ignore it.
    std::optional<GenerationSettings> generation;
    /// Token budget for each request (built-in providers). Each request sends
    /// the system instruction, the tools and the newest whole turns that fit;
    /// when even the current turn does not fit, the prompt fails with
    /// ErrorCode::context_overflow. With max_context_tokens unset, the model's
    /// reported context window is used when known, otherwise there is no
    /// token limit. See context_manager.hpp.
    ContextConfig context;
    /// Which tool calls may run, need confirmation, or are refused (Stage 5).
    /// Unset: ToolPolicy::compatible() — declared tools follow the default
    /// categories (read allowed, everything else confirmed), undeclared tools
    /// run as before Stage 5. Set a ToolPolicy (default-constructed: undeclared
    /// tools denied) for the conservative behavior. See tool_permissions.hpp.
    std::optional<ToolPolicy> tool_policy;
};

/**
 * @brief Central coordinator for multi-turn conversational agents with tool calling.
 *
 * `AgentSession` manages the orchestration loop between a consuming application,
 * an `IModelProvider`, a `ToolRegistry`, and an optional confirmation handler.
 *
 * Lifetimes & Ownership:
 * - Movable, non-copyable.
 * - Thread-safe across method calls. Settings getters and setters use a short
 *   internal lock and do not wait for an in-flight prompt; settings changed during
 *   a prompt apply to the next prompt.
 * - Calls that change the conversation or touch the provider's catalog
 *   (`prompt()`, `reset_session()`, `import_conversation()`,
 *   `model_capabilities()`, `set_provider()`, `configure_provider()`) are
 *   serialized and wait for an in-flight prompt.
 * - `history()`, `session_entries()` and `export_conversation()` do not wait
 *   (Stage 5): they return the session-owned conversation as of the last
 *   completed prompt, also while a prompt waits for a model, a tool or a
 *   confirmation. (With an older stateful provider, `session_entries()` still
 *   waits.) After `set_provider()`/`configure_provider()` returns, the
 *   previous provider is no longer in use. Do not call these from inside a
 *   callback of the same prompt (stream, tool or confirmation callback).
 * - `cancel_active_request()` may be called concurrently from another thread to abort an ongoing prompt.
 * - `system_instruction()`, `confirmation_handler()` and `config()` return
 *   references to internal state: do not use them concurrently with the
 *   corresponding setters.
 */
class AgentSession {
public:
    /**
     * @brief Constructs an AgentSession with given configuration.
     * @param config Initial session configuration settings.
     */
    explicit AgentSession(AgentConfig config = {});
    ~AgentSession();

    AgentSession(const AgentSession&) = delete;
    AgentSession& operator=(const AgentSession&) = delete;
    AgentSession(AgentSession&&) noexcept;
    AgentSession& operator=(AgentSession&&) noexcept;

    /**
     * @brief Sets or updates the active system instruction.
     * @param instruction The system prompt string.
     */
    void set_system_instruction(std::string instruction);

    /// Returns the currently configured system instruction.
    [[nodiscard]] const std::string& system_instruction() const noexcept;

    /**
     * @brief Attaches a shared tool registry for tool discovery and execution.
     * @param tools Shared pointer to the immutable tool registry.
     */
    void set_tools(std::shared_ptr<const ToolRegistry> tools);

    /// Returns a non-owning pointer to the attached tool registry, or nullptr if none set.
    [[nodiscard]] const ToolRegistry* tools() const noexcept;

    /**
     * @brief Sets the callback for requesting human-in-the-loop approval before executing sensitive tools.
     * @param confirm_handler Confirmation callback callable.
     */
    void set_confirmation_handler(ConfirmationFn confirm_handler);

    /// Returns the active confirmation callback function.
    [[nodiscard]] const ConfirmationFn& confirmation_handler() const noexcept;

    /**
     * @brief Configures a provider instance, verifies credentials by listing models, and selects the preferred model.
     * @param provider Shared pointer to the provider instance.
     * @param api_key API key / secret token.
     * @param cancel Optional cancellation flag.
     * @return ApiResult indicating model discovery outcome.
     */
    [[nodiscard]] ApiResult configure_provider(std::shared_ptr<IModelProvider> provider,
                                               std::string api_key,
                                               const std::atomic_bool* cancel = nullptr);

    /**
     * @brief Instantiates and configures a built-in provider by type, discovers models, and selects the preferred model.
     * @param type Built-in provider type (e.g. ProviderType::gemini).
     * @param api_key API key / secret token.
     * @param cancel Optional cancellation flag.
     * @return ApiResult indicating model discovery outcome.
     */
    [[nodiscard]] ApiResult configure_provider(ProviderType type,
                                               const std::string& api_key,
                                               const std::atomic_bool* cancel = nullptr);

    /**
     * @brief Sets an externally managed provider pointer and API key directly without model auto-discovery.
     * @note Caller is responsible for calling @c select_model() after this method.
     * @param provider Non-owning pointer to provider (must outlive session usage).
     * @param api_key API key.
     */
    void set_provider(IModelProvider* provider, std::string api_key);

    /// Returns the list of model IDs discovered during the last provider configuration.
    [[nodiscard]] std::vector<std::string> available_models() const;

    /// Returns the provider's recommended default model ID.
    [[nodiscard]] std::string preferred_model() const;

    /**
     * @brief Sets the active model identifier to use for subsequent prompts.
     * @param model Model identifier (e.g. "gemini-2.0-flash", "deepseek-chat").
     */
    void select_model(std::string model);

    /// Returns the currently active model identifier.
    [[nodiscard]] std::string active_model() const;

    /// Returns the feature capabilities of the currently active model.
    [[nodiscard]] ModelCapabilities model_capabilities() const;

    /**
     * @brief Sends a user prompt to the model and executes the multi-turn tool calling loop.
     * @param text The user prompt message text.
     * @param callbacks Callbacks for streaming tokens and progress updates.
     * @param cancel Optional pointer to atomic cancellation flag.
     * @return ApiResult with the final assistant response text or error details.
     */
    [[nodiscard]] ApiResult prompt(std::string_view text,
                                   const StreamCallbacks& callbacks = {},
                                   const std::atomic_bool* cancel = nullptr);

    /// Overload of prompt() receiving only a text streaming callback.
    [[nodiscard]] ApiResult prompt(std::string_view text,
                                   const TextStreamCallback& on_text) {
        return prompt(text, StreamCallbacks{.on_text = on_text}, nullptr);
    }

    /// Overload of prompt() receiving only a cancellation flag.
    [[nodiscard]] ApiResult prompt(std::string_view text,
                                   const std::atomic_bool* cancel) {
        return prompt(text, StreamCallbacks{}, cancel);
    }

    /// Overload of prompt() receiving text streaming callback, cancellation flag, and progress callback.
    [[nodiscard]] ApiResult prompt(std::string_view text,
                                   const TextStreamCallback& on_text,
                                   const std::atomic_bool* cancel,
                                   const ProgressCallback& on_progress) {
        return prompt(text, StreamCallbacks{.on_text = on_text, .on_progress = on_progress}, cancel);
    }

    /**
     * @brief Runs one prompt and returns the answer or a classified Error.
     *
     * The recommended API. Equivalent to prompt(), plus:
     * - Cancellation through `stop`: requesting a stop ends the prompt promptly
     *   with ErrorCode::canceled on every platform, also while the server is
     *   silent (it calls cancel_active_request()), during a retry delay or a
     *   tool call. A cancelled request is never retried.
     * - Tools receive `stop` as ToolContext::stop_token.
     * - Exceptions thrown by tools end the prompt with ErrorCode::tool_execution;
     *   exceptions from providers or callbacks become ErrorCode::internal. API keys
     *   are removed from these messages. prompt() still lets them propagate.
     *
     * @code
     * std::stop_source stop;   // stop.request_stop() from any thread cancels
     * auto answer = session.send("Hello", {.on_text = print}, stop.get_token());
     * if (!answer && answer.error().code == arn::core::ErrorCode::canceled) { ... }
     * @endcode
     */
    [[nodiscard]] Result<std::string> send(std::string_view text,
                                           const StreamCallbacks& callbacks = {},
                                           std::stop_token stop = {});

    /**
     * @brief Aborts the currently executing prompt or HTTP request.
     *
     * Thread-safe. Can be called from any thread (e.g. UI or signal handler).
     */
    void cancel_active_request();

    /// Clears the conversation history (the session's own history and, for
    /// older stateful providers, the provider's).
    void reset_session();

    /**
     * @brief Number of conversation messages in the history (system instruction
     *        not counted) as of the last completed prompt. For older stateful
     *        providers, the provider's count (waits for an in-flight prompt).
     */
    [[nodiscard]] std::size_t session_entries() const noexcept;

    /**
     * @brief A copy of the session-owned conversation (oldest first), without the
     *        system instruction. Empty for older stateful providers, which keep
     *        their own history. Does not wait for an in-flight prompt: the
     *        conversation as of the last completed prompt is returned.
     */
    [[nodiscard]] std::vector<ChatMessage> history() const;

    /**
     * @brief A copy of the conversation for storage: `id`, the current system
     *        instruction, the history, and metadata (title, created_at and custom
     *        data kept from the last import; `model` is the active model).
     *        Never contains the API key. Does not wait for an in-flight prompt;
     *        exports the conversation as of the last completed prompt.
     * @return ErrorCode::invalid_configuration for older stateful providers,
     *         which keep their own history.
     */
    [[nodiscard]] Result<Conversation> export_conversation(std::string id) const;

    /**
     * @brief Replaces the system instruction and history with `conversation`.
     *
     * The conversation is validated first (validate_history()); on any error
     * the session is left exactly as it was. Nothing is sent and no tool runs:
     * the next prompt continues the conversation. Waits for an in-flight prompt.
     * @return ErrorCode::invalid_argument (malformed conversation) or
     *         ErrorCode::invalid_configuration (older stateful provider).
     */
    [[nodiscard]] Result<void> import_conversation(Conversation conversation);

    /// export_conversation(id) and store.save(). The store is called without
    /// any session lock held, so prompts and getters are not blocked by disk I/O.
    [[nodiscard]] Result<void> save_conversation(IConversationStore& store, std::string id) const;

    /// store.load(id) (without any session lock held) and import_conversation().
    /// On failure (not_found, invalid_data, io_error, ...) the session is unchanged.
    [[nodiscard]] Result<void> restore_conversation(IConversationStore& store, std::string_view id);

    /**
     * @brief Tool policy for following prompts (see AgentConfig::tool_policy).
     *        A prompt in progress keeps the policy it started with.
     */
    void set_tool_policy(std::optional<ToolPolicy> policy);

    /**
     * @brief Sampling settings for following requests (built-in providers).
     * @param settings Unset to use the provider's defaults again.
     * @return ErrorCode::invalid_argument (settings unchanged) when invalid.
     */
    [[nodiscard]] Result<void> set_generation_settings(std::optional<GenerationSettings> settings);

    /// Returns the ProviderType of the active provider, or ProviderType::none if none configured.
    [[nodiscard]] ProviderType active_provider() const noexcept;

    /// Returns a non-owning pointer to the underlying IModelProvider instance.
    [[nodiscard]] IModelProvider* provider() const noexcept;

    /// Returns the session configuration parameters.
    [[nodiscard]] const AgentConfig& config() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace arn::core
