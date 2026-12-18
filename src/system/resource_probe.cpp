#include "arn/core/system/resource_probe.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string_view>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi1_4.h>
#elif defined(__linux__)
#include <filesystem>
#include <fstream>
#include <sstream>
#include <sys/utsname.h>
#endif

namespace arn::core {

namespace {

std::string compile_time_os() {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#elif defined(__linux__)
    return "linux";
#else
    return "unknown";
#endif
}

std::string compile_time_architecture() {
#if defined(__x86_64__) || defined(_M_X64) || defined(_M_AMD64)
    return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#elif defined(__i386__) || defined(_M_IX86)
    return "x86";
#elif defined(__arm__) || defined(_M_ARM)
    return "arm";
#else
    return "unknown";
#endif
}

std::string vendor_name(unsigned id) {
    switch (id) {
    case 0x10de: return "nvidia";
    case 0x1002: case 0x1022: return "amd";
    case 0x8086: return "intel";
    case 0x106b: return "apple";
    case 0x1414: return "microsoft";
    default: return {};
    }
}

#if defined(_WIN32)

std::string narrow(const wchar_t* text) {
    const int size = ::WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (size <= 1)
        return {};
    std::string out(static_cast<std::size_t>(size - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), size, nullptr, nullptr);
    return out;
}

void probe_platform(SystemResources& resources) {
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof memory;
    if (::GlobalMemoryStatusEx(&memory)) {
        resources.total_memory_bytes = memory.ullTotalPhys;
        resources.available_memory_bytes = memory.ullAvailPhys;
    }
    SYSTEM_INFO system{};
    ::GetNativeSystemInfo(&system);
    switch (system.wProcessorArchitecture) {
    case PROCESSOR_ARCHITECTURE_AMD64: resources.architecture = "x86_64"; break;
    case PROCESSOR_ARCHITECTURE_ARM64: resources.architecture = "arm64"; break;
    case PROCESSOR_ARCHITECTURE_INTEL: resources.architecture = "x86"; break;
    default: break;
    }

    // DXGI is part of Windows; it is loaded only for this call and released.
    // No device is created and no driver work is started.
    HMODULE dxgi = ::LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dxgi)
        return;
    using CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
    const auto create = reinterpret_cast<CreateFactory>(::GetProcAddress(dxgi, "CreateDXGIFactory1"));
    IDXGIFactory1* factory = nullptr;
    if (create && SUCCEEDED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) && factory) {
        resources.gpu_enumeration_supported = true;
        IDXGIAdapter1* adapter = nullptr;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
            if (!adapter)
                continue;
            DXGI_ADAPTER_DESC1 description{};
            if (SUCCEEDED(adapter->GetDesc1(&description)) && !(description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                GpuInfo gpu;
                gpu.name = narrow(description.Description);
                gpu.vendor = vendor_name(description.VendorId);
                if (description.DedicatedVideoMemory > 0)
                    gpu.dedicated_memory_bytes = description.DedicatedVideoMemory;
                IDXGIAdapter3* adapter3 = nullptr;
                if (SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adapter3))) &&
                    adapter3) {
                    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
                    // On integrated (shared-memory) adapters the "local" budget is
                    // system RAM, far above the small dedicated carve-out; it is
                    // not GPU memory, so it is not reported.
                    if (description.DedicatedVideoMemory > 0 &&
                        SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) &&
                        info.Budget <= description.DedicatedVideoMemory)
                        gpu.available_memory_bytes = info.Budget > info.CurrentUsage ? info.Budget - info.CurrentUsage : 0;
                    adapter3->Release();
                }
                resources.gpus.push_back(std::move(gpu));
            }
            adapter->Release();
            adapter = nullptr;
        }
        factory->Release();
    }
    ::FreeLibrary(dxgi);
}

#elif defined(__linux__)

std::optional<std::uint64_t> read_number(const std::filesystem::path& path) {
    std::ifstream in(path);
    std::string text;
    if (!(in >> text) || text.empty() || text == "max")
        return std::nullopt;
    try {
        std::size_t used = 0;
        const auto value = std::stoull(text, &used, 0);
        if (used == 0)
            return std::nullopt;
        return value;
    } catch (...) {
        return std::nullopt;
    }
}

