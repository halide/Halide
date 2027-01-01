#ifndef HALIDE_MODULUS_REMAINDER_H
#define HALIDE_MODULUS_REMAINDER_H

/** \file
 * Routines for statically determining what expressions are divisible by.
 */

#include <cstdint>
#include <functional>
#include <string>

#include "Util.h"

namespace Halide {

struct Expr;

namespace Internal {

template<typename T>
class Scope;

/** The result of modulus_remainder analysis. These represent strided
 * subsets of the integers. A ModulusRemainder object m represents all
 * integers x such that there exists y such that x == m.modulus * y +
 * m.remainder. Note that under this definition a set containing a
 * single integer (a constant) is represented using a modulus of
 * zero. These sets can be combined with several mathematical
 * operators in the obvious way. E.g. m1 + m2 contains (at least) all
 * integers x1 + x2 such that x1 belongs to m1 and x2 belongs to
 * m2. These combinations are conservative. If some internal math
 * would overflow, it defaults to all of the integers (modulus == 1,
 * remainder == 0). */

struct ModulusRemainder {
    ModulusRemainder() = default;

    /** Construct a ModulusRemainder, normalizing it so that the modulus is
     * non-negative, and the remainder is in [0, modulus) if the modulus is
     * non-zero. 2^63 can't be represented as an int64_t, so a modulus of
     * INT64_MIN is weakened to 2^62. */
    HALIDE_ALWAYS_INLINE ModulusRemainder(int64_t m, int64_t r)
        : modulus(m), remainder(r) {
        if (modulus < 0) {
            modulus = (modulus == INT64_MIN) ? ((int64_t)1 << 62) : -modulus;
        }
        if (modulus == 1) {
            remainder = 0;
        } else if (modulus > 1 &&
                   static_cast<uint64_t>(remainder) >= static_cast<uint64_t>(modulus)) {
            if ((static_cast<uint64_t>(modulus) & static_cast<uint64_t>(modulus - 1)) == 0) {
                remainder &= (modulus - 1);
            } else {
                remainder %= modulus;
                if (remainder < 0) {
                    remainder += modulus;
                }
            }
        }
    }

    int64_t modulus = 1, remainder = 0;

    // Take a conservatively-large union of two sets. Contains all
    // elements from both sets, and maybe some more stuff.
    static ModulusRemainder unify_slow(const ModulusRemainder &a, const ModulusRemainder &b);
    HALIDE_ALWAYS_INLINE static ModulusRemainder unify(const ModulusRemainder &a, const ModulusRemainder &b) {
        if (a.modulus == 1 || b.modulus == 1) {
            return ModulusRemainder{};
        }
        if (a == b) {
            return a;
        }
        return unify_slow(a, b);
    }

    // Take a conservatively-large intersection. Everything in the
    // result is in at least one of the two sets, but not always both.
    HALIDE_ALWAYS_INLINE static ModulusRemainder intersect(const ModulusRemainder &a, const ModulusRemainder &b) {
        if (a.modulus == 0) {
            return a;
        }
        if (b.modulus == 0) {
            return b;
        }
        if (a.modulus > b.modulus) {
            return a;
        }
        return b;
    }

