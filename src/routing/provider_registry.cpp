#include "arn/core/routing/provider_registry.hpp"

#include "arn/core/provider/model_provider.hpp"
#include "providers/provider_utils.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <set>
#include <utility>

namespace arn::core {

namespace {

ProviderInfo info_of(const ProviderRegistration& registration) {
    return ProviderInfo{.id = registration.id,
                        .display_name = registration.display_name,
                        .location = registration.location,
                        .model_count = registration.models.size(),
                        .has_credentials = !registration.api_key.empty()};
}

// Fills the registry-owned fields of a declared model.
ModelInfo normalized(ModelInfo model, const ProviderRegistration& registration) {
    model.provider_id = registration.id;
    if (model.location == ModelLocation::unknown)
        model.location = registration.location;
    if (!model.metadata.is_object())
        model.metadata = nlohmann::json::object();
    return model;
}

Result<void> check_models(const std::vector<ModelInfo>& models) {
    std::set<std::string_view> seen;
    for (const auto& model : models) {
        if (model.id.empty())
            return fail(ErrorCode::invalid_argument, "A declared model has an empty ID.");
        if (!seen.insert(model.id).second)
            return fail(ErrorCode::invalid_argument, "Model '" + model.id + "' is declared twice.");
    }
    return {};
}

Error unknown_provider(std::string_view id) {
    return make_error(ErrorCode::not_found, "No provider is registered with ID '" + std::string(id) + "'.");
}

} // namespace

Result<void> validate_provider_id(std::string_view id) {
    if (id.empty() || id.size() > 64)
        return fail(ErrorCode::invalid_argument, "A provider ID must have 1 to 64 characters.");
    for (const char c : id) {
        const auto u = static_cast<unsigned char>(c);
        if (!(u < 0x80 && std::isalnum(u)) && c != '.' && c != '_' && c != '-')
            return fail(ErrorCode::invalid_argument,
                        "A provider ID may only contain letters, digits, '.', '_' and '-'.");
    }
    return {};
}

std::vector<const ProviderRegistry::Entry*> ProviderRegistry::ordered() const {
    std::vector<const Entry*> out;
    out.reserve(entries_.size());
    for (const auto& [id, entry] : entries_)
        out.push_back(&entry);
    std::ranges::sort(out, {}, &Entry::order);
    return out;
}

Result<void> ProviderRegistry::add(ProviderRegistration registration) {
    if (auto valid = validate_provider_id(registration.id); !valid)
        return valid;
    if (!registration.model)
        return fail(ErrorCode::invalid_argument, "Provider '" + registration.id + "' has no model endpoint.");
    if (auto valid = check_models(registration.models); !valid)
        return fail(ErrorCode::invalid_argument, "Provider '" + registration.id + "': " + valid.error().message);
    for (auto& model : registration.models)
        model = normalized(std::move(model), registration);

    std::lock_guard lock(mutex_);
    if (entries_.contains(registration.id))
        return fail(ErrorCode::invalid_argument, "A provider with ID '" + registration.id + "' is already registered.");
    const std::string id = registration.id;
    entries_.emplace(id, Entry{.order = next_order_++, .registration = std::move(registration)});
    snapshot_.reset();
    return {};
}

Result<void> ProviderRegistry::remove(std::string_view provider_id) {
    std::lock_guard lock(mutex_);
    const auto it = entries_.find(provider_id);
    if (it == entries_.end())
        return fail(unknown_provider(provider_id));
    entries_.erase(it);
    snapshot_.reset();
    return {};
}

std::shared_ptr<IChatModel> ProviderRegistry::find(std::string_view provider_id) const {
    std::lock_guard lock(mutex_);
    const auto it = entries_.find(provider_id);
    return it == entries_.end() ? nullptr : it->second.registration.model;
}

std::optional<ProviderInfo> ProviderRegistry::provider(std::string_view provider_id) const {
    std::lock_guard lock(mutex_);
    const auto it = entries_.find(provider_id);
    if (it == entries_.end())
        return std::nullopt;
    return info_of(it->second.registration);
}

std::vector<ProviderInfo> ProviderRegistry::providers() const {
    std::lock_guard lock(mutex_);
    std::vector<ProviderInfo> out;
    for (const Entry* entry : ordered())
        out.push_back(info_of(entry->registration));
    return out;
}

Result<std::vector<ModelInfo>> ProviderRegistry::models(std::string_view provider_id) const {
    std::lock_guard lock(mutex_);
    const auto it = entries_.find(provider_id);
    if (it == entries_.end())
        return fail(unknown_provider(provider_id));
    return it->second.registration.models;
}

std::vector<ModelInfo> ProviderRegistry::all_models() const {
    return *model_snapshot();
}

std::shared_ptr<const std::vector<ModelInfo>> ProviderRegistry::model_snapshot() const {
    std::lock_guard lock(mutex_);
    if (!snapshot_) {
        auto models = std::make_shared<std::vector<ModelInfo>>();
        for (const Entry* entry : ordered())
            models->insert(models->end(), entry->registration.models.begin(), entry->registration.models.end());
        snapshot_ = std::move(models);
    }
    return snapshot_;
}

std::optional<ModelInfo> ProviderRegistry::find_model(std::string_view provider_id, std::string_view model_id) const {
    std::lock_guard lock(mutex_);
    const auto it = entries_.find(provider_id);
    if (it == entries_.end())
        return std::nullopt;
    for (const auto& model : it->second.registration.models)
        if (model.id == model_id)
            return model;
    return std::nullopt;
}

Result<void> ProviderRegistry::set_models(std::string_view provider_id, std::vector<ModelInfo> models) {
    if (auto valid = check_models(models); !valid)
        return valid;
    std::lock_guard lock(mutex_);
    const auto it = entries_.find(provider_id);
    if (it == entries_.end())
        return fail(unknown_provider(provider_id));
    for (auto& model : models)
        model = normalized(std::move(model), it->second.registration);
    it->second.registration.models = std::move(models);
    snapshot_.reset();
    return {};
}

Result<std::size_t> ProviderRegistry::refresh_models(std::string_view provider_id, std::stop_token stop) {
    std::shared_ptr<IChatModel> model;
    std::string key;
    {
        std::lock_guard lock(mutex_);
        const auto it = entries_.find(provider_id);
        if (it == entries_.end())
            return fail(unknown_provider(provider_id));
        model = it->second.registration.model;
        key = it->second.registration.api_key;
    }
    auto* lister = dynamic_cast<IModelProvider*>(model.get());
    if (!lister)
        return fail(ErrorCode::invalid_configuration,
                    "Provider '" + std::string(provider_id) + "' cannot list its models; declare them instead.");

    // The only network access in the registry, made on request, without the lock.
    std::atomic_bool cancel{false};
    std::stop_callback on_stop(stop, [&] {
        cancel.store(true);
        lister->cancel_active_request();
    });
    ApiResult listed = lister->list_models(key, &cancel);
    if (cancel.load())
        return fail(ErrorCode::canceled, "Request cancelled.");
    if (!listed.ok) {
        Error error = listed.error ? std::move(*listed.error)
                                   : make_error(ErrorCode::provider_error, std::move(listed.message));
        if (!key.empty())
            error.message = detail::redact_secret(std::move(error.message), key);
        return fail(std::move(error));
    }

    // Provider code runs without the registry lock (it may call back into the
    // registry). Only facts the provider reported: its catalog's context window.
    std::vector<std::pair<std::string, std::optional<std::size_t>>> reported;
    reported.reserve(listed.models.size());
    {
        std::set<std::string_view> seen;
        for (const auto& id : listed.models) {
            if (id.empty() || !seen.insert(id).second)
                continue;
            reported.emplace_back(id, lister->model_capabilities(id).context_window);
        }
    }

    std::lock_guard lock(mutex_);
    const auto it = entries_.find(provider_id);
    if (it == entries_.end() || it->second.registration.model != model)
        return fail(ErrorCode::not_found, "Provider '" + std::string(provider_id) + "' was removed or replaced.");
    auto& registration = it->second.registration;
    std::vector<ModelInfo> refreshed;
    refreshed.reserve(reported.size());
    for (auto& [id, context_window] : reported) {
        const auto previous = std::ranges::find(registration.models, id, &ModelInfo::id);
        ModelInfo info = previous != registration.models.end() ? *previous : ModelInfo{.id = id};
        if (!info.context_window)
            info.context_window = context_window;
        refreshed.push_back(normalized(std::move(info), registration));
    }
    registration.models = std::move(refreshed);
    snapshot_.reset();
    return registration.models.size();
}

Result<ChatResponse> ProviderRegistry::chat(std::string_view provider_id, ChatRequest request,
                                            const StreamCallbacks& callbacks, std::stop_token stop) const {
    std::shared_ptr<IChatModel> model;
    std::string key;
    {
        std::lock_guard lock(mutex_);
        const auto it = entries_.find(provider_id);
        if (it == entries_.end())
            return fail(unknown_provider(provider_id));
        model = it->second.registration.model;
        key = it->second.registration.api_key;
    }
    // This provider's key only; never the caller's key for another provider.
    request.api_key = key;
    auto result = model->chat(request, callbacks, std::move(stop));
    // Built-in providers already keep keys out of errors; a third-party model
    // might not, so the registry removes the key it handed out.
    if (!result && !key.empty())
        result.error().message = detail::redact_secret(std::move(result.error().message), key);
    return result;
}

std::size_t ProviderRegistry::size() const {
    std::lock_guard lock(mutex_);
    return entries_.size();
}

bool ProviderRegistry::empty() const {
    return size() == 0;
}

} // namespace arn::core
