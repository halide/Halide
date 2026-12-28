#include "Solve.h"

#include "CSE.h"
#include "ConciseCasts.h"
#include "ExprUsesVar.h"
#include "IREquality.h"
#include "IRMutator.h"
#include "Simplify.h"
#include "Substitute.h"

namespace Halide {
namespace Internal {

using std::map;
using std::pair;
using std::string;

namespace {

// Returns true iff t is an integral type where overflow is undefined
bool no_overflow_int(Type t) {
    return t.is_int() && t.bits() >= 32;
}

/** A mutator that moves all instances of a free variable as far left
 * and as far outermost as possible. See the test cases at the bottom
 * of this file.
 *
 * This mutator substitutes in lets. This means two things:
 * 1) The mutate method must cache partial results
 * 2) Users of this had better immediately run
 * common-subexpression-elimination. Fortunately this isn't a
 * public class, so the only user is in this file.
 */
class SolveExpression : public IRMutator {
public:
    SolveExpression(const string &v, const Scope<Expr> &es)
        : var(v), external_scope(es) {
    }

    using IRMutator::mutate;

    Expr mutate(const Expr &e) override {
        if (auto iter = cache.find(e); iter != cache.end()) {
            // Cache hit.
            auto [new_e, e_uses_var, e_failed] = iter->second;
            uses_var |= e_uses_var;
            failed |= e_failed;
            debug(4) << "(Hit) Rewrote " << e << " -> " << new_e << " (" << uses_var << ")\n";
            return new_e;
        }

        // Not in the cache, call the base class version.
        debug(4) << "Mutating " << e << " (" << uses_var << ", " << failed << ")\n";
        CacheEntry entry = mutate_with_state<IRMutator>(e);
        cache[e] = entry;
        debug(4) << "(Miss) Rewrote " << e << " -> " << entry.expr << " (" << uses_var << ", " << failed << ")\n";
        return entry.expr;
    }

    // Has the solve failed.
    bool failed = false;

protected:
    // The variable we're solving for.
    string var;

    // Whether or not the just-mutated expression uses the variable.
    bool uses_var = false;

    // A cache of mutated results. Fortunately the mutator is
    // stateless, so we can cache everything.
    struct CacheEntry {
        Expr expr;
        bool uses_var, failed;
    };
    map<Expr, CacheEntry, ExprCompare> cache;

    // Internal lets. Already mutated.
    Scope<CacheEntry> scope;

    // External lets.
    const Scope<Expr> &external_scope;

    // Flip the top-level comparison or logical operator of a boolean expression
    // to negate it WITHOUT calling the full Halide simplifier.
    //
    // Why not just simplify(!e)?  simplify() may apply arithmetic rewrites
    // (e.g., x + y == x  →  y == 0) that go beyond a simple negation and
    // transform the condition in ways the solver hasn't processed yet.
    // We only need to push the "!" one level deep — the solver will handle
    // the rest when it processes the resulting condition.
    static Expr shallow_negate_cond(const Expr &e) {
        if (const LT *op = e.as<LT>()) {
            return GE::make(op->a, op->b);
        }
        if (const LE *op = e.as<LE>()) {
            return GT::make(op->a, op->b);
        }
        if (const GT *op = e.as<GT>()) {
            return LE::make(op->a, op->b);
        }
        if (const GE *op = e.as<GE>()) {
            return LT::make(op->a, op->b);
        }
        if (const EQ *op = e.as<EQ>()) {
            return NE::make(op->a, op->b);
        }
        if (const NE *op = e.as<NE>()) {
            return EQ::make(op->a, op->b);
        }
        if (const Not *op = e.as<Not>()) {
            return op->a;
        }
        return Not::make(e);
    }

    // Return the negative of an expr. Does some eager simplification
    // to avoid injecting pointless -1s.
    Expr negate(const Expr &e) {
        internal_assert(!e.type().is_uint()) << "Negating unsigned is not legal\n";
        const Mul *mul = e.as<Mul>();
        if (mul && is_const(mul->b)) {
            return mul->a * simplify(-1 * mul->b);
        } else {
            return e * -1;
        }
    }

    // The invariant here is that for all the nodes we peephole
    // recognize in each visitor, recursively calling mutate has
    // already moved the part that contains the variable to the left,
    // so the right of the subexpression can be considered a
    // constant. The mutator must preserve this property or set the
    // flag "failed" to true.
    using IRMutator::visit;

    // Admit defeat. Isolated in a method for ease of debugging.
    Expr fail(const Expr &e) {
        debug(3) << "Failed to solve: " << e << "\n";
        failed = true;
        return Expr();
    }

    // Mutate a subexpression under a reset use/fail state. Return the
    // mutated result and the local use/fail state while also updating
    // the global use/fail state.
    template<typename Base = SolveExpression>
    CacheEntry mutate_with_state(const Expr &e) {
        auto entry = [&]() -> CacheEntry {
            ScopedValue<bool> old_uses_var(uses_var, false);
            ScopedValue<bool> old_failed(failed, false);
            const Expr new_e = Base::mutate(e);
            return {new_e, uses_var, failed};
        }();
        uses_var |= entry.uses_var;
        failed |= entry.failed;
        return entry;
    }

