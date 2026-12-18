/**
 * @file provider_registry.hpp
 * @brief Registration and lookup of model providers and their models.
 *
 * The registry is a mechanism, not a catalog: it knows only the providers the
 * application registers and the models they (or the application) declare. Any
 * IChatModel can be registered, including third-party implementations and
 * local endpoints. Nothing here contacts the network, except
 * refresh_models(), which does so only when called.
 *
 * Credentials: a registration's API key is kept inside the registry. No getter
 * returns it; chat() adds it to the request for that provider only.
 *
 * @code
 * arn::core::ProviderRegistry registry;
 * auto local = std::make_shared<arn::core::LocalInferenceProvider>(arn::core::ollama_config());
 * (void)registry.add({.id = "ollama", .model = local, .location = arn::core::ModelLocation::local,
 *                     .models = {{.id = "qwen2.5:7b", .context_window = 32768, .supports_tools = true}}});
 * (void)registry.add({.id = "deepseek", .model = std::make_shared<arn::core::DeepSeekProvider>(),
 *                     .location = arn::core::ModelLocation::cloud, .api_key = key,
 *                     .models = {{.id = "deepseek-chat"}}});
 * auto answer = registry.chat("ollama", {.model = "qwen2.5:7b", .messages = conversation});
 * @endcode
 */

#pragma once

#include "arn/core/error.hpp"
#include "arn/core/model/chat_model.hpp"
#include "arn/core/routing/model_info.hpp"

#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace arn::core {

/// What the application registers.
struct ProviderRegistration {
    /// Stable ID: 1-64 characters from [A-Za-z0-9._-].
    std::string id;
    /// The model endpoint. Shared: one provider object may also be used elsewhere,
    /// but IChatModel allows one call at a time per instance.
    std::shared_ptr<IChatModel> model;
    std::string display_name;
    /// Location of this provider's models unless a ModelInfo says otherwise.
    ModelLocation location{ModelLocation::unknown};
    /// Credential sent with requests to this provider only. Never exposed.
    std::string api_key;
    /// Models the application declares for this provider (may be empty).
    std::vector<ModelInfo> models;
};

/// Public, credential-free description of a registered provider.
struct ProviderInfo {
    std::string id;
    std::string display_name;
    ModelLocation location{ModelLocation::unknown};
    std::size_t model_count{0};
    /// True when an API key was registered (the key itself is never returned).
    bool has_credentials{false};
};

/**
 * @brief Thread-safe registry of providers and models.
 *
 * All member functions may be called concurrently. Lookups return copies of
 * small metadata and shared ownership of the IChatModel; chat() calls the
 * provider without holding the registry's lock.
 */
class ProviderRegistry {
public:
    ProviderRegistry() = default;
    ProviderRegistry(const ProviderRegistry&) = delete;
    ProviderRegistry& operator=(const ProviderRegistry&) = delete;

    /**
     * @brief Registers a provider.
     * @return ErrorCode::invalid_argument for an invalid or duplicate ID, a null
     *         model, or a declared model with an empty or repeated ID.
     */
    [[nodiscard]] Result<void> add(ProviderRegistration registration);
    /// ErrorCode::not_found when no provider has this ID.
    [[nodiscard]] Result<void> remove(std::string_view provider_id);

    /// The provider's model endpoint, or nullptr.
    [[nodiscard]] std::shared_ptr<IChatModel> find(std::string_view provider_id) const;
    [[nodiscard]] std::optional<ProviderInfo> provider(std::string_view provider_id) const;
    /// All providers, in registration order.
    [[nodiscard]] std::vector<ProviderInfo> providers() const;

    /// Models declared for one provider (ErrorCode::not_found for an unknown provider).
    [[nodiscard]] Result<std::vector<ModelInfo>> models(std::string_view provider_id) const;
    /// Every declared model, providers in registration order.
    [[nodiscard]] std::vector<ModelInfo> all_models() const;
    /// The same list without copying it: an immutable snapshot shared until the
    /// registry next changes (used by ModelRouter on every request).
    [[nodiscard]] std::shared_ptr<const std::vector<ModelInfo>> model_snapshot() const;
    [[nodiscard]] std::optional<ModelInfo> find_model(std::string_view provider_id, std::string_view model_id) const;
    /// Replaces a provider's declared models (provider_id and location are filled in).
    [[nodiscard]] Result<void> set_models(std::string_view provider_id, std::vector<ModelInfo> models);

    /**
     * @brief Asks the provider which models it offers and stores them.
     *
     * Works for providers that implement the model-listing API
     * (IModelProvider::list_models(); all built-in providers do). This is the
     * only call that contacts the network. Only facts the provider reported are
     * stored: the ID, the location of the registration, and the context window
     * when its catalog includes one; tool and streaming support stay unknown.
     * Models declared earlier with the same ID keep their metadata.
     * @return The number of models, or the provider's classified error;
     *         ErrorCode::invalid_configuration when the provider cannot list
     *         models.
     */
    [[nodiscard]] Result<std::size_t> refresh_models(std::string_view provider_id, std::stop_token stop = {});

    /**
     * @brief Sends `request` to one provider, adding its registered API key.
     *
     * The request's own api_key is replaced by the provider's (empty when none
     * was registered), so a key is never sent to another provider.
     * @return ErrorCode::not_found for an unknown provider, otherwise the
     *         provider's result unchanged.
     */
    [[nodiscard]] Result<ChatResponse> chat(std::string_view provider_id, ChatRequest request,
                                            const StreamCallbacks& callbacks = {}, std::stop_token stop = {}) const;

    [[nodiscard]] std::size_t size() const;
    [[nodiscard]] bool empty() const;

private:
    struct Entry {
        std::size_t order{0};
        ProviderRegistration registration;
    };
    mutable std::mutex mutex_;
    std::map<std::string, Entry, std::less<>> entries_;
    std::size_t next_order_{0};
    mutable std::shared_ptr<const std::vector<ModelInfo>> snapshot_; // reset on every change

    std::vector<const Entry*> ordered() const; // requires mutex_
};

/// ErrorCode::invalid_argument unless `id` is 1-64 characters from [A-Za-z0-9._-].
[[nodiscard]] Result<void> validate_provider_id(std::string_view id);

} // namespace arn::core
