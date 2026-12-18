# Providers, Model Routing and Fallback

Headers:
- `arn/core/routing/model_info.hpp`: `ModelInfo`, `ModelLocation`, `ModelResourceRequirements`
- `arn/core/routing/provider_registry.hpp`: `ProviderRegistry`
- `arn/core/routing/model_router.hpp`: `RoutingPolicy`, `ModelRouter`, `fallback_allowed()`, `RoutedChatModel`

Three independent pieces:

| Piece | What it does | What it never does |
|---|---|---|
| `ProviderRegistry` | Holds the providers the application registers, their declared models and their API keys | Contact the network on its own; contain a built-in list of models |
| `ModelRouter` | Ranks the registered models for one request by a `RoutingPolicy` | Send requests |
| `RoutedChatModel` | An `IChatModel` that sends each request to the best candidate and falls back under strict rules | Duplicate HTTP logic; copy history; retry after cancellation or after streamed output |

The Resource Probe ([resource-probe.md](resource-probe.md)) is separate. The router uses its data only when the application passes it in.

## 1. ModelInfo

```cpp
struct ModelInfo {
    std::string id;                                // as the provider expects it ("qwen2.5:7b")
    std::string display_name;
    std::string provider_id;                       // filled in by the registry
    ModelLocation location;                        // unknown, cloud, local
    std::optional<std::size_t> context_window;
    std::optional<bool> supports_streaming, supports_tools, supports_system_instruction;
    std::vector<std::string> capabilities;         // your tags: "vision", "code", ...
    std::optional<ModelResourceRequirements> resources; // weights_bytes, memory_bytes, gpu_memory_bytes, parameter_count
    nlohmann::json metadata;                       // anything else; never credentials
};
```

- **Unknown stays unset.** ARN Core does not invent metadata and has no table of model sizes or capabilities.
- **Sources:** the application, a catalog it chose, or the provider's own model listing (`refresh_models()`).

## 2. ProviderRegistry

```cpp
auto registry = std::make_shared<arn::core::ProviderRegistry>();

// A local server (Ollama / llama.cpp, OpenAI-compatible API).
(void)registry->add({
    .id = "ollama",
    .model = std::make_shared<arn::core::LocalInferenceProvider>(arn::core::ollama_config()),
    .location = arn::core::ModelLocation::local,
    .models = {{.id = "qwen2.5:7b", .context_window = 32768, .supports_tools = true,
                .resources = arn::core::ModelResourceRequirements{.weights_bytes = 4'700'000'000}}},
});

// A cloud provider. The key stays inside the registry.
(void)registry->add({
    .id = "deepseek",
    .model = std::make_shared<arn::core::DeepSeekProvider>(),
    .location = arn::core::ModelLocation::cloud,
    .api_key = deepseek_key,
    .models = {{.id = "deepseek-chat", .supports_tools = true}},
});

// Your own model: any IChatModel implementation.
(void)registry->add({.id = "my-model", .model = std::make_shared<MyChatModel>(),
                     .location = arn::core::ModelLocation::local, .models = {{.id = "default"}}});
```

| Function | Purpose |
|---|---|
| `add()` / `remove()` | Register or unregister a provider. `invalid_argument` for an invalid or duplicate ID (`[A-Za-z0-9._-]`, 1–64 characters), a null model, or repeated model IDs. `not_found` for an unknown provider. |
| `find(id)`, `provider(id)`, `providers()` | Lookups. `ProviderInfo` reports `has_credentials`, never the key. |
| `models(id)`, `all_models()`, `find_model(provider, model)`, `set_models()` | Declared models. |
| `refresh_models(id, stop)` | **The only network call.** Asks the provider for its models through `IModelProvider::list_models()` (all built-in providers support it). Stores only what was reported: the IDs and the catalog's context window; tool and streaming support stay unknown. |
| `chat(id, request, callbacks, stop)` | Sends a request to one provider with **that provider's** key. The caller's `api_key` is replaced, so a key never reaches another provider. |

- **Thread safety:** the registry is thread-safe, and providers are called without its lock held.
- **Independence:** every registry is independent; there is no global one.

## 3. RoutingPolicy and ModelRouter

```cpp
struct RoutingPolicy {
    std::optional<ModelRef> preferred_model;          // {provider_id, model_id}
    std::vector<ModelRef> fallback_models;            // tried in order
    std::vector<std::string> preferred_providers;     // priority among providers
    LocationFilter location{any};                     // any, local_only, cloud_only
    bool required_tools{false};                       // also implied by a request with tools
    bool required_streaming{false};
    std::vector<std::string> required_capabilities;   // ModelInfo::capabilities tags
    std::optional<std::size_t> min_context_window;
    bool require_known_capabilities{false};           // unknown values exclude a model
    bool allow_automatic_candidates{false};           // also consider every other model
    std::size_t max_attempts{3};                      // models tried per request
    bool fallback_on_context_overflow{false};
    std::optional<SystemResources> resources;         // from probe_system_resources()
    bool skip_insufficient_local_models{true};
};
```

