#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#include <vulkan/vulkan_raii.hpp>

#if defined(_MSC_VER)
#pragma warning(push, 0)
#elif defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#endif

#define VMA_IMPLEMENTATION
#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#define VMA_NULLABLE
#define VMA_NOT_NULL
#if __has_include(<vma/vk_mem_alloc.h>)
#include <vma/vk_mem_alloc.h>
#else
#include <vk_mem_alloc.h>
#endif

#if defined(_MSC_VER)
#pragma warning(pop)
#elif defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include "HalideBuffer.h"
#include "HalideRuntimeVulkan.h"
#include "vulkan_vma_pipeline.h"

namespace {

uint64_t vk_buffer_to_u64(VkBuffer buf) {
#if (VK_USE_64_BIT_PTR_DEFINES == 1)
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(buf));
#else
    return static_cast<uint64_t>(buf);
#endif
}

// Application-owned Vulkan context managed with Khronos Vulkan-Hpp (vk::raii)
// paired with AMD's Vulkan Memory Allocator (VMA) implementing Halide's
// 3-field halide_vulkan_memory_allocator interface.
class VulkanVmaContext {
public:
    VulkanVmaContext() = default;

    ~VulkanVmaContext() {
        shutdown();
    }

    VulkanVmaContext(const VulkanVmaContext &) = delete;
    VulkanVmaContext &operator=(const VulkanVmaContext &) = delete;

