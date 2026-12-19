cmake_minimum_required(VERSION 3.28)
project(gaussian_blur)

enable_testing()

# Set up language settings
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED YES)
set(CMAKE_CXX_EXTENSIONS NO)

# Find Halide
find_package(Halide REQUIRED)

# Generator
add_halide_generator(gaussian_blur.generator SOURCES gaussian_blur_generator.cpp)

# Filters
add_halide_library(gaussian_blur_direct FROM gaussian_blur.generator GENERATOR gaussian_blur_direct)

set(VARIANTS gaussian_blur_direct)
foreach (U IN ITEMS 2 3 4)
    foreach (D IN ITEMS 1 2 3)
        foreach (F IN ITEMS 2 4 8 16)
            add_halide_library(
                gaussian_blur_${U}_${D}_${F}
                FROM gaussian_blur.generator
                GENERATOR gaussian_blur
                USE_RUNTIME gaussian_blur_direct.runtime
                PARAMS upsample_order=${U} downsample_order=${D} factor=${F}
            )
            list(APPEND VARIANTS gaussian_blur_${U}_${D}_${F})
        endforeach ()
    endforeach ()
endforeach ()

# Generate combined header blurs.h that includes all variant headers
file(GENERATE
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/blurs.h"
    CONTENT "$<JOIN:$<LIST:TRANSFORM,${VARIANTS},REPLACE,^(.+)$,#include \"\\1.h\">,\n>"
)

# Main executable
add_executable(gaussian_blur filter.cpp)
target_link_libraries(gaussian_blur PRIVATE Halide::ImageIO ${VARIANTS})
target_include_directories(gaussian_blur PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")

# Test that the app actually works!
set(IMAGE ${CMAKE_CURRENT_LIST_DIR}/../images/gray.png)
if (EXISTS ${IMAGE})
    add_test(NAME gaussian_blur_filter COMMAND gaussian_blur ${IMAGE} 10)
    set_tests_properties(
        gaussian_blur_filter
        PROPERTIES
        LABELS "gaussian_blur;gpu"
        PASS_REGULAR_EXPRESSION "Success!"
        SKIP_REGULAR_EXPRESSION "\\[SKIP\\]"
    )
    if (COMMAND halide_register_gpu_test)
        halide_register_gpu_test(
            NAME gaussian_blur_filter
            TARGET gaussian_blur
            ARGS "${IMAGE}" 10
            USE_WORK_DIR
        )
    endif ()
endif ()
