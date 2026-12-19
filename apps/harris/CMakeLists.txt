cmake_minimum_required(VERSION 3.28)
project(harris)

enable_testing()

# Set up language settings
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED YES)
set(CMAKE_CXX_EXTENSIONS NO)

# Find Halide
find_package(Halide REQUIRED)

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
set(IMAGE ${CMAKE_CURRENT_LIST_DIR}/../images/rgba.png)
if (EXISTS ${IMAGE})
    add_test(NAME harris_filter COMMAND harris_filter ${IMAGE} out.png)
    set_tests_properties(
        harris_filter
        PROPERTIES
        LABELS "harris;gpu"
        PASS_REGULAR_EXPRESSION "Success!"
        SKIP_REGULAR_EXPRESSION "\\[SKIP\\]"
    )
    if (COMMAND halide_register_gpu_test)
        halide_register_gpu_test(
            NAME harris_filter
            TARGET harris_filter
            ARGS "${IMAGE}" out.png
            USE_WORK_DIR
        )
    endif ()
endif ()
