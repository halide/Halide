#include "Halide.h"

#include "ExprInterpreter.h"
#include "IRGraphCXXPrinter.h"
#include "fuzz_helpers.h"
#include "fuzz_minimize.h"
#include "random_expr_generator.h"

#include <iostream>
#include <optional>
#include <string>
#include <vector>

// Test the simplifier in Halide by checking crash-freedom, idempotency,
// same_as preservation, scoped bounds/alignment/assumption soundness,
// can_prove soundness, and semantic equivalence via ExprInterpreter.
namespace {

using std::string;
using namespace Halide;
using namespace Halide::Internal;

struct VarDomain {
    bool has_min = false;
    bool has_max = false;
    int32_t min_val = -128;
    int32_t max_val = 127;
    int64_t modulus = 1;
    int64_t remainder = 0;

    Interval to_interval() const {
        return Interval(has_min ? Expr(min_val) : Interval::neg_inf(),
                        has_max ? Expr(max_val) : Interval::pos_inf());
    }

    ModulusRemainder to_alignment() const {
        return ModulusRemainder(modulus, remainder);
    }

    int32_t sample(FuzzingContext &fuzz, bool small, bool boundary = false) const {
        int32_t lo = has_min ? min_val : (small ? -128 : (boundary ? std::numeric_limits<int32_t>::min() : -10000));
        int32_t hi = has_max ? max_val : (small ? 127 : (boundary ? std::numeric_limits<int32_t>::max() : 10000));
        if (lo > hi) {
            std::swap(lo, hi);
        }
        int32_t raw;
        if (boundary) {
            static constexpr int32_t edge_candidates[] = {
                std::numeric_limits<int32_t>::min(),
                std::numeric_limits<int32_t>::min() + 1,
                -128, -100, -10, -1, 0, 1, 10, 100, 127, 255,
                std::numeric_limits<int32_t>::max() - 1,
                std::numeric_limits<int32_t>::max()};
            int32_t c = fuzz.PickValueInArray(edge_candidates);
            if (c < lo) {
                raw = lo;
            } else if (c > hi) {
                raw = hi;
            } else {
                raw = c;
            }
        } else {
            raw = fuzz.ConsumeIntegralInRange<int32_t>(lo, hi);
        }
        if (modulus <= 1) {
            return raw;
        }
        // Snap raw to a value in [lo, hi] congruent to remainder (mod modulus).
        int64_t m = modulus;
        int64_t rem = mod_imp(remainder, m);
        int64_t first = static_cast<int64_t>(lo) + mod_imp(rem - mod_imp(static_cast<int64_t>(lo), m), m);
        if (first > hi) {
            // Fallback to a valid point if range had none (should not happen).
            return static_cast<int32_t>(first);
        }
        int64_t count = (static_cast<int64_t>(hi) - first) / m + 1;
        int64_t idx = mod_imp(static_cast<int64_t>(raw) - first, count);
        return static_cast<int32_t>(first + idx * m);
    }
};

struct SimplifyContext {
    bool scoped = false;
    std::vector<VarDomain> domains;
    Scope<Interval> bounds;
    Scope<ModulusRemainder> alignment;
    std::vector<Expr> assumptions;
};

SafeResult<Expr> safe_simplify_ctx(const Expr &e, const SimplifyContext &ctx) {
    try {
        if (ctx.scoped) {
            return simplify(e, ctx.bounds, ctx.alignment, ctx.assumptions);
        }
        return simplify(e);
    } catch (InternalError &err) {
        std::cerr << "Simplifier failed to simplify expression:\n"
                  << e << "\n"
                  << err.what() << "\n";
        return err;
    }
}

bool test_idempotency(const Expr &a, const Expr &b, const SimplifyContext &ctx, bool verbose) {
    if (equal(a, b) && !a.same_as(b)) {
        if (verbose) {
            std::cerr << "Simplifier created new IR node but made no changes:\n"
                      << a << "\n";
        }
        return false;
    }
    SafeResult<Expr> sb = safe_simplify_ctx(b, ctx);
    if (sb.failed() || !equal(b, sb.value())) {
        if (verbose) {
            std::cerr << "Idempotency failure\n    "
                      << a << "\n -> "
                      << b << "\n -> ";
            if (sb.ok()) {
                std::cerr << sb.value() << "\n";
            } else {
                std::cerr << "<threw InternalError>\n";
            }
        }
        return false;
    }
    return true;
}

bool contains_float(const Expr &e) {
    bool found = false;
    visit_with(e, [&](auto *self, const auto *op) {
        if (!found) {
            if constexpr (std::is_base_of_v<BaseExprNode, std::decay_t<decltype(*op)>>) {
                if (op->type.is_float()) {
                    found = true;
                    return;
                }
            }
            self->visit_base(op);
        }
    });
    return found;
}

bool test_expression(RandomExpressionGenerator &reg, const Expr &test,
                     const SimplifyContext &ctx, int samples, bool verbose) {
    Expr simplified;
    if (SafeResult<Expr> res = safe_simplify_ctx(test, ctx); res.ok()) {
        simplified = res.value();
    } else {
        return false;
    }

    if (!test_idempotency(test, simplified, ctx, verbose)) {
        return false;
    }

    const bool has_float = contains_float(test) || contains_float(simplified);

    bool proved_true = false;
    if (test.type().is_bool() && test.type().is_scalar() && ctx.assumptions.empty()) {
        try {
            proved_true = ctx.scoped ? can_prove(test, ctx.bounds) : can_prove(test);
        } catch (InternalError &err) {
            if (verbose) {
                std::cerr << "can_prove threw on:\n  " << test << "\n"
                          << err.what() << "\n";
            }
            return false;
        }
    }

    if (!proved_true && equal(test, simplified)) {
        return true;
    }

    for (int i = 0; i < samples; ++i) {
        ExprInterpreter ei;
        const bool use_boundary = (i < 2);
        const bool use_small = (i >= 2 && i * 2 < samples);
        for (size_t v = 0; v < reg.fuzz_vars.size(); v++) {
            ExprInterpreter::EvalValue val(Int(32));
            if (ctx.scoped) {
                val.lanes[0] = static_cast<int64_t>(ctx.domains[v].sample(reg.fuzz, use_small || has_float, use_boundary && !has_float));
            } else if (has_float) {
                // Keep float inputs exact and moderate to avoid fast-math
                // catastrophic cancellation on unrelated large integers.
                val.lanes[0] = static_cast<int64_t>(reg.fuzz.ConsumeIntegralInRange<int32_t>(-64, 64));
            } else if (use_boundary) {
                static constexpr int32_t edges[] = {
                    std::numeric_limits<int32_t>::min(),
                    std::numeric_limits<int32_t>::min() + 1,
                    -32768, -128, -100, -10, -1, 0, 1, 10, 100, 127, 255, 32767, 65535,
                    std::numeric_limits<int32_t>::max() - 1,
                    std::numeric_limits<int32_t>::max()};
                val.lanes[0] = static_cast<int64_t>(reg.fuzz.PickValueInArray(edges));
            } else {
                val.lanes[0] = static_cast<int64_t>(
                    use_small ?
                        reg.fuzz.ConsumeIntegralInRange<int32_t>(-256, 255) :
                        reg.fuzz.ConsumeIntegral<int32_t>());
            }
            ei.var_env[reg.fuzz_vars[v].name()] = std::move(val);
        }
        for (const auto &[name, vt] : reg.native_vars) {
            ExprInterpreter::EvalValue val(vt);
            if (vt.is_float()) {
                static constexpr double float_edges[] = {
                    -16.0, -3.5, -2.5, -2.0, -1.5, -1.0, -0.5, -0.25,
                    0.0, 0.25, 0.5, 0.75, 1.0, 1.5, 2.0, 2.5, 3.5, 16.0};
                double fv = use_boundary ?
                                reg.fuzz.PickValueInArray(float_edges) :
                                static_cast<double>(reg.fuzz.ConsumeIntegralInRange<int>(-64, 64)) * 0.25;
                val.lanes[0] = (vt.bits() <= 32) ? static_cast<double>(static_cast<float>(fv)) : fv;
            } else if (vt.is_int()) {
                val.lanes[0] = static_cast<int64_t>(reg.fuzz.ConsumeIntegralInRange<int32_t>(-128, 127));
            } else {
                val.lanes[0] = static_cast<uint64_t>(reg.fuzz.ConsumeIntegralInRange<uint32_t>(0, 255));
            }
            ei.var_env[name] = std::move(val);
        }

        // Verify any assumptions hold for this sample; skip samples violating them.
        bool assumptions_ok = true;
        for (const Expr &assump : ctx.assumptions) {
            auto av = ei.eval(assump);
            if (av.did_overflow || std::get<uint64_t>(av.lanes[0]) == 0) {
                assumptions_ok = false;
                break;
            }
        }
        if (!assumptions_ok) {
            continue;
        }

        ei.saw_non_finite = false;
        ei.saw_unreachable = false;
        ei.saw_inexact_float = false;
        ExprInterpreter::EvalValue eval_test = ei.eval(test);
        const bool test_non_finite = ei.saw_non_finite;
        const bool test_unreachable = ei.saw_unreachable;
        const bool test_inexact_float = ei.saw_inexact_float;
        ei.saw_non_finite = false;
        ei.saw_unreachable = false;
        ei.saw_inexact_float = false;
        ExprInterpreter::EvalValue eval_simplified = ei.eval(simplified);
        const bool simplified_non_finite = ei.saw_non_finite;
        const bool simplified_inexact_float = ei.saw_inexact_float;
        if (eval_test.did_overflow || test_non_finite || test_unreachable) {
            continue;
        }
        if (eval_simplified.did_sio) {
            if (verbose) {
                std::cerr << "Simplifier introduced signed_integer_overflow on non-overflowing input:\n\n"
                          << "Original:   " << test << "\n"
                          << "Value:      " << eval_test << "\n\n"
                          << "Simplified: " << simplified << "\n\n"
                          << "Variables:\n";
                for (const auto &var : ei.var_env) {
                    std::cerr << "  " << var.first << " = " << var.second << "\n";
                }
            }
            return false;
        }
        if (eval_simplified.did_overflow) {
            continue;
        }
        if (simplified_non_finite && !eval_simplified.type.is_float()) {
            // Non-strict float simplifier assumes finite values; skip if a
            // float subexpression overflowed to Inf/NaN only after fast-math rewrite.
            continue;
        }

        if (proved_true && !test_inexact_float && std::get<uint64_t>(eval_test.lanes[0]) == 0) {
            if (verbose) {
                std::cerr << "can_prove() returned true for a false expression:\n"
                          << "  expr: " << test << "\n";
                for (const auto &var : ei.var_env) {
                    std::cerr << "  " << var.first << " = " << var.second << "\n";
                }
            }
            return false;
        }

        bool good = (eval_test.type == eval_simplified.type);
        if (good) {
            if (eval_test.type.is_float()) {
                const double tol = (eval_test.type.bits() <= 32) ? 1e-3 : 1e-6;
                good = eval_test.is_close(eval_simplified, tol);
            } else {
                good = (eval_test == eval_simplified);
                if (!good && (test_inexact_float || simplified_inexact_float)) {
                    // Non-strict float rewrites can flip a boundary comparison
                    // or integer truncation when an intermediate float rounds.
                    continue;
                }
            }
        }
        if (!good) {
            if (verbose) {
                std::cerr << "ExprInterpreter of the following Exprs did not match:\n\n"
                          << "Original:   " << test << "\n"
                          << "Value:      " << eval_test << "\n\n"
                          << "Simplified: " << simplified << "\n"
                          << "Value:      " << eval_simplified << "\n\n"
                          << "Variables:\n";
                for (const auto &var : ei.var_env) {
                    std::cerr << "  " << var.first << " = " << var.second << "\n";
                }
                if (ctx.scoped) {
                    std::cerr << "Bounds / Alignments:\n";
                    for (size_t v = 0; v < reg.fuzz_vars.size(); v++) {
                        std::cerr << "  " << reg.fuzz_vars[v].name()
                                  << " in " << ctx.domains[v].to_interval()
                                  << ", align=" << ctx.domains[v].to_alignment() << "\n";
                    }
                    for (const Expr &a : ctx.assumptions) {
                        std::cerr << "  assumption: " << a << "\n";
                    }
                }
            }
            return false;
        }
    }

    return true;
}

SimplifyContext build_context(RandomExpressionGenerator &reg) {
    SimplifyContext ctx;
    const int ctx_mode = reg.fuzz.ConsumeIntegralInRange<int>(0, 2);
    ctx.scoped = (ctx_mode != 0);
    if (!ctx.scoped) {
        return ctx;
    }

    ctx.domains.resize(reg.fuzz_vars.size());
    if (ctx_mode == 1) {
        for (size_t i = 0; i < reg.fuzz_vars.size(); i++) {
            VarDomain &d = ctx.domains[i];
            int kind = reg.fuzz.ConsumeIntegralInRange<int>(0, 4);
            int32_t a = reg.fuzz.ConsumeIntegralInRange<int32_t>(-64, 64);
            int32_t b = reg.fuzz.ConsumeIntegralInRange<int32_t>(-64, 64);
            if (a > b) {
                std::swap(a, b);
            }
            if (kind == 0) {
                // Bounded [a, b]
                d.has_min = d.has_max = true;
                d.min_val = a;
                d.max_val = b;
            } else if (kind == 1) {
                // Single point [a, a]
                d.has_min = d.has_max = true;
                d.min_val = d.max_val = a;
            } else if (kind == 2) {
                // Lower-bounded [a, +inf)
                d.has_min = true;
                d.min_val = a;
            } else if (kind == 3) {
                // Upper-bounded (-inf, b]
                d.has_max = true;
                d.max_val = b;
            }
            // kind == 4: unbounded

            if (reg.fuzz.ConsumeIntegralInRange<int>(0, 2) == 0 && (!d.has_min || !d.has_max || d.min_val < d.max_val)) {
                int64_t m = reg.fuzz.PickValueInArray({2, 3, 4, 8});
                int64_t r = reg.fuzz.ConsumeIntegralInRange<int64_t>(0, m - 1);
                // Only attach alignment if the interval actually contains a congruent point.
                bool feasible = true;
                if (d.has_min && d.has_max) {
                    int64_t first = d.min_val + mod_imp(r - mod_imp(static_cast<int64_t>(d.min_val), m), m);
                    feasible = (first <= d.max_val);
                }
                if (feasible) {
                    d.modulus = m;
                    d.remainder = r;
                }
            }

            const string &name = reg.fuzz_vars[i].name();
            if (d.has_min || d.has_max) {
                ctx.bounds.push(name, d.to_interval());
            }
            if (d.modulus > 1) {
                ctx.alignment.push(name, d.to_alignment());
            }
        }
    }

    // Add a simple, already-simplified relational assumption (always in
    // assumption-only mode, occasionally alongside bounds/alignment).
    if (reg.fuzz_vars.size() >= 2 && (ctx_mode == 2 || reg.fuzz.ConsumeIntegralInRange<int>(0, 2) == 0)) {
        Expr v0 = reg.fuzz_vars[0];
        Expr v1 = reg.fuzz_vars[1];
        Expr raw;
        switch (reg.fuzz.ConsumeIntegralInRange<int>(0, 6)) {
        case 0:
            raw = (v0 <= v1);
            break;
        case 1:
            raw = (v0 < v1);
            break;
        case 2:
            raw = (v0 != 0);
            break;
        case 3:
            raw = (v0 + v1 >= 0);
            break;
        case 4:
            raw = (cast(UInt(8), v0) < cast(UInt(8), v1));
            break;
        case 5:
            raw = (cast(UInt(8), v0) == make_zero(UInt(8)));
            break;
        default:
            raw = (v0 + v1 == 0);
            break;
        }
        Expr assump = simplify(raw, ctx.bounds, ctx.alignment);
        if (!is_const(assump)) {
            ctx.assumptions.push_back(assump);
        }
    }

    return ctx;
}

}  // namespace

