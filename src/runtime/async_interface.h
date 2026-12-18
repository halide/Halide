#ifndef HALIDE_RUNTIME_ASYNC_INTERFACE_H
#define HALIDE_RUNTIME_ASYNC_INTERFACE_H

#include "HalideRuntime.h"
#include "device_interface.h"

extern "C" {

struct halide_async_interface_impl_t {
    void (*use_module)();
    void (*release_module)();
    const struct halide_device_interface_t *device_interface;

    int (*malloc_async)(void *user_context, size_t size, void **out_ptr, uint32_t flags,
                        int count, halide_async_id_t *async_ids);
    int (*free_async)(void *user_context, void *ptr, uint32_t flags,
                      int count, halide_async_id_t *async_ids);
    int (*buffer_malloc_async)(void *user_context, struct halide_buffer_t *buf, uint32_t flags,
                               int count, halide_async_id_t *async_ids);
    int (*buffer_free_async)(void *user_context, struct halide_buffer_t *buf, uint32_t flags,
                             int count, halide_async_id_t *async_ids);
    int (*buffer_copy_async)(void *user_context, struct halide_buffer_t *src,
                             const struct halide_async_interface_t *dst_async_interface,
                             struct halide_buffer_t *dst, uint32_t flags,
                             int count, halide_async_id_t *async_ids);
    int (*buffer_crop_async)(void *user_context, const struct halide_buffer_t *src,
                             int slice_dim, int slice_pos, struct halide_buffer_t *dst,
                             int count, halide_async_id_t *async_ids);
    int (*buffer_wrap_native_async)(void *user_context, struct halide_buffer_t *buf, uint64_t handle,
                                    int count, halide_async_id_t *async_ids);
    int (*buffer_detach_native_async)(void *user_context, struct halide_buffer_t *buf,
                                      int count, halide_async_id_t *async_ids);
    int (*initialize_kernels_async)(void *user_context, void **state_ptr, const char *src, int size,
                                    int count, halide_async_id_t *async_ids);
    int (*finalize_kernels_async)(void *user_context, void *state_ptr,
                                  int count, halide_async_id_t *async_ids);
    int (*run_async)(void *user_context, void *state_ptr, const char *entry_name,
                     int blocksX, int blocksY, int blocksZ,
                     int threadsX, int threadsY, int threadsZ,
                     int shared_mem_bytes, const struct halide_type_t arg_types[],
                     void *args[], const int8_t arg_is_buffer[], uint32_t flags,
                     int count, halide_async_id_t *async_ids);
    int (*fence_async)(void *user_context, uint32_t flags,
                       int count, halide_async_id_t *async_ids);
    int (*release_async)(void *user_context,
                         int count, halide_async_id_t *async_ids);
};

extern WEAK int halide_default_buffer_crop_async(void *user_context,
                                                 const struct halide_buffer_t *src,
                                                 int slice_dim, int slice_pos,
                                                 struct halide_buffer_t *dst,
                                                 int count, halide_async_id_t *async_ids);
extern WEAK int halide_default_buffer_wrap_native_async(void *user_context,
                                                        struct halide_buffer_t *buf, uint64_t handle,
                                                        int count, halide_async_id_t *async_ids);
extern WEAK int halide_default_buffer_detach_native_async(void *user_context,
                                                          struct halide_buffer_t *buf,
                                                          int count, halide_async_id_t *async_ids);
extern WEAK int halide_defer_cleanup_async(void *user_context,
                                           int count, halide_async_id_t *async_ids,
                                           void (*cleanup_fn)(void *user_context, void *cleanup_ctx),
                                           void *cleanup_ctx);

}  // extern "C"

namespace Halide {
namespace Runtime {
namespace Internal {

// Returns the async interface of the device backend that owns buf's device
// allocation, or nullptr if buf has no device allocation or its backend has
// no async interface.
ALWAYS_INLINE const halide_async_interface_t *buffer_device_async_interface(const halide_buffer_t *buf) {
    if (buf != nullptr && buf->device != 0 && buf->device_interface != nullptr &&
        buf->device_interface->impl != nullptr) {
        return buf->device_interface->impl->async_interface;
    }
    return nullptr;
}

}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

#endif  // HALIDE_RUNTIME_ASYNC_INTERFACE_H
