# Errors, Retries and Cancellation

ARN Core reports failures as machine-readable `arn::core::Error` values. Applications decide what to do from `Error::code` and `Error::retryable`, never by parsing message text. Cancellation uses the standard `std::stop_token`.

Header: `arn/core/error.hpp`, included by `agent_session.hpp`.

---

## 1. The error API

```cpp
namespace arn::core {
enum class ErrorCode : std::uint8_t { /* see the table below */ };
std::string_view to_string(ErrorCode);          // stable snake_case name

struct Error {
    ErrorCode code;
    std::string message;                           // for people; never contains API keys
    std::optional<int> http_status;                // HTTP status of the failed response
    bool retryable;                                // repeating the request later may succeed
    std::optional<std::chrono::milliseconds> retry_after;  // server's Retry-After, if any
    std::string provider;                          // "DeepSeek", "Ollama", ...
};

template <class T> using Result = std::expected<T, Error>;   // Result<void> works too
std::unexpected<Error> fail(ErrorCode, std::string);         // helper for your own functions
Error make_error(ErrorCode, std::string);                    // retryable from default_retryable()
}
```

`Error` is small: a short message (provider detail is capped at 1 KiB) and no response bodies or request data.

### Error codes

The numeric values are stable: they are never reused or renumbered, and new codes are only added at the end.

| # | Code | Meaning | Default retryable |
|---|---|---|---|
| 1 | `invalid_argument` | A value you passed is invalid (detected before any request) | no |
| 2 | `invalid_configuration` | No provider or model, invalid endpoint, `https://` without TLS support | no |
| 3 | `authentication` | Missing API key, or HTTP 401 | no |
| 4 | `permission_denied` | HTTP 403 | no |
| 5 | `rate_limited` | HTTP 429 without a quota marker | **yes** |
| 6 | `quota_exceeded` | Quota, credits or billing exhausted (429 or 403 with a quota marker, or 402) | no |
| 7 | `context_overflow` | Request too large for the model's context: rejected by the server (413, or 4xx with a context marker), or, before sending, by the context budget (`ContextConfig`, see [context.md](context.md)) | no |
| 8 | `network` | Connection refused or reset, DNS, TLS, read/write failure (including a read timeout) | **yes** |
| 9 | `timeout` | Connection timeout, or HTTP 408 | yes (408: no) |
| 10 | `canceled` | Cancelled by the caller | never |
| 11 | `invalid_request` | Other 4xx responses, for example an unknown model (404) | no |
| 12 | `provider_error` | HTTP 500/502/503/504 (retryable), other 5xx, or an error inside a stream | 500/502/503/504 only |
| 13 | `invalid_response` | Response could not be understood (invalid JSON, empty or unsupported) | no |
| 14 | `invalid_tool_arguments` | The model sent tool arguments that are not a JSON object; reported to the model, not to you | no |
| 15 | `tool_execution` | A tool threw an exception (only reported by `send()`) | no |
| 16 | `resource_exhausted` | A limit was hit: response size (`StreamLimits`), or `max_tool_rounds` | no |
| 17 | `internal` | Unexpected failure in ARN Core or in a callback (only reported by `send()`) | no |
| 18 | `not_found` | A stored conversation with that ID does not exist (Stage 4) | no |
| 19 | `io_error` | Reading or writing local storage failed: permissions, disk full, ... (Stage 4) | no |
| 20 | `invalid_data` | Stored data is corrupted, structurally invalid, too large, or has an unsupported format version (Stage 4) | no |
| 21 | `unknown_tool` | The model called a tool that is not registered or not exposed to it; reported to the model (Stage 5) | no |
| 22 | `model_unavailable` | No registered model satisfies the routing policy, or a model is not available (Stage 6); allows a fallback to another model | no |

The HTTP mapping is `classify_http_status(status, body)` in `error.hpp`. It is a pure function you can call yourself.

- **Quota markers** (case-insensitive): "exceeded your current quota", "quota exhausted", "billing account", "billing required", "insufficient_quota", "limit: 0".
- **Context markers:** "context length", "context_length", "context window", "maximum context", "exceeds the available context", "exceed_context_size", "too many tokens", "prompt is too long".

---

## 2. Using `Result` with AgentSession

`AgentSession::send()` is the recommended way to run a prompt:

```cpp
#include <arn/core/agent/agent_session.hpp>

std::stop_source stop;   // request_stop() from any thread cancels
auto answer = session.send("Summarise the notes", {.on_text = print_delta}, stop.get_token());

if (answer) {
    use(*answer);
} else {
    const arn::core::Error& error = answer.error();
    switch (error.code) {
    case arn::core::ErrorCode::authentication:   ask_for_api_key(error.provider); break;
    case arn::core::ErrorCode::context_overflow: shorten_history();                break;
    case arn::core::ErrorCode::canceled:         /* user pressed Stop */          break;
    default:
        if (error.retryable) retry_later(error.retry_after);
        else show(error.message);
    }
}
```

