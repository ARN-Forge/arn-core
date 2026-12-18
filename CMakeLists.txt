cmake_minimum_required(VERSION 3.20)

if (POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)
endif()

project(arn_core VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if (MSVC)
    add_compile_options(/utf-8 /EHsc)
endif()

include(CTest)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

# Optional sanitizers (ARN_CORE_SANITIZERS, off by default). Must run before
# any target is defined; see cmake/ArnCoreSanitizers.cmake.
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/ArnCoreSanitizers.cmake)
arn_core_enable_sanitizers()

# Dependencies
find_package(Threads REQUIRED)

if (NOT TARGET nlohmann_json::nlohmann_json)
    find_package(nlohmann_json 3.11.3 QUIET)
    if (NOT nlohmann_json_FOUND)
        include(FetchContent)
        FetchContent_Declare(
            nlohmann_json
            GIT_REPOSITORY https://github.com/nlohmann/json.git
            GIT_TAG v3.11.3
            GIT_SHALLOW TRUE
        )
        FetchContent_GetProperties(nlohmann_json)
        if (NOT nlohmann_json_POPULATED)
            FetchContent_Populate(nlohmann_json)
        endif()
        add_library(nlohmann_json INTERFACE IMPORTED GLOBAL)
        target_include_directories(nlohmann_json INTERFACE
            $<BUILD_INTERFACE:${nlohmann_json_SOURCE_DIR}/include>
        )
        add_library(nlohmann_json::nlohmann_json ALIAS nlohmann_json)
    endif()
endif()

# HTTPS support through OpenSSL. ON keeps the previous behavior. OFF builds an
# HTTP-only library without OpenSSL, for local endpoints such as Ollama or
# llama.cpp on 127.0.0.1; https:// endpoints are then rejected with a clear error.
option(ARN_CORE_WITH_TLS "Build with HTTPS support (requires OpenSSL)" ON)

# cpp-httplib: arn-core is the only provider and uses a patched v0.18.3
# (see cmake/ArnCoreHttplib.cmake and third_party/cpp-httplib/README.md).
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/ArnCoreHttplib.cmake)
arn_core_add_httplib()

add_library(arn_core
    src/version.cpp
    src/error.cpp
    src/context/token_estimator.cpp
    src/context/context_manager.cpp
    src/persistence/conversation_store.cpp
    src/net/http_client.cpp
    src/net/model_parser.cpp
    src/tool/tool_registry.cpp
    src/tool/tool_permissions.cpp
    src/tool/tool_schema.cpp
    src/tool/tool_executor.cpp
    src/routing/provider_registry.cpp
    src/routing/model_router.cpp
    src/system/resource_probe.cpp
    src/providers/provider_utils.cpp
    src/providers/model_provider.cpp
    src/providers/gemini_provider.cpp
    src/providers/deepseek_provider.cpp
    src/providers/openai_provider.cpp
    src/providers/openrouter_provider.cpp
    src/providers/omniroute_provider.cpp
    src/providers/local_provider.cpp
    src/providers/chat_model_provider.cpp
    src/providers/provider_factory.cpp
    src/agent/agent_session.cpp
    src/agent/agent_registry.cpp
    src/agent/agent_runtime.cpp
)

# Optional coding module (Stage 5): the standard coding-agent profiles
# (Explorer, Planner, Coder, Reviewer) and the fixed four-stage orchestrator.
# The generic core (sessions, runtime, tools, context, persistence) does not
# depend on it. ON by default for existing users such as ARN Code.
option(ARN_CORE_WITH_CODING_WORKFLOW "Build the optional coding workflow module (standard agents, orchestrator)" ON)
if (ARN_CORE_WITH_CODING_WORKFLOW)
    target_sources(arn_core PRIVATE
        src/coding/standard_agents.cpp
        src/coding/agent_orchestrator.cpp)
    target_compile_definitions(arn_core PUBLIC ARN_CORE_CODING_WORKFLOW=1)
else()
    target_compile_definitions(arn_core PUBLIC ARN_CORE_CODING_WORKFLOW=0)
endif()

set_target_properties(arn_core PROPERTIES EXPORT_NAME core)
add_library(arn::core ALIAS arn_core)
add_library(arn::arn_core ALIAS arn_core)

