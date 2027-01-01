#include "Halide.h"

#include "ExprInterpreter.h"
#include "fuzz_helpers.h"
#include "fuzz_minimize.h"
#include "random_expr_generator.h"

#include <cmath>
#include <cstring>
#include <iostream>
#include <set>
#include <vector>

namespace {

using namespace Halide;
using namespace Halide::Internal;

ExprInterpreter::Scalar read_buffer_lane(const Buffer<> &buf, Type t, int lane) {
    if (t.is_bool()) {
        const auto *ptr = static_cast<const bool *>(buf.data());
        return static_cast<uint64_t>(ptr[lane] ? 1 : 0);
    }
    if (t.is_int()) {
        switch (t.bits()) {
        case 8:
            return static_cast<int64_t>(static_cast<const int8_t *>(buf.data())[lane]);
        case 16:
            return static_cast<int64_t>(static_cast<const int16_t *>(buf.data())[lane]);
        case 32:
            return static_cast<int64_t>(static_cast<const int32_t *>(buf.data())[lane]);
        case 64:
            return static_cast<int64_t>(static_cast<const int64_t *>(buf.data())[lane]);
        default:
            break;
        }
    }
    if (t.is_uint()) {
        switch (t.bits()) {
        case 8:
            return static_cast<uint64_t>(static_cast<const uint8_t *>(buf.data())[lane]);
        case 16:
            return static_cast<uint64_t>(static_cast<const uint16_t *>(buf.data())[lane]);
        case 32:
            return static_cast<uint64_t>(static_cast<const uint32_t *>(buf.data())[lane]);
        case 64:
            return static_cast<uint64_t>(static_cast<const uint64_t *>(buf.data())[lane]);
        default:
            break;
        }
    }
    if (t.is_bfloat()) {
        return static_cast<double>(static_cast<const bfloat16_t *>(buf.data())[lane]);
    }
    if (t.is_float()) {
        switch (t.bits()) {
        case 16:
            return static_cast<double>(static_cast<const float16_t *>(buf.data())[lane]);
        case 32:
            return static_cast<double>(static_cast<const float *>(buf.data())[lane]);
        case 64:
            return static_cast<const double *>(buf.data())[lane];
        default:
            break;
        }
    }
    internal_error << "Unsupported buffer type in fuzz_codegen: " << t;
    return int64_t{0};
}

bool scalar_matches(Type t, const ExprInterpreter::Scalar &jit_val,
                    const ExprInterpreter::Scalar &interp_val) {
    if (t.is_float()) {
        double a = std::get<double>(jit_val);
        double b = std::get<double>(interp_val);
        if (std::isnan(a) && std::isnan(b)) {
            return true;
        }
        if (std::isinf(a) && std::isinf(b) && std::signbit(a) == std::signbit(b)) {
            return true;
        }
        double tol = (t.bits() <= 16) ? 1e-2 : 1e-4;
        return std::abs(a - b) <= tol * std::max(1.0, std::max(std::abs(a), std::abs(b)));
    }
    return jit_val == interp_val;
}

bool has_unbound_vars(const Expr &e, const std::set<std::string> &allowed) {
    bool bad = false;
    class Check : public IRVisitor {
        const std::set<std::string> &allowed;
        Scope<> bound;

    public:
        bool &bad;
        Check(const std::set<std::string> &a, bool &b)
            : allowed(a), bad(b) {
        }
        using IRVisitor::visit;
        void visit(const Let *op) override {
            op->value.accept(this);
            ScopedBinding<> bind(bound, op->name);
            op->body.accept(this);
        }
        void visit(const Variable *op) override {
            if (!bound.contains(op->name) && !allowed.count(op->name)) {
                bad = true;
            }
        }
    };
    Check c(allowed, bad);
    e.accept(&c);
    return bad;
}

// Halide's floating-point Min/Max NaN semantics are intentionally
// backend-dependent even under StrictFloat (e.g. CodeGen_LLVM's select
// returns the second operand, whereas CodeGen_ARM's NEON fmin/fmax propagates
// NaN). Track when a float Min/Max actually observes a NaN operand so
// fuzz_codegen skips comparing that trial.
class CodeGenExprInterpreter : public ExprInterpreter {
public:
    bool saw_float_minmax_nan = false;

private:
    static bool has_nan(const EvalValue &v) {
        if (!v.type.is_float()) {
            return false;
        }
        for (const auto &lane : v.lanes) {
            if (std::isnan(std::get<double>(lane))) {
                return true;
            }
        }
        return false;
    }

