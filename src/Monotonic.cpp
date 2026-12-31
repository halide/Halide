#include "Monotonic.h"
#include "ConstantBounds.h"
#include "IROperator.h"
#include "IRPrinter.h"
#include "IRVisitor.h"
#include "Scope.h"
#include "Simplify.h"
#include "SimplifyCorrelatedDifferences.h"
#include "Substitute.h"

namespace Halide {
namespace Internal {

std::ostream &operator<<(std::ostream &stream, const Monotonic &m) {
    switch (m) {
    case Monotonic::Constant:
        stream << "Constant";
        break;
    case Monotonic::Increasing:
        stream << "Increasing";
        break;
    case Monotonic::Decreasing:
        stream << "Decreasing";
        break;
    case Monotonic::Unknown:
        stream << "Unknown";
        break;
    }
    return stream;
}

using std::string;

namespace {

inline bool is_tag_or_promise(const Call *op) {
    return op->is_intrinsic({Call::likely, Call::likely_if_innermost,
                             Call::promise_clamped, Call::unsafe_promise_clamped});
}

inline const BaseExprNode *unwrap_tags_and_promises(const BaseExprNode *ep) {
    while (ep && ep->node_type == IRNodeType::Call) {
        const auto *c = (const Call *)(ep);
        if (!is_tag_or_promise(c)) {
            break;
        }
        ep = c->args[0].get();
    }
    return ep;
}

std::optional<int64_t> as_const_int_or_uint_node(const BaseExprNode *ep) {
    if (!ep) {
        return {};
    }
    if (ep->node_type == IRNodeType::IntImm) {
        return ((const IntImm *)(ep))->value;
    } else if (ep->node_type == IRNodeType::UIntImm) {
        uint64_t u = ((const UIntImm *)(ep))->value;
        if (u <= (uint64_t)std::numeric_limits<int64_t>::max()) {
            return (int64_t)u;
        }
    }
    return {};
}

inline Expr strip_tags_and_promises(const Expr &e) {
    if (!e.defined()) {
        return e;
    }
    switch (e.get()->node_type) {
    case IRNodeType::IntImm:
    case IRNodeType::UIntImm:
    case IRNodeType::FloatImm:
    case IRNodeType::StringImm:
    case IRNodeType::Variable:
        return e;
    default:
        return remove_likelies(remove_promises(e));
    }
}

inline bool is_constant(const ConstantInterval &x) {
    return x.is_single_point(0);
}

inline Monotonic to_monotonic(const ConstantInterval &x) {
    if (is_constant(x)) {
        return Monotonic::Constant;
    } else if (x >= 0) {
        return Monotonic::Increasing;
    } else if (x <= 0) {
        return Monotonic::Decreasing;
    } else {
        return Monotonic::Unknown;
    }
}

class DerivativeBounds {
    const string &var;
    const Scope<ConstantInterval> &parent_scope;

    // Bounds on the derivatives and values of Let-bound variables in scope.
    Scope<ConstantInterval> local_derivative_bounds, value_bounds;
    bool has_local_db = false;

    ConstantInterval eval_eq(const BaseExprNode *a, const BaseExprNode *b) {
        ConstantInterval ra = eval(a);
        ConstantInterval rb = eval(b);
        if (is_constant(ra) && is_constant(rb)) {
            return ConstantInterval::single_point(0);
        }
        // If the result is bounded, limit it to [-1, 1]. The largest
        // difference possible is flipping from true to false or false
        // to true.
        return ConstantInterval(-1, 1);
    }

    ConstantInterval eval_lt(const BaseExprNode *a, const BaseExprNode *b) {
        ConstantInterval ra = eval(a);
        ConstantInterval rb = eval(b);
        rb.include(-ra);
        // If the result is bounded, limit it to [-1, 1]. The largest
        // difference possible is flipping from true to false or false
        // to true.
        rb.min = std::min<int64_t>(std::max<int64_t>(rb.min, -1), 1);
        rb.max = std::min<int64_t>(std::max<int64_t>(rb.max, -1), 1);
        return rb;
    }

