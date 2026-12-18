# Optional sanitizer builds for arn-core's own library, tests and benchmark.
#
#   -DARN_CORE_SANITIZERS="address;undefined"   (GCC / Clang)
#   -DARN_CORE_SANITIZERS=thread                (GCC / Clang)
#   -DARN_CORE_SANITIZERS=address               (MSVC, Clang)
#
# Empty (the default) changes nothing. Unsupported combinations stop the
# configure step with an explanation instead of being silently ignored:
#   * address and thread cannot be combined;
#   * MSVC (cl.exe) supports only `address`;
#   * clang-cl is not configured here (use clang++ or cl.exe).
# Flags are added at directory scope, so they apply to the targets arn-core
# defines (library, tests, benchmark), not to targets of a parent project.

set(ARN_CORE_SANITIZERS "" CACHE STRING
    "Sanitizers for arn-core's own targets: address, undefined, thread (semicolon-separated). Empty disables.")

function(arn_core_enable_sanitizers)
    if (NOT ARN_CORE_SANITIZERS)
        return()
    endif()

    set(_requested ${ARN_CORE_SANITIZERS})
    list(REMOVE_DUPLICATES _requested)
    foreach(_sanitizer IN LISTS _requested)
        if (NOT _sanitizer MATCHES "^(address|undefined|thread)$")
            message(FATAL_ERROR "arn-core: unknown sanitizer '${_sanitizer}' in ARN_CORE_SANITIZERS "
                                "(supported: address, undefined, thread).")
        endif()
    endforeach()
    if ("address" IN_LIST _requested AND "thread" IN_LIST _requested)
        message(FATAL_ERROR "arn-core: AddressSanitizer and ThreadSanitizer cannot be combined; "
                            "configure two separate build directories.")
    endif()
    if (NOT CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
        message(WARNING "arn-core: ARN_CORE_SANITIZERS instruments arn-core's targets only; "
                        "the parent project must enable the same sanitizer for linking to succeed.")
    endif()

    if (CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
        if (NOT _requested STREQUAL "address")
            message(FATAL_ERROR "arn-core: MSVC supports only ARN_CORE_SANITIZERS=address "
                                "(requested: ${ARN_CORE_SANITIZERS}). Use GCC or Clang on Linux "
                                "for undefined/thread.")
        endif()
        # /RTC* and incremental linking are incompatible with MSVC ASan.
        foreach(_var CMAKE_CXX_FLAGS CMAKE_CXX_FLAGS_DEBUG CMAKE_C_FLAGS CMAKE_C_FLAGS_DEBUG)
            string(REGEX REPLACE "/RTC[1csu]+" "" _value "${${_var}}")
            set(${_var} "${_value}" PARENT_SCOPE)
        endforeach()
        add_compile_options(/fsanitize=address /Zi)
        add_link_options(/INCREMENTAL:NO /DEBUG)
        # The ASan runtime DLL lives next to cl.exe; the Windows test-runtime
        # deployment adds this directory to its search path.
        get_filename_component(_msvc_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
        set(ARN_CORE_SANITIZER_RUNTIME_DIRS "${_msvc_bin}" PARENT_SCOPE)
    elseif (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        if (CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
            message(FATAL_ERROR "arn-core: sanitizers are not configured for clang-cl; "
                                "use clang++ (GNU-style driver) or cl.exe for address.")
        endif()
        list(JOIN _requested "," _list)
        add_compile_options(-fsanitize=${_list} -fno-omit-frame-pointer -g)
        add_link_options(-fsanitize=${_list})
        if ("undefined" IN_LIST _requested)
            # Make every UB report fail the test instead of only printing.
            add_compile_options(-fno-sanitize-recover=undefined)
        endif()
    else()
        message(FATAL_ERROR "arn-core: ARN_CORE_SANITIZERS is not supported for compiler "
                            "'${CMAKE_CXX_COMPILER_ID}'.")
    endif()
    message(STATUS "arn-core: sanitizers enabled: ${ARN_CORE_SANITIZERS}")
endfunction()
