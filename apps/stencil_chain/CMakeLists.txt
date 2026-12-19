cmake_minimum_required(VERSION 3.28)
project(stencil_chain)

enable_testing()

# Set up language settings
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED YES)
set(CMAKE_CXX_EXTENSIONS NO)

# Find Halide
find_package(Halide REQUIRED)
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/HalideAppHelpers.cmake")

# Generator
add_halide_generator(stencil_chain.generator SOURCES stencil_chain_generator.cpp)

# Filters
add_halide_library(
    stencil_chain_pipeline
    FROM stencil_chain.generator
    GENERATOR stencil_chain
    FUNCTION_NAME stencil_chain
    FILE_BASE_NAME stencil_chain
    REGISTRATION stencil_chain_registration
)
add_halide_library(
    stencil_chain_auto_schedule
    FROM stencil_chain.generator
    GENERATOR stencil_chain
    AUTOSCHEDULER Halide::Mullapudi2016
)

# Main executable
add_executable(stencil_chain_process process.cpp)
target_link_libraries(
    stencil_chain_process
    PRIVATE
    Halide::ImageIO
    stencil_chain_pipeline
    stencil_chain_auto_schedule
)

# Test that the app actually works!
add_app_test(
    NAME stencil_chain_process
    COMMAND stencil_chain_process @IMAGE_RGB@ out.png
    LABELS stencil_chain gpu
)

# RunGen-based benchmark. Run every app benchmark at once with
# `ctest -L benchmark_apps`.
add_executable(stencil_chain_rungen ${stencil_chain_registration})
target_link_libraries(stencil_chain_rungen PRIVATE Halide::RunGenMain stencil_chain_pipeline)
add_custom_target(stencil_chain DEPENDS stencil_chain_process stencil_chain_rungen)
add_app_test(
    NAME stencil_chain_benchmark
    COMMAND stencil_chain_rungen --benchmarks=all --estimate_all --parsable_output
    LABELS stencil_chain benchmark_apps gpu
    USE_EXIT_CODE_ONLY
)