    Expr visit(const Add *op) override {
        auto [a, a_uses_var, a_failed] = mutate_with_state(op->a);
        auto [b, b_uses_var, b_failed] = mutate_with_state(op->b);

        if (b_uses_var && !a_uses_var) {
            std::swap(a, b);
            std::swap(a_uses_var, b_uses_var);
            std::swap(a_failed, b_failed);
        }

        const Add *add_a = a.as<Add>();
        const Add *add_b = b.as<Add>();
        const Sub *sub_a = a.as<Sub>();
        const Sub *sub_b = b.as<Sub>();
        const Mul *mul_a = a.as<Mul>();
        const Mul *mul_b = b.as<Mul>();
        const Div *div_a = a.as<Div>();
        const Div *div_b = b.as<Div>();

        Expr expr;

        if (a_uses_var && !b_uses_var) {
            if (sub_a && !a_failed) {
                // (f(x) - a) + b -> f(x) + (b - a)
                expr = mutate(sub_a->a + (b - sub_a->b));
            } else if (add_a && !a_failed) {
                // (f(x) + a) + b -> f(x) + (a + b)
                expr = mutate(add_a->a + (add_a->b + b));
            }
        } else if (a_uses_var && b_uses_var) {
            if (equal(a, b)) {
                // Use Mul::make + make_const rather than operator*(Expr, int)
                // because the latter rejects constants that don't fit in a's
                // type (e.g. `2` in UInt(1)). make_const truncates modulo the
                // width, so `UInt(1) * 2` becomes `UInt(1) * 0`, which is
                // the correct modular result of `a + a` for UInt(1).
                expr = mutate(Mul::make(a, make_const(a.type(), 2)));
            } else if (add_a && !a_failed) {
                // (f(x) + a) + g(x) -> (f(x) + g(x)) + a
                expr = mutate((add_a->a + b) + add_a->b);
            } else if (add_b && !b_failed) {
                // f(x) + (g(x) + a) -> (f(x) + g(x)) + a
                expr = mutate((a + add_b->a) + add_b->b);
            } else if (sub_a && !a_failed) {
                // (f(x) - a) + g(x) -> (f(x) + g(x)) - a
                expr = mutate((sub_a->a + b) - sub_a->b);
            } else if (sub_b && !b_failed) {
                // f(x) + (g(x) - a) -> (f(x) + g(x)) - a
                expr = mutate((a + sub_b->a) - sub_b->b);
            } else if (mul_a && mul_b && equal(mul_a->a, mul_b->a)) {
                // f(x)*a + f(x)*b -> f(x)*(a + b)
                expr = mutate(mul_a->a * (mul_a->b + mul_b->b));
            } else if (mul_a && mul_b && equal(mul_a->b, mul_b->b)) {
                // f(x)*a + g(x)*a -> (f(x) + g(x))*a;
                expr = mutate(mul_a->a + mul_b->a) * mul_a->b;
            } else if (mul_a && equal(mul_a->a, b)) {
                // f(x)*a + f(x) -> f(x) * (a + 1)
                expr = mutate(b * (mul_a->b + 1));
            } else if (mul_b && equal(mul_b->a, a)) {
                // f(x) + f(x)*a -> f(x) * (a + 1)
                expr = mutate(a * (mul_b->b + 1));
            } else if (div_a && !a_failed && no_overflow_int(op->type) && can_prove(div_a->b != 0)) {
                // f(x)/a + g(x) -> (f(x) + g(x) * a) / a
                // Only valid when multiplication and division don't wrap:
                // under modular arithmetic g(x)*a can overflow and the
                // rewrite changes the value. Gated to Int(32)+. Also require
                // a to be nonzero because div-by-zero is defined to return zero.
                expr = mutate((div_a->a + b * div_a->b) / div_a->b);
            } else if (div_b && !b_failed && no_overflow_int(op->type) && can_prove(div_b->b != 0)) {
                // f(x) + g(x)/b -> (f(x) * b + g(x)) / b
                // Same overflow and div-by-zero concerns as above.
                expr = mutate((a * div_b->b + div_b->a) / div_b->b);
            } else {
                expr = fail(a + b);
            }
        } else {
            // Do some constant-folding
            if (is_const(a) && is_const(b)) {
                expr = simplify(a + b);
            }
        }

        if (!expr.defined()) {
            // Adding zero is a no-op. This comes up when terms cancel, or when
            // a negation arrives here written as (0 - f(x)).
            if (is_const_zero(b)) {
                expr = a;
            } else if (is_const_zero(a)) {
                expr = b;
            }
        }

        if (!expr.defined()) {
            if (a.same_as(op->a) && b.same_as(op->b)) {
                expr = op;
            } else {
                expr = a + b;
            }
        }
        return expr;
    }

    Expr visit(const Sub *op) override {
        bool old_failed = failed;

        auto [a, a_uses_var, a_failed] = mutate_with_state(op->a);
        auto [b, b_uses_var, b_failed] = mutate_with_state(op->b);

        const Add *add_a = a.as<Add>();
        const Add *add_b = b.as<Add>();
        const Sub *sub_a = a.as<Sub>();
        const Sub *sub_b = b.as<Sub>();
        const Mul *mul_a = a.as<Mul>();
        const Mul *mul_b = b.as<Mul>();
        const Div *div_a = a.as<Div>();

        Expr expr;

        if (a_uses_var && !b_uses_var) {
            if (sub_a && !a_failed) {
                // (f(x) - a) - b -> f(x) - (a + b)
                expr = mutate(sub_a->a - (sub_a->b + b));
            } else if (add_a && !a_failed) {
                // (f(x) + a) - b -> f(x) + (a - b)
                expr = mutate(add_a->a + (add_a->b - b));
            }
        } else if (b_uses_var && !a_uses_var) {
            if (op->type.is_uint()) {
                if (sub_b && b_failed) {
                    // a - (b - f(x)) -> f(x) + (a - b)
                    failed = old_failed || a_failed;
                    expr = mutate(sub_b->b + (a - sub_b->a));
                } else {
                    // Negating unsigned is not legal
                    expr = fail(a - b);
                }
            } else if (sub_b && !b_failed) {
                // a - (f(x) - b) -> -f(x) + (a + b)
                expr = mutate(negate(sub_b->a) + (a + sub_b->b));
            } else if (add_b && !b_failed) {
                // a - (f(x) + b) -> -f(x) + (a - b)
                expr = mutate(negate(add_b->a) + (a - add_b->b));
            } else {
                expr = mutate(negate(b) + a);
            }
        } else if (a_uses_var && b_uses_var) {
            if (add_a && !a_failed) {
                // (f(x) + a) - g(x) -> (f(x) - g(x)) + a
                expr = mutate(add_a->a - b + add_a->b);
            } else if (add_b && !b_failed) {
                // f(x) - (g(x) + a) -> (f(x) - g(x)) - a
                expr = mutate(a - add_b->a - add_b->b);
            } else if (sub_a && !a_failed) {
                // (f(x) - a) - g(x) -> (f(x) - g(x)) - a
                expr = mutate(sub_a->a - b - sub_a->b);
            } else if (sub_b && !b_failed) {
                // f(x) - (g(x) - a) -> (f(x) - g(x)) + a
                expr = mutate(a - sub_b->a + sub_b->b);
            } else if (mul_a && mul_b && equal(mul_a->a, mul_b->a)) {
                // f(x)*a - f(x)*b -> f(x)*(a - b)
                expr = mutate(mul_a->a * (mul_a->b - mul_b->b));
            } else if (mul_a && mul_b && equal(mul_a->b, mul_b->b)) {
                // f(x)*a - g(x)*a -> (f(x) - g(x))*a;
                expr = mutate((mul_a->a - mul_b->a) * mul_a->b);
            } else if (mul_a && equal(mul_a->a, b)) {
                // f(x)*a - f(x) -> f(x) * (a - 1)
                expr = mutate(b * (mul_a->b - 1));
            } else if (mul_b && equal(mul_b->a, a)) {
                // f(x) - f(x)*a -> f(x) * (1 - a)
                expr = mutate(a * (make_one(a.type()) - mul_b->b));
            } else if (div_a && !a_failed && no_overflow_int(op->type) && can_prove(div_a->b != 0)) {
                // f(x)/a - g(x) -> (f(x) - g(x) * a) / a
                // Same overflow and div-by-zero concerns as the Add case above.
                expr = mutate((div_a->a - b * div_a->b) / div_a->b);
            } else {
                expr = fail(a - b);
            }
        } else {
            // Do some constant-folding
            if (is_const(a) && is_const(b)) {
                expr = simplify(a - b);
            }
        }

        if (!expr.defined()) {
            if (a.same_as(op->a) && b.same_as(op->b)) {
                expr = op;
            } else {
                expr = a - b;
            }
        }
        return expr;
    }

