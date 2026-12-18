/**
 * @file gemini_provider.hpp
 * @brief Google Gemini API provider implementation.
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
 * @brief Model provider implementation for the Google Gemini API (v1beta).
 *
 * Implements model discovery and stateless chat through
 * `streamGenerateContent` (SSE), with function declarations and function
 * responses. System messages become `systemInstruction`; generation settings
 * become `generationConfig`. Assistant messages produced by Gemini carry their
 * raw `parts` as ProviderData so later requests replay them unchanged.
 * The older start_turn/continue_turn API comes from ChatModelProvider.
 */
class GeminiProvider final : public ChatModelProvider {
public:
    /**
     * @brief Constructs a GeminiProvider targeting the specified endpoint.
     * @param endpoint Base URL of the Gemini API (default "https://generativelanguage.googleapis.com").
     */
    explicit GeminiProvider(std::string endpoint = "https://generativelanguage.googleapis.com");
    ~GeminiProvider() override;

    GeminiProvider(const GeminiProvider&) = delete;
    GeminiProvider& operator=(const GeminiProvider&) = delete;
    GeminiProvider(GeminiProvider&&) noexcept;
    GeminiProvider& operator=(GeminiProvider&&) noexcept;

    [[nodiscard]] ProviderType type() const noexcept override {
        return ProviderType::gemini;
    }

    [[nodiscard]] std::string_view name() const noexcept override {
        return "Gemini";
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
