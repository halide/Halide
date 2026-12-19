cmake_minimum_required(VERSION 3.28)
project(max_filter)

enable_testing()

# Set up language settings
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED YES)
set(CMAKE_CXX_EXTENSIONS NO)

# Find Halide
find_package(Halide REQUIRED)

# Generator
add_halide_generator(max_filter.generator SOURCES max_filter_generator.cpp)

# Filters
add_halide_library(
    max_filter_pipeline
    FROM max_filter.generator
    GENERATOR max_filter
    FUNCTION_NAME max_filter
    FILE_BASE_NAME max_filter
)
add_halide_library(
    max_filter_auto_schedule
    FROM max_filter.generator
    GENERATOR max_filter
    AUTOSCHEDULER Halide::Mullapudi2016
    PARAMS autoscheduler.experimental_gpu_schedule=1
)

# Main executable
add_executable(max_filter_filter filter.cpp)
target_link_libraries(
    max_filter_filter
    PRIVATE Halide::ImageIO max_filter_pipeline max_filter_auto_schedule
)
add_custom_target(max_filter DEPENDS max_filter_filter)

# Test that the app actually works!
set(IMAGE ${CMAKE_CURRENT_LIST_DIR}/../images/rgba.png)
if (EXISTS ${IMAGE})
    add_test(NAME max_filter_filter COMMAND max_filter_filter ${IMAGE} out.png)
    set_tests_properties(
        max_filter_filter
        PROPERTIES
        LABELS "max_filter;gpu"
        PASS_REGULAR_EXPRESSION "Success!"
        SKIP_REGULAR_EXPRESSION "\\[SKIP\\]"
    )
    if (COMMAND halide_register_gpu_test)
        halide_register_gpu_test(
            NAME max_filter_filter
            TARGET max_filter_filter
            ARGS "${IMAGE}" out.png
            USE_WORK_DIR
        )
    endif ()
endif ()
