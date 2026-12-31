#ifndef HALIDE_FUZZ_RANDOM_EXPR_GENERATOR_H_
#define HALIDE_FUZZ_RANDOM_EXPR_GENERATOR_H_

#include "Halide.h"

#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <vector>

#include "fuzz_helpers.h"

namespace Halide {
namespace Internal {

class RandomExpressionGenerator {
public:
    using make_bin_op_fn = Expr (*)(Expr, Expr);

    bool gen_cast = true;
    bool gen_select = true;
    bool gen_arithmetic = true;
    bool gen_arithmetic_abs = true;
    bool gen_bitwise = true;
    bool gen_bool_ops = true;
    bool gen_reinterpret = true;
    bool gen_broadcast_of_vector = true;
    bool gen_ramp_of_vector = true;
    bool gen_shuffles = true;
    bool gen_vector_reduce = true;
    bool gen_let = false;
    bool gen_dag_reuse = false;
    bool gen_native_typed_vars = false;
    bool gen_intrinsics = false;
    bool gen_control_intrinsics = false;
    bool interesting_constants = true;
    int max_nodes = 128;

    FuzzingContext &fuzz;

    std::vector<Type> fuzz_types = {
        UInt(1), UInt(8), UInt(16), UInt(32), UInt(64),
        Int(8), Int(16), Int(32), Int(64)};
    std::vector<Param<int>> fuzz_vars;
    // Free variables created with native (non-Int(32)) types when
    // gen_native_typed_vars is enabled, mapped to their exact Halide Type.
    std::map<std::string, Type> native_vars;

    explicit RandomExpressionGenerator(FuzzingContext &fuzz)
        : fuzz(fuzz) {
        for (int i = 0; i < 5; i++) {
            fuzz_vars.emplace_back("fv" + std::to_string(i));
        }
    }

    Type random_scalar_type() {
        return fuzz.PickValueInVector(fuzz_types);
    }

    int get_random_divisor(int x) {
        int divisors[32];
        int count = 0;
        for (int i = 2; i <= x && count < 32; i++) {
            if (x % i == 0) {
                divisors[count++] = i;
            }
        }
        internal_assert(count > 0) << "No divisor > 1 for " << x;
        return divisors[fuzz.ConsumeIntegralInRange<int>(0, count - 1)];
    }

    static std::string type_suffix(Type t) {
        std::string prefix = t.is_bool()   ? "b" :
                             t.is_int()    ? "i" :
                             t.is_uint()   ? "u" :
                             t.is_bfloat() ? "bf" :
                                             "f";
        return prefix + std::to_string(t.bits());
    }

    Expr random_var(Type t) {
        if (!let_vars.empty() && fuzz.ConsumeIntegralInRange<int>(0, 2) == 0) {
            // Pick an in-scope Let variable of matching type, respecting
            // lexical shadowing so an outer binding is never referenced with
            // its shadowed type.
            for (int attempt = 0; attempt < 4; attempt++) {
                size_t idx = fuzz.ConsumeIntegralInRange<size_t>(0, let_vars.size() - 1);
                const auto &[name, vt] = let_vars[idx];
                if (vt != t) {
                    continue;
                }
                bool shadowed = false;
                for (size_t k = idx + 1; k < let_vars.size(); k++) {
                    if (let_vars[k].first == name) {
                        shadowed = true;
                        break;
                    }
                }
                if (!shadowed) {
                    return Variable::make(t, name);
                }
            }
        }
        const Param<int> &v = fuzz.PickValueInVector(fuzz_vars);
        if (gen_native_typed_vars && t.is_scalar() && t != Int(32)) {
            std::string typed_name = v.name() + "_" + type_suffix(t);
            native_vars[typed_name] = t;
            return Variable::make(t, typed_name);
        }
        return cast(t, v);
    }

    Type random_type(int width) {
        Type t = random_scalar_type();
        if (width > 1) {
            t = t.with_lanes(width);
        }
        return t;
    }

