#include "Halide.h"

#include "ExprInterpreter.h"
#include "fuzz_helpers.h"
#include "fuzz_minimize.h"
#include "random_expr_generator.h"

#include <iostream>
#include <optional>
#include <string>
#include <vector>

// Test Halide's solver (solve_expression, solve_for_inner_interval,
// solve_for_outer_interval) against ExprInterpreter, including Scope<Expr>
// bindings, inner-subset-of-outer consistency, and boundary-targeted sampling.
namespace {

using std::string;
using namespace Halide;
using namespace Halide::Internal;

SafeResult<SolverResult> safe_solve_expression(const Expr &e, const string &var,
                                               const Scope<Expr> &scope = Scope<Expr>::empty_scope()) {
    try {
        return solve_expression(e, var, scope);
    } catch (InternalError &err) {
        std::cerr << "solve_expression threw on:\n"
                  << e << "\n  solving for \"" << var << "\"\n"
                  << err.what() << "\n";
        return err;
    }
}

SafeResult<Interval> safe_solve_for_inner_interval(const Expr &c, const string &var) {
    try {
        return solve_for_inner_interval(c, var);
    } catch (InternalError &err) {
        std::cerr << "solve_for_inner_interval threw on:\n"
                  << c << "\n  solving for \"" << var << "\"\n"
                  << err.what() << "\n";
        return err;
    }
}

SafeResult<Interval> safe_solve_for_outer_interval(const Expr &c, const string &var) {
    try {
        return solve_for_outer_interval(c, var);
    } catch (InternalError &err) {
        std::cerr << "solve_for_outer_interval threw on:\n"
                  << c << "\n  solving for \"" << var << "\"\n"
                  << err.what() << "\n";
        return err;
    }
}

bool contains_inf_var(const Expr &e) {
    bool found = false;
    visit_with(e, [&](auto *self, const auto *op) {
        if (!found) {
            if constexpr (std::is_same_v<decltype(op), const Variable *>) {
                if (op->name == Interval::pos_inf().as<Variable>()->name ||
                    op->name == Interval::neg_inf().as<Variable>()->name) {
                    found = true;
                }
            }
            self->visit_base(op);
        }
    });
    return found;
}

// Evaluate an interval endpoint under `ei`. Returns std::nullopt if the
// endpoint is infinite, undefined, or overflows.
std::optional<int64_t> eval_finite_bound(ExprInterpreter &ei, const Expr &bound) {
    if (!bound.defined() || contains_inf_var(bound)) {
        return std::nullopt;
    }
    ExprInterpreter::EvalValue v = ei.eval(bound);
    if (v.did_overflow || !v.type.is_int() || v.type.lanes() != 1) {
        return std::nullopt;
    }
    return std::get<int64_t>(v.lanes[0]);
}

bool test_solve_expression_equivalence(RandomExpressionGenerator &reg,
                                       const Expr &test,
                                       const string &var,
                                       const Scope<Expr> &scope,
                                       const std::vector<std::pair<string, Expr>> &scope_bindings,
                                       int samples,
                                       bool verbose) {
    SafeResult<SolverResult> res = safe_solve_expression(test, var, scope);
    if (res.failed()) {
        return false;
    }
    Expr solved = res.value().result;
    if (!solved.defined()) {
        if (verbose) {
            std::cerr << "solve_expression returned an undefined Expr for:\n"
                      << test << "\n";
        }
        return false;
    }

    // Solving again should not throw.
    if (safe_solve_expression(solved, var, scope).failed()) {
        return false;
    }

    for (int i = 0; i < samples; i++) {
        ExprInterpreter ei;
        for (const auto &v : reg.fuzz_vars) {
            ExprInterpreter::EvalValue ev(Int(32));
            ev.lanes[0] = static_cast<int64_t>(reg.fuzz.ConsumeIntegralInRange<int32_t>(-32, 32));
            ei.var_env[v.name()] = std::move(ev);
        }
        bool scope_overflow = false;
        for (const auto &[bname, bexpr] : scope_bindings) {
            ExprInterpreter::EvalValue bv = ei.eval(bexpr);
            if (bv.did_overflow) {
                scope_overflow = true;
                break;
            }
            ei.var_env[bname] = std::move(bv);
        }
        if (scope_overflow) {
            continue;
        }

        ExprInterpreter::EvalValue test_v = ei.eval(test);
        ExprInterpreter::EvalValue solved_v = ei.eval(solved);
        if (test_v.did_overflow || solved_v.did_overflow) {
            continue;
        }

        if (test_v.type != solved_v.type || test_v != solved_v) {
            if (verbose) {
                std::cerr << "solve_expression produced a non-equivalent result:\n";
                for (const auto &[name, val] : ei.var_env) {
                    std::cerr << "  " << name << " = " << val << "\n";
                }
                std::cerr << "  variable being solved: " << var << "\n"
                          << "  original: " << test << " -> " << test_v << "\n"
                          << "  solved:   " << solved << " -> " << solved_v << "\n";
            }
            return false;
        }
    }
    return true;
}

bool test_solve_intervals(RandomExpressionGenerator &reg,
                          const Expr &cond,
                          const string &var,
                          int samples,
                          bool verbose) {
    internal_assert(cond.type().is_bool());

    SafeResult<Interval> inner_res = safe_solve_for_inner_interval(cond, var);
    SafeResult<Interval> outer_res = safe_solve_for_outer_interval(cond, var);
    if (inner_res.failed() || outer_res.failed()) {
        return false;
    }
    const Interval &inner = inner_res.value();
    const Interval &outer = outer_res.value();

    for (int i = 0; i < samples; i++) {
        ExprInterpreter ei;
        for (const auto &v : reg.fuzz_vars) {
            if (v.name() != var) {
                ExprInterpreter::EvalValue ev(Int(32));
                ev.lanes[0] = static_cast<int64_t>(reg.fuzz.ConsumeIntegralInRange<int32_t>(-16, 16));
                ei.var_env[v.name()] = std::move(ev);
            }
        }

        const bool inner_empty = inner.is_empty();
        const bool outer_empty = outer.is_empty();
        const bool inner_lb_inf = inner.has_lower_bound() && contains_inf_var(inner.min);
        const bool inner_ub_inf = inner.has_upper_bound() && contains_inf_var(inner.max);
        const bool outer_lb_inf = outer.has_lower_bound() && contains_inf_var(outer.min);
        const bool outer_ub_inf = outer.has_upper_bound() && contains_inf_var(outer.max);

        auto inner_lo = (!inner_empty && inner.has_lower_bound()) ? eval_finite_bound(ei, inner.min) : std::nullopt;
        auto inner_hi = (!inner_empty && inner.has_upper_bound()) ? eval_finite_bound(ei, inner.max) : std::nullopt;
        auto outer_lo = (!outer_empty && outer.has_lower_bound()) ? eval_finite_bound(ei, outer.min) : std::nullopt;
        auto outer_hi = (!outer_empty && outer.has_upper_bound()) ? eval_finite_bound(ei, outer.max) : std::nullopt;

        // If a non-infinite bound overflowed during evaluation, skip this env.
        if ((!inner_empty && inner.has_lower_bound() && !inner_lb_inf && !inner_lo) ||
            (!inner_empty && inner.has_upper_bound() && !inner_ub_inf && !inner_hi) ||
            (!outer_empty && outer.has_lower_bound() && !outer_lb_inf && !outer_lo) ||
            (!outer_empty && outer.has_upper_bound() && !outer_ub_inf && !outer_hi)) {
            continue;
        }

        // Build candidate values for `var`: boundary-targeted points around
        // every finite endpoint (b - 1, b, b + 1) plus random interior/exterior values.
        std::vector<int32_t> candidates;
        candidates.reserve(16);
        auto add_around = [&](std::optional<int64_t> b) {
            if (!b) {
                return;
            }
            for (int64_t d : {-1, 0, 1}) {
                int64_t x = *b + d;
                if (x >= std::numeric_limits<int32_t>::min() && x <= std::numeric_limits<int32_t>::max()) {
                    candidates.push_back(static_cast<int32_t>(x));
                }
            }
        };
        add_around(inner_lo);
        add_around(inner_hi);
        add_around(outer_lo);
        add_around(outer_hi);
        candidates.push_back(reg.fuzz.ConsumeIntegralInRange<int32_t>(-64, 64));
        candidates.push_back(reg.fuzz.ConsumeIntegralInRange<int32_t>(-64, 64));

        for (int32_t val : candidates) {
            ExprInterpreter::EvalValue xv(Int(32));
            xv.lanes[0] = static_cast<int64_t>(val);
            ei.var_env[var] = std::move(xv);

            ExprInterpreter::EvalValue cv = ei.eval(cond);
            if (cv.did_overflow) {
                continue;
            }
            const bool cond_truth = (std::get<uint64_t>(cv.lanes[0]) != 0);

            bool in_inner = !inner_empty;
            if (in_inner && inner_lo) {
                in_inner &= (val >= *inner_lo);
            }
            if (in_inner && inner_hi) {
                in_inner &= (val <= *inner_hi);
            }

            bool in_outer = !outer_empty;
            if (in_outer && outer_lo) {
                in_outer &= (val >= *outer_lo);
            }
            if (in_outer && outer_hi) {
                in_outer &= (val <= *outer_hi);
            }

            if (in_inner && !cond_truth) {
                if (verbose) {
                    std::cerr << "solve_for_inner_interval violation\n"
                              << "  cond: " << cond << "\n"
                              << "  var: " << var << " = " << val << "\n"
                              << "  inner: [" << inner.min << ", " << inner.max << "]\n";
                }
                return false;
            }
            if (!in_outer && cond_truth) {
                if (verbose) {
                    std::cerr << "solve_for_outer_interval violation\n"
                              << "  cond: " << cond << "\n"
                              << "  var: " << var << " = " << val << "\n"
                              << "  outer: [" << outer.min << ", " << outer.max << "]\n";
                }
                return false;
            }
            if (in_inner && !in_outer) {
                if (verbose) {
                    std::cerr << "solve_for_inner_interval not a subset of outer interval\n"
                              << "  cond: " << cond << "\n"
                              << "  var: " << var << " = " << val << "\n"
                              << "  inner: [" << inner.min << ", " << inner.max << "]\n"
                              << "  outer: [" << outer.min << ", " << outer.max << "]\n";
                }
                return false;
            }
        }
    }
    return true;
}

Expr random_comparison(RandomExpressionGenerator &reg, int depth) {
    using make_bin_op_fn = Expr (*)(Expr, Expr);
    static make_bin_op_fn ops[] = {
        EQ::make,
        NE::make,
        LT::make,
        LE::make,
        GT::make,
        GE::make,
    };
    Expr a = reg.random_expr(Int(32), depth);
    Expr b = reg.random_expr(Int(32), depth);
    return reg.fuzz.PickValueInArray(ops)(a, b);
}

}  // namespace

