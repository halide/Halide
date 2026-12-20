#include "HalideRuntime.h"
#include "runtime_atomics.h"
#include "runtime_internal.h"

struct mach_timebase_info {
    uint32_t numer;  // codespell:ignore numer
    uint32_t denom;
};

typedef struct mach_timebase_info *mach_timebase_info_t;
typedef struct mach_timebase_info mach_timebase_info_data_t;

typedef int kern_return_t;

namespace Halide {
namespace Runtime {
namespace Internal {
// Lazily initialized mach_timebase_info fields. Both are constant for the
// lifetime of the process; denom is published with release/acquire ordering
// after the numerator so halide_current_time_ns() is lock-free and race-free
// on both 32-bit and 64-bit Darwin targets without requiring
// halide_start_clock().
WEAK uint32_t halide_timebase_numer = 0;  // codespell:ignore numer
WEAK uint32_t halide_timebase_denom = 0;
}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

extern "C" {

extern uint64_t mach_absolute_time(void);
extern kern_return_t mach_timebase_info(mach_timebase_info_t info);

namespace {
ALWAYS_INLINE void get_timebase(uint32_t &numer, uint32_t &denom) {  // codespell:ignore numer
    using namespace Halide::Runtime::Internal;
    Synchronization::atomic_load_acquire(&halide_timebase_denom, &denom);
    if (denom == 0) {
        mach_timebase_info_data_t info;
        mach_timebase_info(&info);
        Synchronization::atomic_store_relaxed(&halide_timebase_numer, &info.numer);  // codespell:ignore numer
        Synchronization::atomic_store_release(&halide_timebase_denom, &info.denom);
        numer = info.numer;  // codespell:ignore numer
        denom = info.denom;
        return;
    }
    Synchronization::atomic_load_relaxed(&halide_timebase_numer, &numer);  // codespell:ignore numer
}
}  // namespace

WEAK int halide_start_clock(void *user_context) {
    uint32_t numer, denom;       // codespell:ignore numer
    get_timebase(numer, denom);  // codespell:ignore numer
    return 0;
}

WEAK int64_t halide_current_time_ns(void *user_context) {
    uint32_t numer, denom;       // codespell:ignore numer
    get_timebase(numer, denom);  // codespell:ignore numer
    uint64_t now = mach_absolute_time();
    if (numer == denom) {  // codespell:ignore numer
        return (int64_t)now;
    }
    return (int64_t)((now / denom) * numer + ((now % denom) * numer) / denom);  // codespell:ignore numer
}

extern int usleep(int);
WEAK void halide_sleep_us(void *user_context, int us) {
    usleep(us);
}
}
