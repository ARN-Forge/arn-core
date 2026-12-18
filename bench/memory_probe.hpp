// Process memory and client-thread heap measurement for arn_core_bench.
//
// Two independent kinds of numbers are reported:
//   * OS process counters (whole process, including the in-process mock
//     server's threads): current/peak working set (Windows) or VmRSS/VmHWM
//     (Linux), plus private/committed bytes where the OS exposes them.
//   * Tracked heap counters: bytes allocated through global operator new on
//     threads that explicitly enabled tracking (the benchmark's client thread).
//     The mock server never enables tracking, so these isolate ARN Core's own
//     allocations from the test fixture.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace arn::bench {

struct ProcessMemory {
    bool available{false};
    std::uint64_t working_set{0};       // Windows WorkingSetSize / Linux VmRSS
    std::uint64_t peak_working_set{0};  // Windows PeakWorkingSetSize / Linux VmHWM
    std::uint64_t private_bytes{0};     // Windows PrivateUsage / Linux RssAnon
    std::uint64_t peak_commit{0};       // Windows PeakPagefileUsage / Linux ru_maxrss (bytes)
};

[[nodiscard]] ProcessMemory sample_process_memory();

// Labels for the four ProcessMemory fields on this platform.
[[nodiscard]] const char* const* process_memory_labels();

struct HeapStats {
    std::uint64_t allocations{0};   // number of tracked operator new calls
    std::uint64_t bytes_total{0};   // sum of tracked allocation sizes
    std::int64_t live_bytes{0};     // tracked bytes not yet freed
    std::int64_t peak_live_bytes{0};// high-water mark of live_bytes since last reset
};

// Enables or disables tracking for allocations made on the calling thread.
void set_heap_tracking(bool enabled) noexcept;
[[nodiscard]] HeapStats heap_stats() noexcept;
// Resets the counters (except live_bytes, which reflects real outstanding
// allocations) and starts a new peak window at the current live level.
void reset_heap_window() noexcept;

struct EnvironmentInfo {
    std::string compiler;
    std::string build_config;
    std::string os;
};

[[nodiscard]] EnvironmentInfo environment_info();

} // namespace arn::bench