**Candidate order:**
1. the model named in the request (`ChatRequest::model`, unless it is `""` or `"auto"`);
2. `preferred_model`;
3. `fallback_models` in order;
4. only when `allow_automatic_candidates` is set, or when no model is named at all: every declared model, ordered by `preferred_providers`, then by registration order.

**Naming a model** in a request: an exact model ID, or `"<provider_id>/<model_id>"`. For example, `"openrouter/meta-llama/llama-3.1-8b-instruct"` splits at the first `/` that follows a registered provider ID. An undeclared model of a registered provider can be named explicitly, which is how custom endpoints are used.

**Excluded models.** A model is excluded, with a reason recorded in `RoutePlan::rejected`, when:
- its location does not match the filter; an unknown location never passes `local_only` or `cloud_only`;
- it is known not to support a required feature: tools, streaming or a capability tag;
- its known context window is too small;
- with `resources` set, it is a local model assessed `insufficient_resources`.

Unknown values exclude a model only with `require_known_capabilities`.

**No eligible model:** `ErrorCode::model_unavailable` (new, 22), with the reasons in the message.

## 4. RoutedChatModel and fallback

```cpp
arn::core::RoutingPolicy policy{
    .preferred_model = arn::core::ModelRef{"ollama", "qwen2.5:7b"},
    .fallback_models = {{"deepseek", "deepseek-chat"}},
};
auto router = std::make_shared<arn::core::RoutedChatModel>(registry, policy);

arn::core::AgentSession session({.system_instruction = "You are helpful."});
(void)session.configure_provider(router, "");  // no key here: the registry has them
session.select_model("auto");                  // or "deepseek/deepseek-chat"
auto answer = session.send("Hello", {.on_text = print, .on_progress = show_status});
```

**What passes through unchanged:**
- the request, except `model` and `api_key`; the history is a view and is never copied;
- streaming;
- `Usage`, `FinishReason` and `ProviderData` (Gemini signatures);
- cancellation: the stop token, `cancel_active_request()` and the older flag.

`last_route()` tells you which provider and model answered.

**Fallback happens only:**
- **after these errors** (`fallback_allowed()`): `network`, `timeout`, `rate_limited`, `provider_error`, `quota_exceeded`, `model_unavailable`, an HTTP 404 `invalid_request` (the model does not exist there), and `context_overflow` only with `fallback_on_context_overflow`;
- **before any text of the failed attempt reached the caller;**
- **while fewer than `max_attempts` models have been tried.**

**Fallback never happens after:**
- cancellation;
- authentication or permission errors;
- invalid requests or arguments;
- tool-argument or tool errors;
- `internal` errors;
- partial streaming.

In each of these cases the error is returned with its own code, so cancellation stays `canceled` and the root cause stays visible.

**When part of an answer counts as delivered.** A non-empty chunk counts as delivered once it has been handed to your `on_text`. It is marked before the call, because from then on ARN Core cannot take it back, whether or not your application displayed it, and even if your callback throws. After that point there is no fallback: a second model's answer would follow the first one's beginning. As a result:
- chunks are never repeated, and answers of two models are never mixed;
- empty chunks do not count;
- chunks of an attempt made without `on_text` reach nobody, so they do not prevent a fallback.

**Cancellation stays cancellation.** Once the request was stopped (stop token, flag or `cancel_active_request()`), the result is `canceled` and there is no fallback. This holds even if a model reports its interrupted stream as some other error, such as `network`.

**Keys stay redacted.** `ProviderRegistry::chat()` and `refresh_models()` remove the provider's key from error messages, including errors from third-party `IChatModel` implementations.

**Fallback never repeats tool calls.** A model answer only *requests* tools. `AgentSession` executes them after a successful answer, so a failed attempt has executed nothing. The next model then receives the same conversation, including tool results already recorded.

**Fallback is visible.** Each switch is reported through `on_progress` ("Model 'ollama/qwen2.5:7b' failed (network); falling back to 'deepseek/deepseek-chat'."). A final failure names the provider, the model and the earlier attempts.

Fallback changes the answering model, and with it quality, behavior, privacy (local → cloud) and cost. It happens only for models the policy names, or automatic candidates you explicitly allowed. Use `LocationFilter::local_only` when data must not leave the device.

## 5. Limitations

- **No built-in model catalog, price data or cost tracking.**
- **Capabilities from `refresh_models()`:** only the context window (OpenRouter) is reported. Declare tool support yourself, or leave it unknown.
- **Context windows:** the router does not estimate request size. Use `min_context_window`, or `ContextConfig` in AgentSession; with model `"auto"` there is no single model window for the session's budget.
- **One request at a time** per `RoutedChatModel` instance, like every `IChatModel`.
- **No health tracking or circuit breaker:** every request starts with the first candidate.
