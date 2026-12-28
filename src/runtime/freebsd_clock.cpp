// FreeBSD (64-bit and non-i386 32-bit architectures): CLOCK_MONOTONIC is 4 and
// time_t is 64-bit.
#define HALIDE_CLOCK_MONOTONIC 4
#define HALIDE_TIMESPEC_TIME64 1
#include "posix_clock_common.h"
