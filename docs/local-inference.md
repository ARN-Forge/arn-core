# Local Inference (Ollama, llama.cpp)

ARN Core can talk to a local inference server through its **OpenAI-compatible HTTP API**. This works with Ollama and with llama.cpp's `llama-server`.

The division of labor is strict:

- **ARN Core** sends chat requests over HTTP and handles streaming, tool calls, cancellation and limits.
- **The inference server** is a separate process that you install, start and stop yourself. It loads the model weights and owns all inference memory: weights, KV cache and compute buffers.

ARN Core never loads, downloads, starts or manages models. It adds no inference runtime, no dependency on Ollama or llama.cpp, and no background threads. Creating a `LocalInferenceProvider` does not contact the server; the first network request happens when you call `list_models()` or send a prompt.

---

## 1. Requirements

| Server | What you need | Default endpoint |
|---|---|---|
| Ollama | [Ollama](https://ollama.com) installed, plus a pulled model | `http://127.0.0.1:11434` |
| llama.cpp | A `llama-server` binary and a GGUF model file | `http://127.0.0.1:8080` |

Both expose `GET /v1/models` and `POST /v1/chat/completions`, which is all ARN Core uses.

For local-only use, ARN Core can be built without OpenSSL (`-DARN_CORE_WITH_TLS=OFF`); see [section 6](#6-http-only-builds-without-openssl).

---

## 2. Start the server

### Ollama

```bash
ollama pull qwen2.5:3b        # once: downloads the model into Ollama's own storage
ollama serve                  # if Ollama is not already running as a service
```

- The model id ARN Core uses is the Ollama name, for example `qwen2.5:3b`.
- Ollama loads a model on its first request and unloads it after an idle period (`OLLAMA_KEEP_ALIVE`, default about 5 minutes).
- You can set the context length with Ollama's own settings, for example the `OLLAMA_CONTEXT_LENGTH` environment variable in recent versions.

### llama.cpp

```bash
llama-server -m ./qwen2.5-3b-instruct-q4_k_m.gguf --host 127.0.0.1 --port 8080 \
             -c 4096 --alias qwen2.5-3b --jinja
```

| Flag | Purpose |
|---|---|
| `--alias` | Sets the model id reported by `/v1/models`; use it as the ARN Core model id. |
| `-c` | Context length. It largely decides how much memory the KV cache uses. |
| `--jinja` | Needed for tool (function) calling with most models. |
| `--api-key <key>` | Optional; it makes the server require a Bearer token. |
| `-t <threads>` | Limits CPU threads. |

### Check that the server is reachable

```bash
curl http://127.0.0.1:11434/v1/models      # Ollama
curl http://127.0.0.1:8080/v1/models       # llama-server
```

From ARN Core, `provider->list_models("")` (or `AgentSession::configure_provider`) performs the same check.

---

## 3. Configure ARN Core

Include `arn/core/provider/local_provider.hpp`. It provides these:

| Name | What it is |
|---|---|
| `ollama_config(endpoint = "http://127.0.0.1:11434")` | Preset: provider name "Ollama", credential-free, streaming |
| `llama_cpp_config(endpoint = "http://127.0.0.1:8080")` | Preset: provider name "llama.cpp", credential-free, streaming |
| `LocalInferenceProvider(config, default_model)` | The provider. `preferred_model()` returns `default_model`, or the first listed model if it is empty. |

The presets return an ordinary `OpenAiProviderConfig`, so every field can still be changed: `endpoint`, `api_path_prefix`, `provider_name`, `custom_headers`, `api_key_required`, `stream`.

### Ollama with AgentSession (no API key)

```cpp
#include <arn/core/agent/agent_session.hpp>
#include <arn/core/provider/local_provider.hpp>

auto provider = std::make_shared<arn::core::LocalInferenceProvider>(
    arn::core::ollama_config(), "qwen2.5:3b");

arn::core::AgentSession session({.system_instruction = "You are a concise assistant."});
session.set_tools(std::make_shared<arn::core::ToolRegistry>());

// Empty key: allowed because the preset sets api_key_required = false.
auto status = session.configure_provider(provider, "");   // calls GET /v1/models
if (!status.ok) { /* server not running, wrong port, ... (see section 7) */ }

auto answer = session.prompt("Summarise this in one line: ...",
                             [](std::string_view delta) { std::cout << delta; });
```

### Without AgentSession (stateless)

`LocalInferenceProvider` is an `IChatModel`: you keep the conversation and send it whole.

```cpp
arn::core::LocalInferenceProvider ollama(arn::core::ollama_config(), "qwen2.5:3b");
std::vector<arn::core::ChatMessage> chat{arn::core::ChatMessage::user_message("Hi")};
auto reply = ollama.chat({.model = "qwen2.5:3b", .messages = chat});
if (reply) chat.push_back(std::move(reply->message));   // usage: reply->usage (if reported)
```

See [chat-model.md](chat-model.md).

### llama.cpp with AgentRuntime

```cpp
arn::core::AgentRuntime runtime(
    std::make_unique<arn::core::LocalInferenceProvider>(arn::core::llama_cpp_config(), "qwen2.5-3b"),
    /*api_key=*/"", /*model=*/"qwen2.5-3b", /*tools=*/{});
```

### Non-streaming requests

```cpp
auto config = arn::core::ollama_config();
config.stream = false;   // sends "stream": false and Accept: application/json
arn::core::LocalInferenceProvider provider(config, "qwen2.5:3b");
```

The whole answer arrives as one JSON response. The `on_text` callback, if set, is called once with the complete text. Streaming (the default) delivers text as it is generated, and the request can be cancelled mid-answer.

### Cancelling a request

Use `AgentSession::cancel_active_request()` (or set the cancel flag **and** call `provider->cancel_active_request()`):

- **Flag alone:** takes effect at the next streamed chunk.
- **Silent model:** a local model on a CPU can produce nothing for several seconds while it processes a long prompt. On Linux and macOS, only `cancel_active_request()` wakes the waiting read; with the flag alone, the request ends at the next token or the 90 s read timeout. On Windows the flag alone is enough.
- **Cancelling stops the HTTP request only.** The server may keep computing that answer briefly; ARN Core has no control over it.

### Generation settings

```cpp
std::string error;
if (!provider->set_generation_settings({.max_tokens = 512, .temperature = 0.2}, &error))
    std::cerr << error;   // e.g. "temperature must be a finite number between 0 and 2"
```

- Unset fields are not sent, so the server's defaults apply.
- Invalid values (`max_tokens <= 0`, or a temperature that is negative, above 2, NaN or infinite) are rejected and the previous settings are kept.
- The same setter exists on every built-in provider. Gemini sends the values as `generationConfig`. DeepSeek keeps its previous default of `max_tokens = 2048` unless you change it.

### Credentials

| Situation | Behavior |
|---|---|
| Local preset, empty key | No `Authorization` header is sent. |
| Local preset, non-empty key (e.g. `llama-server --api-key`) | Sent as `Authorization: Bearer <key>`. |
| Cloud provider (DeepSeek, Gemini, OpenRouter, OmniRoute), empty key | Refused before any request: `"No API key is set."` from AgentSession/AgentRuntime, or `"<Provider> requires an API key; none is set."` from the provider. |
| Your own `OpenAiProviderConfig` | Credential-free only if you set `api_key_required = false` explicitly. The default is `true`. |

The OpenAI-compatible providers, including the local ones, remove the key from error messages before returning them.

---

## 4. Tool calling

Tools work as with cloud providers: OpenAI `tools` and `tool_choice: "auto"` are sent, and `tool_calls` are parsed from the stream. Whether a model actually calls tools depends on the model and the server:

- **Ollama:** only models whose template supports tools. Otherwise Ollama answers with an HTTP 400 error that says the model does not support tools.
- **llama-server:** usually requires `--jinja`.

Invalid tool arguments from small models are not executed; the model receives an `invalid_tool_arguments` error (see [tools.md](tools.md)).

---

## 5. Memory on an 8 GB machine

How much memory a local model uses depends on:
- model size;
- quantization;
- context length (the KV cache grows with it);
- the inference backend and its settings.

The server process holds all of it, not ARN Core. ARN Core itself measured about 9–10 MiB peak resident memory with no model loaded, or about 5 MiB in an HTTP-only build (`bench/README.md`).

Practical guidance for 8 GB of RAM. Treat it as a starting point, not a guarantee.

| Choice | Guidance |
|---|---|
| Model size | Prefer small quantized models, about 1–4B parameters, for example Q4_K_M quantization. A 3B model at Q4 needs roughly 2 GB for the weights. |
| Context length | Keep it modest (4k–8k tokens). Each doubling of context roughly doubles the KV cache. |
| 7–8B models | Need about 4.5–5 GB for the weights alone. They may fit on Linux, but Windows with its usual background load will likely start paging. |
| Freeing memory | Stop `llama-server`, or let Ollama unload the model (`OLLAMA_KEEP_ALIVE`, or a request with `keep_alive: 0` through Ollama's native API). ARN Core holds no model memory to release. |

Check real usage with the server's own reporting (`ollama ps`, llama-server's startup log) and your OS tools.

---

## 6. HTTP-only builds (without OpenSSL)

```bash
cmake -S . -B build -DARN_CORE_WITH_TLS=OFF
```

- The library is built without OpenSSL and can reach `http://` endpoints only.
- `https://` endpoints, including the default cloud endpoints, are refused with an error mentioning `ARN_CORE_WITH_TLS=OFF`. They are never silently sent over plain HTTP.
- Constructing a cloud provider does not throw; the error appears on first use.
- `arn::core::tls_supported()` (`arn/core/version.hpp`) tells an application which kind of build it linked against.
- Without OpenSSL loaded, ARN Core's idle footprint dropped from 9.7 MiB to 5.2 MiB peak working set in the Windows benchmark (`bench/README.md`).
- The default, `ARN_CORE_WITH_TLS=ON`, behaves as before and requires OpenSSL. If OpenSSL is missing, configure stops and explains both options.

---

## 7. Common errors

| Symptom (error message) | Likely cause | Fix |
|---|---|---|
| `Network request failed: Could not establish connection` | Server not running, or wrong host/port | Start the server; check with `curl .../v1/models`. On Windows this error appears after about 8 s, because each refused loopback connection takes about 2 s and the request is tried 3 times. |
| `HTTP 404: model "…" not found, try pulling it first` (Ollama) | Model not pulled, or wrong id | `ollama pull <model>`; use the exact name from `ollama list`. |
| `HTTP 400: … exceeds the available context size …` (llama.cpp) | Prompt plus history larger than `-c` | Start the server with a larger `-c`, or lower `AgentConfig::max_history_entries`. |
| `HTTP 404` on every request | Wrong `api_path_prefix` | Both servers use `/v1`, which the presets set. |
| `… requires an API key; none is set.` / `No API key is set.` | A cloud provider (or `api_key_required = true`) with an empty key | Use a local preset, or pass the key. |
| `HTTP 401` from llama-server | Started with `--api-key`, but no key passed | Pass the same key to the provider calls. |
| `HTTPS endpoint configured, but this ARN Core build has no TLS support …` | HTTP-only build | Use `http://` for local servers, or rebuild with `ARN_CORE_WITH_TLS=ON`. |
| Model never calls tools / HTTP 400 about tools | Model or server without tool support | Use a tool-capable model; add `--jinja` to llama-server. |
| `Invalid generation settings: …` | Invalid `max_tokens`/`temperature` | Use `max_tokens > 0` and a temperature in `[0, 2]`. |

---

## 8. Optional integration test

Ordinary `ctest` never needs a model. To check a real server:

```bash
cmake -S . -B build -DARN_CORE_BUILD_INTEGRATION_TESTS=ON
cmake --build build
ARN_LOCAL_ENDPOINT=http://127.0.0.1:11434 ARN_LOCAL_MODEL=qwen2.5:3b \
    ctest --test-dir build -L integration --output-on-failure
# llama.cpp: also set ARN_LOCAL_PRESET=llama.cpp (and ARN_LOCAL_API_KEY if used)
```

Without the two environment variables the test reports itself as skipped.

---

## 9. Current limitations

- **Only the OpenAI-compatible API is used.** There is no native Ollama API (model pulling, `keep_alive`, `/api/ps`), and llama.cpp is never linked in-process.
- **Generation settings** are per provider, not per call, and cover only `max_tokens` and `temperature`.
- **Requests are not routed or failed over** between local and cloud models. That is planned for a later stage.
- **Linux request latency:** cpp-httplib's default `TCP_NODELAY=false` can add up to about 80 ms per request on Linux. This was measured on loopback; see [streaming-and-cancellation.md](streaming-and-cancellation.md#known-gaps).