    Expr random_scalar_const(Type t, bool overflow_undef = false) {
        if (t.is_bool()) {
            return UIntImm::make(UInt(1), fuzz.ConsumeBool() ? 1 : 0);
        }
        if (t.is_float()) {
            // Use exact powers of two (plus 0) so fast-math reciprocal rewrites
            // (x / c => x * (1 / c)) are bit-exact and do not trigger spurious
            // discontinuity mismatches in float mod/comparisons.
            static constexpr double interesting_f[] = {
                -16.0, -8.0, -4.0, -2.0, -1.0, -0.5, -0.25, 0.0,
                0.25, 0.5, 1.0, 2.0, 4.0, 8.0, 16.0};
            return make_const(t, fuzz.PickValueInArray(interesting_f));
        }
        if (overflow_undef && t.is_int() && t.bits() >= 32) {
            // For no-overflow signed types, bias toward small signed values
            // (including negatives and 0/±1) that rarely trigger spurious
            // overflow, while still sampling type-min/max boundaries.
            if (interesting_constants && fuzz.ConsumeBool()) {
                const int64_t lo = (t.bits() == 64) ?
                                       std::numeric_limits<int64_t>::min() :
                                       -(int64_t{1} << (t.bits() - 1));
                const int64_t hi = (t.bits() == 64) ?
                                       std::numeric_limits<int64_t>::max() :
                                       (int64_t{1} << (t.bits() - 1)) - 1;
                if (t.bits() == 64) {
                    const int64_t interesting_64[] = {
                        lo, lo + 1, -(int64_t{1} << 32), -128, -16, -4, -2, -1, 0,
                        1, 2, 3, 4, 8, 16, 127, (int64_t{1} << 32), hi - 1, hi};
                    return IntImm::make(t, fuzz.PickValueInArray(interesting_64));
                }
                const int64_t interesting_small[] = {
                    lo, lo + 1, -128, -16, -4, -2, -1, 0, 1, 2, 3, 4, 8, 16, 127, hi - 1, hi};
                return IntImm::make(t, fuzz.PickValueInArray(interesting_small));
            }
            return IntImm::make(t, fuzz.ConsumeIntegralInRange<int>(-128, 127));
        }
        if (interesting_constants) {
            switch (fuzz.ConsumeIntegralInRange<int>(0, 3)) {
            case 0:
            case 1: {
                if (t.is_int()) {
                    const int64_t lo = (t.bits() == 64) ?
                                           std::numeric_limits<int64_t>::min() :
                                           -(int64_t{1} << (t.bits() - 1));
                    const int64_t hi = (t.bits() == 64) ?
                                           std::numeric_limits<int64_t>::max() :
                                           (int64_t{1} << (t.bits() - 1)) - 1;
                    const int64_t interesting[] = {
                        0, 1, -1, 2, -2, 3, -3, 4, lo, lo + 1, hi, hi - 1, hi / 2, lo / 2};
                    return IntImm::make(t, fuzz.PickValueInArray(interesting));
                } else {
                    const uint64_t hi = (t.bits() == 64) ?
                                            std::numeric_limits<uint64_t>::max() :
                                            (uint64_t{1} << t.bits()) - 1;
                    const uint64_t interesting[] = {
                        0, 1, 2, 3, 4, hi, hi - 1, hi / 2, hi / 2 + 1};
                    return UIntImm::make(t, fuzz.PickValueInArray(interesting));
                }
            }
            case 2:
                return cast(t, fuzz.ConsumeIntegralInRange<int>(t.is_int() ? -32 : 0, 32));
            default:
                break;
            }
        }
        if (t.is_int() && t.bits() == 64) {
            return IntImm::make(t, fuzz.ConsumeIntegral<int64_t>());
        }
        if (t.is_uint() && t.bits() == 64) {
            return UIntImm::make(t, fuzz.ConsumeIntegral<uint64_t>());
        }
        return cast(t, fuzz.ConsumeIntegral<int>());
    }

    Expr random_const(Type t) {
        Expr s = random_scalar_const(t.element_of(), t.is_int() && t.bits() >= 32);
        return t.is_vector() ? Broadcast::make(s, t.lanes()) : s;
    }

    static Expr make_absd(Expr a, Expr b) {
        return cast(a.type(), absd(a, b));
    }

    static Expr make_bitwise_or(Expr a, Expr b) {
        return a | b;
    }

    static Expr make_bitwise_and(Expr a, Expr b) {
        return a & b;
    }

    static Expr make_bitwise_xor(Expr a, Expr b) {
        return a ^ b;
    }

    static Expr make_abs(Expr a, Expr) {
        if (!a.type().is_uint()) {
            return cast(a.type(), abs(a));
        }
        return a;
    }

    static Expr make_bitwise_not(Expr a, Expr) {
        return ~a;
    }

