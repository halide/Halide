cmake_minimum_required(VERSION 3.28)
project(cuda_mat_mul)

# These schedules are for CUDA - the half precision ones use tensor cores - and
# the results are checked against cuBLAS, so there is nothing here to build for
# any other device API. CI builds every app under each of its GPU targets, and
# adding cuda on top of one of those emits the kernels for whichever API wins.
if (NOT Halide_TARGET MATCHES "cuda")
    message(STATUS "Skipping cuda_mat_mul: Halide_TARGET is not a CUDA target")
    return()
endif ()

# This just checks whether CUDA is available ahead of time to allow
# skipping this app when CUDA/cuBLAS are not installed on the system.
find_package(CUDAToolkit)
if (NOT CUDAToolkit_FOUND)
    message(WARNING "Could NOT find CUDA")
    add_custom_target(cuda_mat_mul)
    return()
endif ()

if (NOT TARGET CUDA::cublas)
    message(WARNING "Could NOT find cuBLAS")
    add_custom_target(cuda_mat_mul)
    return()
endif ()

enable_testing()

# Set up language settings
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED YES)
set(CMAKE_CXX_EXTENSIONS NO)

# Find Halide
find_package(Halide REQUIRED)

# Generator
add_halide_generator(mat_mul.generator SOURCES mat_mul_generator.cpp)

# Filters. The operand type picks the schedule: half precision gets the tensor
# cores, and float gets a schedule that accumulates in ordinary registers. Both
# stage their inputs with asynchronous copies, which need compute capability
# 8.0 or above.
add_halide_library(
    mat_mul
    FROM mat_mul.generator
    FEATURES cuda cuda_capability_80
    PARAMS size=1024 A.type=float32 B.type=float32 out.type=float32
)
add_halide_library(
    mat_mul_f16
    FROM mat_mul.generator
    GENERATOR mat_mul
    FEATURES cuda cuda_capability_80
    PARAMS size=1024 A.type=float16 B.type=float16 out.type=float32
)

add_halide_library(
    mat_mul_f16_acc16
    FROM mat_mul.generator
    GENERATOR mat_mul
    FEATURES cuda cuda_capability_80
    PARAMS size=1024 A.type=float16 B.type=float16 out.type=float16
)
add_halide_library(
    mat_mul_bf16
    FROM mat_mul.generator
    GENERATOR mat_mul
    FEATURES cuda cuda_capability_80
    PARAMS size=1024 A.type=bfloat16 B.type=bfloat16 out.type=float32
)
add_halide_library(
    mat_mul_u8
    FROM mat_mul.generator
    GENERATOR mat_mul
    FEATURES cuda cuda_capability_80
    PARAMS size=1024 A.type=uint8 B.type=uint8 out.type=int32
)

# Tile IR optimization hints only apply on the exact architecture they name.
add_halide_library(
    mat_mul_tileir
    FROM mat_mul.generator
    GENERATOR mat_mul
    FEATURES cuda cuda_capability_120 cuda_tile_ir
    PARAMS size=1024 A.type=float16 B.type=float16 out.type=float32
)

# Main executable
add_executable(cuda_mat_mul runner.cpp)
target_link_libraries(
    cuda_mat_mul
    PRIVATE
    mat_mul mat_mul_f16 mat_mul_f16_acc16 mat_mul_bf16 mat_mul_u8 mat_mul_tileir Halide::Halide Halide::Tools
    CUDA::cudart CUDA::cublas
)

# Test that the app actually works!
add_test(NAME mat_mul COMMAND cuda_mat_mul)
set_tests_properties(
    mat_mul
    PROPERTIES
    LABELS cuda_mat_mul
    PASS_REGULAR_EXPRESSION "Success!"
    SKIP_REGULAR_EXPRESSION "\\[SKIP\\]"
)
