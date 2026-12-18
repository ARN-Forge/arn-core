# Messages and the Stateless Chat Model

The conversation is owned by your code, or by `AgentSession`. The model layer only translates.

1. **`ChatMessage`** is the provider-neutral conversation entry.
2. **`IChatModel`** receives the complete conversation in each `ChatRequest` and returns one assistant message. It stores nothing.
3. **Each built-in provider** translates neutral messages into its wire format (OpenAI-compatible, DeepSeek, Gemini) and the answer back.

Header: `arn/core/model/chat_model.hpp`. It is included by `model_provider.hpp` and `agent_session.hpp`.

---

## 1. Message model

```cpp
enum class Role : std::uint8_t { system, user, assistant, tool };

struct ToolCall {            // one tool invocation requested by the model
    std::string id;           // provider call id; the matching result repeats it
    std::string name;
    nlohmann::json arguments; // parsed JSON object
    std::string argument_error; // set when the arguments are unusable (never executed)
    std::string raw_arguments;  // the model's original text, replayed unchanged
};

struct ChatMessage {
    Role role;
    std::string text;                          // system / user / assistant text
    std::vector<ToolCall> tool_calls;          // assistant: in order
    std::string tool_call_id, tool_name;       // tool: which call this answers
    nlohmann::json tool_result;                // tool: the tool's output
    std::optional<ProviderData> provider_data; // assistant: opaque replay data
};
```

Helpers: `ChatMessage::system_message(text)`, `user_message(text)`, `assistant_message(text, calls)`, `tool_message(call_id, name, result)`.

| Role | Fields | OpenAI-compatible / DeepSeek | Gemini |
|---|---|---|---|
| system | `text` | `{"role":"system"}` message, or merged into the first user message for models without a system role | `systemInstruction` |
| user | `text` | `{"role":"user"}` | `{"role":"user","parts":[{"text"}]}` |
| assistant | `text`, `tool_calls` | `content` (`null` when empty) and `tool_calls` with `raw_arguments` | `{"role":"model"}` with text and `functionCall` parts |
| tool | `tool_call_id`, `tool_name`, `tool_result` | `{"role":"tool","tool_call_id"}`; a string result is sent as text, other JSON is serialized | consecutive results grouped into one user turn of `functionResponse` parts |

**Provider data.** `ProviderData{provider, data}` is set only where a provider must replay its own output unchanged. Today that is Gemini: an assistant message keeps Gemini's raw `parts`, which may carry thought signatures. Other providers ignore data that is not theirs and rebuild the message from the neutral fields, so a conversation can move between providers.

**Not included yet: images, audio and other media.** They would be added as an extra list of content parts next to `text`; the existing fields would not change.

---

## 2. `IChatModel`

```cpp
struct ChatRequest {                        // views only: nothing is copied or stored
    std::string_view model;
    std::span<const ChatMessage> messages;  // the conversation (or a window of it); system messages allowed
    std::span<const ToolDefinition> tools;
    std::optional<GenerationSettings> generation; // unset: provider defaults
    std::string_view api_key;                     // empty for credential-free endpoints
    std::string_view system_instruction;          // Stage 4: sent before `messages` (empty: none)
};

struct ChatResponse {
    ChatMessage message;          // the assistant message to append
    Usage usage;                  // input/output/total tokens, each optional
    FinishReason finish_reason;   // stop, length, tool_calls, content_filter, other, unknown
};

class IChatModel {
public:
    virtual Result<ChatResponse> chat(const ChatRequest&, const StreamCallbacks& = {},
                                      std::stop_token = {}) = 0;
};
```

- **System instruction.** `system_instruction` lets a caller send a window of its history (a span) with an instruction that is not stored in it. System messages inside `messages` are still honored after it. `ContextBuilder` fills it (see [context.md](context.md)).
- **Stateless.** Each call sends exactly `request.messages`. The provider keeps no conversation: only its HTTP connection, configuration and model catalog.
- **Errors** use the Stage 2 `Error`/`ErrorCode` (see [errors.md](errors.md)), including HTTP status, retryability and key redaction.
- **Cancellation:** `std::stop_token` works as in `AgentSession::send()`. It is prompt also while the server is silent, and a cancelled request is never retried.
- **Streaming:** `callbacks.on_text` receives text as it arrives; a non-streaming endpoint calls it once.
- **Usage** is filled only when the provider reports it, never estimated:
  - OpenAI-compatible: the `usage` object (the final stream chunk, or the JSON response);
  - Gemini: `usageMetadata`.
- **One call per instance at a time.** For concurrent callers, use one provider instance each.

### Using a model directly (no AgentSession)

```cpp
#include <arn/core/provider/local_provider.hpp>

arn::core::LocalInferenceProvider ollama(arn::core::ollama_config(), "qwen2.5:3b");
std::vector<arn::core::ChatMessage> conversation{
    arn::core::ChatMessage::system_message("You are concise."),
    arn::core::ChatMessage::user_message("Name three primes.")};

std::stop_source stop;
auto reply = ollama.chat({.model = "qwen2.5:3b", .messages = conversation},
                         {.on_text = [](std::string_view d) { std::cout << d; }},
                         stop.get_token());
if (!reply) { handle(reply.error()); return; }
conversation.push_back(std::move(reply->message));   // you own the history
```

