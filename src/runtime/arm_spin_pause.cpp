#include "runtime_internal.h"

// The runtime is compiled for a generic target, so the instruction is only
// assembled once this module is linked into an ARM one.
extern "C" WEAK void halide_spin_pause() {
#ifdef BITS_64
    __asm__ __volatile__("isb");
#else
    __asm__ __volatile__("yield");
#endif
}
