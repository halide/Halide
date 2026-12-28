// Linux (glibc >= 2.17) and Android (Bionic): libc clock_gettime uses the vDSO,
// CLOCK_MONOTONIC is 1, and unredirected clock_gettime takes {long, long}.
#define HALIDE_CLOCK_MONOTONIC 1
#define HALIDE_TIMESPEC_TIME64 0
#include "posix_clock_common.h"
