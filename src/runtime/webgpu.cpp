#include "HalideRuntimeWebGPU.h"
#include "device_buffer_utils.h"
#include "device_interface.h"
#include "gpu_context_common.h"
#include "printer.h"
#include "runtime_atomics.h"
#include "scoped_spin_lock.h"

#include "mini_webgpu.h"

#ifndef HALIDE_RUNTIME_WEBGPU_NATIVE_API
#error "HALIDE_RUNTIME_WEBGPU_NATIVE_API must be defined"
#endif

namespace Halide {
namespace Runtime {
namespace Internal {
namespace WebGPU {

extern WEAK halide_device_interface_t webgpu_device_interface;

WEAK int create_webgpu_context(void *user_context);

// A WebGPU instance/adapter/device defined in this module with weak linkage.
WEAK WGPUInstance global_instance = nullptr;
WEAK WGPUAdapter global_adapter = nullptr;
WEAK WGPUDevice global_device = nullptr;
// Lock to synchronize access to the global WebGPU context.
volatile ScopedSpinLock::AtomicFlag WEAK context_lock = 0;

// A staging buffer used for host<->device copies.
WEAK WGPUBuffer global_staging_buffer = nullptr;

// A flag to signify that the WebGPU device was lost.
WEAK bool device_was_lost = false;

}  // namespace WebGPU
}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

using namespace Halide::Runtime::Internal;
using namespace Halide::Runtime::Internal::WebGPU;

extern "C" {

// The default implementation of halide_webgpu_acquire_context uses the global
// pointers above, and serializes access with a spin lock.
// Overriding implementations of acquire/release must implement the following
// behavior:
// - halide_webgpu_acquire_context should always store a valid
//   instance/adapter/device in instance_ret/adapter_ret/device_ret, or return
//   an error code.
// - A call to halide_webgpu_acquire_context is followed by a matching call to
//   halide_webgpu_release_context. halide_webgpu_acquire_context should block
//   while a previous call (if any) has not yet been released via
//   halide_webgpu_release_context.
WEAK int halide_default_webgpu_acquire_context(void *user_context,
                                               WGPUInstance *instance_ret,
                                               WGPUAdapter *adapter_ret,
                                               WGPUDevice *device_ret,
                                               WGPUBuffer *staging_buffer_ret,
                                               bool create = true) {
    debug(user_context)
        << "WGPU: halide_webgpu_acquire_context (user_context: " << user_context
        << ", global_device: " << global_device
        << ", create: " << create
        << ")\n";
    halide_abort_if_false(user_context, &context_lock != nullptr);
    while (__atomic_test_and_set(&context_lock, __ATOMIC_ACQUIRE)) {
    }

    if (create && (global_device == nullptr)) {
        int status = create_webgpu_context(user_context);
        if (status != halide_error_code_success) {
            __atomic_clear(&context_lock, __ATOMIC_RELEASE);
            return status;
        }
    }

    if (device_was_lost) {
        __atomic_clear(&context_lock, __ATOMIC_RELEASE);
        return halide_error_code_generic_error;
    }

    *instance_ret = global_instance;
    *adapter_ret = global_adapter;
    *device_ret = global_device;
    *staging_buffer_ret = global_staging_buffer;

    return halide_error_code_success;
}

WEAK int halide_default_webgpu_release_context(void *user_context) {
    __atomic_clear(&context_lock, __ATOMIC_RELEASE);
    return halide_error_code_success;
}

}  // extern "C" linkage

namespace Halide {
namespace Runtime {
namespace Internal {
namespace WebGPU {

WEAK halide_webgpu_acquire_context_t acquire_context = (halide_webgpu_acquire_context_t)halide_default_webgpu_acquire_context;
WEAK halide_webgpu_release_context_t release_context = (halide_webgpu_release_context_t)halide_default_webgpu_release_context;

}  // namespace WebGPU
}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

extern "C" {

WEAK int halide_webgpu_acquire_context(void *user_context,
                                       WGPUInstance *instance_ret,
                                       WGPUAdapter *adapter_ret,
                                       WGPUDevice *device_ret,
                                       WGPUBuffer *staging_buffer_ret,
                                       bool create = true) {
    return WebGPU::acquire_context(user_context, (void **)instance_ret, (void **)adapter_ret,
                                   (void **)device_ret, (void **)staging_buffer_ret, create);
}

WEAK halide_webgpu_acquire_context_t halide_set_webgpu_acquire_context(halide_webgpu_acquire_context_t handler) {
    halide_webgpu_acquire_context_t result = WebGPU::acquire_context;
    WebGPU::acquire_context = handler;
    return result;
}

WEAK int halide_webgpu_release_context(void *user_context) {
    return WebGPU::release_context(user_context);
}

WEAK halide_webgpu_release_context_t halide_set_webgpu_release_context(halide_webgpu_release_context_t handler) {
    halide_webgpu_release_context_t result = WebGPU::release_context;
    WebGPU::release_context = handler;
    return result;
}

}  // extern "C" linkage

namespace Halide {
namespace Runtime {
namespace Internal {
namespace WebGPU {

// Helper object to acquire and release the WebGPU context.
class WgpuContext {
    void *user_context;

public:
    WGPUInstance instance = nullptr;
    WGPUAdapter adapter = nullptr;
    WGPUDevice device = nullptr;
    WGPUQueue queue = nullptr;

    // A staging buffer used for host<->device copies.
    WGPUBuffer staging_buffer = nullptr;

    int error_code = 0;

    ALWAYS_INLINE explicit WgpuContext(void *user_context)
        : user_context(user_context) {
        error_code = halide_webgpu_acquire_context(
            user_context, &instance, &adapter, &device, &staging_buffer);
        if (error_code == halide_error_code_success) {
            queue = wgpuDeviceGetQueue(device);
        }
    }