FUZZ_TEST(solve, FuzzingContext &fuzz) {
    constexpr int depth = 6;
    constexpr int samples = 12;

    RandomExpressionGenerator reg{fuzz};
    // Float types are excluded because Halide's solver applies fast-math
    // rewrites (treats floats as reals, reassociation permitted).
    reg.fuzz_types = {Int(8), Int(16), Int(32), Int(64),
                      UInt(1), UInt(8), UInt(16), UInt(32), UInt(64)};
    reg.gen_shuffles = false;
    reg.gen_vector_reduce = false;
    reg.gen_reinterpret = false;
    reg.gen_let = true;
    reg.gen_dag_reuse = true;

    const size_t var_idx = fuzz.ConsumeIntegralInRange<size_t>(0, reg.fuzz_vars.size() - 1);
    const string var = reg.fuzz_vars[var_idx].name();

    // Optionally supply a Scope<Expr> binding another variable in terms of `var`.
    Scope<Expr> scope;
    std::vector<std::pair<string, Expr>> scope_bindings;
    if (fuzz.ConsumeBool() && reg.fuzz_vars.size() >= 2) {
        size_t other_idx = (var_idx + 1) % reg.fuzz_vars.size();
        const string &other = reg.fuzz_vars[other_idx].name();
        Expr rhs = Variable::make(Int(32), var) * fuzz.ConsumeIntegralInRange<int32_t>(-3, 3) +
                   fuzz.ConsumeIntegralInRange<int32_t>(-8, 8);
        scope.push(other, rhs);
        scope_bindings.emplace_back(other, rhs);
    }

    int width = fuzz.PickValueInArray({1, 2, 3, 4, 6, 8});
    Expr test_expr = reg.random_expr(Int(32).with_lanes(width), depth);
    if (!test_solve_expression_equivalence(reg, test_expr, var, scope, scope_bindings, samples, true)) {
        Expr minimal = minimize_failing_expr(test_expr, [&](const Expr &cand) {
            return !test_solve_expression_equivalence(reg, cand, var, scope, scope_bindings, 40, false);
        });
        test_solve_expression_equivalence(reg, minimal, var, scope, scope_bindings, 40, true);
        std::cerr << "Solving for \"" << var << "\"\n";
        print_expr_repro(std::cerr, minimal);
        return 1;
    }

    Expr cmp = random_comparison(reg, depth);
    if (!test_solve_expression_equivalence(reg, cmp, var, scope, scope_bindings, samples, true)) {
        std::cerr << "Solving comparison for \"" << var << "\"\n";
        print_expr_repro(std::cerr, cmp);
        return 1;
    }

    if (!test_solve_intervals(reg, cmp, var, samples, true)) {
        std::cerr << "Solving condition intervals for \"" << var << "\"\n";
        print_expr_repro(std::cerr, cmp);
        return 1;
    }

    Expr cmp2 = random_comparison(reg, depth);
    Expr compound = fuzz.ConsumeBool() ? (cmp && cmp2) : (cmp || cmp2);
    if (!test_solve_intervals(reg, compound, var, samples, true)) {
        std::cerr << "Solving compound condition intervals for \"" << var << "\"\n";
        print_expr_repro(std::cerr, compound);
        return 1;
    }

    return 0;
}
