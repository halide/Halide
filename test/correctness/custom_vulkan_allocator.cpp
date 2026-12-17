#include "Halide.h"
#include "HalideRuntimeVulkan.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

using namespace Halide;

#if defined(_WIN32) && !defined(_WIN64)
#define HL_VKAPI_PTR __stdcall
#else
#define HL_VKAPI_PTR
#endif

namespace {

// Minimal Vulkan 1.0 C ABI definitions so this test compiles without requiring
// the Vulkan SDK headers to be installed on build machines.
HALIDE_VULKAN_DEFINE_NON_DISPATCHABLE_HANDLE(VkDeviceMemory)

constexpr int32_t kVkSuccess = 0;
constexpr uint32_t kVkStructureTypeMemoryAllocateInfo = 5;
constexpr uint32_t kVkStructureTypeBufferCreateInfo = 12;
constexpr uint32_t kVkSharingModeExclusive = 0;
constexpr uint32_t kVkMemoryPropertyHostVisibleBit = 0x2;
constexpr uint32_t kVkMaxMemoryTypes = 32;
constexpr uint32_t kVkMaxMemoryHeaps = 16;

struct MinimalVkBufferCreateInfo {
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    uint64_t size;
    uint32_t usage;
    uint32_t sharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t *pQueueFamilyIndices;
};

struct MinimalVkMemoryRequirements {
    uint64_t size;
    uint64_t alignment;
    uint32_t memoryTypeBits;
};

struct MinimalVkMemoryAllocateInfo {
    uint32_t sType;
    const void *pNext;
    uint64_t allocationSize;
    uint32_t memoryTypeIndex;
};

struct MinimalVkMemoryType {
    uint32_t propertyFlags;
    uint32_t heapIndex;
};

struct MinimalVkMemoryHeap {
    uint64_t size;
    uint32_t flags;
};

struct MinimalVkPhysicalDeviceMemoryProperties {
    uint32_t memoryTypeCount;
    MinimalVkMemoryType memoryTypes[kVkMaxMemoryTypes];
    uint32_t memoryHeapCount;
    MinimalVkMemoryHeap memoryHeaps[kVkMaxMemoryHeaps];
};

using PFN_vkVoidFunction = void(HL_VKAPI_PTR *)(void);
using PFN_vkGetInstanceProcAddr = PFN_vkVoidFunction(HL_VKAPI_PTR *)(VkInstance, const char *);
using PFN_vkGetDeviceProcAddr = PFN_vkVoidFunction(HL_VKAPI_PTR *)(VkDevice, const char *);
using PFN_vkGetPhysicalDeviceMemoryProperties = void(HL_VKAPI_PTR *)(VkPhysicalDevice, MinimalVkPhysicalDeviceMemoryProperties *);
using PFN_vkCreateBuffer = int32_t(HL_VKAPI_PTR *)(VkDevice, const MinimalVkBufferCreateInfo *, const void *, VkBuffer *);
using PFN_vkDestroyBuffer = void(HL_VKAPI_PTR *)(VkDevice, VkBuffer, const void *);
using PFN_vkGetBufferMemoryRequirements = void(HL_VKAPI_PTR *)(VkDevice, VkBuffer, MinimalVkMemoryRequirements *);
using PFN_vkAllocateMemory = int32_t(HL_VKAPI_PTR *)(VkDevice, const MinimalVkMemoryAllocateInfo *, const void *, VkDeviceMemory *);
using PFN_vkFreeMemory = void(HL_VKAPI_PTR *)(VkDevice, VkDeviceMemory, const void *);
using PFN_vkBindBufferMemory = int32_t(HL_VKAPI_PTR *)(VkDevice, VkBuffer, VkDeviceMemory, uint64_t);
using PFN_vkMapMemory = int32_t(HL_VKAPI_PTR *)(VkDevice, VkDeviceMemory, uint64_t, uint64_t, uint32_t, void **);
using PFN_vkUnmapMemory = void(HL_VKAPI_PTR *)(VkDevice, VkDeviceMemory);

// Runtime symbols resolved from Halide's shared JIT Vulkan runtime.
int (*default_vulkan_acquire_context)(void *, halide_vulkan_memory_allocator **, VkInstance *, VkDevice *,
                                      VkPhysicalDevice *, VkQueue *, uint32_t *, VkDebugUtilsMessengerEXT *, bool) = nullptr;
int (*default_vulkan_release_context)(void *, VkInstance, VkDevice, VkQueue, VkDebugUtilsMessengerEXT) = nullptr;
void *(*rt_vulkan_get_symbol)(void *, const char *) = nullptr;
int (*rt_vulkan_wrap_vk_buffer)(void *, halide_buffer_t *, uint64_t) = nullptr;
int (*rt_vulkan_detach_vk_buffer)(void *, halide_buffer_t *) = nullptr;
uint64_t (*rt_vulkan_get_vk_buffer)(void *, halide_buffer_t *) = nullptr;
int (*rt_vulkan_device_release)(void *) = nullptr;
int (*rt_device_crop)(void *, const halide_buffer_t *, halide_buffer_t *) = nullptr;
int (*rt_device_release_crop)(void *, halide_buffer_t *) = nullptr;

uint64_t vk_buf_to_u64(VkBuffer b) {
#if HALIDE_VULKAN_USE_64_BIT_PTR_DEFINES
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(b));
#else
    return static_cast<uint64_t>(b);
#endif
}

