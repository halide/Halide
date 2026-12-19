cmake_minimum_required(VERSION 3.28)
project(unsharp)

enable_testing()

# Set up language settings
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED YES)
set(CMAKE_CXX_EXTENSIONS NO)

# Find Halide
find_package(Halide REQUIRED)

# Generator
add_halide_generator(unsharp.generator SOURCES unsharp_generator.cpp)

# Filters
add_halide_library(
    unsharp_pipeline
    FROM unsharp.generator
    GENERATOR unsharp
    FUNCTION_NAME unsharp
    FILE_BASE_NAME unsharp
)
add_halide_library(
    unsharp_auto_schedule
    FROM unsharp.generator
    GENERATOR unsharp
    AUTOSCHEDULER Halide::Mullapudi2016
)

# Main executable
add_executable(unsharp_filter filter.cpp)
target_link_libraries(unsharp_filter PRIVATE Halide::ImageIO unsharp_pipeline unsharp_auto_schedule)
add_custom_target(unsharp DEPENDS unsharp_filter)

# Test that the app actually works!
set(IMAGE ${CMAKE_CURRENT_LIST_DIR}/../images/rgba.png)
if (EXISTS ${IMAGE})
    add_test(NAME unsharp_filter COMMAND unsharp_filter ${IMAGE} out.png)
    set_tests_properties(
        unsharp_filter
        PROPERTIES
        LABELS "unsharp;gpu"
        PASS_REGULAR_EXPRESSION "Success!"
        SKIP_REGULAR_EXPRESSION "\\[SKIP\\]"
    )
    if (COMMAND halide_register_gpu_test)
        halide_register_gpu_test(
            NAME unsharp_filter
            TARGET unsharp_filter
            ARGS "${IMAGE}" out.png
            USE_WORK_DIR
        )
    endif ()
endif ()