    Expr visit(const Mul *op) override {
        auto [a, a_uses_var, a_failed] = mutate_with_state(op->a);
        internal_assert(!is_const(op->a) || !a_uses_var) << op->a << ", " << uses_var << "\n";

        auto [b, b_uses_var, b_failed] = mutate_with_state(op->b);

        if (b_uses_var && !a_uses_var) {
            std::swap(a, b);
            std::swap(a_uses_var, b_uses_var);
            std::swap(a_failed, b_failed);
        }

        const Add *add_a = a.as<Add>();
        const Sub *sub_a = a.as<Sub>();
        const Mul *mul_a = a.as<Mul>();

        Expr expr;
        if (a_uses_var && !b_uses_var) {
            if (add_a && !a_failed) {
                // (f(x) + a) * b -> f(x) * b + a * b
                expr = mutate(add_a->a * b + add_a->b * b);
            } else if (sub_a && !a_failed) {
                // (f(x) - a) * b -> f(x) * b - a * b
                expr = mutate(sub_a->a * b - sub_a->b * b);
            } else if (mul_a && !a_failed) {
                // (f(x) * a) * b -> f(x) * (a * b)
                expr = mutate(mul_a->a * (mul_a->b * b));
            }
        } else if (a_uses_var && b_uses_var) {
            // It's a quadratic. We could continue but this is
            // unlikely to ever occur. Code will be added here as
            // these cases actually pop up.
            expr = fail(a * b);
        } else if (is_const(a) && is_const(b)) {
            // Do some constant-folding
            expr = simplify(a * b);
            internal_assert(!uses_var && !a_uses_var && !b_uses_var);
        }

        if (!expr.defined()) {
            if (a.same_as(op->a) && b.same_as(op->b)) {
                expr = op;
            } else {
                expr = a * b;
            }
        }

        return expr;
    }

    Expr visit(const Div *op) override {
        auto [a, a_uses_var, a_failed] = mutate_with_state(op->a);
        internal_assert(!is_const(op->a) || !a_uses_var)
            << op->a << ", " << uses_var << "\n";

        // Don't use structured bindings because `b` is captured in a lambda below.
        // Capturing a structured binding is a C++20 extension, and this code should
        // be fixed upon upgrading to C++20.
        const auto b_result = mutate_with_state(op->b);
        Expr b = b_result.expr;
        bool b_uses_var = b_result.uses_var;

        const Add *add_a = a.as<Add>();
        const Sub *sub_a = a.as<Sub>();
        const Mul *mul_a = a.as<Mul>();
        Expr expr;
        if (a_uses_var && !b_uses_var && no_overflow_int(op->type)) {
            // Distributing division across +/-/* is only sound for
            // non-wrapping integers. These rewrites use exact divisibility
            // checks (reduce_expr_modulo, b/c*c == b) that have no float
            // analog, and narrower / unsigned integer types can wrap.
            auto ib = as_const_int(b);
            auto is_multiple_of_b = [&](const Expr &e) {
                if (ib && op->type.is_scalar()) {
                    int64_t r = 0;
                    return reduce_expr_modulo(e, *ib, &r) && r == 0;
                } else {
                    return can_prove(e / b * b == e);
                }
            };
            if (add_a && !a_failed &&
                is_multiple_of_b(add_a->a)) {
                // (f(x) + a) / b -> f(x) / b + a / b
                expr = mutate(simplify(add_a->a / b) + add_a->b / b);
            } else if (sub_a && !a_failed &&
                       is_multiple_of_b(sub_a->a) &&
                       is_multiple_of_b(sub_a->b)) {
                // (f(x) - a) / b -> f(x) / b - a / b
                // Both f(x) and a must be multiples of b. For floor division,
                // (k*b - a)/b = k - ceil(a/b), which differs from k - a/b
                // unless a is also a multiple of b.
                expr = mutate(simplify(sub_a->a / b) - sub_a->b / b);
            } else if (mul_a && !a_failed && is_multiple_of_b(mul_a->b)) {
                // (f(x) * a) / b -> f(x) * (a / b)
                expr = mutate(mul_a->a * (mul_a->b / b));
            }
        } else if (is_const(a) && is_const(b)) {
            // Do some constant-folding
            expr = simplify(a / b);
            internal_assert(!uses_var && !a_uses_var && !b_uses_var);
        }
        if (!expr.defined()) {
            if (a.same_as(op->a) && b.same_as(op->b)) {
                expr = op;
            } else {
                expr = a / b;
            }
        }
        return expr;
    }

    Expr visit(const Call *op) override {
        // Ignore intrinsics that shouldn't affect the results.
        if (Call::as_tag(op)) {
            return mutate(op->args[0]);
        }
        if (op->is_intrinsic({Call::absd, Call::bitwise_and, Call::bitwise_or,
                              Call::bitwise_xor, Call::halving_add, Call::rounding_halving_add,
                              Call::saturating_add, Call::widening_add, Call::widening_mul})) {
            // It's a commutative intrinsic. We won't try to lift uses of the
            // var out of the call, but we will reorder the args if it would
            // help.
            internal_assert(op->args.size() == 2);
            auto [a, a_uses_var, a_failed] = mutate_with_state(op->args[0]);
            auto [b, b_uses_var, b_failed] = mutate_with_state(op->args[1]);

            failed |= a_uses_var && b_uses_var;

            if (b_uses_var && !a_uses_var) {
                return Call::make(op->type, op->name, {b, a}, op->call_type);
            }
            if (a.same_as(op->args[0]) && b.same_as(op->args[1])) {
                return op;
            }
            return Call::make(op->type, op->name, {a, b}, op->call_type);
        }
        return IRMutator::visit(op);
    }

