#include "Halide.h"

using namespace Halide;
using namespace Halide::Internal;

std::mt19937 rng;

int64_t sample(const ConstantInterval &i) {
    int64_t upper = i.max_defined ? i.max : 1024;
    int64_t lower = i.min_defined ? i.min : -1024;
    return lower + (rng() % (upper - lower + 1));
}

ConstantInterval random_interval() {
    int64_t a = (rng() % 512) - 256;
    int64_t b = (rng() % 512) - 256;
    ConstantInterval result;
    if (rng() & 1) {
        result.max_defined = true;
        result.max = std::max(a, b);
    }
    if (rng() & 1) {
        result.min_defined = true;
        result.min = std::min(a, b);
    }
    return result;
}

void check_constant_integer_bounds(const Expr &e, const ConstantInterval &expected) {
    ConstantInterval actual = constant_integer_bounds(e);
    if (!(actual == expected)) {
        std::cout << "constant_integer_bounds(" << e << ") = " << actual
                  << ", expected " << expected << "\n";
        exit(1);
    }
}

void test_constant_integer_bounds_of_select() {
    Expr x = Variable::make(Int(32), "x");
    Expr u8 = Variable::make(UInt(8), "u8");
    Expr i8 = Variable::make(Int(8), "i8");

    // A select is bounded by the union of its two values.
    check_constant_integer_bounds(select(x > 0, cast<int>(u8), -3),
                                  ConstantInterval(-3, 255));

    // Nested selects.
    check_constant_integer_bounds(select(x > 0, cast<int>(u8),
                                         select(x < -5, -300, cast<int>(i8))),
                                  ConstantInterval(-300, 255));

    // Vector selects.
    Expr c_vec = Variable::make(Bool(8), "c_vec");
    Expr u8_vec = Variable::make(UInt(8, 8), "u8_vec");
    check_constant_integer_bounds(select(c_vec, cast(Int(16, 8), u8_vec), Broadcast::make(cast<int16_t>(-7), 8)),
                                  ConstantInterval(-7, 255));

    // If either value is unbounded, so is the result (up to the bounds of the type).
    check_constant_integer_bounds(select(x > 0, x, 0),
                                  ConstantInterval::bounds_of_type(Int(32)));

    // if_then_else with both values present behaves like a select.
    check_constant_integer_bounds(Call::make(Int(32), Call::if_then_else,
                                             {x > 0, cast<int>(u8), 1000},
                                             Call::PureIntrinsic),
                                  ConstantInterval(0, 1000));
}

void test_type_can_represent_extreme_ints() {
    // Out-of-range float-to-int round-trips must return false without UB.
    const int64_t i64_max = std::numeric_limits<int64_t>::max();
    const int64_t i64_min = std::numeric_limits<int64_t>::min();
    const uint64_t u64_max = std::numeric_limits<uint64_t>::max();

    for (Type t : {Float(16), BFloat(16), Float(32), Float(64)}) {
        if (t.can_represent(i64_max)) {
            std::cerr << t << ".can_represent(INT64_MAX) should be false\n";
            exit(1);
        }
        if (t.can_represent(u64_max)) {
            std::cerr << t << ".can_represent(UINT64_MAX) should be false\n";
            exit(1);
        }
    }
    // -2^63 is exact in bfloat16, float32, and float64, but overflows float16.
    if (Float(16).can_represent(i64_min) ||
        !BFloat(16).can_represent(i64_min) ||
        !Float(32).can_represent(i64_min) ||
        !Float(64).can_represent(i64_min)) {
        std::cerr << "Unexpected can_represent(INT64_MIN) result\n";
        exit(1);
    }
    if (Float(16).can_represent((int64_t)100000) ||
        Float(16).can_represent((uint64_t)100000) ||
        !Float(16).can_represent((int64_t)65504) ||
        Float(16).can_represent((int64_t)65505)) {
        std::cerr << "Unexpected Float(16).can_represent() result\n";
        exit(1);
    }

    // Float ConstantInterval representability requires every integer in the
    // range to be representable, not just the endpoints.
    if (!Float(32).can_represent(ConstantInterval(0, 1 << 24)) ||
        Float(32).can_represent(ConstantInterval(0, 1 << 25)) ||
        !Float(32).can_represent(ConstantInterval::single_point(1 << 25)) ||
        !BFloat(16).can_represent(ConstantInterval(-256, 256)) ||
        BFloat(16).can_represent(ConstantInterval(0, 512)) ||
        !Float(16).can_represent(ConstantInterval(-2048, 2048)) ||
        Float(16).can_represent(ConstantInterval(0, 4096))) {
        std::cerr << "Unexpected float Type::can_represent(ConstantInterval) result\n";
        exit(1);
    }

    // Type::can_represent(double) for integer types must reject 2^63/2^64,
    // NaN, infinities, and fractional doubles without UB.
    const double inf = std::numeric_limits<double>::infinity();
    const double nan = std::numeric_limits<double>::quiet_NaN();
    if (Int(64).can_represent(0x1p63) ||
        !Int(64).can_represent(-0x1p63) ||
        !Int(64).can_represent(0x1.fffffffffffffp62) ||
        Int(64).can_represent(1.5) ||
        Int(64).can_represent(inf) ||
        Int(64).can_represent(-inf) ||
        Int(64).can_represent(nan) ||
        UInt(64).can_represent(0x1p64) ||
        !UInt(64).can_represent(0x1.fffffffffffffp63) ||
        UInt(64).can_represent(-1.0) ||
        UInt(64).can_represent(1.5) ||
        UInt(64).can_represent(inf) ||
        UInt(64).can_represent(nan)) {
        std::cerr << "Unexpected Type::can_represent(double) result\n";
        exit(1);
    }
}

