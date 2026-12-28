#include "Halide.h"
#include "IRGraphCXXPrinter.h"
#include "fuzz_helpers.h"

#include <array>
#include <cstdint>
#include <iostream>
#include <map>
#include <string>
#include <vector>

// Fuzz test for statement simplification (Simplify_Stmts.cpp).
// Generates small random Stmt trees with unique variable names (For,
// IfThenElse, LetStmt, Block, Store, Acquire, AssertStmt, Evaluate,
// ProducerConsumer), simplifies them, and checks:
//   1. No crashes or InternalErrors (e.g. #9830 loop-dependent Acquire loops).
//   2. Idempotency (simplify(simplify(s)) == simplify(s)) and no-op node reuse.
//   3. Semantic equivalence over a small scratch buffer + Acquire trace via a
//      self-contained statement interpreter.

namespace {

using namespace Halide;
using namespace Halide::Internal;

constexpr int kBufSize = 8;

struct StmtGen {
    FuzzingContext &fuzz;
    int next_var_id = 0;
    int nodes_remaining = 32;
    std::vector<std::string> live_vars;

    explicit StmtGen(FuzzingContext &fuzz)
        : fuzz(fuzz) {
        live_vars = {"p0", "p1"};
    }

    std::string fresh_var(const char *prefix) {
        return std::string(prefix) + std::to_string(next_var_id++);
    }

    Expr random_int_expr(int depth) {
        if (depth <= 0 || fuzz.ConsumeBool()) {
            if (!live_vars.empty() && fuzz.ConsumeBool()) {
                return Variable::make(Int(32), fuzz.PickValueInVector(live_vars));
            }
            static constexpr int small_consts[] = {-4, -2, -1, 0, 1, 2, 3, 4, 7};
            return IntImm::make(Int(32), fuzz.PickValueInArray(small_consts));
        }
        Expr a = random_int_expr(depth - 1);
        Expr b = random_int_expr(depth - 1);
        switch (fuzz.ConsumeIntegralInRange<int>(0, 6)) {
        case 0:
            return Add::make(a, b);
        case 1:
            return Sub::make(a, b);
        case 2:
            return Mul::make(a, IntImm::make(Int(32), fuzz.ConsumeIntegralInRange<int>(-3, 3)));
        case 3:
            return Min::make(a, b);
        case 4:
            return Max::make(a, b);
        case 5: {
            int d = fuzz.PickValueInArray({-3, -2, 1, 2, 3, 4});
            return Div::make(a, IntImm::make(Int(32), d));
        }
        default: {
            int m = fuzz.PickValueInArray({2, 3, 4});
            return Mod::make(a, IntImm::make(Int(32), m));
        }
        }
    }

    Expr random_cond(int depth) {
        if (depth > 0 && fuzz.ConsumeIntegralInRange<int>(0, 3) == 0) {
            Expr c1 = random_cond(depth - 1);
            if (fuzz.ConsumeIntegralInRange<int>(0, 2) == 0) {
                return Not::make(c1);
            }
            Expr c2 = random_cond(depth - 1);
            return fuzz.ConsumeBool() ? And::make(c1, c2) : Or::make(c1, c2);
        }
        Expr a = random_int_expr(std::max(0, depth - 1));
        Expr b = random_int_expr(std::max(0, depth - 1));
        switch (fuzz.ConsumeIntegralInRange<int>(0, 5)) {
        case 0:
            return EQ::make(a, b);
        case 1:
            return NE::make(a, b);
        case 2:
            return LT::make(a, b);
        case 3:
            return LE::make(a, b);
        case 4:
            return GT::make(a, b);
        default:
            return GE::make(a, b);
        }
    }

    Expr random_buf_index() {
        Expr raw = random_int_expr(1);
        return clamp(raw, 0, kBufSize - 1);
    }

