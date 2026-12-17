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
}

void test_constant_integer_bounds_of_floats() {
    Expr u8 = Variable::make(UInt(8), "u8");
    Expr i16 = Variable::make(Int(16), "i16");
    Expr i32 = Variable::make(Int(32), "i32");
    Expr f32 = Variable::make(Float(32), "f32");

    // Exact integer float constants are bounded; fractional / infinite / huge are not.
    check_constant_integer_bounds(FloatImm::make(Float(32), 42.0), ConstantInterval(42, 42));
    check_constant_integer_bounds(FloatImm::make(Float(32), 0.5), ConstantInterval::everything());
    check_constant_integer_bounds(FloatImm::make(Float(32), 1e30), ConstantInterval::everything());
    check_constant_integer_bounds(FloatImm::make(Float(64), std::numeric_limits<double>::infinity()),
                                  ConstantInterval::everything());

    // Exact float arithmetic within float_exact_integer_bounds stays bounded.
    check_constant_integer_bounds(cast<float>(u8) * cast<float>(u8), ConstantInterval(0, 255 * 255));
    check_constant_integer_bounds(cast<float>(u8) + 1.0f, ConstantInterval(1, 256));

    // Float arithmetic that may round (exceeds 2^24 for float32) is unbounded.
    check_constant_integer_bounds(cast<float>(i16) * cast<float>(i16), ConstantInterval::everything());

    // Float division and mod are not integer division/mod and must be unbounded.
    check_constant_integer_bounds(cast<float>(u8) / 3.0f, ConstantInterval::everything());
    check_constant_integer_bounds(cast<int8_t>(cast<float>(min(u8, cast<uint8_t>(1)) - 2) /
                                               cast<float>(min(u8, cast<uint8_t>(1)) + 3)),
                                  ConstantInterval::bounds_of_type(Int(8)));

    // Exact float promotions cast back to int remain tightly bounded.
    check_constant_integer_bounds(cast<int8_t>(cast<float>(cast<int>(min(u8, cast<uint8_t>(1))) - 2)),
                                  ConstantInterval(-2, -1));

    // Multiplying an unbounded float (which could be NaN/Inf) by 0.0f must not collapse to [0, 0].
    check_constant_integer_bounds(0.0f * f32, ConstantInterval::everything());

    // An int32 -> float32 promotion whose endpoints don't convert exactly is unbounded.
    check_constant_integer_bounds(cast<float>(i32), ConstantInterval::everything());
    // An int64 -> float64 promotion overflows past INT64_MAX (2^63 - 1 rounds to 2^63).
    Expr i64 = Variable::make(Int(64), "i64");
    check_constant_integer_bounds(cast<double>(i64), ConstantInterval::everything());
    // When both endpoints are exact in float32, monotone rounding of integers
    // still produces an exact integer in [0, 2^25], though further arithmetic
    // past 2^24 may round and becomes unbounded.
    check_constant_integer_bounds(cast<float>(clamp(i32, 0, 1 << 25)), ConstantInterval(0, 1 << 25));
    check_constant_integer_bounds(cast<float>(clamp(i32, 0, 1 << 25)) + 1.0f, ConstantInterval::everything());
    check_constant_integer_bounds(cast<float>(clamp(i32, 0, 1 << 24)), ConstantInterval(0, 1 << 24));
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