VkBuffer u64_to_vk_buf(uint64_t b) {
#if HALIDE_VULKAN_USE_64_BIT_PTR_DEFINES
    return reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(b));
#else
    return static_cast<VkBuffer>(b);
#endif
}

VkDebugUtilsMessengerEXT u64_to_vk_messenger(uint64_t m) {
#if HALIDE_VULKAN_USE_64_BIT_PTR_DEFINES
    return reinterpret_cast<VkDebugUtilsMessengerEXT>(static_cast<uintptr_t>(m));
#else
    return static_cast<VkDebugUtilsMessengerEXT>(m);
#endif
}

struct CustomAllocationRecord {
    VkDeviceMemory memory = 0;
    uint64_t size = 0;
    bool mapped = false;
};

struct CustomVulkanAllocatorState : public Halide::JITUserContext {
    VkDevice device = nullptr;
    VkPhysicalDevice physical_device = nullptr;
    MinimalVkPhysicalDeviceMemoryProperties mem_props = {};
    bool vk_loaded = false;
    halide_vulkan_memory_allocator custom_allocator = {};

    PFN_vkGetInstanceProcAddr pfn_vkGetInstanceProcAddr = nullptr;
    PFN_vkGetDeviceProcAddr pfn_vkGetDeviceProcAddr = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties pfn_vkGetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkCreateBuffer pfn_vkCreateBuffer = nullptr;
    PFN_vkDestroyBuffer pfn_vkDestroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements pfn_vkGetBufferMemoryRequirements = nullptr;
    PFN_vkAllocateMemory pfn_vkAllocateMemory = nullptr;
    PFN_vkFreeMemory pfn_vkFreeMemory = nullptr;
    PFN_vkBindBufferMemory pfn_vkBindBufferMemory = nullptr;
    PFN_vkMapMemory pfn_vkMapMemory = nullptr;
    PFN_vkUnmapMemory pfn_vkUnmapMemory = nullptr;

    std::atomic<int> acquires{0};
    std::atomic<int> releases{0};
    std::atomic<int> alloc_calls{0};
    std::atomic<int> dealloc_calls{0};
    std::atomic<int> live_allocations{0};
    std::atomic<int> host_mapped_allocs{0};