void test_constant_integer_bounds_of_floats() {
    Expr u8 = Variable::make(UInt(8), "u8");
    Expr i16 = Variable::make(Int(16), "i16");
    Expr i32 = Variable::make(Int(32), "i32");
    Expr f32 = Variable::make(Float(32), "f32");

    // Finite float constants are bracketed to [floor(x), ceil(x)]; out-of-range,
    // infinite, and NaN constants are unbounded.
    check_constant_integer_bounds(FloatImm::make(Float(32), 42.0), ConstantInterval(42, 42));
    check_constant_integer_bounds(FloatImm::make(Float(32), 0.5), ConstantInterval(0, 1));
    check_constant_integer_bounds(FloatImm::make(Float(32), -1.5), ConstantInterval(-2, -1));
    check_constant_integer_bounds(FloatImm::make(Float(32), 1e30), ConstantInterval::everything());
    check_constant_integer_bounds(FloatImm::make(Float(64), std::numeric_limits<double>::infinity()),
                                  ConstantInterval::everything());
    check_constant_integer_bounds(FloatImm::make(Float(64), std::numeric_limits<double>::quiet_NaN()),
                                  ConstantInterval::everything());

    // Bounded float arithmetic returns enclosing integer bounds rounded outward
    // to representable float integers.
    check_constant_integer_bounds(cast<float>(u8) * cast<float>(u8), ConstantInterval(0, 255 * 255));
    check_constant_integer_bounds(cast<float>(u8) + 1.0f, ConstantInterval(1, 256));
    check_constant_integer_bounds(cast<float>(u8) + 0.5f, ConstantInterval(0, 256));
    check_constant_integer_bounds(cast<float>(i16) * cast<float>(i16),
                                  ConstantInterval(-32768LL * 32767LL, 32768LL * 32768LL));

    // Float division and mod are not integer division/mod and must be unbounded.
    check_constant_integer_bounds(cast<float>(u8) / 3.0f, ConstantInterval::everything());
    check_constant_integer_bounds(cast<int8_t>(cast<float>(min(u8, cast<uint8_t>(1)) - 2) /
                                               cast<float>(min(u8, cast<uint8_t>(1)) + 3)),
                                  ConstantInterval::bounds_of_type(Int(8)));

    // Bounded float expressions (including fractional ones) cast back to int
    // remain soundly bounded under truncation toward zero.
    check_constant_integer_bounds(cast<int8_t>(cast<float>(cast<int>(min(u8, cast<uint8_t>(1))) - 2)),
                                  ConstantInterval(-2, -1));
    check_constant_integer_bounds(cast<int8_t>(cast<float>(min(u8, cast<uint8_t>(1))) - 1.5f),
                                  ConstantInterval(-2, 0));

    // Multiplying an unbounded float (which could be NaN/Inf) by 0.0f must not collapse to [0, 0].
    check_constant_integer_bounds(0.0f * f32, ConstantInterval::everything());

    // An int32 -> float32 promotion rounds endpoints outward to [-2^31, 2^31].
    check_constant_integer_bounds(cast<float>(i32),
                                  ConstantInterval(-((int64_t)1 << 31), (int64_t)1 << 31));
    // An int64 -> float64 promotion keeps INT64_MIN (exact) and drops the upper
    // bound (2^63 - 1 rounds up to 2^63, which overflows int64_t).
    Expr i64 = Variable::make(Int(64), "i64");
    check_constant_integer_bounds(cast<double>(i64), ConstantInterval::bounded_below(INT64_MIN));
    Expr u64 = Variable::make(UInt(64), "u64");
    check_constant_integer_bounds(cast<float>(u64), ConstantInterval::bounded_below(0));
    // Non-exact endpoints and arithmetic past 2^24 round outward to the nearest
    // representable float integers.
    check_constant_integer_bounds(cast<float>(clamp(i32, 0, (1 << 24) + 1)),
                                  ConstantInterval(0, (1 << 24) + 2));
    check_constant_integer_bounds(cast<float>(clamp(i32, 0, 1 << 25)), ConstantInterval(0, 1 << 25));
    check_constant_integer_bounds(cast<float>(clamp(i32, 0, 1 << 25)) + 1.0f,
                                  ConstantInterval(1, (1 << 25) + 4));
    check_constant_integer_bounds(cast<float>(clamp(i32, 0, 1 << 24)), ConstantInterval(0, 1 << 24));

    // Float horizontal sums stay bounded within float_exact_integer_bounds,
    // and return everything outside that range where sequential rounding can
    // exceed cast(t, arg_bounds * factor) (e.g. 8 lanes of 2^24 + 12 in f32).
    check_constant_integer_bounds(
        VectorReduce::make(VectorReduce::Add, Broadcast::make(cast<float>(u8) + 0.5f, 8), 1),
        ConstantInterval(0, 256 * 8));
    check_constant_integer_bounds(
        VectorReduce::make(VectorReduce::Add, Broadcast::make(cast<float>(clamp(i32, 0, (1 << 24) + 12)), 8), 1),
        ConstantInterval::everything());

    // Direct ConstantInterval::cast_to outward-rounding edge cases across float formats.
    auto check_cast = [](const ConstantInterval &in, Type t, const ConstantInterval &expected) {
        ConstantInterval actual = cast(t, in);
        if (!(actual == expected)) {
            std::cerr << "cast(" << t << ", " << in << ") gave " << actual
                      << " instead of " << expected << "\n";
            exit(1);
        }
    };
    check_cast(ConstantInterval(-((1 << 24) + 1), (1 << 24) + 1), Float(32),
               ConstantInterval(-((1 << 24) + 2), (1 << 24) + 2));
    check_cast(ConstantInterval::single_point((1 << 25) - 1), Float(32),
               ConstantInterval((1 << 25) - 2, 1 << 25));
    check_cast(ConstantInterval(-257, 257), BFloat(16), ConstantInterval(-258, 258));
    // Double-rounding midpoint in bfloat16_t(int64_t) still rounds outward accurately.
    check_cast(ConstantInterval::single_point((int64_t{1} << 55) + (int64_t{1} << 48) + (int64_t{1} << 47) - 1),
               BFloat(16),
               ConstantInterval((int64_t{1} << 55) + (int64_t{1} << 48),
                                (int64_t{1} << 55) + (int64_t{1} << 49)));
    check_cast(ConstantInterval(INT64_MIN, INT64_MAX), BFloat(16),
               ConstantInterval::bounded_below(INT64_MIN));
    check_cast(ConstantInterval::single_point(2049), Float(16), ConstantInterval(2048, 2050));
    check_cast(ConstantInterval(65503, 65504), Float(16), ConstantInterval(65472, 65504));
    check_cast(ConstantInterval(65505, 70000), Float(16), ConstantInterval::bounded_below(65504));
    check_cast(ConstantInterval(65520, 70000), Float(16), ConstantInterval::bounded_below(65504));
    check_cast(ConstantInterval(-70000, -65505), Float(16), ConstantInterval::bounded_above(-65504));
    check_cast(ConstantInterval(-70000, -65520), Float(16), ConstantInterval::bounded_above(-65504));
    check_cast(ConstantInterval(INT64_MIN, INT64_MAX), Float(16), ConstantInterval::everything());
    check_cast(ConstantInterval::single_point(INT64_MIN + 1), Float(64),
               ConstantInterval(INT64_MIN, INT64_MIN + 1024));
    check_cast(ConstantInterval::single_point(INT64_MAX), Float(64),
               ConstantInterval::bounded_below(INT64_MAX - 1023));
    check_cast(ConstantInterval::bounded_below(0), Float(16), ConstantInterval::bounded_below(0));
    check_cast(ConstantInterval::everything(), Float(32), ConstantInterval::everything());
}

