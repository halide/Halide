#ifndef HALIDE_CONSTANT_INTERVAL_H
#define HALIDE_CONSTANT_INTERVAL_H

#include <algorithm>
#include <stdint.h>

#include "Error.h"
#include "Util.h"

/** \file
 * Defines the ConstantInterval class, and operators on it.
 */

namespace Halide {

struct Type;

namespace Internal {

struct Interval;

/** A class to represent ranges of integers. Can be unbounded above or below,
 * but they cannot be empty. */
struct ConstantInterval {
    /** The lower and upper bound of the interval. They are included
     * in the interval. */
    int64_t min = 0, max = 0;
    bool min_defined = false, max_defined = false;

    /* A default-constructed Interval is everything */
    ConstantInterval() = default;

    /** Construct an interval from a lower and upper bound. */
    HALIDE_ALWAYS_INLINE ConstantInterval(int64_t min, int64_t max)
        : min(min), max(max), min_defined(true), max_defined(true) {
        internal_assert(min <= max);
    }

    /** The interval representing everything. */
    HALIDE_ALWAYS_INLINE static ConstantInterval everything() {
        return ConstantInterval();
    }

    /** Construct an interval representing a single point. */
    HALIDE_ALWAYS_INLINE static ConstantInterval single_point(int64_t x) {
        ConstantInterval r;
        r.min = x;
        r.max = x;
        r.min_defined = true;
        r.max_defined = true;
        return r;
    }

    /** Construct intervals bounded above or below. */
    HALIDE_ALWAYS_INLINE static ConstantInterval bounded_below(int64_t min) {
        ConstantInterval result;
        result.min = min;
        result.min_defined = true;
        return result;
    }
    HALIDE_ALWAYS_INLINE static ConstantInterval bounded_above(int64_t max) {
        ConstantInterval result;
        result.max = max;
        result.max_defined = true;
        return result;
    }

    /** Is the interval the entire range */
    HALIDE_ALWAYS_INLINE bool is_everything() const {
        return !min_defined && !max_defined;
    }

    /** Is the interval just a single value (min == max) */
    HALIDE_ALWAYS_INLINE bool is_single_point() const {
        return min_defined && max_defined && min == max;
    }

    /** Is the interval a particular single value */
    HALIDE_ALWAYS_INLINE bool is_single_point(int64_t x) const {
        return min_defined && max_defined && min == x && max == x;
    }

    /** Does the interval have a finite upper and lower bound */
    HALIDE_ALWAYS_INLINE bool is_bounded() const {
        return max_defined && min_defined;
    }

    /** Expand the interval to include another Interval */
    HALIDE_ALWAYS_INLINE void include(const ConstantInterval &i) {
        if (max_defined && i.max_defined) {
            max = std::max(max, i.max);
        } else {
            max_defined = false;
        }
        if (min_defined && i.min_defined) {
            min = std::min(min, i.min);
        } else {
            min_defined = false;
        }
    }

    /** Expand the interval to include a point */
    HALIDE_ALWAYS_INLINE void include(int64_t x) {
        if (max_defined) {
            max = std::max(max, x);
        }
        if (min_defined) {
            min = std::min(min, x);
        }
    }

    /** Test if the interval contains a particular value */
    HALIDE_ALWAYS_INLINE bool contains(int64_t x) const {
        const bool too_small = min_defined && x < min;
        const bool too_large = max_defined && x > max;
        return !(too_small || too_large);
    }

    /** Test if the interval contains a particular value */
    HALIDE_ALWAYS_INLINE bool contains(int32_t x) const {
        return contains((int64_t)x);
    }

    /** Test if the interval contains a particular unsigned value */
    bool contains(uint64_t x) const;

    /** Test if this interval contains every value of another interval. An
     * unbounded side of the other interval is contained only if this interval is
     * also unbounded on that side. */
    HALIDE_ALWAYS_INLINE bool contains(const ConstantInterval &other) const {
        const bool too_small = min_defined && (!other.min_defined || other.min < min);
        const bool too_large = max_defined && (!other.max_defined || other.max > max);
        return !(too_small || too_large);
    }

