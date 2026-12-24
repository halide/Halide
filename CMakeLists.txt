cmake_minimum_required(VERSION 3.28)
project(
    Halide
    VERSION 23.0.0
    DESCRIPTION "Halide compiler and libraries"
    HOMEPAGE_URL "https://halide-lang.org"
)

##
# Disable find_package(Halide) inside the build
##

file(CONFIGURE
    OUTPUT "${CMAKE_FIND_PACKAGE_REDIRECTS_DIR}/HalideConfig.cmake"
    CONTENT [[set(Halide_FOUND 1)
              set(Halide_VERSION @Halide_VERSION@)]]
)

file(CONFIGURE
    OUTPUT "${CMAKE_FIND_PACKAGE_REDIRECTS_DIR}/HalideCompilerConfig.cmake"
    CONTENT "set(HalideCompiler_FOUND 1)\n"
)

file(CONFIGURE
    OUTPUT "${CMAKE_FIND_PACKAGE_REDIRECTS_DIR}/HalideAutoschedulersConfig.cmake"
    CONTENT "set(HalideAutoschedulers_FOUND 1)\n"
)

##
# Set up project-wide properties
##

# Import useful standard modules
include(CheckCXXSymbolExists)

# Make our custom helpers available throughout the project via include().
list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_LIST_DIR}/cmake)
include(HalideFeatures)
include(HalideProjectSetup)
include(HalideGeneratorHelpers)
include(HalidePackageConfigHelpers)

# Build Halide as a shared lib by default, but still honor command-line settings.
option(BUILD_SHARED_LIBS "Build shared libraries" ON)

# Export all symbols on Windows to match GCC/Clang behavior on Linux/macOS.
# (With MSVC, src/CMakeLists.txt filters Halide.dll's list to stay under the linker's limit.)
set(CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS ON)

# Detect whether or not ASAN is enabled. Don't cache the result to ensure this
# check happens every time we reconfigure.
unset(Halide_ASAN_ENABLED CACHE)
check_cxx_symbol_exists(
    HALIDE_INTERNAL_USING_ASAN "${Halide_SOURCE_DIR}/src/Util.h" Halide_ASAN_ENABLED
)

if (Halide_ASAN_ENABLED)
    set(Halide_ANY_SANITIZERS_ENABLED 1)
else ()
    set(Halide_ANY_SANITIZERS_ENABLED 0)
endif ()

include(SetHalideCompilerWarnings)


##
# Import dependencies
##

## WasmExecutor backend selection
set(Halide_WASM_BACKEND "wabt" CACHE STRING "Which backend to use for Halide's WASM testing.")
set_property(CACHE Halide_WASM_BACKEND PROPERTY STRINGS "wabt;V8;OFF")

if (MSVC AND Halide_WASM_BACKEND STREQUAL "wabt")
    message(WARNING "wabt is not yet supported on Windows")
    set(Halide_WASM_BACKEND "OFF")
endif ()

## LLVM

# The WasmExecutor links WebAssembly modules in-process with LLD.
set(Halide_LLVM_LLD "")
if (Halide_WASM_BACKEND)
    set(Halide_LLVM_LLD LLD)
endif ()

find_package(
    Halide_LLVM 22...99 REQUIRED  # Use 99 to fake a minimum-only constraint
    COMPONENTS WebAssembly X86 ${Halide_LLVM_LLD}
    OPTIONAL_COMPONENTS AArch64 ARM Hexagon NVPTX PowerPC RISCV
)

_Halide_pkgdep(Halide_LLVM PACKAGE_VARS Halide_LLVM_SHARED_LIBS)

## Image formats

# TODO: these really belong in tools/, but CMake has a weird bug with $<TARGET_NAME_IF_EXISTS:...>
# https://gitlab.kitware.com/cmake/cmake/-/issues/25033
find_package(JPEG)
find_package(PNG)

##
# Optional features. These settings are defined early so that subdirectories see a consistent view

Halide_feature(Halide_BUILDING_IN_CI "Enable if building in CI" OFF ADVANCED)

Halide_feature(Halide_ENABLE_EXCEPTIONS "Enable exceptions in Halide" ON)
Halide_feature(Halide_ENABLE_RTTI "Enable RTTI in Halide" ON DEPENDS LLVM_ENABLE_RTTI)

Halide_feature(WITH_AUTOSCHEDULERS "Build the Halide autoschedulers" ON DEPENDS BUILD_SHARED_LIBS)
Halide_feature(WITH_PACKAGING "Halide's CMake package install rules" TOP_LEVEL)
Halide_feature(
    WITH_PYTHON_BINDINGS "Halide's native Python module (not the whole pip package)" ON
    DEPENDS Halide_ENABLE_EXCEPTIONS AND Halide_ENABLE_RTTI
)
Halide_feature(WITH_SERIALIZATION "Include experimental Serialization/Deserialization code" ON)
Halide_feature(
    WITH_SERIALIZATION_JIT_ROUNDTRIP_TESTING
    "Intercepting JIT compilation with a serialization roundtrip, for test only"
    OFF ADVANCED
    DEPENDS WITH_SERIALIZATION
)
Halide_feature(WITH_TESTS "Halide's unit test suite" TOP_LEVEL)
Halide_feature(WITH_TUTORIALS "Halide's tutorial code" TOP_LEVEL)
Halide_feature(
    WITH_DOCS "Halide's documentation (Sphinx, with Breathe for the Doxygen-derived API reference)"
    OFF
    DEPENDS WITH_TUTORIALS AND WITH_PYTHON_BINDINGS
)
Halide_feature(
    WITH_UTILS "Optional utility programs for Halide, including HalideTraceDump" TOP_LEVEL
)


##
# Add source directories

add_subdirectory(src)
add_subdirectory(tools)

if (WITH_TESTS)
    add_subdirectory(test)
endif ()

if (WITH_PYTHON_BINDINGS)
    add_subdirectory(python_bindings)
endif ()

if (WITH_TUTORIALS)
    add_subdirectory(tutorial)
endif ()

if (WITH_DOCS)
    add_subdirectory(doc)
endif ()

if (WITH_UTILS)
    add_subdirectory(util)
endif ()

if (WITH_PACKAGING)
    add_subdirectory(packaging)
endif ()