target_include_directories(arn_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE
        src
)

target_compile_features(arn_core PUBLIC cxx_std_23)

target_link_libraries(arn_core
    PUBLIC
        $<BUILD_INTERFACE:nlohmann_json::nlohmann_json>
        $<INSTALL_INTERFACE:nlohmann_json::nlohmann_json>
        arn_core_httplib
        Threads::Threads
)

if (MSVC)
    target_compile_options(arn_core PRIVATE /utf-8)
endif()

# Installation and packaging (only when built as top-level project)
if (CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    install(TARGETS arn_core arn_core_httplib
        EXPORT arn_coreTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    )

    if (ARN_CORE_WITH_CODING_WORKFLOW)
        install(DIRECTORY include/
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
        )
    else()
        # Without the coding module, its headers are not installed.
        install(DIRECTORY include/
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
            PATTERN "coding" EXCLUDE
            PATTERN "agent_orchestrator.hpp" EXCLUDE
        )
    endif()

    # The patched httplib.h ships with arn-core, so installed consumers compile
    # against exactly the header the library was built with.
    install(FILES "${ARN_CORE_HTTPLIB_HEADER}"
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/arn/core/third_party/cpp-httplib
    )

    install(EXPORT arn_coreTargets
        FILE arn_coreTargets.cmake
        NAMESPACE arn::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/arn_core
    )

    set(ARN_CORE_CONFIG_INSTALL_DIR "${CMAKE_INSTALL_LIBDIR}/cmake/arn_core")

    configure_package_config_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/arn_coreConfig.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/arn_coreConfig.cmake
        INSTALL_DESTINATION ${ARN_CORE_CONFIG_INSTALL_DIR}
    )

    write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/arn_coreConfigVersion.cmake
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMinorVersion
    )

    install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/arn_coreConfig.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/arn_coreConfigVersion.cmake
        DESTINATION ${ARN_CORE_CONFIG_INSTALL_DIR}
    )
endif()


# Benchmarks (opt-in; not part of CTest). Defined before the tests so the
# Windows runtime-DLL deployment below can include the benchmark executable.
option(ARN_CORE_BUILD_BENCHMARKS "Build the arn_core_bench memory baseline" OFF)
if (ARN_CORE_BUILD_BENCHMARKS)
    add_subdirectory(bench)
endif()

