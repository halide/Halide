#include "HalideRuntimeVulkan.h"

#include "common.h"
#include "device_buffer_utils.h"
#include "vulkan_context.h"

using namespace Halide::Runtime::Internal;
using namespace Halide::Runtime::Internal::Vulkan;

extern "C" {

// Runtime entry points referenced by halide_vulkan_get_symbol() in
// vulkan_interface.h, which this test never calls.
void *halide_load_library(const char *) {
    HALIDE_CHECK(nullptr, false);
    return nullptr;
}

void *halide_get_library_symbol(void *, const char *) {
    HALIDE_CHECK(nullptr, false);
    return nullptr;
}

}  // extern "C"

namespace {

struct TestState {
    VulkanMemoryAllocator *allocator = nullptr;
    const VkAllocationCallbacks *callbacks = nullptr;
    bool extension_available = false;
    bool shaders_destroyed = false;
    bool messenger_destroyed = false;
    bool allocator_destroyed = false;
    bool device_destroyed = false;
    bool instance_destroyed = false;
    int messenger_lookups = 0;
    int waits = 0;
} state;

VkInstance instance = (VkInstance)(uintptr_t)1;
VkDevice device = (VkDevice)(uintptr_t)2;
VkPhysicalDevice physical_device = (VkPhysicalDevice)(uintptr_t)3;
VkQueue queue = (VkQueue)(uintptr_t)4;
VkDebugUtilsMessengerEXT messenger = (VkDebugUtilsMessengerEXT)(uintptr_t)5;

void deallocate_tracked(void *user_context, void *ptr) {
    if (ptr == state.allocator) {
        HALIDE_CHECK(user_context, state.shaders_destroyed);
        HALIDE_CHECK(user_context, state.messenger_lookups == 1);
        HALIDE_CHECK(user_context, state.messenger_destroyed == state.extension_available);
        HALIDE_CHECK(user_context, !state.allocator_destroyed);
        state.allocator_destroyed = true;
    }
    deallocate_system(user_context, ptr);
}

VKAPI_ATTR VkResult VKAPI_CALL mock_create_instance(const VkInstanceCreateInfo *, const VkAllocationCallbacks *, VkInstance *) {
    HALIDE_CHECK(nullptr, false);
    return VK_ERROR_INITIALIZATION_FAILED;
}

VKAPI_ATTR void VKAPI_CALL mock_get_physical_device_properties(VkPhysicalDevice dev, VkPhysicalDeviceProperties *properties) {
    HALIDE_CHECK(nullptr, dev == physical_device);
    *properties = {};
}

VKAPI_ATTR VkResult VKAPI_CALL mock_queue_wait_idle(VkQueue q) {
    HALIDE_CHECK(nullptr, q == queue && state.waits == 0);
    state.waits++;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL mock_device_wait_idle(VkDevice dev) {
    HALIDE_CHECK(nullptr, dev == device && state.waits == 1);
    state.waits++;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL mock_destroy_messenger(VkInstance inst, VkDebugUtilsMessengerEXT msg, const VkAllocationCallbacks *callbacks) {
    HALIDE_CHECK(nullptr, inst == instance && msg == messenger);
    HALIDE_CHECK(nullptr, callbacks == state.callbacks);
    HALIDE_CHECK(nullptr, state.shaders_destroyed && !state.allocator_destroyed);
    HALIDE_CHECK(nullptr, !state.messenger_destroyed);
    state.messenger_destroyed = true;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_get_instance_proc_addr(VkInstance inst, const char *name) {
    HALIDE_CHECK(nullptr, inst == instance);
    HALIDE_CHECK(nullptr, strcmp(name, "vkDestroyDebugUtilsMessengerEXT") == 0);
    HALIDE_CHECK(nullptr, !state.allocator_destroyed);
    state.messenger_lookups++;
    return state.extension_available ? (PFN_vkVoidFunction)mock_destroy_messenger : nullptr;
}

VKAPI_ATTR void VKAPI_CALL mock_destroy_device(VkDevice dev, const VkAllocationCallbacks *callbacks) {
    HALIDE_CHECK(nullptr, dev == device && callbacks == state.callbacks);
    HALIDE_CHECK(nullptr, state.allocator_destroyed && !state.device_destroyed);
    state.device_destroyed = true;
}

VKAPI_ATTR void VKAPI_CALL mock_destroy_instance(VkInstance inst, const VkAllocationCallbacks *callbacks) {
    HALIDE_CHECK(nullptr, inst == instance && callbacks == state.callbacks);
    HALIDE_CHECK(nullptr, state.device_destroyed && !state.instance_destroyed);
    state.instance_destroyed = true;
}

void test_destroy_context(bool extension_available, const VkAllocationCallbacks *callbacks) {
    state = {};
    state.extension_available = extension_available;
    state.callbacks = callbacks;
    vkCreateInstance = mock_create_instance;
    vkGetPhysicalDeviceProperties = mock_get_physical_device_properties;
    vkQueueWaitIdle = mock_queue_wait_idle;
    vkDeviceWaitIdle = mock_device_wait_idle;
    vkGetInstanceProcAddr = mock_get_instance_proc_addr;
    vkDestroyDevice = mock_destroy_device;
    vkDestroyInstance = mock_destroy_instance;
    halide_vulkan_set_allocation_callbacks(callbacks);

    const SystemMemoryAllocatorFns system_allocator = {allocate_system, deallocate_tracked};
    state.allocator = VulkanMemoryAllocator::create(&state, VulkanMemoryAllocator::default_config(),
                                                    device, physical_device, system_allocator, callbacks);
    HALIDE_CHECK(nullptr, state.allocator != nullptr);
    HALIDE_CHECK(nullptr, vk_destroy_context(&state, state.allocator, instance, device,
                                             physical_device, queue, messenger) == halide_error_code_success);
    HALIDE_CHECK(nullptr, state.waits == 2 && state.instance_destroyed);
    HALIDE_CHECK(nullptr, get_allocated_system_memory() == 0);
    halide_vulkan_set_allocation_callbacks(nullptr);
}

}  // namespace

namespace Halide::Runtime::Internal::Vulkan {
namespace {

// No shaders are created by this test.
int vk_destroy_shader_modules(void *user_context, VulkanMemoryAllocator *allocator) {
    HALIDE_CHECK(user_context, allocator == state.allocator && state.waits == 2);
    HALIDE_CHECK(user_context, !state.shaders_destroyed && !state.allocator_destroyed);
    state.shaders_destroyed = true;
    return halide_error_code_success;
}

}  // namespace
}  // namespace Halide::Runtime::Internal::Vulkan

int main(int argc, char **argv) {
    VkAllocationCallbacks callbacks = {};
    test_destroy_context(true, &callbacks);
    test_destroy_context(true, nullptr);
    test_destroy_context(false, nullptr);
    halide_print(nullptr, "Success!\n");
    return 0;
}
