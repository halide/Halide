#include "Halide.h"
#include "fuzz_helpers.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <limits>
#include <vector>

// Property fuzzer for ConstantInterval arithmetic, ordering, set operations,
// and casts across bounded, single-point, half-bounded, and unbounded
// intervals with extreme int64_t boundary values.

namespace {

using namespace Halide;
using namespace Halide::Internal;

constexpr int64_t kI64Min = std::numeric_limits<int64_t>::min();
constexpr int64_t kI64Max = std::numeric_limits<int64_t>::max();

int64_t random_interesting_i64(FuzzingContext &fuzz) {
    static constexpr int64_t interesting[] = {
        kI64Min,
        kI64Min + 1,
        kI64Min / 2,
        -(int64_t{1} << 32),
        -(int64_t{1} << 31),
        -(int64_t{1} << 31) - 1,
        -64,
        -63,
        -32,
        -8,
        -2,
        -1,
        0,
        1,
        2,
        3,
        7,
        8,
        31,
        32,
        62,
        63,
        64,
        127,
        128,
        255,
        256,
        (int64_t{1} << 31) - 1,
        (int64_t{1} << 31),
        (int64_t{1} << 32),
        kI64Max / 2,
        kI64Max - 1,
        kI64Max,
    };

    switch (fuzz.ConsumeIntegralInRange<int>(0, 3)) {
    case 0:
    case 1:
        return fuzz.PickValueInArray(interesting);
    case 2:
        return fuzz.ConsumeIntegralInRange<int64_t>(-128, 128);
    default:
        return fuzz.ConsumeIntegral<int64_t>();
    }
}

ConstantInterval random_interval(FuzzingContext &fuzz) {
    switch (fuzz.ConsumeIntegralInRange<int>(0, 5)) {
    case 0:
        return ConstantInterval::everything();
    case 1:
        return ConstantInterval::single_point(random_interesting_i64(fuzz));
    case 2:
        return ConstantInterval::bounded_below(random_interesting_i64(fuzz));
    case 3:
        return ConstantInterval::bounded_above(random_interesting_i64(fuzz));
    default: {
        int64_t a = random_interesting_i64(fuzz);
        int64_t b = random_interesting_i64(fuzz);
        if (a > b) {
            std::swap(a, b);
        }
        return ConstantInterval(a, b);
    }
    }
}

// Collect concrete int64_t witness values guaranteed to lie inside `iv`.
std::vector<int64_t> sample_points(FuzzingContext &fuzz, const ConstantInterval &iv) {
    std::vector<int64_t> pts;
    const int64_t lo = iv.min_defined ? iv.min : kI64Min;
    const int64_t hi = iv.max_defined ? iv.max : kI64Max;

    auto maybe_add = [&](int64_t v) {
        if (iv.contains(v)) {
            pts.push_back(v);
        }
    };

    maybe_add(lo);
    maybe_add(hi);
    if (lo < kI64Max) {
        maybe_add(lo + 1);
    }
    if (hi > kI64Min) {
        maybe_add(hi - 1);
    }
    // Midpoint without signed overflow:
    const uint64_t span = static_cast<uint64_t>(hi) - static_cast<uint64_t>(lo);
    maybe_add(static_cast<int64_t>(static_cast<uint64_t>(lo) + span / 2));

    for (int64_t special : {int64_t{-2}, int64_t{-1}, int64_t{0}, int64_t{1}, int64_t{2}, int64_t{63}, int64_t{-63}}) {
        maybe_add(special);
    }
    for (int i = 0; i < 4; i++) {
        uint64_t offset = (span == std::numeric_limits<uint64_t>::max()) ?
                              fuzz.ConsumeIntegral<uint64_t>() :
                              fuzz.ConsumeIntegral<uint64_t>() % (span + 1);
        maybe_add(static_cast<int64_t>(static_cast<uint64_t>(lo) + offset));
    }
    return pts;
}

bool check_invariant(const char *op, const ConstantInterval &r) {
    if (r.is_bounded() && r.min > r.max) {
        std::cerr << op << " violated min <= max invariant: " << r << "\n";
        return false;
    }
    return true;
}

// Check containment of an exact mathematical value (which may exceed int64_t).
struct ExactResult {
    bool fits_i64 = true;
    int64_t val = 0;
    bool overflow_pos = false;  // value > INT64_MAX
    bool overflow_neg = false;  // value < INT64_MIN
};

bool interval_contains_exact(const ConstantInterval &iv, const ExactResult &r) {
    if (r.overflow_pos) {
        return !iv.max_defined;
    }
    if (r.overflow_neg) {
        return !iv.min_defined;
    }
    return iv.contains(r.val);
}

ExactResult exact_add(int64_t a, int64_t b) {
    ExactResult r;
    if (add_with_overflow(64, a, b, &r.val)) {
        return r;
    }
    r.fits_i64 = false;
    r.overflow_pos = (a > 0);
    r.overflow_neg = (a < 0);
    return r;
}

ExactResult exact_sub(int64_t a, int64_t b) {
    ExactResult r;
    if (sub_with_overflow(64, a, b, &r.val)) {
        return r;
    }
    r.fits_i64 = false;
    r.overflow_pos = (a >= 0 && b < 0);
    r.overflow_neg = (a < 0 && b > 0);
    return r;
}

ExactResult exact_mul(int64_t a, int64_t b) {
    ExactResult r;
    if (mul_with_overflow(64, a, b, &r.val)) {
        return r;
    }
    r.fits_i64 = false;
    const bool pos = (a > 0) == (b > 0);
    r.overflow_pos = pos;
    r.overflow_neg = !pos;
    return r;
}

ExactResult exact_div(int64_t a, int64_t b) {
    ExactResult r;
    if (b == 0) {
        r.val = 0;
        return r;
    }
    if (a == kI64Min && b == -1) {
        r.fits_i64 = false;
        r.overflow_pos = true;
        return r;
    }
    r.val = div_imp(a, b);
    return r;
}

ExactResult exact_mod(int64_t a, int64_t b) {
    ExactResult r;
    if (b == 0 || b == -1) {
        r.val = 0;
        return r;
    }
    r.val = mod_imp(a, b);
    return r;
}

ExactResult exact_neg(int64_t a) {
    ExactResult r;
    if (a == kI64Min) {
        r.fits_i64 = false;
        r.overflow_pos = true;
        return r;
    }
    r.val = -a;
    return r;
}

ExactResult exact_abs(int64_t a) {
    return a < 0 ? exact_neg(a) : ExactResult{true, a, false, false};
}

// Mathematical shift in infinite precision:
//   sh >= 0: a * 2^sh
//   sh < 0:  div_imp(a, 2^(-sh)) (floor division toward -inf)
ExactResult exact_shl(int64_t a, int64_t sh) {
    ExactResult r;
    if (a == 0 || sh == 0) {
        r.val = a;
        return r;
    }
    if (sh > 0) {
        if (sh >= 63) {
            r.fits_i64 = false;
            r.overflow_pos = (a > 0);
            r.overflow_neg = (a < 0);
            return r;
        }
        return exact_mul(a, int64_t{1} << sh);
    }
    // sh < 0: Euclidean/floor division by 2^(-sh)
    if (sh <= -64) {
        r.val = (a < 0) ? -1 : 0;
        return r;
    }
    const int rshift = static_cast<int>(-sh);
    if (rshift == 63) {
        r.val = (a < 0) ? -1 : 0;
        return r;
    }
    r.val = div_imp(a, int64_t{1} << rshift);
    return r;
}

ExactResult exact_shr(int64_t a, int64_t sh) {
    if (sh == kI64Min) {
        // -INT64_MIN = +2^63, so a >> INT64_MIN == a << 2^63
        if (a == 0) {
            return ExactResult{true, 0, false, false};
        }
        return ExactResult{false, 0, a > 0, a < 0};
    }
    return exact_shl(a, -sh);
}

bool check_binop(const char *name,
                 const ConstantInterval &ia,
                 const ConstantInterval &ib,
                 const ConstantInterval &res,
                 const std::vector<int64_t> &pa,
                 const std::vector<int64_t> &pb,
                 ExactResult (*fn)(int64_t, int64_t)) {
    if (!check_invariant(name, res)) {
        return false;
    }
    for (int64_t x : pa) {
        for (int64_t y : pb) {
            ExactResult exact = fn(x, y);
            if (!interval_contains_exact(res, exact)) {
                std::cerr << "ConstantInterval " << name << " unsound!\n"
                          << "  ia = " << ia << "\n"
                          << "  ib = " << ib << "\n"
                          << "  res = " << res << "\n"
                          << "  witness: x=" << x << ", y=" << y;
                if (exact.fits_i64) {
                    std::cerr << " -> " << exact.val << "\n";
                } else {
                    std::cerr << " -> " << (exact.overflow_pos ? "> INT64_MAX" : "< INT64_MIN") << "\n";
                }
                return false;
            }
        }
    }
    return true;
}

}  // namespace

