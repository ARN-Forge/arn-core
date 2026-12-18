# Streaming & Cancellation

Modern AI user experiences demand real-time token delivery and responsive cancellation controls. ARN Core was engineered from the ground up for low-latency streaming and cooperative cancellation across network calls, tool executions, and turn loops.

**Headers**:
- HTTP streaming & retry: [`include/arn/core/net/http_client.hpp`](../include/arn/core/net/http_client.hpp)
- SSE decoder: [`include/arn/core/net/sse_decoder.hpp`](../include/arn/core/net/sse_decoder.hpp)
- Streaming types: [`include/arn/core/provider/model_provider.hpp`](../include/arn/core/provider/model_provider.hpp)

---

## 1. Streaming Callbacks

Streaming in ARN Core is driven by two callback signatures grouped inside `arn::core::StreamCallbacks`:

```cpp
/// Invoked on the prompt thread as incremental text tokens arrive from the model.
using TextStreamCallback = std::function<void(std::string_view text_delta)>;

/// Invoked when background milestones occur (retries, backoff delays, tool execution).
using ProgressCallback = std::function<void(std::string_view progress_message)>;

struct StreamCallbacks {
    TextStreamCallback on_text;
    ProgressCallback on_progress;
};
```

### Usage Example

```cpp
arn::core::StreamCallbacks callbacks{
    .on_text = [](std::string_view delta) {
        // Render token immediately to console or UI widget
        std::cout << delta << std::flush;
    },
    .on_progress = [](std::string_view message) {
        // Update a status bar or spinner
        std::cerr << "\n[Status: " << message << "]\n";
    }
};

session.prompt("Explain quantum entanglement.", callbacks);
```

---

## 2. Server-Sent Events: `SseDecoder`

Providers stream chunks over HTTP using Server-Sent Events (`text/event-stream`). The `arn::core::net::SseDecoder` class incrementally reconstructs JSON payloads across arbitrary network read boundaries.

### Design Highlights
- **Zero-Allocation Chunking**: Extracts lines delimited by `\n` or `\r\n` directly from the stream.
- **Prefix Handling**: Strips `data:` and `data: ` headers according to the SSE standard.
- **Buffer Safety**: If a chunk ends in the middle of a multibyte UTF-8 sequence or JSON token, trailing bytes remain buffered in `pending_` until the next network read completes the payload.
- **Trailing Flush**: `finish()` processes any final event if the server abruptly closes the connection without a trailing empty line.

```cpp
#include <arn/core/net/sse_decoder.hpp>

arn::core::net::SseDecoder decoder;

// Feed network chunks as they arrive
decoder.push(socket_chunk, [](std::string_view event_data) {
    if (event_data == "[DONE]") return;
    auto json = nlohmann::json::parse(event_data);
    // Process candidate or choices...
});

// Finalize at stream end
decoder.finish([](std::string_view event_data) {
    // Process any remaining event...
});
```

---

## 3. Resilient Networking & Replay Prevention

LLM APIs can experience transient connection drops, server overloads (HTTP 503), or rate limits (HTTP 429). ARN Core provides built-in resilience utilities:

### Retry Strategy & Exponential Backoff
- **`should_retry(response)`**: Inspects `httplib::Result`. Returns `true` for connection dropouts, null responses, status code 429, and 5xx server errors.
- **`retry_delay(response, attempt)`**:
  - If the server sends a `Retry-After` HTTP header, that delay is respected.
  - Otherwise, computes exponential backoff ($2^{\text{attempt}} \times 1\text{s}$) with randomized jitter to prevent thundering herd problems.

### Streaming Replay Guard (`received_event`)

> [!IMPORTANT]
> If an HTTP connection drops **after** one or more tokens have already been delivered to the user's `on_text` callback, retrying the HTTP request from scratch would reprint duplicate text on the user's screen.
>
> `arn::core::net::execute_stream_with_retry` tracks a `received_event` boolean flag. If any event has been decoded and emitted, retries are immediately suppressed on error, returning the failure cleanly to the application layer.

```cpp
template <typename RequestFn, typename ProgressFn = ProgressCallback>
auto execute_stream_with_retry(RequestFn&& request, const bool& received_event,
                               const std::atomic_bool* cancel_requested = nullptr,
                               const ProgressFn& on_progress = {},
                               int max_attempts = max_request_attempts);
```

---

## 4. Cancellation Architecture

ARN Core supports non-blocking cancellation at three levels:
1. **Network Layer**: Interrupting in-flight HTTP socket operations.
2. **Tool Layer**: Terminating long-running tools before they execute further steps.
3. **Session Loop Layer**: Breaking out of multi-round tool loops.

```mermaid
flowchart TD
    CancelCall["session.cancel_active_request() or cancel_flag.store(true)"]
    
    subgraph Network
        SocketStop["httplib::Client::stop()"]
        SleepWake["Wake backoff sleep (20ms intervals)"]
    end

    subgraph Tool
        ToolCheck["ToolContext::cancel_requested->load()"]
        ToolAbort["Tool returns ToolResult::failure"]
    end

    subgraph AgentLoop
        TurnCheck["Check cancel flag before / after turn"]
        ReturnCancelled["Return ApiResult(cancelled=true)"]
    end

    CancelCall --> SocketStop
    CancelCall --> SleepWake
    CancelCall --> ToolCheck
    ToolCheck --> ToolAbort
    CancelCall --> TurnCheck
    TurnCheck --> ReturnCancelled
```

