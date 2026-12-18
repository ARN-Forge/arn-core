/**
 * @file model_info.hpp
 * @brief Provider-neutral model metadata (ModelInfo) and local resource needs.
 *
 * Every field that may be unknown is optional. ARN Core never invents
 * metadata: a field is set only when a provider, a catalog the application
 * chose, or the application itself supplied it. There is no built-in list of
 * models.
 */

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace arn::core {

/// Where a model runs.
enum class ModelLocation : std::uint8_t {
    unknown, ///< Not stated.
    cloud,   ///< A remote service.
    local,   ///< On this device (or a server the application treats as local).
};

/// Approximate resources a local model needs. Supplied by the application or
/// by the model's own metadata; ARN Core has no built-in requirements.
struct ModelResourceRequirements {
    /// Size of the model weights in bytes (for example the GGUF file size).
    std::optional<std::uint64_t> weights_bytes;
    /// Memory the model needs at run time when it is known better than the
    /// weights size (weights + KV cache for the intended context + runtime).
    std::optional<std::uint64_t> memory_bytes;
    /// GPU memory the model needs to run on a GPU. Set only for models that
    /// require (or are meant to run fully on) a GPU.
    std::optional<std::uint64_t> gpu_memory_bytes;
    /// Number of parameters, informational (not used for estimates).
    std::optional<std::uint64_t> parameter_count;
};

/**
 * @brief What is known about one model of one provider.
 */
struct ModelInfo {
    /// Model ID as the provider expects it in ChatRequest::model ("qwen2.5:7b",
    /// "meta-llama/llama-3.1-8b-instruct").
    std::string id;
    /// Human-readable name; may be empty.
    std::string display_name;
    /// The ProviderRegistry ID of the provider serving it (set by the registry).
    std::string provider_id;
    ModelLocation location{ModelLocation::unknown};
    /// Context window in tokens (input + output), when known.
    std::optional<std::size_t> context_window;
    std::optional<bool> supports_streaming;
    std::optional<bool> supports_tools;
    std::optional<bool> supports_system_instruction;
    /// Free-form capability tags the application understands, for example
    /// "vision", "reasoning", "code". Matched exactly by RoutingPolicy.
    std::vector<std::string> capabilities;
    /// Resource needs of a local model, when known.
    std::optional<ModelResourceRequirements> resources;
    /// Additional provider-neutral metadata (a JSON object). Never put
    /// credentials here.
    nlohmann::json metadata = nlohmann::json::object();
};

} // namespace arn::core