    using ExprInterpreter::visit;

    void visit(const Min *op) override {
        if (op->type.is_float()) {
            EvalValue a = eval(op->a);
            EvalValue b = eval(op->b);
            if (has_nan(a) || has_nan(b)) {
                saw_float_minmax_nan = true;
                result = std::move(b);
                return;
            }
            EvalValue out(op->type);
            out.did_overflow = a.did_overflow || b.did_overflow;
            for (size_t i = 0; i < out.lanes.size(); i++) {
                double x = std::get<double>(a.lanes[i]);
                double y = std::get<double>(b.lanes[i]);
                out.lanes[i] = x < y ? x : y;
            }
            result = std::move(out);
            return;
        }
        ExprInterpreter::visit(op);
    }

    void visit(const Max *op) override {
        if (op->type.is_float()) {
            EvalValue a = eval(op->a);
            EvalValue b = eval(op->b);
            if (has_nan(a) || has_nan(b)) {
                saw_float_minmax_nan = true;
                result = std::move(b);
                return;
            }
            EvalValue out(op->type);
            out.did_overflow = a.did_overflow || b.did_overflow;
            for (size_t i = 0; i < out.lanes.size(); i++) {
                double x = std::get<double>(a.lanes[i]);
                double y = std::get<double>(b.lanes[i]);
                out.lanes[i] = x > y ? x : y;
            }
            result = std::move(out);
            return;
        }
        ExprInterpreter::visit(op);
    }
};

bool test_codegen(std::vector<Param<int>> &params,
                  const Expr &raw_expr,
                  int width,
                  bool float_mode,
                  const std::vector<std::vector<int32_t>> &trials,
                  bool verbose) {
    Var x("x");
    const std::string &x_param_name = params.back().name();
    Expr body = substitute(x_param_name, Expr(x), raw_expr);
    Type elem_t = body.type();

    Func f("fuzz_codegen_f");
    Target target = get_jit_target_from_environment();
    if (float_mode) {
        target = target.with_feature(Target::StrictFloat);
    }

    try {
        f(x) = body;
        if (width > 1) {
            f.vectorize(x, width);
        }
        f.compile_jit(target);
    } catch (const CompileError &err) {
        // Halide intentionally rejects floating-point division by constant 0
        // and constant-folded signed integer overflow in int32/int64.
        std::string msg = err.what();
        if (msg.find("Division by constant zero") != std::string::npos ||
            msg.find("Signed integer overflow") != std::string::npos) {
            return true;
        }
        if (verbose) {
            std::cerr << "CodeGen / compile_jit threw CompileError on:\n  " << body << "\n"
                      << "width=" << width << " target=" << target.to_string() << "\n"
                      << err.what() << "\n";
        }
        return false;
    } catch (const Error &err) {
        if (verbose) {
            std::cerr << "CodeGen / compile_jit threw on:\n  " << body << "\n"
                      << "width=" << width << " target=" << target.to_string() << "\n"
                      << err.what() << "\n";
        }
        return false;
    }

    Expr simplified_raw;
    if (!float_mode) {
        Scope<Interval> bounds;
        bounds.push(x_param_name, Interval(0, width - 1));
        try {
            simplified_raw = simplify(raw_expr, bounds);
        } catch (const Error &) {
            simplified_raw = raw_expr;
        }
    }

    Buffer<> out(elem_t, width);
    for (const auto &vals : trials) {
        for (size_t p = 0; p + 1 < params.size(); p++) {
            params[p].set(vals[p]);
        }

        try {
            f.realize(out);
            out.copy_to_host();
        } catch (const Error &err) {
            if (verbose) {
                std::cerr << "realize() threw on:\n  " << body << "\n"
                          << err.what() << "\n";
            }
            return false;
        }

        CodeGenExprInterpreter ei;
        for (size_t p = 0; p + 1 < params.size(); p++) {
            ExprInterpreter::EvalValue ev(Int(32));
            ev.lanes[0] = static_cast<int64_t>(vals[p]);
            ei.var_env[params[p].name()] = std::move(ev);
        }

        for (int lane = 0; lane < width; lane++) {
            ExprInterpreter::EvalValue xv(Int(32));
            xv.lanes[0] = static_cast<int64_t>(lane);
            ei.var_env[x_param_name] = std::move(xv);
            ei.saw_float_minmax_nan = false;

            ExprInterpreter::EvalValue expected;
            try {
                expected = ei.eval(raw_expr);
            } catch (const Error &err) {
                if (verbose) {
                    std::cerr << "ExprInterpreter threw on:\n  " << raw_expr << "\n"
                              << err.what() << "\n";
                }
                return false;
            }
            if (expected.did_overflow || ei.saw_float_minmax_nan) {
                continue;
            }
            // Lowering simplifies integer expressions under Halide's no-overflow
            // assumptions, which can legitimately introduce intermediate signed
            // overflow on large inputs (e.g. (a - y) + c < y => a + c < y * 2).
            if (!float_mode && simplified_raw.defined()) {
                try {
                    if (ei.eval(simplified_raw).did_overflow) {
                        continue;
                    }
                } catch (const Error &) {
                    continue;
                }
            }

            ExprInterpreter::Scalar actual = read_buffer_lane(out, elem_t, lane);
            if (!scalar_matches(elem_t, actual, expected.lanes[0])) {
                if (verbose) {
                    std::cerr << "JIT vs ExprInterpreter mismatch at lane " << lane << " (width=" << width << "):\n"
                              << "  expr:     " << body << "\n"
                              << "  type:     " << elem_t << "\n"
                              << "  target:   " << target.to_string() << "\n"
                              << "  expected: " << expected << "\n"
                              << "  actual:   ";
                    std::visit([](auto v) { std::cerr << v; }, actual);
                    std::cerr << "\n  inputs:   ";
                    for (size_t p = 0; p + 1 < params.size(); p++) {
                        std::cerr << params[p].name() << "=" << vals[p] << " ";
                    }
                    std::cerr << "x=" << lane << "\n";
                }
                return false;
            }
        }
    }

    return true;
}

}  // namespace