    template<typename T, typename Other>
    Expr visit_min_max_op(const T *op) {
        auto [a, a_uses_var, a_failed] = mutate_with_state(op->a);
        auto [b, b_uses_var, b_failed] = mutate_with_state(op->b);

        if (b_uses_var && !a_uses_var) {
            std::swap(a, b);
            std::swap(a_uses_var, b_uses_var);
            std::swap(a_failed, b_failed);
        }

        const Add *add_a = a.template as<Add>();
        const Add *add_b = b.template as<Add>();
        const Sub *sub_a = a.template as<Sub>();
        const Sub *sub_b = b.template as<Sub>();
        const Mul *mul_a = a.template as<Mul>();
        const Mul *mul_b = b.template as<Mul>();
        const T *t_a = a.template as<T>();
        const T *t_b = b.template as<T>();

        Expr expr;

        if (a_uses_var && !b_uses_var) {
            if (t_a && !a_failed) {
                // op(op(f(x), a), b) -> op(f(x), op(a, b))
                expr = mutate(T::make(t_a->a, T::make(t_a->b, b)));
            }
        } else if (a_uses_var && b_uses_var) {
            if (equal(a, b)) {
                // op(f(x), f(x)) -> f(x)
                expr = a;
            } else if (t_a && !a_failed) {
                // op(op(f(x), a), g(x)) -> op(op(f(x), g(x)), a)
                expr = mutate(T::make(T::make(t_a->a, b), t_a->b));
            } else if (t_b && !b_failed) {
                // op(f(x), op(g(x), a)) -> op(op(f(x), g(x)), a)
                expr = mutate(T::make(T::make(a, t_b->a), t_b->b));
            } else if (!no_overflow_int(op->type)) {
                // Early exit before arithmetic rearrangement rules, which
                // are only valid when values can't wrap.
                expr = fail(T::make(a, b));
            } else if (add_a && add_b && equal(add_a->a, add_b->a)) {
                // op(f(x) + a, f(x) + b) -> f(x) + op(a, b)
                expr = mutate(add_a->a + T::make(add_a->b, add_b->b));
            } else if (add_a && add_b && equal(add_a->b, add_b->b)) {
                // op(f(x) + a, g(x) + a) -> op(f(x), g(x)) + a;
                expr = mutate(T::make(add_a->a, add_b->a)) + add_a->b;
            } else if (add_a && equal(add_a->a, b)) {
                // op(f(x) + a, f(x)) -> f(x) + op(a, 0)
                expr = mutate(b + T::make(add_a->b, make_zero(op->type)));
            } else if (add_b && equal(add_b->a, a)) {
                // op(f(x), f(x) + a) -> f(x) + op(a, 0)
                expr = mutate(a + T::make(add_b->b, make_zero(op->type)));
            } else if (sub_a && sub_b && equal(sub_a->a, sub_b->a)) {
                // min(f(x) - a, f(x) - b) -> f(x) - max(a, b)
                expr = mutate(sub_a->a - Other::make(sub_a->b, sub_b->b));
            } else if (sub_a && add_b && equal(sub_a->a, add_b->a)) {
                // min(f(x) - a, f(x) + b) -> f(x) + min(0 - a, b)
                expr = mutate(sub_a->a + T::make(make_zero(op->type) - sub_a->b, add_b->b));
            } else if (add_a && sub_b && equal(add_a->a, sub_b->a)) {
                // min(f(x) + a, f(x) - b) -> f(x) + min(a, 0 - b)
                expr = mutate(add_a->a + T::make(add_a->b, make_zero(op->type) - sub_b->b));
            } else if (sub_a && sub_b && equal(sub_a->b, sub_b->b)) {
                // op(f(x) - a, g(x) - a) -> op(f(x), g(x)) - a
                expr = mutate(T::make(sub_a->a, sub_b->a)) - sub_a->b;
            } else if (sub_a && equal(sub_a->a, b)) {
                // op(f(x) - a, f(x)) -> f(x) - op(a, 0)
                expr = mutate(b - Other::make(sub_a->b, make_zero(op->type)));
            } else if (sub_b && equal(sub_b->a, a)) {
                // op(f(x), f(x) - a) -> f(x) - op(a, 0)
                expr = mutate(a - Other::make(sub_b->b, make_zero(op->type)));
            } else if (mul_a && mul_b && equal(mul_a->b, mul_b->b) && is_positive_const(mul_a->b)) {
                // Positive a: min(f(x)*a, g(x)*a) -> min(f(x), g(x))*a
                //             max(f(x)*a, g(x)*a) -> max(f(x), g(x))*a
                expr = mutate(T::make(mul_a->a, mul_b->a)) * mul_a->b;
            } else if (mul_a && mul_b && equal(mul_a->b, mul_b->b) && is_negative_const(mul_a->b)) {
                // Negative a: min(f(x)*a, g(x)*a) -> max(f(x), g(x))*a
                expr = mutate(Other::make(mul_a->a, mul_b->a)) * mul_a->b;
            } else {
                expr = fail(T::make(a, b));
            }
        } else {
            // Do some constant-folding
            if (is_const(a) && is_const(b)) {
                expr = simplify(T::make(a, b));
            }
        }

        if (!expr.defined()) {
            if (a.same_as(op->a) && b.same_as(op->b)) {
                expr = op;
            } else {
                expr = T::make(a, b);
            }
        }
        return expr;
    }

    Expr visit(const Min *op) override {
        return visit_min_max_op<Min, Max>(op);
    }

    Expr visit(const Max *op) override {
        return visit_min_max_op<Max, Min>(op);
    }

    template<typename T>
    Expr visit_and_or_op(const T *op) {
        auto [a, a_uses_var, a_failed] = mutate_with_state(op->a);
        auto [b, b_uses_var, b_failed] = mutate_with_state(op->b);

        if (b_uses_var && !a_uses_var) {
            std::swap(a, b);
            std::swap(a_uses_var, b_uses_var);
            std::swap(a_failed, b_failed);
        }

        const T *t_a = a.template as<T>();
        const T *t_b = b.template as<T>();

        Expr expr;

        if (a_uses_var && !b_uses_var) {
            if (t_a && !a_failed) {
                // op(op(f(x), a), b) -> op(f(x), op(a, b))
                expr = mutate(T::make(t_a->a, T::make(t_a->b, b)));
            }
        } else if (a_uses_var && b_uses_var) {
            if (equal(a, b)) {
                // op(f(x), f(x)) -> f(x)
                expr = a;
            } else if (t_a && !a_failed) {
                // op(op(f(x), a), g(x)) -> op(op(f(x), g(x)), a)
                expr = mutate(T::make(T::make(t_a->a, b), t_a->b));
            } else if (t_b && !b_failed) {
                // op(f(x), op(g(x), a)) -> op(op(f(x), g(x)), a)
                expr = mutate(T::make(T::make(a, t_b->a), t_b->b));
            } else {
                expr = fail(T::make(a, b));
            }
        } else {
            // Do some constant-folding
            if (is_const(a) && is_const(b)) {
                expr = simplify(T::make(a, b));
            }
        }

        if (!expr.defined()) {
            if (a.same_as(op->a) && b.same_as(op->b)) {
                expr = op;
            } else {
                expr = T::make(a, b);
            }
        }
        return expr;
    }

    Expr visit(const Or *op) override {
        return visit_and_or_op(op);
    }

    Expr visit(const And *op) override {
        return visit_and_or_op(op);
    }

