#include "arn/core/routing/model_router.hpp"

#include <algorithm>
#include <limits>
#include <set>
#include <utility>

namespace arn::core {

namespace {

std::string label(const ModelInfo& model) {
    return model.provider_id + "/" + model.id;
}

std::string label(const ModelRef& ref) {
    return (ref.provider_id.empty() ? "*" : ref.provider_id) + "/" + ref.model_id;
}

bool is_auto(std::string_view model) {
    return model.empty() || model == "auto";
}

// Why `model` cannot serve this request, or nullopt when it can.
std::optional<std::string> ineligible(const ModelInfo& model, const RoutingPolicy& policy, bool has_tools) {
    switch (policy.location) {
    case LocationFilter::local_only:
        if (model.location != ModelLocation::local)
            return model.location == ModelLocation::unknown ? "location unknown (local only)" : "not local";
        break;
    case LocationFilter::cloud_only:
        if (model.location != ModelLocation::cloud)
            return model.location == ModelLocation::unknown ? "location unknown (cloud only)" : "not a cloud model";
        break;
    case LocationFilter::any:
        break;
    }
    const auto require = [&](const std::optional<bool>& known, const char* what) -> std::optional<std::string> {
        if (known && !*known)
            return std::string("does not support ") + what;
        if (!known && policy.require_known_capabilities)
            return std::string(what) + " support unknown";
        return std::nullopt;
    };
    if (policy.required_tools || has_tools) {
        if (auto reason = require(model.supports_tools, "tool calling"))
            return reason;
    }
    if (policy.required_streaming) {
        if (auto reason = require(model.supports_streaming, "streaming"))
            return reason;
    }
    for (const auto& capability : policy.required_capabilities) {
        if (std::ranges::find(model.capabilities, capability) != model.capabilities.end())
            continue;
        if (!model.capabilities.empty() || policy.require_known_capabilities)
            return "missing capability '" + capability + "'";
    }
    if (policy.min_context_window) {
        if (model.context_window && *model.context_window < *policy.min_context_window)
            return "context window " + std::to_string(*model.context_window) + " < " +
                   std::to_string(*policy.min_context_window);
        if (!model.context_window && policy.require_known_capabilities)
            return "context window unknown";
    }
    if (policy.resources && policy.skip_insufficient_local_models && model.location == ModelLocation::local &&
        model.resources) {
        const auto assessment = assess_local_model(*model.resources, *policy.resources);
        if (assessment.fit == ModelFit::insufficient_resources)
            return "insufficient resources: " + assessment.reason;
    }
    return std::nullopt;
}

} // namespace

bool fallback_allowed(const Error& error, bool on_context_overflow) noexcept {
    switch (error.code) {
    case ErrorCode::network:
    case ErrorCode::timeout:
    case ErrorCode::rate_limited:
    case ErrorCode::provider_error:
    case ErrorCode::quota_exceeded:
    case ErrorCode::model_unavailable:
        return true;
    case ErrorCode::invalid_request:
        return error.http_status == 404; // the model does not exist there
    case ErrorCode::context_overflow:
        return on_context_overflow;
    default:
        return false;
    }
}

ModelRouter::ModelRouter(std::shared_ptr<const ProviderRegistry> registry) : registry_(std::move(registry)) {}

Result<RoutePlan> ModelRouter::plan(const RoutingPolicy& policy, const RouteRequest& request) const {
    if (!registry_)
        return fail(ErrorCode::invalid_configuration, "The router has no provider registry.");
    if (policy.max_attempts == 0)
        return fail(ErrorCode::invalid_argument, "RoutingPolicy::max_attempts must be at least 1.");
    for (const auto& ref : policy.fallback_models)
        if (ref.model_id.empty())
            return fail(ErrorCode::invalid_argument, "A fallback model has an empty model ID.");
    if (policy.preferred_model && policy.preferred_model->model_id.empty())
        return fail(ErrorCode::invalid_argument, "The preferred model has an empty model ID.");

    // Providers by priority: preferred_providers first, then registration order.
    const auto providers = registry_->providers();
    const auto rank = [&](std::string_view provider_id) {
        const auto preferred = std::ranges::find(policy.preferred_providers, provider_id);
        if (preferred != policy.preferred_providers.end())
            return static_cast<std::size_t>(preferred - policy.preferred_providers.begin());
        const auto registered = std::ranges::find(providers, provider_id, &ProviderInfo::id);
        return policy.preferred_providers.size() + static_cast<std::size_t>(registered - providers.begin());
    };
    // Pointers into the registry's shared snapshot: nothing is copied except
    // the candidates returned.
    const auto snapshot = registry_->model_snapshot();
    std::vector<const ModelInfo*> models;
    models.reserve(snapshot->size());
    for (const auto& model : *snapshot)
        models.push_back(&model);
    if (!policy.preferred_providers.empty())
        std::ranges::stable_sort(models, {}, [&](const ModelInfo* model) { return rank(model->provider_id); });

    // A named model: declared metadata when available; otherwise (explicitly
    // named but undeclared, e.g. a custom endpoint) the provider's location only.
    const auto resolve = [&](const ModelRef& ref) -> std::optional<ModelInfo> {
        if (ref.provider_id.empty()) {
            const auto found = std::ranges::find_if(models, [&](const ModelInfo* m) { return m->id == ref.model_id; });
            if (found == models.end())
                return std::nullopt;
            return **found;
        }
        const auto provider = std::ranges::find(providers, ref.provider_id, &ProviderInfo::id);
        if (provider == providers.end())
            return std::nullopt;
        const auto found = std::ranges::find_if(models, [&](const ModelInfo* model) {
            return model->provider_id == ref.provider_id && model->id == ref.model_id;
        });
        if (found != models.end())
            return **found;
        return ModelInfo{.id = ref.model_id, .provider_id = ref.provider_id, .location = provider->location};
    };

    std::vector<ModelRef> named;
    if (!is_auto(request.model)) {
        const std::string requested(request.model);
        ModelRef explicit_ref{.provider_id = {}, .model_id = requested};
        if (std::ranges::none_of(models, [&](const ModelInfo* m) { return m->id == requested; })) {
            // "<provider>/<model>": the provider ID is a prefix up to a '/'.
            for (const auto& provider : providers) {
                if (requested.size() > provider.id.size() + 1 && requested.starts_with(provider.id) &&
                    requested[provider.id.size()] == '/') {
                    explicit_ref = {provider.id, requested.substr(provider.id.size() + 1)};
                    break;
                }
            }
        }
        named.push_back(std::move(explicit_ref));
    }
    if (policy.preferred_model)
        named.push_back(*policy.preferred_model);
    named.insert(named.end(), policy.fallback_models.begin(), policy.fallback_models.end());

    RoutePlan plan;
    // Small lists: a linear duplicate check instead of a node-based set. The
    // keys are copied (named models may be temporaries); short IDs fit in the
    // string's small buffer.
    std::vector<std::pair<std::string, std::string>> seen;
    seen.reserve(models.size() + named.size());
    const auto consider = [&](const ModelInfo& model) {
        if (std::ranges::any_of(seen, [&](const auto& key) {
                return key.first == model.provider_id && key.second == model.id;
            }))
            return;
        seen.emplace_back(model.provider_id, model.id);
        if (auto reason = ineligible(model, policy, request.has_tools))
            plan.rejected.push_back({{model.provider_id, model.id}, std::move(*reason)});
        else
            plan.candidates.push_back({model});
    };
    for (const auto& ref : named) {
        if (auto model = resolve(ref))
            consider(*model);
        else
            plan.rejected.push_back({ref, "not registered"});
    }
    if (policy.allow_automatic_candidates || named.empty()) {
        for (const ModelInfo* model : models)
            consider(*model);
    }

    if (plan.candidates.empty()) {
        std::string message = "No registered model satisfies the routing policy.";
        for (std::size_t i = 0; i < plan.rejected.size() && i < 8; ++i)
            message += (i == 0 ? " Rejected: " : "; ") + label(plan.rejected[i].model) + " (" +
                       plan.rejected[i].reason + ")";
        if (plan.rejected.empty())
            message += " No models are declared.";
        return fail(ErrorCode::model_unavailable, std::move(message));
    }
    return plan;
}

// ---- RoutedChatModel ------------------------------------------------------------------

RoutedChatModel::RoutedChatModel(std::shared_ptr<const ProviderRegistry> registry, RoutingPolicy policy)
    : router_(std::move(registry)), policy_(std::move(policy)) {}

void RoutedChatModel::set_policy(RoutingPolicy policy) {
    std::lock_guard lock(mutex_);
    policy_ = std::move(policy);
}

RoutingPolicy RoutedChatModel::policy() const {
    std::lock_guard lock(mutex_);
    return policy_;
}

std::optional<RouteRecord> RoutedChatModel::last_route() const {
    std::lock_guard lock(mutex_);
    return last_route_;
}

std::string RoutedChatModel::preferred_model(const std::vector<std::string>&) const {
    return "auto";
}

ModelCapabilities RoutedChatModel::model_capabilities(std::string_view model) const {
    ModelCapabilities capabilities;
    if (is_auto(model) || !router_.registry())
        return capabilities; // depends on the model chosen per request
    RoutingPolicy probe;
    probe.max_attempts = 1;
    auto plan = router_.plan(probe, {.model = model});
    if (!plan || plan->candidates.empty())
        return capabilities;
    const ModelInfo& info = plan->candidates.front().model;
    capabilities.supports_tools = info.supports_tools.value_or(true);
    capabilities.supports_streaming = info.supports_streaming.value_or(true);
    capabilities.supports_system_instruction = info.supports_system_instruction.value_or(true);
    capabilities.context_window = info.context_window;
    return capabilities;
}

ApiResult RoutedChatModel::list_models(const std::string&, const std::atomic_bool*) {
    ApiResult result;
    result.ok = true;
    result.message = "Models listed from the provider registry.";
    result.models.push_back("auto");
    if (router_.registry())
        for (const auto& model : router_.registry()->all_models())
            result.models.push_back(label(model));
    return result;
}

void RoutedChatModel::cancel_active_request() {
    std::lock_guard lock(mutex_);
    if (active_stop_)
        active_stop_->request_stop();
}

Result<ChatResponse> RoutedChatModel::complete(const ChatRequest& request, const GenerationSettings&,
                                               const StreamCallbacks& callbacks, const std::atomic_bool* cancel) {
    const RoutingPolicy policy = this->policy();
    auto plan = router_.plan(policy, {.model = request.model, .has_tools = !request.tools.empty()});
    if (!plan)
        return fail(std::move(plan.error()));

    // One stop source per request: cancel_active_request(), the caller's flag
    // and ChatModelProvider::chat()'s stop token all end up here.
    std::stop_source stop;
    {
        std::lock_guard lock(mutex_);
        active_stop_ = &stop;
    }
    struct Detach {
        RoutedChatModel& owner;
        ~Detach() {
            std::lock_guard lock(owner.mutex_);
            owner.active_stop_ = nullptr;
        }
    } detach{*this};
    const auto canceled = [&] {
        if (cancel && cancel->load())
            stop.request_stop();
        return stop.stop_requested();
    };

    const std::size_t limit = std::min(policy.max_attempts, plan->candidates.size());
    std::string earlier; // "provider/model: code; ..."
    const auto record = [&](const ModelInfo& model, std::size_t attempts) {
        std::lock_guard lock(mutex_);
        last_route_ = RouteRecord{model.provider_id, model.id, attempts};
    };

    for (std::size_t i = 0; i < limit; ++i) {
        const ModelInfo& model = plan->candidates[i].model;
        if (canceled())
            return fail(ErrorCode::canceled, "Request cancelled.");

        // "Delivered" = a non-empty chunk was handed to the application's
        // on_text. It is marked before the call: from that moment ARN Core
        // cannot take it back (whether the application displayed it, or its
        // callback threw), so a fallback would duplicate or mix answers.
        // Empty chunks carry nothing and do not count.
        bool streamed = false;
        StreamCallbacks inner;
        inner.on_progress = callbacks.on_progress;
        inner.on_text = [&](std::string_view delta) {
            if (callbacks.on_text) {
                streamed = streamed || !delta.empty();
                callbacks.on_text(delta);
            }
            (void)canceled(); // a flag set mid-stream stops the provider
        };
        ChatRequest routed = request; // views only: the history is not copied
        routed.model = model.id;
        auto result = router_.registry()->chat(model.provider_id, routed, inner, stop.get_token());
        record(model, i + 1);
        if (result)
            return result;

        Error error = std::move(result.error());
        // Never a fallback after cancellation, and cancellation stays
        // `canceled` even if the model reported its interrupted stream as,
        // for example, a network error.
        if (error.code == ErrorCode::canceled)
            return fail(std::move(error));
        if (canceled())
            return fail(ErrorCode::canceled, "Request cancelled.");
        const bool last = i + 1 >= limit;
        const bool allowed = fallback_allowed(error, policy.fallback_on_context_overflow);
        if (streamed || !allowed || last) {
            error.message = "Model '" + label(model) + "': " + error.message;
            if (streamed && allowed && !last)
                error.message += " (no fallback: part of the answer was already streamed)";
            if (!earlier.empty())
                error.message += " (earlier attempts: " + earlier + ")";
            return fail(std::move(error));
        }
        if (!earlier.empty())
            earlier += "; ";
        earlier += label(model) + ": " + std::string(to_string(error.code));
        if (callbacks.on_progress)
            callbacks.on_progress("Model '" + label(model) + "' failed (" + std::string(to_string(error.code)) +
                                  "); falling back to '" + label(plan->candidates[i + 1].model) + "'.");
    }
    return fail(ErrorCode::model_unavailable, "No model was tried."); // unreachable: limit >= 1
}

} // namespace arn::core