    HALIDE_NEVER_INLINE ConstantInterval eval_mul(const Mul *op) {
        if (op->type.is_scalar()) {
            ConstantInterval ra = eval(op->a.get());
            ConstantInterval rb = eval(op->b.get());

            // This is essentially the product rule: a*rb + b*ra
            // but only implemented for the case where a or b doesn't
            // depend on the var.
            if (rb.is_single_point(0)) {
                if (ra.is_single_point(0) &&
                    op->b.type().is_int_or_uint() &&
                    op->b.type().bits() < 64) {
                    return ConstantInterval::single_point(0);
                }
                return ra * constant_integer_bounds(strip_tags_and_promises(op->b));
            } else if (ra.is_single_point(0)) {
                return rb * constant_integer_bounds(strip_tags_and_promises(op->a));
            }
        }
        return ConstantInterval::everything();
    }

    HALIDE_NEVER_INLINE ConstantInterval eval_div(const Div *op) {
        if (op->type.is_scalar()) {
            const BaseExprNode *bp = unwrap_tags_and_promises(op->b.get());
            if (auto b = as_const_int_or_uint_node(bp)) {
                ConstantInterval ra = eval(op->a.get());
                // We don't just want to divide by b. For the min we want to
                // take floor division, and for the max we want to use ceil
                // division.
                if (*b == 0) {
                    return ConstantInterval::single_point(0);
                }
                if (ra.min_defined) {
                    ra.min = div_imp(ra.min, *b);
                }
                if (ra.max_defined) {
                    if (ra.max != INT64_MIN) {
                        ra.max = div_imp(ra.max - 1, *b) + 1;
                    } else {
                        ra.max_defined = false;
                        ra.max = 0;
                    }
                }
                if (*b < 0) {
                    ra = -ra;
                }
                return ra;
            }
            if (eval(bp).is_single_point(0)) {
                // The denominator doesn't depend on the var. If it's known
                // to be nonzero, the quotient moves in the same direction as
                // the numerator, or the opposite one, by at most as much.
                ConstantInterval rb = constant_integer_bounds(strip_tags_and_promises(op->b));
                bool negative = rb < 0;
                if (negative) {
                    rb = -rb;
                }
                if (rb > 0) {
                    ConstantInterval ra = eval(op->a.get());
                    ConstantInterval res = ConstantInterval::everything();
                    if (ra.min_defined) {
                        res.min_defined = true;
                        res.min = std::min<int64_t>(div_imp(ra.min, rb.min), 0);
                    }
                    if (ra.max_defined && ra.max != INT64_MIN) {
                        res.max_defined = true;
                        res.max = std::max<int64_t>(div_imp(ra.max - 1, rb.min) + 1, 0);
                    }
                    if (negative) {
                        res = -res;
                    }
                    return res;
                }
            }
        }
        return ConstantInterval::everything();
    }

    HALIDE_NEVER_INLINE ConstantInterval eval_select(const Select *op) {
        // The result is the unified bounds, added to the "bump" that happens
        // when switching from true to false.
        if (op->type.is_scalar()) {
            ConstantInterval rcond = eval(op->condition.get());
            ConstantInterval res = eval(op->true_value.get());
            res.include(eval(op->false_value.get()));

            // If the condition is not constant, we hit a "bump" when the condition changes value.
            if (!is_constant(rcond)) {
                Expr bump = simplify(strip_tags_and_promises(op->true_value) -
                                     strip_tags_and_promises(op->false_value));
                bump = bound_correlated_differences(bump);
                ConstantInterval bump_bounds = constant_integer_bounds(bump, value_bounds);
                res += rcond * bump_bounds;
            }
            return res;
        }
        return ConstantInterval::everything();
    }