    template<typename Cmp, typename Opp>
    Expr visit_cmp(const Cmp *op) {
        auto [a, a_uses_var, a_failed] = mutate_with_state(op->a);
        auto [b, b_uses_var, b_failed] = mutate_with_state(op->b);

        if (b_uses_var && !a_uses_var) {
            return mutate(Opp::make(b, a));
        }

        const Add *add_a = a.template as<Add>();
        const Sub *sub_a = a.template as<Sub>();
        const Mul *mul_a = a.template as<Mul>();
        const Div *div_a = a.template as<Div>();

        bool is_eq = Expr(op).as<EQ>() != nullptr;
        bool is_ne = Expr(op).as<NE>() != nullptr;
        bool is_lt = Expr(op).as<LT>() != nullptr;
        bool is_le = Expr(op).as<LE>() != nullptr;
        bool is_ge = Expr(op).as<GE>() != nullptr;
        bool is_gt = Expr(op).as<GT>() != nullptr;

        Expr expr;

        if (a_uses_var && !b_uses_var) {
            // We have f(x) < y. Try to unwrap f(x).
            //
            // Several of these rewrites rearrange the comparison by adding
            // or subtracting on both sides. For types that wrap (unsigned and
            // narrow signed), ordering comparisons flip under wrap even though
            // equality is preserved. So gate on no_overflow_int for
            // LT/LE/GT/GE, but allow EQ/NE (modular arithmetic preserves
            // equality).
            const bool safe_to_rearrange = no_overflow_int(a.type()) || is_eq || is_ne;
            if (add_a && !a_failed && safe_to_rearrange) {
                // f(x) + b < c -> f(x) < c - b
                expr = mutate(Cmp::make(add_a->a, (b - add_a->b)));
            } else if (sub_a && !a_failed && safe_to_rearrange) {
                // f(x) - b < c -> f(x) < c + b
                expr = mutate(Cmp::make(sub_a->a, (b + sub_a->b)));
            } else if (mul_a) {
                if (a.type().is_float()) {
                    if (is_positive_const(mul_a->b)) {
                        // f(x) * pos_c cmp b -> f(x) cmp b/pos_c
                        expr = mutate(Cmp::make(mul_a->a, (b / mul_a->b)));
                    } else if (is_negative_const(mul_a->b)) {
                        // f(x) * neg_c cmp b -> f(x) opp b/neg_c
                        expr = mutate(Opp::make(mul_a->a, (b / mul_a->b)));
                    } else if ((is_eq || is_ne) && can_prove(mul_a->b != 0)) {
                        // f(x) * b == c -> f(x) == c/b, only when b != 0.
                        // If b could be zero, x*0 == 0 is always true but
                        // x == 0/0 (NaN) is always false, so the rewrite is unsound.
                        expr = mutate(Cmp::make(mul_a->a, (b / mul_a->b)));
                    }
                } else if (is_const(mul_a->b, -1)) {
                    expr = mutate(Opp::make(mul_a->a, make_zero(b.type()) - b));
                } else if (is_const(mul_a->b, 0)) {
                    expr = mutate(Cmp::make(make_zero(b.type()), b));
                } else if (is_negative_const(mul_a->b) && no_overflow_int(a.type())) {
                    // Restrict to no_overflow_int types: for narrow signed types
                    // (int8, int16), negate(INT_MIN) overflows back to INT_MIN,
                    // which would create an infinite flip cycle (GT <-> LT) since the
                    // negated multiplier is still negative after the rewrite.
                    expr = mutate(Opp::make(mul_a->a * negate(mul_a->b), negate(b)));
                } else if (is_positive_const(mul_a->b) && no_overflow_int(a.type())) {
                    // The rewrites below divide by mul_a->b, so require
                    // it to be a nonzero constant of known sign.
                    // no_overflow_int also rules out unsigned and narrow
                    // signed types, for which `a*c == b <=> a == b/c &&
                    // b%c == 0` fails under modular arithmetic (consider
                    // uint8 with c = 3, b = 7: the rewrite misses the
                    // solutions that arise from wrap).
                    Expr div = Div::make(b, mul_a->b);
                    Expr rem = Mod::make(b, mul_a->b);
                    if (is_eq) {
                        // f(x) * c == b -> f(x) == b/c && b%c == 0
                        expr = mutate((mul_a->a == div) && (rem == 0));
                    } else if (is_ne) {
                        // f(x) * c != b -> f(x) != b/c || b%c != 0
                        expr = mutate((mul_a->a != div) || (rem != 0));
                    } else if (is_le) {
                        expr = mutate(mul_a->a <= div);
                    } else if (is_lt) {
                        expr = mutate(mul_a->a <= (b - 1) / mul_a->b);
                    } else if (is_gt) {
                        expr = mutate(mul_a->a > div);
                    } else if (is_ge) {
                        expr = mutate(mul_a->a > (b - 1) / mul_a->b);
                    }
                }
            } else if (div_a) {
                if (a.type().is_float()) {
                    if (is_positive_const(div_a->b)) {
                        expr = mutate(Cmp::make(div_a->a, b * div_a->b));
                    } else if (is_negative_const(div_a->b)) {
                        expr = mutate(Opp::make(div_a->a, b * div_a->b));
                    }
                } else if (no_overflow_int(a.type())) {
                    if (is_eq || is_ne) {
                        // Can't do anything with this
                    } else if (is_negative_const(div_a->b)) {
                        // It shouldn't have been unsigned since the is_negative_const
                        // check is true, but put an assertion anyway.
                        internal_assert(!a.type().is_uint()) << "Negating unsigned is not legal\n";
                        // With Euclidean division, (a/(-b)) == -(a/b)
                        expr = mutate(Cmp::make(negate(div_a->a / negate(div_a->b)), b));
                    } else if (is_positive_const(div_a->b)) {
                        if (is_lt) {
                            // f(x) / b < c  <==>  f(x) < c * b
                            expr = mutate(div_a->a < b * div_a->b);
                        } else if (is_le) {
                            // f(x) / b <= c  <==>  f(x) < (c + 1) * b
                            expr = mutate(div_a->a < (b + 1) * div_a->b);
                        } else if (is_gt) {
                            // f(x) / b > c  <==>  f(x) >= (c + 1) * b
                            expr = mutate(div_a->a >= (b + 1) * div_a->b);
                        } else if (is_ge) {
                            // f(x) / b >= c  <==>  f(x) >= c * b
                            expr = mutate(div_a->a >= b * div_a->b);
                        }
                    }
                }
            }
        } else if (a_uses_var && b_uses_var && no_overflow_int(a.type())) {
            // Convert to f(x) - g(x) == 0 and let the subtract mutator clean up.
            // Only safe if the type is not subject to overflow.
            expr = mutate(Cmp::make(a - b, make_zero(a.type())));
        }

        if (!expr.defined()) {
            if (a.same_as(op->a) && b.same_as(op->b)) {
                expr = op;
            } else {
                expr = Cmp::make(a, b);
            }
        }
        return expr;
    }

    Expr visit(const LT *op) override {
        return visit_cmp<LT, GT>(op);
    }

    Expr visit(const LE *op) override {
        return visit_cmp<LE, GE>(op);
    }

    Expr visit(const GE *op) override {
        return visit_cmp<GE, LE>(op);
    }

    Expr visit(const GT *op) override {
        return visit_cmp<GT, LT>(op);
    }

    Expr visit(const EQ *op) override {
        return visit_cmp<EQ, EQ>(op);
    }

    Expr visit(const NE *op) override {
        return visit_cmp<NE, NE>(op);
    }

    Expr visit(const Variable *op) override {
        if (op->name == var) {
            uses_var = true;
            return op;
        }
        if (const CacheEntry *e = scope.find(op->name)) {
            uses_var |= e->uses_var;
            failed |= e->failed;
            return e->expr;
        }
        if (const Expr *e = external_scope.find(op->name)) {
            // Expressions in the external scope haven't been solved
            // yet. This will either pull its solution from the cache,
            // or solve it and then put it into the cache.
            return mutate(*e);
        }
        return op;
    }

    Expr visit(const Let *op) override {
        CacheEntry entry = [&] {
            ScopedValue<bool> save_uses_var(uses_var);
            ScopedValue<bool> save_failed(failed);
            return mutate_with_state(op->value);
        }();
        ScopedBinding<CacheEntry> bind(scope, op->name, entry);
        return mutate(op->body);
    }

    Expr visit(const Select *op) override {
        auto [true_value, true_uses_var, true_failed] = mutate_with_state(op->true_value);
        auto [false_value, false_uses_var, false_failed] = mutate_with_state(op->false_value);

        Expr condition = op->condition;

        // select(cond, a, x) ~> select(!cond, x, a)
        // Use shallow_negate_cond rather than simplify(!condition): simplify()
        // may apply arithmetic rewrites beyond the negation (e.g., x + y == x → y == 0)
        // that transform the condition in ways the solver hasn't processed yet.
        // We only need to flip the top-level operator; the solver handles the rest.
        if (!true_uses_var && false_uses_var) {
            condition = shallow_negate_cond(condition);
            std::swap(true_value, false_value);
        }

        auto [c, condition_uses_var, condition_failed] = mutate_with_state(condition);
        condition = c;

        // If two or more of the children use the var, we failed to fully solve the expression.
        int total_used = (true_uses_var ? 1 : 0) + (false_uses_var ? 1 : 0) + (condition_uses_var ? 1 : 0);
        failed |= total_used > 1;

        return Select::make(condition, true_value, false_value);
    }
};

class SolveForInterval : public IRVisitor {
    // The var we're solving for
    const string &var;

    // Whether we're trying to make the condition true or false
    bool target = true;