    ALWAYS_INLINE ~WgpuContext() {
        if (queue) {
            wgpuQueueRelease(queue);
        }
        (void)halide_webgpu_release_context(user_context);  // ignore errors
    }
};

namespace {

// Convert a WGPUStringView to a null-terminated C string for use with the
// Halide printer. If the view is already null-terminated (length == WGPU_STRLEN),
// returns sv.data directly. Otherwise copies up to buf_size-1 bytes into buf
// and null-terminates it.
const char *wgpu_sv_to_cstr(WGPUStringView sv, char *buf, size_t buf_size) {
    // If sv.data is NULL, return an empty string to avoid dereferencing a
    // null pointer. This can happen if a WebGPU API returns a WGPUStringView
    // with data == NULL (e.g. an empty or absent string). This check must
    // come before the WGPU_STRLEN fast-path so that a null data pointer is
    // never returned directly.
    if (sv.data == nullptr) {
        if (buf_size > 0) {
            buf[0] = '\0';
        }
        return buf;
    }
    if (sv.length == WGPU_STRLEN) {
        return sv.data;
    }
    // Guard against buf_size == 0 to avoid unsigned underflow when computing
    // buf_size - 1 below.
    if (buf_size == 0) {
        return buf;
    }
    size_t len = sv.length < buf_size - 1 ? sv.length : buf_size - 1;
    for (size_t i = 0; i < len; i++) {
        buf[i] = sv.data[i];
    }
    buf[len] = '\0';
    return buf;
}

}  // namespace

// Helper class for handling asynchronous errors for a set of WebGPU API calls
// within a particular scope.
class ErrorScope {
public:
    ALWAYS_INLINE ErrorScope(void *user_context, WGPUInstance instance, WGPUDevice device)
        : user_context(user_context), instance(instance), device(device) {
        // Capture validation and OOM errors.
        wgpuDevicePushErrorScope(device, WGPUErrorFilter_Validation);
        wgpuDevicePushErrorScope(device, WGPUErrorFilter_OutOfMemory);
    }

    ALWAYS_INLINE ~ErrorScope() {
        if (!already_waited) {
            wait();
        }
    }

    // Wait for all error callbacks in this scope to fire.
    // Returns the error code (or success).
    halide_error_code_t wait() {
        if (already_waited) {
            return error_code;
        }
        error_code = halide_error_code_success;

        WGPUPopErrorScopeCallbackInfo callbackInfo = WGPU_POP_ERROR_SCOPE_CALLBACK_INFO_INIT;
        callbackInfo.mode = WGPUCallbackMode_WaitAnyOnly;
        callbackInfo.callback = error_callback;
        callbackInfo.userdata1 = this;

        // Pop and wait for each error scope separately (LIFO order).
        // First pop the OOM scope (pushed second).
        WGPUFuture future1 = wgpuDevicePopErrorScope(device, callbackInfo);
        WGPUFutureWaitInfo wait_info1 = WGPU_FUTURE_WAIT_INFO_INIT;
        wait_info1.future = future1;
        wgpuInstanceWaitAny(instance, 1, &wait_info1, UINT64_MAX);

        // Then pop the validation scope (pushed first).
        WGPUFuture future2 = wgpuDevicePopErrorScope(device, callbackInfo);
        WGPUFutureWaitInfo wait_info2 = WGPU_FUTURE_WAIT_INFO_INIT;
        wait_info2.future = future2;
        wgpuInstanceWaitAny(instance, 1, &wait_info2, UINT64_MAX);

        already_waited = true;
        return error_code;
    }

private:
    void *user_context;
    WGPUInstance instance;
    WGPUDevice device;

    // The error code reported by the callback functions.
    volatile halide_error_code_t error_code;
    bool already_waited = false;