    Stmt random_leaf_stmt() {
        switch (fuzz.ConsumeIntegralInRange<int>(0, 3)) {
        case 0:
        case 1: {
            Expr idx = random_buf_index();
            Expr val = random_int_expr(2);
            if (fuzz.ConsumeBool()) {
                // Read-modify-write on buf so execution order matters.
                Expr prev = Load::make(Int(32), "buf", idx, Buffer<>(), Parameter(), const_true(), ModulusRemainder(), false);
                val = Add::make(prev, val);
            }
            return Store::make("buf", val, idx);
        }
        case 2:
            return AssertStmt::make(
                random_cond(1),
                Call::make(Int(32), "halide_error_specialize_fail", {}, Call::Extern));
        default:
            return Evaluate::make(0);
        }
    }

    Stmt random_stmt(int depth) {
        if (depth <= 0 || nodes_remaining <= 0) {
            return random_leaf_stmt();
        }
        nodes_remaining--;

        switch (fuzz.ConsumeIntegralInRange<int>(0, 6)) {
        case 0:
            return random_leaf_stmt();
        case 1: {
            // Block
            Stmt first = random_stmt(depth - 1);
            Stmt rest = random_stmt(depth - 1);
            return Block::make(first, rest);
        }
        case 2: {
            // IfThenElse (with or without else)
            Expr cond = random_cond(2);
            Stmt then_case = random_stmt(depth - 1);
            Stmt else_case = fuzz.ConsumeBool() ? random_stmt(depth - 1) : Stmt();
            return IfThenElse::make(cond, then_case, else_case);
        }
        case 3: {
            // LetStmt with fresh unique variable name
            std::string name = fresh_var("l");
            Expr val = random_int_expr(2);
            live_vars.push_back(name);
            Stmt body = random_stmt(depth - 1);
            live_vars.pop_back();
            return LetStmt::make(name, val, body);
        }
        case 4: {
            // For loop with small bounded extent (including possibly empty or 1-iter loops)
            std::string name = fresh_var("i");
            Expr min_v = random_int_expr(1);
            int ext = fuzz.ConsumeIntegralInRange<int>(-1, 4);
            Expr max_v = Add::make(min_v, IntImm::make(Int(32), ext));
            ForType ft = fuzz.PickValueInArray({ForType::Serial, ForType::Unrolled});
            live_vars.push_back(name);
            Stmt body = random_stmt(depth - 1);
            live_vars.pop_back();
            return For::make(name, min_v, max_v, ft, Partition::Auto, DeviceAPI::None, body);
        }
        case 5: {
            // Acquire with small non-negative (possibly loop-dependent!) count,
            // exercising Simplify_Stmts Acquire/For/IfThenElse rules (#9830).
            Expr sem = Variable::make(Handle(), "sem");
            Expr count = max(random_int_expr(1), 0);
            Stmt body = random_stmt(depth - 1);
            return Acquire::make(sem, count, body);
        }
        default: {
            // ProducerConsumer wrapper
            Stmt body = random_stmt(depth - 1);
            return ProducerConsumer::make("pc", fuzz.ConsumeBool(), body);
        }
        }
    }
};

// Compact, exact int32/bool interpreter for the generated Stmt subset.
struct StmtEvalState {
    std::array<int32_t, kBufSize> buf{};
    std::map<std::string, int64_t> env;
    int64_t total_acquires = 0;
    bool hit_assert = false;
    bool hit_ub = false;
    int steps_left = 2000;