    HALIDE_NEVER_INLINE ConstantInterval eval_let(const Let *op) {
        ConstantInterval rv = eval(op->value.get());
        Expr v = bound_correlated_differences(strip_tags_and_promises(op->value));
        ScopedBinding<ConstantInterval> vb_binding(value_bounds, op->name,
                                                   constant_integer_bounds(v, value_bounds));
        if (is_constant(rv)) {
            // No point pushing it if it's constant w.r.t the var,
            // because unknown variables are treated as constant.
            return eval(op->body.get());
        }
        if (!has_local_db) {
            local_derivative_bounds.set_containing_scope(&parent_scope);
            has_local_db = true;
        }
        ScopedBinding<ConstantInterval> db_binding(local_derivative_bounds, op->name, rv);
        return eval(op->body.get());
    }

    HALIDE_NEVER_INLINE ConstantInterval eval_call(const Call *op) {
        // Handle likely / promise_clamped tags directly without copying the tree.
        if (is_tag_or_promise(op)) {
            return eval(op->args[0].get());
        }

        if (op->is_intrinsic(Call::return_second)) {
            return eval(op->args.back().get());
        }

        if (op->is_intrinsic(Call::saturating_cast)) {
            ConstantInterval r = eval(op->args[0].get());
            r.include(0);
            return r;
        }

        if (op->is_intrinsic(Call::require)) {
            // require() returns the value of the second arg in all non-failure cases
            return eval(op->args[1].get());
        }

        if (!op->is_pure()) {
            // Even with constant args, the result could vary from one loop iteration to the next.
            return ConstantInterval::everything();
        }

        for (const auto &arg : op->args) {
            if (!is_constant(eval(arg.get()))) {
                // One of the args is not constant.
                return ConstantInterval::everything();
            }
        }
        return ConstantInterval::single_point(0);
    }

public:
    DerivativeBounds(const std::string &v, const Scope<ConstantInterval> &parent)
        : var(v), parent_scope(parent) {
    }