    bool initialize() {
        try {
            vk_context = std::make_unique<vk::raii::Context>();

            const uint32_t loader_version = vk_context->enumerateInstanceVersion();
#ifdef VK_API_VERSION_1_4
            constexpr uint32_t max_api_version = VK_API_VERSION_1_4;
#else
            constexpr uint32_t max_api_version = VK_API_VERSION_1_3;
#endif
            const uint32_t api_version = std::min(loader_version, max_api_version);

            std::vector<const char *> instance_extensions;
            vk::InstanceCreateFlags instance_flags{};
            const auto avail_inst_exts = vk_context->enumerateInstanceExtensionProperties();
            auto has_inst_ext = [&](const char *name) {
                return std::any_of(avail_inst_exts.begin(), avail_inst_exts.end(),
                                   [&](const vk::ExtensionProperties &ext) {
                                       return std::strcmp(ext.extensionName, name) == 0;
                                   });
            };
            if (has_inst_ext(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
                instance_extensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
                instance_flags |= vk::InstanceCreateFlagBits::eEnumeratePortabilityKHR;
            }
            if (api_version < VK_API_VERSION_1_1 &&
                has_inst_ext(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME)) {
                instance_extensions.push_back(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
            }

            vk::ApplicationInfo app_info(
                "HalideVulkanVmaSample",
                VK_MAKE_API_VERSION(0, 1, 0, 0),
                "Halide",
                VK_MAKE_API_VERSION(0, 1, 0, 0),
                api_version);

            vk::InstanceCreateInfo instance_info(
                instance_flags,
                &app_info,
                0,
                nullptr,
                static_cast<uint32_t>(instance_extensions.size()),
                instance_extensions.data());

            instance = std::make_unique<vk::raii::Instance>(*vk_context, instance_info);

            auto physical_devices = instance->enumeratePhysicalDevices();
            if (physical_devices.empty()) {
                std::printf("[SKIP] No Vulkan physical devices found.\n");
                return false;
            }

            // Prefer discrete GPU, then integrated GPU, then any compute-capable device.
            int selected_dev_idx = -1;
            uint32_t selected_queue_family = 0;
            int best_score = -1;

            for (size_t i = 0; i < physical_devices.size(); i++) {
                const auto props = physical_devices[i].getProperties();
                const auto queue_families = physical_devices[i].getQueueFamilyProperties();
                for (uint32_t qf = 0; qf < static_cast<uint32_t>(queue_families.size()); qf++) {
                    if (queue_families[qf].queueCount > 0 &&
                        (queue_families[qf].queueFlags & vk::QueueFlagBits::eCompute)) {
                        int score = 1;
                        if (props.deviceType == vk::PhysicalDeviceType::eDiscreteGpu) {
                            score = 3;
                        } else if (props.deviceType == vk::PhysicalDeviceType::eIntegratedGpu) {
                            score = 2;
                        }
                        if (score > best_score) {
                            best_score = score;
                            selected_dev_idx = static_cast<int>(i);
                            selected_queue_family = qf;
                        }
                        break;
                    }
                }
            }

            if (selected_dev_idx < 0) {
                std::printf("[SKIP] No Vulkan compute-capable queue family found.\n");
                return false;
            }

            physical_device = std::make_unique<vk::raii::PhysicalDevice>(std::move(physical_devices[selected_dev_idx]));
            queue_family_index = selected_queue_family;

            const auto dev_props = physical_device->getProperties();
            std::printf("Using Vulkan device: %s (API %u.%u.%u)\n",
                        dev_props.deviceName.data(),
                        VK_API_VERSION_MAJOR(dev_props.apiVersion),
                        VK_API_VERSION_MINOR(dev_props.apiVersion),
                        VK_API_VERSION_PATCH(dev_props.apiVersion));

            std::vector<const char *> device_extensions;
            const auto avail_dev_exts = physical_device->enumerateDeviceExtensionProperties();
            auto has_dev_ext = [&](const char *name) {
                return std::any_of(avail_dev_exts.begin(), avail_dev_exts.end(),
                                   [&](const vk::ExtensionProperties &ext) {
                                       return std::strcmp(ext.extensionName, name) == 0;
                                   });
            };
            if (has_dev_ext("VK_KHR_portability_subset")) {
                device_extensions.push_back("VK_KHR_portability_subset");
            }
            if (dev_props.apiVersion < VK_API_VERSION_1_1 &&
                has_dev_ext(VK_KHR_STORAGE_BUFFER_STORAGE_CLASS_EXTENSION_NAME)) {
                device_extensions.push_back(VK_KHR_STORAGE_BUFFER_STORAGE_CLASS_EXTENSION_NAME);
            }

            const vk::PhysicalDeviceFeatures enabled_features = physical_device->getFeatures();
            const float queue_priority = 1.0f;
            vk::DeviceQueueCreateInfo queue_info({}, queue_family_index, 1, &queue_priority);
            vk::DeviceCreateInfo device_info(
                {},
                1,
                &queue_info,
                0,
                nullptr,
                static_cast<uint32_t>(device_extensions.size()),
                device_extensions.data(),
                &enabled_features);

            device = std::make_unique<vk::raii::Device>(*physical_device, device_info);
            queue = std::make_unique<vk::raii::Queue>(device->getQueue(queue_family_index, 0));

            // Initialize AMD Vulkan Memory Allocator (VMA) using dynamic dispatch pointers
            // from vk::raii so no static Vulkan symbols are required.
            VmaVulkanFunctions vma_vulkan_funcs = {};
            vma_vulkan_funcs.vkGetInstanceProcAddr = vk_context->getDispatcher()->vkGetInstanceProcAddr;
            vma_vulkan_funcs.vkGetDeviceProcAddr = instance->getDispatcher()->vkGetDeviceProcAddr;

            VmaAllocatorCreateInfo vma_info = {};
            vma_info.vulkanApiVersion = std::min(api_version, dev_props.apiVersion);
            vma_info.instance = static_cast<VkInstance>(**instance);
            vma_info.physicalDevice = static_cast<VkPhysicalDevice>(**physical_device);
            vma_info.device = static_cast<VkDevice>(**device);
            vma_info.pVulkanFunctions = &vma_vulkan_funcs;

            if (vmaCreateAllocator(&vma_info, &vma_allocator) != VK_SUCCESS) {
                std::fprintf(stderr, "Failed to create VMA allocator\n");
                return false;
            }

            halide_allocator.user_data = this;
            halide_allocator.allocate = &VulkanVmaContext::vma_allocate;
            halide_allocator.deallocate = &VulkanVmaContext::vma_deallocate;

            active_fallback_instance = this;
            return true;
        } catch (const std::exception &e) {
            std::printf("[SKIP] Vulkan initialization unavailable: %s\n", e.what());
            return false;
        }
    }

    void shutdown() {
        if (vma_allocator != VK_NULL_HANDLE) {
            vmaDestroyAllocator(vma_allocator);
            vma_allocator = VK_NULL_HANDLE;
        }
        if (active_fallback_instance == this) {
            active_fallback_instance = nullptr;
        }
        queue.reset();
        device.reset();
        physical_device.reset();
        instance.reset();
        vk_context.reset();
    }

    VmaAllocator vma() const {
        return vma_allocator;
    }

    int acquires() const {
        return acquire_count.load();
    }
    int releases() const {
        return release_count.load();
    }
    int allocations() const {
        return alloc_count.load();
    }
    int deallocations() const {
        return dealloc_count.load();
    }
    uint64_t bytes_requested() const {
        return total_bytes_requested.load();
    }

    // Halide context hooks
    static int halide_acquire(void *user_context,
                              halide_vulkan_memory_allocator **out_allocator,
                              VkInstance *out_instance,
                              VkDevice *out_device,
                              VkPhysicalDevice *out_physical_device,
                              VkQueue *out_queue,
                              uint32_t *out_queue_family_index,
                              VkDebugUtilsMessengerEXT *out_messenger,
                              bool /*create*/) {
        // Halide::Runtime::Buffer destructors invoke halide_device_free(nullptr, buf)
        // if device_free(user_context) was not called explicitly, so fall back to the
        // active context when user_context is null.
        auto *self = user_context ? static_cast<VulkanVmaContext *>(user_context) : active_fallback_instance;
        if (!self || !self->device) {
            return halide_error_code_device_interface_no_device;
        }

        self->context_mutex.lock();
        *out_allocator = &self->halide_allocator;
        *out_instance = static_cast<VkInstance>(**self->instance);
        *out_device = static_cast<VkDevice>(**self->device);
        *out_physical_device = static_cast<VkPhysicalDevice>(**self->physical_device);
        *out_queue = static_cast<VkQueue>(**self->queue);
        *out_queue_family_index = self->queue_family_index;
        if (out_messenger) {
            *out_messenger = VK_NULL_HANDLE;
        }
        self->acquire_count++;
        return halide_error_code_success;
    }

    static int halide_release(void *user_context,
                              VkInstance /*instance*/,
                              VkDevice /*device*/,
                              VkQueue /*queue*/,
                              VkDebugUtilsMessengerEXT /*messenger*/) {
        auto *self = user_context ? static_cast<VulkanVmaContext *>(user_context) : active_fallback_instance;
        if (!self) {
            return halide_error_code_generic_error;
        }
        self->release_count++;
        self->context_mutex.unlock();
        return halide_error_code_success;
    }

    // Halide memory allocator callbacks backed by VMA
    static int vma_allocate(void * /*user_context*/,
                            halide_vulkan_memory_allocator *allocator,
                            uint64_t size,
                            uint32_t usage_flags,
                            uint32_t required_memory_flags,
                            uint32_t preferred_memory_flags,
                            VkBuffer *out_buffer,
                            void **out_host_ptr,
                            void **out_alloc_handle) {
        auto *self = static_cast<VulkanVmaContext *>(allocator ? allocator->user_data : nullptr);
        if (!self || !self->vma_allocator || !out_buffer || !out_host_ptr || !out_alloc_handle) {
            return halide_error_code_device_malloc_failed;
        }

        vk::BufferCreateInfo buffer_info(
            {},
            size,
            vk::BufferUsageFlags(usage_flags),
            vk::SharingMode::eExclusive);

        VmaAllocationCreateInfo alloc_info = {};
        alloc_info.usage = VMA_MEMORY_USAGE_AUTO;
        alloc_info.requiredFlags = required_memory_flags;
        alloc_info.preferredFlags = preferred_memory_flags;
        if (required_memory_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
            alloc_info.flags |= VMA_ALLOCATION_CREATE_MAPPED_BIT;
            alloc_info.flags |= (preferred_memory_flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
        }

        VmaAllocation vma_alloc = VK_NULL_HANDLE;
        VmaAllocationInfo vma_alloc_info = {};
        if (vmaCreateBuffer(self->vma_allocator,
                            &static_cast<const VkBufferCreateInfo &>(buffer_info),
                            &alloc_info,
                            out_buffer,
                            &vma_alloc,
                            &vma_alloc_info) != VK_SUCCESS) {
            return halide_error_code_device_malloc_failed;
        }

        *out_host_ptr = vma_alloc_info.pMappedData;
        *out_alloc_handle = vma_alloc;

        self->alloc_count++;
        self->total_bytes_requested += size;
        return halide_error_code_success;
    }

    static int vma_deallocate(void * /*user_context*/,
                              halide_vulkan_memory_allocator *allocator,
                              VkBuffer buffer,
                              void *alloc_handle) {
        auto *self = static_cast<VulkanVmaContext *>(allocator ? allocator->user_data : nullptr);
        if (!self || !self->vma_allocator) {
            return halide_error_code_internal_error;
        }
        if (buffer != VK_NULL_HANDLE) {
            vmaDestroyBuffer(self->vma_allocator, buffer, static_cast<VmaAllocation>(alloc_handle));
            self->dealloc_count++;
        }
        return halide_error_code_success;
    }

private:
    static inline VulkanVmaContext *active_fallback_instance = nullptr;

    std::unique_ptr<vk::raii::Context> vk_context;
    std::unique_ptr<vk::raii::Instance> instance;
    std::unique_ptr<vk::raii::PhysicalDevice> physical_device;
    std::unique_ptr<vk::raii::Device> device;
    std::unique_ptr<vk::raii::Queue> queue;
    uint32_t queue_family_index = 0;

    VmaAllocator vma_allocator = VK_NULL_HANDLE;
    halide_vulkan_memory_allocator halide_allocator = {};
    std::mutex context_mutex;

    std::atomic<int> acquire_count{0};
    std::atomic<int> release_count{0};
    std::atomic<int> alloc_count{0};
    std::atomic<int> dealloc_count{0};
    std::atomic<uint64_t> total_bytes_requested{0};
};

bool verify_output(const Halide::Runtime::Buffer<float, 2> &in,
                   float scale,
                   float bias,
                   const Halide::Runtime::Buffer<float, 2> &out) {
    const int width = out.width();
    const int height = out.height();
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            const int xm1 = std::max(0, x - 1);
            const int xp1 = std::min(width - 1, x + 1);
            const float blurred = (in(xm1, y) + 2.0f * in(x, y) + in(xp1, y)) * 0.25f;
            const float expected = blurred * scale + bias;
            if (std::fabs(out(x, y) - expected) > 1e-4f) {
                std::fprintf(stderr, "Mismatch at (%d, %d): got %f, expected %f\n",
                             x, y, out(x, y), expected);
                return false;
            }
        }
    }
    return true;
}

}  // namespace

