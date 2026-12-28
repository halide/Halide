#include "HalideRuntime.h"

extern "C" {

typedef int32_t zx_status_t;
typedef int64_t zx_time_t;
typedef int64_t zx_duration_t;

zx_time_t zx_clock_get_monotonic();

zx_time_t zx_deadline_after(zx_duration_t nanoseconds);
zx_status_t zx_nanosleep(zx_time_t deadline);

WEAK int halide_start_clock(void *user_context) {
    return 0;
}

WEAK int64_t halide_current_time_ns(void *user_context) {
    return zx_clock_get_monotonic();
}

WEAK void halide_sleep_us(void *user_context, int us) {
    zx_nanosleep(zx_deadline_after(us));
}
}
