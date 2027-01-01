#include "Halide.h"

#include "ExprInterpreter.h"
#include "fuzz_helpers.h"
#include "fuzz_minimize.h"
#include "random_expr_generator.h"

#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace Halide;
using namespace Halide::ConciseCasts;
using namespace Halide::Internal;
using std::pair;
using std::vector;

// Shadowed-Let generator exercising CSE's lexical scoping when the same
// variable name is rebound inside nested Lets alongside shared DAG nodes.
Expr random_shadowed_let_expr(FuzzingContext &fuzz, int depth, vector<pair<Expr, int>> &exprs) {
    if (depth <= 0) {
        return i16(fuzz.ConsumeIntegralInRange<int>(-5, 4));
    }
    if (!exprs.empty() && fuzz.ConsumeBool()) {
        auto p = fuzz.PickValueInVector(exprs);
        if (p.second <= depth) {
            return p.first;
        }
    }
    Expr next;
    switch (fuzz.ConsumeIntegralInRange<int>(0, 8)) {
    case 0:
        next = Variable::make(Int(16), "x");
        break;
    case 1:
        next = Variable::make(Int(16), "y");
        break;
    case 2:
        next = Variable::make(Int(16), "z");
        break;
    case 3:
        next = random_shadowed_let_expr(fuzz, depth - 1, exprs) +
               random_shadowed_let_expr(fuzz, depth - 1, exprs);
        break;
    case 4: {
        Expr a = random_shadowed_let_expr(fuzz, depth - 2, exprs);
        Expr b = random_shadowed_let_expr(fuzz, depth - 2, exprs);
        Expr c = random_shadowed_let_expr(fuzz, depth - 2, exprs);
        Expr d = random_shadowed_let_expr(fuzz, depth - 2, exprs);
        next = select(a > b, c, d);
        break;
    }
    case 5:
        next = Let::make("x", random_shadowed_let_expr(fuzz, depth - 1, exprs),
                         random_shadowed_let_expr(fuzz, depth - 1, exprs));
        break;
    case 6:
        next = Let::make("y", random_shadowed_let_expr(fuzz, depth - 1, exprs),
                         random_shadowed_let_expr(fuzz, depth - 1, exprs));
        break;
    case 7:
        next = Let::make("z", random_shadowed_let_expr(fuzz, depth - 1, exprs),
                         random_shadowed_let_expr(fuzz, depth - 1, exprs));
        break;
    default:
        next = i16(fuzz.ConsumeIntegralInRange<int>(-5, 4));
        break;
    }
    exprs.emplace_back(next, depth);
    return next;
}

bool check_cse_equivalence(const Expr &orig,
                           bool lift_all,
                           const std::vector<std::pair<std::string, Type>> &vars,
                           FuzzingContext &fuzz,
                           int samples,
                           bool verbose) {
    Expr csed, csed2;
    try {
        csed = common_subexpression_elimination(orig, lift_all);
        csed2 = common_subexpression_elimination(csed, lift_all);
    } catch (InternalError &err) {
        if (verbose) {
            std::cerr << "CSE (lift_all=" << lift_all << ") threw on:\n  " << orig << "\n"
                      << err.what() << "\n";
        }
        return false;
    }

    if (csed.type() != orig.type() || csed2.type() != orig.type()) {
        if (verbose) {
            std::cerr << "CSE changed expression type: " << orig.type()
                      << " -> " << csed.type() << " -> " << csed2.type() << "\n";
        }
        return false;
    }

    for (int s = 0; s < samples; s++) {
        ExprInterpreter ei;
        const bool small = (s + 1 < samples);
        for (const auto &[name, t] : vars) {
            ExprInterpreter::EvalValue v(t);
            if (t == Int(16)) {
                v.lanes[0] = static_cast<int64_t>(
                    small ? fuzz.ConsumeIntegralInRange<int16_t>(-32, 32) : fuzz.ConsumeIntegral<int16_t>());
            } else {
                v.lanes[0] = static_cast<int64_t>(
                    small ? fuzz.ConsumeIntegralInRange<int32_t>(-64, 64) : fuzz.ConsumeIntegral<int32_t>());
            }
            ei.var_env[name] = std::move(v);
        }

        ExprInterpreter::EvalValue v_orig = ei.eval(orig);
        ExprInterpreter::EvalValue v_csed = ei.eval(csed);
        ExprInterpreter::EvalValue v_csed2 = ei.eval(csed2);
        if (v_orig.did_overflow || v_csed.did_overflow || v_csed2.did_overflow) {
            continue;
        }
        if (v_orig != v_csed || v_orig != v_csed2) {
            if (verbose) {
                std::cerr << "CSE (lift_all=" << lift_all << ") semantic mismatch:\n"
                          << "  orig:  " << orig << " -> " << v_orig << "\n"
                          << "  csed:  " << csed << " -> " << v_csed << "\n"
                          << "  csed2: " << csed2 << " -> " << v_csed2 << "\n";
                for (const auto &[name, val] : ei.var_env) {
                    std::cerr << "  " << name << " = " << val << "\n";
                }
            }
            return false;
        }
    }
    return true;
}

}  // namespace

FUZZ_TEST(cse, FuzzingContext &fuzz) {
    const bool lift_all = fuzz.ConsumeBool();
    const bool shadowed_mode = (fuzz.ConsumeIntegralInRange<int>(0, 3) == 0);

    Expr orig;
    std::vector<std::pair<std::string, Type>> vars;
    if (shadowed_mode) {
        vector<pair<Expr, int>> exprs;
        orig = random_shadowed_let_expr(fuzz, 5, exprs);
        vars = {{"x", Int(16)}, {"y", Int(16)}, {"z", Int(16)}};
    } else {
        RandomExpressionGenerator reg{fuzz};
        reg.fuzz_types = {UInt(1), UInt(8), UInt(16), UInt(32), Int(8), Int(16), Int(32)};
        reg.gen_let = true;
        reg.gen_dag_reuse = true;
        reg.gen_shuffles = true;
        reg.gen_vector_reduce = true;
        reg.gen_intrinsics = true;
        int width = fuzz.PickValueInArray({1, 2, 4, 8});
        orig = reg.random_expr(reg.random_type(width), 5);
        for (const auto &v : reg.fuzz_vars) {
            vars.emplace_back(v.name(), Int(32));
        }
    }

    if (!check_cse_equivalence(orig, lift_all, vars, fuzz, 6, true)) {
        Expr minimal = minimize_failing_expr(orig, [&](const Expr &cand) {
            return !check_cse_equivalence(cand, lift_all, vars, fuzz, 20, false);
        });
        check_cse_equivalence(minimal, lift_all, vars, fuzz, 20, true);
        print_expr_repro(std::cerr, minimal);
        return 1;
    }

    return 0;
}