FUZZ_TEST(simplify, FuzzingContext &fuzz) {
    constexpr int depth = 6;
    constexpr int samples = 8;
    constexpr int samples_during_minimization = 50;

    RandomExpressionGenerator reg{fuzz};
    // FIXME: UInt64 fails in Simplify.
    reg.fuzz_types = {UInt(1), UInt(8), UInt(16), UInt(32), Int(8), Int(16), Int(32), Int(64), Float(32), Float(64)};
    reg.gen_dag_reuse = true;

    const bool scalar_dag_mode = fuzz.ConsumeBool();
    SimplifyContext ctx = build_context(reg);

    std::vector<Expr> candidates;
    int eval_samples = samples;
    if (scalar_dag_mode) {
        // Test several small scalar algebraic DAGs per iteration (very cheap
        // compared to deep vector trees, giving high coverage of multi-term
        // algebraic rewrite rules).
        reg.gen_native_typed_vars = ctx.assumptions.empty() && fuzz.ConsumeBool();
        for (int k = 0; k < 8; k++) {
            reg.random_algebraic_dag(reg.random_scalar_type(), candidates);
        }
        eval_samples = 16;
    } else {
        reg.gen_shuffles = true;
        reg.gen_let = true;
        reg.gen_intrinsics = true;
        reg.gen_control_intrinsics = true;
        int width = fuzz.PickValueInArray({1, 2, 3, 4, 6, 8});
        candidates.push_back(reg.random_expr(reg.random_type(width), depth));
    }

    for (const Expr &test : candidates) {
        debug(1) << "Testing " << test << "\n";

        if (!test_expression(reg, test, ctx, eval_samples, true)) {
            std::cerr << "Minimizing failing expression...\n";
            Expr minimal = minimize_failing_expr(test, [&](const Expr &candidate) {
                return !test_expression(reg, candidate, ctx, samples_during_minimization, false);
            });
            test_expression(reg, minimal, ctx, samples_during_minimization, true);
            print_expr_repro(std::cerr, minimal);
            return 1;
        }
    }

    return 0;
}