    int64_t eval_expr(const Expr &e) {
        if (hit_ub || !e.defined()) {
            return 0;
        }
        if (const auto *i = e.as<IntImm>()) {
            return i->value;
        }
        if (const auto *u = e.as<UIntImm>()) {
            return static_cast<int64_t>(u->value);
        }
        if (const auto *v = e.as<Variable>()) {
            auto it = env.find(v->name);
            if (it == env.end()) {
                hit_ub = true;
                return 0;
            }
            return it->second;
        }
        if (const auto *c = e.as<Cast>()) {
            int64_t v = eval_expr(c->value);
            if (c->type.is_bool()) {
                return v != 0 ? 1 : 0;
            }
            if (c->type.is_int() && c->type.bits() == 32) {
                if (v < std::numeric_limits<int32_t>::min() || v > std::numeric_limits<int32_t>::max()) {
                    hit_ub = true;
                    return 0;
                }
            }
            return v;
        }
        if (const auto *op = e.as<Add>()) {
            int64_t a = eval_expr(op->a), b = eval_expr(op->b), r = 0;
            if (!add_with_overflow(32, a, b, &r)) {
                hit_ub = true;
                return 0;
            }
            return r;
        }
        if (const auto *op = e.as<Sub>()) {
            int64_t a = eval_expr(op->a), b = eval_expr(op->b), r = 0;
            if (!sub_with_overflow(32, a, b, &r)) {
                hit_ub = true;
                return 0;
            }
            return r;
        }
        if (const auto *op = e.as<Mul>()) {
            int64_t a = eval_expr(op->a), b = eval_expr(op->b), r = 0;
            if (!mul_with_overflow(32, a, b, &r)) {
                hit_ub = true;
                return 0;
            }
            return r;
        }
        if (const auto *op = e.as<Div>()) {
            int64_t a = eval_expr(op->a), b = eval_expr(op->b);
            if (b == 0) {
                return 0;
            }
            if (a == std::numeric_limits<int32_t>::min() && b == -1) {
                hit_ub = true;
                return 0;
            }
            return div_imp(a, b);
        }
        if (const auto *op = e.as<Mod>()) {
            int64_t a = eval_expr(op->a), b = eval_expr(op->b);
            if (b == 0 || b == -1) {
                return 0;
            }
            return mod_imp(a, b);
        }
        if (const auto *op = e.as<Min>()) {
            return std::min(eval_expr(op->a), eval_expr(op->b));
        }
        if (const auto *op = e.as<Max>()) {
            return std::max(eval_expr(op->a), eval_expr(op->b));
        }
        if (const auto *op = e.as<EQ>()) {
            return eval_expr(op->a) == eval_expr(op->b) ? 1 : 0;
        }
        if (const auto *op = e.as<NE>()) {
            return eval_expr(op->a) != eval_expr(op->b) ? 1 : 0;
        }
        if (const auto *op = e.as<LT>()) {
            return eval_expr(op->a) < eval_expr(op->b) ? 1 : 0;
        }
        if (const auto *op = e.as<LE>()) {
            return eval_expr(op->a) <= eval_expr(op->b) ? 1 : 0;
        }
        if (const auto *op = e.as<GT>()) {
            return eval_expr(op->a) > eval_expr(op->b) ? 1 : 0;
        }
        if (const auto *op = e.as<GE>()) {
            return eval_expr(op->a) >= eval_expr(op->b) ? 1 : 0;
        }
        if (const auto *op = e.as<And>()) {
            int64_t a = eval_expr(op->a), b = eval_expr(op->b);
            return (a != 0 && b != 0) ? 1 : 0;
        }
        if (const auto *op = e.as<Or>()) {
            int64_t a = eval_expr(op->a), b = eval_expr(op->b);
            return (a != 0 || b != 0) ? 1 : 0;
        }
        if (const auto *op = e.as<Not>()) {
            return eval_expr(op->a) == 0 ? 1 : 0;
        }
        if (const auto *op = e.as<Select>()) {
            int64_t c = eval_expr(op->condition);
            int64_t t = eval_expr(op->true_value);
            int64_t f = eval_expr(op->false_value);
            return c != 0 ? t : f;
        }
        if (const auto *op = e.as<Let>()) {
            int64_t v = eval_expr(op->value);
            auto it = env.find(op->name);
            bool had = (it != env.end());
            int64_t prev = had ? it->second : 0;
            env[op->name] = v;
            int64_t res = eval_expr(op->body);
            if (had) {
                env[op->name] = prev;
            } else {
                env.erase(op->name);
            }
            return res;
        }
        if (const auto *op = e.as<Load>()) {
            if (op->name != "buf" || !is_const_one(op->predicate)) {
                hit_ub = true;
                return 0;
            }
            int64_t idx = eval_expr(op->index);
            if (idx < 0 || idx >= kBufSize) {
                hit_ub = true;
                return 0;
            }
            return buf[static_cast<size_t>(idx)];
        }
        if (const auto *op = e.as<Call>()) {
            if (op->is_intrinsic({Call::likely, Call::likely_if_innermost})) {
                return eval_expr(op->args[0]);
            }
            if (op->is_intrinsic({Call::signed_integer_overflow, Call::undef})) {
                hit_ub = true;
                return 0;
            }
            if (op->is_intrinsic(Call::abs)) {
                int64_t a = eval_expr(op->args[0]);
                return a < 0 ? -a : a;
            }
            if (op->is_intrinsic(Call::shift_left) || op->is_intrinsic(Call::shift_right)) {
                hit_ub = true;
                return 0;
            }
        }
        // Any unexpected lowered/complex node (e.g. vector) -> treat as unsupported sample.
        hit_ub = true;
        return 0;
    }