// cgroup v2 (memory.max / memory.current) or v1 (limit / usage) of this process.
void apply_cgroup_limit(SystemResources& resources) {
    std::optional<std::uint64_t> limit, usage;
    if (auto v2 = read_number("/sys/fs/cgroup/memory.max")) {
        limit = v2;
        usage = read_number("/sys/fs/cgroup/memory.current");
    } else if (auto v1 = read_number("/sys/fs/cgroup/memory/memory.limit_in_bytes")) {
        // v1 reports a huge number (page-rounded LONG_MAX) when unlimited.
        if (*v1 < (1ull << 60))
            limit = v1;
        usage = read_number("/sys/fs/cgroup/memory/memory.usage_in_bytes");
    }
    if (!limit || (resources.total_memory_bytes && *limit >= *resources.total_memory_bytes))
        return;
    resources.memory_limited_by_cgroup = true;
    resources.total_memory_bytes = *limit;
    if (usage) {
        const std::uint64_t free_in_group = *limit > *usage ? *limit - *usage : 0;
        resources.available_memory_bytes = resources.available_memory_bytes
                                               ? std::min(*resources.available_memory_bytes, free_in_group)
                                               : free_in_group;
    } else if (resources.available_memory_bytes) {
        resources.available_memory_bytes = std::min(*resources.available_memory_bytes, *limit);
    }
}

void probe_platform(SystemResources& resources) {
    std::ifstream meminfo("/proc/meminfo");
    std::string key;
    std::uint64_t value = 0;
    std::string unit;
    while (meminfo >> key >> value) {
        std::getline(meminfo, unit);
        const std::uint64_t bytes = unit.find("kB") != std::string::npos ? value * 1024 : value;
        if (key == "MemTotal:")
            resources.total_memory_bytes = bytes;
        else if (key == "MemAvailable:")
            resources.available_memory_bytes = bytes;
    }
    apply_cgroup_limit(resources);

    utsname names{};
    if (::uname(&names) == 0) { // only the machine field is used (no host name)
        const std::string_view machine = names.machine;
        resources.architecture = machine == "x86_64" ? "x86_64"
                               : machine == "aarch64" ? "arm64"
                               : (machine == "i686" || machine == "i386") ? "x86"
                                                                         : std::string(machine);
    }

    // GPUs: /sys/class/drm/cardN/device. Missing directory (containers, no
    // driver): enumeration unsupported, nothing claimed.
    std::error_code error;
    const std::filesystem::path drm = "/sys/class/drm";
    if (!std::filesystem::is_directory(drm, error))
        return;
    resources.gpu_enumeration_supported = true;
    for (const auto& entry : std::filesystem::directory_iterator(drm, error)) {
        const std::string name = entry.path().filename().string();
        // "card0", not connectors such as "card0-HDMI-A-1".
        if (!name.starts_with("card") || name.size() == 4 ||
            !std::all_of(name.begin() + 4, name.end(), [](char c) { return c >= '0' && c <= '9'; }))
            continue;
        const auto device = entry.path() / "device";
        // A card without readable PCI data (virtual GPUs, e.g. WSL) is still a
        // GPU: listed with unknown vendor and memory rather than left out.
        GpuInfo gpu;
        if (const auto vendor = read_number(device / "vendor"))
            gpu.vendor = vendor_name(static_cast<unsigned>(*vendor));
        // amdgpu exposes VRAM counters; other drivers generally do not.
        if (const auto total = read_number(device / "mem_info_vram_total"); total && *total > 0) {
            gpu.dedicated_memory_bytes = total;
            if (const auto used = read_number(device / "mem_info_vram_used"))
                gpu.available_memory_bytes = *total > *used ? *total - *used : 0;
        }
        resources.gpus.push_back(std::move(gpu));
    }
}

#else

void probe_platform(SystemResources&) {
    // macOS and other systems: extension point (sysctl hw.memsize, Metal). Not
    // implemented or tested; only compile-time values are reported.
}

#endif

std::string gigabytes(std::uint64_t bytes) {
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%.1f GB", static_cast<double>(bytes) / 1e9);
    return buffer;
}

int severity(ModelFit fit) {
    switch (fit) {
    case ModelFit::suitable: return 0;
    case ModelFit::likely_suitable: return 1;
    case ModelFit::unknown: return 2;
    case ModelFit::insufficient_resources: return 3;
    }
    return 2;
}

} // namespace

SystemResources probe_system_resources() noexcept {
    SystemResources resources;
    try {
        resources.os = compile_time_os();
        resources.architecture = compile_time_architecture();
        if (const unsigned cpus = std::thread::hardware_concurrency(); cpus > 0)
            resources.logical_cpus = cpus;
        probe_platform(resources);
    } catch (...) {
        // Partial results are still valid; unknown values stay unset.
    }
    return resources;
}

std::string_view to_string(ModelFit fit) noexcept {
    switch (fit) {
    case ModelFit::suitable: return "suitable";
    case ModelFit::likely_suitable: return "likely_suitable";
    case ModelFit::insufficient_resources: return "insufficient_resources";
    case ModelFit::unknown: return "unknown";
    }
    return "unknown";
}

