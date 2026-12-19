cmake_minimum_required(VERSION 3.28)
project(bilateral_grid)

enable_testing()

# Set up language settings
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED YES)
set(CMAKE_CXX_EXTENSIONS NO)

# Find Halide
find_package(Halide REQUIRED)

# Generator
add_halide_generator(
    bilateral_grid.generator
    SOURCES bilateral_grid_generator.cpp
    LINK_LIBRARIES Halide::Tools
)

# Filters
add_halide_library(
    bilateral_grid_pipeline
    FROM bilateral_grid.generator
    GENERATOR bilateral_grid
    FUNCTION_NAME bilateral_grid
    FILE_BASE_NAME bilateral_grid
    REGISTRATION bilateral_grid_registration
    STMT bilateral_grid_STMT
    SCHEDULE bilateral_grid_SCHEDULE
)

add_halide_library(
    bilateral_grid_auto_schedule
    FROM bilateral_grid.generator
    GENERATOR bilateral_grid
    STMT bilateral_grid_auto_schedule_STMT
    SCHEDULE bilateral_grid_auto_schedule_SCHEDULE
    AUTOSCHEDULER Halide::Mullapudi2016
    # Note(antonysigma): With gpu_tile(...,
    # TailStrategy::GuardWithIf), the OSX Metal API reports the
    # maximum GPU threads of 896 per block. Manually down adjust
    # the cache size per block to force a smaller thread count.
    PARAMS autoscheduler.last_level_cache_size=10000 autoscheduler.experimental_gpu_schedule=1
)

# Main executable
add_executable(bilateral_grid_process filter.cpp)
target_link_libraries(
    bilateral_grid_process
    PRIVATE
    Halide::ImageIO  # For halide_image_io.h
    Halide::Tools  # For halide_benchmark.h
    bilateral_grid_pipeline bilateral_grid_auto_schedule
)

# Test that the app actually works!
set(IMAGE ${CMAKE_CURRENT_LIST_DIR}/../images/gray.png)
if (EXISTS ${IMAGE})
    add_test(NAME bilateral_grid_process COMMAND bilateral_grid_process ${IMAGE} out.png 0.1)
    set_tests_properties(
        bilateral_grid_process
        PROPERTIES
        LABELS "bilateral_grid;gpu"
        PASS_REGULAR_EXPRESSION "Success!"
        SKIP_REGULAR_EXPRESSION "\\[SKIP\\]"
    )
    if (COMMAND halide_register_gpu_test)
        halide_register_gpu_test(
            NAME bilateral_grid_process
            TARGET bilateral_grid_process
            ARGS "${IMAGE}" out.png 0.1
            USE_WORK_DIR
        )
    endif ()
endif ()

# RunGen-based benchmark. Run every app benchmark at once with
# `ctest -L benchmark_apps`.
add_executable(bilateral_grid_rungen ${bilateral_grid_registration})
target_link_libraries(bilateral_grid_rungen PRIVATE Halide::RunGenMain bilateral_grid_pipeline)
add_test(
    NAME bilateral_grid_benchmark
    COMMAND bilateral_grid_rungen --benchmarks=all --estimate_all --parsable_output
)
set_tests_properties(bilateral_grid_benchmark PROPERTIES LABELS "bilateral_grid;benchmark_apps;gpu")
if (COMMAND halide_register_gpu_test)
    halide_register_gpu_test(
        NAME bilateral_grid_benchmark
        TARGET bilateral_grid_rungen
        ARGS --benchmarks=all --estimate_all --parsable_output
    )
endif ()

add_custom_target(bilateral_grid DEPENDS bilateral_grid_process bilateral_grid_rungen)