    /** Construct the smallest interval containing two intervals. */
    HALIDE_ALWAYS_INLINE static ConstantInterval make_union(const ConstantInterval &a, const ConstantInterval &b) {
        ConstantInterval result = a;
        result.include(b);
        return result;
    }

    /** Construct the largest interval contained within two intervals. Throws an
     * error if the interval is empty. */
    static ConstantInterval make_intersection(const ConstantInterval &a, const ConstantInterval &b);

    /** Narrow this interval to its intersection with another, unless that
     * would be empty, in which case leave it unchanged and return false. Two
     * sound bounds on the same value can only be disjoint in unreachable code,
     * where keeping either one is still sound. */
    bool intersect_if_nonempty(const ConstantInterval &other);

    /** Equivalent to same_as. Exists so that the autoscheduler can
     * compare two map<string, Interval> for equality in order to
     * cache computations. */
    HALIDE_ALWAYS_INLINE bool operator==(const ConstantInterval &other) const {
        if (min_defined != other.min_defined || max_defined != other.max_defined) {
            return false;
        }
        return (!min_defined || min == other.min) && (!max_defined || max == other.max);
    }

    /** In-place versions of the arithmetic operators below. */
    // @{
    void operator+=(const ConstantInterval &other);
    void operator+=(int64_t);
    void operator-=(const ConstantInterval &other);
    void operator-=(int64_t);
    void operator*=(const ConstantInterval &other);
    void operator*=(int64_t);
    void operator/=(const ConstantInterval &other);
    void operator/=(int64_t);
    void operator%=(const ConstantInterval &other);
    void operator%=(int64_t);
    // @}

    /** Negate an interval. */
    ConstantInterval operator-() const;

    /** Track what happens if a constant integer interval is forced to fit into
     * a concrete integer type. */
    void cast_to(const Type &t);

