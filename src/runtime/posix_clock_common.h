// Shared monotonic clock implementation for POSIX-like platforms with libc
// clock_gettime(CLOCK_MONOTONIC, ...).
//
// Including files must define:
//   HALIDE_CLOCK_MONOTONIC  - OS-specific CLOCK_MONOTONIC value
//   HALIDE_TIMESPEC_TIME64  - 1 if struct timespec uses 64-bit tv_sec even on
//                             32-bit targets (e.g. WebAssembly/Emscripten and
//                             non-i386 32-bit FreeBSD), 0 if tv_sec and tv_nsec
//                             both have the width of long (Linux glibc
//                             clock_gettime, Android Bionic, FreeBSD i386).

#include "HalideRuntime.h"
#include "runtime_internal.h"

namespace Halide {
namespace Runtime {
namespace Internal {

#if HALIDE_TIMESPEC_TIME64
struct alignas(8) halide_timespec {
    int64_t tv_sec;
#ifdef BITS_64
    int64_t tv_nsec;
#else
    int32_t tv_nsec;
    int32_t _pad;
#endif
};
static_assert(sizeof(halide_timespec) == 16 && alignof(halide_timespec) == 8,
              "Unexpected 64-bit time_t timespec layout");
#else
struct halide_timespec {
    long tv_sec;
    long tv_nsec;
};
#endif

}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

extern "C" {

extern int clock_gettime(int32_t clk_id, Halide::Runtime::Internal::halide_timespec *tp);
extern int usleep(int);

WEAK int halide_start_clock(void *user_context) {
    return 0;
}

WEAK int64_t halide_current_time_ns(void *user_context) {
    Halide::Runtime::Internal::halide_timespec now;
    clock_gettime(HALIDE_CLOCK_MONOTONIC, &now);
    return int64_t(now.tv_sec) * 1000000000LL + int64_t(now.tv_nsec);
}

WEAK void halide_sleep_us(void *user_context, int us) {
    usleep(us);
}

}  // extern "C"
