# ARN Core Architecture

**ARN Core** (`arn::core`) is a headless, modular C++23 framework providing the foundational orchestration engine for autonomous AI agents and interactive LLM applications.

This document describes the architectural philosophy, core subsystems, data flow, concurrency model, and security boundaries of the library.

---

## 1. Architectural Philosophy

ARN Core was designed with strict decoupling principles:

1. **Headless & UI-Agnostic**: Contains zero terminal UI, terminal emulation, REPL loops, or GUI code. It can be embedded within command-line tools, desktop applications (Qt, WinUI, Dear ImGui), game engines, or daemon servers.
2. **Provider-Agnostic**: All model interactions are abstracted through `IModelProvider`. Switching between Google Gemini, DeepSeek, OpenRouter, or local engines requires no changes to agent logic or tools.
3. **Policy-Free Security Boundary**: ARN Core does not impose filesystem sandboxes, arbitrary command bans, or privilege boundaries. Instead, it provides the hook primitives (`ConfirmationGate`, `ConfirmationRequest`, `ITool::requires_confirmation`) enabling host applications to enforce their own domain-specific policies.
4. **Resilient Streaming First**: Every model call supports incremental Server-Sent Events (SSE) streaming with robust exponential backoff, rate limit handling, and non-blocking cancellation.

---

## 2. Component Hierarchy

The system is structured into five cohesive subsystems under `include/arn/core/`:

```text
arn::core
│
├── Agent Layer (arn/core/agent/)
│   └── AgentSession, AgentConfig
│
├── Provider Layer (arn/core/provider/)
│   ├── IModelProvider
│   ├── GeminiProvider
│   ├── DeepSeekProvider
│   └── OpenRouterProvider
│
├── Tool Layer (arn/core/tool/)
│   ├── ITool, ToolDefinition, ToolResult, ToolContext
│   └── ToolRegistry
│
├── Confirmation Layer (arn/core/confirmation/)
│   ├── ConfirmationRequest, IConfirmationHandler, ConfirmationFn
│   └── ConfirmationGate
│
└── Networking Layer (arn/core/net/)
    ├── http_client (retry, backoff, streaming POST)
    ├── sse_decoder (incremental event parsing)
    └── model_parser (model catalog parsing)
```

---

## 3. Orchestration & Data Flow

When an application calls `AgentSession::prompt(...)`, ARN Core manages the interaction loop between the model provider, the tool registry, and the confirmation gate:

```mermaid
sequenceDiagram
    autonumber
    actor App as Host Application
    participant Session as AgentSession
    participant Prov as IModelProvider
    participant Tool as ToolRegistry / ITool
    participant Gate as ConfirmationHandler / Gate

    App->>Session: prompt("Calculate 42 * 1337", callbacks)
    Session->>Prov: trim_history(max_history_entries)
    Session->>Prov: start_turn(prompt, tools, callbacks)
    Prov-->>Session: ModelTurn (ok=true, tool_calls=[calc])
    
    loop While tool_calls is not empty
        Session->>App: on_progress("Running tool: calc")
        opt If tool requires confirmation
            Session->>Gate: confirm(ConfirmationRequest)
            Gate-->>Session: approved (true/false)
        end
        Session->>Tool: execute(arguments, context)
        Tool-->>Session: ToolResult
        Session->>Prov: continue_turn(tool_responses, tools, callbacks)
        Prov-->>Session: ModelTurn (text or next tool_calls)
    end

    Session-->>App: ApiResult (ok=true, text="Result is 56154")
```

### Turn Loop Lifecycle
1. **History Pruning**: Before each turn, `AgentSession` calls `provider->trim_history(config.max_history_entries)` to keep context length within limits.
2. **Turn Initiation**: `provider->start_turn(...)` serializes the prompt, active system instructions, and tool definitions into the provider's specific wire format, dispatching a streaming HTTP request.
3. **Streaming & Delta Dispatch**: As SSE chunks arrive from the server, tokens are forwarded in real time to the caller's `on_text` callback.
4. **Tool Call Detection**: If the model response concludes with function calls instead of pure text, the provider populates `ModelTurn::tool_calls`.
5. **Execution & Confirmation**: `AgentSession` iterates through the requested tool calls:
   - If the tool requires confirmation, the registered `ConfirmationFn` is invoked.
   - The tool executes and yields a `ToolResult`.
6. **Turn Continuation**: Tool results are fed back to `provider->continue_turn(...)`. This cycle repeats up to `config.max_tool_rounds` (default 12) to prevent infinite loops.
7. **Completion**: When the model finishes without requesting further tools, the final text is returned in `ApiResult`.

---

## 4. Subsystems in Detail