    bool init_vk_functions(VkInstance inst, VkDevice dev, VkPhysicalDevice phys_dev) {
        if (vk_loaded && device == dev) {
            return true;
        }
        pfn_vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            rt_vulkan_get_symbol(this, "vkGetInstanceProcAddr"));
        if (!pfn_vkGetInstanceProcAddr) {
            return false;
        }
        pfn_vkGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
            pfn_vkGetInstanceProcAddr(inst, "vkGetDeviceProcAddr"));
        pfn_vkGetPhysicalDeviceMemoryProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
            pfn_vkGetInstanceProcAddr(inst, "vkGetPhysicalDeviceMemoryProperties"));
        if (!pfn_vkGetDeviceProcAddr || !pfn_vkGetPhysicalDeviceMemoryProperties) {
            return false;
        }

        pfn_vkCreateBuffer = reinterpret_cast<PFN_vkCreateBuffer>(pfn_vkGetDeviceProcAddr(dev, "vkCreateBuffer"));
        pfn_vkDestroyBuffer = reinterpret_cast<PFN_vkDestroyBuffer>(pfn_vkGetDeviceProcAddr(dev, "vkDestroyBuffer"));
        pfn_vkGetBufferMemoryRequirements = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(pfn_vkGetDeviceProcAddr(dev, "vkGetBufferMemoryRequirements"));
        pfn_vkAllocateMemory = reinterpret_cast<PFN_vkAllocateMemory>(pfn_vkGetDeviceProcAddr(dev, "vkAllocateMemory"));
        pfn_vkFreeMemory = reinterpret_cast<PFN_vkFreeMemory>(pfn_vkGetDeviceProcAddr(dev, "vkFreeMemory"));
        pfn_vkBindBufferMemory = reinterpret_cast<PFN_vkBindBufferMemory>(pfn_vkGetDeviceProcAddr(dev, "vkBindBufferMemory"));
        pfn_vkMapMemory = reinterpret_cast<PFN_vkMapMemory>(pfn_vkGetDeviceProcAddr(dev, "vkMapMemory"));
        pfn_vkUnmapMemory = reinterpret_cast<PFN_vkUnmapMemory>(pfn_vkGetDeviceProcAddr(dev, "vkUnmapMemory"));

        if (!pfn_vkCreateBuffer || !pfn_vkDestroyBuffer || !pfn_vkGetBufferMemoryRequirements ||
            !pfn_vkAllocateMemory || !pfn_vkFreeMemory || !pfn_vkBindBufferMemory ||
            !pfn_vkMapMemory || !pfn_vkUnmapMemory) {
            return false;
        }

        device = dev;
        physical_device = phys_dev;
        pfn_vkGetPhysicalDeviceMemoryProperties(physical_device, &mem_props);
        vk_loaded = true;
        return true;
    }

    uint32_t find_memory_type(uint32_t type_bits, uint32_t required_flags, uint32_t preferred_flags) const {
        if (preferred_flags != 0) {
            uint32_t combined = required_flags | preferred_flags;
            for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++) {
                if ((type_bits & (1u << i)) && ((mem_props.memoryTypes[i].propertyFlags & combined) == combined)) {
                    return i;
                }
            }
        }
        for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++) {
            if ((type_bits & (1u << i)) && ((mem_props.memoryTypes[i].propertyFlags & required_flags) == required_flags)) {
                return i;
            }
        }
        return UINT32_MAX;
    }

    static int my_allocate(void * /*user_context*/,
                           halide_vulkan_memory_allocator *allocator,
                           uint64_t size,
                           uint32_t usage_flags,
                           uint32_t required_memory_flags,
                           uint32_t preferred_memory_flags,
                           VkBuffer *out_buffer,
                           void **out_host_ptr,
                           void **out_alloc_handle) {
        auto *self = static_cast<CustomVulkanAllocatorState *>(allocator ? allocator->user_data : nullptr);
        if (!self || !self->vk_loaded || size == 0 || usage_flags == 0 ||
            !out_buffer || !out_host_ptr || !out_alloc_handle) {
            return halide_error_code_device_malloc_failed;
        }

        MinimalVkBufferCreateInfo buf_info = {};
        buf_info.sType = kVkStructureTypeBufferCreateInfo;
        buf_info.size = size;
        buf_info.usage = usage_flags;
        buf_info.sharingMode = kVkSharingModeExclusive;

        VkBuffer vk_buffer = 0;
        if (self->pfn_vkCreateBuffer(self->device, &buf_info, nullptr, &vk_buffer) != kVkSuccess) {
            return halide_error_code_device_malloc_failed;
        }

        MinimalVkMemoryRequirements reqs = {};
        self->pfn_vkGetBufferMemoryRequirements(self->device, vk_buffer, &reqs);

        uint32_t type_idx = self->find_memory_type(reqs.memoryTypeBits, required_memory_flags, preferred_memory_flags);
        if (type_idx == UINT32_MAX) {
            self->pfn_vkDestroyBuffer(self->device, vk_buffer, nullptr);
            return halide_error_code_device_malloc_failed;
        }

        MinimalVkMemoryAllocateInfo alloc_info = {};
        alloc_info.sType = kVkStructureTypeMemoryAllocateInfo;
        alloc_info.allocationSize = reqs.size;
        alloc_info.memoryTypeIndex = type_idx;

        VkDeviceMemory vk_mem = 0;
        if (self->pfn_vkAllocateMemory(self->device, &alloc_info, nullptr, &vk_mem) != kVkSuccess) {
            self->pfn_vkDestroyBuffer(self->device, vk_buffer, nullptr);
            return halide_error_code_device_malloc_failed;
        }

        if (self->pfn_vkBindBufferMemory(self->device, vk_buffer, vk_mem, 0) != kVkSuccess) {
            self->pfn_vkFreeMemory(self->device, vk_mem, nullptr);
            self->pfn_vkDestroyBuffer(self->device, vk_buffer, nullptr);
            return halide_error_code_device_malloc_failed;
        }

        void *mapped_ptr = nullptr;
        const bool wants_host = (required_memory_flags & kVkMemoryPropertyHostVisibleBit) != 0;
        if (wants_host) {
            if (self->pfn_vkMapMemory(self->device, vk_mem, 0, reqs.size, 0, &mapped_ptr) != kVkSuccess) {
                self->pfn_vkFreeMemory(self->device, vk_mem, nullptr);
                self->pfn_vkDestroyBuffer(self->device, vk_buffer, nullptr);
                return halide_error_code_device_malloc_failed;
            }
            self->host_mapped_allocs++;
        }

        auto *rec = new CustomAllocationRecord();
        rec->memory = vk_mem;
        rec->size = reqs.size;
        rec->mapped = wants_host;

        *out_buffer = vk_buffer;
        *out_host_ptr = mapped_ptr;
        *out_alloc_handle = rec;

        self->alloc_calls++;
        self->live_allocations++;
        return halide_error_code_success;
    }

    static int my_deallocate(void * /*user_context*/,
                             halide_vulkan_memory_allocator *allocator,
                             VkBuffer buffer,
                             void *alloc_handle) {
        auto *self = static_cast<CustomVulkanAllocatorState *>(allocator ? allocator->user_data : nullptr);
        if (!self) {
            return halide_error_code_internal_error;
        }
        auto *rec = static_cast<CustomAllocationRecord *>(alloc_handle);
        if (buffer) {
            self->pfn_vkDestroyBuffer(self->device, buffer, nullptr);
        }
        if (rec) {
            if (rec->mapped && rec->memory) {
                self->pfn_vkUnmapMemory(self->device, rec->memory);
            }
            if (rec->memory) {
                self->pfn_vkFreeMemory(self->device, rec->memory, nullptr);
            }
            delete rec;
        }

        self->dealloc_calls++;
        self->live_allocations--;
        return halide_error_code_success;
    }

    static int my_acquire_context(JITUserContext *ctx, void **allocator, void **instance, void **device,
                                  void **physical_device, void **queue, uint32_t *queue_family_index,
                                  void **messenger, bool create) {
        auto *state = static_cast<CustomVulkanAllocatorState *>(ctx);
        state->acquires++;

        halide_vulkan_memory_allocator *default_alloc = nullptr;
        int err = default_vulkan_acquire_context(
            ctx,
            &default_alloc,
            reinterpret_cast<VkInstance *>(instance),
            reinterpret_cast<VkDevice *>(device),
            reinterpret_cast<VkPhysicalDevice *>(physical_device),
            reinterpret_cast<VkQueue *>(queue),
            queue_family_index,
            reinterpret_cast<VkDebugUtilsMessengerEXT *>(messenger),
            create);
        if (err != 0) {
            return err;
        }

        if (*device != nullptr) {
            if (!state->init_vk_functions(reinterpret_cast<VkInstance>(*instance),
                                          reinterpret_cast<VkDevice>(*device),
                                          reinterpret_cast<VkPhysicalDevice>(*physical_device))) {
                default_vulkan_release_context(
                    ctx,
                    reinterpret_cast<VkInstance>(*instance),
                    reinterpret_cast<VkDevice>(*device),
                    reinterpret_cast<VkQueue>(*queue),
                    *reinterpret_cast<VkDebugUtilsMessengerEXT *>(messenger));
                return halide_error_code_symbol_not_found;
            }
            *allocator = &state->custom_allocator;
        } else {
            *allocator = nullptr;
        }
        return 0;
    }

    static int my_release_context(JITUserContext *ctx, void *instance, void *device, void *queue, uint64_t messenger) {
        auto *state = static_cast<CustomVulkanAllocatorState *>(ctx);
        state->releases++;
        return default_vulkan_release_context(
            ctx,
            reinterpret_cast<VkInstance>(instance),
            reinterpret_cast<VkDevice>(device),
            reinterpret_cast<VkQueue>(queue),
            u64_to_vk_messenger(messenger));
    }

    CustomVulkanAllocatorState() {
        custom_allocator.user_data = this;
        custom_allocator.allocate = my_allocate;
        custom_allocator.deallocate = my_deallocate;

        handlers.custom_vulkan_acquire_context = my_acquire_context;
        handlers.custom_vulkan_release_context = my_release_context;
    }
};

}  // namespace

