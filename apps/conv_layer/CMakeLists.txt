cmake_minimum_required(VERSION 3.28)
project(conv_layer)

enable_testing()

# Set up language settings
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED YES)
set(CMAKE_CXX_EXTENSIONS NO)

# Find Halide
find_package(Halide REQUIRED)

# Generator
add_halide_generator(conv_layer.generator SOURCES conv_layer_generator.cpp)

# Filters
add_halide_library(
    conv_layer_pipeline
    FROM conv_layer.generator
    GENERATOR conv_layer
    FUNCTION_NAME conv_layer
    FILE_BASE_NAME conv_layer
)
add_halide_library(
    conv_layer_auto_schedule
    FROM conv_layer.generator
    GENERATOR conv_layer
    AUTOSCHEDULER Halide::Mullapudi2016
    PARAMS autoscheduler.parallelism=4096 autoscheduler.experimental_gpu_schedule=1
)

# Main executable
add_executable(conv_layer_process process.cpp)
target_link_libraries(
    conv_layer_process
    PRIVATE
    Halide::ImageIO
    conv_layer_pipeline
    conv_layer_auto_schedule
)
add_custom_target(conv_layer DEPENDS conv_layer_process)

# Test that the app actually works!
add_test(NAME conv_layer_process COMMAND conv_layer_process)
set_tests_properties(
    conv_layer_process
    PROPERTIES
    LABELS "conv_layer;gpu"
    PASS_REGULAR_EXPRESSION "Success!"
    SKIP_REGULAR_EXPRESSION "\\[SKIP\\]"
)
if (COMMAND halide_register_gpu_test)
    halide_register_gpu_test(NAME conv_layer_process TARGET conv_layer_process)
endif ()
