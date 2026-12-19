cmake_minimum_required(VERSION 3.28)
project(camera_pipe)

enable_testing()

# Set up language settings
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED YES)
set(CMAKE_CXX_EXTENSIONS NO)

# Find Halide
find_package(Halide REQUIRED)
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/HalideAppHelpers.cmake")

# Generator
add_halide_generator(
    camera_pipe.generator
    SOURCES camera_pipe_generator.cpp
    LINK_LIBRARIES Halide::Tools
)

# Filters
add_halide_library(
    camera_pipe_pipeline
    FROM camera_pipe.generator
    GENERATOR camera_pipe
    FUNCTION_NAME camera_pipe
    FILE_BASE_NAME camera_pipe
    REGISTRATION camera_pipe_registration
)
add_halide_library(
    camera_pipe_auto_schedule
    FROM camera_pipe.generator
    GENERATOR camera_pipe
    AUTOSCHEDULER Halide::Mullapudi2016
)

# Main executable
add_executable(camera_pipe_process process.cpp)
target_link_libraries(
    camera_pipe_process
    PRIVATE
    Halide::ImageIO
    camera_pipe_pipeline
    camera_pipe_auto_schedule
)

# Test that the app actually works!
add_app_test(
    NAME camera_pipe_process
    COMMAND camera_pipe_process @IMAGE_BAYER_RAW@ 3700 2.0 50 1.0 out.png
    LABELS camera_pipe gpu
)

# RunGen-based benchmark. Run every app benchmark at once with
# `ctest -L benchmark_apps`.
add_executable(camera_pipe_rungen ${camera_pipe_registration})
target_link_libraries(camera_pipe_rungen PRIVATE Halide::RunGenMain camera_pipe_pipeline)

add_custom_target(camera_pipe DEPENDS camera_pipe_process camera_pipe_rungen)

add_app_test(
    NAME camera_pipe_benchmark
    COMMAND camera_pipe_rungen --benchmarks=all --estimate_all --parsable_output
    LABELS camera_pipe benchmark_apps gpu
    USE_EXIT_CODE_ONLY
)