int main() {
    VulkanVmaContext ctx;
    if (!ctx.initialize()) {
        return 0;
    }

    // Register our custom Vulkan-Hpp + VMA acquire/release handlers with Halide.
    halide_set_vulkan_acquire_context(&VulkanVmaContext::halide_acquire);
    halide_set_vulkan_release_context(&VulkanVmaContext::halide_release);

    constexpr int width = 256;
    constexpr int height = 128;
    constexpr float scale = 1.5f;
    constexpr float bias = 0.25f;

    // 1. Run the pipeline letting Halide allocate all device, intermediate,
    //    staging, and uniform buffers through our VMA allocator.
    {
        Halide::Runtime::Buffer<float, 2> input(width, height);
        Halide::Runtime::Buffer<float, 2> output(width, height);

        for (int y = 0; y < height; y++) {
            for (int x = 0; x < width; x++) {
                input(x, y) = static_cast<float>((x * 3 + y * 5) % 64);
            }
        }
        input.set_host_dirty();

        int err = vulkan_vma_pipeline(&ctx, input, scale, bias, output);
        if (err != 0) {
            std::fprintf(stderr, "vulkan_vma_pipeline failed with error %d\n", err);
            return 1;
        }

        err = halide_copy_to_host(&ctx, output);
        if (err != 0) {
            std::fprintf(stderr, "halide_copy_to_host failed with error %d\n", err);
            return 1;
        }

        if (!verify_output(input, scale, bias, output)) {
            return 1;
        }

        halide_device_free(&ctx, input);
        halide_device_free(&ctx, output);
    }

    // 2. Demonstrate zero-copy interop by wrapping an application-created VMA
    //    VkBuffer into a Halide buffer with halide_vulkan_wrap_vk_buffer.
    {
        vk::BufferCreateInfo ext_buf_info(
            {},
            width * height * sizeof(float),
            vk::BufferUsageFlagBits::eStorageBuffer |
                vk::BufferUsageFlagBits::eTransferSrc |
                vk::BufferUsageFlagBits::eTransferDst);

        VmaAllocationCreateInfo ext_alloc_info = {};
        ext_alloc_info.usage = VMA_MEMORY_USAGE_AUTO;
        ext_alloc_info.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

        VkBuffer raw_vk_buf = VK_NULL_HANDLE;
        VmaAllocation raw_vma_alloc = VK_NULL_HANDLE;
        if (vmaCreateBuffer(ctx.vma(),
                            &static_cast<const VkBufferCreateInfo &>(ext_buf_info),
                            &ext_alloc_info,
                            &raw_vk_buf,
                            &raw_vma_alloc,
                            nullptr) != VK_SUCCESS) {
            std::fprintf(stderr, "Failed to allocate external VMA buffer\n");
            return 1;
        }

        Halide::Runtime::Buffer<float, 2> input(width, height);
        Halide::Runtime::Buffer<float, 2> wrapped_output(nullptr, width, height);
        for (int y = 0; y < height; y++) {
            for (int x = 0; x < width; x++) {
                input(x, y) = static_cast<float>((x + y * 7) % 32);
            }
        }
        input.set_host_dirty();

        if (halide_vulkan_wrap_vk_buffer(&ctx, wrapped_output, vk_buffer_to_u64(raw_vk_buf)) != 0) {
            std::fprintf(stderr, "halide_vulkan_wrap_vk_buffer failed\n");
            vmaDestroyBuffer(ctx.vma(), raw_vk_buf, raw_vma_alloc);
            return 1;
        }

        int err = vulkan_vma_pipeline(&ctx, input, scale, bias, wrapped_output);
        if (err != 0) {
            std::fprintf(stderr, "vulkan_vma_pipeline on wrapped buffer failed: %d\n", err);
            halide_vulkan_detach_vk_buffer(&ctx, wrapped_output);
            vmaDestroyBuffer(ctx.vma(), raw_vk_buf, raw_vma_alloc);
            return 1;
        }

        // Allocate host backing to read back and verify the wrapped VMA buffer.
        std::vector<float> host_readback(width * height, 0.0f);
        wrapped_output.raw_buffer()->host = reinterpret_cast<uint8_t *>(host_readback.data());
        if (halide_copy_to_host(&ctx, wrapped_output) != 0) {
            std::fprintf(stderr, "halide_copy_to_host from wrapped buffer failed\n");
            halide_vulkan_detach_vk_buffer(&ctx, wrapped_output);
            vmaDestroyBuffer(ctx.vma(), raw_vk_buf, raw_vma_alloc);
            return 1;
        }
        wrapped_output.raw_buffer()->host = nullptr;

        Halide::Runtime::Buffer<float, 2> check_view(host_readback.data(), width, height);
        if (!verify_output(input, scale, bias, check_view)) {
            halide_vulkan_detach_vk_buffer(&ctx, wrapped_output);
            vmaDestroyBuffer(ctx.vma(), raw_vk_buf, raw_vma_alloc);
            return 1;
        }

        halide_vulkan_detach_vk_buffer(&ctx, wrapped_output);
        vmaDestroyBuffer(ctx.vma(), raw_vk_buf, raw_vma_alloc);
        halide_device_free(&ctx, input);
    }

    // Release Halide's cached shader modules and uniform buffers on our device
    // before checking VMA statistics and tearing down VMA + vk::raii handles.
    halide_device_release(&ctx, halide_vulkan_device_interface());

    VmaTotalStatistics vma_stats = {};
    vmaCalculateStatistics(ctx.vma(), &vma_stats);
    if (vma_stats.total.statistics.allocationCount != 0) {
        std::fprintf(stderr, "Leaked %u VMA allocations (%llu bytes)!\n",
                     vma_stats.total.statistics.allocationCount,
                     static_cast<unsigned long long>(vma_stats.total.statistics.allocationBytes));
        return 1;
    }

    if (ctx.allocations() == 0 || ctx.allocations() != ctx.deallocations()) {
        std::fprintf(stderr, "Unexpected VMA callback counts: alloc=%d dealloc=%d\n",
                     ctx.allocations(), ctx.deallocations());
        return 1;
    }

    if (ctx.acquires() == 0 || ctx.acquires() != ctx.releases()) {
        std::fprintf(stderr, "Unexpected context acquire/release counts: %d vs %d\n",
                     ctx.acquires(), ctx.releases());
        return 1;
    }

    std::printf("VMA stats: %d allocations (%llu bytes total), 0 leaked allocations.\n",
                ctx.allocations(),
                static_cast<unsigned long long>(ctx.bytes_requested()));
    std::printf("Success!\n");
    return 0;
}
