#include "ConstantBounds.h"
#include "IR.h"
#include "IROperator.h"
#include "IRPrinter.h"
#include <cmath>
#include <functional>

namespace Halide {
namespace Internal {

namespace {
ConstantInterval bounds_helper(const Expr &e,
                               Scope<ConstantInterval> &scope,
                               std::map<Expr, ConstantInterval, ExprCompare> *cache,
                               const FuncValueBounds *func_bounds) {
    internal_assert(e.defined());

    auto recurse = [&](const Expr &e) {
        return bounds_helper(e, scope, cache, func_bounds);
    };

    auto get_infinite_bounds = [&]() {
        // Compute the bounds of each IR node from the bounds of its args. Math
        // on ConstantInterval is in terms of infinite integers. For float
        // expressions, only return a bounded interval when the expression
        // provably produces an exact integer (and for float arithmetic ops,
        // lies within float_exact_integer_bounds so no rounding can occur).
        const bool is_float = e.type().is_float();
        auto float_op_bounds = [&](const ConstantInterval &a, const ConstantInterval &b,
                                   auto fn, bool must_be_exact) {
            if (is_float) {
                if (!a.is_bounded() || !b.is_bounded()) {
                    return ConstantInterval::everything();
                }
                ConstantInterval res = fn(a, b);
                if (must_be_exact && !float_exact_integer_bounds(e.type()).contains(res)) {
                    return ConstantInterval::everything();
                }
                return res;
            }
            return fn(a, b);
        };

        if (const UIntImm *op = e.as<UIntImm>()) {
            if (Int(64).can_represent(op->value)) {
                return ConstantInterval::single_point((int64_t)(op->value));
            }
        } else if (const IntImm *op = e.as<IntImm>()) {
            return ConstantInterval::single_point(op->value);
        } else if (const FloatImm *op = e.as<FloatImm>()) {
            // (double)INT64_MAX rounds to 2^63, so the upper bound is exclusive.
            if (std::isfinite(op->value) && op->value >= -0x1p63 && op->value < 0x1p63 &&
                std::floor(op->value) == op->value) {
                return ConstantInterval::single_point((int64_t)op->value);
            }
        } else if (const Variable *op = e.as<Variable>()) {
            if (const auto *in = scope.find(op->name)) {
                return *in;
            }
        } else if (const Add *op = e.as<Add>()) {
            return float_op_bounds(recurse(op->a), recurse(op->b), std::plus<>(), true);
        } else if (const Sub *op = e.as<Sub>()) {
            return float_op_bounds(recurse(op->a), recurse(op->b), std::minus<>(), true);
        } else if (const Mul *op = e.as<Mul>()) {
            return float_op_bounds(recurse(op->a), recurse(op->b), std::multiplies<>(), true);
        } else if (const Div *op = e.as<Div>(); op && !is_float) {
            return recurse(op->a) / recurse(op->b);
        } else if (const Mod *op = e.as<Mod>(); op && !is_float) {
            return recurse(op->a) % recurse(op->b);
        } else if (const Min *op = e.as<Min>()) {
            return float_op_bounds(recurse(op->a), recurse(op->b), [](const auto &a, const auto &b) { return min(a, b); }, false);
        } else if (const Max *op = e.as<Max>()) {
            return float_op_bounds(recurse(op->a), recurse(op->b), [](const auto &a, const auto &b) { return max(a, b); }, false);
        } else if (const Select *op = e.as<Select>()) {
            return ConstantInterval::make_union(recurse(op->true_value),
                                                recurse(op->false_value));
        } else if (const Cast *op = e.as<Cast>()) {
            return recurse(op->value);
        } else if (const Broadcast *op = e.as<Broadcast>()) {
            return recurse(op->value);
        } else if (const VectorReduce *op = e.as<VectorReduce>()) {
            int f = op->value.type().lanes() / op->type.lanes();
            ConstantInterval factor(f, f);
            ConstantInterval arg_bounds = recurse(op->value);
            switch (op->op) {
            case VectorReduce::Add:
                if (is_float) {
                    if (!arg_bounds.is_bounded()) {
                        return ConstantInterval::everything();
                    }
                    ConstantInterval res = arg_bounds * factor;
                    if (!float_exact_integer_bounds(e.type()).contains(res)) {
                        return ConstantInterval::everything();
                    }
                    return res;
                }
                return arg_bounds * factor;
            case VectorReduce::SaturatingAdd:
                if (!is_float) {
                    return saturating_cast(op->type, arg_bounds * factor);
                }
                break;
            case VectorReduce::Min:
            case VectorReduce::Max:
                if (is_float && !arg_bounds.is_bounded()) {
                    return ConstantInterval::everything();
                }
                return arg_bounds;
            case VectorReduce::And:
            case VectorReduce::Or:
                if (!is_float) {
                    return arg_bounds;
                }
                break;
            default:;
            }
        } else if (const Shuffle *op = e.as<Shuffle>()) {
            ConstantInterval arg_bounds = recurse(op->vectors[0]);
            for (size_t i = 1; i < op->vectors.size(); i++) {
                arg_bounds.include(recurse(op->vectors[i]));
            }
            return arg_bounds;
        } else if (const Let *op = e.as<Let>()) {
            ScopedBinding bind(scope, op->name, recurse(op->value));
            return recurse(op->body);
        } else if (const Call *op = e.as<Call>()) {
            if (op->is_intrinsic(Call::abs)) {
                ConstantInterval arg = recurse(op->args[0]);
                if (is_float && !arg.is_bounded()) {
                    return ConstantInterval::everything();
                }
                return abs(arg);
            } else if (op->is_intrinsic(Call::absd)) {
                return float_op_bounds(recurse(op->args[0]), recurse(op->args[1]), [](const auto &a, const auto &b) { return abs(a - b); }, true);
            } else if (op->is_intrinsic(Call::if_then_else) && op->args.size() == 3) {
                return ConstantInterval::make_union(recurse(op->args[1]),
                                                    recurse(op->args[2]));
            } else if (!is_float) {
                if (op->is_intrinsic(Call::count_leading_zeros) ||
                    op->is_intrinsic(Call::count_trailing_zeros)) {
                    // Conservatively just say it's the potential number of zeros in the type.
                    return ConstantInterval(0, op->args[0].type().bits());
                } else if (op->is_intrinsic(Call::halving_add)) {
                    return (recurse(op->args[0]) + recurse(op->args[1])) / 2;
                } else if (op->is_intrinsic(Call::halving_sub)) {
                    return (recurse(op->args[0]) - recurse(op->args[1])) / 2;
                } else if (op->is_intrinsic(Call::rounding_halving_add)) {
                    return (recurse(op->args[0]) + recurse(op->args[1]) + 1) / 2;
                } else if (op->is_intrinsic(Call::saturating_add)) {
                    return saturating_cast(op->type,
                                           (recurse(op->args[0]) +
                                            recurse(op->args[1])));
                } else if (op->is_intrinsic(Call::saturating_sub)) {
                    return saturating_cast(op->type,
                                           (recurse(op->args[0]) -
                                            recurse(op->args[1])));
                } else if (op->is_intrinsic({Call::widening_add, Call::widen_right_add})) {
                    return recurse(op->args[0]) + recurse(op->args[1]);
                } else if (op->is_intrinsic({Call::widening_sub, Call::widen_right_sub})) {
                    return recurse(op->args[0]) - recurse(op->args[1]);
                } else if (op->is_intrinsic({Call::widening_mul, Call::widen_right_mul})) {
                    return recurse(op->args[0]) * recurse(op->args[1]);
                } else if (op->is_intrinsic({Call::shift_right, Call::widening_shift_right})) {
                    return recurse(op->args[0]) >> recurse(op->args[1]);
                } else if (op->is_intrinsic({Call::shift_left, Call::widening_shift_left})) {
                    return recurse(op->args[0]) << recurse(op->args[1]);
                } else if (op->is_intrinsic({Call::rounding_shift_right, Call::rounding_shift_left})) {
                    ConstantInterval ca = recurse(op->args[0]);
                    ConstantInterval cb = recurse(op->args[1]);
                    if (op->is_intrinsic(Call::rounding_shift_left)) {
                        cb = -cb;
                    }
                    ConstantInterval rounding_term = 1 << (cb - 1);
                    // Note if cb is <= 0, rounding_term is zero.
                    return (ca + rounding_term) >> cb;
                } else if (op->is_intrinsic(Call::mul_shift_right)) {
                    ConstantInterval ca = recurse(op->args[0]);
                    ConstantInterval cb = recurse(op->args[1]);
                    ConstantInterval cq = recurse(op->args[2]);
                    return (ca * cb) >> cq;
                } else if (op->is_intrinsic(Call::rounding_mul_shift_right)) {
                    ConstantInterval ca = recurse(op->args[0]);
                    ConstantInterval cb = recurse(op->args[1]);
                    ConstantInterval cq = recurse(op->args[2]);
                    ConstantInterval rounding_term = 1 << (cq - 1);
                    return (ca * cb + rounding_term) >> cq;
                } else if (op->is_intrinsic(Call::bitwise_not)) {
                    // We can't do much with the other bitwise ops, but we can treat
                    // bitwise_not as an all-ones bit pattern minus the argument.
                    return recurse(make_const(e.type(), -1) - op->args[0]);
                } else if (func_bounds && op->call_type == Call::Halide && op->type.is_int_or_uint()) {
                    auto it = func_bounds->find({op->name, op->value_index});
                    if (it != func_bounds->end()) {
                        return ConstantInterval::make_intersection(
                            ConstantInterval::bounds_of_type(op->type),
                            covering_constant_interval(it->second));
                    }
                }
            }
            // If you add a new intrinsic here, also add it to the expression
            // generator in test/correctness/lossless_cast.cpp
        }

        return ConstantInterval::bounds_of_type(e.type());
    };

    auto get_typed_bounds = [&]() {
        return cast(e.type(), get_infinite_bounds());
    };

    ConstantInterval ret;
    if (cache) {
        auto [it, cache_miss] = cache->try_emplace(e);
        if (cache_miss) {
            it->second = get_typed_bounds();
        }
        ret = it->second;
    } else {
        ret = get_typed_bounds();
    }

    internal_assert((!ret.min_defined || e.type().can_represent(ret.min)) &&
                    (!ret.max_defined || e.type().can_represent(ret.max)))
        << "constant_bounds returned defined bounds that are not representable in "
        << "the type of the Expr passed in.\n Expr: " << e << "\n Bounds: " << ret;

    return ret;
}
}  // namespace

ConstantInterval float_exact_integer_bounds(Type t) {
    int significant_bits = 0;
    if (t.is_bfloat()) {
        internal_assert(t.bits() == 16) << "Unhandled bfloat width: " << t << "\n";
        significant_bits = 8;  // 7 explicit mantissa bits + 1 implicit
    } else if (t.is_float()) {
        switch (t.bits()) {
        case 16:
            significant_bits = 11;
            break;
        case 32:
            significant_bits = 24;
            break;
        case 64:
            significant_bits = 53;
            break;
        default:
            internal_error << "Unhandled float width: " << t << "\n";
        }
    } else {
        internal_error << "float_exact_integer_bounds called on non-float type: " << t << "\n";
    }
    const int64_t bound = (int64_t)1 << significant_bits;
    return ConstantInterval(-bound, bound);
}

ConstantInterval constant_integer_bounds(const Expr &e,
                                         const Scope<ConstantInterval> &scope,
                                         std::map<Expr, ConstantInterval, ExprCompare> *cache,
                                         const FuncValueBounds *func_bounds) {
    Scope<ConstantInterval> sub_scope;
    sub_scope.set_containing_scope(&scope);
    return bounds_helper(e, sub_scope, cache, func_bounds);
}

}  // namespace Internal
}  // namespace Halide
