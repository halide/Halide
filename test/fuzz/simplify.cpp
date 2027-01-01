#include "Halide.h"
#include <functional>

#include "ExprInterpreter.h"
#include "IRGraphCXXPrinter.h"
#include "fuzz_helpers.h"
#include "random_expr_generator.h"

// Test the simplifier in Halide by testing for equivalence of randomly generated expressions.
namespace {

using std::map;
using std::string;
using namespace Halide;
using namespace Halide::Internal;

struct SimplifyResult : std::variant<Expr, InternalError> {
    using std::variant<Expr, InternalError>::variant;
    bool ok() const {
        return index() == 0;
    }
    bool failed() const {
        return index() == 1;
    }
    operator Expr() const {
        return std::get<Expr>(*this);
    }
};

SimplifyResult safe_simplify(const Expr &e) {
    try {
        return simplify(e);
    } catch (InternalError &err) {
        std::cerr << "Simplifier failed to simplify expression:\n"
                  << e << "\n";
        std::cerr << err.what() << "\n";
        return err;
    }
}

bool test_idempotency(const Expr &a, const Expr &b) {
    if (equal(a, b) && !a.same_as(b)) {
        std::cerr << "Simplifier created new IR node but made no changes:\n"
                  << a << "\n";
        return false;
    }
    SimplifyResult sb = safe_simplify(b);
    if (sb.failed() || !equal(b, (Expr)sb)) {
        // Test all sub-expressions in pre-order traversal to minimize
        bool found_failure = false;
        mutate_with(a, [&](auto *self, const Expr &e) {
            self->mutate_base(e);
            Expr s, ss;
            if (SimplifyResult res = safe_simplify(e); res.ok()) {
                s = res;
            } else {
                found_failure = true;
                return e;
            }
            if (SimplifyResult res = safe_simplify(s); res.ok()) {
                ss = res;
            } else {
                found_failure = true;
                return e;
            }
            if (!found_failure && !equal(s, ss)) {
                std::cerr << "Idempotency failure\n    "
                          << e << "\n -> "
                          << s << "\n -> "
                          << ss << "\n";
                // These are broken out below to make it easier to parse any logging
                // added to the simplifier to debug the failure.
                std::cerr << "---------------------------------\n"
                          << "Begin simplification of original:\n"
                          << s << "\n";
                std::cerr << "---------------------------------\n"
                          << "Begin resimplification of result:\n"
                          << ss << "\n"
                          << "---------------------------------\n";

                found_failure = true;
            }
            return e;
        });
        return false;
    }
    return true;
}

bool test_expression(RandomExpressionGenerator &reg, Expr test, int samples) {
    Expr simplified;
    if (SimplifyResult res = safe_simplify(test); res.ok()) {
        simplified = res;
    } else {
        return false;
    }

    if (!test_idempotency(test, simplified)) {
        return false;
    }

    // Evaluate both original and simplified expressions with the independent
    // ExprInterpreter over random concrete substitutions.
    for (int i = 0; i < samples; ++i) {
        ExprInterpreter ei;
        const bool use_small = (i + 1 < samples);
        for (const auto &fuzz_var : reg.fuzz_vars) {
            ExprInterpreter::EvalValue val(Int(32));
            val.lanes[0] = static_cast<int64_t>(
                use_small ?
                    reg.fuzz.ConsumeIntegralInRange<int32_t>(-128, 127) :
                    reg.fuzz.ConsumeIntegral<int32_t>());
            ei.var_env[fuzz_var.name()] = std::move(val);
        }
        ExprInterpreter::EvalValue eval_test = ei.eval(test);
        ExprInterpreter::EvalValue eval_simplified = ei.eval(simplified);
        if (eval_test.did_overflow || eval_simplified.did_overflow) {
            // The expression interpreter detected overflow on types that are
            // defined by halide to be not-overflowable. So the simplifier will
            // have done transformations which don't hold when the numbers do overflow.
            continue;  // Try different numbers instead!
        }
        bool good = true;
        if (eval_test.type != eval_simplified.type) {
            good = false;
        } else {
            if (eval_test.type.is_float()) {
                if (!eval_test.is_close(eval_simplified, 1e-5)) {
                    good = false;
                }
            } else {
                if (eval_test != eval_simplified) {
                    good = false;
                }
            }
        }
        if (!good) {
            std::cerr << "ExprInterpreter of the following Exprs did not match:\n\n";
            std::cerr << "Original: " << test << "\n";
            std::cerr << "Value: " << eval_test << "\n\n";
            std::cerr << "Simplified: " << simplified << "\n";
            std::cerr << "Value: " << eval_simplified << "\n\n";
            std::cerr << "With the following variables values:\n";
            for (const auto &var : ei.var_env) {
                std::cerr << "\t" << var.first << " = " << var.second << "\n";
            }

            return false;
        }
    }

    return true;
}

SimplifyResult simplify_at_depth(int limit, const Expr &in) {
    try {
        return mutate_with(in, [&](auto *self, const Expr &e) {
            if (limit == 0) {
                return simplify(e);
            }
            limit--;
            Expr new_e = self->mutate_base(e);
            limit++;
            return new_e;
        });
    } catch (InternalError &err) {
        return err;
    }
}

}  // namespace

FUZZ_TEST(simplify, FuzzingContext &fuzz) {
    // Depth of the randomly generated expression trees.
    constexpr int depth = 6;
    // Number of samples to test the generated expressions for.
    constexpr int samples = 3;
    // Number of samples to test the generated expressions for during minimization.
    constexpr int samples_during_minimization = 100;

    RandomExpressionGenerator reg{fuzz};
    // FIXME: UInt64 fails!
    reg.fuzz_types = {UInt(1), UInt(8), UInt(16), UInt(32), Int(8), Int(16), Int(32)};
    // FIXME: These need to be disabled (otherwise crashes and/or failures):
    reg.gen_shuffles = false;

    int width = fuzz.PickValueInArray({1, 2, 3, 4, 6, 8});
    Expr test = reg.random_expr(reg.random_type(width), depth);
    debug(1) << "Testing " << test << "\n";

    if (!test_expression(reg, test, samples)) {
        // Failure. Find the minimal subexpression that failed.
        std::cerr << "Testing subexpressions...\n";
        bool found_failure = false;
        test = mutate_with(test, [&](auto *self, const Expr &e) {
            self->mutate_base(e);
            if (e.type().bits() && !found_failure) {
                for (int i = 1; i < 4 && !found_failure; i++) {
                    SimplifyResult limited_res = simplify_at_depth(i, e);
                    if (limited_res.failed()) {
                        found_failure = true;
                        return e;
                    } else {
                        Expr limited = limited_res;
                        found_failure = !test_expression(reg, limited, samples_during_minimization);
                        if (found_failure) {
                            return limited;
                        }
                    }
                }
                if (!found_failure) {
                    found_failure = !test_expression(reg, e, samples_during_minimization);
                }
            }
            return e;
        });
        std::cerr << "Final test case: " << test << "\n";

        std::cerr << "\n\nC++ code:\n\n";
        IRGraphCXXPrinter printer(std::cerr);
        printer.print(test);
        std::cerr << "Expr final_expr = " << printer.node_names[test.get()] << ";\n";
        std::cerr << "\n\n";

        return 1;
    }

    return 0;
}
