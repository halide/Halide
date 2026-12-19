cmake_minimum_required(VERSION 3.28)
project(compositing)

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
    compositing.generator
    SOURCES compositing_generator.cpp
    LINK_LIBRARIES Halide::Tools
)

# Filters
add_halide_library(
    compositing_pipeline
    FROM compositing.generator
    GENERATOR compositing
    FUNCTION_NAME compositing
    FILE_BASE_NAME compositing
)
add_halide_library(
    compositing_auto_schedule
    FROM compositing.generator
    GENERATOR compositing
    AUTOSCHEDULER Halide::Mullapudi2016
    PARAMS autoscheduler.experimental_gpu_schedule=1
)

# Main executable
add_executable(compositing_process process.cpp)
target_link_libraries(
    compositing_process
    PRIVATE
    Halide::ImageIO
    compositing_pipeline
    compositing_auto_schedule
)
add_custom_target(compositing DEPENDS compositing_process)

# Test that the app actually works!
add_app_test(
    NAME compositing_process
    COMMAND compositing_process @IMAGE_RGBA@ out.png
    LABELS compositing gpu
)
