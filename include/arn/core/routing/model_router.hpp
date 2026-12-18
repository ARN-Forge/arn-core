/**
 * @file model_router.hpp
 * @brief Choosing a model for a request (ModelRouter) and calling it with
 *        controlled fallback (RoutedChatModel).
 *
 * ModelRouter is pure selection: from the models in a ProviderRegistry and a
 * RoutingPolicy it produces an ordered list of candidates, with the reason
 * every other model was left out. It sends nothing.
 *
 * RoutedChatModel is an IChatModel (and a ChatModelProvider, so AgentSession
 * can use it like any built-in provider) that sends each request to the first
 * candidate and, only for the errors listed at fallback_allowed(), to the next
 * one. Fallback changes the answering model, and with it behavior, quality and
 * cost: it is off unless the policy names fallback models or allows automatic
 * candidates, it is limited by max_attempts, and every switch is reported
 * through StreamCallbacks::on_progress.
 *
 * @code
 * auto registry = std::make_shared<arn::core::ProviderRegistry>();
 * // ... registry->add(...) for each provider ...
 * arn::core::RoutingPolicy policy{
 *     .preferred_model = arn::core::ModelRef{"ollama", "qwen2.5:7b"},
 *     .fallback_models = {{"deepseek", "deepseek-chat"}},
 *     .required_tools = true};
 * auto router = std::make_shared<arn::core::RoutedChatModel>(registry, policy);
 * session.configure_provider(router, "");   // no key: the registry holds them
 * session.select_model("auto");             // or an explicit "provider/model"
 * @endcode
 */

#pragma once

#include "arn/core/error.hpp"
#include "arn/core/model/chat_model.hpp"
#include "arn/core/provider/chat_model_provider.hpp"
#include "arn/core/routing/model_info.hpp"
#include "arn/core/routing/provider_registry.hpp"
#include "arn/core/system/resource_probe.hpp"

#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace arn::core {

/// A model of a specific provider. An empty provider_id matches the model ID
/// under any provider (the first by provider priority).
struct ModelRef {
    std::string provider_id;
    std::string model_id;
};

/// Which models may be chosen at all.
enum class LocationFilter : std::uint8_t { any, local_only, cloud_only };

/**
 * @brief Simple routing configuration (trusted application settings).
 *
 * Candidate order: the explicitly requested model (ChatRequest::model other
 * than "" or "auto"), then preferred_model, then fallback_models in order,
 * then, only if allow_automatic_candidates is true, every other declared model
 * ordered by preferred_providers and registration order. Candidates that do
 * not meet the requirements are skipped (with a reason in RoutePlan).
 */
struct RoutingPolicy {
    std::optional<ModelRef> preferred_model;
    std::vector<ModelRef> fallback_models;
    /// Provider IDs, highest priority first; others follow in registration order.
    std::vector<std::string> preferred_providers;
    LocationFilter location{LocationFilter::any};
    /// Require tool calling (also implied by a request that carries tools).
    bool required_tools{false};
    /// Require streaming support.
    bool required_streaming{false};
    /// Capability tags every candidate must list (ModelInfo::capabilities).
    std::vector<std::string> required_capabilities;
    /// Minimum context window in tokens.
    std::optional<std::size_t> min_context_window;
    /// When true, a requirement whose value is unknown for a model excludes it;
    /// when false (default), unknown values are given the benefit of the doubt
    /// and only known mismatches exclude a model.
    bool require_known_capabilities{false};
    /// Consider every declared model, not only the named ones.
    bool allow_automatic_candidates{false};
    /// Total models tried for one request (first attempt included); at least 1.
    std::size_t max_attempts{3};
    /// Also fall back when a model reports context_overflow (the next model may
    /// have a larger window, but may also cost more).
    bool fallback_on_context_overflow{false};
    /// System resources (from probe_system_resources()) for skipping local
    /// models that cannot run here; unset: no resource check.
    std::optional<SystemResources> resources;
    /// With `resources`: skip local models assessed insufficient_resources.
    bool skip_insufficient_local_models{true};
};

/// One model that may serve the request.
struct RouteCandidate {
    ModelInfo model;
};

/// A model that was left out, and why.
struct RouteRejection {
    ModelRef model;
    std::string reason;
};

struct RoutePlan {
    std::vector<RouteCandidate> candidates; ///< In the order they will be tried.
    std::vector<RouteRejection> rejected;
};

