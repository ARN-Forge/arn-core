/**
 * @file resource_probe.hpp
 * @brief Optional facts about this device's resources, and a rough check of
 *        whether a local model fits.
 *
 * probe_system_resources() runs only when called: it reads a few operating
 * system counters and returns. It starts no threads, scans no disks, loads no
 * models, needs no administrator rights and collects nothing personal (no
 * user, host or device serial names). Every value is optional; anything that
 * cannot be determined reliably is left unset rather than guessed.
 *
 * | Value | Windows | Linux |
 * |---|---|---|
 * | RAM total / available | GlobalMemoryStatusEx | /proc/meminfo (MemTotal, MemAvailable), lowered to a cgroup v2/v1 memory limit when one applies |
 * | Logical CPUs | std::thread::hardware_concurrency | same |
 * | OS, CPU architecture | compile-time / GetNativeSystemInfo | compile-time / uname machine |
 * | GPUs | DXGI (dxgi.dll, loaded on demand): adapter name, vendor, dedicated memory, and the memory budget/usage when DXGI 1.4 is available | /sys/class/drm: vendor; AMD (amdgpu) memory total/used. Other drivers (NVIDIA proprietary, Intel): memory unknown |
 *
 * macOS: only the OS, architecture and CPU count are reported (other values
 * unset). This path has not been tested.
 *
 * assess_local_model() is an approximation, not a promise that a model will
 * load or run fast.
 */

#pragma once

#include "arn/core/routing/model_info.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace arn::core {

struct GpuInfo {
    /// Adapter name as the driver reports it ("NVIDIA GeForce RTX 4060"); may be empty.
    std::string name;
    /// "nvidia", "amd", "intel", "apple", "microsoft", or "" when unknown.
    std::string vendor;
    /// Dedicated (VRAM) memory in bytes, when known. Integrated GPUs that share
    /// system RAM report little or none.
    std::optional<std::uint64_t> dedicated_memory_bytes;
    /// Dedicated memory currently available to this process, when the driver
    /// reports it (Windows DXGI 1.4 budget minus usage; amdgpu total minus used).
    /// Never larger than dedicated_memory_bytes: on integrated GPUs the driver's
    /// budget is shared system memory, so it is left unset.
    std::optional<std::uint64_t> available_memory_bytes;
};

struct SystemResources {
    /// "windows", "linux", "macos" or "unknown".
    std::string os;
    /// "x86_64", "arm64", "x86", "arm" or the raw machine name.
    std::string architecture;
    std::optional<unsigned> logical_cpus;
    std::optional<std::uint64_t> total_memory_bytes;
    std::optional<std::uint64_t> available_memory_bytes;
    /// True when a container/cgroup memory limit lowered the values above.
    bool memory_limited_by_cgroup{false};
    /// False when GPUs could not be enumerated on this platform or build; then
    /// `gpus` is empty and says nothing about whether a GPU exists. When true,
    /// `gpus` lists what was found (possibly nothing).
    bool gpu_enumeration_supported{false};
    std::vector<GpuInfo> gpus;
};

/// Reads the values listed in this header. Never throws; never fails (unknown
/// values stay unset). Takes a few milliseconds; call it when needed, not in a loop.
[[nodiscard]] SystemResources probe_system_resources() noexcept;

/// Rough verdict for running a local model on this device.
enum class ModelFit : std::uint8_t {
    suitable,               ///< Fits in currently available memory with the reserve left free.
    likely_suitable,        ///< Fits, but only without the reserve, or only after other programs free memory.
    insufficient_resources, ///< Does not fit even in total memory (or the required GPU memory).
    unknown,                ///< Not enough information: model size or device memory unknown, or invalid metadata.
};

struct FitOptions {
    /// Memory left free for the OS and other programs.
    std::uint64_t reserve_bytes{1024ull * 1024 * 1024};
    /// Multiplier applied to weights_bytes when memory_bytes is not given
    /// (runtime buffers, KV cache for a moderate context). Must be >= 1.
    double weights_overhead{1.2};
};

struct ModelFitAssessment {
    ModelFit fit{ModelFit::unknown};
    /// Memory the estimate assumed the model needs, when it could be computed.
    std::optional<std::uint64_t> required_memory_bytes;
    /// Short explanation ("needs ~5.2 GB, 3.1 GB available").
    std::string reason;
};

/**
 * @brief Estimates whether a model with `requirements` fits `resources`.
 *
 * Memory needed: requirements.memory_bytes, else weights_bytes x
 * weights_overhead, else unknown. It is compared with available and total
 * system memory (CPU inference, the conservative case). When
 * gpu_memory_bytes is set, the largest known GPU memory must also hold it;
 * unknown GPU memory makes the verdict unknown, never "suitable". The worst
 * of the RAM and GPU verdicts is returned. Nothing is invented: missing
 * values give `unknown`.
 */
[[nodiscard]] ModelFitAssessment assess_local_model(const ModelResourceRequirements& requirements,
                                                    const SystemResources& resources,
                                                    const FitOptions& options = {}) noexcept;

[[nodiscard]] std::string_view to_string(ModelFit fit) noexcept;

} // namespace arn::core