    // Whether we want an outer bound or an inner bound
    bool outer;

    // Track lets expressions. Initially empty.
    Scope<Expr> scope;

    // Lazily populated with solved intervals for boolean sub-expressions.
    map<pair<string, bool>, Interval> solved_vars;

    // Has this expression already been rearranged by solve_expression?
    bool already_solved = false;

    using IRVisitor::visit;

    void fail() {
        if (outer) {
            // If we're looking for an outer bound, then return an infinite interval.
            result = Interval::everything();
        } else {
            // If we're looking for an inner bound, return an empty interval
            result = Interval::nothing();
        }
    }

    void visit(const UIntImm *op) override {
        internal_assert(op->type.is_bool());
        if ((op->value && target) ||
            (!op->value && !target)) {
            result = Interval::everything();
        } else if ((!op->value && target) ||
                   (op->value && !target)) {
            result = Interval::nothing();
        } else {
            fail();
        }
    }

    Interval interval_union(Interval ia, Interval ib) const {
        if (outer) {
            // The regular union is already conservative in the right direction
            return Interval::make_union(ia, ib);
        } else {
            // If we can prove there's overlap, we can still use the regular union
            Interval intersection = Interval::make_intersection(ia, ib);
            if (!intersection.is_empty() &&
                (!intersection.is_bounded() ||
                 can_prove(intersection.min <= intersection.max))) {
                return Interval::make_union(ia, ib);
            } else {
                // Just take one of the two sides
                if (ia.is_empty()) {
                    return ib;
                } else {
                    return ia;
                }
            }
        }
    }

    void visit(const And *op) override {
        op->a.accept(this);
        Interval ia = result;
        op->b.accept(this);
        Interval ib = result;
        if (target) {
            debug(3) << "And intersecting: " << Expr(op) << "\n"
                     << "  " << ia.min << " " << ia.max << "\n"
                     << "  " << ib.min << " " << ib.max << "\n";
            result = Interval::make_intersection(ia, ib);
        } else {
            debug(3) << "And union:" << Expr(op) << "\n"
                     << "  " << ia.min << " " << ia.max << "\n"
                     << "  " << ib.min << " " << ib.max << "\n";
            result = interval_union(ia, ib);
        }
    }

    void visit(const Or *op) override {
        op->a.accept(this);
        Interval ia = result;
        op->b.accept(this);
        Interval ib = result;
        if (!target) {
            debug(3) << "Or intersecting:" << Expr(op) << "\n"
                     << "  " << ia.min << " " << ia.max << "\n"
                     << "  " << ib.min << " " << ib.max << "\n";
            result = Interval::make_intersection(ia, ib);
        } else {
            debug(3) << "Or union:" << Expr(op) << "\n"
                     << "  " << ia.min << " " << ia.max << "\n"
                     << "  " << ib.min << " " << ib.max << "\n";
            result = interval_union(ia, ib);
        }
    }

    void visit(const Select *op) override {
        // Select can apply to bools
        internal_assert(op->type.is_bool());
        Expr equiv = (op->condition && op->true_value) || (!op->condition && op->false_value);
        equiv.accept(this);
    }

    void visit(const Min *op) override {
        // min of bools is a logical And. These arise from
        // and_condition_over_domain and the simplifier. Treat it as such so
        // that Not distributes correctly (otherwise !min(a, b) is mis-solved).
        internal_assert(op->type.is_bool());
        Expr equiv = op->a && op->b;
        equiv.accept(this);
    }

    void visit(const Max *op) override {
        // max of bools is a logical Or.
        internal_assert(op->type.is_bool());
        Expr equiv = op->a || op->b;
        equiv.accept(this);
    }

    void visit(const Not *op) override {
        target = !target;
        op->a.accept(this);
        target = !target;
    }

    void visit(const Let *op) override {
        internal_assert(op->type.is_bool());
        // If it's a bool, we might need to know the intervals over
        // which it's definitely or definitely false. We'll do this
        // lazily and populate a map. See the Variable visitor.
        bool uses_var = expr_uses_var(op->value, var) || expr_uses_vars(op->value, scope);
        if (uses_var) {
            scope.push(op->name, op->value);
        }
        op->body.accept(this);
        if (uses_var) {
            scope.pop(op->name);
        }
        if (result.has_lower_bound() && expr_uses_var(result.min, op->name)) {
            result.min = op->with(op->value, result.min);
        }
        if (result.has_upper_bound() && expr_uses_var(result.max, op->name)) {
            result.max = op->with(op->value, result.max);
        }
    }

    void visit(const Variable *op) override {
        internal_assert(op->type.is_bool());
        if (const Expr *e = scope.find(op->name)) {
            pair<string, bool> key = {op->name, target};
            auto it = solved_vars.find(key);
            if (it != solved_vars.end()) {
                result = it->second;
            } else {
                e->accept(this);
                solved_vars[key] = result;
            }
        } else {
            fail();
        }
    }

    // When decomposing expressions, we may end up with a condition
    // that doesn't depend on the variable (directly or via scoped lets).
    // In these cases, we still need to return a sensible interval, e.g. in
    // `x <= 16 && -1 <= 16`, the second condition should return everything,
    // rather than fail, and the rule for && will intersect the LHS with
    // everything, leaving the LHS as the final result.
    bool try_solve_invariant(const Expr &cond) {
        if (expr_uses_var(cond, var, scope)) {
            return false;
        }
        // Respect the polarity we're solving for: under a negation we want
        // the region where the condition is false.
        if (can_prove(cond)) {
            result = target ? Interval::everything() : Interval::nothing();
        } else if (can_prove(!cond)) {
            result = target ? Interval::nothing() : Interval::everything();
        } else {
            fail();
        }
        return true;
    }

    void visit(const LT *lt) override {
        if (try_solve_invariant(lt)) {
            return;
        }
        if (lt->a.type().is_bool()) {
            // Boolean (A < B) <=> (!A && B)
            (!lt->a && lt->b).accept(this);
            return;
        }
        if (!no_overflow_int(lt->a.type())) {
            // Rewriting a < b to a <= b - 1 is unsound for types that wrap
            // (unsigned and narrow signed) and for floating-point types.
            fail();
            return;
        }
        if (auto b = as_const_int(lt->b); b && lt->a.type().is_min(*b)) {
            // a < INT_MIN is always false, and b - 1 would overflow.
            result = target ? Interval::nothing() : Interval::everything();
            return;
        }
        // Normalize to le
        Expr cond = lt->a <= (lt->b - 1);
        cond.accept(this);
    }

    void visit(const GT *gt) override {
        if (try_solve_invariant(gt)) {
            return;
        }
        if (gt->a.type().is_bool()) {
            // Boolean (A > B) <=> (A && !B)
            (gt->a && !gt->b).accept(this);
            return;
        }
        if (!no_overflow_int(gt->a.type())) {
            // Rewriting a > b to a >= b + 1 is unsound for types that wrap
            // (unsigned and narrow signed) and for floating-point types.
            fail();
            return;
        }
        if (auto b = as_const_int(gt->b); b && gt->a.type().is_max(*b)) {
            // a > INT_MAX is always false, and b + 1 would overflow.
            result = target ? Interval::nothing() : Interval::everything();
            return;
        }
        // Normalize to ge
        Expr cond = gt->a >= (gt->b + 1);
        cond.accept(this);
    }

