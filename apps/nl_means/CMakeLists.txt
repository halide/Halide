cmake_minimum_required(VERSION 3.28)
project(nl_means)

enable_testing()

# Set up language settings
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED YES)
set(CMAKE_CXX_EXTENSIONS NO)

# Find Halide
find_package(Halide REQUIRED)

# Generator
add_halide_generator(nl_means.generator SOURCES nl_means_generator.cpp)

# Filters
add_halide_library(
    nl_means_pipeline
    FROM nl_means.generator
    GENERATOR nl_means
    FUNCTION_NAME nl_means
    FILE_BASE_NAME nl_means
    REGISTRATION nl_means_registration
)
add_halide_library(
    nl_means_auto_schedule
    FROM nl_means.generator
    GENERATOR nl_means
    AUTOSCHEDULER Halide::Mullapudi2016
)

# Main executable
add_executable(nl_means_process process.cpp)
target_link_libraries(
    nl_means_process
    PRIVATE Halide::ImageIO nl_means_pipeline nl_means_auto_schedule
)

# Test that the app actually works!
set(IMAGE ${CMAKE_CURRENT_LIST_DIR}/../images/rgb.png)
if (EXISTS ${IMAGE})
    add_test(NAME nl_means_process COMMAND nl_means_process ${IMAGE} 7 7 0.12 out.png)
    set_tests_properties(
        nl_means_process
        PROPERTIES
        LABELS "nl_means;gpu"
        PASS_REGULAR_EXPRESSION "Success!"
        SKIP_REGULAR_EXPRESSION "\\[SKIP\\]"
    )
    if (COMMAND halide_register_gpu_test)
        halide_register_gpu_test(
            NAME nl_means_process
            TARGET nl_means_process
            ARGS "${IMAGE}" 7 7 0.12 out.png
            USE_WORK_DIR
        )
    endif ()
endif ()

# RunGen-based benchmark. Run every app benchmark at once with
# `ctest -L benchmark_apps`.
add_executable(nl_means_rungen ${nl_means_registration})
target_link_libraries(nl_means_rungen PRIVATE Halide::RunGenMain nl_means_pipeline)
add_custom_target(nl_means DEPENDS nl_means_process nl_means_rungen)
add_test(
    NAME nl_means_benchmark
    COMMAND nl_means_rungen --benchmarks=all --estimate_all --parsable_output
)
set_tests_properties(nl_means_benchmark PROPERTIES LABELS "nl_means;benchmark_apps;gpu")
if (COMMAND halide_register_gpu_test)
    halide_register_gpu_test(
        NAME nl_means_benchmark
        TARGET nl_means_rungen
        ARGS --benchmarks=all --estimate_all --parsable_output
    )
endif ()
