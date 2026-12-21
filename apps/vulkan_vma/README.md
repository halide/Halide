# Vulkan-Hpp + VMA Custom Context & Allocator Sample

This sample demonstrates how an application using Khronos
[Vulkan-Hpp](https://github.com/KhronosGroup/Vulkan-Hpp) (`vk::raii`) and AMD's
[Vulkan Memory Allocator (VMA)](https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator)
can share its Vulkan context with an ahead-of-time (AOT) compiled Halide
pipeline and replace Halide's built-in Vulkan block allocator with VMA.

## What It Shows

1. **Custom Context Management (`halide_set_vulkan_acquire_context` /
   `halide_set_vulkan_release_context`)**: `VulkanVmaContext` creates and owns
   `vk::raii::Context`, `vk::raii::Instance`, `vk::raii::PhysicalDevice`,
   `vk::raii::Device`, and `vk::raii::Queue`, returning its
   `halide_vulkan_memory_allocator` instance via `out_allocator` and serializing
   access with a `std::mutex`.
2. **Custom Memory Allocator (`struct halide_vulkan_memory_allocator`)**:
   Populates `{ user_data, allocate, deallocate }` with persistent-mapped VMA
   callbacks built directly on `vmaCreateBuffer` (with `VMA_MEMORY_USAGE_AUTO`
   and `VMA_ALLOCATION_CREATE_MAPPED_BIT`) and `vmaDestroyBuffer`.
3. **Zero-Copy External `VkBuffer` Interop**: Wraps a VMA-allocated `VkBuffer`
   into a `Halide::Runtime::Buffer` via `halide_vulkan_wrap_vk_buffer` and
   detaches it with `halide_vulkan_detach_vk_buffer`.
4. **Clean Teardown**: Calls `halide_device_release` to release Halide's cached
   SPIR-V shader modules and uniform buffers before verifying via
   `vmaCalculateStatistics` that zero VMA allocations remain live.

## Building and Running

Ensure Halide is built and installed (or available in `CMAKE_PREFIX_PATH`),
along with the Vulkan SDK (`Vulkan-Hpp`) and `VulkanMemoryAllocator` (via vcpkg
or `-DVMA_INCLUDE_DIR=/path/to/VulkanMemoryAllocator/include`):

```shell
cmake -G Ninja -S apps/vulkan_vma -B build-vulkan-vma \
  -DCMAKE_BUILD_TYPE=Release \
  -DHalide_TARGET=host-vulkan
cmake --build build-vulkan-vma
ctest --test-dir build-vulkan-vma --output-on-failure
```
