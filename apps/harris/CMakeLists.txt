cmake_minimum_required(VERSION 3.28)
project(harris)

enable_testing()

# Set up language settings
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED YES)
set(CMAKE_CXX_EXTENSIONS NO)

# Find Halide
find_package(Halide REQUIRED)
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/HalideAppHelpers.cmake")

# Generator
add_halide_generator(harris.generator SOURCES harris_generator.cpp)

# Filters
add_halide_library(
    harris_pipeline
    FROM harris.generator
    GENERATOR harris
    FUNCTION_NAME harris
    FILE_BASE_NAME harris
)
add_halide_library(
    harris_auto_schedule
    FROM harris.generator
    GENERATOR harris
    AUTOSCHEDULER Halide::Mullapudi2016
    PARAMS autoscheduler.experimental_gpu_schedule=1
)

# Main executable
add_executable(harris_filter filter.cpp)
target_link_libraries(harris_filter PRIVATE Halide::ImageIO harris_pipeline harris_auto_schedule)
add_custom_target(harris DEPENDS harris_filter)

# Test that the app actually works!
add_app_test(NAME harris_filter COMMAND harris_filter @IMAGE_RGBA@ out.png LABELS harris gpu)