/// Requirements that come from the request itself.
struct RouteRequest {
    /// "" or "auto": use the policy; otherwise an explicit model: an exact
    /// model ID, or "<provider_id>/<model_id>" (the first '/' after a
    /// registered provider ID).
    std::string_view model;
    /// The request carries tool definitions.
    bool has_tools{false};
};

/**
 * @brief Ranks the registry's models for a request. Stateless; never sends
 *        anything; thread-safe.
 */
class ModelRouter {
public:
    explicit ModelRouter(std::shared_ptr<const ProviderRegistry> registry);

    /**
     * @return The plan, or ErrorCode::model_unavailable when no model is
     *         eligible (the message lists why each named model was rejected),
     *         or ErrorCode::invalid_argument for an invalid policy.
     */
    [[nodiscard]] Result<RoutePlan> plan(const RoutingPolicy& policy, const RouteRequest& request = {}) const;

    [[nodiscard]] const std::shared_ptr<const ProviderRegistry>& registry() const noexcept { return registry_; }

private:
    std::shared_ptr<const ProviderRegistry> registry_;
};

/**
 * @brief Whether an error from one model allows trying the next one.
 *
 * Allowed: network, timeout, rate_limited, provider_error, quota_exceeded,
 * model_unavailable, an HTTP 404 invalid_request (the model is not available
 * there), and context_overflow only when `on_context_overflow` is true.
 * Never: canceled, authentication, permission_denied, invalid_argument,
 * invalid_configuration, invalid_request (other), invalid_response,
 * invalid_tool_arguments, tool_execution, resource_exhausted, internal, and any
 * other code.
 */
[[nodiscard]] bool fallback_allowed(const Error& error, bool on_context_overflow = false) noexcept;

/// Which model answered the last request of a RoutedChatModel.
struct RouteRecord {
    std::string provider_id;
    std::string model_id;
    /// Models tried, including the one that answered (or failed last).
    std::size_t attempts{0};
};

/**
 * @brief An IChatModel that routes each request through a ModelRouter.
 *
 * - The request is passed on unchanged except for `model` (the candidate's ID)
 *   and `api_key` (the registry's key for that provider; the caller's key is
 *   ignored). History is not copied.
 * - Streaming, Usage, FinishReason and ProviderData of the answering model are
 *   returned as they are.
 * - Cancellation (stop token, the older flag, cancel_active_request()) reaches
 *   the active provider and is never followed by a fallback.
 * - No fallback once text has been streamed to the caller: the caller already
 *   saw part of one model's answer.
 * - A chat() call only returns a message; AgentSession runs tools after a
 *   successful response. A failed attempt therefore never executed a tool,
 *   and a fallback never repeats a tool call.
 * - On final failure the error of the last attempt is returned with its own
 *   code (so cancellation stays canceled), its message prefixed with the
 *   provider and model and followed by the earlier attempts.
 *
 * One request at a time per instance (like every IChatModel).
 */
class RoutedChatModel final : public ChatModelProvider {
public:
    RoutedChatModel(std::shared_ptr<const ProviderRegistry> registry, RoutingPolicy policy);

    void set_policy(RoutingPolicy policy);
    [[nodiscard]] RoutingPolicy policy() const;
    /// The route of the last completed request (successful or not).
    [[nodiscard]] std::optional<RouteRecord> last_route() const;

    // IModelProvider
    [[nodiscard]] ProviderType type() const noexcept override { return ProviderType::custom; }
    [[nodiscard]] std::string_view name() const noexcept override { return "ModelRouter"; }
    [[nodiscard]] std::string preferred_model(const std::vector<std::string>& models) const override;
    [[nodiscard]] ModelCapabilities model_capabilities(std::string_view model) const override;
    [[nodiscard]] bool requires_api_key() const noexcept override { return false; }
    /// "auto" plus every declared model as "<provider>/<model>"; no network.
    [[nodiscard]] ApiResult list_models(const std::string& api_key,
                                        const std::atomic_bool* cancel_requested = nullptr) override;
    void cancel_active_request() override;

protected:
    [[nodiscard]] Result<ChatResponse> complete(const ChatRequest& request, const GenerationSettings& generation,
                                                const StreamCallbacks& callbacks,
                                                const std::atomic_bool* cancel) override;

private:
    ModelRouter router_;
    mutable std::mutex mutex_;
    RoutingPolicy policy_;
    std::optional<RouteRecord> last_route_;
    std::stop_source* active_stop_{nullptr}; // guarded by mutex_
};

} // namespace arn::core
