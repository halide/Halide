// WebAssembly (Emscripten / WASI libc): CLOCK_MONOTONIC is 1 and time_t is
// 64-bit on both wasm32 and wasm64.
#define HALIDE_CLOCK_MONOTONIC 1
#define HALIDE_TIMESPEC_TIME64 1
#include "posix_clock_common.h"
