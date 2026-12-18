/**
 * @file local_provider.hpp
 * @brief OpenAI-compatible provider for local inference servers (Ollama, llama.cpp).
 *
 * ARN Core does not load, run or manage models. The inference server is a
 * separate process that you start and stop yourself; it owns the model weights
 * and all inference memory. ARN Core only talks to its OpenAI-compatible HTTP
 * endpoint (`/v1/models`, `/v1/chat/completions`).
 */

#pragma once

#include "arn/core/provider/openai_provider.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace arn::core {

/// Default endpoint of a local Ollama server (`ollama serve`).
inline constexpr std::string_view ollama_default_endpoint = "http://127.0.0.1:11434";
/// Default endpoint of llama.cpp's `llama-server`.
inline constexpr std::string_view llama_cpp_default_endpoint = "http://127.0.0.1:8080";

/**
 * @brief Configuration preset for Ollama's OpenAI-compatible API.
 *
 * Credential-free by default (`api_key_required = false`). Ollama ignores the
 * Authorization header, so no key is needed; a reverse proxy in front of it may
 * still require one, in which case pass a key to the provider calls as usual.
 */
[[nodiscard]] OpenAiProviderConfig
ollama_config(std::string endpoint = std::string(ollama_default_endpoint));

/**
 * @brief Configuration preset for llama.cpp's `llama-server`.
 *
 * Credential-free by default. If the server was started with `--api-key`,
 * pass that key to the provider calls; it is sent as a Bearer token.
 */
[[nodiscard]] OpenAiProviderConfig
llama_cpp_config(std::string endpoint = std::string(llama_cpp_default_endpoint));

/**
 * @brief Concrete OpenAI-compatible provider for a local inference server.
 *
 * Works with any endpoint that implements OpenAI chat completions; the presets
 * above only fill in typical defaults. `type()` is ProviderType::custom and
 * `name()` is the configured provider_name.
 *
 * @note Construction never contacts the server and never starts a process or a
 *       background thread.
 */
class LocalInferenceProvider final : public OpenAiCompatibleProvider {
public:
    /**
     * @param config Endpoint and options; see ollama_config() and llama_cpp_config().
     * @param default_model Model id returned by preferred_model(), for example
     *        "qwen2.5:3b" (Ollama) or the alias given to `llama-server --alias`.
     *        When empty, the first model listed by the server is used.
     */
    explicit LocalInferenceProvider(OpenAiProviderConfig config, std::string default_model = {});
    ~LocalInferenceProvider() override;

    LocalInferenceProvider(const LocalInferenceProvider&) = delete;
    LocalInferenceProvider& operator=(const LocalInferenceProvider&) = delete;
    LocalInferenceProvider(LocalInferenceProvider&&) noexcept;
    LocalInferenceProvider& operator=(LocalInferenceProvider&&) noexcept;

    [[nodiscard]] ProviderType type() const noexcept override { return ProviderType::custom; }
    [[nodiscard]] std::string_view name() const noexcept override;
    [[nodiscard]] std::string preferred_model(const std::vector<std::string>& models) const override;

    [[nodiscard]] const std::string& default_model() const noexcept { return default_model_; }
    void set_default_model(std::string model) { default_model_ = std::move(model); }

private:
    std::string default_model_;
};

} // namespace arn::core
