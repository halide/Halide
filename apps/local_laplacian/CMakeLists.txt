cmake_minimum_required(VERSION 3.28)
project(local_laplacian)

enable_testing()

# Set up language settings
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED YES)
set(CMAKE_CXX_EXTENSIONS NO)

# Find Halide
find_package(Halide REQUIRED)

# Generator
add_halide_generator(
    local_laplacian.generator
    SOURCES local_laplacian_generator.cpp
    LINK_LIBRARIES Halide::Tools
)

# Filters
add_halide_library(
    local_laplacian_pipeline
    FROM local_laplacian.generator
    GENERATOR local_laplacian
    FUNCTION_NAME local_laplacian
    FILE_BASE_NAME local_laplacian
    REGISTRATION local_laplacian_registration
)
add_halide_library(
    local_laplacian_auto_schedule
    FROM local_laplacian.generator
    GENERATOR local_laplacian
    AUTOSCHEDULER Halide::Mullapudi2016
    # When target=host-cuda or host-metal, limit the GPU shared
    # memory per block to avoid gpu kernel launch failure.
    PARAMS
    autoscheduler.last_level_cache_size=30000 autoscheduler.parallelism=4096
    autoscheduler.experimental_gpu_schedule=1
)

# Main executable
add_executable(local_laplacian_process process.cpp)
target_link_libraries(
    local_laplacian_process
    PRIVATE
    Halide::ImageIO
    local_laplacian_pipeline
    local_laplacian_auto_schedule
)

# Test that the app actually works!
set(IMAGE ${CMAKE_CURRENT_LIST_DIR}/../images/rgb.png)
if (EXISTS ${IMAGE})
    add_test(NAME local_laplacian_process COMMAND local_laplacian_process ${IMAGE} 8 1 1 out.png)
    set_tests_properties(
        local_laplacian_process
        PROPERTIES
        LABELS "local_laplacian;gpu"
        PASS_REGULAR_EXPRESSION "Success!"
        SKIP_REGULAR_EXPRESSION "\\[SKIP\\]"
    )
    if (COMMAND halide_register_gpu_test)
        halide_register_gpu_test(
            NAME local_laplacian_process
            TARGET local_laplacian_process
            ARGS "${IMAGE}" 8 1 1 out.png
            USE_WORK_DIR
        )
    endif ()
endif ()

# RunGen-based benchmark. Run every app benchmark at once with
# `ctest -L benchmark_apps`.
add_executable(local_laplacian_rungen ${local_laplacian_registration})
target_link_libraries(local_laplacian_rungen PRIVATE Halide::RunGenMain local_laplacian_pipeline)
add_custom_target(local_laplacian DEPENDS local_laplacian_process local_laplacian_rungen)
add_test(
    NAME local_laplacian_benchmark
    COMMAND local_laplacian_rungen --benchmarks=all --estimate_all --parsable_output
)
set_tests_properties(
    local_laplacian_benchmark
    PROPERTIES
    LABELS "local_laplacian;benchmark_apps;gpu"
)
if (COMMAND halide_register_gpu_test)
    halide_register_gpu_test(
        NAME local_laplacian_benchmark
        TARGET local_laplacian_rungen
        ARGS --benchmarks=all --estimate_all --parsable_output
    )
endif ()
