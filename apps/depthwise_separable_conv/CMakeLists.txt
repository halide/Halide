cmake_minimum_required(VERSION 3.28)
project(depthwise_separable_conv)

enable_testing()

# Set up language settings
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED YES)
set(CMAKE_CXX_EXTENSIONS NO)

# Find Halide
find_package(Halide REQUIRED)

# Generator
add_halide_generator(
    depthwise_separable_conv.generator
    SOURCES depthwise_separable_conv_generator.cpp
)

# Filters
add_halide_library(
    depthwise_separable_conv_pipeline
    FROM depthwise_separable_conv.generator
    GENERATOR depthwise_separable_conv
    FUNCTION_NAME depthwise_separable_conv
    FILE_BASE_NAME depthwise_separable_conv
)
add_halide_library(
    depthwise_separable_conv_auto_schedule
    FROM depthwise_separable_conv.generator
    GENERATOR depthwise_separable_conv
    AUTOSCHEDULER Halide::Mullapudi2016
    PARAMS autoscheduler.experimental_gpu_schedule=1
)

# Main executable
add_executable(depthwise_separable_conv_process process.cpp)
target_link_libraries(
    depthwise_separable_conv_process
    PRIVATE
    Halide::ImageIO
    depthwise_separable_conv_pipeline
    depthwise_separable_conv_auto_schedule
)
add_custom_target(depthwise_separable_conv DEPENDS depthwise_separable_conv_process)

# Test that the app actually works!
add_test(NAME depthwise_separable_conv_process COMMAND depthwise_separable_conv_process)
set_tests_properties(
    depthwise_separable_conv_process
    PROPERTIES
    LABELS "depthwise_separable_conv;gpu"
    PASS_REGULAR_EXPRESSION "Success!"
    SKIP_REGULAR_EXPRESSION "\\[SKIP\\]"
)
if (COMMAND halide_register_gpu_test)
    halide_register_gpu_test(
        NAME depthwise_separable_conv_process
        TARGET depthwise_separable_conv_process
    )
endif ()
