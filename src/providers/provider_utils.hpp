#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <nlohmann/json.hpp>
#include "arn/core/provider/generation_settings.hpp"
#include "arn/core/provider/model_provider.hpp"
#include "arn/core/tool/tool_registry.hpp"

namespace arn::core::detail {

constexpr int max_tool_rounds = 12;
constexpr std::size_t max_history_entries = 40;

std::string error_message(const nlohmann::json& body);

ApiResult parse_error(int status, const std::string& provider, const std::string& response_body);

void trim_history(nlohmann::json& history, std::size_t keep_from);

// History trimming that keeps the conversation well-formed. Both functions:
//  * never remove a leading "system" message (OpenAI form only),
//  * treat an assistant/model message that requests tools together with its
//    tool results as one indivisible unit,
//  * drop incomplete tool-call units (calls without all of their results) and
//    orphan tool results, which providers reject (left behind, for example,
//    when a prompt stops at max_tool_rounds or is cancelled mid-turn),
//  * remove whole oldest turns (a turn starts at a user prompt) until at most
//    max_entries remain; when even the newest turn is too large, its oldest
//    units after the prompt are removed, and if the prompt plus one complete
//    unit still does not fit, that turn is removed as well.
// The result size is <= max_entries, except that a system message is kept even
// when max_entries is 0. Returns the number of removed entries.
std::size_t trim_openai_history(nlohmann::json& messages, std::size_t max_entries);
std::size_t trim_gemini_history(nlohmann::json& contents, std::size_t max_entries);
// The same rules for a provider-neutral history (AgentSession, legacy adapter).
std::size_t trim_messages(std::vector<ChatMessage>& messages, std::size_t max_entries);

// A contiguous run of history entries that must be kept or removed together:
// a user prompt, an assistant message, or an assistant tool-call message with
// all of its tool results.
struct HistoryUnit {
    std::size_t begin{0};
    std::size_t end{0};
    bool prompt{false};   // a user prompt; a turn starts here
    bool complete{true};  // false: unanswered tool calls or an orphan tool result
};

// Splits messages[from..] into units (used by trimming and context selection).
std::vector<HistoryUnit> message_units(std::span<const ChatMessage> messages, std::size_t from);

std::string lower_ascii(std::string value);

// ---- Provider-neutral conversion (Stage 3) ------------------------------------------

// Usage and finish reason collected while a response streams in.
struct ResponseMeta {
    Usage usage;
    FinishReason finish_reason{FinishReason::unknown};
};

FinishReason openai_finish_reason(std::string_view reason);
FinishReason gemini_finish_reason(std::string_view reason);
// Update `meta` from one OpenAI-style (`usage`, `finish_reason`) or Gemini
// (`usageMetadata`, `finishReason`) response object. Absent fields stay unset.
void read_openai_meta(const nlohmann::json& packet, ResponseMeta& meta);
void read_gemini_meta(const nlohmann::json& packet, ResponseMeta& meta);

// [{name, description, parameters}, ...] (the ToolRegistry::definitions_json format).
nlohmann::json tool_definitions_json(std::span<const ToolDefinition> tools);

// OpenAI chat `messages`. Without a system role, system text is prepended to
// the first user message. Assistant tool calls replay raw_arguments when set.
nlohmann::json openai_messages(std::span<const ChatMessage> messages, bool system_role_supported);
// The same with a leading system instruction (ChatRequest::system_instruction).
nlohmann::json openai_messages(std::string_view system_instruction, std::span<const ChatMessage> messages,
                               bool system_role_supported);

// Gemini `contents`. System messages are joined into `system_instruction`;
// consecutive tool results become one user turn of functionResponse parts;
// an assistant message carrying Gemini ProviderData replays its raw parts.
nlohmann::json gemini_contents(std::span<const ChatMessage> messages, std::string& system_instruction);

// Tool calls accumulated from an OpenAI-style stream (DeepSeek, OpenAI-compatible).
// Entries without a function name are skipped; arguments are parsed with
// parse_tool_arguments() (malformed ones set argument_error, never {}), and the
// original text is kept in raw_arguments.
std::vector<ToolCall> tool_calls_from_openai(const nlohmann::json& calls);

// ---- Errors (Stage 2) ---------------------------------------------------------
// Every provider failure is built here, so classification, size bounds and
// credential redaction are the same for all providers.

// Replaces every occurrence of `secret` (an API key) with "[redacted]".
std::string redact_secret(std::string text, std::string_view secret);

// Longest provider-supplied detail kept in an Error message (bytes).
inline constexpr std::size_t max_error_detail_bytes = 1024;

// Error with `message` redacted and bounded, and `provider` recorded.
Error provider_failure(ErrorCode code, std::string message, std::string_view provider,
                       std::string_view secret = {});

// Classified HTTP failure: code and retryability from classify_http_status(),
// message "<provider> returned HTTP <status>: <detail>" (redacted, bounded).
Error http_failure(int status, std::string_view body, std::string_view provider,
                   std::string_view secret,
                   std::optional<std::chrono::milliseconds> retry_after = std::nullopt);

// The "Request cancelled." error.
Error canceled_error(std::string_view provider = {});

// Old-style result structs filled from one Error (ok = false, message,
// cancelled, error), so the string fields and the Error never disagree.
ModelTurn turn_failure(Error error);
ApiResult api_failure(Error error);

// Non-empty explanation when `endpoint` is an https:// URL but this build has
// no TLS support (ARN_CORE_WITH_TLS=OFF); empty otherwise. Providers refuse such
// endpoints instead of falling back to plain HTTP.
std::string https_unavailable_error(std::string_view endpoint);

// Serializes `payload` with `history` stored under `key` without deep-copying
// the history: it is moved into the payload for dump() and moved back
// afterwards, also when dump() throws. `payload` should hold a placeholder (or
// nothing) under `key`. The output is identical to dumping a payload that
// contains a copy of the history (object keys are always sorted).
std::string dump_with_history(nlohmann::json payload, const std::string& key,
                              nlohmann::json& history);

// Result of interpreting model-generated tool-call arguments.
struct ToolArguments {
    nlohmann::json value = nlohmann::json::object(); // valid only when error is empty
    std::string error;                               // empty on success
};

// Parses an OpenAI-style `function.arguments` string. An empty or whitespace
// string means "no arguments" and yields {} (common for zero-parameter tools).
// Invalid JSON, or JSON that is not an object, yields an error instead of a
// silently substituted {}.
ToolArguments parse_tool_arguments(std::string_view raw);

// Validates a Gemini `functionCall.args` value: absent or null means {}, an
// object is used as-is, anything else is an error.
ToolArguments gemini_tool_arguments(const nlohmann::json& function_call);

// Gemini payload & streaming helpers
nlohmann::json serialize_gemini_tools(const ToolRegistry& tools);

// `generation` is serialized as `generationConfig` (maxOutputTokens,
// temperature) only when at least one field is set.
nlohmann::json build_gemini_payload(const std::string& system_instruction,
                                    const nlohmann::json& contents,
                                    const ToolRegistry& tools,
                                    const GenerationSettings& generation = {});
// The same from a tool-definition span; `contents` is moved into the payload.
nlohmann::json serialize_gemini_tools(std::span<const ToolDefinition> tools);
nlohmann::json build_gemini_payload(const std::string& system_instruction,
                                    nlohmann::json contents,
                                    std::span<const ToolDefinition> tools,
                                    const GenerationSettings& generation);

void parse_gemini_stream_chunk(std::string_view event,
                               std::string& text_accumulator,
                               nlohmann::json& model_response_parts,
                               nlohmann::json& function_calls,
                               const TextStreamCallback& on_text,
                               ResponseMeta* meta = nullptr);

// DeepSeek payload & streaming helpers
nlohmann::json serialize_deepseek_tools(const ToolRegistry& tools);

// DeepSeek's historical default (max_tokens = 2048) is kept as the default
// argument and as DeepSeekProvider's default settings.
inline const GenerationSettings deepseek_default_generation{.max_tokens = 2048, .temperature = {}};

nlohmann::json build_deepseek_payload(const std::string& model,
                                      const nlohmann::json& messages,
                                      const ToolRegistry& tools,
                                      const GenerationSettings& generation = deepseek_default_generation);
nlohmann::json build_deepseek_payload(const std::string& model,
                                      nlohmann::json messages,
                                      std::span<const ToolDefinition> tools,
                                      const GenerationSettings& generation);

void parse_deepseek_stream_chunk(std::string_view event,
                                 std::string& text_accumulator,
                                 nlohmann::json& tool_calls,
                                 const TextStreamCallback& on_text,
                                 ResponseMeta* meta = nullptr);

// OpenRouter payload & streaming helpers
struct OpenRouterModelEntry {
    std::string id;
    std::string name;
    std::string description;
    ModelCapabilities capabilities;
};

std::string join_api_path(std::string_view prefix, std::string_view path);

std::vector<OpenRouterModelEntry> parse_openrouter_model_catalog(std::string_view body);

nlohmann::json serialize_openrouter_tools(const ToolRegistry& tools);

// `stream` selects `"stream": true|false`; `generation` adds `max_tokens` and
// `temperature` only when set.
nlohmann::json build_openrouter_payload(const std::string& model,
                                        const nlohmann::json& messages,
                                        const ToolRegistry& tools,
                                        bool supports_tools = true,
                                        const GenerationSettings& generation = {},
                                        bool stream = true);
nlohmann::json build_openrouter_payload(const std::string& model,
                                        nlohmann::json messages,
                                        std::span<const ToolDefinition> tools,
                                        bool supports_tools,
                                        const GenerationSettings& generation,
                                        bool stream);

void parse_openrouter_stream_chunk(std::string_view event,
                                   std::string& text_accumulator,
                                   nlohmann::json& tool_calls,
                                   const TextStreamCallback& on_text,
                                   std::string* stream_error = nullptr,
                                   ResponseMeta* meta = nullptr);

} // namespace arn::core::detail
