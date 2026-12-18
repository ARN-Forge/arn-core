/**
 * @file deepseek_provider.hpp
 * @brief DeepSeek API provider implementation.
 */

#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>
#include "arn/core/net/stream_limits.hpp"
#include "arn/core/provider/chat_model_provider.hpp"
#include "arn/core/provider/generation_settings.hpp"
#include "arn/core/provider/model_provider.hpp"

namespace httplib {
class Client;
}

namespace arn::core {

/**
 * @brief Model provider implementation for the DeepSeek API.
 *
 * Implements model discovery and stateless, OpenAI-compatible chat completions
 * with SSE streaming and tool calling via `tools` and `tool_calls`. The
 * conversation is passed in every request (IChatModel::chat); the older
 * start_turn/continue_turn API comes from ChatModelProvider.
 *
 * Default generation settings: `max_tokens = 2048` (the value previously
 * hardcoded). Change or clear it with set_generation_settings(), or per
 * request with ChatRequest::generation.
 */
class DeepSeekProvider final : public ChatModelProvider {
public:
    /**
     * @brief Constructs a DeepSeekProvider targeting the specified endpoint.
     * @param endpoint Base URL of the DeepSeek API (default "https://api.deepseek.com").
     */
    explicit DeepSeekProvider(std::string endpoint = "https://api.deepseek.com");
    ~DeepSeekProvider() override;

    DeepSeekProvider(const DeepSeekProvider&) = delete;
    DeepSeekProvider& operator=(const DeepSeekProvider&) = delete;
    DeepSeekProvider(DeepSeekProvider&&) noexcept;
    DeepSeekProvider& operator=(DeepSeekProvider&&) noexcept;

    [[nodiscard]] ProviderType type() const noexcept override {
        return ProviderType::deepseek;
    }

    [[nodiscard]] std::string_view name() const noexcept override {
        return "DeepSeek";
    }

    [[nodiscard]] std::string
    preferred_model(const std::vector<std::string>& models) const override;

    [[nodiscard]] ApiResult
    list_models(const std::string& api_key,
                const std::atomic_bool* cancel_requested = nullptr) override;

    void cancel_active_request() override;

    /// Memory bounds for streamed responses (see net::StreamLimits).
    void set_stream_limits(const net::StreamLimits& limits) noexcept { stream_limits_ = limits; }
    [[nodiscard]] const net::StreamLimits& stream_limits() const noexcept { return stream_limits_; }

private:
    [[nodiscard]] Result<ChatResponse> complete(const ChatRequest& request,
                                                const GenerationSettings& generation,
                                                const StreamCallbacks& callbacks,
                                                const std::atomic_bool* cancel) override;

    std::string endpoint_;
    std::string configuration_error_; // set when the endpoint cannot be used (no TLS)
    std::unique_ptr<httplib::Client> client_;
    net::StreamLimits stream_limits_;
};

} // namespace arn::core