    static Expr make_shift_right(Expr a, Expr b) {
        return a >> (b % a.type().bits());
    }

    Expr random_leaf(Type t, bool overflow_undef = false, bool imm_only = false) {
        if (t.is_int() && t.bits() >= 32) {
            overflow_undef = true;
        }
        if (t.is_scalar()) {
            if (!imm_only && fuzz.ConsumeBool()) {
                return random_var(t);
            }
            return random_scalar_const(t, overflow_undef);
        }
        int lanes = get_random_divisor(t.lanes());
        if (fuzz.ConsumeBool()) {
            Expr e1 = random_leaf(t.with_lanes(t.lanes() / lanes), overflow_undef, imm_only);
            Expr e2 = random_leaf(t.with_lanes(t.lanes() / lanes), overflow_undef, imm_only);
            return Ramp::make(e1, e2, lanes);
        }
        Expr e1 = random_leaf(t.with_lanes(t.lanes() / lanes), overflow_undef, imm_only);
        return Broadcast::make(e1, lanes);
    }

    Expr random_condition(Type t, int depth, bool maybe_scalar) {
        static make_bin_op_fn make_bin_op[] = {
            EQ::make,
            NE::make,
            LT::make,
            LE::make,
            GT::make,
            GE::make,
        };

        if (maybe_scalar && fuzz.ConsumeBool()) {
            t = t.element_of();
        }

        Expr a = random_expr_impl(t, depth, t.is_int() && t.bits() >= 32);
        Expr b = random_expr_impl(t, depth, t.is_int() && t.bits() >= 32);
        return fuzz.PickValueInArray(make_bin_op)(a, b);
    }

    Expr random_expr(Type t, int depth, bool overflow_undef = false) {
        nodes_remaining = max_nodes;
        let_vars.clear();
        expr_pool.clear();
        native_vars.clear();
        let_counter = 0;
        return random_expr_impl(t, depth, overflow_undef);
    }

