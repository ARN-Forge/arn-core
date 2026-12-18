/**
 * @file chat_model.hpp
 * @brief Provider-neutral conversation types and the stateless IChatModel interface.
 *
 * A conversation is a sequence of ChatMessage values owned by the caller (for
 * example AgentSession). An IChatModel receives the whole conversation in each
 * ChatRequest and returns one assistant message; it keeps no history.
 *
 * @code
 * std::vector<arn::core::ChatMessage> conversation{
 *     arn::core::ChatMessage::system_message("You are concise."),
 *     arn::core::ChatMessage::user_message("What is 2 + 2?")};
 * arn::core::ChatRequest request{.model = "qwen2.5:3b", .messages = conversation};
 * auto response = model.chat(request, {.on_text = print_delta}, stop.get_token());
 * if (response) conversation.push_back(std::move(response->message));
 * @endcode
 */

#pragma once

#include "arn/core/error.hpp"
#include "arn/core/provider/generation_settings.hpp"
#include "arn/core/tool/tool.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace arn::core {

/// Callback receiving streaming incremental text tokens as they arrive from the model.
using TextStreamCallback = std::function<void(std::string_view text_delta)>;
/// Callback receiving status updates, retry notifications, and tool execution notices.
using ProgressCallback = std::function<void(std::string_view progress_message)>;

/**
 * @brief Grouping of streaming event callbacks.
 */
struct StreamCallbacks {
    /// Incremental token delivery callback.
    TextStreamCallback on_text;
    /// Status and progress notification callback.
    ProgressCallback on_progress;
};

/**
 * @brief A tool invocation requested by the model.
 */
struct ToolCall {
    /// Provider-assigned call ID; the matching tool result repeats it. May be
    /// empty for providers that do not assign IDs (results then pair by order).
    std::string id;
    /// Name of the requested tool in ToolRegistry.
    std::string name;
    /// Structured argument payload provided by the model.
    nlohmann::json arguments;
    /// Non-empty when the model's arguments could not be used (invalid JSON or
    /// not a JSON object). Such a call is never executed: AgentSession returns
    /// a structured `invalid_tool_arguments` error to the model instead.
    /// Providers that predate this field leave it empty.
    std::string argument_error;
    /// The arguments exactly as the model produced them (the OpenAI-style
    /// `function.arguments` string), so malformed arguments can be shown back
    /// to the model unchanged. Empty when the provider has no raw form.
    std::string raw_arguments;
};

/// Who produced a message.
enum class Role : std::uint8_t { system, user, assistant, tool };

/**
 * @brief Opaque data a provider needs to replay its own assistant message.
 *
 * Only set when genuinely required. Example: Gemini returns `parts` that may
 * carry signatures which must be sent back unchanged in later requests. Other
 * providers ignore data whose `provider` is not their own and rebuild the
 * message from the neutral fields instead.
 */
struct ProviderData {
    std::string provider;
    nlohmann::json data;
};

/**
 * @brief One provider-neutral conversation entry.
 *
 * | Role | Fields used |
 * |---|---|
 * | system | `text` |
 * | user | `text` |
 * | assistant | `text` (may be empty), `tool_calls` (in order), `provider_data` |
 * | tool | `tool_call_id`, `tool_name`, `tool_result` |
 *
 * Text only for now. Images or audio would be added later as an additional
 * list of content parts next to `text`, without changing these fields.
 */
struct ChatMessage {
    Role role{Role::user};
    std::string text;
    std::vector<ToolCall> tool_calls;
    std::string tool_call_id;
    std::string tool_name;
    nlohmann::json tool_result;
    std::optional<ProviderData> provider_data;

    [[nodiscard]] static ChatMessage system_message(std::string text) {
        return ChatMessage{.role = Role::system, .text = std::move(text)};
    }
    [[nodiscard]] static ChatMessage user_message(std::string text) {
        return ChatMessage{.role = Role::user, .text = std::move(text)};
    }
    [[nodiscard]] static ChatMessage assistant_message(std::string text, std::vector<ToolCall> calls = {}) {
        return ChatMessage{.role = Role::assistant, .text = std::move(text), .tool_calls = std::move(calls)};
    }
    [[nodiscard]] static ChatMessage tool_message(std::string call_id, std::string name, nlohmann::json result) {
        return ChatMessage{.role = Role::tool,
                           .tool_call_id = std::move(call_id),
                           .tool_name = std::move(name),
                           .tool_result = std::move(result)};
    }
};

/// Token counts reported by the provider. Unset when the provider did not report them.
struct Usage {
    std::optional<std::uint64_t> input_tokens;
    std::optional<std::uint64_t> output_tokens;
    std::optional<std::uint64_t> total_tokens;
};

/// Why the model stopped, normalized across providers.
enum class FinishReason : std::uint8_t {
    unknown,        ///< Not reported.
    stop,           ///< Natural end of the answer.
    length,         ///< The max_tokens limit was reached; the answer is truncated.
    tool_calls,     ///< The model is waiting for tool results.
    content_filter, ///< Stopped by the provider's safety filter.
    other,          ///< Reported, but not one of the above.
};

/**
 * @brief Everything one model call needs. Views only: nothing is copied or
 *        stored, so the referenced data must stay alive during chat().
 */
struct ChatRequest {
    /// Model identifier, such as "deepseek-chat" or "qwen2.5:3b".
    std::string_view model;
    /// The conversation (or the window of it chosen by ContextBuilder), oldest
    /// first. System messages are allowed; see also `system_instruction`.
    std::span<const ChatMessage> messages;
    /// Tools the model may call (may be empty).
    std::span<const ToolDefinition> tools;
    /// Sampling settings for this request; unset uses the provider's defaults.
    std::optional<GenerationSettings> generation;
    /// API key for this request; empty for credential-free endpoints. Never
    /// stored, logged or included in errors.
    std::string_view api_key;
    /// System instruction sent before `messages` (empty: none). Lets a caller
    /// send a window of its history (a span) together with an instruction that
    /// is not stored in it. System messages inside `messages` are still honored.
    std::string_view system_instruction;
};

/// One model answer.
struct ChatResponse {
    /// The assistant message to append to the conversation.
    ChatMessage message;
    Usage usage;
    FinishReason finish_reason{FinishReason::unknown};
};

/**
 * @brief A stateless model endpoint: one complete request in, one assistant
 *        message out. Implementations keep no conversation history.
 *
 * Cancellation through `stop` ends the call with ErrorCode::canceled; a
 * cancelled request is never retried. Text is streamed through
 * `callbacks.on_text` as it arrives (non-streaming endpoints call it once).
 *
 * One call per instance at a time: concurrent calls on the same instance are
 * not supported (create one instance per concurrent caller).
 */
class IChatModel {
public:
    virtual ~IChatModel() = default;

    [[nodiscard]] virtual Result<ChatResponse> chat(const ChatRequest& request,
                                                    const StreamCallbacks& callbacks = {},
                                                    std::stop_token stop = {}) = 0;
};

} // namespace arn::core