    // The error callback function. Logs any errors.
    static void error_callback(WGPUPopErrorScopeStatus status,
                               WGPUErrorType type,
                               WGPUStringView message,
                               void *userdata1,
                               void *userdata2) {
        (void)status;
        (void)userdata2;
        ErrorScope *context = (ErrorScope *)userdata1;
        char buf[512];
        switch (type) {
        case WGPUErrorType_NoError:
            // Do not overwrite the error_code to avoid masking earlier errors.
            break;
        case WGPUErrorType_Validation:
            error(context->user_context) << "WGPU: validation error: "
                                         << wgpu_sv_to_cstr(message, buf, sizeof(buf)) << "\n";
            context->error_code = halide_error_code_generic_error;
            break;
        case WGPUErrorType_OutOfMemory:
            error(context->user_context) << "WGPU: out-of-memory error: "
                                         << wgpu_sv_to_cstr(message, buf, sizeof(buf)) << "\n";
            context->error_code = halide_error_code_out_of_memory;
            break;
        default:
            error(context->user_context) << "WGPU: unknown error (" << type
                                         << "): " << wgpu_sv_to_cstr(message, buf, sizeof(buf)) << "\n";
            context->error_code = halide_error_code_generic_error;
        }
    }
};

// WgpuBufferHandle represents a device buffer with an offset.
struct WgpuBufferHandle {
    uint64_t offset;
    WGPUBuffer buffer;
};

// A cache for compiled WGSL shader modules.
WEAK Halide::Internal::GPUCompilationCache<WGPUDevice, WGPUShaderModule>
    shader_cache;

namespace {

halide_error_code_t init_error_code = halide_error_code_success;

void device_lost_callback(WGPUDevice const *device,
                          WGPUDeviceLostReason reason,
                          WGPUStringView message,
                          void *userdata1,
                          void *userdata2) {
    void *user_context = userdata1;
    // Apparently this should not be treated as a fatal error
    if (reason == WGPUDeviceLostReason_Destroyed) {
        return;
    }
    char buf[512];
    error(user_context) << "WGPU device lost (" << reason << "): "
                        << wgpu_sv_to_cstr(message, buf, sizeof(buf)) << "\n";
    device_was_lost = true;
}

void request_device_callback(WGPURequestDeviceStatus status,
                             WGPUDevice device,
                             WGPUStringView message,
                             void *userdata1,
                             void *userdata2) {
    void *user_context = userdata1;
    if (status != WGPURequestDeviceStatus_Success) {
        char buf[512];
        error(user_context) << "wgpuAdapterRequestDevice failed ("
                            << status << "): " << wgpu_sv_to_cstr(message, buf, sizeof(buf)) << "\n";
        init_error_code = halide_error_code_generic_error;
        return;
    }
    device_was_lost = false;
    global_device = device;
}

void request_adapter_callback(WGPURequestAdapterStatus status,
                              WGPUAdapter adapter,
                              WGPUStringView message,
                              void *userdata1,
                              void *userdata2) {

    void *user_context = userdata1;
    debug(user_context)
        << "WGPU: request_adapter_callback (status: " << status << ")\n";
    if (status != WGPURequestAdapterStatus_Success) {
        char buf[512];
        debug(user_context) << "wgpuInstanceRequestAdapter failed: ("
                            << status << "): " << wgpu_sv_to_cstr(message, buf, sizeof(buf)) << "\n";
        init_error_code = halide_error_code_generic_error;
        return;
    }
    global_adapter = adapter;
}

size_t round_up_to_multiple_of_4(size_t x) {
    return (x + 3) & ~0x3;
}

}  // namespace

WEAK int create_webgpu_context(void *user_context) {
    debug(user_context)
        << "WGPU: create_webgpu_context (user_context: " << user_context
        << ")\n";

    // Reset init_error_code so a previous failure doesn't persist across
    // context-release + re-create cycles.
    init_error_code = halide_error_code_success;

    // TimedWaitAny is required: all wgpuInstanceWaitAny calls below use
    // UINT64_MAX as the timeout. Without this feature, those calls may
    // block indefinitely (or fail) on implementations that don't support
    // timed waits. Requiring it here ensures we fail fast at instance
    // creation if the backend doesn't support it.
    WGPUInstanceFeatureName required_features[] = {WGPUInstanceFeatureName_TimedWaitAny};
    WGPUInstanceDescriptor instance_desc = WGPU_INSTANCE_DESCRIPTOR_INIT;
    instance_desc.requiredFeatureCount = 1;
    instance_desc.requiredFeatures = required_features;
    global_instance = wgpuCreateInstance(&instance_desc);
    debug(user_context)
        << "WGPU: wgpuCreateInstance produced: (" << global_instance
        << ")\n";
    if (!global_instance) {
        error(user_context)
            << "WGPU: wgpuCreateInstance failed (TimedWaitAny not supported)\n";
        return halide_error_code_generic_error;
    }

    // Request adapter and wait on the future.
    WGPURequestAdapterCallbackInfo adapter_callback_info = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
    adapter_callback_info.mode = WGPUCallbackMode_WaitAnyOnly;
    adapter_callback_info.callback = request_adapter_callback;
    adapter_callback_info.userdata1 = user_context;

    WGPUFuture adapter_future = wgpuInstanceRequestAdapter(global_instance, nullptr, adapter_callback_info);

    debug(user_context)
        << "WGPU: waiting for adapter\n";

    WGPUFutureWaitInfo adapter_wait_info = WGPU_FUTURE_WAIT_INFO_INIT;
    adapter_wait_info.future = adapter_future;
    wgpuInstanceWaitAny(global_instance, 1, &adapter_wait_info, UINT64_MAX);

    if (init_error_code != halide_error_code_success) {
        return init_error_code;
    }
    if (global_adapter == nullptr) {
        error(user_context) << "WGPU: adapter request failed\n";
        return halide_error_code_generic_error;
    }

    debug(user_context)
        << "WGPU: got adapter: " << global_adapter << "\n";

    // Now request the device.
    // Use the defaults for most limits.
    WGPULimits requestedLimits = WGPU_LIMITS_INIT;

    // Try to get adapter limits (succeeds on Dawn native; may fail on Emscripten until
    // wgpuAdapterGetLimits is supported, see https://github.com/halide/Halide/issues/7248).
    // On failure we keep default limits from WGPU_LIMITS_INIT.
    WGPULimits supportedLimits = WGPU_LIMITS_INIT;
    if (wgpuAdapterGetLimits(global_adapter, &supportedLimits) != WGPUStatus_Success) {
        debug(user_context) << "wgpuAdapterGetLimits failed\n";
    } else {
        // Raise the limits on buffer size and workgroup storage/invocations.
        requestedLimits.maxBufferSize =
            supportedLimits.maxBufferSize;
        requestedLimits.maxStorageBufferBindingSize =
            supportedLimits.maxStorageBufferBindingSize;
        requestedLimits.maxComputeWorkgroupStorageSize =
            supportedLimits.maxComputeWorkgroupStorageSize;
        requestedLimits.maxComputeInvocationsPerWorkgroup =
            supportedLimits.maxComputeInvocationsPerWorkgroup;
        requestedLimits.maxComputeWorkgroupSizeX =
            supportedLimits.maxComputeWorkgroupSizeX;
        requestedLimits.maxComputeWorkgroupSizeY =
            supportedLimits.maxComputeWorkgroupSizeY;
        requestedLimits.maxComputeWorkgroupSizeZ =
            supportedLimits.maxComputeWorkgroupSizeZ;
    }

    WGPUDeviceDescriptor device_desc = WGPU_DEVICE_DESCRIPTOR_INIT;
    device_desc.requiredLimits = &requestedLimits;
    device_desc.deviceLostCallbackInfo.mode = WGPUCallbackMode_AllowSpontaneous;
    device_desc.deviceLostCallbackInfo.callback = device_lost_callback;
    device_desc.deviceLostCallbackInfo.userdata1 = user_context;

    WGPURequestDeviceCallbackInfo device_callback_info = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
    device_callback_info.mode = WGPUCallbackMode_WaitAnyOnly;
    device_callback_info.callback = request_device_callback;
    device_callback_info.userdata1 = user_context;

    WGPUFuture device_future = wgpuAdapterRequestDevice(global_adapter, &device_desc, device_callback_info);

    debug(user_context)
        << "WGPU: waiting for device\n";

    WGPUFutureWaitInfo device_wait_info = WGPU_FUTURE_WAIT_INFO_INIT;
    device_wait_info.future = device_future;
    wgpuInstanceWaitAny(global_instance, 1, &device_wait_info, UINT64_MAX);

    if (init_error_code != halide_error_code_success) {
        return init_error_code;
    }
    if (global_device == nullptr) {
        error(user_context) << "WGPU: device request failed\n";
        return halide_error_code_generic_error;
    }

    debug(user_context)
        << "WGPU: got device: " << global_device << "\n";

    // Create a staging buffer for transfers.
    constexpr int kStagingBufferSize = 4 * 1024 * 1024;
    WGPUBufferDescriptor buffer_desc = WGPU_BUFFER_DESCRIPTOR_INIT;
    buffer_desc.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead;
    buffer_desc.size = kStagingBufferSize;

    ErrorScope error_scope(user_context, global_instance, global_device);
    global_staging_buffer = wgpuDeviceCreateBuffer(global_device, &buffer_desc);

    halide_error_code_t error_code = error_scope.wait();
    if (error_code != halide_error_code_success) {
        global_staging_buffer = nullptr;
        init_error_code = error_code;
    }

    return init_error_code;
}

}  // namespace WebGPU
}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

using namespace Halide::Runtime::Internal::WebGPU;

extern "C" {

WEAK int halide_webgpu_device_malloc(void *user_context, halide_buffer_t *buf) {
    debug(user_context)
        << "WGPU: halide_webgpu_device_malloc (user_context: " << user_context
        << ", buf: " << buf << ")\n";

    if (buf->device) {
        return halide_error_code_success;
    }

    WgpuContext context(user_context);
    if (context.error_code) {
        return context.error_code;
    }

    ErrorScope error_scope(user_context, context.instance, context.device);

    WGPUBufferDescriptor desc = WGPU_BUFFER_DESCRIPTOR_INIT;
    desc.usage = WGPUBufferUsage_Storage |
                 WGPUBufferUsage_CopyDst |
                 WGPUBufferUsage_CopySrc;
    desc.size = round_up_to_multiple_of_4(buf->size_in_bytes());

    WgpuBufferHandle *device_handle =
        (WgpuBufferHandle *)malloc(sizeof(WgpuBufferHandle));
    device_handle->buffer = wgpuDeviceCreateBuffer(context.device, &desc);
    device_handle->offset = 0;

    int error_code = error_scope.wait();
    if (error_code != halide_error_code_success) {
        return error_code;
    }

    buf->device = (uint64_t)device_handle;
    buf->device_interface = &webgpu_device_interface;
    buf->device_interface->impl->use_module();

    debug(user_context)
        << "      Allocated device buffer " << (void *)buf->device << "\n";

    return halide_error_code_success;
}

WEAK int halide_webgpu_device_free(void *user_context, halide_buffer_t *buf) {
    if (buf->device == 0) {
        return halide_error_code_success;
    }

    WgpuBufferHandle *handle = (WgpuBufferHandle *)buf->device;

    debug(user_context)
        << "WGPU: halide_webgpu_device_free (user_context: " << user_context
        << ", buf: " << buf << ") WGPUBuffer: " << handle->buffer << "\n";

    WgpuContext context(user_context);
    if (context.error_code) {
        return context.error_code;
    }

    wgpuBufferRelease(handle->buffer);
    free(handle);
    buf->device = 0;
    buf->device_interface->impl->release_module();
    buf->device_interface = nullptr;

    return halide_error_code_success;
}

WEAK int halide_webgpu_device_sync(void *user_context, halide_buffer_t *) {
    WgpuContext context(user_context);
    if (context.error_code) {
        return context.error_code;
    }

    ErrorScope error_scope(user_context, context.instance, context.device);

    // Wait for all work on the queue to finish.
    struct WorkDoneResult {
        volatile WGPUQueueWorkDoneStatus status;
    };
    WorkDoneResult result;
    // Initialize status to a non-success sentinel so that if the callback
    // never fires, we take the error path instead of reading uninitialized
    // memory. See wgpuInstanceWaitAny below.
    result.status = WGPUQueueWorkDoneStatus_Error;

    WGPUQueueWorkDoneCallbackInfo callbackInfo = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
    callbackInfo.mode = WGPUCallbackMode_WaitAnyOnly;
    callbackInfo.callback = [](WGPUQueueWorkDoneStatus status, WGPUStringView message, void *userdata1, void *userdata2) {
        WorkDoneResult *result = (WorkDoneResult *)userdata1;
        result->status = status;
    };
    callbackInfo.userdata1 = &result;

    WGPUFuture work_done_future = wgpuQueueOnSubmittedWorkDone(context.queue, callbackInfo);

    int error_code = error_scope.wait();
    if (error_code != halide_error_code_success) {
        return error_code;
    }

    WGPUFutureWaitInfo wait_info = WGPU_FUTURE_WAIT_INFO_INIT;
    wait_info.future = work_done_future;
    wgpuInstanceWaitAny(context.instance, 1, &wait_info, UINT64_MAX);

    if (result.status != WGPUQueueWorkDoneStatus_Success) {
        halide_error(user_context, "wgpuQueueOnSubmittedWorkDone failed");
        return halide_error_code_device_sync_failed;
    }
    return halide_error_code_success;
}

WEAK int halide_webgpu_device_release(void *user_context) {
    debug(user_context)
        << "WGPU: halide_webgpu_device_release (user_context: " << user_context
        << ")\n";

    // The WgpuContext object does not allow the context storage to be modified,
    // so we use halide_acquire_context directly.
    int err;
    WGPUInstance instance;
    WGPUAdapter adapter;
    WGPUDevice device;
    WGPUBuffer staging_buffer;
    err = halide_webgpu_acquire_context(user_context,
                                        &instance, &adapter, &device, &staging_buffer, false);
    if (err != halide_error_code_success) {
        return err;
    }

    if (device) {
        shader_cache.delete_context(user_context, device,
                                    wgpuShaderModuleRelease);

        // Release the device/adapter/instance/staging_buffer, if we created them.
        if (device == global_device) {
            if (staging_buffer) {
                wgpuBufferRelease(staging_buffer);
                global_staging_buffer = nullptr;
            }

            // Destroy the device first to release internal resources (async threads, etc.)
            // This is required for Dawn native to allow the process to exit cleanly.
            wgpuDeviceDestroy(device);
            debug(user_context)
                << "WGPU: wgpuDeviceDestroy (device: " << device << ")\n";
            wgpuDeviceRelease(device);
            debug(user_context)
                << "WGPU: wgpuDeviceRelease (device: " << device << ")\n";
            global_device = nullptr;

            wgpuAdapterRelease(adapter);
            debug(user_context)
                << "WGPU: wgpuAdapterRelease (adapter: " << adapter << ")\n";
            global_adapter = nullptr;

            wgpuInstanceRelease(instance);
            debug(user_context)
                << "WGPU: wgpuInstanceRelease (instance: " << instance << ")\n";
            global_instance = nullptr;
        }
    }

    return halide_webgpu_release_context(user_context);
}

WEAK int halide_webgpu_device_and_host_malloc(void *user_context,
                                              struct halide_buffer_t *buf) {
    return halide_default_device_and_host_malloc(user_context, buf,
                                                 &webgpu_device_interface);
}

WEAK int halide_webgpu_device_and_host_free(void *user_context,
                                            struct halide_buffer_t *buf) {
    return halide_default_device_and_host_free(user_context, buf,
                                               &webgpu_device_interface);
}

namespace {

// Copy `size` bytes of data from buffer `src` to a host pointer `dst`.
int do_copy_to_host(void *user_context, WgpuContext *context, uint8_t *dst,
                    WGPUBuffer src, int64_t src_offset, int64_t size) {
    // Copy chunks via the staging buffer.
    int64_t staging_buffer_size = wgpuBufferGetSize(context->staging_buffer);
    for (int64_t offset = 0; offset < size; offset += staging_buffer_size) {
        int64_t num_bytes = staging_buffer_size;
        if (offset + num_bytes > size) {
            num_bytes = size - offset;
        }

        // Copy this chunk to the staging buffer.
        WGPUCommandEncoder encoder =
            wgpuDeviceCreateCommandEncoder(context->device, nullptr);
        wgpuCommandEncoderCopyBufferToBuffer(encoder, src, src_offset + offset,
                                             context->staging_buffer,
                                             0, num_bytes);
        WGPUCommandBuffer command_buffer =
            wgpuCommandEncoderFinish(encoder, nullptr);
        wgpuQueueSubmit(context->queue, 1, &command_buffer);

        struct BufferMapResult {
            volatile WGPUMapAsyncStatus map_status;
        };
        BufferMapResult result;
        // Initialize map_status to a non-success sentinel so that if the
        // callback never fires, we take the error path instead of reading
        // uninitialized memory. See wgpuInstanceWaitAny below.
        result.map_status = WGPUMapAsyncStatus_Error;

        // Map the staging buffer for reading.
        WGPUBufferMapCallbackInfo mapCallbackInfo = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
        mapCallbackInfo.mode = WGPUCallbackMode_WaitAnyOnly;
        mapCallbackInfo.callback = [](WGPUMapAsyncStatus status, WGPUStringView message, void *userdata1, void *userdata2) {
            BufferMapResult *result = (BufferMapResult *)userdata1;
            result->map_status = status;
        };
        mapCallbackInfo.userdata1 = &result;

        WGPUFuture map_future = wgpuBufferMapAsync(
            context->staging_buffer, WGPUMapMode_Read, 0, num_bytes,
            mapCallbackInfo);

        WGPUFutureWaitInfo wait_info = WGPU_FUTURE_WAIT_INFO_INIT;
        wait_info.future = map_future;
        wgpuInstanceWaitAny(context->instance, 1, &wait_info, UINT64_MAX);

        if (result.map_status != WGPUMapAsyncStatus_Success) {
            error(user_context) << "wgpuBufferMapAsync failed: "
                                << result.map_status << "\n";
            return halide_error_code_copy_to_host_failed;
        }

        // Copy the data from the mapped staging buffer to the host allocation.
        const void *src = wgpuBufferGetConstMappedRange(context->staging_buffer,
                                                        0, num_bytes);
        memcpy(dst + offset, src, num_bytes);
        wgpuBufferUnmap(context->staging_buffer);
    }

    return halide_error_code_success;
}

int do_multidimensional_copy(void *user_context, WgpuContext *context,
                             const device_copy &c,
                             int64_t src_idx, int64_t dst_idx,
                             int d, bool from_host, bool to_host) {
    if (d > MAX_COPY_DIMS) {
        error(user_context)
            << "Buffer has too many dimensions to copy to/from GPU\n";
        return halide_error_code_bad_dimensions;
    } else if (d == 0) {
        int err = 0;

        WgpuBufferHandle *src = (WgpuBufferHandle *)(c.src);
        WgpuBufferHandle *dst = (WgpuBufferHandle *)(c.dst);

        debug(user_context) << "    from " << (from_host ? "host" : "device")
                            << " to " << (to_host ? "host" : "device") << ", "
                            << (void *)c.src << " + " << src_idx
                            << " -> " << (void *)c.dst << " + " << dst_idx
                            << ", " << c.chunk_size << " bytes\n";
        uint64_t copy_size = round_up_to_multiple_of_4(c.chunk_size);
        if (!from_host && to_host) {
            err = do_copy_to_host(user_context, context,
                                  (uint8_t *)(c.dst + dst_idx),
                                  src->buffer, src_idx + src->offset,
                                  copy_size);
        } else if (from_host && !to_host) {
            wgpuQueueWriteBuffer(context->queue, dst->buffer,
                                 dst_idx + dst->offset,
                                 (void *)(c.src + src_idx), copy_size);
        } else if (!from_host && !to_host) {
            // Create a command encoder and encode a copy command.
            WGPUCommandEncoder encoder =
                wgpuDeviceCreateCommandEncoder(context->device, nullptr);
            wgpuCommandEncoderCopyBufferToBuffer(encoder,
                                                 src->buffer,
                                                 src_idx + src->offset,
                                                 dst->buffer,
                                                 dst_idx + dst->offset,
                                                 c.chunk_size);

            // Submit the copy command.
            WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(encoder, nullptr);
            wgpuQueueSubmit(context->queue, 1, &cmd);
            wgpuCommandEncoderRelease(encoder);
        } else if ((c.dst + dst_idx) != (c.src + src_idx)) {
            // Could reach here if a user called directly into the
            // WebGPU API for a device->host copy on a source buffer
            // with device_dirty = false.
            halide_debug_assert(user_context, false && "unimplemented");
        }

        return err;
    } else {
        ssize_t src_off = 0, dst_off = 0;
        for (int i = 0; i < (int)c.extent[d - 1]; i++) {
            int err = do_multidimensional_copy(user_context, context, c,
                                               src_idx + src_off,
                                               dst_idx + dst_off,
                                               d - 1, from_host, to_host);
            dst_off += c.dst_stride_bytes[d - 1];
            src_off += c.src_stride_bytes[d - 1];
            if (err) {
                return err;
            }
        }
    }
    return halide_error_code_success;
}

}  // namespace

WEAK int halide_webgpu_buffer_copy(void *user_context,
                                   struct halide_buffer_t *src,
                                   const struct halide_device_interface_t *dst_device_interface,
                                   struct halide_buffer_t *dst) {
    debug(user_context)
        << "WGPU: halide_webgpu_buffer_copy (user_context: " << user_context
        << ", src: " << src << ", dst: " << dst << ")\n";

    // We only handle copies between WebGPU devices or to/from the host.
    halide_abort_if_false(user_context,
                          dst_device_interface == nullptr ||
                              dst_device_interface == &webgpu_device_interface);

    if ((src->device_dirty() || src->host == nullptr) &&
        src->device_interface != &webgpu_device_interface) {
        halide_abort_if_false(user_context,
                              dst_device_interface == &webgpu_device_interface);
        // This is handled at the higher level.
        return halide_error_code_incompatible_device_interface;
    }

    bool from_host = (src->device_interface != &webgpu_device_interface) ||
                     (src->device == 0) ||
                     (src->host_dirty() && src->host != nullptr);
    bool to_host = !dst_device_interface;

    halide_abort_if_false(user_context, from_host || src->device);
    halide_abort_if_false(user_context, to_host || dst->device);

    device_copy c = make_buffer_copy(src, from_host, dst, to_host);

    int err = halide_error_code_success;
    {
        WgpuContext context(user_context);
        if (context.error_code) {
            return context.error_code;
        }

        ErrorScope error_scope(user_context, context.instance, context.device);

        err = do_multidimensional_copy(user_context, &context, c,
                                       c.src_begin, c.dst_begin, dst->dimensions,
                                       from_host, to_host);
        if (err == halide_error_code_success) {
            err = error_scope.wait();
        }
    }

    return err;
}

WEAK int halide_webgpu_copy_to_device(void *user_context,
                                      halide_buffer_t *buf) {
    return halide_webgpu_buffer_copy(user_context, buf,
                                     &webgpu_device_interface, buf);
}

WEAK int halide_webgpu_copy_to_host(void *user_context, halide_buffer_t *buf) {
    return halide_webgpu_buffer_copy(user_context, buf,
                                     nullptr, buf);
}

namespace {

WEAK int webgpu_device_crop_from_offset(void *user_context,
                                        const struct halide_buffer_t *src,
                                        int64_t offset,
                                        struct halide_buffer_t *dst) {
    WgpuContext context(user_context);
    if (context.error_code) {
        return context.error_code;
    }

    dst->device_interface = src->device_interface;

    WgpuBufferHandle *src_handle = (WgpuBufferHandle *)src->device;
    wgpuBufferAddRef(src_handle->buffer);

    WgpuBufferHandle *dst_handle =
        (WgpuBufferHandle *)malloc(sizeof(WgpuBufferHandle));
    dst_handle->buffer = src_handle->buffer;
    dst_handle->offset = src_handle->offset + offset;
    dst->device = (uint64_t)dst_handle;

    return halide_error_code_success;
}

}  // namespace

WEAK int halide_webgpu_device_crop(void *user_context,
                                   const struct halide_buffer_t *src,
                                   struct halide_buffer_t *dst) {
    const int64_t offset = calc_device_crop_byte_offset(src, dst);
    return webgpu_device_crop_from_offset(user_context, src, offset, dst);
}

WEAK int halide_webgpu_device_slice(void *user_context,
                                    const struct halide_buffer_t *src,
                                    int slice_dim,
                                    int slice_pos,
                                    struct halide_buffer_t *dst) {
    const int64_t offset =
        calc_device_slice_byte_offset(src, slice_dim, slice_pos);
    return webgpu_device_crop_from_offset(user_context, src, offset, dst);
}

WEAK int halide_webgpu_device_release_crop(void *user_context,
                                           struct halide_buffer_t *buf) {
    WgpuBufferHandle *handle = (WgpuBufferHandle *)buf->device;

    debug(user_context)
        << "WGPU: halide_webgpu_device_release_crop (user_context: "
        << user_context << ", buf: " << buf << ") WGPUBuffer: "
        << handle->buffer << " offset: " << handle->offset << "\n";

    WgpuContext context(user_context);
    if (context.error_code) {
        return context.error_code;
    }

    wgpuBufferRelease(handle->buffer);
    free(handle);
    buf->device = 0;

    return halide_error_code_success;
}

WEAK int halide_webgpu_wrap_native(void *user_context, struct halide_buffer_t *buf, uint64_t mem) {
    // TODO: Implement this.
    // See https://github.com/halide/Halide/issues/7250
    halide_debug_assert(user_context, false && "unimplemented");
    return halide_error_code_unimplemented;
}

WEAK int halide_webgpu_detach_native(void *user_context, halide_buffer_t *buf) {
    // TODO: Implement this.
    // See https://github.com/halide/Halide/issues/7250
    halide_debug_assert(user_context, false && "unimplemented");
    return halide_error_code_unimplemented;
}

WEAK int halide_webgpu_initialize_kernels(void *user_context, void **state_ptr, const char *src, int size) {
    debug(user_context)
        << "WGPU: halide_webgpu_initialize_kernels (user_context: " << user_context
        << ", state_ptr: " << state_ptr
        << ", program: " << (void *)src
        << ", size: " << size << ")\n";

    WgpuContext context(user_context);
    if (context.error_code) {
        error(user_context) << "WGPU: halide_webgpu_initialize_kernels failed: " << context.error_code << "\n";
        return context.error_code;
    }
    debug(user_context) << "WGPU: context created successfully\n";

    // Get the shader module from the cache, compiling it if necessary.
    WGPUShaderModule shader_module;
    if (!shader_cache.kernel_state_setup(
            user_context, state_ptr, context.device, shader_module,
            [&]() -> WGPUShaderModule {
                ErrorScope error_scope(user_context, context.instance, context.device);

                WGPUShaderSourceWGSL wgsl_desc = WGPU_SHADER_SOURCE_WGSL_INIT;
                wgsl_desc.code.data = src;
                wgsl_desc.code.length = WGPU_STRLEN;
                WGPUShaderModuleDescriptor desc = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
                desc.nextInChain = (WGPUChainedStruct *)(&wgsl_desc);
                WGPUShaderModule shader_module =
                    wgpuDeviceCreateShaderModule(context.device, &desc);

                int error_code = error_scope.wait();
                if (error_code != halide_error_code_success) {
                    return nullptr;  // from the lambda
                }

                return shader_module;
            })) {
        return halide_error_code_generic_error;
    }
    halide_abort_if_false(user_context, shader_module != nullptr);

    return halide_error_code_success;
}

WEAK void halide_webgpu_finalize_kernels(void *user_context, void *state_ptr) {
    debug(user_context)
        << "WGPU: halide_webgpu_finalize_kernels (user_context: "
        << user_context << ", state_ptr: " << state_ptr << "\n";

    WgpuContext context(user_context);
    if (context.error_code == halide_error_code_success) {
        shader_cache.release_hold(user_context, context.device, state_ptr);
    }
}

WEAK int halide_webgpu_run(void *user_context,
                           void *state_ptr,
                           const char *entry_name,
                           int groupsX, int groupsY, int groupsZ,
                           int threadsX, int threadsY, int threadsZ,
                           int workgroup_mem_bytes,
                           halide_type_t arg_types[],
                           void *args[],
                           int8_t arg_is_buffer[]) {
    debug(user_context)
        << "WGPU: halide_webgpu_run (user_context: " << user_context << ", "
        << "entry: " << entry_name << ", "
        << "groups: " << groupsX << "x" << groupsY << "x" << groupsZ << ", "
        << "threads: " << threadsX << "x" << threadsY << "x" << threadsZ << ", "
        << "workgroup_mem: " << workgroup_mem_bytes << "\n";

    WgpuContext context(user_context);
    if (context.error_code) {
        return context.error_code;
    }

    ErrorScope error_scope(user_context, context.instance, context.device);

    WGPUShaderModule shader_module = nullptr;
    bool found = shader_cache.lookup(context.device, state_ptr, shader_module);
    halide_abort_if_false(user_context, found && shader_module != nullptr);

    // Create the compute pipeline.
    WGPUConstantEntry overrides[4];
    overrides[0] = WGPU_CONSTANT_ENTRY_INIT;
    overrides[0].key.data = "wgsize_x";
    overrides[0].key.length = WGPU_STRLEN;
    overrides[0].value = (double)threadsX;
    overrides[1] = WGPU_CONSTANT_ENTRY_INIT;
    overrides[1].key.data = "wgsize_y";
    overrides[1].key.length = WGPU_STRLEN;
    overrides[1].value = (double)threadsY;
    overrides[2] = WGPU_CONSTANT_ENTRY_INIT;
    overrides[2].key.data = "wgsize_z";
    overrides[2].key.length = WGPU_STRLEN;
    overrides[2].value = (double)threadsZ;
    overrides[3] = WGPU_CONSTANT_ENTRY_INIT;
    overrides[3].key.data = "workgroup_mem_bytes";
    overrides[3].key.length = WGPU_STRLEN;
    overrides[3].value = (double)workgroup_mem_bytes;
    WGPUComputeState compute_state = WGPU_COMPUTE_STATE_INIT;
    compute_state.module = shader_module;
    compute_state.entryPoint.data = entry_name;
    compute_state.entryPoint.length = WGPU_STRLEN;
    compute_state.constantCount = 4;
    compute_state.constants = overrides;

    WGPUComputePipelineDescriptor pipeline_desc = WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
    pipeline_desc.compute = compute_state;

    // Create the compute pipeline asynchronously.
    struct PipelineResult {
        volatile WGPUCreatePipelineAsyncStatus status;
        WGPUComputePipeline pipeline;
        char message[512];
    };
    PipelineResult pipeline_result;
    // Initialize status to a non-success sentinel so that if the callback
    // never fires, we take the error path instead of reading uninitialized
    // memory. See wgpuInstanceWaitAny below.
    pipeline_result.status = WGPUCreatePipelineAsyncStatus_CallbackCancelled;
    pipeline_result.pipeline = nullptr;
    pipeline_result.message[0] = '\0';

    WGPUCreateComputePipelineAsyncCallbackInfo pipeline_callback_info =
        WGPU_CREATE_COMPUTE_PIPELINE_ASYNC_CALLBACK_INFO_INIT;
    pipeline_callback_info.mode = WGPUCallbackMode_WaitAnyOnly;
    pipeline_callback_info.callback = [](WGPUCreatePipelineAsyncStatus status,
                                         WGPUComputePipeline pipeline,
                                         WGPUStringView message,
                                         void *userdata1, void *userdata2) {
        PipelineResult *result = (PipelineResult *)userdata1;
        result->status = status;
        result->pipeline = pipeline;
        wgpu_sv_to_cstr(message, result->message, sizeof(result->message));
    };
    pipeline_callback_info.userdata1 = &pipeline_result;

    WGPUFuture pipeline_future = wgpuDeviceCreateComputePipelineAsync(
        context.device, &pipeline_desc, pipeline_callback_info);

    // Wait for the pipeline to be created.
    WGPUFutureWaitInfo wait_info = WGPU_FUTURE_WAIT_INFO_INIT;
    wait_info.future = pipeline_future;
    wgpuInstanceWaitAny(context.instance, 1, &wait_info, UINT64_MAX);

    if (pipeline_result.status != WGPUCreatePipelineAsyncStatus_Success) {
        error(user_context) << "WGPU: wgpuDeviceCreateComputePipelineAsync failed ("
                            << pipeline_result.status << "): " << pipeline_result.message << "\n";
        return halide_error_code_generic_error;
    }

    WGPUComputePipeline pipeline = pipeline_result.pipeline;

    // Set up a compute shader dispatch command.
    WGPUCommandEncoder encoder =
        wgpuDeviceCreateCommandEncoder(context.device, nullptr);
    WGPUComputePassEncoder pass =
        wgpuCommandEncoderBeginComputePass(encoder, nullptr);
    wgpuComputePassEncoderSetPipeline(pass, pipeline);

    // Process function arguments.
    uint32_t num_args = 0;
    uint32_t num_buffers = 0;
    uint32_t uniform_size = 0;
    while (args[num_args] != nullptr) {
        if (arg_is_buffer[num_args]) {
            num_buffers++;
        } else {
            uint32_t arg_size = arg_types[num_args].bytes();
            halide_debug_assert(user_context, arg_size <= 4);

            // Round up to 4 bytes.
            arg_size = round_up_to_multiple_of_4(arg_size);

            uniform_size += arg_size;
        }
        num_args++;
    }
    if (num_buffers > 0) {
        // Set up a bind group entry for each buffer argument.
        WGPUBindGroupEntry *bind_group_entries =
            (WGPUBindGroupEntry *)malloc(
                num_buffers * sizeof(WGPUBindGroupEntry));
        for (uint32_t i = 0, b = 0; i < num_args; i++) {
            if (arg_is_buffer[i]) {
                halide_buffer_t *buffer = (halide_buffer_t *)args[i];
                WgpuBufferHandle *handle = (WgpuBufferHandle *)(buffer->device);
                WGPUBindGroupEntry entry = WGPU_BIND_GROUP_ENTRY_INIT;
                entry.binding = i;
                entry.buffer = handle->buffer;
                entry.offset = handle->offset;
                entry.size = round_up_to_multiple_of_4(buffer->size_in_bytes());
                bind_group_entries[b] = entry;
                b++;
            }
        }

        // Create a bind group for the buffer arguments.
        WGPUBindGroupLayout layout =
            wgpuComputePipelineGetBindGroupLayout(pipeline, 0);
        WGPUBindGroupDescriptor bindgroup_desc = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
        bindgroup_desc.layout = layout;
        bindgroup_desc.entryCount = num_buffers;
        bindgroup_desc.entries = bind_group_entries;
        WGPUBindGroup bind_group =
            wgpuDeviceCreateBindGroup(context.device, &bindgroup_desc);
        wgpuComputePassEncoderSetBindGroup(pass, 0, bind_group, 0, nullptr);
        wgpuBindGroupRelease(bind_group);
        wgpuBindGroupLayoutRelease(layout);

        free(bind_group_entries);
    }
    if (num_args > num_buffers) {
        // Create a uniform buffer for the non-buffer arguments.
        WGPUBufferDescriptor desc = WGPU_BUFFER_DESCRIPTOR_INIT;
        desc.usage = WGPUBufferUsage_Uniform;
        desc.size = uniform_size;
        desc.mappedAtCreation = true;
        WGPUBuffer arg_buffer = wgpuDeviceCreateBuffer(context.device, &desc);

        // Write the argument values to the uniform buffer.
        uint32_t *arg_values =
            (uint32_t *)wgpuBufferGetMappedRange(arg_buffer, 0, uniform_size);
        for (uint32_t a = 0, i = 0; a < num_args; a++) {
            if (arg_is_buffer[a]) {
                continue;
            }

            halide_type_t arg_type = arg_types[a];
            halide_debug_assert(user_context, arg_type.bits > 0);
            halide_debug_assert(user_context, arg_type.bits <= 32);

            void *arg_in = args[a];
            void *arg_out = &arg_values[i++];

            // Copy the argument value, expanding it to 32-bits.
            switch (arg_type.code) {
            case halide_type_float: {
                halide_debug_assert(user_context, arg_type.bits == 32);
                *(float *)arg_out = *(float *)arg_in;
                break;
            }
            case halide_type_int: {
                switch (arg_type.bits) {
                case 1: {
                    *(int32_t *)arg_out = *((int8_t *)arg_in);
                    break;
                }
                case 8: {
                    *(int32_t *)arg_out = *((int8_t *)arg_in);
                    break;
                }
                case 16: {
                    *(int32_t *)arg_out = *((int16_t *)arg_in);
                    break;
                }
                case 32: {
                    *(int32_t *)arg_out = *((int32_t *)arg_in);
                    break;
                }
                default: {
                    halide_debug_assert(user_context, false);
                }
                }
                break;
            }
            case halide_type_uint: {
                switch (arg_type.bits) {
                case 1: {
                    *(uint32_t *)arg_out = *((uint8_t *)arg_in);
                    break;
                }
                case 8: {
                    *(uint32_t *)arg_out = *((uint8_t *)arg_in);
                    break;
                }
                case 16: {
                    *(uint32_t *)arg_out = *((uint16_t *)arg_in);
                    break;
                }
                case 32: {
                    *(uint32_t *)arg_out = *((uint32_t *)arg_in);
                    break;
                }
                default: {
                    halide_debug_assert(user_context, false);
                }
                }
                break;
            }
            default: {
                halide_debug_assert(user_context, false && "unhandled type");
            }
            }
        }
        wgpuBufferUnmap(arg_buffer);

        // Create a bind group for the uniform buffer.
        WGPUBindGroupLayout layout =
            wgpuComputePipelineGetBindGroupLayout(pipeline, 1);
        WGPUBindGroupEntry entry = WGPU_BIND_GROUP_ENTRY_INIT;
        entry.binding = 0;
        entry.buffer = arg_buffer;
        entry.offset = 0;
        entry.size = uniform_size;
        WGPUBindGroupDescriptor bindgroup_desc = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
        bindgroup_desc.layout = layout;
        bindgroup_desc.entryCount = 1;
        bindgroup_desc.entries = &entry;
        WGPUBindGroup bind_group =
            wgpuDeviceCreateBindGroup(context.device, &bindgroup_desc);
        wgpuComputePassEncoderSetBindGroup(pass, 1, bind_group, 0, nullptr);
        wgpuBindGroupRelease(bind_group);
        wgpuBindGroupLayoutRelease(layout);

        wgpuBufferRelease(arg_buffer);
    }

    wgpuComputePassEncoderDispatchWorkgroups(pass, groupsX, groupsY, groupsZ);
    wgpuComputePassEncoderEnd(pass);

    // Submit the compute command.
    WGPUCommandBuffer commands = wgpuCommandEncoderFinish(encoder, nullptr);
    wgpuQueueSubmit(context.queue, 1, &commands);

    wgpuCommandEncoderRelease(encoder);
    wgpuComputePipelineRelease(pipeline);

    return error_scope.wait();
}

WEAK const struct halide_device_interface_t *halide_webgpu_device_interface() {
    return &webgpu_device_interface;
}

namespace {
WEAK __attribute__((destructor)) void halide_webgpu_cleanup() {
    shader_cache.release_all(nullptr, wgpuShaderModuleRelease);
    halide_webgpu_device_release(nullptr);
}
}  // namespace

}  // extern "C" linkage

namespace Halide {
namespace Runtime {
namespace Internal {
namespace WebGPU {

WEAK halide_device_interface_impl_t webgpu_device_interface_impl = {
    halide_use_jit_module,
    halide_release_jit_module,
    halide_webgpu_device_malloc,
    halide_webgpu_device_free,
    halide_webgpu_device_sync,
    halide_webgpu_device_release,
    halide_webgpu_copy_to_host,
    halide_webgpu_copy_to_device,
    halide_webgpu_device_and_host_malloc,
    halide_webgpu_device_and_host_free,
    halide_webgpu_buffer_copy,
    halide_webgpu_device_crop,
    halide_webgpu_device_slice,
    halide_webgpu_device_release_crop,
    halide_webgpu_wrap_native,
    halide_webgpu_detach_native,
    nullptr,
};

WEAK halide_device_interface_t webgpu_device_interface = {
    halide_device_malloc,
    halide_device_free,
    halide_device_sync,
    halide_device_release,
    halide_copy_to_host,
    halide_copy_to_device,
    halide_device_and_host_malloc,
    halide_device_and_host_free,
    halide_buffer_copy,
    halide_device_crop,
    halide_device_slice,
    halide_device_release_crop,
    halide_device_wrap_native,
    halide_device_detach_native,
    nullptr,
    &webgpu_device_interface_impl};

}  // namespace WebGPU
}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide
