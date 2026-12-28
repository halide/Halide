#include "HalideRuntime.h"
#include "runtime_atomics.h"
#include "runtime_internal.h"

namespace Halide {
namespace Runtime {
namespace Internal {
// Lazily initialized QueryPerformanceFrequency(), stored as two 32-bit halves
// plus a release/acquire flag so initialization is atomic and race-free on
// both 32-bit and 64-bit Windows without 64-bit atomic libcalls.
WEAK uint32_t halide_clock_freq_lo = 0;
WEAK uint32_t halide_clock_freq_hi = 0;
WEAK uint32_t halide_clock_freq_inited = 0;
}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

extern "C" {

#ifdef BITS_64
extern bool QueryPerformanceCounter(int64_t *);
extern bool QueryPerformanceFrequency(int64_t *);
extern void Sleep(int);
#else
extern __stdcall bool QueryPerformanceCounter(int64_t *);
extern __stdcall bool QueryPerformanceFrequency(int64_t *);
extern __stdcall void Sleep(int);
#endif

namespace {
ALWAYS_INLINE int64_t get_clock_frequency() {
    using namespace Halide::Runtime::Internal;
    uint32_t inited;
    Synchronization::atomic_load_acquire(&halide_clock_freq_inited, &inited);
    if (!inited) {
        int64_t freq = 1;
        QueryPerformanceFrequency(&freq);
        uint32_t lo = (uint32_t)(uint64_t)freq;
        uint32_t hi = (uint32_t)((uint64_t)freq >> 32);
        uint32_t done = 1;
        Synchronization::atomic_store_relaxed(&halide_clock_freq_lo, &lo);
        Synchronization::atomic_store_relaxed(&halide_clock_freq_hi, &hi);
        Synchronization::atomic_store_release(&halide_clock_freq_inited, &done);
        return freq;
    }
    uint32_t lo, hi;
    Synchronization::atomic_load_relaxed(&halide_clock_freq_lo, &lo);
    Synchronization::atomic_load_relaxed(&halide_clock_freq_hi, &hi);
    return (int64_t)((uint64_t)lo | ((uint64_t)hi << 32));
}
}  // namespace

WEAK int halide_start_clock(void *user_context) {
    (void)get_clock_frequency();
    return 0;
}

WEAK int64_t halide_current_time_ns(void *user_context) {
    int64_t freq = get_clock_frequency();
    int64_t clock;
    QueryPerformanceCounter(&clock);
    if (freq == 10000000LL) {
        return clock * 100LL;
    }
    return (clock / freq) * 1000000000LL +
           (int64_t)(((double)(clock % freq) * 1000000000.0) / (double)freq);
}

WEAK void halide_sleep_us(void *user_context, int us) {
    // Unfortunately you can't sleep on windows in microsecond amounts. The
    // below call results in calling Sleep(0) for times less than 1 ms, which is
    // documented to yield the rest of the time slice. If there is no other
    // thread waiting to run, it may get rescheduled immediately.
    Sleep(us / 1000);
}
}