---

## 5. Cancellation Implementation Techniques

### Technique 1: Cooperative Token (`std::atomic_bool`)

Pass a pointer to an atomic boolean when calling `prompt()`:

```cpp
std::atomic_bool cancel_flag{false};

std::thread worker([&]() {
    auto res = session.prompt("Search the entire archive", callbacks, &cancel_flag);
    if (res.cancelled) {
        std::cout << "\nOperation aborted.\n";
    }
});

// Trigger cancellation from any thread:
cancel_flag.store(true);
worker.join();
```

### Technique 2: Active Request Abort (`cancel_active_request()`)

`AgentSession::cancel_active_request()` can be called concurrently from UI event loops, Ctrl+C signal handlers, or timeout threads without holding the session mutex:

```cpp
// Instantly closes the in-flight HTTP socket and marks provider cancelled
session.cancel_active_request();
```

Inside the provider implementation, `cancel_active_request()` calls `client_->stop()` on the underlying `httplib::Client`, immediately terminating pending TCP socket reads or writes.

**Recommended: `std::stop_token`.** `AgentSession::send(text, callbacks, stop_token)` and `AgentRuntime::execute(..., stop_token)` cancel promptly on every platform: a stop request sets the flag and calls `cancel_active_request()`. They report `ErrorCode::canceled`; see [errors.md](errors.md#4-cancellation).

**Flag versus `cancel_active_request()`.** The cancel flag is checked before and after every socket wait, so it takes effect at the next received chunk. On Linux and macOS a read on a silent connection is a single wait. Only `cancel_active_request()` wakes it; with the flag alone, it ends when data arrives or the read timeout (90 s) expires. Windows waits are sliced into 50 ms steps, so there the flag alone also ends a silent wait. For prompt cancellation on every platform, set the flag and call `cancel_active_request()`; `AgentSession::cancel_active_request()` does both. See `third_party/cpp-httplib/README.md`.

---

## 6. Response Size Limits (`net::StreamLimits`)

Every provider request is bounded by `net::StreamLimits` (`include/arn/core/net/stream_limits.hpp`). Each built-in provider exposes the limits through `set_stream_limits()` and `stream_limits()`.

| Field | Default | Applies to | When exceeded |
|---|---|---|---|
| `max_sse_event_bytes` | 8 MiB | one buffered, not yet terminated SSE event | request aborted, `"<Provider> response rejected: ..."`, not retried |
| `max_json_body_bytes` | 16 MiB | a non-streamed `application/json` success body | request aborted, same error, not retried |
| `max_error_body_bytes` | 64 KiB | a non-2xx body kept for diagnostics | truncated; the HTTP status is still reported |
| `max_model_list_bytes` | 16 MiB | the `list_models()` catalog response | `"<Provider> model list rejected: ..."`, not retried |

A request aborted on purpose (cancellation or a limit) ends with `httplib::Error::Canceled`, which `net::should_retry()` treats as final.

### Known gaps

These paths are still unbounded or only partly bounded. They need API changes planned for later stages.

- **Total size of one streamed answer.** Each SSE event is bounded, but a stream of many small events still grows the accumulated text and tool-call arguments. In practice the model's own output-token limit is the bound. A per-response cap belongs with the error model and generation parameters (roadmap Stages 2 and 3).
- **Tool output size.** `ToolResult` has no size cap. The result is copied once into history (`continue_turn` takes the responses by `const&`) and is part of every later request until it is trimmed. Tool output caps are planned for Stage 5.
- **Request body copy.** Each attempt copies the serialized body into `httplib::Request::body`. Avoiding that needs cpp-httplib's content-provider upload path, which is part of the transport work.
- **Invalid UTF-8 in history.** Content such as binary tool output makes nlohmann's `dump()` throw `type_error.316`. The history is kept intact, but the exception escapes `AgentSession::prompt()` (`AgentRuntime` catches it). This behavior is unchanged from before Stage 0.
- **Model catalog parsing.** The catalog body is bounded at 16 MiB, but it is parsed into a full JSON DOM, which needs several times the body size for a moment.
- **Linux request latency (TCP_NODELAY).** cpp-httplib defaults to `CPPHTTPLIB_TCP_NODELAY=false`. On Linux this measurably adds about 86 ms to each loopback request, from Nagle's algorithm interacting with delayed ACKs. In Release builds on GCC 13 / Ubuntu 24.04, defining `CPPHTTPLIB_TCP_NODELAY=true` reduced `arn_core_bench soak_100` (200 requests) from 17.39 s to 0.13 s and `arn_core_history_trim_test` from 11.7 s to 0.04 s. The experiment flipped the default for both the mock server and the client, so the client-side share against real providers (over TLS) is not yet measured. Windows is not affected in the same way: `soak_100` took 0.16 s there. The proposed fix is to call `set_tcp_nodelay(true)` on provider clients; it is deferred to the transport work.
