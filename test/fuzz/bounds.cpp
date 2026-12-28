#include "Halide.h"

#include "ExprInterpreter.h"
#include "fuzz_helpers.h"
#include "fuzz_minimize.h"
#include "random_expr_generator.h"

#include <iostream>
#include <string>
#include <vector>

// Test Halide's bounds inference (bounds_of_expr_in_scope,
// constant_integer_bounds, and_condition_over_domain,
// or_condition_over_domain) against ExprInterpreter over bounded,
// half-bounded, single-point, and unbounded scopes.
namespace {

using std::string;
using namespace Halide;
using namespace Halide::Internal;

struct IntBoundsSpec {
    bool has_min = false;
    bool has_max = false;
    int32_t min_val = -64;
    int32_t max_val = 64;

    Interval to_interval() const {
        return Interval(has_min ? Expr(min_val) : Interval::neg_inf(),
                        has_max ? Expr(max_val) : Interval::pos_inf());
    }

    ConstantInterval to_constant_interval() const {
        ConstantInterval ci;
        if (has_min) {
            ci.min_defined = true;
            ci.min = min_val;
        }
        if (has_max) {
            ci.max_defined = true;
            ci.max = max_val;
        }
        return ci;
    }

    int32_t sample(FuzzingContext &fuzz, bool small) const {
        int32_t lo = has_min ? min_val : (small ? -64 : -512);
        int32_t hi = has_max ? max_val : (small ? 64 : 512);
        if (lo > hi) {
            std::swap(lo, hi);
        }
        return fuzz.ConsumeIntegralInRange<int32_t>(lo, hi);
    }
};

bool has_risky_signed_cast(const Expr &e) {
    // Expressions with potentially overflowing casts to no-overflow signed
    // ints violate Halide's programmer-level cast contract (see PR #7814).
    bool found = false;
    visit_with(e, [&](auto *self, const auto *op) {
        if (!found) {
            if constexpr (std::is_same_v<decltype(op), const Cast *>) {
                found |= (op->type.is_int() &&
                          op->type.bits() >= 32 &&
                          !op->type.can_represent(op->value.type()));
            }
            self->visit_base(op);
        }
    });
    return found;
}

bool scalar_le(const ExprInterpreter::Scalar &a, const ExprInterpreter::Scalar &b) {
    return std::visit(
        [](auto x, auto y) -> bool {
            if constexpr (std::is_same_v<decltype(x), decltype(y)>) {
                return x <= y;
            }
            return false;
        },
        a, b);
}

bool check_bounds_for_expr(RandomExpressionGenerator &reg,
                           const Expr &test,
                           const std::vector<IntBoundsSpec> &specs,
                           int samples,
                           bool verbose) {
    if (has_risky_signed_cast(test)) {
        return true;
    }

    Scope<Interval> scope;
    Scope<ConstantInterval> const_scope;
    for (size_t i = 0; i < reg.fuzz_vars.size(); i++) {
        const string &name = reg.fuzz_vars[i].name();
        scope.push(name, specs[i].to_interval());
        const_scope.push(name, specs[i].to_constant_interval());
    }

    Interval interval;
    ConstantInterval ci;
    Expr and_cond;
    Expr or_cond;
    try {
        interval = bounds_of_expr_in_scope(test, scope);
        if (interval.has_lower_bound()) {
            interval.min = simplify(interval.min);
        }
        if (interval.has_upper_bound()) {
            interval.max = simplify(interval.max);
        }
        if (test.type().is_int_or_uint()) {
            ci = constant_integer_bounds(test, const_scope);
        }
        if (test.type().is_bool()) {
            and_cond = simplify(and_condition_over_domain(test, scope));
            or_cond = simplify(or_condition_over_domain(test, scope));
        }
    } catch (InternalError &err) {
        if (verbose) {
            std::cerr << "Bounds inference threw on:\n  " << test << "\n"
                      << err.what() << "\n";
        }
        return false;
    }

    const bool check_min = interval.has_lower_bound() && !is_signed_integer_overflow(interval.min);
    const bool check_max = interval.has_upper_bound() && !is_signed_integer_overflow(interval.max);

    for (int s = 0; s < samples; s++) {
        ExprInterpreter ei;
        for (size_t i = 0; i < reg.fuzz_vars.size(); i++) {
            ExprInterpreter::EvalValue v(Int(32));
            v.lanes[0] = static_cast<int64_t>(specs[i].sample(reg.fuzz, s + 1 < samples));
            ei.var_env[reg.fuzz_vars[i].name()] = std::move(v);
        }

        ExprInterpreter::EvalValue val = ei.eval(test);
        if (val.did_overflow) {
            continue;
        }

        if (check_min) {
            ExprInterpreter::EvalValue lo = ei.eval(interval.min);
            if (!lo.did_overflow && lo.type.element_of() == val.type.element_of()) {
                for (int j = 0; j < val.type.lanes(); j++) {
                    if (!scalar_le(lo.lanes[0], val.lanes[j])) {
                        if (verbose) {
                            std::cerr << "bounds_of_expr_in_scope lower bound violated at lane " << j << ":\n"
                                      << "  expr:     " << test << "\n"
                                      << "  interval: " << interval << "\n"
                                      << "  min_val:  " << lo << "\n"
                                      << "  val:      " << val << "\n";
                        }
                        return false;
                    }
                }
            }
        }

        if (check_max) {
            ExprInterpreter::EvalValue hi = ei.eval(interval.max);
            if (!hi.did_overflow && hi.type.element_of() == val.type.element_of()) {
                for (int j = 0; j < val.type.lanes(); j++) {
                    if (!scalar_le(val.lanes[j], hi.lanes[0])) {
                        if (verbose) {
                            std::cerr << "bounds_of_expr_in_scope upper bound violated at lane " << j << ":\n"
                                      << "  expr:     " << test << "\n"
                                      << "  interval: " << interval << "\n"
                                      << "  max_val:  " << hi << "\n"
                                      << "  val:      " << val << "\n";
                        }
                        return false;
                    }
                }
            }
        }

        if (test.type().is_int_or_uint() && !(test.type().is_uint() && test.type().bits() == 64)) {
            for (int j = 0; j < val.type.lanes(); j++) {
                int64_t lane_v = test.type().is_int() ?
                                     std::get<int64_t>(val.lanes[j]) :
                                     static_cast<int64_t>(std::get<uint64_t>(val.lanes[j]));
                if (!ci.contains(lane_v)) {
                    if (verbose) {
                        std::cerr << "constant_integer_bounds violated at lane " << j << ":\n"
                                  << "  expr:   " << test << "\n"
                                  << "  bounds: " << ci << "\n"
                                  << "  val:    " << lane_v << "\n";
                    }
                    return false;
                }
            }
        }

        if (test.type().is_bool()) {
            if (and_cond.defined()) {
                ExprInterpreter::EvalValue av = ei.eval(and_cond);
                if (!av.did_overflow && std::get<uint64_t>(av.lanes[0]) != 0) {
                    for (int j = 0; j < val.type.lanes(); j++) {
                        if (std::get<uint64_t>(val.lanes[j]) == 0) {
                            if (verbose) {
                                std::cerr << "and_condition_over_domain was true while lane " << j << " was false:\n"
                                          << "  expr: " << test << "\n"
                                          << "  and:  " << and_cond << "\n";
                            }
                            return false;
                        }
                    }
                }
            }
            if (or_cond.defined()) {
                ExprInterpreter::EvalValue ov = ei.eval(or_cond);
                if (!ov.did_overflow && std::get<uint64_t>(ov.lanes[0]) == 0) {
                    for (int j = 0; j < val.type.lanes(); j++) {
                        if (std::get<uint64_t>(val.lanes[j]) != 0) {
                            if (verbose) {
                                std::cerr << "or_condition_over_domain was false while lane " << j << " was true:\n"
                                          << "  expr: " << test << "\n"
                                          << "  or:   " << or_cond << "\n";
                            }
                            return false;
                        }
                    }
                }
            }
        }
    }

    return true;
}

std::vector<IntBoundsSpec> random_specs(RandomExpressionGenerator &reg) {
    std::vector<IntBoundsSpec> specs(reg.fuzz_vars.size());
    for (auto &sp : specs) {
        int kind = reg.fuzz.ConsumeIntegralInRange<int>(0, 4);
        int32_t a = reg.fuzz.ConsumeIntegralInRange<int32_t>(-64, 64);
        int32_t b = reg.fuzz.ConsumeIntegralInRange<int32_t>(-64, 64);
        if (a > b) {
            std::swap(a, b);
        }
        if (kind == 0 || kind == 1) {
            sp.has_min = sp.has_max = true;
            sp.min_val = a;
            sp.max_val = (kind == 1) ? a : b;
        } else if (kind == 2) {
            sp.has_min = true;
            sp.min_val = a;
        } else if (kind == 3) {
            sp.has_max = true;
            sp.max_val = b;
        }
    }
    return specs;
}

}  // namespace

