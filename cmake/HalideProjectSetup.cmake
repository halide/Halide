##
# Shared top-level project setup for Halide and standalone Halide_tests.
# Expects Halide_SOURCE_DIR to be defined and HalideFeatures to be included.
##

##
# Enable testing. When Halide_ENABLE_MEMCHECK is set (see the `valgrind` preset),
# pull in the full CTest module so that `ctest -T memcheck` reruns the whole
# registered test suite under valgrind in the build tree. Otherwise stick to the
# lighter enable_testing(). We don't probe for a valgrind binary ourselves:
# CTest's memcheck driver already locates (or complains about) MEMORYCHECK_COMMAND
# on its own, and configuring still succeeds if it's missing -- `ctest -T memcheck`
# simply fails at test time in that case.
##

option(Halide_ENABLE_MEMCHECK
    "Configure the build tree so 'ctest -T memcheck' runs tests under valgrind" OFF
)
if (Halide_ENABLE_MEMCHECK)
    # Deliberately no --leak-check=full: Halide's JIT triggers one-time LLVM
    # ORC allocations that valgrind reports as "possibly lost", which are noise
    # rather than Halide bugs. These options catch the errors that matter
    # (invalid reads/writes, use of uninitialized values).
    set(MEMORYCHECK_COMMAND_OPTIONS "--error-exitcode=1 --track-origins=yes"
        CACHE STRING "Options passed to valgrind by 'ctest -T memcheck'"
    )
    set(MEMORYCHECK_SUPPRESSIONS_FILE "${Halide_SOURCE_DIR}/test/valgrind.supp"
        CACHE FILEPATH "Valgrind suppressions file for 'ctest -T memcheck'"
    )
    include(CTest)
else ()
    enable_testing()
endif ()

# Bail out if the user did not set a build type on a single-config generator.
get_property(_Halide_is_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if (NOT _Halide_is_multi_config AND CMAKE_BUILD_TYPE STREQUAL "")
    string(JOIN "" _Halide_error_message
        "${PROJECT_NAME} cannot be built when CMAKE_BUILD_TYPE is empty. "
        "Please set CMAKE_BUILD_TYPE to one of the standard types: "
        "Debug, Release, RelWithDebInfo, or MinSizeRel."
    )
    message(FATAL_ERROR "${_Halide_error_message}")
endif ()
unset(_Halide_is_multi_config)
unset(_Halide_error_message)

# Windows has file name length restrictions and lacks an RPATH mechanism.
# We work around this by setting a path max and putting all exes / dlls in
# the same output directory.
if (CMAKE_SYSTEM_NAME MATCHES "Windows")
    set(CMAKE_OBJECT_PATH_MAX 260)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/bin")

    if (VCPKG_APPLOCAL_DEPS)
        # vcpkg's z-applocal deployment tool can crash the build if it loses a race
        # against another process (e.g. an antivirus scanner) transiently holding a
        # shared dependency DLL open (see https://github.com/microsoft/vcpkg-tool/issues/2076).
        # This is more likely to happen with many targets linking in parallel, as here.
        # Ask vcpkg to serialize its deployment step across targets to reduce how often
        # this occurs.
        set(X_VCPKG_APPLOCAL_DEPS_SERIALIZED ON)
    endif ()
endif ()

# Require standard C++17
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

# Build Halide with ccache if the package is present and the user requested it
Halide_feature(Halide_CCACHE_BUILD "Build with CCache as best configured for Halide" OFF ADVANCED)
if (Halide_CCACHE_BUILD)
    find_program(CCACHE_PROGRAM ccache REQUIRED)

    set(Halide_CCACHE_PARAMS
        CCACHE_CPP2=yes
        CCACHE_HASHDIR=yes
        CCACHE_SLOPPINESS=pch_defines,time_macros,include_file_mtime,include_file_ctime
        CACHE STRING "Parameters to pass through to ccache"
    )
    mark_as_advanced(Halide_CCACHE_PARAMS)

    set(CMAKE_C_COMPILER_LAUNCHER ${CMAKE_COMMAND} -E env ${Halide_CCACHE_PARAMS} ${CCACHE_PROGRAM})
    set(CMAKE_CXX_COMPILER_LAUNCHER
        ${CMAKE_COMMAND} -E env ${Halide_CCACHE_PARAMS} ${CCACHE_PROGRAM}
    )

    # Per https://ccache.dev/manual/latest.html#_precompiled_headers,
    # we must set -fno-pch-timestamp when using Clang + CCache + PCH
    if (CMAKE_C_COMPILER_ID MATCHES "Clang")
        string(APPEND CMAKE_C_FLAGS " -Xclang -fno-pch-timestamp")
    endif ()
    if (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        string(APPEND CMAKE_CXX_FLAGS " -Xclang -fno-pch-timestamp")
    endif ()
endif ()

# This changes how find_xxx() commands work; the default is to find frameworks before
# standard libraries or headers, but this can be a problem on systems that have Mono
# installed, as it has a framework with the libjpeg and libpng headers present -- so
# CMake finds the headers from Mono but the libraries from Homebrew, and hilarity ensues.
# Setting this to "last" means we always try the standard libraries before the frameworks.
set(CMAKE_FIND_FRAMEWORK LAST)

## Threads
option(THREADS_PREFER_PTHREAD_FLAG
    "When enabled, prefer to use the -pthread flag to explicit linking" ON
)
find_package(Threads REQUIRED)
