#include "runtime_internal.h"

extern "C" WEAK void halide_spin_pause() {
    __asm__ __volatile__("pause");
}