FUZZ_TEST(bounds, FuzzingContext &fuzz) {
    RandomExpressionGenerator reg{fuzz};
    reg.fuzz_types = {UInt(1), UInt(8), UInt(16), UInt(32), Int(8), Int(16), Int(32)};
    reg.gen_shuffles = true;
    reg.gen_vector_reduce = true;
    reg.gen_let = true;
    reg.gen_dag_reuse = true;
    reg.gen_intrinsics = true;

    int vector_width = fuzz.PickValueInArray({1, 2, 3, 4, 6, 8});
    Type expr_type = reg.random_type(vector_width);
    Expr test = reg.random_expr(expr_type, 4);

    for (int trial = 0; trial < 3; trial++) {
        auto specs = random_specs(reg);
        if (!check_bounds_for_expr(reg, test, specs, 8, true)) {
            std::cerr << "Minimizing failing expression...\n";
            Expr minimal = minimize_failing_expr(test, [&](const Expr &cand) {
                return !check_bounds_for_expr(reg, cand, specs, 40, false);
            });
            check_bounds_for_expr(reg, minimal, specs, 40, true);
            std::cerr << "Scope:\n";
            for (size_t i = 0; i < reg.fuzz_vars.size(); i++) {
                std::cerr << "  " << reg.fuzz_vars[i].name() << " : " << specs[i].to_interval() << "\n";
            }
            print_expr_repro(std::cerr, minimal);
            return 1;
        }
    }

    return 0;
}