# Tests
if (BUILD_TESTING)
    add_executable(arn_core_agent_runtime_test tests/agent_runtime_test.cpp)
    target_link_libraries(arn_core_agent_runtime_test PRIVATE arn::core)
    add_test(NAME arn_core_agent_runtime COMMAND arn_core_agent_runtime_test)

    # Coding module tests (standard profiles and the four-stage orchestrator).
    set(_arn_coding_tests)
    if (ARN_CORE_WITH_CODING_WORKFLOW)
        add_executable(arn_core_agent_registry_test tests/agent_registry_test.cpp)
        target_link_libraries(arn_core_agent_registry_test PRIVATE arn::core)
        add_test(NAME arn_core_agent_registry COMMAND arn_core_agent_registry_test)

        add_executable(arn_core_agent_orchestrator_test tests/agent_orchestrator_test.cpp)
        target_link_libraries(arn_core_agent_orchestrator_test PRIVATE arn::core)
        add_test(NAME arn_core_agent_orchestrator COMMAND arn_core_agent_orchestrator_test)
        set(_arn_coding_tests arn_core_agent_registry_test arn_core_agent_orchestrator_test)
    endif()
    # Header-only data model: deliberately builds without provider/network dependencies.
    add_executable(arn_core_agent_data_test tests/agent_data_test.cpp)
    target_include_directories(arn_core_agent_data_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_features(arn_core_agent_data_test PRIVATE cxx_std_23)
    add_test(NAME arn_core_agent_data COMMAND arn_core_agent_data_test)

    add_executable(arn_core_sse_test tests/sse_decoder_test.cpp)
    target_link_libraries(arn_core_sse_test PRIVATE arn::core)
    add_test(NAME arn_core_sse COMMAND arn_core_sse_test)

    add_executable(arn_core_retry_test tests/http_retry_test.cpp)
    target_link_libraries(arn_core_retry_test PRIVATE arn::core)
    add_test(NAME arn_core_retry COMMAND arn_core_retry_test)

    # Per-request HTTP cancellation in the patched cpp-httplib; local servers only.
    add_executable(arn_core_http_interrupt_test tests/http_interrupt_test.cpp)
    target_link_libraries(arn_core_http_interrupt_test PRIVATE arn::core)
    add_test(NAME arn_core_http_interrupt COMMAND arn_core_http_interrupt_test)
    set_tests_properties(arn_core_http_interrupt PROPERTIES TIMEOUT 300)

    # Token-only cancellation of requests to servers that stall inside a TLS
    # record, stop reading, or resolve slowly; local servers only.
    add_executable(arn_core_http_stall_test tests/http_stall_test.cpp)
    target_link_libraries(arn_core_http_stall_test PRIVATE arn::core)
    add_test(NAME arn_core_http_stall COMMAND arn_core_http_stall_test)
    set_tests_properties(arn_core_http_stall PROPERTIES TIMEOUT 300)

    add_executable(arn_core_tool_registry_test tests/tool_registry_test.cpp)
    target_link_libraries(arn_core_tool_registry_test PRIVATE arn::core)
    add_test(NAME arn_core_tool_registry COMMAND arn_core_tool_registry_test)

    add_executable(arn_core_provider_test tests/provider_test.cpp)
    target_include_directories(arn_core_provider_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(arn_core_provider_test PRIVATE arn::core)
    add_test(NAME arn_core_provider COMMAND arn_core_provider_test)

    add_executable(arn_core_agent_session_test tests/agent_session_test.cpp)
    target_include_directories(arn_core_agent_session_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(arn_core_agent_session_test PRIVATE arn::core)
    add_test(NAME arn_core_agent_session COMMAND arn_core_agent_session_test)

    add_executable(arn_core_openrouter_test tests/openrouter_test.cpp)
    target_include_directories(arn_core_openrouter_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(arn_core_openrouter_test PRIVATE arn::core)
    add_test(NAME arn_core_openrouter COMMAND arn_core_openrouter_test)

    add_executable(arn_core_omniroute_test tests/omniroute_test.cpp)
    target_include_directories(arn_core_omniroute_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(arn_core_omniroute_test PRIVATE arn::core)
    add_test(NAME arn_core_omniroute COMMAND arn_core_omniroute_test)

    # Stage 0 regression tests (loopback servers only).
    add_executable(arn_core_history_trim_test tests/history_trim_test.cpp)
    target_include_directories(arn_core_history_trim_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(arn_core_history_trim_test PRIVATE arn::core)
    add_test(NAME arn_core_history_trim COMMAND arn_core_history_trim_test)

    add_executable(arn_core_tool_arguments_test tests/tool_arguments_test.cpp)
    target_include_directories(arn_core_tool_arguments_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(arn_core_tool_arguments_test PRIVATE arn::core)
    add_test(NAME arn_core_tool_arguments COMMAND arn_core_tool_arguments_test)

    add_executable(arn_core_stream_limits_test tests/stream_limits_test.cpp)
    target_link_libraries(arn_core_stream_limits_test PRIVATE arn::core)
    add_test(NAME arn_core_stream_limits COMMAND arn_core_stream_limits_test)

    add_executable(arn_core_agent_session_concurrency_test tests/agent_session_concurrency_test.cpp)
    target_link_libraries(arn_core_agent_session_concurrency_test PRIVATE arn::core)
    add_test(NAME arn_core_agent_session_concurrency COMMAND arn_core_agent_session_concurrency_test)
    set_tests_properties(arn_core_agent_session_concurrency PROPERTIES TIMEOUT 120)

    add_executable(arn_core_request_body_test tests/request_body_test.cpp)
    target_include_directories(arn_core_request_body_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(arn_core_request_body_test PRIVATE arn::core)
    add_test(NAME arn_core_request_body COMMAND arn_core_request_body_test)

    add_executable(arn_core_model_list_limit_test tests/model_list_limit_test.cpp)
    target_link_libraries(arn_core_model_list_limit_test PRIVATE arn::core)
    add_test(NAME arn_core_model_list_limit COMMAND arn_core_model_list_limit_test)

    # Stage 1: local inference through OpenAI-compatible endpoints (loopback only).
    add_executable(arn_core_local_inference_test tests/local_inference_test.cpp)
    target_include_directories(arn_core_local_inference_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(arn_core_local_inference_test PRIVATE arn::core)
    add_test(NAME arn_core_local_inference COMMAND arn_core_local_inference_test)

    # Stage 2: error model, retry classification, cancellation, redaction.
    add_executable(arn_core_error_model_test tests/error_model_test.cpp)
    target_link_libraries(arn_core_error_model_test PRIVATE arn::core)
    add_test(NAME arn_core_error_model COMMAND arn_core_error_model_test)

    add_executable(arn_core_cancellation_test tests/cancellation_test.cpp)
    target_link_libraries(arn_core_cancellation_test PRIVATE arn::core)
    add_test(NAME arn_core_cancellation COMMAND arn_core_cancellation_test)
    set_tests_properties(arn_core_cancellation PROPERTIES TIMEOUT 120)

    add_executable(arn_core_retry_redaction_test tests/retry_redaction_test.cpp)
    target_link_libraries(arn_core_retry_redaction_test PRIVATE arn::core)
    add_test(NAME arn_core_retry_redaction COMMAND arn_core_retry_redaction_test)

    # Stage 3: provider-neutral messages, stateless IChatModel, session-owned history.
    add_executable(arn_core_chat_model_test tests/chat_model_test.cpp)
    target_include_directories(arn_core_chat_model_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(arn_core_chat_model_test PRIVATE arn::core)
    add_test(NAME arn_core_chat_model COMMAND arn_core_chat_model_test)

    add_executable(arn_core_session_history_test tests/session_history_test.cpp)
    target_link_libraries(arn_core_session_history_test PRIVATE arn::core)
    add_test(NAME arn_core_session_history COMMAND arn_core_session_history_test)

    # Stage 4: context selection and conversation persistence.
    add_executable(arn_core_context_manager_test tests/context_manager_test.cpp)
    target_link_libraries(arn_core_context_manager_test PRIVATE arn::core)
    add_test(NAME arn_core_context_manager COMMAND arn_core_context_manager_test)

    add_executable(arn_core_conversation_store_test tests/conversation_store_test.cpp)
    target_link_libraries(arn_core_conversation_store_test PRIVATE arn::core)
    add_test(NAME arn_core_conversation_store COMMAND arn_core_conversation_store_test)

    add_executable(arn_core_session_context_test tests/session_context_test.cpp)
    target_link_libraries(arn_core_session_context_test PRIVATE arn::core)
    add_test(NAME arn_core_session_context COMMAND arn_core_session_context_test)

    # Stage 5: tool permissions, schema validation, execution pipeline.
    add_executable(arn_core_tool_safety_test tests/tool_safety_test.cpp)
    target_link_libraries(arn_core_tool_safety_test PRIVATE arn::core)
    add_test(NAME arn_core_tool_safety COMMAND arn_core_tool_safety_test)

    add_executable(arn_core_session_tool_safety_test tests/session_tool_safety_test.cpp)
    target_link_libraries(arn_core_session_tool_safety_test PRIVATE arn::core)
    add_test(NAME arn_core_session_tool_safety COMMAND arn_core_session_tool_safety_test)

    # Stage 6: provider registry, model routing with fallback, resource probe.
    add_executable(arn_core_provider_registry_test tests/provider_registry_test.cpp)
    target_link_libraries(arn_core_provider_registry_test PRIVATE arn::core)
    add_test(NAME arn_core_provider_registry COMMAND arn_core_provider_registry_test)

    add_executable(arn_core_model_router_test tests/model_router_test.cpp)
    target_link_libraries(arn_core_model_router_test PRIVATE arn::core)
    add_test(NAME arn_core_model_router COMMAND arn_core_model_router_test)

    add_executable(arn_core_resource_probe_test tests/resource_probe_test.cpp)
    target_link_libraries(arn_core_resource_probe_test PRIVATE arn::core)
    add_test(NAME arn_core_resource_probe COMMAND arn_core_resource_probe_test)

    # Optional check against a real, already running Ollama or llama.cpp server.
    # OFF by default, so ordinary builds never build or run it; when ON it is
    # labelled "integration" and skipped (exit 77) unless ARN_LOCAL_ENDPOINT
    # and ARN_LOCAL_MODEL are set. See docs/local-inference.md.
    option(ARN_CORE_BUILD_INTEGRATION_TESTS "Build tests that need a running local inference server" OFF)
    if (ARN_CORE_BUILD_INTEGRATION_TESTS)
        add_executable(arn_core_local_inference_integration tests/local_inference_integration.cpp)
        target_link_libraries(arn_core_local_inference_integration PRIVATE arn::core)
        add_test(NAME arn_core_local_inference_integration COMMAND arn_core_local_inference_integration)
        set_tests_properties(arn_core_local_inference_integration PROPERTIES
            LABELS integration SKIP_RETURN_CODE 77 TIMEOUT 600)
        if (MSVC)
            target_compile_options(arn_core_local_inference_integration PRIVATE /utf-8)
        endif()
    endif()

    if (WIN32)
        # FindOpenSSL may expose UNKNOWN imported .lib targets, so
        # TARGET_RUNTIME_DLLS alone cannot discover their runtime DLLs.
        # Scan the built PE files instead (supported since CMake 3.16).
        set(_arn_test_targets
            arn_core_agent_runtime_test
            ${_arn_coding_tests}
            arn_core_agent_data_test arn_core_sse_test arn_core_retry_test
            arn_core_http_interrupt_test arn_core_http_stall_test
            arn_core_tool_registry_test arn_core_provider_test
            arn_core_agent_session_test arn_core_openrouter_test
            arn_core_omniroute_test
            arn_core_history_trim_test arn_core_tool_arguments_test
            arn_core_stream_limits_test arn_core_agent_session_concurrency_test
            arn_core_request_body_test arn_core_model_list_limit_test
            arn_core_local_inference_test
            arn_core_error_model_test arn_core_cancellation_test
            arn_core_retry_redaction_test arn_core_chat_model_test
            arn_core_session_history_test arn_core_context_manager_test
            arn_core_conversation_store_test arn_core_session_context_test
            arn_core_tool_safety_test arn_core_session_tool_safety_test
            arn_core_provider_registry_test arn_core_model_router_test arn_core_resource_probe_test)
        # The benchmark needs the same OpenSSL runtime DLLs next to it.
        if (TARGET arn_core_bench)
            list(APPEND _arn_test_targets arn_core_bench)
        endif()
        if (TARGET arn_core_local_inference_integration)
            list(APPEND _arn_test_targets arn_core_local_inference_integration)
        endif()
        set(ARN_TEST_EXECUTABLES "")
        set(ARN_TEST_RUNTIME_DIRS "$<TARGET_FILE_DIR:arn_core>")
        foreach(_target IN LISTS _arn_test_targets)
            list(APPEND ARN_TEST_EXECUTABLES "$<TARGET_FILE:${_target}>")
            list(APPEND ARN_TEST_RUNTIME_DIRS "$<TARGET_FILE_DIR:${_target}>")
        endforeach()
        # Only set for MSVC AddressSanitizer builds (ASan runtime DLL).
        list(APPEND ARN_TEST_RUNTIME_DIRS ${ARN_CORE_SANITIZER_RUNTIME_DIRS})
        # Derive search hints from the selected dependency installation, not PATH.
        foreach(_include IN LISTS OPENSSL_INCLUDE_DIR)
            get_filename_component(_prefix "${_include}" DIRECTORY)
            list(APPEND ARN_TEST_RUNTIME_DIRS "${_prefix}/bin" "${_prefix}")
        endforeach()
        if (OPENSSL_ROOT_DIR)
            list(APPEND ARN_TEST_RUNTIME_DIRS "${OPENSSL_ROOT_DIR}/bin" "${OPENSSL_ROOT_DIR}")
        endif()
        foreach(_target OpenSSL::SSL OpenSSL::Crypto)
            if (TARGET ${_target})
                list(APPEND ARN_TEST_RUNTIME_DIRS "$<TARGET_FILE_DIR:${_target}>")
            endif()
        endforeach()
        # Script mode has no compiler detection; reuse the selected toolchain.
        if (MSVC)
            get_filename_component(_linker_dir "${CMAKE_LINKER}" DIRECTORY)
            find_program(ARN_TEST_PE_SCANNER NAMES dumpbin HINTS "${_linker_dir}" REQUIRED)
            set(ARN_TEST_PE_TOOL dumpbin)
        else()
            get_filename_component(_objdump_dir "${CMAKE_OBJDUMP}" DIRECTORY)
            find_program(ARN_TEST_PE_SCANNER NAMES objdump HINTS "${_objdump_dir}" REQUIRED)
            set(ARN_TEST_PE_TOOL objdump)
        endif()
        configure_file(cmake/DeployTestRuntime.cmake.in
            "${CMAKE_CURRENT_BINARY_DIR}/DeployTestRuntime.configured.cmake" @ONLY)
        file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/DeployTestRuntime-$<CONFIG>.cmake"
            INPUT "${CMAKE_CURRENT_BINARY_DIR}/DeployTestRuntime.configured.cmake")
        # Runs even when linking is up-to-date; one deployment avoids parallel copy races.
        add_custom_target(arn_core_test_runtime ALL
            COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_BINARY_DIR}/DeployTestRuntime-$<CONFIG>.cmake"
            DEPENDS ${_arn_test_targets}
            COMMENT "Deploying runtime dependencies for ARN Core tests"
            VERBATIM)
    endif()

    if (MSVC)
        target_compile_options(arn_core_agent_runtime_test PRIVATE /utf-8)
        foreach (_arn_coding_test IN LISTS _arn_coding_tests)
            target_compile_options(${_arn_coding_test} PRIVATE /utf-8)
        endforeach()
        target_compile_options(arn_core_agent_data_test PRIVATE /utf-8)
        target_compile_options(arn_core_sse_test PRIVATE /utf-8)
        target_compile_options(arn_core_retry_test PRIVATE /utf-8)
        target_compile_options(arn_core_http_interrupt_test PRIVATE /utf-8)
        target_compile_options(arn_core_http_stall_test PRIVATE /utf-8)
        target_compile_options(arn_core_tool_registry_test PRIVATE /utf-8)
        target_compile_options(arn_core_provider_test PRIVATE /utf-8)
        target_compile_options(arn_core_agent_session_test PRIVATE /utf-8)
        target_compile_options(arn_core_openrouter_test PRIVATE /utf-8)
        target_compile_options(arn_core_omniroute_test PRIVATE /utf-8)
        target_compile_options(arn_core_history_trim_test PRIVATE /utf-8)
        target_compile_options(arn_core_tool_arguments_test PRIVATE /utf-8)
        target_compile_options(arn_core_stream_limits_test PRIVATE /utf-8)
        target_compile_options(arn_core_agent_session_concurrency_test PRIVATE /utf-8)
        target_compile_options(arn_core_request_body_test PRIVATE /utf-8)
        target_compile_options(arn_core_model_list_limit_test PRIVATE /utf-8)
        target_compile_options(arn_core_local_inference_test PRIVATE /utf-8)
        target_compile_options(arn_core_error_model_test PRIVATE /utf-8)
        target_compile_options(arn_core_cancellation_test PRIVATE /utf-8)
        target_compile_options(arn_core_retry_redaction_test PRIVATE /utf-8)
        target_compile_options(arn_core_chat_model_test PRIVATE /utf-8)
        target_compile_options(arn_core_session_history_test PRIVATE /utf-8)
        target_compile_options(arn_core_context_manager_test PRIVATE /utf-8)
        target_compile_options(arn_core_conversation_store_test PRIVATE /utf-8)
        target_compile_options(arn_core_session_context_test PRIVATE /utf-8)
        target_compile_options(arn_core_tool_safety_test PRIVATE /utf-8)
        target_compile_options(arn_core_session_tool_safety_test PRIVATE /utf-8)
        target_compile_options(arn_core_provider_registry_test PRIVATE /utf-8)
        target_compile_options(arn_core_model_router_test PRIVATE /utf-8)
        target_compile_options(arn_core_resource_probe_test PRIVATE /utf-8)
    endif()
endif()

# Examples
option(ARN_CORE_BUILD_EXAMPLES "Build example applications" OFF)
if (ARN_CORE_BUILD_EXAMPLES)
    add_subdirectory(examples/basic_agent)
endif()