    // The LE and GE visitors, when applied to min and max nodes,
    // expand into larger expressions that duplicate each term. This
    // can create combinatorially large expressions to solve. The part
    // of each expression that depends on the variable is fixed, there
    // are just many different right-hand-sides. If we solve the
    // expressions once for a symbolic RHS, we can cache and reuse
    // that solution over and over, taming the exponential beast.
    std::map<Expr, Interval, IRDeepCompare> cache_f, cache_t;

    // Solve an expression, or set result to the previously found solution.
    void cached_solve(const Expr &cond) {
        auto &cache = target ? cache_t : cache_f;
        auto it = cache.find(cond);
        if (it == cache.end()) {
            // Cache miss
            already_solved = false;
            cond.accept(this);
            already_solved = true;
            cache[cond] = result;
        } else {
            // Cache hit
            result = it->second;
        }
    }

    void visit(const LE *le) override {
        static string b_name = unique_name('b');
        static string c_name = unique_name('c');

        if (try_solve_invariant(le)) {
            return;
        }
        if (le->a.type().is_bool()) {
            // Boolean (A <= B) <=> (!A || B)
            (!le->a || le->b).accept(this);
            return;
        }
        if (!no_overflow_int(le->a.type())) {
            fail();
            return;
        }

        const Variable *v = le->a.as<Variable>();
        if (!already_solved) {
            SolverResult solved = solve_expression(le, var, scope);
            if (!solved.fully_solved) {
                // solve_expression failed; try direct max/min decomposition.
                if (const Max *max_fallback = le->a.as<Max>()) {
                    // max(a, b) <= c <==> a <= c && b <= c
                    (max_fallback->a <= le->b && max_fallback->b <= le->b).accept(this);
                } else if (const Min *min_fallback = le->a.as<Min>()) {
                    // min(a, b) <= c <==> a <= c || b <= c
                    (min_fallback->a <= le->b || min_fallback->b <= le->b).accept(this);
                } else if (const Min *min_b = le->b.as<Min>()) {
                    // c <= min(a, b) <==> c <= a && c <= b
                    (le->a <= min_b->a && le->a <= min_b->b).accept(this);
                } else if (const Max *max_b = le->b.as<Max>()) {
                    // c <= max(a, b) <==> c <= a || c <= b
                    (le->a <= max_b->a || le->a <= max_b->b).accept(this);
                } else if (const Mul *mul_fallback = le->a.as<Mul>()) {
                    // max/min(a, b) * pos_c <= rhs <==> a*pos_c <= rhs [&&/||] b*pos_c <= rhs
                    const Max *mxf = mul_fallback->a.as<Max>();
                    const Min *mnf = mul_fallback->a.as<Min>();
                    Expr factor = mul_fallback->b;
                    if (!mxf && !mnf) {
                        mxf = mul_fallback->b.as<Max>();
                        mnf = mul_fallback->b.as<Min>();
                        factor = mul_fallback->a;
                    }
                    if (mxf && is_positive_const(factor)) {
                        // max(a, b) * pos_c <= rhs <==> a*pos_c <= rhs && b*pos_c <= rhs
                        (mxf->a * factor <= le->b && mxf->b * factor <= le->b).accept(this);
                    } else if (mnf && is_positive_const(factor)) {
                        // min(a, b) * pos_c <= rhs <==> a*pos_c <= rhs || b*pos_c <= rhs
                        (mnf->a * factor <= le->b || mnf->b * factor <= le->b).accept(this);
                    } else {
                        fail();
                    }
                } else {
                    fail();
                }
            } else {
                already_solved = true;
                solved.result.accept(this);
                already_solved = false;
            }
        } else if (v && v->name == var) {
            if (target) {
                result = Interval(Interval::neg_inf(), le->b);
            } else if (auto b = as_const_int(le->b); b && le->a.type().is_max(*b)) {
                result = Interval::nothing();
            } else {
                result = Interval(le->b + 1, Interval::pos_inf());
            }
        } else if (const Max *max_a = le->a.as<Max>()) {
            // Rewrite (max(a, b) <= c) <==> (a <= c && (b <= c || a >= b))
            Expr a = max_a->a, b = max_a->b, c = le->b;

            // To avoid exponential behaviour, make b and c abstract
            // variables, and see if we've solved something like this
            // before...
            Expr b_var = Variable::make(b.type(), b_name);
            Expr c_var = Variable::make(c.type(), c_name);
            cached_solve((a <= c_var) && (b_var <= c_var || a >= b_var));
            if (result.has_lower_bound()) {
                result.min = graph_substitute(b_name, b, result.min);
                result.min = graph_substitute(c_name, c, result.min);
            }
            if (result.has_upper_bound()) {
                result.max = graph_substitute(b_name, b, result.max);
                result.max = graph_substitute(c_name, c, result.max);
            }
        } else if (const Min *min_a = le->a.as<Min>()) {
            // Rewrite (min(a, b) <= c) <==> (a <= c || (b <= c && a >= b))
            Expr a = min_a->a, b = min_a->b, c = le->b;
            Expr b_var = Variable::make(b.type(), b_name);
            Expr c_var = Variable::make(c.type(), c_name);
            cached_solve((a <= c_var) || (b_var <= c_var && a >= b_var));
            if (result.has_lower_bound()) {
                result.min = graph_substitute(b_name, b, result.min);
                result.min = graph_substitute(c_name, c, result.min);
            }
            if (result.has_upper_bound()) {
                result.max = graph_substitute(b_name, b, result.max);
                result.max = graph_substitute(c_name, c, result.max);
            }
        } else {
            fail();
        }
    }

