cmake_minimum_required(VERSION 3.28)
project(lens_blur)

enable_testing()

# Set up language settings
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED YES)
set(CMAKE_CXX_EXTENSIONS NO)

# Find Halide
find_package(Halide REQUIRED)

# Generator
add_halide_generator(lens_blur.generator SOURCES lens_blur_generator.cpp)

# Filters
add_halide_library(
    lens_blur_pipeline
    FROM lens_blur.generator
    GENERATOR lens_blur
    FUNCTION_NAME lens_blur
    FILE_BASE_NAME lens_blur
    REGISTRATION lens_blur_registration
)
add_halide_library(
    lens_blur_auto_schedule
    FROM lens_blur.generator
    GENERATOR lens_blur
    AUTOSCHEDULER Halide::Mullapudi2016
    PARAMS autoscheduler.parallelism=4096 autoscheduler.experimental_gpu_schedule=1
)

# Main executable
add_executable(lens_blur_filter process.cpp)
target_link_libraries(
    lens_blur_filter
    PRIVATE Halide::ImageIO lens_blur_pipeline lens_blur_auto_schedule
)

# Test that the app actually works!
set(IMAGE ${CMAKE_CURRENT_LIST_DIR}/../images/rgb_small.png)
if (EXISTS ${IMAGE})
    if (Halide_TARGET MATCHES "metal")
        # Note(antonysigma): Buildbot error message:
        #
        # 2025-06-30 23:26:02.260 lens_blur_filter[32272:21031150] Metal API Validation
        # Enabled -[MTLDebugComputeCommandEncoder _validateThreadsPerThreadgroup:]:1267:
        # failed assertion `(threadsPerThreadgroup.width(32) *
        # threadsPerThreadgroup.height(32) * threadsPerThreadgroup.depth(1))(1024) must
        # be <= 896. (kernel threadgroup size limit)'
        #
        # Possible root cause: Autoscheduler's GPUTilingDedup::max_n_threads is
        # hardcoded to 1024 threads per block. The OSX Metal API caps the value at 836
        # threads per block because of the register pressure in lens_blur's GPU kernel.
        message ("Pipeline lens_blur_auto_schedule skipped for target host-metal")
    else ()
        add_test(NAME lens_blur_filter COMMAND lens_blur_filter ${IMAGE} 32 13 0.5 32 out.png)
        set_tests_properties(
            lens_blur_filter
            PROPERTIES
            LABELS "lens_blur;gpu"
            PASS_REGULAR_EXPRESSION "Success!"
            SKIP_REGULAR_EXPRESSION "\\[SKIP\\]"
        )
        if (COMMAND halide_register_gpu_test)
            halide_register_gpu_test(
                NAME lens_blur_filter
                TARGET lens_blur_filter
                ARGS "${IMAGE}" 32 13 0.5 32 out.png
                USE_WORK_DIR
            )
        endif ()
    endif ()
endif ()

# RunGen-based benchmark. Run every app benchmark at once with
# `ctest -L benchmark_apps`.
add_executable(lens_blur_rungen ${lens_blur_registration})
target_link_libraries(lens_blur_rungen PRIVATE Halide::RunGenMain lens_blur_pipeline)
add_custom_target(lens_blur DEPENDS lens_blur_filter lens_blur_rungen)
add_test(
    NAME lens_blur_benchmark
    COMMAND lens_blur_rungen --benchmarks=all --estimate_all --parsable_output
)
set_tests_properties(lens_blur_benchmark PROPERTIES LABELS "lens_blur;benchmark_apps;gpu")
if (COMMAND halide_register_gpu_test)
    halide_register_gpu_test(
        NAME lens_blur_benchmark
        TARGET lens_blur_rungen
        ARGS --benchmarks=all --estimate_all --parsable_output
    )
endif ()