    // Build a small bottom-up scalar algebraic DAG of type t and append all
    // generated compound nodes to `out`. Variables and constants live in a
    // shared pool so repeated variables, constants, and subexpressions occur
    // naturally at high density.
    void random_algebraic_dag(Type t, std::vector<Expr> &out) {
        internal_assert(t.is_scalar());
        const bool is_bool_root = t.is_bool();
        Type val_t = t;
        if (is_bool_root) {
            for (int attempt = 0; attempt < 8; attempt++) {
                Type cand = random_scalar_type();
                if (!cand.is_bool()) {
                    val_t = cand;
                    break;
                }
            }
            if (val_t.is_bool()) {
                out.push_back(random_expr(t, 4));
                return;
            }
        }
        const bool val_overflow_undef = val_t.is_int() && val_t.bits() >= 32;

        std::vector<Expr> pool;
        pool.reserve(16);

        // Pick a generation profile (grammar slice) so each DAG explores a
        // focused operator subset densely instead of diluting every step across
        // all 8 operators at once:
        //   0: linear + min/max algebra
        //   1: affine + div/mod algebra
        //   2: conditional select over arithmetic terms
        //   3: unrestricted mix of all 8 operators
        const int profile = fuzz.ConsumeIntegralInRange<int>(0, 3);

        const size_t max_vars = std::min<size_t>(fuzz_vars.size(), 4);
        size_t n_vars = 1;
        if (profile == 0) {
            n_vars = fuzz.ConsumeIntegralInRange<size_t>(std::min<size_t>(2, max_vars), max_vars);
        } else if (profile == 1 || profile == 2) {
            n_vars = fuzz.ConsumeIntegralInRange<size_t>(1, std::min<size_t>(2, max_vars));
        } else {
            n_vars = fuzz.ConsumeIntegralInRange<size_t>(1, max_vars);
        }
        for (size_t i = 0; i < n_vars; i++) {
            const Param<int> &v = fuzz_vars[i];
            if (gen_native_typed_vars && val_t != Int(32)) {
                std::string typed_name = v.name() + "_" + type_suffix(val_t);
                native_vars[typed_name] = val_t;
                pool.push_back(Variable::make(val_t, typed_name));
            } else {
                pool.push_back(cast(val_t, v));
            }
        }

        if (profile != 1 && fuzz.ConsumeBool()) {
            pool.push_back(make_zero(val_t));
        }
        const int n_consts = (profile == 0) ? 1 : fuzz.ConsumeIntegralInRange<int>(2, 3);
        const size_t consts_start = pool.size();
        for (int i = 0; i < n_consts; i++) {
            if (i == 1 && fuzz.ConsumeIntegralInRange<int>(0, 3) != 0) {
                int unit = fuzz.ConsumeIntegralInRange<int>(-1, 1);
                pool.push_back(make_const(val_t, unit));
            } else {
                pool.push_back(random_scalar_const(val_t, val_overflow_undef));
            }
        }
        const size_t consts_end = pool.size();

        // Seed 1..2 affine/linear/quotient atoms from the pool's variables and
        // constants, often sharing the primary constant c0 across atoms.
        const int n_atoms = fuzz.ConsumeIntegralInRange<int>(1, 2);
        const Expr primary_const = pool[consts_start];
        const size_t atoms_start = pool.size();
        for (int i = 0; i < n_atoms; i++) {
            Expr v1 = pool[fuzz.ConsumeIntegralInRange<size_t>(0, n_vars - 1)];
            Expr v2 = pool[fuzz.ConsumeIntegralInRange<size_t>(0, n_vars - 1)];
            Expr c = fuzz.ConsumeBool() ?
                         primary_const :
                         pool[fuzz.ConsumeIntegralInRange<size_t>(consts_start, consts_end - 1)];
            Expr c2 = (consts_end - consts_start >= 2 && fuzz.ConsumeBool()) ?
                          pool[consts_start + 1] :
                          pool[fuzz.ConsumeIntegralInRange<size_t>(consts_start, consts_end - 1)];
            Expr atom;
            int atom_kind = (profile == 0) ? fuzz.PickValueInArray({0, 3, 4, 5, 6}) :
                            (profile == 1) ? fuzz.PickValueInArray({0, 1, 2, 4, 6}) :
                            (profile == 2) ? fuzz.PickValueInArray({0, 1, 4, 6}) :
                                             fuzz.ConsumeIntegralInRange<int>(0, 6);
            switch (atom_kind) {
            case 0:
                atom = Mul::make(v1, c);
                break;
            case 1:
                atom = Div::make(v1, c);
                break;
            case 2:
                atom = Mod::make(v1, c);
                break;
            case 3:
                atom = Sub::make(v1, v2);
                break;
            case 4:
                atom = Add::make(Mul::make(v1, c), v2);
                break;
            case 5:
                atom = Mul::make(Sub::make(v1, v2), c);
                break;
            default:
                atom = Add::make(Mul::make(v1, c), c2);
                break;
            }
            pool.push_back(std::move(atom));
        }

        auto pick_operand = [&]() -> Expr {
            return pool[fuzz.ConsumeIntegralInRange<size_t>(0, pool.size() - 1)];
        };
        auto pick_var = [&]() -> Expr {
            return pool[fuzz.ConsumeIntegralInRange<size_t>(0, n_vars - 1)];
        };
        auto pick_const_or_var = [&]() -> Expr {
            if (fuzz.ConsumeBool()) {
                return pool[fuzz.ConsumeIntegralInRange<size_t>(consts_start, consts_end - 1)];
            }
            return pick_var();
        };

        static make_bin_op_fn cmps[] = {
            EQ::make, NE::make, LT::make, LE::make, GT::make, GE::make};

        const int steps = (profile == 2) ? 2 : fuzz.ConsumeIntegralInRange<int>(2, 4);
        for (int s = 0; s < steps; s++) {
            int op_kind;
            if (profile == 0) {
                op_kind = fuzz.PickValueInArray({0, 1, 5, 6});  // Add, Sub, Min, Max
            } else if (profile == 1) {
                op_kind = fuzz.PickValueInArray({0, 1, 2, 3, 4, 5, 6});  // Arith + Div/Mod
            } else if (profile == 2) {
                // Build one arithmetic term, then wrap in Select on the final step.
                op_kind = (s + 1 == steps) ? 7 : fuzz.PickValueInArray({0, 1, 2, 3, 5, 6});
            } else {
                op_kind = fuzz.ConsumeIntegralInRange<int>(0, 7);
            }

            Expr a, b;
            if (op_kind == 2 || op_kind == 3 || op_kind == 4) {
                a = (s > 0 && fuzz.ConsumeIntegralInRange<int>(0, 3) != 0) ? pool.back() :
                    (atoms_start < pool.size() && fuzz.ConsumeBool()) ?
                                                                             pool[fuzz.ConsumeIntegralInRange<size_t>(atoms_start, pool.size() - 1)] :
                                                                             pick_operand();
                b = fuzz.ConsumeIntegralInRange<int>(0, 3) != 0 ? pick_const_or_var() : pick_operand();
            } else if (op_kind == 7 || (s > 0 && fuzz.ConsumeIntegralInRange<int>(0, 3) != 0)) {
                if (fuzz.ConsumeBool()) {
                    a = pool.back();
                    b = pick_operand();
                } else {
                    a = pick_operand();
                    b = pool.back();
                }
            } else {
                a = (atoms_start < pool.size() && fuzz.ConsumeBool()) ?
                        pool[fuzz.ConsumeIntegralInRange<size_t>(atoms_start, pool.size() - 1)] :
                        pick_operand();
                b = pick_operand();
                if (fuzz.ConsumeBool()) {
                    std::swap(a, b);
                }
            }
            Expr next;
            switch (op_kind) {
            case 0:
                next = Add::make(a, b);
                break;
            case 1:
                next = Sub::make(a, b);
                break;
            case 2:
                next = Mul::make(a, b);
                break;
            case 3:
                next = Div::make(a, b);
                break;
            case 4:
                next = Mod::make(a, b);
                break;
            case 5:
                next = Min::make(a, b);
                break;
            case 6:
                next = Max::make(a, b);
                break;
            default: {
                Expr c1 = fuzz.ConsumeIntegralInRange<int>(0, 3) != 0 ? pick_var() : pick_operand();
                Expr c2 = fuzz.ConsumeBool() ? make_zero(val_t) : pick_const_or_var();
                if (fuzz.ConsumeBool()) {
                    std::swap(c1, c2);
                }
                Expr cond = fuzz.PickValueInArray(cmps)(c1, c2);
                next = Select::make(cond, a, b);
                break;
            }
            }
            pool.push_back(next);
            if (!is_bool_root) {
                out.push_back(std::move(next));
            }
        }

        if (is_bool_root) {
            Expr a = pool.back();
            Expr b = pick_operand();
            if (fuzz.ConsumeBool()) {
                std::swap(a, b);
            }
            out.push_back(fuzz.PickValueInArray(cmps)(a, b));
        }
    }

private:
    enum class OpKind : uint8_t {
        Leaf,
        Arithmetic,
        Bitwise,
        BoolBinary,
        Select,
        Cast,
        Reinterpret,
        BroadcastOfVector,
        RampOfVector,
        Not,
        BoolCond,
        ShuffleInterleave,
        ShuffleConcat,
        ShuffleSlice,
        VectorReduce,
        Let,
        Intrinsic,
        ControlIntrinsic,
    };