FUZZ_TEST(constant_interval, FuzzingContext &fuzz) {
    ConstantInterval ia = random_interval(fuzz);
    ConstantInterval ib = random_interval(fuzz);

    if (!check_invariant("ia", ia) || !check_invariant("ib", ib)) {
        return 1;
    }

    auto pa = sample_points(fuzz, ia);
    auto pb = sample_points(fuzz, ib);

    // 1. Binary arithmetic operators.
    if (!check_binop("+", ia, ib, ia + ib, pa, pb, exact_add) ||
        !check_binop("-", ia, ib, ia - ib, pa, pb, exact_sub) ||
        !check_binop("*", ia, ib, ia * ib, pa, pb, exact_mul) ||
        !check_binop("/", ia, ib, ia / ib, pa, pb, exact_div) ||
        !check_binop("%", ia, ib, ia % ib, pa, pb, exact_mod) ||
        !check_binop("<<", ia, ib, ia << ib, pa, pb, exact_shl) ||
        !check_binop(">>", ia, ib, ia >> ib, pa, pb, exact_shr)) {
        return 1;
    }

    // 2. Min / max.
    auto check_minmax = [&](const char *name, const ConstantInterval &res, bool is_min) {
        if (!check_invariant(name, res)) {
            return false;
        }
        for (int64_t x : pa) {
            for (int64_t y : pb) {
                int64_t v = is_min ? std::min(x, y) : std::max(x, y);
                if (!res.contains(v)) {
                    std::cerr << "ConstantInterval " << name << " unsound: "
                              << ia << ", " << ib << " -> " << res
                              << " missing " << v << " (from " << x << ", " << y << ")\n";
                    return false;
                }
            }
        }
        return true;
    };
    if (!check_minmax("min", min(ia, ib), true) ||
        !check_minmax("max", max(ia, ib), false)) {
        return 1;
    }

    // 3. Unary - and abs.
    {
        ConstantInterval neg_a = -ia;
        ConstantInterval abs_a = abs(ia);
        if (!check_invariant("neg", neg_a) || !check_invariant("abs", abs_a)) {
            return 1;
        }
        for (int64_t x : pa) {
            if (!interval_contains_exact(neg_a, exact_neg(x))) {
                std::cerr << "ConstantInterval unary - unsound: -(" << ia << ") = " << neg_a
                          << ", witness x=" << x << "\n";
                return 1;
            }
            if (!interval_contains_exact(abs_a, exact_abs(x))) {
                std::cerr << "ConstantInterval abs unsound: abs(" << ia << ") = " << abs_a
                          << ", witness x=" << x << "\n";
                return 1;
            }
        }
    }

    // 4. Union, intersection, and subset containment.
    {
        ConstantInterval u = ConstantInterval::make_union(ia, ib);
        if (!check_invariant("union", u) || !u.contains(ia) || !u.contains(ib)) {
            std::cerr << "make_union failed containment: " << ia << " U " << ib << " = " << u << "\n";
            return 1;
        }

        ConstantInterval inter = ia;
        bool nonempty = inter.intersect_if_nonempty(ib);
        if (nonempty) {
            if (!check_invariant("intersection", inter) || !ia.contains(inter) || !ib.contains(inter)) {
                std::cerr << "intersect_if_nonempty unsound: " << ia << " & " << ib << " = " << inter << "\n";
                return 1;
            }
            ConstantInterval inter2 = ConstantInterval::make_intersection(ia, ib);
            if (!(inter == inter2)) {
                std::cerr << "make_intersection != intersect_if_nonempty\n";
                return 1;
            }
            for (int64_t x : pa) {
                if (ib.contains(x) && !inter.contains(x)) {
                    std::cerr << "intersection dropped common element " << x << "\n";
                    return 1;
                }
            }
        } else {
            for (int64_t x : pa) {
                if (ib.contains(x)) {
                    std::cerr << "intersect_if_nonempty claimed empty despite common element " << x
                              << " for " << ia << " and " << ib << "\n";
                    return 1;
                }
            }
        }
    }

    // 5. Comparison operators: if ia <= ib (or ia < ib), must hold for ALL pairs.
    {
        bool le = (ia <= ib);
        bool lt = (ia < ib);
        if (lt && !le) {
            std::cerr << "ia < ib but not ia <= ib for " << ia << ", " << ib << "\n";
            return 1;
        }
        for (int64_t x : pa) {
            for (int64_t y : pb) {
                if (le && !(x <= y)) {
                    std::cerr << "ia <= ib unsound: " << ia << " <= " << ib
                              << ", witness " << x << " > " << y << "\n";
                    return 1;
                }
                if (lt && !(x < y)) {
                    std::cerr << "ia < ib unsound: " << ia << " < " << ib
                              << ", witness " << x << " >= " << y << "\n";
                    return 1;
                }
            }
        }
    }

    // 6. Cast and saturating_cast.
    {
        static const Type cast_types[] = {
            UInt(1), UInt(8), UInt(16), UInt(32), UInt(64),
            Int(8), Int(16), Int(32), Int(64)};
        Type t = fuzz.PickValueInArray(cast_types);
        ConstantInterval tb = ConstantInterval::bounds_of_type(t);
        ConstantInterval c = cast(t, ia);
        ConstantInterval sc = saturating_cast(t, ia);
        if (!check_invariant("cast", c) || !check_invariant("saturating_cast", sc)) {
            return 1;
        }
        if (!tb.contains(c) || !tb.contains(sc)) {
            std::cerr << "cast/saturating_cast exceeded type bounds for " << t << "\n";
            return 1;
        }
        for (int64_t x : pa) {
            int64_t sat_x = x;
            if (tb.min_defined && sat_x < tb.min) {
                sat_x = tb.min;
            }
            if (tb.max_defined && sat_x > tb.max) {
                sat_x = tb.max;
            }
            if (!sc.contains(sat_x)) {
                std::cerr << "saturating_cast(" << t << ", " << ia << ") = " << sc
                          << " missing saturated witness " << sat_x << " (from " << x << ")\n";
                return 1;
            }
        }
    }

    return 0;
}
