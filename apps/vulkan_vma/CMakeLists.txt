cmake_minimum_required(VERSION 3.28)
project(vulkan_vma)

if (NOT Halide_TARGET MATCHES "vulkan")
    message(STATUS "Skipping vulkan_vma: Halide_TARGET is not a Vulkan target")
    return()
endif ()

find_package(Vulkan)
if (NOT Vulkan_FOUND)
    message(WARNING "Could NOT find Vulkan; skipping vulkan_vma")
    add_custom_target(vulkan_vma)
    return()
endif ()

find_path(VulkanHpp_INCLUDE_DIR NAMES vulkan/vulkan_raii.hpp HINTS ${Vulkan_INCLUDE_DIRS})
if (NOT VulkanHpp_INCLUDE_DIR)
    message(WARNING "Could NOT find vulkan/vulkan_raii.hpp (Vulkan-Hpp); skipping vulkan_vma")
    add_custom_target(vulkan_vma)
    return()
endif ()

find_package(VulkanMemoryAllocator CONFIG QUIET)
if (NOT VulkanMemoryAllocator_FOUND)
    find_path(VMA_INCLUDE_DIR NAMES vma/vk_mem_alloc.h vk_mem_alloc.h HINTS ${Vulkan_INCLUDE_DIRS})
    if (NOT VMA_INCLUDE_DIR)
        message(WARNING "Could NOT find VulkanMemoryAllocator (VMA); skipping vulkan_vma")
        add_custom_target(vulkan_vma)
        return()
    endif ()
endif ()

enable_testing()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED YES)
set(CMAKE_CXX_EXTENSIONS NO)

find_package(Halide REQUIRED)

add_halide_generator(vulkan_vma_pipeline.generator SOURCES pipeline_generator.cpp)

add_halide_library(
    vulkan_vma_pipeline
    FROM vulkan_vma_pipeline.generator
    FEATURES vulkan user_context
)

add_executable(vulkan_vma runner.cpp)
target_include_directories(vulkan_vma SYSTEM PRIVATE "${VulkanHpp_INCLUDE_DIR}")
target_link_libraries(vulkan_vma PRIVATE vulkan_vma_pipeline Halide::Runtime Vulkan::Vulkan)
if (TARGET GPUOpen::VulkanMemoryAllocator)
    target_link_libraries(vulkan_vma PRIVATE GPUOpen::VulkanMemoryAllocator)
elseif (VMA_INCLUDE_DIR)
    target_include_directories(vulkan_vma SYSTEM PRIVATE "${VMA_INCLUDE_DIR}")
endif ()

add_test(NAME vulkan_vma COMMAND vulkan_vma)
set_tests_properties(
    vulkan_vma
    PROPERTIES
    LABELS vulkan_vma
    PASS_REGULAR_EXPRESSION "Success!"
    SKIP_REGULAR_EXPRESSION "\\[SKIP\\]"
)
