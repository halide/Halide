#include "ExprInterpreter.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace Halide {
namespace Internal {

bool has_undefined_overflow(Type t) {
    return t.is_int() && t.bits() >= 32;
}

std::ostream &operator<<(std::ostream &o, const ExprInterpreter::EvalValue &val) {
    o << "(" << val.type << ")";
    if (val.lanes.size() > 1) {
        o << "[";
    }
    bool first = true;
    for (const auto &l : val.lanes) {
        if (!first) {
            o << ",";
        }
        first = false;
        std::visit(
            [&o](auto x) {
                o << x;
            },
            l);
    }
    if (val.lanes.size() > 1) {
        o << "]";
    }
    if (val.did_overflow) {
        o << " (did overflow)";
    }
    return o;
}

bool ExprInterpreter::EvalValue::is_close(const ExprInterpreter::EvalValue &o, double threshold) const {
    internal_assert(type.is_float());
    internal_assert(type == o.type);
    for (size_t i = 0; i < lanes.size(); ++i) {
        double a = std::get<double>(lanes[i]);
        double b = std::get<double>(o.lanes[i]);
        if (std::isnan(a) || std::isnan(b)) {
            if (!(std::isnan(a) && std::isnan(b))) {
                return false;
            }
            continue;
        }
        if (std::isinf(a) || std::isinf(b)) {
            if (a != b) {
                return false;
            }
            continue;
        }
        double scale = std::max(1.0, std::max(std::abs(a), std::abs(b)));
        if (std::abs(a - b) > threshold * scale) {
            return false;
        }
    }
    return true;
}

bool ExprInterpreter::EvalValue::operator==(const ExprInterpreter::EvalValue &o) const {
    internal_assert(type == o.type);
    for (size_t i = 0; i < lanes.size(); ++i) {
        bool equal = std::visit(
            [&](auto x) {
                return x == std::get<std::decay_t<decltype(x)>>(o.lanes[i]);
            },
            lanes[i]);
        if (!equal) {
            return false;
        }
    }
    return true;
}

ExprInterpreter::EvalValue::EvalValue(Type t) : type(t), lanes(t.lanes()) {
    for (int i = 0; i < t.lanes(); ++i) {
        if (t.is_float()) {
            lanes[i] = double{0.0};
        } else if (t.is_int()) {
            lanes[i] = int64_t{0};
        } else {
            lanes[i] = uint64_t{0};
        }
    }
}

template<typename F>
ExprInterpreter::EvalValue ExprInterpreter::apply_unary(Type t, const EvalValue &a, F f) {
    EvalValue res(t);
    for (int i = 0; i < t.lanes(); ++i) {
        res.lanes[i] = std::visit(
            [&f, &t, &res](auto x) -> Scalar {
                bool overflow = false;
                auto out = f(x, overflow);
                res.did_overflow |= overflow;
                if (t.is_float()) {
                    return static_cast<double>(out);
                }
                if (t.is_int()) {
                    return static_cast<int64_t>(out);
                }
                return static_cast<uint64_t>(out);
            },
            a.lanes[i]);
    }
    res.did_overflow |= a.did_overflow;
    res.did_sio |= a.did_sio;
    return res;
}

template<bool StrictTypeMatch, typename F>
ExprInterpreter::EvalValue ExprInterpreter::apply_binary(Type t, const EvalValue &a, const EvalValue &b, F f) {
    EvalValue res(t);
    if constexpr (StrictTypeMatch) {
        internal_assert(a.type == b.type) << "Binary Type mismatch " << a.type << " != " << b.type;
    } else {
        internal_assert(a.type.lanes() == b.type.lanes()) << "Lanes mismatch " << a.type << " != " << b.type;
    }
    for (int i = 0; i < t.lanes(); ++i) {
        res.lanes[i] = std::visit(
            [&f, &t, &res](auto x, auto y) -> Scalar {
                if constexpr (!StrictTypeMatch || std::is_same_v<decltype(x), decltype(y)>) {
                    bool overflow = false;
                    auto out = f(x, y, overflow);
                    res.did_overflow |= overflow;
                    if (t.is_float()) {
                        return static_cast<double>(out);
                    }
                    if (t.is_int()) {
                        return static_cast<int64_t>(out);
                    }
                    return static_cast<uint64_t>(out);
                } else {
                    internal_error << "Binary operator has incompatible types";
                }
            },
            a.lanes[i], b.lanes[i]);
    }
    res.did_overflow |= a.did_overflow || b.did_overflow;
    res.did_sio |= a.did_sio || b.did_sio;
    return res;
}

template<typename F>
ExprInterpreter::EvalValue ExprInterpreter::apply_cmp(Type t, const EvalValue &a, const EvalValue &b, F f) {
    EvalValue res(t);
    res.did_overflow = a.did_overflow || b.did_overflow;
    res.did_sio = a.did_sio || b.did_sio;
    internal_assert(a.type == b.type);
    for (int i = 0; i < t.lanes(); ++i) {
        res.lanes[i] = std::visit(
            [&f](auto x, auto y) -> Scalar {
                if constexpr (std::is_same_v<decltype(x), decltype(y)>) {
                    static_assert(std::is_same_v<decltype(f(x, y)), bool>);
                    bool out = f(x, y);
                    return static_cast<uint64_t>(out);
                } else {
                    internal_error << "Binary operator type mismatch";
                }
            },
            a.lanes[i], b.lanes[i]);
    }
    return res;
}

ExprInterpreter::EvalValue ExprInterpreter::eval(const Expr &e) {
    if (!e.defined()) {
        return EvalValue();
    }
    e.accept(this);
    internal_assert((int)result.lanes.size() == result.type.lanes());
    truncate(result);
    debug(2) << "Evaluated " << e << " to be " << result << "\n";
    return result;
}

void ExprInterpreter::truncate(EvalValue &v) {
    int b = v.type.bits();

    if (v.type.is_float()) {
        // Round narrow float types back to their actual precision so
        // intermediate operations do not retain extra double precision.
        if (v.type.is_bfloat()) {
            for (int j = 0; j < v.type.lanes(); j++) {
                double &x = std::get<double>(v.lanes[j]);
                double rounded = static_cast<double>(bfloat16_t(x));
                if (std::isfinite(x) && rounded != x) {
                    saw_inexact_float = true;
                }
                x = rounded;
            }
        } else if (b == 16) {
            for (int j = 0; j < v.type.lanes(); j++) {
                double &x = std::get<double>(v.lanes[j]);
                double rounded = static_cast<double>(float16_t(x));
                if (std::isfinite(x) && rounded != x) {
                    saw_inexact_float = true;
                }
                x = rounded;
            }
        } else if (b == 32) {
            for (int j = 0; j < v.type.lanes(); j++) {
                double &x = std::get<double>(v.lanes[j]);
                double rounded = static_cast<double>(static_cast<float>(x));
                if (std::isfinite(x) && rounded != x) {
                    saw_inexact_float = true;
                }
                x = rounded;
            }
        }
        for (int j = 0; j < v.type.lanes(); j++) {
            if (!std::isfinite(std::get<double>(v.lanes[j]))) {
                saw_non_finite = true;
                break;
            }
        }
        return;
    }

    // Shifts >= 64 are Undefined Behavior in C++.
    if (b >= 64) {
        return;
    }

    uint64_t mask = (1ULL << b) - 1;
    uint64_t sign_bit = 1ULL << (b - 1);

    for (int j = 0; j < v.type.lanes(); j++) {
        std::visit(
            [&](auto &x) {
                // Only apply truncation to integer variants (int64_t, uint64_t)
                if constexpr (std::is_integral_v<std::decay_t<decltype(x)>>) {
                    uint64_t u = static_cast<uint64_t>(x) & mask;

                    // If the underlying variant is signed, perform sign-extension
                    if constexpr (std::is_signed_v<std::decay_t<decltype(x)>>) {
                        if (u & sign_bit) {
                            u |= ~mask;
                        }
                    }

                    x = static_cast<std::decay_t<decltype(x)>>(u);
                }
            },
            v.lanes[j]);
    }
}

void ExprInterpreter::visit(const IntImm *op) {
    result = EvalValue(op->type);
    result.lanes[0] = (int64_t)op->value;
}

void ExprInterpreter::visit(const UIntImm *op) {
    result = EvalValue(op->type);
    result.lanes[0] = (uint64_t)op->value;
}

void ExprInterpreter::visit(const FloatImm *op) {
    result = EvalValue(op->type);
    result.lanes[0] = (double)op->value;
}

void ExprInterpreter::visit(const StringImm *op) {
    internal_error << "Cannot evaluate StringImm as a vector representation.";
}

void ExprInterpreter::visit(const Variable *op) {
    auto it = var_env.find(op->name);
    if (it != var_env.end()) {
        result = it->second;
    } else {
        internal_error << "Unbound variable in ExprInterpreter: " << op->name;
    }
}

void ExprInterpreter::visit(const Cast *op) {
    result = apply_unary(op->type, eval(op->value), [this, &op](auto x, bool &overflow) {
        if constexpr (std::is_floating_point_v<decltype(x)>) {
            if (!op->type.is_float()) {
                // Guard against C++ UB casting NaN/Inf/out-of-range float to int/uint.
                if (!std::isfinite(x) ||
                    (op->type.is_int() &&
                     (x < static_cast<double>(std::numeric_limits<int64_t>::min()) ||
                      x >= 9223372036854775808.0)) ||
                    (op->type.is_uint() &&
                     (x < 0.0 || x >= 18446744073709551616.0))) {
                    overflow = true;
                    return decltype(x){0};
                }
            }
        } else if (op->type.is_float()) {
            double d = static_cast<double>(x);
            if constexpr (std::is_signed_v<decltype(x)>) {
                if (!(d >= -0x1p63 && d < 0x1p63 && static_cast<int64_t>(d) == x)) {
                    saw_inexact_float = true;
                }
            } else {
                if (!(d >= 0.0 && d < 0x1p64 && static_cast<uint64_t>(d) == x)) {
                    saw_inexact_float = true;
                }
            }
        }
        const bool same_width_int_cast = op->value.type().is_int_or_uint() &&
                                         op->type.is_int_or_uint() &&
                                         op->value.type().bits() == op->type.bits();
        if (has_undefined_overflow(op->type) && !same_width_int_cast) {
            if (!op->type.can_represent(x)) {
                overflow = true;
            }
        }
        return x;
    });
}

namespace {

// Reinterpret operates at the bit level, and lane types can be narrower than
// a byte (e.g. UInt(1) mask vectors), so lanes aren't necessarily byte
// aligned. These helpers pack/unpack values a bit at a time (LSB first)
// instead of assuming every lane starts on a byte boundary.
void write_bits(std::vector<uint8_t> &buf, size_t bit_offset, int nbits, uint64_t value) {
    for (int b = 0; b < nbits; b++) {
        size_t bit = bit_offset + b;
        size_t byte_idx = bit / 8;
        int bit_idx = bit % 8;
        uint8_t bitval = (value >> b) & 1;
        buf[byte_idx] = (buf[byte_idx] & ~(uint8_t(1) << bit_idx)) | (bitval << bit_idx);
    }
}

uint64_t read_bits(const std::vector<uint8_t> &buf, size_t bit_offset, int nbits) {
    uint64_t value = 0;
    for (int b = 0; b < nbits; b++) {
        size_t bit = bit_offset + b;
        size_t byte_idx = bit / 8;
        int bit_idx = bit % 8;
        uint64_t bitval = (buf[byte_idx] >> bit_idx) & 1;
        value |= (bitval << b);
    }
    return value;
}

}  // namespace

void ExprInterpreter::visit(const Reinterpret *op) {
    EvalValue val = eval(op->value);
    result = EvalValue(op->type);
    result.did_overflow = val.did_overflow;
    result.did_sio = val.did_sio;

    int in_lanes = val.type.lanes();
    int in_bits = val.type.bits();

    int out_lanes = op->type.lanes();
    int out_bits = op->type.bits();

    size_t total_bits = (size_t)in_bits * in_lanes;
    internal_assert(total_bits == (size_t)out_bits * out_lanes)
        << "Reinterpret between types of different total bit width.";

    std::vector<uint8_t> buffer((total_bits + 7) / 8, 0);

    for (int j = 0; j < in_lanes; j++) {
        std::visit(
            [&](auto x) {
                if constexpr (std::is_floating_point_v<decltype(x)>) {
                    uint64_t bits = 0;
                    if (val.type.is_bfloat()) {
                        bits = bfloat16_t(x).to_bits();
                    } else if (in_bits == 16) {
                        bits = float16_t(x).to_bits();
                    } else if (in_bits == 32) {
                        float f = static_cast<float>(x);
                        std::memcpy(&bits, &f, 4);
                    } else if (in_bits == 64) {
                        std::memcpy(&bits, &x, 8);
                    } else {
                        internal_error << "Unsupported float bit width in Reinterpret input";
                    }
                    write_bits(buffer, (size_t)j * in_bits, in_bits, bits);
                } else {
                    uint64_t u = static_cast<uint64_t>(x);
                    write_bits(buffer, (size_t)j * in_bits, in_bits, u);
                }
            },
            val.lanes[j]);
    }

    for (int j = 0; j < out_lanes; j++) {
        uint64_t bits = read_bits(buffer, (size_t)j * out_bits, out_bits);
        if (op->type.is_float()) {
            if (op->type.is_bfloat()) {
                result.lanes[j] = static_cast<double>(bfloat16_t::make_from_bits(static_cast<uint16_t>(bits)));
            } else if (out_bits == 16) {
                result.lanes[j] = static_cast<double>(float16_t::make_from_bits(static_cast<uint16_t>(bits)));
            } else if (out_bits == 32) {
                float f = 0.0f;
                std::memcpy(&f, &bits, 4);
                result.lanes[j] = static_cast<double>(f);
            } else if (out_bits == 64) {
                double f = 0.0;
                std::memcpy(&f, &bits, 8);
                result.lanes[j] = f;
            } else {
                internal_error << "Unsupported float bit width in Reinterpret output";
            }
        } else if (op->type.is_int()) {
            result.lanes[j] = static_cast<int64_t>(bits);
        } else {
            result.lanes[j] = bits;
        }
    }
}

void ExprInterpreter::visit(const Add *op) {
    result = apply_binary(op->type, eval(op->a), eval(op->b), [&](auto x, auto y, bool &overflow) -> decltype(x) {
        if constexpr (std::is_floating_point_v<decltype(x)>) {
            double s = x + y;
            if (std::isfinite(s)) {
                double v = s - x;
                if ((x - (s - v)) + (y - v) != 0.0) {
                    saw_inexact_float = true;
                }
            }
            return s;
        } else if (has_undefined_overflow(op->type)) {
            int64_t r;
            overflow = !add_with_overflow(op->a.type().bits(), x, y, &r);
            return r;
        } else {
            return x + y;
        }
    });
}
void ExprInterpreter::visit(const Sub *op) {
    result = apply_binary(op->type, eval(op->a), eval(op->b), [&](auto x, auto y, bool &overflow) -> decltype(x) {
        if constexpr (std::is_floating_point_v<decltype(x)>) {
            double s = x - y;
            if (std::isfinite(s)) {
                double v = s - x;
                if ((x - (s - v)) + (-y - v) != 0.0) {
                    saw_inexact_float = true;
                }
            }
            return s;
        } else if (has_undefined_overflow(op->type)) {
            int64_t r;
            overflow = !sub_with_overflow(op->a.type().bits(), x, y, &r);
            return r;
        } else {
            return x - y;
        }
    });
}
void ExprInterpreter::visit(const Mul *op) {
    result = apply_binary(op->type, eval(op->a), eval(op->b), [&](auto x, auto y, bool &overflow) -> decltype(x) {
        if constexpr (std::is_floating_point_v<decltype(x)>) {
            double p = x * y;
            if (std::isfinite(p) && std::fma(x, y, -p) != 0.0) {
                saw_inexact_float = true;
            }
            return p;
        } else if (has_undefined_overflow(op->type)) {
            int64_t r;
            overflow = !mul_with_overflow(op->a.type().bits(), x, y, &r);
            return r;
        } else {
            return x * y;
        }
    });
}
void ExprInterpreter::visit(const Min *op) {
    // Match CodeGen_LLVM's select(a < b, a, b), which returns b when either
    // operand is NaN (unlike std::min, which returns the first operand).
    result = apply_binary(op->type, eval(op->a), eval(op->b), [](auto x, auto y, bool &) { return x < y ? x : y; });
}
void ExprInterpreter::visit(const Max *op) {
    // Match CodeGen_LLVM's select(a > b, a, b), which returns b when either
    // operand is NaN (unlike std::max, which returns the first operand).
    result = apply_binary(op->type, eval(op->a), eval(op->b), [](auto x, auto y, bool &) { return x > y ? x : y; });
}

void ExprInterpreter::visit(const EQ *op) {
    result = apply_cmp(op->type, eval(op->a), eval(op->b), [](auto x, auto y) { return x == y; });
}
void ExprInterpreter::visit(const NE *op) {
    result = apply_cmp(op->type, eval(op->a), eval(op->b), [](auto x, auto y) { return x != y; });
}
void ExprInterpreter::visit(const LT *op) {
    result = apply_cmp(op->type, eval(op->a), eval(op->b), [](auto x, auto y) { return x < y; });
}
void ExprInterpreter::visit(const LE *op) {
    result = apply_cmp(op->type, eval(op->a), eval(op->b), [](auto x, auto y) { return x <= y; });
}
void ExprInterpreter::visit(const GT *op) {
    result = apply_cmp(op->type, eval(op->a), eval(op->b), [](auto x, auto y) { return x > y; });
}
void ExprInterpreter::visit(const GE *op) {
    result = apply_cmp(op->type, eval(op->a), eval(op->b), [](auto x, auto y) { return x >= y; });
}

void ExprInterpreter::visit(const Div *op) {
    result = apply_binary(op->type, eval(op->a), eval(op->b), [this, &op](auto x, auto y, bool &overflow) {
        if constexpr (std::is_floating_point_v<decltype(x)>) {
            double q = x / y;
            if (std::isfinite(q) && std::fma(q, y, -x) != 0.0) {
                saw_inexact_float = true;
            }
            return q;
        } else if constexpr (std::is_signed_v<decltype(x)>) {
            if (y == 0) {
                return decltype(x){0};
            }
            // Prevent C++ hardware crash (SIGFPE) on INT_MIN / -1 and flag
            // overflow for no-overflow signed integer types.
            if (y == -1) {
                if (has_undefined_overflow(op->type)) {
                    const int bits = op->type.bits();
                    const int64_t type_min = (bits == 64) ?
                                                 std::numeric_limits<int64_t>::min() :
                                                 -(int64_t{1} << (bits - 1));
                    if (x == type_min) {
                        overflow = true;
                    }
                }
                return static_cast<decltype(x)>(~static_cast<uint64_t>(x) + 1);
            }

            auto q = x / y;
            auto r = x % y;

            // Euclidean division correction: if the C++ remainder is negative,
            // the quotient must shift so the remainder becomes positive.
            if (r < 0) {
                q += (y < 0) ? 1 : -1;
            }
            return q;
        } else {
            if (y == 0) return decltype(x){0};
            return x / y;
        }
    });
}

void ExprInterpreter::visit(const Mod *op) {
    result = apply_binary(op->type, eval(op->a), eval(op->b), [this, &op](auto x, auto y, bool &) {
        if constexpr (std::is_floating_point_v<decltype(x)>) {
            // Halide defines float mod via floor division: a % b = a - b * floor(a / b).
            // Avoid host FMA contraction so this matches StrictFloat IEEE rounding.
            if (op->type.bits() <= 32) {
                float fx = static_cast<float>(x);
                float fy = static_cast<float>(y);
                float fl = std::floor(fx / fy);
                volatile float prod = fy * fl;
                float r = fx - prod;
                if (std::isfinite(r) &&
                    std::fma(-static_cast<double>(fy), static_cast<double>(fl), static_cast<double>(fx)) != static_cast<double>(r)) {
                    saw_inexact_float = true;
                }
                return static_cast<double>(r);
            }
            double fl = std::floor(x / y);
            volatile double prod = y * fl;
            double r = x - prod;
            if (std::isfinite(r) && std::fma(-y, fl, x) != r) {
                saw_inexact_float = true;
            }
            return r;
        } else if constexpr (std::is_signed_v<decltype(x)>) {
            if (y == 0) return decltype(x){0};

            // Prevent C++ hardware crash (SIGFPE) on INT_MIN % -1
            if (y == -1) return decltype(x){0};

            auto r = x % y;

            // Euclidean modulo correction:
            // If the C++ remainder is negative, add the absolute value of the divisor.
            if (r < 0) {
                r += (y < 0) ? -y : y;
            }

            return r;

        } else {
            // Unsigned integers natively produce positive remainders
            // and cannot be negative.
            if (y == 0) return decltype(x){0};

            return x % y;
        }
    });
}

void ExprInterpreter::visit(const And *op) {
    EvalValue a = eval(op->a), b = eval(op->b);
    result = EvalValue(op->type);
    bool any_a_true = false;
    bool any_b_true = false;
    for (int j = 0; j < op->type.lanes(); j++) {
        bool av = std::get<uint64_t>(a.lanes[j]) != 0;
        bool bv = std::get<uint64_t>(b.lanes[j]) != 0;
        any_a_true |= av;
        any_b_true |= bv;
        result.lanes[j] = (av && bv) ? uint64_t{1} : uint64_t{0};
    }
    const bool a_needed = b.did_overflow || any_b_true;
    const bool b_needed = a.did_overflow || any_a_true;
    result.did_overflow = (a.did_overflow && a_needed) || (b.did_overflow && b_needed);
    result.did_sio = (a.did_sio && a_needed) || (b.did_sio && b_needed);
}

void ExprInterpreter::visit(const Or *op) {
    EvalValue a = eval(op->a), b = eval(op->b);
    result = EvalValue(op->type);
    bool any_a_false = false;
    bool any_b_false = false;
    for (int j = 0; j < op->type.lanes(); j++) {
        bool av = std::get<uint64_t>(a.lanes[j]) != 0;
        bool bv = std::get<uint64_t>(b.lanes[j]) != 0;
        any_a_false |= !av;
        any_b_false |= !bv;
        result.lanes[j] = (av || bv) ? uint64_t{1} : uint64_t{0};
    }
    const bool a_needed = b.did_overflow || any_b_false;
    const bool b_needed = a.did_overflow || any_a_false;
    result.did_overflow = (a.did_overflow && a_needed) || (b.did_overflow && b_needed);
    result.did_sio = (a.did_sio && a_needed) || (b.did_sio && b_needed);
}

void ExprInterpreter::visit(const Not *op) {
    result = apply_unary(op->type, eval(op->a), [](auto x, bool &) {
        if constexpr (std::is_integral_v<decltype(x)>) {
            return ~x;
        } else {
            internal_error << "Bitwise NOT on floats";
            return x;
        }
    });
}

void ExprInterpreter::visit(const Select *op) {
    EvalValue cond = eval(op->condition), t = eval(op->true_value), f = eval(op->false_value);
    result = EvalValue(op->type);
    bool any_true = false;
    bool any_false = false;
    const int cond_lanes = cond.type.lanes();
    for (int j = 0; j < op->type.lanes(); j++) {
        bool c = std::visit([](auto x) { return x != 0; }, cond.lanes[cond_lanes == 1 ? 0 : j]);
        if (c) {
            any_true = true;
            result.lanes[j] = t.lanes[j];
        } else {
            any_false = true;
            result.lanes[j] = f.lanes[j];
        }
    }
    result.did_overflow = cond.did_overflow ||
                          (any_true && t.did_overflow) ||
                          (any_false && f.did_overflow);
    result.did_sio = cond.did_sio ||
                     (any_true && t.did_sio) ||
                     (any_false && f.did_sio);
}

void ExprInterpreter::visit(const Load *op) {
    internal_error << "Load nodes are unsupported without memory mapping in ExprInterpreter.";
}

void ExprInterpreter::visit(const Let *op) {
    EvalValue val = eval(op->value);
    auto old_val = var_env.find(op->name);
    bool had_old = (old_val != var_env.end());
    EvalValue old;
    if (had_old) {
        old = old_val->second;
    }

    var_env[op->name] = val;
    result = eval(op->body);
    result.did_overflow |= val.did_overflow;
    result.did_sio |= val.did_sio;

    if (had_old) {
        var_env[op->name] = old;
    } else {
        var_env.erase(op->name);
    }
}

void ExprInterpreter::visit(const Ramp *op) {
    EvalValue base = eval(op->base), stride = eval(op->stride);
    result = EvalValue(op->type);
    result.did_overflow = base.did_overflow || stride.did_overflow;
    result.did_sio = base.did_sio || stride.did_sio;

    int n = base.type.lanes();  // The lane-width of the base and stride

    // ramp(b, s, l) = concat_vectors(b, b + s, b + 2*s, ... b + (l-1)*s)
    for (int j = 0; j < op->lanes; j++) {
        for (int k = 0; k < n; k++) {
            std::visit(
                [&](auto b, auto s) {
                    if constexpr (std::is_same_v<decltype(b), decltype(s)>) {
                        if constexpr (std::is_floating_point_v<decltype(b)>) {
                            result.lanes[j * n + k] = static_cast<double>(b + j * s);
                        } else if constexpr (std::is_signed_v<decltype(b)>) {
                            if (has_undefined_overflow(op->type)) {
                                const int bits = op->type.bits();
                                int64_t prod = 0;
                                int64_t sum = 0;
                                bool overflow = !mul_with_overflow(bits, j, s, &prod);
                                overflow |= !add_with_overflow(bits, b, prod, &sum);
                                result.did_overflow |= overflow;
                                result.lanes[j * n + k] = sum;
                            } else {
                                uint64_t res = static_cast<uint64_t>(b) +
                                               static_cast<uint64_t>(j) * static_cast<uint64_t>(s);
                                result.lanes[j * n + k] = static_cast<int64_t>(res);
                            }
                        } else {
                            result.lanes[j * n + k] = static_cast<uint64_t>(b + static_cast<uint64_t>(j) * s);
                        }
                    } else {
                        internal_error << "Ramp base and stride type mismatch";
                    }
                },
                base.lanes[k], stride.lanes[k]);
        }
    }
}

void ExprInterpreter::visit(const Broadcast *op) {
    EvalValue val = eval(op->value);
    result = EvalValue(op->type);
    result.did_overflow = val.did_overflow;
    result.did_sio = val.did_sio;
    int v_lanes = op->value.type().lanes();
    for (int j = 0; j < op->lanes; j++) {
        for (int k = 0; k < v_lanes; k++) {
            result.lanes[j * v_lanes + k] = val.lanes[k];
        }
    }
}

void ExprInterpreter::visit(const Shuffle *op) {
    std::vector<EvalValue> vecs;
    vecs.reserve(op->vectors.size());
    for (const Expr &e : op->vectors) {
        vecs.push_back(eval(e));
    }

    result = EvalValue(op->type);
    std::vector<Scalar> flat;
    for (const EvalValue &v : vecs) {
        result.did_overflow |= v.did_overflow;
        result.did_sio |= v.did_sio;
        for (int j = 0; j < v.type.lanes(); j++) {
            flat.push_back(v.lanes[j]);
        }
    }

    for (int j = 0; j < (int)op->indices.size(); j++) {
        int idx = op->indices[j];
        if (idx >= 0 && idx < (int)flat.size()) {
            result.lanes[j] = flat[idx];
        } else {
            internal_error << "Shuffle index out of bounds.";
        }
    }
}

void ExprInterpreter::visit(const VectorReduce *op) {
    EvalValue val = eval(op->value);
    result = EvalValue(op->type);
    result.did_overflow |= val.did_overflow;
    result.did_sio |= val.did_sio;
    int in_lanes = op->value.type().lanes();
    int out_lanes = op->type.lanes();
    int factor = in_lanes / out_lanes;

    bool check_overflow = has_undefined_overflow(op->type);
    int bits = op->type.bits();

    for (int j = 0; j < out_lanes; j++) {
        Scalar res = val.lanes[j * factor];
        for (int k = 1; k < factor; k++) {
            Scalar next = val.lanes[j * factor + k];
            res = std::visit(
                [&](auto a, auto b) -> Scalar {
                    if constexpr (std::is_same_v<decltype(a), decltype(b)>) {
                        switch (op->op) {
                        case VectorReduce::Add:
                            if constexpr (std::is_integral_v<decltype(a)> && std::is_signed_v<decltype(a)>) {
                                if (check_overflow) {
                                    int64_t r = 0;
                                    result.did_overflow |= !add_with_overflow(bits, a, b, &r);
                                    return r;
                                }
                                return static_cast<int64_t>(static_cast<uint64_t>(a) + static_cast<uint64_t>(b));
                            } else {
                                return a + b;
                            }
                        case VectorReduce::Mul:
                            if constexpr (std::is_integral_v<decltype(a)> && std::is_signed_v<decltype(a)>) {
                                if (check_overflow) {
                                    int64_t r = 0;
                                    result.did_overflow |= !mul_with_overflow(bits, a, b, &r);
                                    return r;
                                }
                                return static_cast<int64_t>(static_cast<uint64_t>(a) * static_cast<uint64_t>(b));
                            } else {
                                return a * b;
                            }
                        case VectorReduce::Min:
                            return a < b ? a : b;
                        case VectorReduce::Max:
                            return a > b ? a : b;
                        case VectorReduce::And:
                            if constexpr (std::is_integral_v<decltype(a)>) {
                                return a & b;
                            } else {
                                internal_error << "And on floats";
                                return a;
                            }
                        case VectorReduce::Or:
                            if constexpr (std::is_integral_v<decltype(a)>) {
                                return a | b;
                            } else {
                                internal_error << "Or on floats";
                                return a;
                            }
                        default:
                            internal_error << "Unhandled VectorReduce op";
                            return a;
                        }
                    } else {
                        internal_error << "VectorReduce type mismatch";
                        return a;
                    }
                },
                res, next);
        }

        std::visit(
            [&](auto x) {
                if (op->type.is_float()) {
                    result.lanes[j] = static_cast<double>(x);
                } else if (op->type.is_int()) {
                    result.lanes[j] = static_cast<int64_t>(x);
                } else {
                    result.lanes[j] = static_cast<uint64_t>(x);
                }
            },
            res);
    }
}

void ExprInterpreter::visit(const Call *op) {
    // Handle short-circuiting, undef, and lowered intrinsics before eagerly evaluating all args.
    if (op->is_intrinsic(Call::undef) ||
        op->is_intrinsic(Call::signed_integer_overflow) ||
        op->is_intrinsic(Call::unreachable)) {
        result = EvalValue(op->type);
        result.did_overflow = true;
        if (op->is_intrinsic(Call::signed_integer_overflow)) {
            result.did_sio = true;
        }
        if (op->is_intrinsic(Call::unreachable)) {
            saw_unreachable = true;
        }
        return;
    }
    if (op->is_intrinsic(Call::if_then_else) && op->args.size() >= 2 && op->args[0].type().is_scalar()) {
        EvalValue cond = eval(op->args[0]);
        bool c = std::visit([](auto x) { return x != 0; }, cond.lanes[0]);
        if (c) {
            result = eval(op->args[1]);
        } else if (op->args.size() >= 3) {
            result = eval(op->args[2]);
        } else {
            result = EvalValue(op->type);
        }
        result.did_overflow |= cond.did_overflow;
        result.did_sio |= cond.did_sio;
        return;
    }
    if (op->is_strict_float_intrinsic()) {
        Expr unstrict = unstrictify_float(op);
        unstrict.accept(this);
        return;
    }
    if (op->is_arithmetic_intrinsic()) {
        // Evaluate arguments first so side-conditions (e.g. overflow or
        // unreachable in an argument) are observed before lower_intrinsic
        // runs simplify() on the lowered expression, and bind them to fresh
        // variables so lower_intrinsic never simplifies arbitrary subtrees.
        std::vector<Expr> var_args;
        std::vector<std::string> names;
        var_args.reserve(op->args.size());
        names.reserve(op->args.size());
        bool arg_overflow = false;
        bool arg_sio = false;
        const size_t base_id = var_env.size();
        for (size_t i = 0; i < op->args.size(); i++) {
            EvalValue av = eval(op->args[i]);
            arg_overflow |= av.did_overflow;
            arg_sio |= av.did_sio;
            std::string name = "__ei_intrin_" + std::to_string(base_id) + "_" + std::to_string(i);
            var_env[name] = std::move(av);
            var_args.push_back(Variable::make(op->args[i].type(), name));
            names.push_back(std::move(name));
        }
        Expr synthetic = Call::make(op->type, op->name, var_args, op->call_type);
        Expr lower = lower_intrinsic(synthetic.as<Call>());
        result = eval(lower);
        result.did_overflow |= arg_overflow;
        result.did_sio |= arg_sio;
        for (const std::string &name : names) {
            var_env.erase(name);
        }
        return;
    }

    std::vector<EvalValue> args;
    args.reserve(op->args.size());
    bool any_overflow = false;
    bool any_sio = false;
    for (const Expr &e : op->args) {
        auto arg_val = eval(e);
        any_overflow |= arg_val.did_overflow;
        any_sio |= arg_val.did_sio;
        args.push_back(std::move(arg_val));
    }
    result = EvalValue(op->type);

    if (op->is_intrinsic(Call::bitwise_and)) {
        result = apply_binary(op->type, args[0], args[1], [](auto a, auto b, bool &) {
            if constexpr (std::is_integral_v<decltype(a)>) {
                return a & b;
            } else {
                internal_error << "bitwise_and on float";
                return a;
            }
        });
    } else if (op->is_intrinsic(Call::bitwise_or)) {
        result = apply_binary(op->type, args[0], args[1], [](auto a, auto b, bool &) {
            if constexpr (std::is_integral_v<decltype(a)>) {
                return a | b;
            } else {
                internal_error << "bitwise_or on float";
                return a;
            }
        });
    } else if (op->is_intrinsic(Call::bitwise_xor)) {
        result = apply_binary(op->type, args[0], args[1], [](auto a, auto b, bool &) {
            if constexpr (std::is_integral_v<decltype(a)>) {
                return a ^ b;
            } else {
                internal_error << "bitwise_xor on float";
                return a;
            }
        });
    } else if (op->is_intrinsic(Call::bitwise_not)) {
        result = apply_unary(op->type, args[0], [](auto a, bool &) {
            if constexpr (std::is_integral_v<decltype(a)>) {
                return ~a;
            } else {
                internal_error << "bitwise_not on float";
                return a;
            }
        });
    } else if (op->is_intrinsic(Call::shift_left)) {
        result = apply_binary<false>(op->type, args[0], args[1], [&op](auto a, auto b, bool &overflow) {
            if constexpr (std::is_integral_v<decltype(a)> && std::is_integral_v<decltype(b)>) {
                const int bits = op->type.bits();
                const bool out_of_range =
                    (std::is_signed_v<decltype(b)> && b < 0) ||
                    static_cast<uint64_t>(b) >= static_cast<uint64_t>(bits);
                if (out_of_range) {
                    overflow = true;
                    return decltype(a){0};
                }
                if constexpr (std::is_same_v<decltype(a), int64_t>) {
                    if (has_undefined_overflow(op->type)) {
                        int64_t shift_amount = static_cast<int64_t>(b);
                        int64_t max_val = static_cast<int64_t>((1ULL << (bits - 1 - shift_amount)) - 1);
                        int64_t min_val = -max_val - 1;
                        if (a < min_val || a > max_val) {
                            overflow = true;
                        }
                    }
                }
                return static_cast<decltype(a)>(static_cast<uint64_t>(a) << static_cast<uint64_t>(b));
            } else {
                internal_error << "shift_left on float";
                return a;
            }
        });
    } else if (op->is_intrinsic(Call::shift_right)) {
        result = apply_binary<false>(op->type, args[0], args[1], [&op](auto a, auto b, bool &overflow) {
            if constexpr (std::is_integral_v<decltype(a)> && std::is_integral_v<decltype(b)>) {
                const int bits = op->type.bits();
                const bool out_of_range =
                    (std::is_signed_v<decltype(b)> && b < 0) ||
                    static_cast<uint64_t>(b) >= static_cast<uint64_t>(bits);
                if (out_of_range) {
                    overflow = true;
                    return decltype(a){0};
                }
                return a >> b;
            } else {
                internal_error << "shift_right on float";
                return a;
            }
        });
    } else if (op->is_intrinsic(Call::abs)) {
        result = apply_unary(op->type, args[0], [](auto a, bool &) {
            if constexpr (std::is_floating_point_v<decltype(a)>) {
                return std::abs(a);
            } else if constexpr (std::is_signed_v<decltype(a)>) {
                if (a == std::numeric_limits<int64_t>::min()) {
                    return (uint64_t)(1ULL << 63);
                }
                return (uint64_t)std::abs(a);
            } else {
                return a;
            }
        });
    } else if (op->is_intrinsic(Call::bool_to_mask) || op->is_intrinsic(Call::cast_mask)) {
        result = apply_unary(op->type, args[0], [](auto a, bool &) {
            if constexpr (std::is_integral_v<decltype(a)>) {
                return a ? static_cast<decltype(a)>(-1) : 0;
            } else {
                internal_error << "mask intrinsic on float";
                return int64_t{0};
            }
        });
    } else if (op->is_intrinsic(Call::select_mask) || op->is_intrinsic({Call::if_then_else, Call::if_then_else_mask})) {
        const int cond_lanes = args[0].type.lanes();
        for (int j = 0; j < op->type.lanes(); j++) {
            bool cond = std::visit([](auto x) { return x != 0; }, args[0].lanes[cond_lanes == 1 ? 0 : j]);
            if (cond) {
                result.lanes[j] = args[1].lanes[j];
            } else if (args.size() >= 3) {
                result.lanes[j] = args[2].lanes[j];
            }
        }
    } else if (op->is_intrinsic({Call::likely, Call::likely_if_innermost})) {
        result = args[0];
    } else if (op->is_intrinsic({Call::promise_clamped, Call::unsafe_promise_clamped})) {
        internal_assert(op->args.size() == 3 &&
                        op->args[0].type() == op->type &&
                        op->args[1].type() == op->type &&
                        op->args[2].type() == op->type)
            << "Mismatched argument types in " << Expr(op);
        result = args[0];
        // Evaluating promise_clamped when its precondition (lo <= x <= hi) does
        // not hold is undefined behavior in Halide.
        for (int j = 0; j < op->type.lanes(); j++) {
            bool violated = std::visit(
                [](auto x, auto lo, auto hi) -> bool {
                    if constexpr (std::is_same_v<decltype(x), decltype(lo)> &&
                                  std::is_same_v<decltype(x), decltype(hi)>) {
                        return !(x >= lo && x <= hi);
                    }
                    return true;
                },
                args[0].lanes[j], args[1].lanes[j], args[2].lanes[j]);
            if (violated) {
                result.did_overflow = true;
                saw_unreachable = true;
                break;
            }
        }
    } else if (op->is_intrinsic({Call::return_second, Call::require})) {
        result = args[1];
    } else if (starts_with(op->name, "sin_")) {
        result = apply_unary(op->type, args[0], [](auto a, bool &) { return std::sin(a); });
    } else if (starts_with(op->name, "cos_")) {
        result = apply_unary(op->type, args[0], [](auto a, bool &) { return std::cos(a); });
    } else if (starts_with(op->name, "exp_")) {
        result = apply_unary(op->type, args[0], [](auto a, bool &) { return std::exp(a); });
    } else if (starts_with(op->name, "log_")) {
        result = apply_unary(op->type, args[0], [](auto a, bool &) { return std::log(a); });
    } else if (starts_with(op->name, "sqrt_")) {
        result = apply_unary(op->type, args[0], [](auto a, bool &) { return std::sqrt(a); });
    } else if (starts_with(op->name, "floor_")) {
        result = apply_unary(op->type, args[0], [](auto a, bool &) { return std::floor(a); });
    } else if (starts_with(op->name, "ceil_")) {
        result = apply_unary(op->type, args[0], [](auto a, bool &) { return std::ceil(a); });
    } else if (starts_with(op->name, "trunc_")) {
        result = apply_unary(op->type, args[0], [](auto a, bool &) { return std::trunc(a); });
    } else if (op->is_intrinsic(Call::round)) {
        result = apply_unary(op->type, args[0], [](auto a, bool &) { return std::nearbyint(static_cast<double>(a)); });
    } else if (op->is_intrinsic(Call::round_half_away)) {
        result = apply_unary(op->type, args[0], [](auto a, bool &) { return std::round(a); });
    } else if (starts_with(op->name, "is_finite_")) {
        result = apply_unary(op->type, args[0], [](auto a, bool &) {
            return std::isfinite(static_cast<double>(a)) ? uint64_t{1} : uint64_t{0};
        });
    } else if (starts_with(op->name, "is_inf_")) {
        result = apply_unary(op->type, args[0], [](auto a, bool &) {
            return std::isinf(static_cast<double>(a)) ? uint64_t{1} : uint64_t{0};
        });
    } else if (starts_with(op->name, "is_nan_")) {
        result = apply_unary(op->type, args[0], [](auto a, bool &) {
            return std::isnan(static_cast<double>(a)) ? uint64_t{1} : uint64_t{0};
        });
    } else if (op->is_intrinsic(Call::strict_fma)) {
        internal_assert(op->args.size() == 3);
        internal_assert(op->args[0].type().is_float());
        for (int j = 0; j < op->type.lanes(); j++) {
            result.lanes[j] = std::visit(
                [&](auto a, auto b, auto c) -> Scalar {
                    if constexpr (std::is_same_v<decltype(a), decltype(b)> && std::is_same_v<decltype(b), decltype(c)>) {
                        auto out = std::fma(a, b, c);
                        if (op->type.is_float()) {
                            return static_cast<double>(out);
                        }
                        if (op->type.is_int()) {
                            return static_cast<int64_t>(out);
                        }
                        return static_cast<uint64_t>(out);
                    } else {
                        internal_error << "Type mismatch in strict_fma";
                        return double{0};
                    }
                },
                args[0].lanes[j], args[1].lanes[j], args[2].lanes[j]);
        }
    } else if (op->is_intrinsic(Call::absd)) {
        result = apply_binary(op->type, args[0], args[1], [](auto a, auto b, bool &) {
            return a < b ? b - a : a - b;
        });
    } else if (op->is_intrinsic(Call::extract_bits)) {
        const Type in_t = op->args[0].type();
        const int in_bits = in_t.bits();
        const uint64_t in_mask = (in_bits >= 64) ? ~uint64_t{0} : ((uint64_t{1} << in_bits) - 1);
        for (int j = 0; j < op->type.lanes(); j++) {
            uint64_t src_bits = 0;
            std::visit(
                [&](auto x) {
                    if constexpr (std::is_floating_point_v<decltype(x)>) {
                        if (in_t.is_bfloat()) {
                            src_bits = bfloat16_t(x).to_bits();
                        } else if (in_bits == 16) {
                            src_bits = float16_t(x).to_bits();
                        } else if (in_bits == 32) {
                            float f = static_cast<float>(x);
                            std::memcpy(&src_bits, &f, 4);
                        } else {
                            std::memcpy(&src_bits, &x, 8);
                        }
                    } else {
                        src_bits = static_cast<uint64_t>(x) & in_mask;
                    }
                },
                args[0].lanes[j]);
            int64_t lsb = std::visit(
                [](auto x) -> int64_t { return static_cast<int64_t>(x); },
                args[1].lanes[args[1].type.lanes() == 1 ? 0 : j]);
            uint64_t extracted = 0;
            if (lsb >= 0 && lsb < in_bits) {
                extracted = src_bits >> static_cast<uint64_t>(lsb);
            } else if (lsb < 0 && -lsb < in_bits) {
                extracted = (src_bits << static_cast<uint64_t>(-lsb)) & in_mask;
            }
            if (op->type.is_int()) {
                result.lanes[j] = static_cast<int64_t>(extracted);
            } else if (op->type.is_uint()) {
                result.lanes[j] = extracted;
            } else {
                internal_error << "extract_bits to float type unhandled in ExprInterpreter";
            }
        }
    } else {
        internal_error << "Unhandled Call intrinsic / function in ExprInterpreter: " << op->name;
    }
    result.did_overflow |= any_overflow;
    result.did_sio |= any_sio;
}

}  // namespace Internal
}  // namespace Halide
