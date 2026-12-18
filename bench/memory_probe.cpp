#include "memory_probe.hpp"

#include <atomic>
#include <cstdlib>
#include <fstream>
#include <new>
#include <sstream>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#include <sys/utsname.h>
#endif

#ifndef ARN_BENCH_BUILD_CONFIG
#define ARN_BENCH_BUILD_CONFIG "unknown"
#endif

namespace arn::bench {
namespace {

std::atomic<std::uint64_t> g_allocations{0};
std::atomic<std::uint64_t> g_bytes_total{0};
std::atomic<std::int64_t> g_live{0};
std::atomic<std::int64_t> g_peak{0};
thread_local bool g_track = false;

// Every allocation carries a 16-byte header so frees on any thread can tell
// whether (and how much) to subtract. 16 bytes keeps the default new alignment.
struct alignas(16) Header {
    std::size_t size;
    std::size_t tracked;
};
static_assert(sizeof(Header) == 16);

void* allocate(std::size_t size) {
    auto* header = static_cast<Header*>(std::malloc(sizeof(Header) + (size ? size : 1)));
    if (!header)
        return nullptr;
    header->size = size;
    header->tracked = g_track ? 1u : 0u;
    if (header->tracked) {
        g_allocations.fetch_add(1, std::memory_order_relaxed);
        g_bytes_total.fetch_add(size, std::memory_order_relaxed);
        const auto live = g_live.fetch_add(static_cast<std::int64_t>(size),
                                           std::memory_order_relaxed) +
                          static_cast<std::int64_t>(size);
        auto peak = g_peak.load(std::memory_order_relaxed);
        while (live > peak &&
               !g_peak.compare_exchange_weak(peak, live, std::memory_order_relaxed)) {
        }
    }
    return header + 1;
}

void release(void* pointer) noexcept {
    if (!pointer)
        return;
    auto* header = static_cast<Header*>(pointer) - 1;
    if (header->tracked)
        g_live.fetch_sub(static_cast<std::int64_t>(header->size), std::memory_order_relaxed);
    std::free(header);
}

} // namespace

void set_heap_tracking(bool enabled) noexcept { g_track = enabled; }

HeapStats heap_stats() noexcept {
    return {g_allocations.load(), g_bytes_total.load(), g_live.load(), g_peak.load()};
}

void reset_heap_window() noexcept {
    g_allocations.store(0);
    g_bytes_total.store(0);
    g_peak.store(g_live.load());
}

#if defined(_WIN32)

ProcessMemory sample_process_memory() {
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (!GetProcessMemoryInfo(GetCurrentProcess(),
                              reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                              sizeof(counters)))
        return {};
    return {true, counters.WorkingSetSize, counters.PeakWorkingSetSize, counters.PrivateUsage,
            counters.PeakPagefileUsage};
}

const char* const* process_memory_labels() {
    static const char* const labels[] = {"WorkingSet", "PeakWorkingSet", "PrivateUsage",
                                         "PeakCommit(PeakPagefileUsage)"};
    return labels;
}

#else

ProcessMemory sample_process_memory() {
    ProcessMemory result;
    std::ifstream status("/proc/self/status");
    std::string key;
    while (status >> key) {
        std::uint64_t value_kb = 0;
        if (key == "VmRSS:" && status >> value_kb) {
            result.working_set = value_kb * 1024;
            result.available = true;
        } else if (key == "VmHWM:" && status >> value_kb) {
            result.peak_working_set = value_kb * 1024;
        } else if (key == "RssAnon:" && status >> value_kb) {
            result.private_bytes = value_kb * 1024;
        }
        status.ignore(1 << 12, '\n');
    }
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) == 0) {
        // ru_maxrss is kilobytes on Linux.
        result.peak_commit = static_cast<std::uint64_t>(usage.ru_maxrss) * 1024;
        result.available = true;
    }
    return result;
}

const char* const* process_memory_labels() {
    static const char* const labels[] = {"VmRSS", "VmHWM", "RssAnon", "ru_maxrss"};
    return labels;
}

#endif

EnvironmentInfo environment_info() {
    EnvironmentInfo info;
    std::ostringstream compiler;
#if defined(__clang__)
    compiler << "Clang " << __clang_major__ << '.' << __clang_minor__ << '.' << __clang_patchlevel__;
#elif defined(_MSC_VER)
    compiler << "MSVC " << _MSC_FULL_VER;
#elif defined(__GNUC__)
    compiler << "GCC " << __GNUC__ << '.' << __GNUC_MINOR__ << '.' << __GNUC_PATCHLEVEL__;
#else
    compiler << "unknown";
#endif
    info.compiler = compiler.str();
    info.build_config = ARN_BENCH_BUILD_CONFIG;
#if !defined(NDEBUG)
    info.build_config += " (assertions enabled)";
#endif

#if defined(_WIN32)
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW version{};
    version.dwOSVersionInfoSize = sizeof(version);
    if (const auto ntdll = GetModuleHandleW(L"ntdll.dll")) {
        if (const auto fn = reinterpret_cast<RtlGetVersionFn>(
                reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion"))))
            fn(&version);
    }
    info.os = "Windows " + std::to_string(version.dwMajorVersion) + "." +
              std::to_string(version.dwMinorVersion) + " build " +
              std::to_string(version.dwBuildNumber);
#else
    utsname name{};
    if (uname(&name) == 0)
        info.os = std::string(name.sysname) + " " + name.release + " " + name.machine;
    else
        info.os = "unknown";
#endif
    return info;
}

} // namespace arn::bench

// ---- Global allocation hooks (non-aligned forms only) ----------------------
// Aligned forms keep the default implementation; they are paired with their
// own default deletes, so mixing is not possible.

void* operator new(std::size_t size) {
    if (void* pointer = arn::bench::allocate(size))
        return pointer;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) {
    if (void* pointer = arn::bench::allocate(size))
        return pointer;
    throw std::bad_alloc();
}
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    return arn::bench::allocate(size);
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    return arn::bench::allocate(size);
}
void operator delete(void* pointer) noexcept { arn::bench::release(pointer); }
void operator delete[](void* pointer) noexcept { arn::bench::release(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { arn::bench::release(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { arn::bench::release(pointer); }
void operator delete(void* pointer, const std::nothrow_t&) noexcept { arn::bench::release(pointer); }
void operator delete[](void* pointer, const std::nothrow_t&) noexcept {
    arn::bench::release(pointer);
}
