#include "arn/core/provider/local_provider.hpp"

#include <utility>

namespace arn::core {

OpenAiProviderConfig ollama_config(std::string endpoint) {
    return OpenAiProviderConfig{
        .endpoint = std::move(endpoint),
        .api_path_prefix = "/v1",
        .provider_name = "Ollama",
        .custom_headers = {},
        .api_key_required = false,
        .stream = true,
    };
}

OpenAiProviderConfig llama_cpp_config(std::string endpoint) {
    return OpenAiProviderConfig{
        .endpoint = std::move(endpoint),
        .api_path_prefix = "/v1",
        .provider_name = "llama.cpp",
        .custom_headers = {},
        .api_key_required = false,
        .stream = true,
    };
}

LocalInferenceProvider::LocalInferenceProvider(OpenAiProviderConfig config, std::string default_model)
    : OpenAiCompatibleProvider(std::move(config)), default_model_(std::move(default_model)) {}

LocalInferenceProvider::~LocalInferenceProvider() = default;
LocalInferenceProvider::LocalInferenceProvider(LocalInferenceProvider&&) noexcept = default;
LocalInferenceProvider& LocalInferenceProvider::operator=(LocalInferenceProvider&&) noexcept = default;

std::string_view LocalInferenceProvider::name() const noexcept {
    return provider_config().provider_name;
}

std::string LocalInferenceProvider::preferred_model(const std::vector<std::string>& models) const {
    if (!default_model_.empty())
        return default_model_;
    return models.empty() ? std::string{} : models.front();
}

} // namespace arn::core