int main(int argc, char **argv) {
    Target target = get_jit_target_from_environment();
    if (!target.has_feature(Target::Vulkan)) {
        printf("[SKIP] Vulkan not enabled.\n");
        return 0;
    }

    // Force-initialize the Vulkan runtime module by running something trivial,
    // then extract runtime symbols from it.
    evaluate_may_gpu<float>(Expr(0.f));

    default_vulkan_acquire_context = reinterpret_cast<decltype(default_vulkan_acquire_context)>(
        Internal::JITSharedRuntime::find_symbol(target, "halide_default_vulkan_acquire_context"));
    default_vulkan_release_context = reinterpret_cast<decltype(default_vulkan_release_context)>(
        Internal::JITSharedRuntime::find_symbol(target, "halide_default_vulkan_release_context"));
    rt_vulkan_get_symbol = reinterpret_cast<decltype(rt_vulkan_get_symbol)>(
        Internal::JITSharedRuntime::find_symbol(target, "halide_vulkan_get_symbol"));
    rt_vulkan_wrap_vk_buffer = reinterpret_cast<decltype(rt_vulkan_wrap_vk_buffer)>(
        Internal::JITSharedRuntime::find_symbol(target, "halide_vulkan_wrap_vk_buffer"));
    rt_vulkan_detach_vk_buffer = reinterpret_cast<decltype(rt_vulkan_detach_vk_buffer)>(
        Internal::JITSharedRuntime::find_symbol(target, "halide_vulkan_detach_vk_buffer"));
    rt_vulkan_get_vk_buffer = reinterpret_cast<decltype(rt_vulkan_get_vk_buffer)>(
        Internal::JITSharedRuntime::find_symbol(target, "halide_vulkan_get_vk_buffer"));
    rt_vulkan_device_release = reinterpret_cast<decltype(rt_vulkan_device_release)>(
        Internal::JITSharedRuntime::find_symbol(target, "halide_vulkan_device_release"));
    rt_device_crop = reinterpret_cast<decltype(rt_device_crop)>(
        Internal::JITSharedRuntime::find_symbol(target, "halide_device_crop"));
    rt_device_release_crop = reinterpret_cast<decltype(rt_device_release_crop)>(
        Internal::JITSharedRuntime::find_symbol(target, "halide_device_release_crop"));

    if (!default_vulkan_acquire_context || !default_vulkan_release_context || !rt_vulkan_get_symbol ||
        !rt_vulkan_wrap_vk_buffer || !rt_vulkan_detach_vk_buffer || !rt_vulkan_get_vk_buffer ||
        !rt_vulkan_device_release || !rt_device_crop || !rt_device_release_crop) {
        printf("Failed to extract Vulkan runtime symbols\n");
        return 1;
    }

    CustomVulkanAllocatorState state;

    const int width = 64, height = 128;

    {
        ImageParam in(Float(32), 2);
        Param<float> scale;
        Func f, g;
        Var x, xi, y;
        f(x, y) = sqrt(in(x, y)) * scale;
        g(x, y) = f(x, y) + 1.0f;
        f.gpu_tile(x, x, xi, 32).compute_at(g, y);
        g.parallel(y);
        g.compile_jit(target);

        // 1. Test multi-threaded GPU execution + scalar uniform buffer via custom allocator.
        Buffer<float> input(width, height);
        input.fill(9.0f);
        in.set(input);
        scale.set(2.0f);

        for (int iter = 0; iter < 3; iter++) {
            Buffer<float> out = g.realize(&state, {width, height});
            out.copy_to_host(&state);
            for (int j = 0; j < height; j++) {
                for (int i = 0; i < width; i++) {
                    const float expected = 3.0f * 2.0f + 1.0f;
                    if (out(i, j) != expected) {
                        printf("Mismatch at (%d, %d): %f != %f\n", i, j, out(i, j), expected);
                        return 1;
                    }
                }
            }
            // Intentionally let `out` go out of scope so ~Buffer() exercises
            // halide_device_free(nullptr, ...) routing back to custom_allocator.
        }

        // 2. Test device_crop on a buffer allocated by our custom allocator
        //    using a GPU-scheduled output Func that writes directly to the cropped VkBuffer.
        Func gpu_f;
        Var xo, yo, yi;
        gpu_f(x, y) = sqrt(in(x, y)) * scale + 1.0f;
        gpu_f.gpu_tile(x, y, xo, yo, xi, yi, 16, 16);
        gpu_f.compile_jit(target);

        Buffer<float> full_out(width, height);
        full_out.fill(-5.0f);
        full_out.copy_to_device(get_device_interface_for_device_api(DeviceAPI::Vulkan), &state);

        Buffer<float> cropped_out = full_out.cropped(1, 16, 32);
        scale.set(4.0f);
        gpu_f.realize(&state, cropped_out);
        cropped_out.device_sync(&state);
        // Release cropped view before reading back full buffer.
        cropped_out = Buffer<float>();
        full_out.set_device_dirty();
        full_out.copy_to_host(&state);

        for (int j = 0; j < height; j++) {
            for (int i = 0; i < width; i++) {
                const float expected = (j >= 16 && j < 48) ? (3.0f * 4.0f + 1.0f) : -5.0f;
                if (full_out(i, j) != expected) {
                    printf("Crop mismatch at (%d, %d): %f != %f\n", i, j, full_out(i, j), expected);
                    return 1;
                }
            }
        }

        // 2b. Verify crop outliving its parent halide_buffer_t keeps the custom
        //     allocation valid until halide_device_release_crop is called.
        {
            Buffer<float> parent_buf(width, height);
            parent_buf.fill(0.0f);
            parent_buf.copy_to_device(get_device_interface_for_device_api(DeviceAPI::Vulkan), &state);

            Buffer<float> surviving_crop(width, 16);
            surviving_crop.set_min(0, 8);
            if (rt_device_crop(&state, parent_buf.raw_buffer(), surviving_crop.raw_buffer()) != 0) {
                printf("halide_device_crop failed\n");
                return 1;
            }
            // Free the parent's device allocation first while surviving_crop still holds a ref.
            parent_buf.device_free(&state);

            scale.set(5.0f);
            gpu_f.realize(&state, surviving_crop);
            surviving_crop.copy_to_host(&state);
            for (int j = 8; j < 24; j++) {
                for (int i = 0; i < width; i++) {
                    const float expected = 3.0f * 5.0f + 1.0f;
                    if (surviving_crop(i, j) != expected) {
                        printf("Surviving crop mismatch at (%d, %d): %f != %f\n", i, j, surviving_crop(i, j), expected);
                        return 1;
                    }
                }
            }
            if (rt_device_release_crop(&state, surviving_crop.raw_buffer()) != 0) {
                printf("halide_device_release_crop failed\n");
                return 1;
            }
        }

        // 3. Test wrapping an externally allocated VkBuffer with halide_vulkan_wrap_vk_buffer.
        VkBuffer ext_vk_buf = 0;
        void *ext_host_ptr = nullptr;
        void *ext_alloc_handle = nullptr;
        // VK_BUFFER_USAGE_STORAGE_BUFFER_BIT (0x20) | TRANSFER_SRC (0x1) | TRANSFER_DST (0x2)
        // VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT (0x1)
        if (CustomVulkanAllocatorState::my_allocate(
                &state, &state.custom_allocator,
                width * height * sizeof(float), 0x23, 0x1, 0,
                &ext_vk_buf, &ext_host_ptr, &ext_alloc_handle) != 0) {
            printf("Failed to allocate external VkBuffer\n");
            return 1;
        }

        Buffer<float> wrapped_in(width, height);
        wrapped_in.fill(16.0f);
        uint64_t raw_handle = vk_buf_to_u64(ext_vk_buf);
        if (rt_vulkan_wrap_vk_buffer(&state, wrapped_in.raw_buffer(), raw_handle) != 0) {
            printf("halide_vulkan_wrap_vk_buffer failed\n");
            return 1;
        }
        if (rt_vulkan_get_vk_buffer(&state, wrapped_in.raw_buffer()) != raw_handle) {
            printf("halide_vulkan_get_vk_buffer returned unexpected handle\n");
            return 1;
        }
        wrapped_in.set_host_dirty();
        wrapped_in.copy_to_device(get_device_interface_for_device_api(DeviceAPI::Vulkan), &state);

        in.set(wrapped_in);
        scale.set(3.0f);
        Buffer<float> wrapped_out = g.realize(&state, {width, height});
        wrapped_out.copy_to_host(&state);

        for (int j = 0; j < height; j++) {
            for (int i = 0; i < width; i++) {
                const float expected = 4.0f * 3.0f + 1.0f;
                if (wrapped_out(i, j) != expected) {
                    printf("Wrapped buffer mismatch at (%d, %d): %f != %f\n", i, j, wrapped_out(i, j), expected);
                    return 1;
                }
            }
        }

        if (rt_vulkan_detach_vk_buffer(&state, wrapped_in.raw_buffer()) != 0) {
            printf("halide_vulkan_detach_vk_buffer failed\n");
            return 1;
        }
        CustomVulkanAllocatorState::my_deallocate(&state, &state.custom_allocator, ext_vk_buf, ext_alloc_handle);

        // Explicitly free device buffers before releasing the device.
        input.device_free(&state);
        full_out.device_free(&state);
        wrapped_out.device_free(&state);
        in.reset();
    }

    // Release cached shader modules (and their scalar uniform buffers) on the context.
    if (rt_vulkan_device_release(&state) != 0) {
        printf("halide_vulkan_device_release failed\n");
        return 1;
    }

    if (state.alloc_calls.load() == 0 ||
        state.alloc_calls.load() != state.dealloc_calls.load() ||
        state.live_allocations.load() != 0) {
        printf("Allocator mismatch: allocs=%d deallocs=%d live=%d\n",
               state.alloc_calls.load(), state.dealloc_calls.load(), state.live_allocations.load());
        return 1;
    }

    if (state.host_mapped_allocs.load() == 0) {
        printf("Expected persistent host-mapped allocations for staging/uniform buffers\n");
        return 1;
    }

    if (state.acquires.load() == 0 || state.acquires.load() != state.releases.load()) {
        printf("Acquire/release mismatch: acquires=%d releases=%d\n",
               state.acquires.load(), state.releases.load());
        return 1;
    }

    printf("Success!\n");
    return 0;
}
