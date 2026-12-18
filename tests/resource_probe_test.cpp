// Stage 6: Resource Probe and local model fit assessment.

#include "arn/core/system/resource_probe.hpp"

#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#elif defined(__linux__)
#include <filesystem>
#endif

namespace {

namespace core = arn::core;
using core::ModelFit;

void check(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

constexpr std::uint64_t GB = 1'000'000'000;

// Threads of this process right now (-1 when it cannot be counted).
long thread_count() {
#if defined(_WIN32)
    const DWORD pid = ::GetCurrentProcessId();
    HANDLE snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return -1;
    THREADENTRY32 entry{};
    entry.dwSize = sizeof entry;
    long count = 0;
    for (BOOL ok = ::Thread32First(snapshot, &entry); ok; ok = ::Thread32Next(snapshot, &entry))
        count += entry.th32OwnerProcessID == pid ? 1 : 0;
    ::CloseHandle(snapshot);
    return count;
#elif defined(__linux__)
    long count = 0;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/task", error)) {
        (void)entry;
        ++count;
    }
    return error ? -1 : count;
#else
    return -1;
#endif
}

void test_probe() {
    const long before = thread_count();
    const auto resources = core::probe_system_resources();
    const long after_first = thread_count();
    for (int i = 0; i < 3; ++i)
        (void)core::probe_system_resources();
    const long after = thread_count();

    std::cout << "  os=" << resources.os << " arch=" << resources.architecture
              << " cpus=" << (resources.logical_cpus ? std::to_string(*resources.logical_cpus) : "?")
              << " ram_total=" << (resources.total_memory_bytes ? std::to_string(*resources.total_memory_bytes / 1000000) + "MB" : "?")
              << " ram_available=" << (resources.available_memory_bytes ? std::to_string(*resources.available_memory_bytes / 1000000) + "MB" : "?")
              << " cgroup_limit=" << resources.memory_limited_by_cgroup
              << " gpu_enumeration=" << resources.gpu_enumeration_supported << " gpus=" << resources.gpus.size() << '\n';
    for (const auto& gpu : resources.gpus)
        std::cout << "    gpu vendor=" << (gpu.vendor.empty() ? "?" : gpu.vendor)
                  << " dedicated=" << (gpu.dedicated_memory_bytes ? std::to_string(*gpu.dedicated_memory_bytes / 1000000) + "MB" : "?")
                  << " available=" << (gpu.available_memory_bytes ? std::to_string(*gpu.available_memory_bytes / 1000000) + "MB" : "?")
                  << '\n';
    std::cout << "  threads before=" << before << " after first=" << after_first << " after repeat=" << after << '\n';

#if defined(_WIN32) || defined(__linux__)
    check(resources.os == (
#if defined(_WIN32)
                              "windows"
#else
                              "linux"
#endif
                              ),
          "os");
    check(!resources.architecture.empty() && resources.architecture != "unknown", "architecture");
    check(resources.logical_cpus && *resources.logical_cpus > 0, "logical CPUs");
    check(resources.total_memory_bytes && *resources.total_memory_bytes > 0, "total memory");
    check(resources.available_memory_bytes && *resources.available_memory_bytes <= *resources.total_memory_bytes,
          "available <= total");
#endif
    // No GPU claims without enumeration; no invented memory values.
    if (!resources.gpu_enumeration_supported)
        check(resources.gpus.empty(), "no GPUs listed when enumeration is unsupported");
    for (const auto& gpu : resources.gpus)
        if (gpu.available_memory_bytes && gpu.dedicated_memory_bytes)
            check(*gpu.available_memory_bytes <= *gpu.dedicated_memory_bytes,
                  "available GPU memory never exceeds dedicated memory (shared memory is not reported as VRAM)");
    // The probe starts no threads of its own: repeated calls do not add any,
    // and no thread is left running after the first call.
    if (before >= 0)
        check(after == before && after_first == before, "probe leaves no threads behind");
}

core::SystemResources device(std::optional<std::uint64_t> total, std::optional<std::uint64_t> available) {
    core::SystemResources resources;
    resources.os = "linux";
    resources.total_memory_bytes = total;
    resources.available_memory_bytes = available;
    return resources;
}

void test_assessment() {
    const auto eight_gb = device(8 * GB, 5 * GB);
    const auto fit = [](const core::ModelResourceRequirements& r, const core::SystemResources& s,
                        core::FitOptions o = {}) { return core::assess_local_model(r, s, o); };

    // Suitable: 2 GB weights x 1.2 + 1 GiB reserve <= 5 GB available.
    auto result = fit({.weights_bytes = 2 * GB}, eight_gb);
    check(result.fit == ModelFit::suitable && result.required_memory_bytes == 2'400'000'000u, "suitable");
    // Likely: fits available but not with the reserve.
    check(fit({.weights_bytes = 3'800'000'000}, eight_gb).fit == ModelFit::likely_suitable, "likely: tight");
    // Likely: more than available, less than total (other programs would have to free memory).
    check(fit({.memory_bytes = 7 * GB}, eight_gb).fit == ModelFit::likely_suitable, "likely: needs freeing");
    // Insufficient: more than total.
    result = fit({.weights_bytes = 7 * GB}, eight_gb); // 8.4 GB > 8 GB
    check(result.fit == ModelFit::insufficient_resources && !result.reason.empty(), "insufficient: " + result.reason);
    // memory_bytes takes precedence over weights.
    check(fit({.weights_bytes = 20 * GB, .memory_bytes = 2 * GB}, eight_gb).fit == ModelFit::suitable,
          "memory_bytes preferred");

    // Unknown: no size, no memory information, invalid metadata.
    check(fit({.parameter_count = 7'000'000'000}, eight_gb).fit == ModelFit::unknown, "parameters alone: unknown");
    check(fit({}, eight_gb).fit == ModelFit::unknown, "no metadata: unknown");
    check(fit({.weights_bytes = 2 * GB}, device(std::nullopt, std::nullopt)).fit == ModelFit::unknown,
          "device memory unknown");
    check(fit({.weights_bytes = 6 * GB}, device(std::nullopt, 3 * GB)).fit == ModelFit::unknown,
          "does not fit now, total unknown: unknown, not insufficient");
    check(fit({.weights_bytes = 0}, eight_gb).fit == ModelFit::unknown, "zero weights invalid");
    check(fit({.memory_bytes = 0}, eight_gb).fit == ModelFit::unknown, "zero memory invalid");
    check(fit({.weights_bytes = 2 * GB}, eight_gb, {.weights_overhead = 0.5}).fit == ModelFit::unknown, "overhead < 1");
    check(fit({.weights_bytes = 2 * GB}, eight_gb, {.weights_overhead = std::nan("")}).fit == ModelFit::unknown,
          "NaN overhead");
    check(fit({.weights_bytes = std::numeric_limits<std::uint64_t>::max()}, eight_gb).fit == ModelFit::unknown,
          "absurd size");

    // GPU requirement: never "suitable" when GPU memory is unknown.
    check(fit({.weights_bytes = 2 * GB, .gpu_memory_bytes = 4 * GB}, eight_gb).fit == ModelFit::unknown,
          "GPU memory unknown -> unknown");
    auto with_gpu = eight_gb;
    with_gpu.gpu_enumeration_supported = true;
    with_gpu.gpus.push_back({.name = "Test GPU", .vendor = "amd", .dedicated_memory_bytes = 8 * GB,
                             .available_memory_bytes = 6 * GB});
    check(fit({.weights_bytes = 2 * GB, .gpu_memory_bytes = 4 * GB}, with_gpu).fit == ModelFit::suitable,
          "GPU memory fits");
    check(fit({.weights_bytes = 2 * GB, .gpu_memory_bytes = 7 * GB}, with_gpu).fit == ModelFit::likely_suitable,
          "GPU fits the device but not current free memory");
    check(fit({.weights_bytes = 2 * GB, .gpu_memory_bytes = 12 * GB}, with_gpu).fit == ModelFit::insufficient_resources,
          "GPU too small");
    // Worst of RAM and GPU.
    check(fit({.weights_bytes = 7 * GB, .gpu_memory_bytes = 4 * GB}, with_gpu).fit == ModelFit::insufficient_resources,
          "worst verdict wins");
    check(core::to_string(ModelFit::likely_suitable) == "likely_suitable", "names");

    // A real device: any verdict is acceptable, it must not crash.
    (void)fit({.weights_bytes = 4 * GB}, core::probe_system_resources());
}

} // namespace

int main() {
    try {
        test_probe();
        test_assessment();
        std::cout << "All resource probe tests passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "resource probe test failed: " << error.what() << '\n';
        return 1;
    }
}