    void exec(const Stmt &s) {
        if (!s.defined() || hit_ub || hit_assert) {
            return;
        }
        if (--steps_left <= 0) {
            hit_ub = true;
            return;
        }
        if (const auto *op = s.as<Evaluate>()) {
            (void)eval_expr(op->value);
        } else if (const auto *op = s.as<Block>()) {
            exec(op->first);
            exec(op->rest);
        } else if (const auto *op = s.as<IfThenElse>()) {
            int64_t c = eval_expr(op->condition);
            if (!hit_ub) {
                if (c != 0) {
                    exec(op->then_case);
                } else if (op->else_case.defined()) {
                    exec(op->else_case);
                }
            }
        } else if (const auto *op = s.as<LetStmt>()) {
            int64_t v = eval_expr(op->value);
            if (!hit_ub) {
                auto it = env.find(op->name);
                bool had = (it != env.end());
                int64_t prev = had ? it->second : 0;
                env[op->name] = v;
                exec(op->body);
                if (had) {
                    env[op->name] = prev;
                } else {
                    env.erase(op->name);
                }
            }
        } else if (const auto *op = s.as<For>()) {
            int64_t lo = eval_expr(op->min);
            int64_t hi = eval_expr(op->max);
            if (!hit_ub) {
                if (hi - lo > 64) {
                    hit_ub = true;
                    return;
                }
                auto it = env.find(op->name);
                bool had = (it != env.end());
                int64_t prev = had ? it->second : 0;
                for (int64_t i = lo; i <= hi && !hit_ub && !hit_assert; i++) {
                    env[op->name] = i;
                    exec(op->body);
                }
                if (had) {
                    env[op->name] = prev;
                } else {
                    env.erase(op->name);
                }
            }
        } else if (const auto *op = s.as<Store>()) {
            int64_t pred = eval_expr(op->predicate);
            int64_t idx = eval_expr(op->index);
            int64_t val = eval_expr(op->value);
            if (!hit_ub && pred != 0) {
                if (idx < 0 || idx >= kBufSize) {
                    hit_ub = true;
                    return;
                }
                buf[static_cast<size_t>(idx)] = static_cast<int32_t>(val);
            }
        } else if (const auto *op = s.as<Acquire>()) {
            int64_t cnt = eval_expr(op->count);
            if (!hit_ub) {
                total_acquires += cnt;
                exec(op->body);
            }
        } else if (const auto *op = s.as<AssertStmt>()) {
            int64_t c = eval_expr(op->condition);
            if (!hit_ub && c == 0) {
                hit_assert = true;
            }
        } else if (const auto *op = s.as<ProducerConsumer>()) {
            exec(op->body);
        } else {
            hit_ub = true;
        }
    }
};

void print_stmt_failure(const char *msg, const Stmt &orig, const Stmt &simp) {
    std::cerr << msg << "\n"
              << "Original Stmt:\n"
              << orig << "\n"
              << "Simplified Stmt:\n"
              << simp << "\n"
              << "C++ repro:\n";
    IRGraphCXXPrinter printer(std::cerr);
    printer.print(orig);
    if (auto it = printer.node_names.find(orig.get()); it != printer.node_names.end()) {
        std::cerr << "Stmt final_stmt = " << it->second << ";\n";
    }
}

}  // namespace