### Subsystem 1: Agent Layer (`AgentSession`)
- **Header**: [`include/arn/core/agent/agent_session.hpp`](../include/arn/core/agent/agent_session.hpp)
- The high-level orchestrator. Holds the active configuration (`AgentConfig`), the tool registry (`ToolRegistry`), the confirmation callback, the active provider reference, and the **conversation history** (`std::vector<ChatMessage>`) for stateless providers.
- Each turn sends the complete history through `IChatModel`, appends the assistant message, runs tools, and appends their results. A failed or cancelled prompt rolls the history back to its state before the prompt.
- Uses a short state lock for settings and a separate turn lock that serializes turns (and with them the history), while exposing lock-free request cancellation via `active_provider_`.
- **Stored history vs. request context (Stage 4):**
  - `max_history_entries` is the retention limit of the stored history;
  - `ContextBuilder` chooses, per request, the newest whole turns that fit the token budget (`AgentConfig::context`);
  - the history is saved and restored through `IConversationStore`, with disk I/O outside every session lock.

### Subsystem 1a: Context and Persistence (`ContextManager`, `ContextBuilder`, `IConversationStore`)
- **Headers**: [`context/context_manager.hpp`](../include/arn/core/context/context_manager.hpp), [`context/token_estimator.hpp`](../include/arn/core/context/token_estimator.hpp), [`persistence/conversation_store.hpp`](../include/arn/core/persistence/conversation_store.hpp)
- **`ContextManager::select()`** is a pure function of the configuration, the system instruction, the tools and the history. It returns the first message of the suffix to send, or `context_overflow`. It never mutates the history and never repairs it.
- **`ContextBuilder::build()`** wraps the selection in a `ChatRequest`. The request holds spans into the history, so messages are not copied.
- **`ITokenEstimator`** is pluggable. The default `HeuristicTokenEstimator` is a documented, conservative estimate; there is no tokenizer dependency.
- **`JsonFileConversationStore`** writes one versioned JSON file per conversation:
  - writes are atomic (temporary file, flush, rename);
  - IDs are validated, so they cannot escape the directory;
  - loading is fully validated.

  Credentials are not part of the stored model. See [context.md](context.md) and [persistence.md](persistence.md).

### Subsystem 2: Model and Provider Layer (`IChatModel`, `ChatModelProvider`)
- **Headers**: [`model/chat_model.hpp`](../include/arn/core/model/chat_model.hpp) (provider-neutral `ChatMessage`, `ChatRequest`, `ChatResponse`, `IChatModel`), [`provider/chat_model_provider.hpp`](../include/arn/core/provider/chat_model_provider.hpp), [`provider/model_provider.hpp`](../include/arn/core/provider/model_provider.hpp) (older `IModelProvider`).
- Providers are **stateless translators**: each implements `ChatModelProvider::complete()`, mapping a neutral request to its wire format and the answer back. They hold no conversation, only their HTTP client, configuration and model catalog.
- The older stateful `IModelProvider` API (`start_turn`, `continue_turn`, ...) is a compatibility adapter in `ChatModelProvider`. See [chat-model.md](chat-model.md).
- Standard implementations:
  - `GeminiProvider`: Google Gemini REST API (`streamGenerateContent`).
  - `DeepSeekProvider`: DeepSeek OpenAI-compatible chat API.
  - `OpenRouterProvider`: OpenRouter gateway supporting hundreds of LLMs with automatic tool capability detection.

### Subsystem 2a: Providers, Routing and Resources (Stage 6)
- **Headers:** [`routing/provider_registry.hpp`](../include/arn/core/routing/provider_registry.hpp), [`routing/model_router.hpp`](../include/arn/core/routing/model_router.hpp), [`system/resource_probe.hpp`](../include/arn/core/system/resource_probe.hpp)
- **`ProviderRegistry`:**
  - registers any `IChatModel` under a stable ID, together with the models declared for it (`ModelInfo`: every unknown field optional);
  - keeps API keys private and adds them per provider in `chat()`;
  - has no built-in catalog;
  - contacts the network only in an explicit `refresh_models()`.
- **`ModelRouter`** ranks models by a `RoutingPolicy`:
  - preferred model, fallbacks and provider priority;
  - local, cloud or any;
  - required capabilities and minimum context window;
  - optional resource check.
- **`RoutedChatModel`** is a `ChatModelProvider`, so AgentSession uses it unchanged.
  - It reuses the providers' own HTTP code and keeps streaming, `Usage`, `FinishReason`, `ProviderData` and cancellation.
  - It falls back only after transient or availability errors, and never after cancellation or streamed output.
- **`probe_system_resources()`** reports RAM, CPUs and GPUs on request, without threads. `assess_local_model()` gives a rough fit verdict.
- See [routing.md](routing.md) and [resource-probe.md](resource-probe.md).

