cmake_minimum_required(VERSION 3.28)
project(Halide_tests)

# The test suite can be built either as part of the top-level Halide build or
# as a standalone project against an installed Halide package.
if (PROJECT_IS_TOP_LEVEL)
    cmake_path(SET Halide_SOURCE_DIR NORMALIZE "${CMAKE_CURRENT_SOURCE_DIR}/..")
    list(PREPEND CMAKE_MODULE_PATH "${Halide_SOURCE_DIR}/cmake")
    include(HalideFeatures)
    include(HalideProjectSetup)

    Halide_feature(Halide_BUILDING_IN_CI "Enable if building in CI" OFF ADVANCED)

    find_package(Halide REQUIRED)
    if (NOT DEFINED WITH_AUTOSCHEDULERS)
        # When cross-compiling without the JIT component, HalideConfig does not
        # load HalideCompiler (which sets WITH_AUTOSCHEDULERS). Probe the
        # ARCH_INDEPENDENT HalideAutoschedulers package directly instead so
        # cross-compiled AOT generator tests keep autoscheduler coverage.
        find_package(HalideAutoschedulers QUIET HINTS "${_Halide_AUTOSCHEDULERS_DIR}")
        option(WITH_AUTOSCHEDULERS
            "Build tests that use the Halide autoschedulers" ${HalideAutoschedulers_FOUND}
        )
    elseif (WITH_AUTOSCHEDULERS)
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

# When cross-compiling test/ standalone against an installed Halide package
# (without requesting the JIT component), HalideConfig intentionally skips
# loading the host-architecture HalideCompiler package so only AOT generator
# tests are built. In that configuration Halide::Halide is absent, so skip
# building the JIT PCH target and default JIT-dependent test suites to OFF.
if (TARGET Halide::Halide)
    set(_Halide_has_jit TRUE)

    # _test_internal is not itself a test; it exists purely so that the other
    # test executables below can reuse its precompiled <Halide.h> header via
    # target_precompile_headers(REUSE_FROM). HalideTestHelpers depends on this
    # target being present when JIT tests are built.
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
else ()
    set(_Halide_has_jit FALSE)
endif ()

Halide_feature(
    WITH_TEST_AUTO_SCHEDULE "Build autoscheduler tests" AUTO
    DEPENDS WITH_AUTOSCHEDULERS AND _Halide_has_jit
)
if (WITH_TEST_AUTO_SCHEDULE)
    add_subdirectory(autoschedulers)
endif ()

Halide_feature(WITH_TEST_CORRECTNESS "Build correctness tests" AUTO DEPENDS _Halide_has_jit)
if (WITH_TEST_CORRECTNESS)
    add_subdirectory(correctness)
endif ()

Halide_feature(WITH_TEST_WARNING "Build warning tests" AUTO DEPENDS _Halide_has_jit)
if (WITH_TEST_WARNING)
    add_subdirectory(warning)
endif ()

Halide_feature(WITH_TEST_PERFORMANCE "Build performance tests" AUTO DEPENDS _Halide_has_jit)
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
Halide_feature(WITH_TEST_RUNTIME "Build runtime tests" AUTO DEPENDS NOT MSVC AND _Halide_has_jit)
if (WITH_TEST_RUNTIME)
    add_subdirectory(runtime)
endif ()

# FIXME: failing_with_issue is dead code :)

Halide_feature(WITH_TEST_FUZZ "Build fuzz tests" AUTO DEPENDS _Halide_has_jit)
if (WITH_TEST_FUZZ)
    add_subdirectory(fuzz)
endif ()

Halide_feature(WITH_TEST_DEBUGGER "Build debugger-integration tests" AUTO DEPENDS _Halide_has_jit)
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

if (Halide_BUILDING_IN_CI)
    add_test(
        NAME audit_test_labels
        COMMAND
            "$<TARGET_FILE:Python3::Interpreter>" "${Halide_SOURCE_DIR}/tools/test_audit_test_labels.py"
    )
    set_tests_properties(audit_test_labels PROPERTIES LABELS cmake)
endif ()