A tool round trip appends the assistant message (with its `tool_calls`) and then one `ChatMessage::tool_message(call.id, call.name, result)` per call before the next `chat()`.

---

## 3. Generation settings

| Where | Effect |
|---|---|
| `ChatRequest::generation` | This request only (recommended) |
| `AgentConfig::generation` / `AgentSession::set_generation_settings()` | Every request the session sends |
| `provider.set_generation_settings()` | Provider default, used when the request sets none (DeepSeek: `max_tokens = 2048`) |

Settings are validated before sending: an invalid value is reported as `ErrorCode::invalid_argument` and nothing is sent.

---

## 4. AgentSession and history

With a built-in provider, `AgentSession` owns the history. For each request it sends the current system instruction (`ChatRequest::system_instruction`) plus the newest whole turns of the history that fit the token budget. Without a budget, the whole history is sent. See [context.md](context.md).

- **`history()`** returns a copy of the conversation, without the system instruction.
- **`session_entries()`** counts its messages, and **`reset_session()`** clears it.
- **Trimming** to `max_history_entries` uses the Stage 0 rules: complete turns, tool calls never separated from their results. Since Stage 4 the system instruction is not stored in the history and does not count.
- **A failed or cancelled prompt leaves the history exactly as it was before the prompt,** even if tools already ran. No dangling user message or tool call is kept.
- **The history stays with the session when you switch providers.** The next request sends it to the new provider; `ProviderData` from another provider is ignored.
- **A provider instance can serve several sessions,** one prompt at a time, because it keeps no history.

Providers that implement only the older `IModelProvider` interface (for example your own test fakes) keep working: AgentSession drives them through `start_turn`/`continue_turn` as before, and they keep their own history.

---

## 5. Implementing a provider

Derive from `ChatModelProvider` and implement one stateless method:

```cpp
#include <arn/core/provider/chat_model_provider.hpp>

class MyProvider final : public arn::core::ChatModelProvider {
public:
    arn::core::ProviderType type() const noexcept override { return arn::core::ProviderType::custom; }
    std::string_view name() const noexcept override { return "MyProvider"; }
    std::string preferred_model(const std::vector<std::string>& m) const override { return m.empty() ? "" : m[0]; }
    arn::core::ApiResult list_models(const std::string& key, const std::atomic_bool* cancel) override;
    void cancel_active_request() override;   // wake an in-flight request (e.g. client.stop())

protected:
    arn::core::Result<arn::core::ChatResponse>
    complete(const arn::core::ChatRequest& request, const arn::core::GenerationSettings& generation,
             const arn::core::StreamCallbacks& callbacks, const std::atomic_bool* cancel) override {
        // 1. translate request.system_instruction (first, when non-empty), request.messages,
        //    request.tools and generation to your wire format
        // 2. send it, honoring `cancel`
        // 3. translate the answer into ChatResponse{assistant message, usage, finish_reason}
        // Never keep `request`; return failures as classified, key-free Errors.
    }
};
```

**Stage 4:** honor `request.system_instruction`. `AgentSession` no longer puts the system instruction into `messages`; it sends it only in this field. A provider written for Stage 3 that ignores the field would silently drop the instruction. Send it before the messages: as a system message, a `systemInstruction` field, or merged into the first user message for models without a system role.

**What the base class provides:**
- `chat()`, with stop-token cancellation;
- the API-key and cancellation checks, and validation of generation settings;
- provider default generation settings;
- the older `start_turn`/`continue_turn`/`trim_history`/`reset_session`/`session_entries` API, as a compatibility adapter built on `complete()`.

---

## 6. Migrating existing code

| Before | Now |
|---|---|
| `provider.start_turn(...)` / `continue_turn(...)` with history inside the provider | Keep a `std::vector<ChatMessage>` and call `provider.chat(request)`, or use `AgentSession` |
| `provider.trim_history(n)` | `AgentConfig::max_history_entries` (AgentSession), or your own policy |
| `provider.set_generation_settings(...)` | `ChatRequest::generation` or `AgentSession::set_generation_settings()` (the provider setter still works as a default) |
| `AgentSession::provider()->session_entries()` | `AgentSession::session_entries()` / `history()` |
| Custom provider deriving from `IModelProvider` | Derive from `ChatModelProvider` and implement `complete()`; the older interface keeps working unchanged |

**Compatibility:**
- **Old signatures:** all of them still compile. `start_turn` and the other old methods now run on the stateless core through the adapter in `ChatModelProvider`.
- **Their behavior:** a system message is pinned first, and after a failed turn the user message stays in the provider's history, as before.
- **Only change:** the latest `system_instruction` passed to `start_turn` is used, for every provider.