int main(int argc, char **argv) {
    test_constant_integer_bounds_of_select();
    test_type_can_represent_extreme_ints();
    test_constant_integer_bounds_of_floats();

    // The quotient INT64_MIN / -1 is 2^63, which has no int64 upper bound.
    {
        ConstantInterval q = ConstantInterval(INT64_MIN, -((int64_t)1 << 62)) / ConstantInterval(-2, -1);
        if (q.max_defined) {
            std::cout << "Error: [INT64_MIN, -2^62] / [-2, -1] = " << q << "\n";
            exit(1);
        }
    }

    for (int i = 0; i < 1000; i++) {
        std::vector<std::pair<ConstantInterval, int64_t>> values;
        for (int j = 0; j < 10; j++) {
            values.emplace_back(random_interval(), 0);
            values.back().second = sample(values.back().first);
        }

        for (int j = 0; j < 1000; j++) {
            auto a = values[rng() % values.size()];
            auto b = values[rng() % values.size()];
            decltype(a) c;

            auto check = [&](const char *op) {
                if (!c.first.contains(c.second)) {
                    std::cout << "Error for operator " << op << ":\n"
                              << "a: " << a.second << " in " << a.first << "\n"
                              << "b: " << b.second << " in " << b.first << "\n"
                              << "c: " << c.second << " not in " << c.first << "\n";
                    exit(1);
                }
            };

            auto check_scalar = [&](const char *op) {
                if (!c.first.contains(c.second)) {
                    std::cout << "Error for operator " << op << ":\n"
                              << "a: " << a.second << " in " << a.first << "\n"
                              << "b: " << b.second << "\n"
                              << "c: " << c.second << " not in " << c.first << "\n";
                    exit(1);
                }
            };

            // Arithmetic
            if (!add_would_overflow(64, a.second, b.second)) {
                c.first = a.first + b.first;
                c.second = a.second + b.second;
                check("+");
            }

            if (!sub_would_overflow(64, a.second, b.second)) {
                c.first = a.first - b.first;
                c.second = a.second - b.second;
                check("-");
            }

            if (!mul_would_overflow(64, a.second, b.second)) {
                c.first = a.first * b.first;
                c.second = a.second * b.second;
                check("*");
            }

            c.first = a.first / b.first;
            c.second = div_imp(a.second, b.second);
            check("/");

            c.first = min(a.first, b.first);
            c.second = std::min(a.second, b.second);
            check("min");

            c.first = max(a.first, b.first);
            c.second = std::max(a.second, b.second);
            check("max");

            c.first = a.first % b.first;
            c.second = mod_imp(a.second, b.second);
            check("%");

            // Arithmetic with constant RHS
            if (!add_would_overflow(64, a.second, b.second)) {
                c.first = a.first + b.second;
                c.second = a.second + b.second;
                check_scalar("+");
            }

            if (!sub_would_overflow(64, a.second, b.second)) {
                c.first = a.first - b.second;
                c.second = a.second - b.second;
                check_scalar("-");
            }

            if (!mul_would_overflow(64, a.second, b.second)) {
                c.first = a.first * b.second;
                c.second = a.second * b.second;
                check_scalar("*");
            }

            c.first = a.first / b.second;
            c.second = div_imp(a.second, b.second);
            check_scalar("/");

            c.first = min(a.first, b.second);
            c.second = std::min(a.second, b.second);
            check_scalar("min");

            c.first = max(a.first, b.second);
            c.second = std::max(a.second, b.second);
            check_scalar("max");

            c.first = a.first % b.second;
            c.second = mod_imp(a.second, b.second);
            check_scalar("%");

            // Some unary operators
            c.first = -a.first;
            c.second = -a.second;
            check("unary -");

            c.first = cast(UInt(8), a.first);
            c.second = (int64_t)(uint8_t)(a.second);
            check("cast to uint8");

            c.first = cast(Int(8), a.first);
            c.second = (int64_t)(int8_t)(a.second);
            check("cast to uint8");

            // Comparison
            _halide_user_assert(!(a.first < b.first) || a.second < b.second)
                << a.first << " " << a.second << " " << b.first << " " << b.second;

            _halide_user_assert(!(a.first <= b.first) || a.second <= b.second)
                << a.first << " " << a.second << " " << b.first << " " << b.second;

            _halide_user_assert(!(a.first > b.first) || a.second > b.second)
                << a.first << " " << a.second << " " << b.first << " " << b.second;

            _halide_user_assert(!(a.first >= b.first) || a.second >= b.second)
                << a.first << " " << a.second << " " << b.first << " " << b.second;

            // Comparison against constants
            _halide_user_assert(!(a.first < b.second) || a.second < b.second)
                << a.first << " " << a.second << " " << b.second;

            _halide_user_assert(!(a.first <= b.second) || a.second <= b.second)
                << a.first << " " << a.second << " " << b.second;

            _halide_user_assert(!(a.first > b.second) || a.second > b.second)
                << a.first << " " << a.second << " " << b.second;

            _halide_user_assert(!(a.first >= b.second) || a.second >= b.second)
                << a.first << " " << a.second << " " << b.second;

            _halide_user_assert(!(a.second < b.first) || a.second < b.second)
                << a.second << " " << b.first << " " << b.second;

            _halide_user_assert(!(a.second <= b.first) || a.second <= b.second)
                << a.second << " " << b.first << " " << b.second;

            _halide_user_assert(!(a.second > b.first) || a.second > b.second)
                << a.second << " " << b.first << " " << b.second;

            _halide_user_assert(!(a.second >= b.first) || a.second >= b.second)
                << a.second << " " << b.first << " " << b.second;
        }
    }

    printf("Success!\n");
    return 0;
}