    void visit(const GE *ge) override {
        static string b_name = unique_name('b');
        static string c_name = unique_name('c');

        if (try_solve_invariant(ge)) {
            return;
        }
        if (ge->a.type().is_bool()) {
            // Boolean (A >= B) <=> (A || !B)
            (ge->a || !ge->b).accept(this);
            return;
        }
        if (!no_overflow_int(ge->a.type())) {
            fail();
            return;
        }

        const Variable *v = ge->a.as<Variable>();
        if (!already_solved) {
            SolverResult solved = solve_expression(ge, var, scope);
            if (!solved.fully_solved) {
                // solve_expression failed; try direct max/min decomposition.
                if (const Max *max_fallback = ge->a.as<Max>()) {
                    // max(a, b) >= c <==> a >= c || b >= c
                    (max_fallback->a >= ge->b || max_fallback->b >= ge->b).accept(this);
                } else if (const Min *min_fallback = ge->a.as<Min>()) {
                    // min(a, b) >= c <==> a >= c && b >= c
                    (min_fallback->a >= ge->b && min_fallback->b >= ge->b).accept(this);
                } else if (const Min *min_b = ge->b.as<Min>()) {
                    // c >= min(a, b) <==> c >= a || c >= b
                    (ge->a >= min_b->a || ge->a >= min_b->b).accept(this);
                } else if (const Max *max_b = ge->b.as<Max>()) {
                    // c >= max(a, b) <==> c >= a && c >= b
                    (ge->a >= max_b->a && ge->a >= max_b->b).accept(this);
                } else if (const Mul *mul_fallback = ge->a.as<Mul>()) {
                    // max/min(a, b) * pos_c >= rhs <==> a*pos_c >= rhs [||/&&] b*pos_c >= rhs
                    const Max *mxf = mul_fallback->a.as<Max>();
                    const Min *mnf = mul_fallback->a.as<Min>();
                    Expr factor = mul_fallback->b;
                    if (!mxf && !mnf) {
                        mxf = mul_fallback->b.as<Max>();
                        mnf = mul_fallback->b.as<Min>();
                        factor = mul_fallback->a;
                    }
                    if (mxf && is_positive_const(factor)) {
                        // max(a, b) * pos_c >= rhs <==> a*pos_c >= rhs || b*pos_c >= rhs
                        (mxf->a * factor >= ge->b || mxf->b * factor >= ge->b).accept(this);
                    } else if (mnf && is_positive_const(factor)) {
                        // min(a, b) * pos_c >= rhs <==> a*pos_c >= rhs && b*pos_c >= rhs
                        (mnf->a * factor >= ge->b && mnf->b * factor >= ge->b).accept(this);
                    } else {
                        fail();
                    }
                } else {
                    fail();
                }
            } else {
                already_solved = true;
                solved.result.accept(this);
                already_solved = false;
            }
        } else if (v && v->name == var) {
            if (target) {
                result = Interval(ge->b, Interval::pos_inf());
            } else if (auto b = as_const_int(ge->b); b && ge->a.type().is_min(*b)) {
                result = Interval::nothing();
            } else {
                result = Interval(Interval::neg_inf(), ge->b - 1);
            }
        } else if (const Max *max_a = ge->a.as<Max>()) {
            // Rewrite (max(a, b) >= c) <==> (a >= c || (b >= c && a <= b))
            // Also allow re-solving the new equations.
            Expr a = max_a->a, b = max_a->b, c = ge->b;
            Expr b_var = Variable::make(b.type(), b_name);
            Expr c_var = Variable::make(c.type(), c_name);
            cached_solve((a >= c_var) || (b_var >= c_var && a <= b_var));
            if (result.has_lower_bound()) {
                result.min = graph_substitute(b_name, b, result.min);
                result.min = graph_substitute(c_name, c, result.min);
            }
            if (result.has_upper_bound()) {
                result.max = graph_substitute(b_name, b, result.max);
                result.max = graph_substitute(c_name, c, result.max);
            }
        } else if (const Min *min_a = ge->a.as<Min>()) {
            // Rewrite (min(a, b) >= c) <==> (a >= c && (b >= c || a <= b))
            Expr a = min_a->a, b = min_a->b, c = ge->b;
            Expr b_var = Variable::make(b.type(), b_name);
            Expr c_var = Variable::make(c.type(), c_name);
            cached_solve((a >= c_var) && (b_var >= c_var || a <= b_var));
            if (result.has_lower_bound()) {
                result.min = graph_substitute(b_name, b, result.min);
                result.min = graph_substitute(c_name, c, result.min);
            }
            if (result.has_upper_bound()) {
                result.max = graph_substitute(b_name, b, result.max);
                result.max = graph_substitute(c_name, c, result.max);
            }
        } else {
            fail();
        }
    }

    void visit(const EQ *op) override {
        if (try_solve_invariant(op)) {
            return;
        }
        Expr cond;
        if (op->a.type().is_bool()) {
            internal_assert(op->a.type().is_bool() == op->b.type().is_bool());
            // Boolean (A == B) <=> (A and B) || (~A and ~B)
            cond = (op->a && op->b) || (!op->a && !op->b);
        } else {
            // Normalize to le and ge
            cond = (op->a <= op->b) && (op->a >= op->b);
        }
        cond.accept(this);
    }

    void visit(const NE *op) override {
        if (try_solve_invariant(op)) {
            return;
        }
        Expr cond;
        if (op->a.type().is_bool()) {
            internal_assert(op->a.type().is_bool() == op->b.type().is_bool());
            // Boolean (A != B) <=> (A and ~B) || (~A and B)
            cond = (op->a && !op->b) || (!op->a && op->b);
        } else {
            // Normalize to lt and gt
            cond = (op->a < op->b) || (op->a > op->b);
        }
        cond.accept(this);
    }

    // Other unhandled sources of bools. Override every remaining Expr node
    // so IRVisitor's default traversal never visits children and clobbers
    // `result` (e.g. for uint1 arithmetic like `uint1(x) + true`).
    void visit(const IntImm *op) override {
        fail();
    }

    void visit(const FloatImm *op) override {
        fail();
    }

    void visit(const StringImm *op) override {
        fail();
    }

    void visit(const Broadcast *op) override {
        fail();
    }

    void visit(const Ramp *op) override {
        fail();
    }

    void visit(const Cast *op) override {
        fail();
    }

    void visit(const Reinterpret *op) override {
        fail();
    }

    void visit(const Add *op) override {
        fail();
    }

    void visit(const Sub *op) override {
        fail();
    }

    void visit(const Mul *op) override {
        fail();
    }

    void visit(const Div *op) override {
        fail();
    }

    void visit(const Mod *op) override {
        fail();
    }

    void visit(const Load *op) override {
        fail();
    }

    void visit(const Call *op) override {
        fail();
    }

    void visit(const Shuffle *op) override {
        fail();
    }

    void visit(const VectorReduce *op) override {
        fail();
    }

public:
    Interval result;

    SolveForInterval(const string &v, bool o)
        : var(v), outer(o) {
    }
};

}  // Anonymous namespace

SolverResult solve_expression(const Expr &e, const std::string &variable, const Scope<Expr> &scope) {
    SolveExpression solver(variable, scope);
    Expr new_e = solver(e);
    // The process has expanded lets. Re-collect them.
    new_e = common_subexpression_elimination(new_e);
    debug(3) << "Solved expr for " << variable << " :\n"
             << "  " << e << "\n"
             << "  " << new_e << "\n";
    return {new_e, !solver.failed};
}

Interval solve_for_inner_interval(const Expr &c, const std::string &var) {
    SolveForInterval s(var, false);
    // SolveForInterval's structural rewrites match on the shape of a
    // comparison's operands, so they're defeated if an operand is hidden
    // behind a let. Inline them first. graph_substitute keeps shared
    // subexpressions shared rather than duplicating them, and the solver
    // caches by Expr, so this stays cheap despite dropping the explicit
    // sharing that lets provide.
    substitute_in_all_lets(c).accept(&s);
    internal_assert(s.result.min.defined() && s.result.max.defined())
        << "solve_for_inner_interval returned undefined Exprs: " << c << "\n";
    s.result.min = simplify(common_subexpression_elimination(s.result.min));
    s.result.max = simplify(common_subexpression_elimination(s.result.max));
    if (s.result.is_bounded() &&
        can_prove(s.result.min > s.result.max)) {
        return Interval::nothing();
    }
    return s.result;
}

Interval solve_for_outer_interval(const Expr &c, const std::string &var) {
    SolveForInterval s(var, true);
    // See the remark in solve_for_inner_interval.
    substitute_in_all_lets(c).accept(&s);
    internal_assert(s.result.min.defined() && s.result.max.defined())
        << "solve_for_outer_interval returned undefined Exprs: " << c << "\n";
    s.result.min = simplify(common_subexpression_elimination(s.result.min));
    s.result.max = simplify(common_subexpression_elimination(s.result.max));
    if (s.result.is_bounded() &&
        can_prove(s.result.min > s.result.max)) {
        return Interval::nothing();
    }
    return s.result;
}

}  // namespace Internal
}  // namespace Halide
