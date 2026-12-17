#ifndef HALIDE_HALIDERUNTIMEVULKAN_H
#define HALIDE_HALIDERUNTIMEVULKAN_H

// Don't include HalideRuntime.h if the contents of it were already pasted into a generated header above this one
#ifndef HALIDE_HALIDERUNTIME_H

#include "HalideRuntime.h"

#endif
/** \file
 *  Routines specific to the Halide Vulkan runtime.
 */

#ifdef __cplusplus
extern "C" {
#endif

#define HALIDE_RUNTIME_VULKAN

#ifndef HALIDE_VULKAN_USE_64_BIT_PTR_DEFINES
#if defined(VK_USE_64_BIT_PTR_DEFINES)
#define HALIDE_VULKAN_USE_64_BIT_PTR_DEFINES VK_USE_64_BIT_PTR_DEFINES
#elif defined(__LP64__) || defined(_WIN64) || (defined(__x86_64__) && !defined(__ILP32__)) || defined(_M_X64) || defined(__ia64) || defined(_M_IA64) || defined(__aarch64__) || defined(__powerpc64__) || (defined(__riscv) && __riscv_xlen == 64)
#define HALIDE_VULKAN_USE_64_BIT_PTR_DEFINES 1
#else
#define HALIDE_VULKAN_USE_64_BIT_PTR_DEFINES 0
#endif
#endif

// Guard against redefining handles if vulkan.h was included elsewhere
#ifndef VK_DEFINE_HANDLE

#define HALIDE_VULKAN_DEFINE_HANDLE(object) typedef struct object##_T *(object);

#ifndef HALIDE_VULKAN_DEFINE_NON_DISPATCHABLE_HANDLE
#if (HALIDE_VULKAN_USE_64_BIT_PTR_DEFINES == 1)
#define HALIDE_VULKAN_DEFINE_NON_DISPATCHABLE_HANDLE(object) typedef struct object##_T *(object);
#else
#define HALIDE_VULKAN_DEFINE_NON_DISPATCHABLE_HANDLE(object) typedef uint64_t(object);
#endif
#endif

HALIDE_VULKAN_DEFINE_HANDLE(VkInstance)
HALIDE_VULKAN_DEFINE_HANDLE(VkPhysicalDevice)
HALIDE_VULKAN_DEFINE_HANDLE(VkDevice)
HALIDE_VULKAN_DEFINE_HANDLE(VkQueue)
HALIDE_VULKAN_DEFINE_NON_DISPATCHABLE_HANDLE(VkBuffer)
HALIDE_VULKAN_DEFINE_NON_DISPATCHABLE_HANDLE(VkCommandPool)
HALIDE_VULKAN_DEFINE_NON_DISPATCHABLE_HANDLE(VkDebugUtilsMessengerEXT)

#endif

extern const struct halide_device_interface_t *halide_vulkan_device_interface();

/** These are forward declared here to allow clients to override the
 *  Halide Vulkan runtime. Do not call them. */
// @{
extern int halide_vulkan_initialize_kernels(void *user_context, void **state_ptr,
                                            const char *src, int size);

extern int halide_vulkan_run(void *user_context,
                             void *state_ptr,
                             const char *entry_name,
                             int blocksX, int blocksY, int blocksZ,
                             int threadsX, int threadsY, int threadsZ,
                             int shared_mem_bytes,
                             size_t arg_sizes[],
                             void *args[],
                             int8_t arg_is_buffer[]);

extern void halide_vulkan_finalize_kernels(void *user_context, void *state_ptr);

// @}

struct halide_vulkan_memory_allocator;

typedef int (*halide_vulkan_allocate_fn)(void *user_context,
                                         struct halide_vulkan_memory_allocator *allocator,
                                         uint64_t size,
                                         uint32_t usage_flags,
                                         uint32_t required_memory_flags,
                                         uint32_t preferred_memory_flags,
                                         VkBuffer *out_buffer,
                                         void **out_host_ptr,
                                         void **out_alloc_handle);

typedef int (*halide_vulkan_deallocate_fn)(void *user_context,
                                           struct halide_vulkan_memory_allocator *allocator,
                                           VkBuffer buffer,
                                           void *alloc_handle);

/** Function table and user state for allocating Vulkan buffers and device memory.
 * Clients overriding halide_vulkan_acquire_context or
 * halide_vulkan_create_memory_allocator can populate their own
 * halide_vulkan_memory_allocator (for example, setting user_data to a
 * VmaAllocator).
 *
 * `usage_flags` is a VkBufferUsageFlags bitmask, and `required_memory_flags` /
 * `preferred_memory_flags` are VkMemoryPropertyFlags bitmasks. When
 * `required_memory_flags` includes VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
 * `out_host_ptr` must be set to a persistently mapped host pointer valid for
 * the lifetime of the buffer; otherwise `out_host_ptr` may be set to NULL.
 * `out_alloc_handle` is an opaque allocator-owned token (e.g. VmaAllocation)
 * passed back to `deallocate`. */
typedef struct halide_vulkan_memory_allocator {
    void *user_data;
    halide_vulkan_allocate_fn allocate;
    halide_vulkan_deallocate_fn deallocate;
} halide_vulkan_memory_allocator;

typedef struct halide_vulkan_memory_allocator *(*halide_vulkan_create_memory_allocator_t)(
    void *user_context,
    VkInstance instance,
    VkDevice device,
    VkPhysicalDevice physical_device);

typedef int (*halide_vulkan_destroy_memory_allocator_t)(
    void *user_context,
    struct halide_vulkan_memory_allocator *allocator);

/** Create or destroy a Vulkan memory allocator for the given context handles.
 * By default these construct and tear down Halide's built-in block allocator;
 * override via halide_set_vulkan_create_memory_allocator /
 * halide_set_vulkan_destroy_memory_allocator (or weak linking in AOT builds)
 * to use a custom allocator with Halide's default Vulkan context. */
// @{
extern struct halide_vulkan_memory_allocator *halide_vulkan_create_memory_allocator(
    void *user_context,
    VkInstance instance,
    VkDevice device,
    VkPhysicalDevice physical_device);

extern int halide_vulkan_destroy_memory_allocator(
    void *user_context,
    struct halide_vulkan_memory_allocator *allocator);

extern halide_vulkan_create_memory_allocator_t halide_set_vulkan_create_memory_allocator(
    halide_vulkan_create_memory_allocator_t handler);

extern halide_vulkan_destroy_memory_allocator_t halide_set_vulkan_destroy_memory_allocator(
    halide_vulkan_destroy_memory_allocator_t handler);
// @}

// The default implementation of halide_vulkan_acquire_context uses
// the global pointers above, and serializes access with a mutex.
// Overriding implementations of acquire/release must implement the
// following behavior:

// - halide_vulkan_acquire_context should always store a valid
//   allocator/instance/device/physical_device/queue in the corresponding out
//   parameters, or return an error code.
// - A call to halide_vulkan_acquire_context is followed by a matching
//   call to halide_vulkan_release_context. halide_vulkan_acquire_context
//   should block while a previous call (if any) has not yet been
//   released via halide_vulkan_release_context.
// - Parameters:
//      allocator: a halide_vulkan_memory_allocator handle used for allocating device buffers
//      instance: the vulkan instance handle
//      device: the vulkan device handle
//      physical_device: the vulkan physical device handle
//      queue: the vulkan queue handle
//      queue_family_index: the index corresponding to the device queue properties for the device (as described by vkGetPhysicalDeviceQueueFamilyProperties)
//      messenger: optional debug utils messenger handle (may be VK_NULL_HANDLE)
//      create: if set to true, attempt to create a new vulkan context, otherwise acquire the current one
extern int halide_vulkan_acquire_context(void *user_context,
                                         struct halide_vulkan_memory_allocator **allocator,
                                         VkInstance *instance,
                                         VkDevice *device,
                                         VkPhysicalDevice *physical_device,
                                         VkQueue *queue,
                                         uint32_t *queue_family_index,
                                         VkDebugUtilsMessengerEXT *messenger,
                                         bool create = true);

extern int halide_vulkan_release_context(void *user_context,
                                         VkInstance instance,
                                         VkDevice device,
                                         VkQueue queue,
                                         VkDebugUtilsMessengerEXT messenger);

typedef int (*halide_vulkan_acquire_context_t)(void *,                                    // user_context
                                               struct halide_vulkan_memory_allocator **,  // allocator out parameter
                                               VkInstance *,                              // instance out parameter
                                               VkDevice *,                                // device out parameter
                                               VkPhysicalDevice *,                        // physical device out parameter
                                               VkQueue *,                                 // queue out parameter
                                               uint32_t *,                                // queue family index out parameter
                                               VkDebugUtilsMessengerEXT *,                // debug messenger out parameter
                                               bool);                                     // should create a context if none exist
typedef int (*halide_vulkan_release_context_t)(void *,                                    // user_context
                                               VkInstance,                                // instance
                                               VkDevice,                                  // device
                                               VkQueue,                                   // queue
                                               VkDebugUtilsMessengerEXT);                 // debug messenger

/** Set custom methods to acquire and release Vulkan contexts */
// @{
extern halide_vulkan_acquire_context_t halide_set_vulkan_acquire_context(halide_vulkan_acquire_context_t handler);
extern halide_vulkan_release_context_t halide_set_vulkan_release_context(halide_vulkan_release_context_t handler);
// @}

/** Wrap, detach, or query an external VkBuffer handle on a halide_buffer_t.
 * On 32-bit platforms VkBuffer is a 64-bit non-dispatchable handle, so handles
 * are passed and returned as uint64_t. */
// @{
extern int halide_vulkan_wrap_vk_buffer(void *user_context, struct halide_buffer_t *buf, uint64_t vk_buffer);
extern int halide_vulkan_detach_vk_buffer(void *user_context, struct halide_buffer_t *buf);
extern uint64_t halide_vulkan_get_vk_buffer(void *user_context, struct halide_buffer_t *buf);
// @}

/** Release any currently-unused cached device allocations back to Halide's default Vulkan allocator. */
extern int halide_vulkan_release_unused_device_allocations(void *user_context);
// --

// Override the default allocation callbacks (default uses Vulkan runtime implementation)
extern void halide_vulkan_set_allocation_callbacks(const struct VkAllocationCallbacks *callbacks);

// Access the current allocation callbacks
// -- may return nullptr ... which indicates the default Vulkan runtime implementation is being used)
extern const struct VkAllocationCallbacks *halide_vulkan_get_allocation_callbacks(void *user_context);

// Access methods to assign/retrieve required layer names for the context
extern void halide_vulkan_set_layer_names(const char *n);
extern const char *halide_vulkan_get_layer_names(void *user_context);

// Access methods to assign/retrieve required externsion names for the context
extern void halide_vulkan_set_extension_names(const char *n);
extern const char *halide_vulkan_get_extension_names(void *user_context);

// Access methods to assign/retrieve required device type names for the context (either "cpu", "gpu" (any), "discrete-gpu" (only), "virtual-gpu" (sw))
extern void halide_vulkan_set_device_type(const char *n);
extern const char *halide_vulkan_get_device_type(void *user_context);

// Access methods to assign/retrieve specific build options to the Vulkan runtime compiler
extern void halide_vulkan_set_build_options(const char *n);
extern const char *halide_vulkan_get_build_options(void *user_context);

#ifdef __cplusplus
}  // End extern "C"
#endif

#endif  // HALIDE_HALIDERUNTIMEVULKAN_H