    HALIDE_ALWAYS_INLINE bool operator==(const ModulusRemainder &other) const {
        return (modulus == other.modulus) && (remainder == other.remainder);
    }
};

/** The greatest common divisor of two integers. Returns a positive result,
 * unless both args are INT64_MIN. */
int64_t gcd_slow(uint64_t ua, uint64_t ub);
HALIDE_ALWAYS_INLINE int64_t gcd(int64_t a, int64_t b) {
    uint64_t ua = a < 0 ? (0ULL - static_cast<uint64_t>(a)) : static_cast<uint64_t>(a);
    uint64_t ub = b < 0 ? (0ULL - static_cast<uint64_t>(b)) : static_cast<uint64_t>(b);
    if (ua == 1 || ub == 1) {
        return 1;
    }
    if (ua == 0) {
        return static_cast<int64_t>(ub);
    }
    if (ub == 0 || ua == ub) {
        return static_cast<int64_t>(ua);
    }
    if ((ua & (ua - 1)) == 0 && (ub & (ub - 1)) == 0) {
        return static_cast<int64_t>(ua < ub ? ua : ub);
    }
    return gcd_slow(ua, ub);
}

/** The least common multiple of two integers */
int64_t lcm(int64_t, int64_t);

ModulusRemainder add_modulus_remainder_slow(const ModulusRemainder &a, const ModulusRemainder &b);
ModulusRemainder sub_modulus_remainder_slow(const ModulusRemainder &a, const ModulusRemainder &b);
ModulusRemainder mul_modulus_remainder_slow(const ModulusRemainder &a, const ModulusRemainder &b);

HALIDE_ALWAYS_INLINE ModulusRemainder operator+(const ModulusRemainder &a, const ModulusRemainder &b) {
    if (a.modulus == 1 || b.modulus == 1) {
        return ModulusRemainder{};
    }
    if (a.modulus == b.modulus) {
        int64_t r = 0;
        if (!add_with_overflow(64, a.remainder, b.remainder, &r)) {
            return ModulusRemainder{};
        }
        if (a.modulus > 0 && r >= a.modulus) {
            r -= a.modulus;
        }
        ModulusRemainder res;
        res.modulus = a.modulus;
        res.remainder = r;
        return res;
    }
    return add_modulus_remainder_slow(a, b);
}

HALIDE_ALWAYS_INLINE ModulusRemainder operator-(const ModulusRemainder &a, const ModulusRemainder &b) {
    if (a.modulus == 1 || b.modulus == 1) {
        return ModulusRemainder{};
    }
    if (a.modulus == b.modulus) {
        if (a.modulus == 0) {
            int64_t r = 0;
            if (!sub_with_overflow(64, a.remainder, b.remainder, &r)) {
                return ModulusRemainder{};
            }
            ModulusRemainder res;
            res.modulus = 0;
            res.remainder = r;
            return res;
        }
        int64_t r = a.remainder - b.remainder;
        if (r < 0) {
            r += a.modulus;
        }
        ModulusRemainder res;
        res.modulus = a.modulus;
        res.remainder = r;
        return res;
    }
    return sub_modulus_remainder_slow(a, b);
}

HALIDE_ALWAYS_INLINE ModulusRemainder operator*(const ModulusRemainder &a, const ModulusRemainder &b) {
    if (a.modulus == 1 && b.modulus == 1) {
        return ModulusRemainder{};
    }
    return mul_modulus_remainder_slow(a, b);
}

ModulusRemainder operator/(const ModulusRemainder &a, const ModulusRemainder &b);
ModulusRemainder operator%(const ModulusRemainder &a, const ModulusRemainder &b);

HALIDE_ALWAYS_INLINE ModulusRemainder operator+(const ModulusRemainder &a, int64_t b) {
    return a + ModulusRemainder(0, b);
}
HALIDE_ALWAYS_INLINE ModulusRemainder operator-(const ModulusRemainder &a, int64_t b) {
    return a - ModulusRemainder(0, b);
}
HALIDE_ALWAYS_INLINE ModulusRemainder operator*(const ModulusRemainder &a, int64_t b) {
    return a * ModulusRemainder(0, b);
}
ModulusRemainder operator/(const ModulusRemainder &a, int64_t b);
ModulusRemainder operator%(const ModulusRemainder &a, int64_t b);

/** For things like alignment analysis, often it's helpful to know
 * if an integer expression is some multiple of a constant plus
 * some other constant. For example, it is straight-forward to
 * deduce that ((10*x + 2)*(6*y - 3) - 1) is congruent to five
 * modulo six.
 *
 * We get the most information when the modulus is large. E.g. if
 * something is congruent to 208 modulo 384, then we also know it's
 * congruent to 0 mod 8, and we can possibly use it as an index for an
 * aligned load. If all else fails, we can just say that an integer is
 * congruent to zero modulo one.
 */
ModulusRemainder modulus_remainder(const Expr &e);

/** If we have alignment information about external variables, we can
 * let the analysis know about that using this version of
 * modulus_remainder: */
ModulusRemainder modulus_remainder(const Expr &e, const Scope<ModulusRemainder> &scope);

/** A callback giving the alignment of a free variable by name, e.g. from
 * facts a mutator already tracks. It should return ModulusRemainder{} for
 * variables it knows nothing about. */
using AlignmentLookup = std::function<ModulusRemainder(const std::string &)>;

/** As above, but asks a callback about free variables, so the caller doesn't
 * need to mirror the facts it has into a Scope. */
ModulusRemainder modulus_remainder(const Expr &e, const AlignmentLookup &alignment_of);

/** Reduce an expression modulo some integer. Returns true and assigns
 * to remainder if an answer could be found. */
///@{
HALIDE_MUST_USE_RESULT bool reduce_expr_modulo(const Expr &e, int64_t modulus, int64_t *remainder);
HALIDE_MUST_USE_RESULT bool reduce_expr_modulo(const Expr &e, int64_t modulus, int64_t *remainder, const Scope<ModulusRemainder> &scope);
HALIDE_MUST_USE_RESULT bool reduce_expr_modulo(const Expr &e, int64_t modulus, int64_t *remainder, const AlignmentLookup &alignment_of);
///@}

}  // namespace Internal
}  // namespace Halide

#endif