### Subsystem 3: Tool Layer (`ToolRegistry`, `ITool`, `ToolPolicy`, `execute_tool_call`)
- **Stage 5:** tools declare `ToolPermissions` (read, write, execute, network, external effects). The application's trusted `ToolPolicy` decides allow, ask or deny.
- `execute_tool_call()` is the single execution path for AgentSession and AgentRuntime:
  1. arguments and schema;
  2. lookup;
  3. policy;
  4. confirmation bound to the exact call;
  5. cancellation;
  6. execution;
  7. a structured outcome.

  Calls are never retried. This is a policy mechanism, not a sandbox. See [tool-safety.md](tool-safety.md).
- Coding-specific parts (standard agents, the four-stage orchestrator) live in the optional coding module. See [coding-module.md](coding-module.md).
- **Headers**: [`include/arn/core/tool/tool.hpp`](../include/arn/core/tool/tool.hpp), [`include/arn/core/tool/tool_registry.hpp`](../include/arn/core/tool/tool_registry.hpp)
- `ITool` defines a tool's contract: name, description, JSON Schema for parameters, confirmation requirement, and `execute()` method.
- `ToolRegistry` aggregates tools, produces model-ready JSON declarations via `definitions_json()`, and safely dispatches execution requests by name.

### Subsystem 4: Confirmation Layer (`ConfirmationGate`)
- **Headers**: [`include/arn/core/confirmation/confirmation_request.hpp`](../include/arn/core/confirmation/confirmation_request.hpp), [`include/arn/core/confirmation/confirmation_gate.hpp`](../include/arn/core/confirmation/confirmation_gate.hpp)
- Bridges synchronous tool execution threads with asynchronous human-approval workflows (terminal prompts, GUI popups, or external webhooks).
- Generates unguessable token nonces, blocking worker threads with timeouts until the approval is submitted via `ConfirmationGate::answer()`.

### Subsystem 5: Networking Layer (`arn::core::net`)
- **Headers**: [`include/arn/core/net/http_client.hpp`](../include/arn/core/net/http_client.hpp), [`include/arn/core/net/sse_decoder.hpp`](../include/arn/core/net/sse_decoder.hpp)
- Handles HTTP transport via `cpp-httplib` with built-in TLS/OpenSSL support.
- Implements exponential backoff with jitter and respects `Retry-After` HTTP headers.
- Guarantees streaming replay safety: once an SSE event payload has reached the consumer, transport retries are suppressed to prevent duplicate text output.

---

## 5. Concurrency & Lifetime Model

| Object | Ownership / Lifetime | Thread-Safety Guarantees |
|---|---|---|
| `AgentSession` | Movable, non-copyable. Owned by host application. | Settings getters/setters use a short internal lock and never wait for an in-flight prompt (changes apply to the next prompt). Calls that touch provider state (`prompt`, `reset_session`, `session_entries`, `model_capabilities`, `set_provider`, `configure_provider`) are serialized per session. `cancel_active_request()` is safe to invoke concurrently from any thread. |
| `ToolRegistry` | Shared via `std::shared_ptr<const ToolRegistry>`. | Immutable once attached to a session during prompt execution. Thread-safe for concurrent read access across sessions. |
| `ITool` | Stored as `std::shared_ptr<ITool>` in `ToolRegistry`. | `execute()` must be re-entrant if shared among concurrent sessions. |
| `IModelProvider` | May be owned by `AgentSession` or passed as non-owning pointer. | Single-session usage recommended. Mutex-protected within session turns. |
| `ConfirmationGate` | Owned by host application or tool. | Fully thread-safe. Multiple threads can wait and answer concurrently. |

### Concurrency Design for Cancellation
When a long-running prompt or tool is executing:
1. `AgentSession::prompt(...)` sets an internal atomic pointer `active_provider_`.
2. A separate UI or signal-handling thread calls `session.cancel_active_request()`.
3. `cancel_active_request()` reads `active_provider_.load(std::memory_order_acquire)` and signals the active provider's HTTP socket and cancellation flag without attempting to acquire the session lock.
4. The worker thread detects cancellation, stops streaming, and returns `ApiResult{ .ok = false, .cancelled = true }`.

---

## 6. Security Model & Responsibilities

ARN Core intentionally defines a clear separation of concerns between library and application:

| Responsibility | ARN Core (`arn::core`) | Consuming Application (e.g. ARN CLI, Custom UI) |
|---|---|---|
| Tool execution hooks | Dispatches arguments to `ITool::execute()` | Validates arguments, sanitizes file paths, checks permissions |
| Confirmation primitives | Generates tokens, blocks worker threads, coordinates answers | Renders confirmation UI, shows diffs, prompts user |
| Operating System interaction | None | Executes processes, sandboxes commands, manages chroot/jail |
| Secrets & API Keys | Stores keys in memory for active session requests | Retrieves keys from environment/keyrings, avoids persistent disk leakage |

> [!WARNING]
> ARN Core does not restrict filesystem access or command execution. If you expose tools that interact with the local operating system, your `ITool` implementations MUST sanitize input and require human confirmation via `ConfirmationRequest`.