Writing your own `Result` functions:

```cpp
arn::core::Result<void> check_name(std::string_view name) {
    if (name.empty())
        return arn::core::fail(arn::core::ErrorCode::invalid_argument, "name is empty");
    return {};
}
```

---

## 3. Retries

ARN Core retries a request automatically (at most 3 attempts) when the classified error is retryable:

- HTTP 429 without a quota marker, and HTTP 500/502/503/504;
- transport failures, except a read failure in a stream.

It honors `Retry-After` (0–60 s); otherwise it uses exponential backoff with jitter (about 0.5 s, then 1 s).

It never retries:

- a cancelled request;
- an authentication or permission failure;
- an invalid request or context overflow;
- exhausted quota;
- a response that exceeded a `StreamLimits` bound;
- a streamed answer that already delivered text (to avoid showing it twice).

When all attempts fail, the last error is returned with `retryable` still set, so the application can decide whether to try again later. The retry decision (`net::should_retry`) and the reported `ErrorCode` come from the same classification, so they cannot disagree.

---

## 4. Cancellation

| API | How to cancel |
|---|---|
| `AgentSession::send(text, callbacks, std::stop_token)` | `stop_source.request_stop()` |
| `AgentRuntime::execute(context, callbacks, confirm, std::stop_token)` | `stop_source.request_stop()` (result: `AgentStatus::cancelled`) |
| `AgentSession::prompt(text, callbacks, const std::atomic_bool*)` (older) | Set the flag **and** call `cancel_active_request()` |

A stop request works the same at every point of a prompt and returns `ErrorCode::canceled`:

- **While text streams in:** within one chunk.
- **While the server is silent** (for example a local model processing a long prompt): at once on every platform. The stop callback calls `cancel_active_request()`, which wakes the blocked socket read; a plain flag cannot do that on Linux or macOS.
- **During a retry delay:** within about 20 ms, and no further attempt is made.
- **While a tool runs:** the tool receives the token as `ToolContext::stop_token`.

```cpp
arn::core::ToolResult execute(const nlohmann::json& args, const arn::core::ToolContext& ctx) override {
    std::stop_callback on_stop(ctx.stop_token, [&] { worker.abort(); });
    return worker.run(args);
}
```

Through the older `prompt()` API, `ToolContext::stop_token` is empty (it never fires); check `ToolContext::cancel_requested` there.

**What is unchanged:**
- ARN Core starts no extra threads for cancellation. A `std::stop_callback` bridges the token to the existing interrupt flag that cpp-httplib checks (`Request::interrupt`).
- `cancel_active_request()` keeps working.
- Each `send()` call has its own token, so cancelling one session never affects another.
- Requesting a stop from inside a callback of the same prompt is allowed.

---

## 5. Credentials in errors

- **Redacted everywhere:** every provider replaces the API key with `[redacted]` in error messages built from server responses, streamed errors, parser messages and exceptions. This covers DeepSeek, Gemini and the OpenAI-compatible providers (OpenRouter, OmniRoute, Ollama, llama.cpp).
- **`send()` too:** the messages of exceptions thrown by tools or callbacks are redacted the same way.
- **No header text:** `Authorization` and `x-goog-api-key` header values never appear in errors or progress messages.

---

## 6. Migrating existing code

Nothing has to change: all previous signatures still compile and behave as before. To adopt the new API step by step:

| Before | After |
|---|---|
| `ApiResult r = session.prompt(text, cbs, &flag);` then `if (!r.ok) show(r.message);` | `auto r = session.send(text, cbs, token);` then `if (!r) handle(r.error());` |
| Parsing `r.message` for "429" or "quota" | `r.error->code` (`ApiResult::error` and `ModelTurn::error` are now set by all built-in providers) |
| `std::atomic_bool flag` plus `cancel_active_request()` | `std::stop_source` / `std::stop_token` |
| Checking `AgentError::code == "session_failed"` | `AgentError::cause` holds the underlying `Error` |

**Behavior differences between `send()` and `prompt()`:**

- `send()` turns exceptions from tools (`tool_execution`), providers and callbacks (`internal`) into errors; `prompt()` still lets them propagate.
- `ApiResult::error` is also set by `prompt()`, so code that cannot switch yet can still read the classification.

**Custom providers** (`IModelProvider` implementations) keep compiling. If they leave `ModelTurn::error` empty, AgentSession classifies their failure as `provider_error`, or as `canceled` when `ModelTurn::cancelled` is set.

---

## 7. Not yet covered

- **`AgentOrchestrator`** still cancels through `cancel_active_execution()` / `cancel_active_workflow()`; it has no `stop_token` overload.
- **Tools under `AgentRuntime`** see cancellation through `ToolContext::cancel_requested`, not `stop_token`.
- **Provider methods** (`start_turn`, `list_models`) still take `const std::atomic_bool*`. They are the bridge to cpp-httplib's interrupt flag; changing them belongs with the provider interface redesign of a later stage.
