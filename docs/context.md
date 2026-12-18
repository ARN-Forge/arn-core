# Context Management

Headers: `arn/core/context/context_manager.hpp`, `arn/core/context/token_estimator.hpp`.

## 1. Stored history and request context

The stored history and the request context are two different things:

| | Stored history | Request context |
|---|---|---|
| What it is | Everything the application keeps: `AgentSession`'s conversation, or a saved `Conversation` | What one request to the model contains |
| Owner | `AgentSession` (or your code) | Built for one request, then discarded |
| Limited by | `AgentConfig::max_history_entries` (retention, in messages) | `ContextConfig` (a token budget) |
| Changed by selection? | Never | Built from it |

Before each prompt, `AgentSession` applies the retention limit to the stored history: whole oldest turns are removed until at most `max_history_entries` messages remain (Stage 0 rules). Before **each request** (the first one of a prompt and the one after every tool round), `ContextBuilder` chooses the window of that history to send.

Both use the same history units (`detail::message_units`): a user prompt, an assistant message, or an assistant tool-call message together with all of its tool results.

## 2. Selection rules

`ContextManager::select()`:

1. Always sends the system instruction and the tool definitions.
2. Sends a **suffix** of the history that starts at a turn boundary: a user prompt, or the start of the history (a restored conversation may start with an assistant greeting). Turns are never split, and older turns are dropped before newer ones.
3. Sends a tool call only with all of its results, and a tool result only with its call. The history must already be well-formed (`validate_history()`): no system messages, every tool call answered by the results that follow it, no orphan tool results. A malformed history is rejected with `invalid_argument`. Selection never repairs a history and never invents tool results.
4. When the system instruction, the tools and the **newest turn** do not fit, it fails with `ErrorCode::context_overflow`. The message gives the estimate and the budget, never message content. A truncated current turn is never sent.
5. It never modifies the history. The result is a pair of indices (`ContextSelection`); `ContextBuilder` turns them into a span. No message is copied.

## 3. The token budget

```cpp
struct ContextConfig {
    std::optional<std::size_t> max_context_tokens;   // window (input + output)
    std::size_t reserved_output_tokens{1024};        // kept free for the answer
    unsigned safety_margin_percent{10};              // absorbs estimation error (0-90)
    std::shared_ptr<const ITokenEstimator> estimator; // null: HeuristicTokenEstimator
};
```

```
input budget = window - ceil(window * safety_margin_percent / 100) - reserve
reserve      = max(reserved_output_tokens, GenerationSettings::max_tokens)
window       = max_context_tokens, else the model's reported window, else no limit
```

- **No window** (the default, unless the model reports one): there is no token limit and the whole well-formed history is sent. This is the Stage 3 behavior.
- **Model window**: `ModelCapabilities::context_window`. Today only OpenRouter's catalog reports it (`context_length`, or `top_provider.context_length`). `AgentSession` uses it only when `max_context_tokens` is unset.
- `AgentSession` passes the effective generation settings (its own, or the provider's defaults, such as DeepSeek's `max_tokens = 2048`), so the reserve covers the answer the provider will actually allow.
- A reserve that leaves no room for input fails with `context_overflow` (`invalid_argument` from `validate_context_config()` when the configured values alone cause it).

## 4. Token estimates

There is no tokenizer in ARN Core. **Every token number is an estimate.** Real counts depend on the model's vocabulary and on how the provider serializes the request; the provider reports them afterwards (`ChatResponse::usage`).

`HeuristicTokenEstimator` (the default) counts:

- one token per 3 bytes of UTF-8, rounded up;
- 8 tokens per message;
- 12 per tool call or tool result;
- 16 per tool definition.

Structured values (tool arguments, tool results, schemas, `ProviderData`) are measured by their compact JSON size. That size is computed iteratively and without serializing; string escapes are not counted. For a Gemini message, both the raw parts and the neutral fields are counted, which over-counts.

Known limitations:

- **English and code:** typical tokenizers use 3.5–4.5 bytes per token, so the heuristic over-counts by about 15–50 %. That wastes some of the window, which is the intended direction of error.
- **Dense scripts** (Cyrillic, CJK, many others) often use fewer bytes per token, so the estimate can be close to the real count, or lower. Keep the default 10 % margin, or raise it.
- **Unusual content** can tokenize very differently: long digit strings, base64, minified JSON, or emoji.
- **Fixed request overhead** (chat templates, tool-calling preambles) differs per model and is only roughly covered by the per-message constants.
- **Model input** is never estimated. The provider's own limit remains authoritative. A request the estimate lets through may still fail with `context_overflow` from the server (HTTP 413, or a 4xx with a context marker).

For exact budgeting, implement `ITokenEstimator` with the model's tokenizer:

```cpp
class MyTokenizerEstimator final : public arn::core::ITokenEstimator {
public:
    std::size_t estimate_system(std::string_view text) const noexcept override { return count(text) + 4; }
    std::size_t estimate_message(const arn::core::ChatMessage& m) const noexcept override { /* ... */ }
    std::size_t estimate_tools(std::span<const arn::core::ToolDefinition> tools) const noexcept override { /* ... */ }
};
config.context.estimator = std::make_shared<MyTokenizerEstimator>();
```

Estimators must be thread-safe for concurrent `const` calls and must not throw.

## 5. ContextBuilder (without AgentSession)

```cpp
#include <arn/core/context/context_manager.hpp>

arn::core::ContextBuilder builder({.max_context_tokens = 32768, .reserved_output_tokens = 2048});

auto built = builder.build({.model = "qwen2.5:7b",
                            .system_instruction = "You are concise.",
                            .history = conversation,          // std::vector<ChatMessage>, no system messages
                            .tools = tool_definitions,
                            .generation = arn::core::GenerationSettings{.max_tokens = 1024, .temperature = {}},
                            .api_key = key});
if (!built) {
    // built.error().code: context_overflow, or invalid_argument (bad config or history)
    return;
}
// built->selection.first_message, estimated_input_tokens, input_budget
auto response = model.chat(built->request, {.on_text = print}, stop.get_token());
if (response)
    conversation.push_back(std::move(response->message));
```

`BuiltRequest::request` is a `ChatRequest` that holds views into the input data. Keep the history and the strings alive, and the history unchanged, until `chat()` returns.

Tool-call IDs, raw arguments and `ProviderData` (Gemini parts with thought signatures) reach the provider exactly as stored, because nothing is copied or rebuilt.

`ChatRequest::system_instruction` (new in Stage 4) carries the instruction separately from `messages`:

- OpenAI-compatible providers send it as a leading `system` message, or merge it into the first user message for models without a system role.
- Gemini puts it into `systemInstruction`.
- System messages inside `messages` are still honored after it, so Stage 3 callers are unaffected.

## 6. With AgentSession

```cpp
arn::core::AgentSession session({
    .system_instruction = "You are a coding assistant.",
    .max_history_entries = 200,                   // retention of the stored history
    .context = {.max_context_tokens = 32768,      // per-request budget
                .reserved_output_tokens = 2048},
});
auto answer = session.send("Refactor this function", {.on_text = print}, stop.get_token());
if (!answer && answer.error().code == arn::core::ErrorCode::context_overflow) {
    // Even the current turn does not fit: shorten the prompt or tool output,
    // or raise max_context_tokens. The failed prompt was rolled back.
}
```

- A `context_overflow` from selection fails the prompt like any other error. The history is rolled back to its state before the prompt, and the provider is not called for that request.
- `session.history()` returns the stored history, not the last request's window.
- Older stateful providers (`IModelProvider` without `ChatModelProvider`) keep their own history. Context selection does not apply to them.

## 7. Behavior changes from Stage 3

- `max_history_entries` now counts conversation messages only. In Stage 3, a reserved system slot took one of the 40 default places. With the default setting, one more turn may now be kept.
- With a model-reported context window (OpenRouter), requests are now budgeted by default:
  - old turns that would not fit are left out of the request;
  - a turn that cannot fit fails with `context_overflow` before sending, instead of being rejected by the server.
