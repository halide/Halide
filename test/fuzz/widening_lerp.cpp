#include "fuzz_helpers.h"

#include "Halide.h"
#include <map>
#include <tuple>

using namespace Halide;

namespace {

using CacheKey = std::tuple<Type, Type, Type, int>;

Callable get_or_compile_lerp_checker(Type t1, Type t2, Type t3, int vec_width) {
    static std::map<CacheKey, Callable> cache;
    CacheKey key{t1, t2, t3, vec_width};
    auto it = cache.find(key);
    if (it != cache.end()) {
        return it->second;
    }

    Param<int> seed("seed");
    Var x("x");
    Func f("f");

    // Seed the first lanes with boundary/extreme values so endpoint transitions
    // (0, 1, min, max) are always covered alongside randomized values.
    Expr rand_val = cast(t1, random_uint(seed));
    Expr edge_val = select(
        x == 0, cast(t1, 0),
        x == 1, cast(t1, 1),
        x == 2, t1.min(),
        x == 3, t1.max(),
        x == 4, cast(t1, 0),
        x == 5, t1.max(),
        rand_val);
    f(x) = select(x < 6, edge_val, rand_val);

    Expr weight = cast(t2, f(x + 16));
    if (t2.is_float()) {
        weight /= 256.f;
        weight = clamp(weight, 0.f, 1.f);
    }

    Expr zero_val = f(x);
    Expr one_val = f(x + 8);
    Expr lerped = lerp(zero_val, one_val, weight);

    Func cast_and_lerp("cast_and_lerp"), lerp_alone("lerp_alone"), cast_of_lerp("cast_of_lerp");
    cast_and_lerp(x) = cast(t3, lerped);
    lerp_alone(x) = lerped;
    cast_of_lerp(x) = cast(t3, lerp_alone(x));

    // Also check algebraic properties:
    // 1. lerp(a, a, w) == a (exact for integer types)
    // 2. lerp(a, b, 0) == a
    // 3. min(a, b) <= lerp(a, b, w) <= max(a, b) (for integer types)
    Func check_same("check_same"), check_w0("check_w0"), check_mono("check_mono");
    Expr same_err = abs(cast<double>(lerp(zero_val, zero_val, weight)) - cast<double>(zero_val));
    Expr w0_err = abs(cast<double>(lerp(zero_val, one_val, cast(t2, 0))) - cast<double>(zero_val));
    Expr scale = max(cast<double>(1), max(abs(cast<double>(zero_val)), abs(cast<double>(one_val))));
    Expr mono_violation = select(
        lerp_alone(x) < min(zero_val, one_val) || lerp_alone(x) > max(zero_val, one_val),
        cast<double>(1), cast<double>(0));
    if (t1.is_float()) {
        same_err /= scale;
        w0_err /= scale;
        mono_violation = cast<double>(0);
    }
    check_same(x) = same_err;
    check_w0(x) = w0_err;
    check_mono(x) = mono_violation;

    RDom r(0, 4 * 1024);
    Func check("check");
    check() = {
        maximum(abs(cast<double>(cast_and_lerp(r)) - cast<double>(cast_of_lerp(r)))),
        maximum(check_same(r)),
        maximum(check_w0(r)),
        maximum(check_mono(r)),
    };

    f.compute_root();
    lerp_alone.compute_root();
    cast_and_lerp.compute_root();
    cast_of_lerp.compute_root();
    if (vec_width > 1) {
        f.vectorize(x, vec_width, TailStrategy::RoundUp);
        lerp_alone.vectorize(x, vec_width, TailStrategy::RoundUp);
        cast_and_lerp.vectorize(x, vec_width, TailStrategy::RoundUp);
        cast_of_lerp.vectorize(x, vec_width, TailStrategy::RoundUp);
    }

    Callable c = check.compile_to_callable({seed});
    cache.emplace(key, c);
    return c;
}

}  // namespace

FUZZ_TEST(widening_lerp, FuzzingContext &fuzz) {
    // Lerp lowering incorporates a cast. This test checks that a widening lerp
    // is equal to the widened version of the lerp, and verifies basic algebraic
    // properties of lerp.
    Type t1 = fuzz.PickValueInArray({UInt(8), UInt(16), UInt(32), Int(8), Int(16), Int(32), Float(32)});
    Type t2 = fuzz.PickValueInArray({UInt(8), UInt(16), UInt(32), Float(32)});
    Type t3 = fuzz.PickValueInArray({UInt(8), UInt(16), UInt(32), Int(8), Int(16), Int(32), Float(32)});
    int vec_width = fuzz.PickValueInArray({1, 4, 8, 16});

    Callable c = get_or_compile_lerp_checker(t1, t2, t3, vec_width);

    Buffer<double> widen_err = Buffer<double>::make_scalar();
    Buffer<double> same_err = Buffer<double>::make_scalar();
    Buffer<double> w0_err = Buffer<double>::make_scalar();
    Buffer<double> mono_err = Buffer<double>::make_scalar();
    int seed = fuzz.ConsumeIntegral<int>();
    c(seed, widen_err, same_err, w0_err, mono_err);

    if (widen_err() > 1e-5) {
        std::cerr << "Difference of lerp + cast and lerp alone is " << widen_err()
                  << " for t1=" << t1 << " t2=" << t2 << " t3=" << t3
                  << " vec=" << vec_width << "\n";
        return 1;
    }
    if (same_err() > 1e-5) {
        std::cerr << "lerp(a, a, w) != a (err=" << same_err()
                  << ") for t1=" << t1 << " t2=" << t2 << " vec=" << vec_width << "\n";
        return 1;
    }
    if (w0_err() > 1e-5) {
        std::cerr << "lerp(a, b, 0) != a (err=" << w0_err()
                  << ") for t1=" << t1 << " t2=" << t2 << " vec=" << vec_width << "\n";
        return 1;
    }
    if (mono_err() > 0.0) {
        std::cerr << "lerp(a, b, w) outside [min(a, b), max(a, b)]"
                  << " for t1=" << t1 << " t2=" << t2 << " vec=" << vec_width << "\n";
        return 1;
    }

    return 0;
}