    /** Get constant integer bounds on a type. */
    static ConstantInterval bounds_of_type(Type);
};

/** Convert a symbolic Interval to a ConstantInterval, keeping only endpoints that
 * are already constant integers. A symbolic or infinite bound becomes unbounded.
 * This does no bounds analysis of its own; any tightening must have already been
 * done to the Interval upstream. */
ConstantInterval covering_constant_interval(const Interval &in);

/** Arithmetic operators on ConstantIntervals. The resulting interval contains
 * all possible values of the operator applied to any two elements of the
 * argument intervals. Note that these operator on unbounded integers. If you
 * are applying this to concrete small integer types, you will need to manually
 * cast the constant interval back to the desired type to model the effect of
 * overflow. */
// @{
HALIDE_ALWAYS_INLINE ConstantInterval operator+(const ConstantInterval &a, const ConstantInterval &b) {
    ConstantInterval result;
    result.min_defined = a.min_defined &&
                         b.min_defined &&
                         add_with_overflow(64, a.min, b.min, &result.min);
    result.max_defined = a.max_defined &&
                         b.max_defined &&
                         add_with_overflow(64, a.max, b.max, &result.max);
    return result;
}
HALIDE_ALWAYS_INLINE ConstantInterval operator+(const ConstantInterval &a, int64_t b) {
    return a + ConstantInterval::single_point(b);
}
HALIDE_ALWAYS_INLINE ConstantInterval operator-(const ConstantInterval &a, const ConstantInterval &b) {
    ConstantInterval result;
    result.min_defined = a.min_defined &&
                         b.max_defined &&
                         sub_with_overflow(64, a.min, b.max, &result.min);
    result.max_defined = a.max_defined &&
                         b.min_defined &&
                         sub_with_overflow(64, a.max, b.min, &result.max);
    return result;
}
HALIDE_ALWAYS_INLINE ConstantInterval operator-(const ConstantInterval &a, int64_t b) {
    return a - ConstantInterval::single_point(b);
}
ConstantInterval operator/(const ConstantInterval &a, const ConstantInterval &b);
ConstantInterval operator/(const ConstantInterval &a, int64_t b);
ConstantInterval operator*(const ConstantInterval &a, const ConstantInterval &b);
ConstantInterval operator*(const ConstantInterval &a, int64_t b);
ConstantInterval operator%(const ConstantInterval &a, const ConstantInterval &b);
ConstantInterval operator%(const ConstantInterval &a, int64_t b);
HALIDE_ALWAYS_INLINE ConstantInterval min(const ConstantInterval &a, const ConstantInterval &b) {
    ConstantInterval result;
    result.max_defined = a.max_defined || b.max_defined;
    result.min_defined = a.min_defined && b.min_defined;
    if (a.max_defined && b.max_defined) {
        result.max = std::min(a.max, b.max);
    } else if (a.max_defined) {
        result.max = a.max;
    } else if (b.max_defined) {
        result.max = b.max;
    }
    if (a.min_defined && b.min_defined) {
        result.min = std::min(a.min, b.min);
    }
    return result;
}
ConstantInterval min(const ConstantInterval &a, int64_t b);
HALIDE_ALWAYS_INLINE ConstantInterval max(const ConstantInterval &a, const ConstantInterval &b) {
    ConstantInterval result;
    result.min_defined = a.min_defined || b.min_defined;
    result.max_defined = a.max_defined && b.max_defined;
    if (a.min_defined && b.min_defined) {
        result.min = std::max(a.min, b.min);
    } else if (a.min_defined) {
        result.min = a.min;
    } else if (b.min_defined) {
        result.min = b.min;
    }
    if (a.max_defined && b.max_defined) {
        result.max = std::max(a.max, b.max);
    }
    return result;
}
ConstantInterval max(const ConstantInterval &a, int64_t b);
ConstantInterval abs(const ConstantInterval &a);
ConstantInterval operator<<(const ConstantInterval &a, const ConstantInterval &b);
ConstantInterval operator<<(const ConstantInterval &a, int64_t b);
ConstantInterval operator<<(int64_t a, const ConstantInterval &b);
ConstantInterval operator>>(const ConstantInterval &a, const ConstantInterval &b);
ConstantInterval operator>>(const ConstantInterval &a, int64_t b);
ConstantInterval operator>>(int64_t a, const ConstantInterval &b);
// @}

/** Comparison operators on ConstantIntervals. Returns whether the comparison is
 * true for all values of the two intervals. */
// @{
HALIDE_ALWAYS_INLINE bool operator<=(const ConstantInterval &a, const ConstantInterval &b) {
    return a.max_defined && b.min_defined && a.max <= b.min;
}
HALIDE_ALWAYS_INLINE bool operator<=(const ConstantInterval &a, int64_t b) {
    return a.max_defined && a.max <= b;
}
HALIDE_ALWAYS_INLINE bool operator<=(int64_t a, const ConstantInterval &b) {
    return b.min_defined && a <= b.min;
}
HALIDE_ALWAYS_INLINE bool operator<(const ConstantInterval &a, const ConstantInterval &b) {
    return a.max_defined && b.min_defined && a.max < b.min;
}
HALIDE_ALWAYS_INLINE bool operator<(const ConstantInterval &a, int64_t b) {
    return a.max_defined && a.max < b;
}
HALIDE_ALWAYS_INLINE bool operator<(int64_t a, const ConstantInterval &b) {
    return b.min_defined && a < b.min;
}

inline bool operator>=(const ConstantInterval &a, const ConstantInterval &b) {
    return b <= a;
}
inline bool operator>(const ConstantInterval &a, const ConstantInterval &b) {
    return b < a;
}
inline bool operator>=(const ConstantInterval &a, int64_t b) {
    return b <= a;
}
inline bool operator>(const ConstantInterval &a, int64_t b) {
    return b < a;
}
inline bool operator>=(int64_t a, const ConstantInterval &b) {
    return b <= a;
}
inline bool operator>(int64_t a, const ConstantInterval &b) {
    return b < a;
}

// @}
}  // namespace Internal

/** Cast operators for ConstantIntervals. These ones have to live out in
 * Halide::, to avoid C++ name lookup confusion with the Halide::cast variants
 * that take Exprs. */
// @{
Internal::ConstantInterval cast(Type t, const Internal::ConstantInterval &a);
Internal::ConstantInterval saturating_cast(Type t, const Internal::ConstantInterval &a);
// @}

}  // namespace Halide

#endif