FUZZ_TEST(simplify_stmt, FuzzingContext &fuzz) {
    StmtGen gen{fuzz};
    Stmt orig = gen.random_stmt(/*depth=*/4);

    Stmt simp;
    try {
        simp = simplify(orig);
    } catch (const InternalError &err) {
        std::cerr << "simplify(Stmt) threw InternalError: " << err.what() << "\n";
        print_stmt_failure("Crash in simplify(Stmt)", orig, Stmt());
        return 1;
    }

    if (equal(orig, simp) && !orig.same_as(simp)) {
        print_stmt_failure("Simplifier created new Stmt node without making changes", orig, simp);
        return 1;
    }

    // simplify(Stmt) is not strictly 1-pass idempotent because eliminating an
    // IfThenElse or single-iteration For inside a Block can expose inner Blocks,
    // AssertStmts, or Stores to outer Block rules on a subsequent pass.
    // However, repeated simplification must still never crash, must uphold the
    // same_as invariant, and must reach a fixed point quickly without oscillating.
    Stmt cur = simp;
    bool converged = false;
    for (int pass = 0; pass < 8; pass++) {
        Stmt next;
        try {
            next = simplify(cur);
        } catch (const InternalError &err) {
            std::cerr << "Repeated simplify(Stmt) pass " << (pass + 2)
                      << " threw InternalError: " << err.what() << "\n";
            print_stmt_failure("Crash on repeated simplify(Stmt)", orig, cur);
            return 1;
        }
        if (equal(cur, next)) {
            if (!cur.same_as(next)) {
                print_stmt_failure("Repeated simplify(Stmt) created new Stmt node without changes", cur, next);
                return 1;
            }
            converged = true;
            cur = next;
            break;
        }
        cur = next;
    }
    if (!converged) {
        std::cerr << "After 8 passes:\n"
                  << cur << "\n";
        print_stmt_failure("simplify(Stmt) failed to reach a fixed point", orig, simp);
        return 1;
    }

    // Semantic equivalence over random concrete inputs p0, p1.
    for (int trial = 0; trial < 5; trial++) {
        int32_t p0 = fuzz.ConsumeIntegralInRange<int32_t>(-4, 4);
        int32_t p1 = fuzz.ConsumeIntegralInRange<int32_t>(-4, 4);

        StmtEvalState s_orig, s_simp, s_fp;
        for (int i = 0; i < kBufSize; i++) {
            s_orig.buf[i] = s_simp.buf[i] = s_fp.buf[i] = i + 1;
        }
        s_orig.env["p0"] = s_simp.env["p0"] = s_fp.env["p0"] = p0;
        s_orig.env["p1"] = s_simp.env["p1"] = s_fp.env["p1"] = p1;

        s_orig.exec(orig);
        s_simp.exec(simp);
        s_fp.exec(cur);

        if (s_orig.hit_ub || s_simp.hit_ub || s_fp.hit_ub) {
            continue;
        }
        if (s_orig.hit_assert) {
            if (!s_simp.hit_assert || !s_fp.hit_assert) {
                std::cerr << "p0=" << p0 << " p1=" << p1 << "\n";
                print_stmt_failure("simplify(Stmt) dropped a failing AssertStmt", orig, simp);
                return 1;
            }
            continue;
        }
        if (s_simp.hit_assert || s_fp.hit_assert) {
            std::cerr << "p0=" << p0 << " p1=" << p1 << "\n";
            print_stmt_failure("simplify(Stmt) introduced spurious AssertStmt failure", orig, simp);
            return 1;
        }
        if (s_orig.buf != s_simp.buf || s_orig.total_acquires != s_simp.total_acquires ||
            s_orig.buf != s_fp.buf || s_orig.total_acquires != s_fp.total_acquires) {
            std::cerr << "p0=" << p0 << " p1=" << p1
                      << " orig_acquires=" << s_orig.total_acquires
                      << " simp_acquires=" << s_simp.total_acquires
                      << " fp_acquires=" << s_fp.total_acquires << "\n";
            print_stmt_failure("simplify(Stmt) changed program semantics", orig, simp);
            return 1;
        }
    }

    return 0;
}
