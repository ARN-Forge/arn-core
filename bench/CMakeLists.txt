# Memory/allocation baseline for ARN Core. Opt-in (ARN_CORE_BUILD_BENCHMARKS)
# and deliberately not registered with CTest: benchmarks are not pass/fail
# unit tests. See bench/README.md.

add_executable(arn_core_bench
    arn_core_bench.cpp
    memory_probe.cpp
)
target_link_libraries(arn_core_bench PRIVATE arn::core)
target_compile_definitions(arn_core_bench PRIVATE ARN_BENCH_BUILD_CONFIG="$<CONFIG>")

if (WIN32)
    target_link_libraries(arn_core_bench PRIVATE psapi)
endif()

if (MSVC)
    target_compile_options(arn_core_bench PRIVATE /utf-8)
endif()