    ConstantInterval eval(const BaseExprNode *ep) {
        if (!ep) {
            return ConstantInterval::everything();
        }
        switch (ep->node_type) {
        case IRNodeType::IntImm:
        case IRNodeType::UIntImm:
        case IRNodeType::FloatImm:
        case IRNodeType::StringImm:
            return ConstantInterval::single_point(0);
        case IRNodeType::Variable: {
            const auto *op = (const Variable *)(ep);
            if (op->name == var) {
                return ConstantInterval::single_point(1);
            }
            if (has_local_db) {
                if (const auto *r = local_derivative_bounds.find(op->name)) {
                    return *r;
                }
            } else if (parent_scope.size() != 0) {
                if (const auto *r = parent_scope.find(op->name)) {
                    return *r;
                }
            }
            return ConstantInterval::single_point(0);
        }
        case IRNodeType::Cast: {
            const auto *op = (const Cast *)(ep);
            ConstantInterval r = eval(op->value.get());
            if (op->type.can_represent(op->value.type())) {
                return r;
            }
            if (op->value.type().bits() >= 32 && op->type.bits() >= 32) {
                return r;
            }
            if (!is_constant(r)) {
                return ConstantInterval::everything();
            }
            return r;
        }
        case IRNodeType::Reinterpret:
            return ConstantInterval::everything();
        case IRNodeType::Add: {
            const auto *op = (const Add *)(ep);
            ConstantInterval ra = eval(op->a.get());
            ConstantInterval rb = eval(op->b.get());
            rb += ra;
            return rb;
        }
        case IRNodeType::Sub: {
            const auto *op = (const Sub *)(ep);
            ConstantInterval rb = eval(op->b.get());
            ConstantInterval ra = eval(op->a.get());
            ra -= rb;
            return ra;
        }
        case IRNodeType::Mul:
            return eval_mul((const Mul *)(ep));
        case IRNodeType::Div:
            return eval_div((const Div *)(ep));
        case IRNodeType::Mod:
            return ConstantInterval::everything();
        case IRNodeType::Min: {
            const auto *op = (const Min *)(ep);
            ConstantInterval ra = eval(op->a.get());
            ConstantInterval rb = eval(op->b.get());
            rb.include(ra);
            return rb;
        }
        case IRNodeType::Max: {
            const auto *op = (const Max *)(ep);
            ConstantInterval ra = eval(op->a.get());
            ConstantInterval rb = eval(op->b.get());
            rb.include(ra);
            return rb;
        }
        case IRNodeType::EQ: {
            const auto *op = (const EQ *)(ep);
            return eval_eq(op->a.get(), op->b.get());
        }
        case IRNodeType::NE: {
            const auto *op = (const NE *)(ep);
            return eval_eq(op->a.get(), op->b.get());
        }
        case IRNodeType::LT: {
            const auto *op = (const LT *)(ep);
            return eval_lt(op->a.get(), op->b.get());
        }
        case IRNodeType::LE: {
            const auto *op = (const LE *)(ep);
            return eval_lt(op->a.get(), op->b.get());
        }
        case IRNodeType::GT: {
            const auto *op = (const GT *)(ep);
            return eval_lt(op->b.get(), op->a.get());
        }
        case IRNodeType::GE: {
            const auto *op = (const GE *)(ep);
            return eval_lt(op->b.get(), op->a.get());
        }
        case IRNodeType::And: {
            const auto *op = (const And *)(ep);
            ConstantInterval ra = eval(op->a.get());
            ConstantInterval rb = eval(op->b.get());
            rb.include(ra);
            return rb;
        }
        case IRNodeType::Or: {
            const auto *op = (const Or *)(ep);
            ConstantInterval ra = eval(op->a.get());
            ConstantInterval rb = eval(op->b.get());
            rb.include(ra);
            return rb;
        }
        case IRNodeType::Not:
            return -eval(((const Not *)(ep))->a.get());
        case IRNodeType::Select:
            return eval_select((const Select *)(ep));
        case IRNodeType::Load: {
            ConstantInterval r = eval(((const Load *)(ep))->index.get());
            if (!is_constant(r)) {
                return ConstantInterval::everything();
            }
            return r;
        }
        case IRNodeType::Ramp: {
            const auto *op = (const Ramp *)(ep);
            Expr equiv = op->base + Variable::make(op->base.type(), unique_name('t')) * op->stride;
            return eval(equiv.get());
        }
        case IRNodeType::Broadcast:
            return eval(((const Broadcast *)(ep))->value.get());
        case IRNodeType::Call:
            return eval_call((const Call *)(ep));
        case IRNodeType::Let:
            return eval_let((const Let *)(ep));
        case IRNodeType::Shuffle: {
            const auto *op = (const Shuffle *)(ep);
            for (const auto &v : op->vectors) {
                if (!is_constant(eval(v.get()))) {
                    return ConstantInterval::everything();
                }
            }
            return ConstantInterval::single_point(0);
        }
        case IRNodeType::VectorReduce: {
            const auto *op = (const VectorReduce *)(ep);
            ConstantInterval r = eval(op->value.get());
            switch (op->op) {
            case VectorReduce::Add:
            case VectorReduce::SaturatingAdd:
                r *= op->value.type().lanes() / op->type.lanes();
                break;
            case VectorReduce::Min:
            case VectorReduce::Max:
                break;
            case VectorReduce::Mul:
            case VectorReduce::And:
            case VectorReduce::Or:
                if (!is_constant(r)) {
                    return ConstantInterval::everything();
                }
                break;
            }
            return r;
        }
        default:
            internal_error << "Monotonic of statement\n";
            return ConstantInterval::everything();
        }
    }
};

}  // namespace

ConstantInterval derivative_bounds(const Expr &e, const std::string &var, const Scope<ConstantInterval> &scope) {
    if (!e.defined()) {
        return ConstantInterval::everything();
    }
    DerivativeBounds m(var, scope);
    return m.eval(e.get());
}

Monotonic is_monotonic(const Expr &e, const std::string &var, const Scope<ConstantInterval> &scope) {
    if (!e.defined()) {
        return Monotonic::Unknown;
    }
    return to_monotonic(derivative_bounds(e, var, scope));
}

}  // namespace Internal
}  // namespace Halide
