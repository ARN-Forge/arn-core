# Resource Probe and Local Model Fit

Header: `arn/core/system/resource_probe.hpp`

The probe helps an application decide whether a local model is likely to run on the current device. It gives information; it does not choose or start models.

## 1. probe_system_resources()

```cpp
const arn::core::SystemResources resources = arn::core::probe_system_resources();
if (resources.available_memory_bytes)
    std::cout << *resources.available_memory_bytes / 1e9 << " GB free\n";
```

It runs only when called: it reads a few OS counters and returns, normally within milliseconds. It never:
- starts threads (tested);
- scans disks;
- loads or runs models;
- needs administrator rights;
- collects user, host or device names.

Every value is optional, and anything that cannot be determined reliably stays unset.

| Value | Windows | Linux |
|---|---|---|
| `total_memory_bytes`, `available_memory_bytes` | `GlobalMemoryStatusEx` | `/proc/meminfo` (`MemTotal`, `MemAvailable`), lowered to the cgroup v2/v1 memory limit when the process runs in a limited container (`memory_limited_by_cgroup`) |
| `logical_cpus` | `std::thread::hardware_concurrency()` | same |
| `os`, `architecture` | compile time, `GetNativeSystemInfo` | compile time, `uname` (machine field only) |
| `gpus[].name`, `vendor` | DXGI (`dxgi.dll` from System32, loaded for the call and released; no device is created) | `/sys/class/drm/cardN/device/vendor` (no name) |
| `gpus[].dedicated_memory_bytes` | DXGI adapter description | amdgpu `mem_info_vram_total` only |
| `gpus[].available_memory_bytes` | DXGI 1.4 budget minus current usage, discrete GPUs only (on integrated GPUs the budget is shared system RAM and is not reported) | amdgpu total minus `mem_info_vram_used` only |

**Unknown means unknown:**
- `gpu_enumeration_supported == false` means GPUs could not be listed (for example a container without `/sys/class/drm`). An empty `gpus` then says nothing about whether a GPU exists.
- **Linux, NVIDIA (proprietary driver) and Intel:** GPU memory stays unknown. ARN Core does not run `nvidia-smi` or load vendor libraries.
- **Virtual GPUs** (for example under WSL2) whose card has no readable PCI data are listed with an unknown vendor and memory, not left out.
- **Integrated GPUs** report little or no dedicated memory; they share system RAM.

**macOS:** only the OS, architecture and CPU count are reported. This path has not been tested.

## 2. assess_local_model()

```cpp
arn::core::ModelResourceRequirements needs{.weights_bytes = 4'700'000'000}; // e.g. a 7B Q4 GGUF
auto verdict = arn::core::assess_local_model(needs, resources);
// verdict.fit: suitable, likely_suitable, insufficient_resources or unknown; verdict.reason explains
```

**Memory needed:**
- `memory_bytes` when given;
- otherwise `weights_bytes × weights_overhead` (default 1.2, for runtime buffers and a moderate KV cache);
- otherwise unknown.

| Verdict | Meaning |
|---|---|
| `suitable` | Fits in currently available memory with `reserve_bytes` (default 1 GiB) left for the OS and other programs |
| `likely_suitable` | Fits, but leaves less than the reserve, or needs other programs to free memory first |
| `insufficient_resources` | Needs more than the device's total memory, or more GPU memory than the largest GPU has |
| `unknown` | Model size or device memory unknown, invalid metadata (zero sizes, overhead < 1), or a required GPU whose memory is unknown |

**GPU-only models:** set `gpu_memory_bytes` for models that must run on a GPU. Then the largest known GPU memory must hold it, and unknown GPU memory gives `unknown`, never `suitable`. The worse of the RAM and GPU verdicts is returned.

**This is an approximation, not a guarantee.**
- The real footprint depends on the runtime, the quantization, the context length, offloading and other programs.
- A `suitable` model may still be slow.
- `parameter_count` alone is not used, because the bytes per parameter depend on quantization.

## 3. With the router

```cpp
arn::core::RoutingPolicy policy{
    .location = arn::core::LocationFilter::local_only,
    .allow_automatic_candidates = true,
    .resources = arn::core::probe_system_resources(),  // the application decides when to probe
};
```

The router skips local models assessed `insufficient_resources` (models with unknown fit stay). It never probes by itself.
