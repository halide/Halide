cmake_minimum_required(VERSION 3.28)
project(camera_pipe)

enable_testing()

# Set up language settings
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED YES)
set(CMAKE_CXX_EXTENSIONS NO)

# Find Halide
find_package(Halide REQUIRED)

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
set(IMAGE ${CMAKE_CURRENT_LIST_DIR}/../images/bayer_raw.png)
if (EXISTS ${IMAGE})
    add_test(NAME camera_pipe_process COMMAND camera_pipe_process ${IMAGE} 3700 2.0 50 1.0 out.png)
    set_tests_properties(
        camera_pipe_process
        PROPERTIES
        LABELS "camera_pipe;gpu"
        PASS_REGULAR_EXPRESSION "Success!"
        SKIP_REGULAR_EXPRESSION "\\[SKIP\\]"
    )
    if (COMMAND halide_register_gpu_test)
        halide_register_gpu_test(
            NAME camera_pipe_process
            TARGET camera_pipe_process
            ARGS "${IMAGE}" 3700 2.0 50 1.0 out.png
            USE_WORK_DIR
        )
    endif ()
endif ()

# RunGen-based benchmark. Run every app benchmark at once with
# `ctest -L benchmark_apps`.
add_executable(camera_pipe_rungen ${camera_pipe_registration})
target_link_libraries(camera_pipe_rungen PRIVATE Halide::RunGenMain camera_pipe_pipeline)

add_custom_target(camera_pipe DEPENDS camera_pipe_process camera_pipe_rungen)

add_test(
    NAME camera_pipe_benchmark
    COMMAND camera_pipe_rungen --benchmarks=all --estimate_all --parsable_output
)
set_tests_properties(camera_pipe_benchmark PROPERTIES LABELS "camera_pipe;benchmark_apps;gpu")
if (COMMAND halide_register_gpu_test)
    halide_register_gpu_test(
        NAME camera_pipe_benchmark
        TARGET camera_pipe_rungen
        ARGS --benchmarks=all --estimate_all --parsable_output
    )
endif ()
