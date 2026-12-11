#ifndef HALIDE_PROFILE_GUIDED_UTIL_SATURATING_MATH_H
#define HALIDE_PROFILE_GUIDED_UTIL_SATURATING_MATH_H

// Overflow-safe integer helpers for byte/point/trip-count estimates. The `_half_max` variants
// saturate at max() / 2 so that adding two saturated results still cannot overflow.

#include <algorithm>
#include <cstdint>
#include <limits>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Clamps `v` into `[lo, hi]`.
inline int clamp_int(int v, int lo, int hi) {
    return (std::max)(lo, (std::min)(hi, v));
}

// Smallest power of two >= `v` (clamped to `[1, 2^30]`).
inline int next_power_of_two_int(int64_t v) {
    if (v <= 1) {
        return 1;
    }
    int64_t p = 1;
    while (p < v && p < (1LL << 30)) {
        p <<= 1;
    }
    return static_cast<int>(p);
}

// `a * b`, saturating at UINT64_MAX.
inline uint64_t saturating_mul_u64(uint64_t a, uint64_t b) {
    if (a == 0 || b == 0) {
        return 0;
    }
    constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();
    return (a > kMax / b) ? kMax : (a * b);
}

// `a * b`, saturating at UINT64_MAX / 2.
inline uint64_t saturating_mul_u64_half_max(uint64_t a, uint64_t b) {
    if (a == 0 || b == 0) {
        return 0;
    }
    constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max() / 2;
    return (a > kMax / b) ? kMax : (a * b);
}

// `a + b`, saturating at UINT64_MAX.
inline uint64_t saturating_add_u64(uint64_t a, uint64_t b) {
    constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();
    return (a > kMax - b) ? kMax : (a + b);
}

// `a * b` for positive extents (0 if either is <= 0), saturating at INT64_MAX.
inline int64_t saturating_mul_i64(int64_t a, int64_t b) {
    if (a <= 0 || b <= 0) {
        return 0;
    }
    constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
    return (a > kMax / b) ? kMax : (a * b);
}

// `a * b` for positive extents (0 if either is <= 0), saturating at INT64_MAX / 2.
inline int64_t saturating_mul_i64_half_max(int64_t a, int64_t b) {
    if (a <= 0 || b <= 0) {
        return 0;
    }
    constexpr int64_t kMax = std::numeric_limits<int64_t>::max() / 2;
    return (a > kMax / b) ? kMax : (a * b);
}

// `ceil(num / den)`; returns `num` when `den <= 1`.
inline uint64_t ceil_div_u64(uint64_t num, uint64_t den) {
    if (den <= 1) {
        return num;
    }
    return num / den + (num % den != 0 ? 1 : 0);
}

// Rounds `val` up to a multiple of `modulus` (saturating at UINT64_MAX); returns `val` when
// `modulus <= 1`.
inline uint64_t align_up_u64(uint64_t val, uint64_t modulus) {
    if (modulus <= 1) {
        return val;
    }
    return saturating_mul_u64(ceil_div_u64(val, modulus), modulus);
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_UTIL_SATURATING_MATH_H
