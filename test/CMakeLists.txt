cmake_minimum_required(VERSION 3.28)
project(Halide_tests)

# The test suite can be built either as part of the top-level Halide build or
# as a standalone project against an installed Halide package.
if (PROJECT_IS_TOP_LEVEL)
    option(Halide_ENABLE_MEMCHECK
        "Configure the build tree so 'ctest -T memcheck' runs tests under valgrind" OFF
    )
    if (Halide_ENABLE_MEMCHECK)
        set(MEMORYCHECK_COMMAND_OPTIONS "--error-exitcode=1 --track-origins=yes"
            CACHE STRING "Options passed to valgrind by 'ctest -T memcheck'"
        )
        set(MEMORYCHECK_SUPPRESSIONS_FILE "${CMAKE_CURRENT_SOURCE_DIR}/valgrind.supp"
            CACHE FILEPATH "Valgrind suppressions file for 'ctest -T memcheck'"
        )
        include(CTest)
    else ()
        enable_testing()
    endif ()

    cmake_path(SET Halide_SOURCE_DIR NORMALIZE "${CMAKE_CURRENT_SOURCE_DIR}/..")
    list(PREPEND CMAKE_MODULE_PATH "${Halide_SOURCE_DIR}/cmake")
    include(HalideFeatures)

    get_property(is_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
    if (NOT is_multi_config AND CMAKE_BUILD_TYPE STREQUAL "")
        string(JOIN "" error_message
            "Halide tests cannot be built when CMAKE_BUILD_TYPE is empty. "
            "Please set CMAKE_BUILD_TYPE to one of the standard types: "
            "Debug, Release, RelWithDebInfo, or MinSizeRel."
        )
        message(FATAL_ERROR "${error_message}")
    endif ()

    if (CMAKE_SYSTEM_NAME MATCHES "Windows")
        set(CMAKE_OBJECT_PATH_MAX 260)
        set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/bin")

        if (VCPKG_APPLOCAL_DEPS)
            set(X_VCPKG_APPLOCAL_DEPS_SERIALIZED ON)
        endif ()
    endif ()

    set(CMAKE_CXX_STANDARD 17 CACHE STRING "The C++ standard to use. Halide requires 17 or higher.")
    option(CMAKE_CXX_STANDARD_REQUIRED
        "When enabled, the value of CMAKE_CXX_STANDARD is a requirement." ON
    )
    option(CMAKE_CXX_EXTENSIONS
        "When enabled, compiler-specific language extensions are enabled (e.g. -std=gnu++17)" OFF
    )
    if (CMAKE_CXX_STANDARD LESS 17)
        message(
            FATAL_ERROR "Halide requires C++17 or newer but CMAKE_CXX_STANDARD=${CMAKE_CXX_STANDARD}"
        )
    endif ()

    set(CMAKE_FIND_FRAMEWORK LAST)

    Halide_feature(Halide_BUILDING_IN_CI "Enable if building in CI" OFF ADVANCED)
    Halide_feature(
        Halide_CCACHE_BUILD "Build with CCache as best configured for Halide" OFF ADVANCED
    )
    if (Halide_CCACHE_BUILD)
        find_program(CCACHE_PROGRAM ccache REQUIRED)

        set(Halide_CCACHE_PARAMS
            CCACHE_CPP2=yes
            CCACHE_HASHDIR=yes
            CCACHE_SLOPPINESS=pch_defines,time_macros,include_file_mtime,include_file_ctime
            CACHE STRING "Parameters to pass through to ccache"
        )
        mark_as_advanced(Halide_CCACHE_PARAMS)

        set(CMAKE_C_COMPILER_LAUNCHER
            ${CMAKE_COMMAND} -E env ${Halide_CCACHE_PARAMS} ${CCACHE_PROGRAM}
        )
        set(CMAKE_CXX_COMPILER_LAUNCHER
            ${CMAKE_COMMAND} -E env ${Halide_CCACHE_PARAMS} ${CCACHE_PROGRAM}
        )

        if (CMAKE_C_COMPILER_ID MATCHES "Clang")
            string(APPEND CMAKE_C_FLAGS " -Xclang -fno-pch-timestamp")
        endif ()
        if (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            string(APPEND CMAKE_CXX_FLAGS " -Xclang -fno-pch-timestamp")
        endif ()
    endif ()

    option(THREADS_PREFER_PTHREAD_FLAG
        "When enabled, prefer to use the -pthread flag to explicit linking" ON
    )
    find_package(Threads REQUIRED)
    find_package(Halide REQUIRED)
    if (WITH_AUTOSCHEDULERS)
        find_package(HalideAutoschedulers REQUIRED HINTS "${_Halide_AUTOSCHEDULERS_DIR}")
    endif ()
endif ()

include(HalideTestHelpers)
include(CheckCXXCompilerFlag)

# All test targets in this directory (and its subdirectories) must be built
# with the same visibility settings, since they reuse a common precompiled
# <Halide.h> header via target_precompile_headers(REUSE_FROM) -- otherwise
# Clang rejects the PCH with "default visibility for functions and variables
# differs in PCH file vs. current file".
set(CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS OFF)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN TRUE)

# _test_internal is not itself a test; it exists purely so that the other
# test executables below can reuse its precompiled <Halide.h> header via
# target_precompile_headers(REUSE_FROM). HalideTestHelpers depends on this
# target being present when JIT tests are built.
if (TARGET Halide::Halide)
    add_executable(_test_internal EXCLUDE_FROM_ALL pch_helper.cpp)
    target_link_libraries(_test_internal PRIVATE Halide::Test Halide::TerminateHandler)
    target_precompile_headers(_test_internal PRIVATE <Halide.h>)
    if (NOT Halide_TARGET MATCHES "wasm")
        # The PCH must be compiled with the same warning flags as the targets that
        # reuse it (via REUSE_FROM) -- MSVC in particular treats a mismatched
        # warning level as an error under /WX.
        set_halide_compiler_warnings(_test_internal)
    endif ()
    if (Halide_CCACHE_BUILD)
        if (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            target_compile_options(
                _test_internal
                PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-Xclang -fno-pch-timestamp>"
            )
        endif ()
    endif ()
endif ()

Halide_feature(WITH_TEST_AUTO_SCHEDULE "Build autoscheduler tests" AUTO DEPENDS WITH_AUTOSCHEDULERS)
if (WITH_TEST_AUTO_SCHEDULE)
    add_subdirectory(autoschedulers)
endif ()

Halide_feature(WITH_TEST_CORRECTNESS "Build correctness tests" ON)
if (WITH_TEST_CORRECTNESS)
    add_subdirectory(correctness)
endif ()

Halide_feature(WITH_TEST_WARNING "Build warning tests" ON)
if (WITH_TEST_WARNING)
    add_subdirectory(warning)
endif ()

Halide_feature(WITH_TEST_PERFORMANCE "Build performance tests" ON)
if (WITH_TEST_PERFORMANCE)
    add_subdirectory(performance)
endif ()

Halide_feature(WITH_TEST_GENERATOR "Build generator tests" ON)
if (WITH_TEST_GENERATOR)
    add_subdirectory(generator)
endif ()

# FIXME: Disable the runtime tests for MSVC until we have a MS compatible header.
#
# The runtime tests include src/runtime/runtime_internal.h which was written
# to only support clang (GCC's front end is close enough it works fine as well).
# We originally setup the tests to compile with clang (in the same way as the actual
# runtime bitcode files), but that wasn't very clean and didn't integrate well with
# the other tests, so we switched to just using the native system compiler.
# Sadly MSVC isn't compatible with the current runtime_internal.h which would need
# some platform specific ifdefs for attributes and types that are causing compile
# errors.
#
Halide_feature(WITH_TEST_RUNTIME "Build runtime tests" AUTO DEPENDS NOT MSVC)
if (WITH_TEST_RUNTIME)
    add_subdirectory(runtime)
endif ()

# FIXME: failing_with_issue is dead code :)

Halide_feature(WITH_TEST_FUZZ "Build fuzz tests" ON)
if (WITH_TEST_FUZZ)
    add_subdirectory(fuzz)
endif ()

Halide_feature(WITH_TEST_DEBUGGER "Build debugger-integration tests" ON)
if (WITH_TEST_DEBUGGER)
    add_subdirectory(debugger)
endif ()

add_test(
    NAME filter_dll_exports
    COMMAND
        "${CMAKE_COMMAND}" "-DSCRIPT=${Halide_SOURCE_DIR}/cmake/FilterDllExports.cmake"
        "-DDIR=${CMAKE_CURRENT_SOURCE_DIR}/filter_dll_exports"
        "-DOUT=${CMAKE_CURRENT_BINARY_DIR}/filter_dll_exports.out.def" -P
        "${CMAKE_CURRENT_SOURCE_DIR}/filter_dll_exports/run.cmake"
)
