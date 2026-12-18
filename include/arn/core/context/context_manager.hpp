/**
 * @file context_manager.hpp
 * @brief Request context selection (ContextManager) and request assembly (ContextBuilder).
 *
 * Stored history and request context are different things:
 * - the stored history is everything the caller keeps (AgentSession's
 *   conversation, a saved Conversation); it is never modified here;
 * - the request context is the part of it sent to the model in one request:
 *   the system instruction, the tool definitions, and the newest whole turns
 *   that fit a token budget.
 *
 * Selection rules:
 * - the system instruction and the tool definitions are always sent;
 * - the selected messages are a suffix of the history that starts at a turn
 *   boundary (a user prompt, or the start of the history): turns are never
 *   split, and older turns are dropped before newer ones;
 * - a tool call is only sent together with all of its results, and a tool
 *   result never without its call (the history must be well-formed, see
 *   validate_history(); nothing is invented or repaired);
 * - when even the newest turn does not fit, selection fails with
 *   ErrorCode::context_overflow instead of sending a truncated turn.
 *
 * Token counts are ESTIMATES (see token_estimator.hpp).
 *
 * @code
 * arn::core::ContextBuilder builder({.max_context_tokens = 32768, .reserved_output_tokens = 2048});
 * auto built = builder.build({.model = "qwen2.5:7b", .system_instruction = "Be concise.",
 *                             .history = conversation, .tools = definitions});
 * if (!built) return built.error();          // e.g. ErrorCode::context_overflow
 * auto response = model.chat(built->request); // views into `conversation`
 * @endcode
 */

#pragma once

#include "arn/core/context/token_estimator.hpp"
#include "arn/core/error.hpp"
#include "arn/core/model/chat_model.hpp"
#include "arn/core/provider/generation_settings.hpp"
#include "arn/core/tool/tool.hpp"

#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

namespace arn::core {

/**
 * @brief Token budget for one request.
 *
 * The input budget is
 * `window - window * safety_margin_percent / 100 - reserved output`, where
 * `window` is max_context_tokens (or the model's reported context window) and
 * the reserved output is the larger of reserved_output_tokens and the request's
 * GenerationSettings::max_tokens. Without a window there is no token limit and
 * the whole (well-formed) history is selected.
 */
struct ContextConfig {
    /// Context window in tokens (input + output). Unset: use the model's
    /// reported window when known, otherwise no token limit.
    std::optional<std::size_t> max_context_tokens;
    /// Tokens kept free for the answer.
    std::size_t reserved_output_tokens{1024};
    /// Share of the window kept free to absorb estimation error (0–90).
    unsigned safety_margin_percent{10};
    /// Token estimator; null selects a shared HeuristicTokenEstimator.
    std::shared_ptr<const ITokenEstimator> estimator;
};

/// ErrorCode::invalid_argument when `config` cannot work: margin above 90 %,
/// a zero window, or a window that leaves no room after margin and reserve.
[[nodiscard]] Result<void> validate_context_config(const ContextConfig& config);

/**
 * @brief Checks that `history` can be sent as a conversation: no system
 *        messages (the system instruction is passed separately), every
 *        assistant tool call is followed by all of its results, and there is no
 *        tool result without a matching call.
 * @return ErrorCode::invalid_argument describing the first problem (by index;
 *         message content is never included).
 */
[[nodiscard]] Result<void> validate_history(std::span<const ChatMessage> history);

/// Everything a request is built from. Views only: the referenced data must
/// stay alive while a ContextSelection's indices or a BuiltRequest are used.
struct ContextInput {
    std::string_view model;
    std::string_view system_instruction;
    /// The stored conversation, oldest first, without system messages.
    std::span<const ChatMessage> history;
    std::span<const ToolDefinition> tools;
    std::optional<GenerationSettings> generation;
    std::string_view api_key;
    /// The model's context window when known (ModelCapabilities::context_window);
    /// used only when ContextConfig::max_context_tokens is unset.
    std::optional<std::size_t> model_context_window;
};

/// The part of the history chosen for one request.
struct ContextSelection {
    /// Index of the first selected message; history[first_message..] is sent.
    std::size_t first_message{0};
    /// Number of selected messages (history.size() - first_message).
    std::size_t message_count{0};
    /// Estimated input tokens: system instruction + tools + selected messages.
    std::size_t estimated_input_tokens{0};
    /// The input budget used; unset when there was no token limit.
    std::optional<std::size_t> input_budget;
};

/**
 * @brief Chooses which messages of a history go into a request.
 *
 * Stateless apart from its configuration; const member functions may be
 * called concurrently. Never modifies the history.
 */
class ContextManager {
public:
    explicit ContextManager(ContextConfig config = {});

    /**
     * @brief Selects the newest whole turns of `input.history` that fit.
     * @return The selection, or
     *  - ErrorCode::invalid_argument for an invalid configuration or a
     *    malformed history (see validate_history()),
     *  - ErrorCode::context_overflow when the system instruction, tools and the
     *    newest turn do not fit the budget (the message gives the estimate and
     *    the budget, never content).
     */
    [[nodiscard]] Result<ContextSelection> select(const ContextInput& input) const;

    /// Input budget for `input` (after margin and output reserve); unset when
    /// there is no window. Fails like select() for a configuration that leaves
    /// no room.
    [[nodiscard]] Result<std::optional<std::size_t>> input_budget(const ContextInput& input) const;

    [[nodiscard]] const ContextConfig& config() const noexcept { return config_; }
    [[nodiscard]] const ITokenEstimator& estimator() const noexcept { return *estimator_; }

private:
    ContextConfig config_;
    std::shared_ptr<const ITokenEstimator> estimator_;
};

/// A ready ChatRequest plus how it was selected.
struct BuiltRequest {
    /// Views into the ContextInput's data (and its history); valid while that
    /// data is alive and unchanged.
    ChatRequest request;
    ContextSelection selection;
};

/**
 * @brief Builds a provider-neutral ChatRequest from a stored history.
 *
 * The request carries the model, the system instruction (as
 * ChatRequest::system_instruction), the tool definitions, the generation
 * settings, the API key and a span over the selected messages. Messages are
 * not copied: tool-call IDs, raw arguments and ProviderData (Gemini raw parts
 * and thought signatures) reach the provider exactly as stored.
 */
class ContextBuilder {
public:
    explicit ContextBuilder(ContextConfig config = {});
    explicit ContextBuilder(ContextManager manager);

    /// Selects the context (see ContextManager::select()) and builds the request.
    [[nodiscard]] Result<BuiltRequest> build(const ContextInput& input) const;

    [[nodiscard]] const ContextManager& manager() const noexcept { return manager_; }

private:
    ContextManager manager_;
};

} // namespace arn::core