FUZZ_TEST(codegen, FuzzingContext &fuzz) {
    RandomExpressionGenerator reg{fuzz};
    // Use 4 params: a0..a2 become runtime Params, a3 is substituted with Var x
    // so vectorizing over x exercises VectorizeLoops + FindIntrinsics + LLVM.
    reg.fuzz_vars.resize(4);

    const bool float_mode = (fuzz.ConsumeIntegralInRange<int>(0, 4) == 0);
    if (float_mode) {
        reg.fuzz_types = {Float(16), BFloat(16), Float(32), Float(64)};
        reg.gen_bitwise = false;
        reg.gen_bool_ops = false;
        reg.gen_reinterpret = false;
        reg.gen_intrinsics = false;
    } else {
        reg.fuzz_types = {UInt(1), UInt(8), UInt(16), UInt(32), UInt(64),
                          Int(8), Int(16), Int(32), Int(64)};
        reg.gen_intrinsics = true;
    }
    reg.gen_reinterpret = false;
    reg.gen_shuffles = false;
    reg.gen_vector_reduce = false;
    reg.gen_let = true;
    reg.gen_dag_reuse = true;
    reg.max_nodes = 48;

    const int width = fuzz.PickValueInArray({1, 2, 4, 8});
    const Type out_type = reg.random_scalar_type();
    Expr expr = reg.random_expr(out_type, 4);

    // Pre-sample 3 concrete input tuples so minimization tests the exact same inputs.
    std::vector<std::vector<int32_t>> trials(3, std::vector<int32_t>(reg.fuzz_vars.size() - 1));
    for (size_t t = 0; t < trials.size(); t++) {
        bool small = (t + 1 < trials.size());
        for (int32_t &v : trials[t]) {
            v = small ? fuzz.ConsumeIntegralInRange<int32_t>(-64, 64) : fuzz.ConsumeIntegral<int32_t>();
        }
    }

    if (!test_codegen(reg.fuzz_vars, expr, width, float_mode, trials, true)) {
        std::set<std::string> allowed;
        for (const auto &p : reg.fuzz_vars) {
            allowed.insert(p.name());
        }
        Expr minimal = minimize_failing_expr(expr, [&](const Expr &cand) {
            return cand.type().is_scalar() &&
                   !has_unbound_vars(cand, allowed) &&
                   !test_codegen(reg.fuzz_vars, cand, width, float_mode, trials, false);
        });
        test_codegen(reg.fuzz_vars, minimal, width, float_mode, trials, true);
        print_expr_repro(std::cerr, minimal);
        return 1;
    }

    return 0;
}