    int nodes_remaining = 128;
    int let_counter = 0;
    std::vector<std::pair<std::string, Type>> let_vars;
    std::vector<Expr> expr_pool;

    Expr record_and_return(Expr e) {
        if (gen_dag_reuse && expr_pool.size() < 32) {
            expr_pool.push_back(e);
        }
        return e;
    }

    Expr random_expr_impl(Type t, int depth, bool overflow_undef) {
        if (t.is_int() && t.bits() >= 32) {
            overflow_undef = true;
        }

        if (depth-- <= 0 || nodes_remaining <= 0) {
            return random_leaf(t, overflow_undef);
        }
        nodes_remaining--;

        if (gen_dag_reuse && !expr_pool.empty() && fuzz.ConsumeIntegralInRange<int>(0, 3) == 0) {
            size_t matches[32];
            size_t num_matches = 0;
            for (size_t i = 0; i < expr_pool.size() && num_matches < 32; i++) {
                if (expr_pool[i].type() == t) {
                    matches[num_matches++] = i;
                }
            }
            if (num_matches > 0) {
                return expr_pool[matches[fuzz.ConsumeIntegralInRange<size_t>(0, num_matches - 1)]];
            }
        }

        // Stack-allocated candidate list filtered upfront so scalar/non-bool
        // expressions never burn depth or entropy on inapplicable vector/bool ops.
        OpKind ops[19];
        int num_ops = 0;

        ops[num_ops++] = OpKind::Leaf;

        if (gen_arithmetic) {
            ops[num_ops++] = OpKind::Arithmetic;
        }
        if (gen_bitwise && !t.is_float()) {
            ops[num_ops++] = OpKind::Bitwise;
        }
        if (gen_bool_ops) {
            ops[num_ops++] = OpKind::BoolBinary;
            if (t.is_bool()) {
                ops[num_ops++] = OpKind::Not;
                ops[num_ops++] = OpKind::BoolCond;
            }
        }
        if (gen_select) {
            ops[num_ops++] = OpKind::Select;
        }
        if (gen_cast) {
            bool has_subtype = false;
            for (const Type &st : fuzz_types) {
                if (st != t.element_of() && st != Int(32)) {
                    has_subtype = true;
                    break;
                }
            }
            if (has_subtype) {
                ops[num_ops++] = OpKind::Cast;
            }
        }
        if (gen_reinterpret && !t.is_float() && (t.bits() * t.lanes() % 8 == 0)) {
            ops[num_ops++] = OpKind::Reinterpret;
        }
        if (gen_broadcast_of_vector && t.lanes() != 1) {
            ops[num_ops++] = OpKind::BroadcastOfVector;
        }
        if (gen_ramp_of_vector && t.lanes() != 1) {
            ops[num_ops++] = OpKind::RampOfVector;
        }
        if (gen_shuffles) {
            if (t.lanes() >= 4 && t.lanes() % 2 == 0) {
                ops[num_ops++] = OpKind::ShuffleInterleave;
                ops[num_ops++] = OpKind::ShuffleConcat;
            }
            if (t.lanes() <= 8) {
                ops[num_ops++] = OpKind::ShuffleSlice;
            }
        }
        if (gen_vector_reduce && t.lanes() * 2 <= 32) {
            ops[num_ops++] = OpKind::VectorReduce;
        }
        if (gen_let && let_vars.size() < 4) {
            ops[num_ops++] = OpKind::Let;
        }
        if (gen_intrinsics && !t.is_float() && !t.is_bool() && t.bits() <= 32) {
            ops[num_ops++] = OpKind::Intrinsic;
        }
        if (gen_control_intrinsics) {
            ops[num_ops++] = OpKind::ControlIntrinsic;
        }

        OpKind choice = ops[fuzz.ConsumeIntegralInRange<int>(0, num_ops - 1)];
        Expr e;

        switch (choice) {
        case OpKind::Leaf:
            e = random_leaf(t, overflow_undef);
            break;

        case OpKind::Arithmetic: {
            static make_bin_op_fn make_bin_op[] = {
                Add::make,
                Sub::make,
                Mul::make,
                Min::make,
                Max::make,
                Div::make,
                Mod::make,
                make_absd,
                make_abs,
            };
            const size_t n_ops = gen_arithmetic_abs ? std::size(make_bin_op) : 7;
            Expr a = random_expr_impl(t, depth, overflow_undef);
            Expr b = random_expr_impl(t, depth, overflow_undef);
            e = make_bin_op[fuzz.ConsumeIntegralInRange<size_t>(0, n_ops - 1)](a, b);
            break;
        }

        case OpKind::Bitwise: {
            static make_bin_op_fn make_bin_op[] = {
                make_bitwise_or,
                make_bitwise_and,
                make_bitwise_xor,
                make_bitwise_not,
                make_shift_right,
            };
            Expr a = random_expr_impl(t, depth, overflow_undef);
            Expr b = random_expr_impl(t, depth, overflow_undef);
            e = fuzz.PickValueInArray(make_bin_op)(a, b);
            break;
        }

        case OpKind::BoolBinary: {
            static make_bin_op_fn make_bin_op[] = {
                And::make,
                Or::make,
            };
            Expr a = random_expr_impl(t, depth, overflow_undef);
            Expr b = random_expr_impl(t, depth, overflow_undef);
            Type bool_with_lanes = Bool(t.lanes());
            a = cast(bool_with_lanes, a);
            b = cast(bool_with_lanes, b);
            e = cast(t, fuzz.PickValueInArray(make_bin_op)(a, b));
            break;
        }

        case OpKind::Select: {
            Expr c = random_condition(t, depth, true);
            Expr e1 = random_expr_impl(t, depth, overflow_undef);
            Expr e2 = random_expr_impl(t, depth, overflow_undef);
            e = select(c, e1, e2);
            break;
        }

        case OpKind::Cast: {
            std::vector<Type> subtypes;
            subtypes.reserve(fuzz_types.size());
            for (const Type &subtype : fuzz_types) {
                if (subtype != t.element_of() && subtype != Int(32)) {
                    subtypes.push_back(subtype);
                }
            }
            Type subtype = fuzz.PickValueInVector(subtypes).with_lanes(t.lanes());
            e = Cast::make(t, random_expr_impl(subtype, depth, overflow_undef));
            break;
        }

        case OpKind::Reinterpret: {
            int total_bits = t.bits() * t.lanes();
            int valid_widths[4];
            int nw = 0;
            for (int bw : {8, 16, 32, 64}) {
                if (total_bits % bw == 0) {
                    valid_widths[nw++] = bw;
                }
            }
            internal_assert(nw > 0) << t;
            int other_bits = valid_widths[fuzz.ConsumeIntegralInRange<int>(0, nw - 1)];
            int other_lanes = total_bits / other_bits;
            Type other = (fuzz.ConsumeBool() ? Int(other_bits) : UInt(other_bits)).with_lanes(other_lanes);
            e = Reinterpret::make(t, random_expr_impl(other, depth, false));
            break;
        }

        case OpKind::BroadcastOfVector: {
            int lanes = get_random_divisor(t.lanes());
            e = Broadcast::make(random_expr_impl(t.with_lanes(t.lanes() / lanes), depth, overflow_undef), lanes);
            break;
        }

        case OpKind::RampOfVector: {
            int lanes = get_random_divisor(t.lanes());
            Expr e1 = random_expr_impl(t.with_lanes(t.lanes() / lanes), depth, overflow_undef);
            Expr e2 = random_expr_impl(t.with_lanes(t.lanes() / lanes), depth, overflow_undef);
            e = Ramp::make(e1, e2, lanes);
            break;
        }

        case OpKind::Not:
            e = Not::make(random_expr_impl(t, depth, false));
            break;

        case OpKind::BoolCond: {
            bool has_float = false;
            Type float_t = Float(32);
            for (const Type &ft : fuzz_types) {
                if (ft.is_float()) {
                    has_float = true;
                    float_t = ft;
                    if (fuzz.ConsumeBool()) {
                        break;
                    }
                }
            }
            if (has_float && fuzz.ConsumeIntegralInRange<int>(0, 4) == 0) {
                Expr arg = random_expr_impl(float_t.with_lanes(t.lanes()), depth, false);
                switch (fuzz.ConsumeIntegralInRange<int>(0, 2)) {
                case 0:
                    e = Halide::is_finite(arg);
                    break;
                case 1:
                    e = Halide::is_inf(arg);
                    break;
                default:
                    e = Halide::is_nan(arg);
                    break;
                }
            } else {
                e = random_condition(random_type(t.lanes()), depth, false);
            }
            break;
        }

        case OpKind::ShuffleInterleave: {
            int half = t.lanes() / 2;
            Expr a = random_expr_impl(t.with_lanes(half), depth, false);
            Expr b = random_expr_impl(t.with_lanes(half), depth, false);
            e = Shuffle::make_interleave({a, b});
            break;
        }

        case OpKind::ShuffleConcat: {
            int half = t.lanes() / 2;
            Expr a = random_expr_impl(t.with_lanes(half), depth, false);
            Expr b = random_expr_impl(t.with_lanes(half), depth, false);
            e = Shuffle::make_concat({a, b});
            break;
        }

        case OpKind::ShuffleSlice: {
            int wider = t.lanes() * 2;
            Expr vec = random_expr_impl(t.with_lanes(wider), depth, false);
            int start = fuzz.ConsumeIntegralInRange(0, 1);
            e = Shuffle::make_slice(vec, start, 2, t.lanes());
            break;
        }

        case OpKind::VectorReduce: {
            int max_factor = std::min(4, 32 / t.lanes());
            int factor = fuzz.ConsumeIntegralInRange(2, max_factor);
            int input_lanes = t.lanes() * factor;
            auto op = t.is_bool() ?
                          fuzz.PickValueInArray({VectorReduce::And, VectorReduce::Or}) :
                          fuzz.PickValueInArray({VectorReduce::Add, VectorReduce::Mul, VectorReduce::Min, VectorReduce::Max});
            Expr val = random_expr_impl(t.with_lanes(input_lanes), depth, false);
            e = VectorReduce::make(op, val, t.lanes());
            break;
        }

        case OpKind::Let: {
            std::string name = "l" + std::to_string(let_counter++);
            Type vt = random_type(t.lanes());
            Expr val = random_expr_impl(vt, depth, false);
            size_t pool_mark = expr_pool.size();
            let_vars.emplace_back(name, vt);
            Expr body = random_expr_impl(t, depth, overflow_undef);
            let_vars.pop_back();
            expr_pool.resize(pool_mark);
            e = Let::make(name, val, body);
            break;
        }

        case OpKind::Intrinsic: {
            if (t.is_uint() && t.bits() >= 8 && fuzz.ConsumeIntegralInRange<int>(0, 5) == 0) {
                Type signed_t = t.with_code(halide_type_int);
                e = abs(random_expr_impl(signed_t, depth, signed_t.bits() >= 32));
                break;
            }
            Expr a = random_expr_impl(t, depth, overflow_undef);
            Expr b = random_expr_impl(t, depth, overflow_undef);
            switch (fuzz.ConsumeIntegralInRange<int>(0, 7)) {
            case 0:
                e = halving_add(a, b);
                break;
            case 1:
                e = rounding_halving_add(a, b);
                break;
            case 2:
                e = halving_sub(a, b);
                break;
            case 3:
                e = saturating_add(a, b);
                break;
            case 4:
                e = saturating_sub(a, b);
                break;
            case 5:
                e = likely(a);
                break;
            case 6: {
                if (t.bits() <= 16) {
                    Type wide = t.widen();
                    Expr wa = random_expr_impl(wide, depth, false);
                    int lsb = fuzz.ConsumeBool() ? 0 : t.bits();
                    e = extract_bits(t, wa, lsb);
                } else {
                    e = likely(a);
                }
                break;
            }
            default: {
                if (t.bits() >= 16) {
                    Type narrow = t.narrow();
                    Expr na = random_expr_impl(narrow, depth, false);
                    Expr nb = random_expr_impl(narrow, depth, false);
                    switch (fuzz.ConsumeIntegralInRange<int>(0, 2)) {
                    case 0:
                        e = cast(t, widening_add(na, nb));
                        break;
                    case 1:
                        e = cast(t, widening_sub(na, nb));
                        break;
                    default:
                        e = cast(t, widening_mul(na, nb));
                        break;
                    }
                } else {
                    e = saturating_add(a, b);
                }
                break;
            }
            }
            break;
        }

        case OpKind::ControlIntrinsic: {
            if (fuzz.ConsumeBool()) {
                // promise_clamped / unsafe_promise_clamped (often with
                // broadcast/leaf bounds in real Halide IR).
                auto make_pc_arg = [&]() {
                    if (t.is_vector() && fuzz.ConsumeBool()) {
                        int b_lanes = get_random_divisor(t.lanes());
                        return Broadcast::make(random_leaf(t.with_lanes(t.lanes() / b_lanes), overflow_undef), b_lanes);
                    }
                    return random_expr_impl(t, depth, overflow_undef);
                };
                Expr a = make_pc_arg();
                Expr lo = make_pc_arg();
                Expr hi = make_pc_arg();
                auto intrin = fuzz.ConsumeBool() ? Call::promise_clamped : Call::unsafe_promise_clamped;
                e = Call::make(t, intrin, {a, lo, hi}, Call::Intrinsic);
            } else {
                // 2-arg or 3-arg if_then_else, occasionally with an unreachable branch
                Expr cond = random_condition(random_scalar_type(), depth, false);
                auto make_branch = [&]() {
                    if (fuzz.ConsumeIntegralInRange<int>(0, 3) == 0) {
                        return Call::make(t, Call::unreachable, {}, Call::PureIntrinsic);
                    }
                    return random_expr_impl(t, depth, overflow_undef);
                };
                Expr tv = make_branch();
                if (fuzz.ConsumeBool()) {
                    Expr fv = make_branch();
                    e = Call::make(t, Call::if_then_else, {cond, tv, fv}, Call::PureIntrinsic);
                } else {
                    e = Call::make(t, Call::if_then_else, {cond, tv}, Call::PureIntrinsic);
                }
            }
            break;
        }
        }

        internal_assert(e.type() == t) << e.type() << " " << t << " " << e;
        return record_and_return(std::move(e));
    }
};

}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_FUZZ_RANDOM_EXPR_GENERATOR_H_