ModelFitAssessment assess_local_model(const ModelResourceRequirements& requirements,
                                      const SystemResources& resources, const FitOptions& options) noexcept {
    ModelFitAssessment result;
    try {
        if (!std::isfinite(options.weights_overhead) || options.weights_overhead < 1.0) {
            result.reason = "invalid weights_overhead";
            return result;
        }
        // Memory the model needs (CPU inference: everything in RAM).
        std::optional<std::uint64_t> needed;
        if (requirements.memory_bytes) {
            if (*requirements.memory_bytes == 0) {
                result.reason = "invalid metadata: memory_bytes is 0";
                return result;
            }
            needed = requirements.memory_bytes;
        } else if (requirements.weights_bytes) {
            if (*requirements.weights_bytes == 0) {
                result.reason = "invalid metadata: weights_bytes is 0";
                return result;
            }
            const double estimate = static_cast<double>(*requirements.weights_bytes) * options.weights_overhead;
            if (estimate > 1.8e19) {
                result.reason = "invalid metadata: size out of range";
                return result;
            }
            needed = static_cast<std::uint64_t>(estimate);
        }
        if (requirements.gpu_memory_bytes && *requirements.gpu_memory_bytes == 0) {
            result.reason = "invalid metadata: gpu_memory_bytes is 0";
            return result;
        }
        if (!needed && !requirements.gpu_memory_bytes) {
            result.reason = "model size unknown";
            return result;
        }
        result.required_memory_bytes = needed;

        // RAM verdict.
        ModelFit ram = ModelFit::suitable;
        std::string ram_reason;
        if (needed) {
            const auto available = resources.available_memory_bytes;
            const auto total = resources.total_memory_bytes;
            if (!available && !total) {
                ram = ModelFit::unknown;
                ram_reason = "system memory unknown";
            } else if (total && *needed > *total) {
                ram = ModelFit::insufficient_resources;
                ram_reason = "needs ~" + gigabytes(*needed) + ", " + gigabytes(*total) + " total";
            } else if (available && *needed + options.reserve_bytes <= *available) {
                ram = ModelFit::suitable;
                ram_reason = "needs ~" + gigabytes(*needed) + ", " + gigabytes(*available) + " available";
            } else if (available && *needed > *available && !total) {
                // Does not fit now; whether it ever could is unknown without the total.
                ram = ModelFit::unknown;
                ram_reason = "needs ~" + gigabytes(*needed) + ", " + gigabytes(*available) +
                             " available, total memory unknown";
            } else {
                ram = ModelFit::likely_suitable;
                ram_reason = "needs ~" + gigabytes(*needed) + (available ? ", " + gigabytes(*available) + " available" : "") +
                             " (tight: little or no memory left for other programs)";
            }
        }

        // GPU verdict, only when the model needs GPU memory.
        ModelFit gpu = ModelFit::suitable;
        std::string gpu_reason;
        if (requirements.gpu_memory_bytes) {
            std::optional<std::uint64_t> largest, largest_available;
            for (const auto& device : resources.gpus) {
                if (device.dedicated_memory_bytes)
                    largest = std::max(largest.value_or(0), *device.dedicated_memory_bytes);
                if (device.available_memory_bytes)
                    largest_available = std::max(largest_available.value_or(0), *device.available_memory_bytes);
            }
            const auto need = *requirements.gpu_memory_bytes;
            if (!largest) {
                gpu = ModelFit::unknown;
                gpu_reason = "GPU memory unknown";
            } else if (need > *largest) {
                gpu = ModelFit::insufficient_resources;
                gpu_reason = "needs ~" + gigabytes(need) + " GPU memory, largest GPU has " + gigabytes(*largest);
            } else if (largest_available && need <= *largest_available) {
                gpu = ModelFit::suitable;
                gpu_reason = "GPU memory fits";
            } else {
                gpu = ModelFit::likely_suitable;
                gpu_reason = "GPU memory fits the device, current free GPU memory " +
                             (largest_available ? gigabytes(*largest_available) : std::string("unknown"));
            }
        }

        const bool gpu_worse = severity(gpu) > severity(ram);
        result.fit = gpu_worse ? gpu : ram;
        result.reason = gpu_worse ? gpu_reason : (ram_reason.empty() ? gpu_reason : ram_reason);
        return result;
    } catch (...) {
        result.fit = ModelFit::unknown;
        result.reason = "assessment failed";
        return result;
    }
}

} // namespace arn::core
