#include "CodeGen_TileIR_Dev.h"

#include "CodeGen_GPU_Dev.h"
#include "CodeGen_Internal.h"
#include "Debug.h"
#include "DeviceArgument.h"
#include "FindIntrinsics.h"
#include "IROperator.h"
#include "MultiRamp.h"
#include "ExprUsesVar.h"
#include "FlattenNestedRamps.h"
#include "IREquality.h"
#include "IRMutator.h"
#include "IRVisitor.h"
#include "ModulusRemainder.h"
#include "Simplify.h"
#include "Substitute.h"
#include "Scope.h"
#include "StrictifyFloat.h"
#include "TileIR.h"

#include <fstream>
#include <optional>
#include <limits>
#include <sstream>

namespace Halide {
namespace Internal {

namespace {

using namespace TileIR;

// Rewrite signed Div/Mod as calls to div_round_to_zero / mod_round_to_zero
// (Tile IR's native DivIOp/RemIOp semantics) plus sign-correction. Halide's
// IR Div/Mod are Euclidean; Tile IR's are truncating toward zero. We do
// this as a Stmt-level pre-pass to amortize simplify+CSE once over the
// whole kernel rather than blowing up the Expr tree at every Div/Mod site.
class LowerEuclideanDivMod : public IRMutator {
    using IRMutator::visit;

    Expr visit(const Div *op) override {
        if (op->type.is_int()) {
            return mutate(lower_euclidean_div(op->a, op->b));
        }
        return IRMutator::visit(op);
    }

    Expr visit(const Mod *op) override {
        if (op->type.is_int()) {
            return mutate(lower_euclidean_mod(op->a, op->b));
        }
        return IRMutator::visit(op);
    }
};


// Pattern-match a Halide VectorReduce(Add, Mul(A, B), M*N) + Load(acc)
// inside a Store and rewrite it to a Call to "tile_ir_mmaf" carrying
// the 2D-tile flat loads as first-class 1D Halide vectors. The Tile IR
// backend lowers that call to cuda_tile.mmaf via reshape ops.
class LowerMma : public IRMutator {
    using IRMutator::visit;

    // Stack of enclosing For loop names (Serial/Unrolled), needed so the
    // Store visitor can decompose addresses in terms of the innermost
    // loop variable.
    std::vector<std::string> for_stack;

    Stmt visit(const For *op) override {
        if (op->for_type == ForType::Serial ||
            op->for_type == ForType::Unrolled) {
            for_stack.push_back(op->name);
            Stmt result = IRMutator::visit(op);
            for_stack.pop_back();
            return result;
        }
        return IRMutator::visit(op);
    }

    // Peel off casts / bitcasts that only change element type.
    static Expr strip_cast(const Expr &e) {
        if (auto c = e.as<Cast>()) return c->value;
        return e;
    }

    // Split a simplify()'d expression into a (non-const part) + (const).
    // The simplifier canonicalizes Add/Sub trees so any constant lands
    // on the right of the root Add, which makes this a simple peek.
    static void split_off_const(const Expr &e_in,
                                Expr &non_const_part,
                                int64_t &const_part) {
        Expr e = simplify(e_in);
        if (const IntImm *c = e.as<IntImm>()) {
            const_part = c->value;
            non_const_part = make_zero(e.type());
            return;
        }
        if (const Add *a = e.as<Add>()) {
            if (const IntImm *c = a->b.as<IntImm>()) {
                const_part = c->value;
                non_const_part = a->a;
                return;
            }
        }
        const_part = 0;
        non_const_part = e;
    }

    // Decompose `e` as a*var + b where a doesn't depend on var. Returns
    // false if e isn't linear in var.
    static bool linear_decomp(const Expr &e, const std::string &var,
                              Expr &a, Expr &b) {
        if (!expr_uses_var(e, var)) {
            a = make_zero(e.type());
            b = e;
            return true;
        }
        if (auto v = e.as<Variable>()) {
            if (v->name == var) {
                a = make_one(e.type());
                b = make_zero(e.type());
                return true;
            }
            return false;
        }
        if (auto add = e.as<Add>()) {
            Expr a1, b1, a2, b2;
            if (!linear_decomp(add->a, var, a1, b1)) return false;
            if (!linear_decomp(add->b, var, a2, b2)) return false;
            a = simplify(a1 + a2);
            b = simplify(b1 + b2);
            return true;
        }
        if (auto sub = e.as<Sub>()) {
            Expr a1, b1, a2, b2;
            if (!linear_decomp(sub->a, var, a1, b1)) return false;
            if (!linear_decomp(sub->b, var, a2, b2)) return false;
            a = simplify(a1 - a2);
            b = simplify(b1 - b2);
            return true;
        }
        if (auto mul = e.as<Mul>()) {
            Expr a1, b1, a2, b2;
            if (!linear_decomp(mul->a, var, a1, b1)) return false;
            if (!linear_decomp(mul->b, var, a2, b2)) return false;
            // (a1*v + b1)(a2*v + b2) — quadratic unless a1*a2 == 0.
            if (!is_const_zero(simplify(a1 * a2))) return false;
            a = simplify(a1 * b2 + a2 * b1);
            b = simplify(b1 * b2);
            return true;
        }
        return false;
    }

    Stmt visit(const Store *store_op) override {
        auto fail = [&](const char *why) {
            debug(3) << "LowerMma: not matching " << store_op->name << ": " << why << "\n";
        };
        const Add *add = store_op->value.as<Add>();
        if (!add) { fail("not Add"); return IRMutator::visit(store_op); }

        Expr a_stripped = strip_cast(add->a);
        Expr b_stripped = strip_cast(add->b);

        const VectorReduce *vr = nullptr;
        Expr acc_side;
        if (auto *v = a_stripped.as<VectorReduce>()) { vr = v; acc_side = b_stripped; }
        else if (auto *v = b_stripped.as<VectorReduce>()) { vr = v; acc_side = a_stripped; }
        if (!vr || vr->op != VectorReduce::Add) { fail("no VectorReduce::Add"); return IRMutator::visit(store_op); }

        // acc must be a Load of the same buffer at the same index.
        const Load *acc_ld = acc_side.as<Load>();
        if (!acc_ld || acc_ld->name != store_op->name) { fail("acc not self-load"); return IRMutator::visit(store_op); }
        if (!equal(acc_ld->index, store_op->index)) { fail("acc idx mismatch"); return IRMutator::visit(store_op); }

        // The body of the reduce should be Mul(lhs, rhs).
        const Mul *mul = vr->value.as<Mul>();
        if (!mul) { fail("reduce body not Mul"); return IRMutator::visit(store_op); }

        int MN = vr->type.lanes();
        int MNK = mul->type.lanes();
        if (MN == 0 || MNK % MN != 0) { fail("MN/MNK mismatch"); return IRMutator::visit(store_op); }
        int K = MNK / MN;
        Halide::Type acc_type = vr->type;
        debug(3) << "LowerMma: MN=" << MN << " MNK=" << MNK << " K=" << K << "\n";

        // Each operand is a (possibly cast, broadcast, or transposed) load.
        // In lane order (k, n, m) from innermost out, A doesn't depend on n
        // and B doesn't depend on m.
        MultiRamp lhs_mr, rhs_mr;
        const Load *lhs_ld = is_load_of_multiramp(mul->a, Scope<Expr>::empty_scope(), &lhs_mr);
        const Load *rhs_ld = is_load_of_multiramp(mul->b, Scope<Expr>::empty_scope(), &rhs_mr);
        if (!lhs_ld || !rhs_ld) { fail("A or B not Load of multiramp"); return IRMutator::visit(store_op); }

        const Load *A_ld = nullptr, *B_ld = nullptr;
        Expr A_base, A_os, A_is, B_ib, B_is, B_os;
        int M = 0, N = 0;
        for (int m = 1; m <= MN && !A_ld; m++) {
            if (MN % m != 0) continue;
            int n = MN / m;
            std::vector<int> shape{K, n, m};
            std::vector<Expr> ls, rs;
            if (!lhs_mr.strides_for_shape(shape, &ls) ||
                !rhs_mr.strides_for_shape(shape, &rs)) {
                continue;
            }
            auto is_a = [](const std::vector<Expr> &s) {
                return is_const_zero(s[1]) && !is_const_zero(s[0]) && !is_const_zero(s[2]);
            };
            auto is_b = [](const std::vector<Expr> &s) {
                return is_const_zero(s[2]) && !is_const_zero(s[0]) && !is_const_zero(s[1]);
            };
            const MultiRamp *a_mr = nullptr, *b_mr = nullptr;
            const std::vector<Expr> *as = nullptr, *bs = nullptr;
            if (is_a(ls) && is_b(rs)) {
                A_ld = lhs_ld, a_mr = &lhs_mr, as = &ls;
                B_ld = rhs_ld, b_mr = &rhs_mr, bs = &rs;
            } else if (is_a(rs) && is_b(ls)) {
                A_ld = rhs_ld, a_mr = &rhs_mr, as = &rs;
                B_ld = lhs_ld, b_mr = &lhs_mr, bs = &ls;
            } else {
                continue;
            }
            M = m;
            N = n;
            A_base = a_mr->base;
            A_is = (*as)[0];
            A_os = (*as)[2];
            B_ib = b_mr->base;
            B_is = (*bs)[0];
            B_os = (*bs)[1];
        }
        if (!A_ld) { fail("operands are not an MxK by KxN matrix multiply"); return IRMutator::visit(store_op); }
        if (!is_const_one(A_ld->predicate) || !is_const_one(B_ld->predicate)) {
            fail("predicated operand load");
            return IRMutator::visit(store_op);
        }
        debug(3) << "LowerMma: M=" << M << " N=" << N << " K=" << K << "\n";

        // Pass the matrix-load *structure* through to the codegen as a
        // Call intrinsic. The Tile IR backend will build a TMA-style
        // tensor_view + partition_view per matrix and emit a single
        // OpLoadViewTkoOp per matrix, which is what tileiras needs to
        // actually fold into MMA.
        //
        // For the partition_view path we need to express the per-tile
        // base as `tile_coord_axis * tile_extent_axis * stride_axis`
        // (so we can divide each axis-base by `(tile_extent * stride)`
        // to recover the tile coord). Verify this decomposition holds.
        Halide::Type A_elem = A_ld->type.element_of();
        Halide::Type B_elem = B_ld->type.element_of();

        // Try to decompose `base` as `tile_coord * (tile_extent*stride)
        // + extra_offset`. First try the easy "exact divide" case (works
        // when there are no symbolic input mins). If that fails, look
        // for a free Variable in `base` whose coefficient under
        // linear_decomp equals `tile_extent*stride` — that's the tile
        // coord, and the rest is a flat-element offset that the codegen
        // will fold into the buffer ptr via OffsetOp.
        auto try_tile_coord = [&](const Expr &base, int tile_extent,
                                  const Expr &stride,
                                  Expr &tile_coord,
                                  Expr &extra_offset) -> bool {
            Expr divisor = simplify(IntImm::make(Int(32), tile_extent) * stride);
            Expr coord = simplify(base / divisor);
            Expr residual = simplify(base - coord * divisor);
            if (is_const_zero(residual)) {
                tile_coord = coord;
                extra_offset = make_zero(Int(32));
                return true;
            }
            // Walk `base`, collect free Variable names, try each as the
            // candidate tile-coord variable.
            class FindVars : public IRVisitor {
            public:
                std::vector<std::string> names;
                using IRVisitor::visit;
                void visit(const Variable *v) override {
                    if (std::find(names.begin(), names.end(), v->name) ==
                        names.end()) {
                        names.push_back(v->name);
                    }
                }
            } finder;
            base.accept(&finder);
            for (const std::string &vname : finder.names) {
                Expr a, b;
                if (!linear_decomp(base, vname, a, b)) continue;
                Expr diff = simplify(a - divisor);
                if (!is_const_zero(diff)) continue;
                tile_coord = Variable::make(Int(32), vname);
                extra_offset = b;
                return true;
            }
            return false;
        };

        // Identify the innermost enclosing Serial loop variable so we
        // can split B_ib into a K-tile contribution (varies with the
        // loop var) and an N-tile contribution (doesn't).
        if (for_stack.empty()) return IRMutator::visit(store_op);
        const std::string &loop_var = for_stack.back();

        // The K-tile part of A's base is the part that varies with loop_var.
        Expr A_k_coeff, A_ob;
        if (!linear_decomp(A_base, loop_var, A_k_coeff, A_ob)) {
            debug(3) << "LowerMma fail: linear_decomp A_base=" << A_base << " loop_var=" << loop_var << "\n";
            return IRMutator::visit(store_op);
        }
        Expr A_ib = simplify(A_k_coeff * Variable::make(Int(32), loop_var));

        Expr A_i_tile, A_k_tile, A_i_extra, A_k_extra;
        if (!try_tile_coord(A_ob, M, A_os, A_i_tile, A_i_extra)) {
            debug(3) << "LowerMma fail: A_ob tile_coord A_ob=" << A_ob << " M=" << M << " A_os=" << A_os << "\n";
            return IRMutator::visit(store_op);
        }
        if (!try_tile_coord(A_ib, K, A_is, A_k_tile, A_k_extra)) {
            debug(3) << "LowerMma fail: A_ib tile_coord A_ib=" << A_ib << " K=" << K << " A_is=" << A_is << "\n";
            return IRMutator::visit(store_op);
        }
        // Combined extra-offset for A is the sum of the two axes' residuals.
        Expr A_extra = simplify(A_i_extra + A_k_extra);

        // B_ib = K_tile * (K * B_is) + N_tile * (N * B_os).
        // K-tile is the part that varies with `loop_var`; N-tile is the
        // residual. Use a linear decomposition rather than `%` so we
        // don't depend on the simplifier knowing the bound on N_tile.
        Expr B_a_loop, B_b_loop;
        if (!linear_decomp(B_ib, loop_var, B_a_loop, B_b_loop)) {
            debug(3) << "LowerMma fail: linear_decomp B_ib=" << B_ib << " loop_var=" << loop_var << "\n";
            return IRMutator::visit(store_op);
        }
        // B_a_loop is the coefficient of `loop_var` in B_ib (as a
        // const-or-no-loop-var expr), and B_b_loop is the rest.
        Expr K_axis_total_stride = simplify(IntImm::make(Int(32), K) * B_is);
        Expr N_axis_total_stride = simplify(IntImm::make(Int(32), N) * B_os);
        // K_tile = B_a_loop / (K * B_is) * loop_var  (= loop_var when
        //   coefficient matches exactly).
        // The general form we accept:
        //   B_ib = (c1 * loop_var + c2) * (K * B_is)  // K-tile address
        //         + N_tile_expr * (N * B_os)           // N-tile address
        //         + extra                               // pointer offset
        // where c1, c2 are non-negative integer constants. c1 > 1 falls
        // out of `unroll(ko, c1)` schedules: each loop iteration covers
        // c1 K-tiles back-to-back.
        const IntImm *Kis_imm = K_axis_total_stride.as<IntImm>();
        if (!Kis_imm) {
            debug(3) << "LowerMma fail: K_axis_total_stride non-const " << K_axis_total_stride << "\n";
            return IRMutator::visit(store_op);
        }
        int64_t Kis = Kis_imm->value;

        Expr B_a_loop_s = simplify(B_a_loop);
        const IntImm *a_imm = B_a_loop_s.as<IntImm>();
        if (!a_imm || a_imm->value <= 0 || Kis <= 0 || a_imm->value % Kis != 0) {
            debug(3) << "LowerMma fail: B_a_loop=" << B_a_loop_s
                                 << " not a positive integer multiple of K*B_is=" << Kis << "\n";
            return IRMutator::visit(store_op);
        }
        int64_t c1 = a_imm->value / Kis;

        // Pull the constant integer part out of B_b_loop, then fold any
        // K-aligned portion of it into c2.
        int64_t b_const = 0;
        Expr b_no_const;
        split_off_const(B_b_loop, b_no_const, b_const);
        int64_t c2 = b_const / Kis;
        int64_t b_const_residual = b_const - c2 * Kis;
        Expr B_n_input = b_no_const;
        if (b_const_residual != 0) {
            B_n_input = simplify(B_n_input + IntImm::make(Int(32), b_const_residual));
        }

        Expr B_k_tile;
        if (c1 == 1 && c2 == 0) {
            B_k_tile = Variable::make(Int(32), loop_var);
        } else {
            Expr lv = Variable::make(Int(32), loop_var);
            B_k_tile = simplify(IntImm::make(Int(32), c1) * lv +
                                IntImm::make(Int(32), c2));
        }

        Expr B_n_tile, B_n_extra;
        if (!try_tile_coord(B_n_input, N, B_os, B_n_tile, B_n_extra)) {
            debug(3) << "LowerMma fail: B_n tile_coord B_n_input=" << B_n_input << " N=" << N << " B_os=" << B_os << "\n";
            return IRMutator::visit(store_op);
        }
        Expr B_extra = B_n_extra;

        // See TileIR_Emitter::mmaf_num_args for the argument layout.
        Expr A_id_load = Load::make(A_elem, A_ld->name, IntImm::make(Int(32), 0),
                                    A_ld->image, A_ld->param,
                                    const_true(), ModulusRemainder(), false);
        Expr B_id_load = Load::make(B_elem, B_ld->name, IntImm::make(Int(32), 0),
                                    B_ld->image, B_ld->param,
                                    const_true(), ModulusRemainder(), false);
        Expr mma_call = Call::make(acc_type, "tile_ir_mmaf",
            {A_id_load, A_i_tile, A_k_tile, A_os, A_is, A_extra,
             B_id_load, B_k_tile, B_n_tile, B_is, B_os, B_extra,
             acc_side,
             IntImm::make(Int(32), M),
             IntImm::make(Int(32), K),
             IntImm::make(Int(32), N)},
            Call::Intrinsic);

        return store_op->with(mma_call, store_op->index, store_op->predicate,
                              store_op->alignment);
    }
};

// Per-op encoding follows the pattern generated by cuda-tile-tblgen:
//   opcode(varint)
//   [numResults(varint) if op.isVariadic() -- true when op has ANY Variadic operands OR results]
//   resultTypeIndices(varint per result)
//   [flags(varint) if any optional attrs/operands]
//   attributes (in ODS declaration order, inline for enums, self-contained for others)
//   operands (varint indices, with size prefix if variadic/optional operands)
//   [regions if any]

// A vector store the emitter writes as one multi-dimensional tile: its index
// is a multiramp with constant positive strides that decrease and don't
// overlap from the outermost dimension in, and power-of-two extents. Fills
// in the strides and extents outermost first.
bool is_tile_store(const Store *op, MultiRamp *mr,
                   std::vector<int64_t> *strides, std::vector<int64_t> *extents) {
    if (op->value.type().is_scalar() ||
        !is_const_one(op->predicate) ||
        !is_multiramp(op->index, Scope<Expr>::empty_scope(), mr)) {
        return false;
    }
    const int d = (int)mr->lanes.size();
    strides->resize(d);
    extents->resize(d);
    for (int i = 0; i < d; i++) {
        const IntImm *s = mr->strides[d - 1 - i].as<IntImm>();
        int64_t e = mr->lanes[d - 1 - i];
        if (!s || s->value <= 0 || (e & (e - 1))) {
            return false;
        }
        (*strides)[i] = s->value;
        (*extents)[i] = e;
    }
    for (int i = 0; i + 1 < d; i++) {
        if ((*strides)[i] < (*strides)[i + 1] * (*extents)[i + 1]) {
            return false;
        }
    }
    return true;
}

class TileIR_Emitter : public IRVisitor {
public:
    TileIR_Emitter(TileIR::Module &mod, TileIR::Function &func, std::string arch)
        : arch(std::move(arch)), module(mod), function(func) {
    }

    uint32_t current_id = 0;
    Scope<uint32_t> symbol_table;
    // The sm_XX that optimization hints are keyed on. tileiras ignores hints
    // keyed on any other architecture than the one it compiles for.
    const std::string arch;
    std::map<std::string, Halide::Type> buffer_elem_types;

    // ---- Register tiles ------------------------------------------------
    // Allocations whose every Load/Store is a full-tile access at one
    // canonical index get promoted to live entirely as SSA tile values.
    // No global allocation, no Load/Store traffic — the value is just
    // whatever `current_id` says, threaded through enclosing serial For
    // loops as iter_args.
    struct RegTile {
        uint32_t current_id;          // SSA id of the tile's current value
        uint32_t tile_type_idx;       // Tile IR type index for the tile
        Halide::Type halide_type;     // Halide vector type
    };
    Scope<RegTile> reg_tiles;
    // For each promoted Allocate, a canonical (let-substituted, simplified)
    // index Expr so we can match future Loads/Stores against it. Keyed
    // by buffer name.
    std::map<std::string, Expr> reg_tile_index;

    // Active LetStmt bindings (mirroring the IR scope). Used to
    // canonicalize index expressions when matching a Load/Store against
    // a register-tile's expected index. Distinct from `symbol_table`,
    // which holds SSA ids; this map holds the original Halide Exprs.
    std::map<std::string, Expr> active_lets;

    // Substitute all active lets and simplify, so two indices that are
    // equivalent after let-folding compare equal.
    Expr canonicalize_index(const Expr &e) {
        if (active_lets.empty()) return simplify(e);
        return simplify(substitute(active_lets, e));
    }

    // Walks the body of an Allocate and decides whether the named
    // buffer's accesses are all (a) full-tile (lanes == total_extent),
    // (b) Ramp(_, 1, total_extent) shape, and (c) the same canonical
    // index. If so, returns the canonical index Expr (the value to
    // match Loads/Stores against later); otherwise returns an undefined
    // Expr.
    class RegisterTileAnalyzer : public IRVisitor {
    public:
        std::string buf_name;
        int total_extent = 0;
        bool ok = true;
        Expr canonical;
        Halide::Type halide_type;
        std::map<std::string, Expr> active_lets;
        // Names of loop variables introduced inside the body. If a Store
        // index depends on one of these, the access isn't loop-invariant
        // and we can't canonicalize.
        std::vector<std::string> inner_loop_vars;

        using IRVisitor::visit;
        void visit(const LetStmt *op) override {
            active_lets[op->name] = op->value;
            op->body.accept(this);
            active_lets.erase(op->name);
        }
        void visit(const Let *op) override {
            active_lets[op->name] = op->value;
            op->body.accept(this);
            active_lets.erase(op->name);
        }
        void visit(const For *op) override {
            inner_loop_vars.push_back(op->name);
            IRVisitor::visit(op);
            inner_loop_vars.pop_back();
        }
        void check(const Expr &idx, const Halide::Type &val_type) {
            if (!ok) return;
            if (val_type.lanes() != total_extent) { ok = false; return; }
            Expr canon = active_lets.empty() ? simplify(idx)
                                             : simplify(substitute(active_lets, idx));
            const Ramp *r = canon.as<Ramp>();
            if (!r || r->lanes != total_extent || !is_const_one(r->stride)) {
                ok = false; return;
            }
            // The base must not depend on any loop variable introduced
            // inside this Allocate's scope (otherwise the access is not
            // loop-invariant and the slice isn't promotable).
            for (const std::string &v : inner_loop_vars) {
                if (expr_uses_var(r->base, v)) { ok = false; return; }
            }
            if (canonical.defined() && !equal(canonical, canon)) { ok = false; return; }
            canonical = canon;
            halide_type = val_type;
        }
        void visit(const Load *op) override {
            if (op->name == buf_name) check(op->index, op->type);
            IRVisitor::visit(op);
        }
        void visit(const Store *op) override {
            if (op->name == buf_name) check(op->index, op->value.type());
            IRVisitor::visit(op);
        }
        // We don't try to handle nested Allocates of the same name.
        void visit(const Allocate *op) override {
            if (op->name == buf_name) { ok = false; return; }
            IRVisitor::visit(op);
        }
    };

    // Pre-walk a For body looking for which currently-promoted register
    // tiles get written. Returns those names in source order.
    class FindRegTileWrites : public IRVisitor {
    public:
        const Scope<RegTile> *reg_tiles;
        std::vector<std::string> written;
        using IRVisitor::visit;
        void visit(const Store *op) override {
            if (reg_tiles->contains(op->name) &&
                std::find(written.begin(), written.end(), op->name) == written.end()) {
                written.push_back(op->name);
            }
            IRVisitor::visit(op);
        }
    };

private:
    TileIR::Module &module;
    TileIR::Function &function;

    // Track number of operations emitted in the current block scope.
    // Used by ForOp/IfOp to write numOps for region blocks.
    uint32_t op_count = 0;

    Encoder &body() {
        return function.body;
    }

    uint32_t alloc_id() {
        return function.alloc_id();
    }

    // Write an opcode varint and increment the op counter.
    void emit_op(Opcode opcode) {
        body().write_varint(static_cast<uint64_t>(opcode));
        op_count++;
    }

    // Begin a block scope: swap the encoder to a temporary one, reset op_count.
    // Returns saved state (encoder bytes, op_count, ssa_id) for restoration.
    struct BlockScope {
        Encoder saved_body;
        uint32_t saved_op_count;
        uint32_t saved_next_ssa_id;
        uint32_t saved_current_token;
    };

    BlockScope begin_block_scope() {
        BlockScope scope;
        scope.saved_op_count = op_count;
        scope.saved_next_ssa_id = function.next_ssa_id;
        scope.saved_current_token = current_token;
        op_count = 0;
        // Callers that order the region against outer memory ops set
        // current_token after this.
        current_token = UINT32_MAX;
        std::swap(scope.saved_body, function.body);
        return scope;
    }

    // End a block scope: write block header (numArgs, argTypes, numOps) + body
    // to the restored encoder, and roll back SSA IDs.
    void end_block_scope(BlockScope &scope, const std::vector<uint32_t> &arg_type_idxs) {
        uint32_t block_op_count = op_count;
        Encoder block_body;
        std::swap(block_body, function.body);
        // Restore the original encoder
        std::swap(scope.saved_body, function.body);

        // Write block header
        body().write_varint(arg_type_idxs.size());  // numArgs
        for (auto tid : arg_type_idxs) {
            body().write_varint(tid);  // arg type
        }
        body().write_varint(block_op_count);  // numOps

        // Write block body bytes
        body().write_bytes(block_body.data().data(), block_body.size());

        // Restore op count, SSA IDs, and token (block scope is local)
        op_count = scope.saved_op_count;
        function.next_ssa_id = scope.saved_next_ssa_id;
        current_token = scope.saved_current_token;
    }

    // Get the tile type index for a Halide type. In Tile IR, everything is a tile.
    uint32_t type_idx(const Halide::Type &t) {
        return module.types.get_type_idx(t);
    }

    // Get a rank-1 tile type, even for lanes==1. Needed for ExtractOp results
    // which must match the rank of their source (rank 1). Pads to power of 2.
    uint32_t type_idx_1d(const Halide::Type &elem_type, int lanes) {
        return module.types.get_1d_tile_type_idx(elem_type, lanes);
    }

    // Get a rank-1 tile type with exact lane count (no padding).
    // Use for CatOp results where size must = sum of input sizes.
    uint32_t type_idx_exact_1d(const Halide::Type &elem_type, int lanes) {
        return module.types.get_exact_1d_tile_type_idx(elem_type, lanes);
    }

    // --- Float binary ops: AddFOp, SubFOp, MulFOp, DivFOp ---
    // Format: opcode | resultType | flags(varint, 1 bit for flush_to_zero UnitAttr) |
    //         rounding_mode(varint enum) | lhs(varint) | rhs(varint)
    uint32_t emit_float_binop(Opcode op, const Halide::Type &t, uint32_t lhs, uint32_t rhs) {
        uint32_t id = alloc_id();
        emit_op(op);
        body().write_varint(type_idx(t));
        body().write_varint(0);                                        // flags: flush_to_zero = not present (bit 0 = 0)
        body().write_varint(static_cast<uint32_t>(RoundNearestEven));  // rounding_mode
        body().write_varint(lhs);
        body().write_varint(rhs);
        return id;
    }

    // --- Integer binary ops with optional overflow: AddIOp, SubIOp, MulIOp, ShLIOp ---
    // Format: opcode | resultType | flags(varint, 1 bit for overflow DefaultValuedAttr) |
    //         [overflow(varint enum) if flag set] | lhs(varint) | rhs(varint)
    uint32_t emit_int_binop_overflow(Opcode op, const Halide::Type &t, uint32_t lhs, uint32_t rhs) {
        uint32_t id = alloc_id();
        emit_op(op);
        body().write_varint(type_idx(t));
        body().write_varint(0);  // flags: overflow not present (uses default NONE)
        body().write_varint(lhs);
        body().write_varint(rhs);
        return id;
    }

    // --- Simple binary ops with no attrs: AndIOp, OrIOp, XOrIOp, RemFOp ---
    // Format: opcode | resultType | lhs(varint) | rhs(varint)
    uint32_t emit_simple_binop(Opcode op, const Halide::Type &t, uint32_t lhs, uint32_t rhs) {
        uint32_t id = alloc_id();
        emit_op(op);
        body().write_varint(type_idx(t));
        body().write_varint(lhs);
        body().write_varint(rhs);
        return id;
    }

    // --- Unary ops with no attrs: AbsFOp, AbsIOp, NegFOp, NegIOp, BitcastOp, ReshapeOp ---
    // Format: opcode | resultType | source(varint)
    uint32_t emit_unary_op(Opcode op, const Halide::Type &t, uint32_t src) {
        uint32_t id = alloc_id();
        emit_op(op);
        body().write_varint(type_idx(t));
        body().write_varint(src);
        return id;
    }

    // Broadcast a scalar tile to a vector tile.
    // BroadcastOp requires same rank, so we reshape scalar (rank 0) to
    // tile<1xT> first, then broadcast to tile<NxT>.
    uint32_t emit_broadcast(const Halide::Type &result_type, uint32_t src) {
        internal_assert(result_type.lanes() > 1);
        // Reshape: tile<T> → tile<1xT>
        uint32_t scalar_idx = module.types.add_scalar(result_type.element_of());
        uint32_t tile_1_idx = module.types.add_tile({1}, scalar_idx);
        uint32_t reshaped = alloc_id();
        emit_op(OpReshapeOp);
        body().write_varint(tile_1_idx);
        body().write_varint(src);

        // Broadcast: tile<1xT> → tile<NxT>
        uint32_t id = alloc_id();
        emit_op(OpBroadcastOp);
        body().write_varint(type_idx(result_type));
        body().write_varint(reshaped);
        return id;
    }

    // Emit an ExtractOp. ExtractOp requires AllRanksMatch, so when extracting
    // from a 1D source to get a scalar result, we extract tile<1xT> then reshape.
    uint32_t emit_extract(const Halide::Type &result_type, uint32_t src_id,
                          int src_lanes, uint32_t index_id) {
        // ExtractOp result must have same rank as source.
        // Source is 1D (tile<NxT>), so result must be 1D too.
        Halide::Type elem_type = result_type.element_of();
        int result_lanes = result_type.lanes();
        bool need_reshape = (src_lanes > 1 && result_lanes <= 1);

        // Result type for ExtractOp must be rank 1 to match the rank-1 source.
        // Use type_idx_1d to force rank 1 even for single-lane results.
        int extract_lanes = need_reshape ? 1 : result_lanes;
        uint32_t extract_type_idx = type_idx_1d(elem_type, extract_lanes);

        uint32_t id = alloc_id();
        emit_op(OpExtractOp);
        body().write_varint(1);  // numResults (isVariadic)
        body().write_varint(extract_type_idx);
        body().write_varint(2);  // numOperands: source + 1 index
        body().write_varint(src_id);
        body().write_varint(index_id);

        if (need_reshape) {
            // Reshape tile<1xT> → tile<T>
            uint32_t scalar_id = alloc_id();
            emit_op(OpReshapeOp);
            body().write_varint(type_idx(elem_type));
            body().write_varint(id);
            return scalar_id;
        }
        return id;
    }

    // Emit a ConstantOp for DenseIntOrFPElements
    // Format: opcode | resultType | value_attr(self-contained DenseElements)
    uint32_t emit_constant_int(const Halide::Type &t, int64_t value) {
        uint32_t id = alloc_id();
        emit_op(OpConstantOp);
        body().write_varint(type_idx(t));
        // DenseIntOrFPElementsAttr: just the constant pool index (not self-contained;
        // the type is inferred from the result type via AllTypesMatch constraint).

        // Build raw data for the constant pool
        std::vector<uint8_t> raw;
        int bytes = t.bits() / 8;
        if (t.is_bool()) bytes = 1;
        if (bytes == 0) bytes = 4;
        uint64_t uval;
        memcpy(&uval, &value, sizeof(uval));
        if (t.is_bool()) {
            // i1 payloads are bit-packed; one all-ones byte is a valid
            // splat for any lane count.
            uval = value ? 0xFF : 0;
        }
        for (int i = 0; i < bytes; i++) {
            raw.push_back(static_cast<uint8_t>((uval >> (i * 8)) & 0xFF));
        }
        uint32_t pool_idx = module.constants.add(raw);
        body().write_varint(pool_idx);
        return id;
    }

    uint32_t emit_constant_float(const Halide::Type &t, double value) {
        uint32_t id = alloc_id();
        emit_op(OpConstantOp);
        body().write_varint(type_idx(t));

        std::vector<uint8_t> raw;
        if (t.bits() == 64) {
            raw.resize(8);
            memcpy(raw.data(), &value, 8);
        } else {
            float fval = static_cast<float>(value);
            raw.resize(4);
            memcpy(raw.data(), &fval, 4);
        }
        uint32_t pool_idx = module.constants.add(raw);
        body().write_varint(pool_idx);
        return id;
    }

    using IRVisitor::visit;

    void visit(const IntImm *op) override {
        current_id = emit_constant_int(op->type, op->value);
    }

    void visit(const UIntImm *op) override {
        current_id = emit_constant_int(op->type, static_cast<int64_t>(op->value));
    }

    void visit(const FloatImm *op) override {
        current_id = emit_constant_float(op->type, op->value);
    }

    void visit(const StringImm *op) override {
        internal_error << "StringImm not supported in Tile IR codegen\n";
    }

    void visit(const Variable *op) override {
        if (symbol_table.contains(op->name)) {
            current_id = symbol_table.get(op->name);
        } else {
            internal_error << "Undefined variable in Tile IR codegen: " << op->name << "\n";
        }
    }

    void visit(const Cast *op) override {
        op->value.accept(this);
        uint32_t val_id = current_id;
        Halide::Type src = op->value.type();
        Halide::Type dst = op->type;

        if (src.is_float() && dst.is_float()) {
            // FToFOp: resultType | flags(1 bit: rounding_mode DefaultValuedAttr) |
            //         [rounding_mode if flag set] | source
            uint32_t id = alloc_id();
            emit_op(OpFToFOp);
            body().write_varint(type_idx(dst));
            body().write_varint(RoundNearestEven);
            body().write_varint(val_id);
            current_id = id;
        } else if ((src.is_int() || src.is_uint()) && dst.is_float()) {
            // IToFOp: resultType | signedness(enum) | rounding_mode(enum) | source
            uint32_t id = alloc_id();
            emit_op(OpIToFOp);
            body().write_varint(type_idx(dst));
            body().write_varint(static_cast<uint32_t>(src.is_uint() ? SignednessUnsigned : SignednessSigned));
            body().write_varint(static_cast<uint32_t>(RoundNearestEven));
            body().write_varint(val_id);
            current_id = id;
        } else if (src.is_float() && (dst.is_int() || dst.is_uint())) {
            // FToIOp: resultType | signedness(enum) | rounding_mode(enum) | source
            uint32_t id = alloc_id();
            emit_op(OpFToIOp);
            body().write_varint(type_idx(dst));
            body().write_varint(0);  // flags
            body().write_varint(static_cast<uint32_t>(dst.is_uint() ? SignednessUnsigned : SignednessSigned));
            body().write_varint(static_cast<uint32_t>(RoundNearestIntToZero));
            body().write_varint(val_id);
            current_id = id;
        } else if ((src.is_int() || src.is_uint()) && (dst.is_int() || dst.is_uint())) {
            if (dst.bits() > src.bits()) {
                // ExtIOp: resultType | signedness(enum) | source
                uint32_t id = alloc_id();
                emit_op(OpExtIOp);
                body().write_varint(type_idx(dst));
                body().write_varint(static_cast<uint32_t>(src.is_uint() ? SignednessUnsigned : SignednessSigned));
                body().write_varint(val_id);
                current_id = id;
            } else if (dst.bits() < src.bits()) {
                // TruncIOp: resultType | flags(1 bit: overflow) | source
                uint32_t id = alloc_id();
                emit_op(OpTruncIOp);
                body().write_varint(type_idx(dst));
                body().write_varint(OverflowNone);
                body().write_varint(val_id);
                current_id = id;
            } else {
                // Same-size int cast: bitcast
                current_id = emit_unary_op(OpBitcastOp, dst, val_id);
            }
        } else {
            current_id = emit_unary_op(OpBitcastOp, dst, val_id);
        }
    }

    void visit(const Reinterpret *op) override {
        op->value.accept(this);
        current_id = emit_unary_op(OpBitcastOp, op->type, current_id);
    }

    void visit(const Add *op) override {
        op->a.accept(this);
        uint32_t a = current_id;
        op->b.accept(this);
        uint32_t b = current_id;
        if (op->type.is_float()) {
            current_id = emit_float_binop(OpAddFOp, op->type, a, b);
        } else {
            current_id = emit_int_binop_overflow(OpAddIOp, op->type, a, b);
        }
    }

    void visit(const Sub *op) override {
        op->a.accept(this);
        uint32_t a = current_id;
        op->b.accept(this);
        uint32_t b = current_id;
        if (op->type.is_float()) {
            current_id = emit_float_binop(OpSubFOp, op->type, a, b);
        } else {
            current_id = emit_int_binop_overflow(OpSubIOp, op->type, a, b);
        }
    }

    void visit(const Mul *op) override {
        op->a.accept(this);
        uint32_t a = current_id;
        op->b.accept(this);
        uint32_t b = current_id;
        if (op->type.is_float()) {
            current_id = emit_float_binop(OpMulFOp, op->type, a, b);
        } else {
            current_id = emit_int_binop_overflow(OpMulIOp, op->type, a, b);
        }
    }

    void visit(const Div *op) override {
        op->a.accept(this);
        uint32_t a = current_id;
        op->b.accept(this);
        uint32_t b = current_id;
        if (op->type.is_float()) {
            current_id = emit_float_binop(OpDivFOp, op->type, a, b);
        } else {
            current_id = emit_divi(op->type, a, b);
        }
    }

    // DivIOp: resultType | signedness | rounding | lhs | rhs
    uint32_t emit_divi(const Halide::Type &t, uint32_t a, uint32_t b) {
        uint32_t id = alloc_id();
        emit_op(OpDivIOp);
        body().write_varint(type_idx(t));
        body().write_varint(static_cast<uint32_t>(
            t.is_uint() ? SignednessUnsigned : SignednessSigned));
        body().write_varint(RoundZero);
        body().write_varint(a);
        body().write_varint(b);
        return id;
    }

    void visit(const Mod *op) override {
        op->a.accept(this);
        uint32_t a = current_id;
        op->b.accept(this);
        uint32_t b = current_id;
        if (op->type.is_float()) {
            current_id = emit_simple_binop(OpRemFOp, op->type, a, b);
        } else {
            uint32_t id = alloc_id();
            emit_op(OpRemIOp);
            body().write_varint(type_idx(op->type));
            body().write_varint(static_cast<uint32_t>(
                op->type.is_uint() ? SignednessUnsigned : SignednessSigned));
            body().write_varint(a);
            body().write_varint(b);
            current_id = id;
        }
    }

    // MinFOp/MaxFOp: resultType | flags(bit0=propagate_nan, bit1=flush_to_zero) | lhs | rhs
    uint32_t emit_float_minmax(Opcode op, const Halide::Type &t, uint32_t lhs, uint32_t rhs) {
        uint32_t id = alloc_id();
        emit_op(op);
        body().write_varint(type_idx(t));
        body().write_varint(0);  // flags: no propagate_nan, no flush_to_zero
        body().write_varint(lhs);
        body().write_varint(rhs);
        return id;
    }

    // MinIOp/MaxIOp: resultType | signedness(enum) | lhs | rhs
    uint32_t emit_int_minmax(Opcode op, const Halide::Type &t, uint32_t lhs, uint32_t rhs) {
        uint32_t id = alloc_id();
        emit_op(op);
        body().write_varint(type_idx(t));
        body().write_varint(static_cast<uint32_t>(
            t.is_uint() ? SignednessUnsigned : SignednessSigned));
        body().write_varint(lhs);
        body().write_varint(rhs);
        return id;
    }

    void visit(const Min *op) override {
        op->a.accept(this);
        uint32_t a = current_id;
        op->b.accept(this);
        uint32_t b = current_id;
        if (op->type.is_float()) {
            current_id = emit_float_minmax(OpMinFOp, op->type, a, b);
        } else {
            current_id = emit_int_minmax(OpMinIOp, op->type, a, b);
        }
    }

    void visit(const Max *op) override {
        op->a.accept(this);
        uint32_t a = current_id;
        op->b.accept(this);
        uint32_t b = current_id;
        if (op->type.is_float()) {
            current_id = emit_float_minmax(OpMaxFOp, op->type, a, b);
        } else {
            current_id = emit_int_minmax(OpMaxIOp, op->type, a, b);
        }
    }

    void visit(const EQ *op) override {
        emit_cmpi_or_cmpf(op->a, op->b, op->type, CmpEqual);
    }
    void visit(const NE *op) override {
        emit_cmpi_or_cmpf(op->a, op->b, op->type, CmpNotEqual);
    }
    void visit(const LT *op) override {
        emit_cmpi_or_cmpf(op->a, op->b, op->type, CmpLessThan);
    }
    void visit(const LE *op) override {
        emit_cmpi_or_cmpf(op->a, op->b, op->type, CmpLessThanOrEqual);
    }
    void visit(const GT *op) override {
        emit_cmpi_or_cmpf(op->a, op->b, op->type, CmpGreaterThan);
    }
    void visit(const GE *op) override {
        emit_cmpi_or_cmpf(op->a, op->b, op->type, CmpGreaterThanOrEqual);
    }

    void emit_cmpi_or_cmpf(const Expr &a_expr, const Expr &b_expr,
                           const Halide::Type &result_type, ComparisonPredicate pred) {
        a_expr.accept(this);
        uint32_t a = current_id;
        b_expr.accept(this);
        uint32_t b = current_id;

        uint32_t id = alloc_id();
        if (a_expr.type().is_float()) {
            // CmpFOp: resultType | comparison_predicate(enum) | comparison_ordering(enum) | lhs | rhs
            emit_op(OpCmpFOp);
            body().write_varint(type_idx(result_type));
            body().write_varint(static_cast<uint32_t>(pred));
            body().write_varint(static_cast<uint32_t>(CmpOrdered));
            body().write_varint(a);
            body().write_varint(b);
        } else {
            // CmpIOp: resultType | comparison_predicate(enum) | signedness(enum) | lhs | rhs
            // ODS order: comparison_predicate(attr), lhs(operand), rhs(operand), signedness(attr)
            // tblgen: ALL attributes first, then ALL operands
            emit_op(OpCmpIOp);
            body().write_varint(type_idx(result_type));
            body().write_varint(static_cast<uint32_t>(pred));
            body().write_varint(static_cast<uint32_t>(
                a_expr.type().is_uint() ? SignednessUnsigned : SignednessSigned));
            body().write_varint(a);
            body().write_varint(b);
        }
        current_id = id;
    }

    void visit(const And *op) override {
        op->a.accept(this);
        uint32_t a = current_id;
        op->b.accept(this);
        uint32_t b = current_id;
        current_id = emit_simple_binop(OpAndIOp, op->type, a, b);
    }

    void visit(const Or *op) override {
        op->a.accept(this);
        uint32_t a = current_id;
        op->b.accept(this);
        uint32_t b = current_id;
        current_id = emit_simple_binop(OpOrIOp, op->type, a, b);
    }

    void visit(const Not *op) override {
        // Not(x) = XOr(x, true)
        op->a.accept(this);
        uint32_t a = current_id;
        uint32_t true_id = emit_constant_int(op->type.element_of(), 1);
        if (op->type.lanes() > 1) {
            true_id = emit_broadcast(op->type, true_id);
        }
        current_id = emit_simple_binop(OpXOrIOp, op->type, a, true_id);
    }

    void visit(const Select *op) override {
        op->condition.accept(this);
        uint32_t cond = current_id;
        op->true_value.accept(this);
        uint32_t tv = current_id;
        op->false_value.accept(this);
        uint32_t fv = current_id;
        // SelectOp: resultType | cond | true | false (no attrs)
        uint32_t id = alloc_id();
        emit_op(OpSelectOp);
        body().write_varint(type_idx(op->type));
        body().write_varint(cond);
        body().write_varint(tv);
        body().write_varint(fv);
        current_id = id;
    }

    // Nested vectors are built as [n, m] tiles, so both dimensions must be
    // powers of two.
    static bool is_tile_shape(int n, int m) {
        return is_power_of_two(n) && is_power_of_two(m);
    }

    // n copies of an m-lane vector, via a [n, m] tile.
    uint32_t emit_nested_broadcast(uint32_t src, const Halide::Type &src_type, int n) {
        const int m = src_type.lanes();
        uint32_t elem_idx = module.types.add_scalar(src_type.element_of());
        uint32_t row = emit_reshape(src, module.types.add_tile({1, m}, elem_idx));
        uint32_t tile = emit_broadcast_op(row, module.types.add_tile({n, m}, elem_idx));
        return emit_reshape(tile, type_idx(src_type.with_lanes(n * m)));
    }

    // ramp(b, s, n) with m-lane b and s is b + i * s over a [n, m] tile,
    // where i is the row index.
    uint32_t emit_nested_ramp(const Ramp *op) {
        const Halide::Type t = op->type;
        const int m = op->base.type().lanes();
        const int n = op->lanes;
        op->base.accept(this);
        uint32_t base = emit_nested_broadcast(current_id, op->base.type(), n);
        op->stride.accept(this);
        uint32_t stride = emit_nested_broadcast(current_id, op->stride.type(), n);

        uint32_t elem_idx = module.types.add_scalar(t.element_of());
        uint32_t iota = alloc_id();
        emit_op(OpIotaOp);
        body().write_varint(module.types.add_tile({n}, elem_idx));
        uint32_t col = emit_reshape(iota, module.types.add_tile({n, 1}, elem_idx));
        uint32_t rows = emit_broadcast_op(col, module.types.add_tile({n, m}, elem_idx));
        rows = emit_reshape(rows, type_idx(t));

        uint32_t scaled = emit_int_binop_overflow(OpMulIOp, t, rows, stride);
        return emit_int_binop_overflow(OpAddIOp, t, scaled, base);
    }

    void visit(const Ramp *op) override {
        if (op->base.type().is_vector()) {
            if (!op->type.is_float() && is_tile_shape(op->lanes, op->base.type().lanes())) {
                current_id = emit_nested_ramp(op);
            } else {
                flatten_nested_ramps(Expr(op)).accept(this);
            }
            return;
        }
        op->base.accept(this);
        uint32_t base_id = current_id;
        op->stride.accept(this);
        uint32_t stride_id = current_id;
        Halide::Type vec_type = op->type;

        // IotaOp: resultType (no attrs, no operands)
        uint32_t iota_id = alloc_id();
        emit_op(OpIotaOp);
        body().write_varint(type_idx(vec_type));

        // Broadcast stride to vector
        uint32_t bcast_stride = emit_broadcast(vec_type, stride_id);

        // iota * stride
        uint32_t scaled_id;
        if (vec_type.is_float()) {
            scaled_id = emit_float_binop(OpMulFOp, vec_type, iota_id, bcast_stride);
        } else {
            scaled_id = emit_int_binop_overflow(OpMulIOp, vec_type, iota_id, bcast_stride);
        }

        // broadcast base
        uint32_t bcast_base = emit_broadcast(vec_type, base_id);

        // scaled + base
        if (vec_type.is_float()) {
            current_id = emit_float_binop(OpAddFOp, vec_type, scaled_id, bcast_base);
        } else {
            current_id = emit_int_binop_overflow(OpAddIOp, vec_type, scaled_id, bcast_base);
        }
    }

    void visit(const Broadcast *op) override {
        if (op->value.type().is_vector()) {
            if (is_tile_shape(op->lanes, op->value.type().lanes())) {
                op->value.accept(this);
                current_id = emit_nested_broadcast(current_id, op->value.type(), op->lanes);
            } else {
                flatten_nested_ramps(Expr(op)).accept(this);
            }
            return;
        }
        op->value.accept(this);
        if (op->type.lanes() > 1) {
            current_id = emit_broadcast(op->type, current_id);
        }
        // lanes==1 broadcast is a no-op (already a scalar tile)
    }

    // Current in-flight memory token, threaded through loads/stores to
    // establish memory ordering and prevent the Tile IR compiler from
    // reordering loads across stores (which breaks serial scans).
    // UINT32_MAX means no token yet (first memory op in scope).
    uint32_t current_token = UINT32_MAX;

    // Emit a MakeTokenOp producing a fresh token SSA value.
    uint32_t emit_make_token() {
        uint32_t id = alloc_id();
        emit_op(OpMakeTokenOp);
        body().write_varint(module.types.add_token());
        return id;
    }

    // Ensure we have a current_token; create one via MakeTokenOp if not.
    uint32_t ensure_current_token() {
        if (current_token == UINT32_MAX) {
            current_token = emit_make_token();
        }
        return current_token;
    }

    // LoadPtrTkoOp flags (verified via bit experimentation):
    //   bit 0 = memory_scope, bit 1 = optimization_hints,
    //   bit 2 = mask, bit 3 = paddingValue, bit 4 = token.
    static constexpr uint32_t LoadFlagMask = 0x4;
    static constexpr uint32_t LoadFlagPadding = 0x8;
    static constexpr uint32_t LoadFlagToken = 0x10;
    // StorePtrTkoOp flags:
    //   bit 0 = memory_scope, bit 1 = optimization_hints,
    //   bit 2 = mask, bit 3 = token.
    static constexpr uint32_t StoreFlagMask = 0x4;
    static constexpr uint32_t StoreFlagToken = 0x8;

    // mask_id: UINT32_MAX = no mask; otherwise a tile<Nxi1> SSA id
    //   matching the result/value lane count.
    void emit_load(const Halide::Type &result_type, uint32_t ptr_id,
                   uint32_t mask_id = UINT32_MAX) {
        uint32_t result_id = alloc_id();
        uint32_t token_out = alloc_id();  // token result

        emit_op(OpLoadPtrTkoOp);
        body().write_varint(type_idx(result_type));
        body().write_varint(module.types.add_token());
        uint32_t flags = 0;
        if (mask_id != UINT32_MAX) flags |= LoadFlagMask;
        if (current_token != UINT32_MAX) flags |= LoadFlagToken;
        body().write_varint(flags);
        body().write_varint(static_cast<uint32_t>(MemOrderWeak));
        body().write_varint(ptr_id);  // source
        if (flags & LoadFlagMask) {
            body().write_varint(mask_id);
        }
        if (flags & LoadFlagToken) {
            body().write_varint(current_token);
        }
        current_token = token_out;
        current_id = result_id;
    }

    void emit_store(uint32_t ptr_id, uint32_t val_id,
                    uint32_t mask_id = UINT32_MAX) {
        uint32_t token_out = alloc_id();  // token result

        emit_op(OpStorePtrTkoOp);
        body().write_varint(module.types.add_token());  // 1 result: token
        uint32_t flags = 0;
        if (mask_id != UINT32_MAX) flags |= StoreFlagMask;
        if (current_token != UINT32_MAX) flags |= StoreFlagToken;
        body().write_varint(flags);
        body().write_varint(static_cast<uint32_t>(MemOrderWeak));
        body().write_varint(ptr_id);
        body().write_varint(val_id);
        if (flags & StoreFlagMask) {
            body().write_varint(mask_id);
        }
        if (flags & StoreFlagToken) {
            body().write_varint(current_token);
        }
        current_token = token_out;
    }

    uint32_t emit_offset_ptr(uint32_t ptr_id, uint32_t idx_id, const Halide::Type &elem_type,
                             const Halide::Type &buffer_elem_type) {
        // OffsetOp: resultType | ptr | offset
        // Constraints: AllTypesMatch<["result","ptr"]>, SameOperandsAndResultShape
        // So ptr must be broadcast to match index shape, and result = ptr type.
        uint32_t scalar_idx = module.types.add_scalar(elem_type.element_of());
        uint32_t ptr_type_idx = module.types.add_pointer(scalar_idx);

        // If the buffer's declared element type differs from the access
        // element type (common when a clustered heap alloc holds multiple
        // types), first cast the pointer via PtrToPtrOp.
        if (buffer_elem_type != elem_type.element_of()) {
            uint32_t buf_scalar_idx = module.types.add_scalar(buffer_elem_type);
            (void)buf_scalar_idx;
            uint32_t scalar_ptr_tile_idx = module.types.add_tile({}, ptr_type_idx);
            uint32_t cast_id = alloc_id();
            emit_op(OpPtrToPtrOp);
            body().write_varint(scalar_ptr_tile_idx);
            body().write_varint(ptr_id);
            ptr_id = cast_id;
        }

        uint32_t ptr_tile_type_idx;
        uint32_t actual_ptr_id = ptr_id;
        if (elem_type.lanes() > 1) {
            // Vector access: broadcast scalar ptr to vector of ptrs
            // Pad to power of 2 (Tile IR requires power-of-2 tile dims)
            int lanes = elem_type.lanes();
            int padded = 1; while (padded < lanes) padded *= 2;
            ptr_tile_type_idx = module.types.add_tile({padded}, ptr_type_idx);
            // Reshape: tile<ptr<T>> → tile<1xptr<T>>
            uint32_t tile_1_ptr_idx = module.types.add_tile({1}, ptr_type_idx);
            uint32_t reshaped = alloc_id();
            emit_op(OpReshapeOp);
            body().write_varint(tile_1_ptr_idx);
            body().write_varint(ptr_id);
            // Broadcast: tile<1xptr<T>> → tile<Nxptr<T>>
            actual_ptr_id = alloc_id();
            emit_op(OpBroadcastOp);
            body().write_varint(ptr_tile_type_idx);
            body().write_varint(reshaped);
        } else {
            ptr_tile_type_idx = module.types.add_tile({}, ptr_type_idx);
        }

        uint32_t id = alloc_id();
        emit_op(OpOffsetOp);
        body().write_varint(ptr_tile_type_idx);
        body().write_varint(actual_ptr_id);
        body().write_varint(idx_id);
        return id;
    }

    // Lower a Halide predicate Expr to a Tile IR mask SSA id, or
    // UINT32_MAX if no lanes need masking. Lanes added by padding the vector
    // to a power of two are masked off.
    uint32_t emit_predicate_mask(const Expr &predicate) {
        uint32_t mask_id = UINT32_MAX;
        if (!is_const_one(predicate)) {
            predicate.accept(this);
            mask_id = current_id;
        }
        int lanes = predicate.type().lanes();
        if (lanes == 1 || is_const_power_of_two_integer((int64_t)lanes)) {
            return mask_id;
        }
        Halide::Type i32_t = Int(32, lanes);
        uint32_t idx = emit_iota_1d(next_power_of_two(lanes), Int(32));
        uint32_t limit = emit_broadcast(i32_t, emit_constant_int(Int(32), lanes));
        uint32_t in_range = alloc_id();
        emit_op(OpCmpIOp);
        body().write_varint(type_idx(Bool(lanes)));
        body().write_varint(static_cast<uint32_t>(CmpLessThan));
        body().write_varint(static_cast<uint32_t>(SignednessSigned));
        body().write_varint(idx);
        body().write_varint(limit);
        if (mask_id == UINT32_MAX) {
            return in_range;
        }
        return emit_simple_binop(OpAndIOp, Bool(lanes), mask_id, in_range);
    }

    Halide::Type lookup_buffer_elem_type(const std::string &name, const Halide::Type &fallback) {
        auto it = buffer_elem_types.find(name);
        if (it != buffer_elem_types.end()) {
            return it->second;
        }
        return fallback.element_of();
    }

    // Returns true if `name` is a register tile and `idx` matches its
    // canonical index after let substitution.
    bool reg_tile_index_matches(const std::string &name, const Expr &idx) {
        if (!reg_tiles.contains(name)) return false;
        auto it = reg_tile_index.find(name);
        if (it == reg_tile_index.end()) return false;
        return equal(canonicalize_index(idx), it->second);
    }

    void visit(const Load *op) override {
        if (reg_tile_index_matches(op->name, op->index)) {
            uint32_t cur = get_reg_tile_current(op->name);
            user_assert(cur != UINT32_MAX)
                << "Tile IR codegen: register tile '" << op->name
                << "' loaded before any store\n";
            current_id = cur;
            return;
        }
        internal_assert(symbol_table.contains(op->name))
            << "Buffer not found in Tile IR codegen: " << op->name << "\n";
        uint32_t buf_id = symbol_table.get(op->name);
        op->index.accept(this);
        uint32_t idx_id = current_id;

        uint32_t mask_id = emit_predicate_mask(op->predicate);

        Halide::Type buf_elem = lookup_buffer_elem_type(op->name, op->type);
        uint32_t offset_ptr = emit_offset_ptr(buf_id, idx_id, op->type, buf_elem);
        emit_load(op->type, offset_ptr, mask_id);
    }

    void visit(const Store *op) override {
        if (reg_tile_index_matches(op->name, op->index)) {
            op->value.accept(this);
            // Update the register tile's current SSA id in place. Since
            // `reg_tiles` is a Halide::Internal::Scope, we get a const ref
            // back from .get(); we have to bypass that. Push a fresh
            // binding shadowing the previous (or just reach in via a
            // helper).
            update_reg_tile(op->name, current_id);
            return;
        }
        internal_assert(symbol_table.contains(op->name))
            << "Buffer not found in Tile IR codegen: " << op->name << "\n";
        uint32_t buf_id = symbol_table.get(op->name);
        Halide::Type buf_elem = lookup_buffer_elem_type(op->name, op->value.type());
        if (emit_tile_store(op, buf_id, buf_elem)) {
            return;
        }
        op->index.accept(this);
        uint32_t idx_id = current_id;
        op->value.accept(this);
        uint32_t val_id = current_id;

        uint32_t mask_id = emit_predicate_mask(op->predicate);

        uint32_t offset_ptr = emit_offset_ptr(buf_id, idx_id, op->value.type(), buf_elem);
        emit_store(offset_ptr, val_id, mask_id);
    }

    // The Scope<T> API doesn't give a mutable ref to the topmost binding,
    // so we keep a parallel mutable map of register-tile current ids and
    // sync the Scope binding's value through reseating.
    std::map<std::string, uint32_t> reg_tile_current;
    void update_reg_tile(const std::string &name, uint32_t new_id) {
        reg_tile_current[name] = new_id;
    }
    uint32_t get_reg_tile_current(const std::string &name) {
        auto it = reg_tile_current.find(name);
        return (it == reg_tile_current.end()) ? UINT32_MAX : it->second;
    }
    // The current value of a register tile that is about to flow into a
    // region. Every access is full-tile, so the contents before the first
    // store are undefined and any value will do.
    uint32_t get_or_init_reg_tile(const std::string &name) {
        uint32_t cur = get_reg_tile_current(name);
        if (cur == UINT32_MAX) {
            make_zero(reg_tiles.get(name).halide_type).accept(this);
            cur = current_id;
            update_reg_tile(name, cur);
        }
        return cur;
    }

    // RAII helper that mirrors a let binding into active_lets so
    // canonicalize_index() can substitute it.
    struct LetTracker {
        std::map<std::string, Expr> &lets;
        std::string name;
        bool was_present;
        Expr prev_value;
        LetTracker(std::map<std::string, Expr> &lets, const std::string &n, const Expr &v)
            : lets(lets), name(n) {
            auto it = lets.find(n);
            was_present = (it != lets.end());
            if (was_present) prev_value = it->second;
            lets[n] = v;
        }
        ~LetTracker() {
            if (was_present) lets[name] = prev_value;
            else lets.erase(name);
        }
    };

    void visit(const Let *op) override {
        op->value.accept(this);
        ScopedBinding<uint32_t> binding(symbol_table, op->name, current_id);
        LetTracker lt(active_lets, op->name, op->value);
        op->body.accept(this);
    }

    void visit(const LetStmt *op) override {
        op->value.accept(this);
        ScopedBinding<uint32_t> binding(symbol_table, op->name, current_id);
        LetTracker lt(active_lets, op->name, op->value);
        op->body.accept(this);
    }

    void visit(const AssertStmt *op) override {
        op->condition.accept(this);
        uint32_t cond = current_id;
        emit_op(OpAssertOp);
        body().write_varint(module.strings.add("Halide assertion failed in GPU kernel"));
        body().write_varint(cond);
    }

    void visit(const ProducerConsumer *op) override {
        op->body.accept(this);
    }

    // GetTileBlockIdOp: 3 results (x, y, z), no attrs, no operands
    // We emit one GetTileBlockIdOp and store all 3 result IDs.
    // block_ids[0] = x, block_ids[1] = y, block_ids[2] = z
    uint32_t block_id_x = UINT32_MAX, block_id_y = UINT32_MAX, block_id_z = UINT32_MAX;

    void ensure_block_ids() {
        if (block_id_x != UINT32_MAX) return;
        uint32_t scalar_i32_tile = type_idx(Int(32));
        block_id_x = alloc_id();
        block_id_y = alloc_id();
        block_id_z = alloc_id();
        emit_op(OpGetTileBlockIdOp);
        body().write_varint(scalar_i32_tile);  // result type x
        body().write_varint(scalar_i32_tile);  // result type y
        body().write_varint(scalar_i32_tile);  // result type z
    }

    void visit(const For *op) override {
        if (op->for_type == ForType::GPUBlock) {
            ensure_block_ids();

            uint32_t block_id;
            if (op->name.find("block_id_z") != std::string::npos) {
                block_id = block_id_z;
            } else if (op->name.find("block_id_y") != std::string::npos) {
                block_id = block_id_y;
            } else {
                block_id = block_id_x;
            }

            // Add min offset if non-zero
            uint32_t var_id = block_id;
            if (!is_const_zero(op->min)) {
                op->min.accept(this);
                uint32_t min_id = current_id;
                var_id = emit_int_binop_overflow(OpAddIOp, Int(32), block_id, min_id);
            }

            ScopedBinding<uint32_t> binding(symbol_table, op->name, var_id);
            op->body.accept(this);
        } else if (op->for_type == ForType::Serial ||
                   op->for_type == ForType::Unrolled) {
            // Emit operands (lb, ub, step) before the ForOp itself
            op->min.accept(this);
            uint32_t min_id = current_id;

            // upper bound = min + extent (ForOp takes exclusive upper bound)
            op->extent().accept(this);
            uint32_t extent_id = current_id;
            uint32_t ub_id = emit_int_binop_overflow(OpAddIOp, Int(32), min_id, extent_id);

            uint32_t step_id = emit_constant_int(Int(32), 1);

            // Pre-walk body: which register tiles in scope get written
            // inside this loop? Each must be threaded as an iter_arg so
            // its in-register value flows from one iteration to the next.
            FindRegTileWrites finder;
            finder.reg_tiles = &reg_tiles;
            op->body.accept(&finder);
            std::vector<std::string> threaded = finder.written;

            // Capture pre-loop SSA ids for each threaded register tile.
            std::vector<uint32_t> init_tile_ids;
            std::vector<uint32_t> tile_type_idxs;
            init_tile_ids.reserve(threaded.size());
            tile_type_idxs.reserve(threaded.size());
            for (const std::string &n : threaded) {
                init_tile_ids.push_back(get_or_init_reg_tile(n));
                tile_type_idxs.push_back(reg_tiles.get(n).tile_type_idx);
            }

            // Thread a memory token through too, for load/store ordering
            // across iterations.
            uint32_t init_token = ensure_current_token();
            uint32_t token_type = module.types.add_token();

            // Build the block body in a sub-encoder.
            BlockScope scope = begin_block_scope();

            // Block args: induction var, token, then one per threaded tile.
            uint32_t iv_id = alloc_id();
            uint32_t iter_token_id = alloc_id();
            std::vector<uint32_t> iter_tile_ids;
            iter_tile_ids.reserve(threaded.size());
            for (size_t i = 0; i < threaded.size(); i++) {
                iter_tile_ids.push_back(alloc_id());
            }

            current_token = iter_token_id;
            // Save outer current ids; rebind to iter_arg ids.
            std::vector<uint32_t> saved_outer_ids;
            saved_outer_ids.reserve(threaded.size());
            for (size_t i = 0; i < threaded.size(); i++) {
                saved_outer_ids.push_back(get_reg_tile_current(threaded[i]));
                update_reg_tile(threaded[i], iter_tile_ids[i]);
            }

            {
                ScopedBinding<uint32_t> binding(symbol_table, op->name, iv_id);
                op->body.accept(this);
            }

            // Capture post-body current ids for the threaded tiles.
            std::vector<uint32_t> yield_tile_ids;
            yield_tile_ids.reserve(threaded.size());
            for (const std::string &n : threaded) {
                yield_tile_ids.push_back(get_reg_tile_current(n));
            }
            uint32_t final_token = current_token;

            emit_op(OpContinueOp);
            body().write_varint(0);  // numResults = 0 (isVariadic)
            body().write_varint(1 + threaded.size());  // numOperands
            body().write_varint(final_token);
            for (uint32_t id : yield_tile_ids) {
                body().write_varint(id);
            }

            uint32_t block_op_count = op_count;
            Encoder block_body;
            std::swap(block_body, function.body);
            std::swap(scope.saved_body, function.body);
            op_count = scope.saved_op_count;
            function.next_ssa_id = scope.saved_next_ssa_id;
            current_token = scope.saved_current_token;

            // Restore outer reg-tile current ids; we'll overwrite them
            // with the ForOp result ids below.
            for (size_t i = 0; i < threaded.size(); i++) {
                update_reg_tile(threaded[i], saved_outer_ids[i]);
            }

            emit_op(OpForOp);
            // Results: token, then one per threaded tile.
            body().write_varint(1 + threaded.size());
            body().write_varint(token_type);
            for (uint32_t t : tile_type_idxs) body().write_varint(t);
            body().write_varint(0);  // flags
            // Operands: lb, ub, step, init_token, init_tile_*
            body().write_varint(4 + threaded.size());
            body().write_varint(min_id);
            body().write_varint(ub_id);
            body().write_varint(step_id);
            body().write_varint(init_token);
            for (uint32_t id : init_tile_ids) body().write_varint(id);

            body().write_varint(1);          // numRegions
            body().write_varint(1);          // numBlocks
            body().write_varint(2 + threaded.size());  // numBlockArgs (iv + token + tiles)
            body().write_varint(type_idx(Int(32)));    // iv type
            body().write_varint(token_type);           // token iter_arg type
            for (uint32_t t : tile_type_idxs) body().write_varint(t);
            body().write_varint(block_op_count);
            body().write_bytes(block_body.data().data(), block_body.size());

            // Allocate result SSA ids in source order: token first, then
            // tile results.
            current_token = alloc_id();
            for (size_t i = 0; i < threaded.size(); i++) {
                update_reg_tile(threaded[i], alloc_id());
            }
        } else {
            internal_error << "Unsupported for_type in Tile IR codegen: "
                           << op->for_type << "\n";
        }
    }

    // Helper: emit a block body into a sub-encoder, capturing op count and bytes.
    // The block has 0 args (used by IfOp).
    struct CapturedBlock {
        uint32_t op_count;
        Encoder bytes;
    };

    // Capture an IfOp branch. Memory ops inside are chained after
    // entry_token, and the branch yields its final token followed by the
    // final values of the threaded register tiles.
    CapturedBlock capture_block(const Stmt &stmt, uint32_t entry_token,
                                const std::vector<std::string> &threaded) {
        BlockScope scope = begin_block_scope();
        current_token = entry_token;
        std::vector<uint32_t> entry_tile_ids;
        for (const std::string &n : threaded) {
            entry_tile_ids.push_back(get_reg_tile_current(n));
        }

        if (stmt.defined()) {
            stmt.accept(this);
        }

        // YieldOp at end of block (isVariadic due to Variadic operands)
        emit_op(OpYieldOp);
        body().write_varint(0);  // numResults = 0
        body().write_varint(1 + threaded.size());
        body().write_varint(current_token);
        for (size_t i = 0; i < threaded.size(); i++) {
            body().write_varint(get_reg_tile_current(threaded[i]));
            update_reg_tile(threaded[i], entry_tile_ids[i]);
        }

        CapturedBlock result;
        result.op_count = op_count;
        std::swap(result.bytes, function.body);
        std::swap(scope.saved_body, function.body);
        op_count = scope.saved_op_count;
        function.next_ssa_id = scope.saved_next_ssa_id;
        current_token = scope.saved_current_token;
        return result;
    }

    void visit(const IfThenElse *op) override {
        op->condition.accept(this);
        uint32_t cond_id = current_id;

        // The IfOp yields a token from each branch, so memory ops after it
        // are ordered after those inside it. Branches with a result need an
        // else block, so one is always emitted.
        uint32_t entry_token = ensure_current_token();

        FindRegTileWrites finder;
        finder.reg_tiles = &reg_tiles;
        op->then_case.accept(&finder);
        if (op->else_case.defined()) {
            op->else_case.accept(&finder);
        }
        const std::vector<std::string> &threaded = finder.written;
        for (const std::string &n : threaded) {
            get_or_init_reg_tile(n);
        }

        CapturedBlock then_block = capture_block(op->then_case, entry_token, threaded);
        CapturedBlock else_block = capture_block(op->else_case, entry_token, threaded);

        // IfOp: numResults(varint) | resultTypes | condition | numRegions | regions
        emit_op(OpIfOp);
        body().write_varint(1 + threaded.size());
        body().write_varint(module.types.add_token());
        for (const std::string &n : threaded) {
            body().write_varint(reg_tiles.get(n).tile_type_idx);
        }
        body().write_varint(cond_id);

        body().write_varint(2);  // numRegions
        for (const CapturedBlock *b : {&then_block, &else_block}) {
            body().write_varint(1);  // numBlocks
            body().write_varint(0);  // numBlockArgs
            body().write_varint(b->op_count);
            body().write_bytes(b->bytes.data().data(), b->bytes.size());
        }
        current_token = alloc_id();
        for (const std::string &n : threaded) {
            update_reg_tile(n, alloc_id());
        }
    }

    void visit(const Evaluate *op) override {
        op->value.accept(this);
    }

    // Vectors are stored padded to a power of two, so the concat and slice
    // fast paths need power-of-two pieces for the padding to fall only at the
    // end of the result.
    static bool is_tile_concat(const Shuffle *op) {
        if (!op->is_concat()) {
            return false;
        }
        const int lanes = op->vectors[0].type().lanes();
        if (!is_power_of_two(lanes)) {
            return false;
        }
        for (const Expr &v : op->vectors) {
            if (v.type().lanes() != lanes) {
                return false;
            }
        }
        return true;
    }

    void visit(const Shuffle *op) override {
        if (is_tile_concat(op)) {
            // CatOp: resultType | dim_attr(I64Attr as inline varint) | lhs | rhs
            // Build a balanced binary tree of CatOps so all intermediate
            // sizes are powers of two (required by Tile IR).
            struct CatEntry {
                uint32_t id;
                int lanes;
            };
            std::vector<CatEntry> entries;
            Halide::Type elem_type = op->vectors[0].type().element_of();
            for (const auto &v : op->vectors) {
                v.accept(this);
                if (v.type().is_scalar()) {
                    // CatOp needs rank 1.
                    current_id = emit_reshape(current_id, type_idx_1d(elem_type, 1));
                }
                entries.push_back({current_id, v.type().lanes()});
            }
            // Pad entry count to next power of 2 so all intermediate CatOp
            // results have power-of-2 sizes (required by Tile IR).
            {
                size_t n = entries.size();
                size_t padded_n = 1;
                while (padded_n < n) padded_n *= 2;
                int pad_lanes = entries[0].lanes;
                for (size_t i = n; i < padded_n; i++) {
                    make_zero(elem_type.with_lanes(pad_lanes)).accept(this);
                    if (pad_lanes == 1) {
                        current_id = emit_reshape(current_id, type_idx_1d(elem_type, 1));
                    }
                    entries.push_back({current_id, pad_lanes});
                }
            }
            // Pairwise reduction until one entry remains.
            // All entries are same-sized, so all intermediate results are power-of-2.
            while (entries.size() > 1) {
                std::vector<CatEntry> next;
                for (size_t i = 0; i < entries.size(); i += 2) {
                    if (i + 1 < entries.size()) {
                        int new_lanes = entries[i].lanes + entries[i + 1].lanes;
                        uint32_t id = alloc_id();
                        emit_op(OpCatOp);
                        body().write_varint(type_idx(elem_type.with_lanes(new_lanes)));
                        body().write_varint(0);  // dim = 0
                        body().write_varint(entries[i].id);
                        body().write_varint(entries[i + 1].id);
                        next.push_back({id, new_lanes});
                    } else {
                        next.push_back(entries[i]);
                    }
                }
                entries = next;
            }
            current_id = entries[0].id;
        } else if (auto cols = op->is_transpose();
                   cols && is_tile_shape(op->type.lanes() / *cols, *cols)) {
            // Transpose of a row-major [rows, cols] matrix: reshape, permute,
            // reshape back.
            const int rows = op->type.lanes() / *cols;
            op->vectors[0].accept(this);
            uint32_t elem_idx = module.types.add_scalar(op->type.element_of());
            uint32_t mat = emit_reshape(current_id, module.types.add_tile({rows, *cols}, elem_idx));
            uint32_t id = alloc_id();
            emit_op(OpPermuteOp);
            body().write_varint(module.types.add_tile({*cols, rows}, elem_idx));
            body().write_varint(2);
            body().write_le_i32(1);
            body().write_le_i32(0);
            body().write_varint(mat);
            current_id = emit_reshape(id, type_idx(op->type));
        } else if (auto slice = op->is_slice();
                   slice && slice->stride == 1 &&
                   is_power_of_two(op->type.lanes()) &&
                   slice->begin % op->type.lanes() == 0 &&
                   op->vectors[0].type().lanes() % op->type.lanes() == 0) {
            // Contiguous aligned slice → single ExtractOp, whose index
            // counts result-sized chunks.
            internal_assert(op->vectors.size() == 1);
            op->vectors[0].accept(this);
            uint32_t vec_id = current_id;
            uint32_t start_id = emit_constant_int(Int(32), slice->begin / op->type.lanes());
            current_id = emit_extract(op->type, vec_id,
                                      op->vectors[0].type().lanes(), start_id);
        } else if (op->is_extract_element()) {
            internal_assert(op->vectors.size() == 1);
            op->vectors[0].accept(this);
            uint32_t vec_id = current_id;
            uint32_t idx_val = emit_constant_int(Int(32), op->indices[0]);
            current_id = emit_extract(op->type, vec_id,
                                      op->vectors[0].type().lanes(), idx_val);
        } else {
            // General shuffle: extract each element and build result via concat.
            // This is inefficient but handles all cases.
            internal_assert(!op->indices.empty());
            // Emit all source vectors
            std::vector<uint32_t> vec_ids;
            std::vector<int> vec_lanes;
            for (const auto &v : op->vectors) {
                v.accept(this);
                vec_ids.push_back(current_id);
                vec_lanes.push_back(v.type().lanes());
            }
            Halide::Type elem_type = op->type.element_of();

            // Extract each element as tile<1xT> (keep rank 1 for CatOp compatibility)
            std::vector<uint32_t> elem_ids;
            for (int idx : op->indices) {
                // Find which vector and local index
                int vec = 0, local_idx = idx;
                for (size_t v = 0; v < vec_lanes.size(); v++) {
                    if (local_idx < vec_lanes[v]) {
                        vec = v;
                        break;
                    }
                    local_idx -= vec_lanes[v];
                }
                uint32_t idx_val = emit_constant_int(Int(32), local_idx);
                // Extract as tile<1xT> (rank 1 to match rank-1 source)
                uint32_t id = alloc_id();
                emit_op(OpExtractOp);
                body().write_varint(1);  // numResults
                body().write_varint(type_idx_1d(elem_type, 1));
                body().write_varint(2);  // numOperands
                body().write_varint(vec_ids[vec]);
                body().write_varint(idx_val);
                elem_ids.push_back(id);
            }

            if (elem_ids.size() == 1) {
                current_id = elem_ids[0];
            } else {
                // Concat all elements pairwise
                struct CatEntry {
                    uint32_t id;
                    int lanes;
                };
                std::vector<CatEntry> entries;
                for (auto eid : elem_ids) {
                    entries.push_back({eid, 1});
                }
                // Pad to power-of-2 count for balanced tree
                {
                    size_t n = entries.size();
                    size_t padded_n = 1;
                    while (padded_n < n) padded_n *= 2;
                    for (size_t i = n; i < padded_n; i++) {
                        uint32_t zero = emit_constant_int(elem_type, 0);
                        // Reshape scalar to tile<1xT> to match other entries
                        uint32_t dummy = alloc_id();
                        emit_op(OpReshapeOp);
                        body().write_varint(type_idx_1d(elem_type, 1));
                        body().write_varint(zero);
                        entries.push_back({dummy, 1});
                    }
                }
                while (entries.size() > 1) {
                    std::vector<CatEntry> next;
                    for (size_t i = 0; i < entries.size(); i += 2) {
                        if (i + 1 < entries.size()) {
                            int new_lanes = entries[i].lanes + entries[i + 1].lanes;
                            uint32_t id = alloc_id();
                            emit_op(OpCatOp);
                            body().write_varint(type_idx(elem_type.with_lanes(new_lanes)));
                            body().write_varint(0);  // dim = 0
                            body().write_varint(entries[i].id);
                            body().write_varint(entries[i + 1].id);
                            next.push_back({id, new_lanes});
                        } else {
                            next.push_back(entries[i]);
                        }
                    }
                    entries = next;
                }
                current_id = entries[0].id;
            }
        }
    }

    // Emit Tile IR's native OpReduceOp (opcode 0x58).
    //
    // ODS (cuda_tile::ReduceOp):
    //   operands (Variadic<TileType>)
    //   dim (I32Attr)
    //   identities (ArrayAttr of TypedAttr, one per operand)
    //   region (body with 2*N block args: [operand_i_current,
    //           operand_i_prev]; ends in YieldOp)
    //
    // Bytecode (per the generated reader in cuda-tile-tblgen):
    //   opcode
    //   numResults(vi) resultType(vi)                  -- variadic results
    //   numOperands(vi) [srcId(vi)]...                 -- variadic operands
    //   dim_value(vi)                                  -- attr (non-self-contained)
    //   identities: count(vi) + [self-contained elements...]
    //     each element: tag(vi) + type_idx(vi) + value
    //       IntegerAttr: tag=1, value is unsigned varint (width<=64)
    //       FloatAttr:   tag=2, value is signedVarInt of bitcast APInt
    //   numRegions(vi) numBlocks(vi) numBlockArgs(vi)
    //   blockArgType x N
    //   numOps(vi) [body ops]
    void visit(const VectorReduce *op) override {
        // A reduction to out_lanes > 1 reduces dim 1 of an [out_lanes, factor]
        // tile, so both must be powers of two; other shapes are scalarized.
        int in_lanes = op->value.type().lanes();
        int out_lanes = op->type.lanes();
        internal_assert(in_lanes % out_lanes == 0);
        Halide::Type elem_t = op->type.element_of();

        // Pick the scalar binop for this reduction kind. SaturatingAdd
        // isn't a Tile IR scalar op, so fall back to scalarize for it.
        auto do_binop = [&](uint32_t a, uint32_t b) -> uint32_t {
            switch (op->op) {
            case VectorReduce::Add:
                return elem_t.is_float()
                           ? emit_float_binop(OpAddFOp, elem_t, a, b)
                           : emit_int_binop_overflow(OpAddIOp, elem_t, a, b);
            case VectorReduce::Mul:
                return elem_t.is_float()
                           ? emit_float_binop(OpMulFOp, elem_t, a, b)
                           : emit_int_binop_overflow(OpMulIOp, elem_t, a, b);
            case VectorReduce::Min:
                return elem_t.is_float()
                           ? emit_float_minmax(OpMinFOp, elem_t, a, b)
                           : emit_int_minmax(OpMinIOp, elem_t, a, b);
            case VectorReduce::Max:
                return elem_t.is_float()
                           ? emit_float_minmax(OpMaxFOp, elem_t, a, b)
                           : emit_int_minmax(OpMaxIOp, elem_t, a, b);
            case VectorReduce::And:
                return emit_simple_binop(OpAndIOp, elem_t, a, b);
            case VectorReduce::Or:
                return emit_simple_binop(OpOrIOp, elem_t, a, b);
            case VectorReduce::SaturatingAdd:
                return UINT32_MAX;
            }
            return UINT32_MAX;
        };

        const int factor = in_lanes / out_lanes;
        if ((out_lanes != 1 && !is_tile_shape(out_lanes, factor)) ||
            op->op == VectorReduce::SaturatingAdd) {
            // Scalarize fallback: extract each lane and chain the binop.
            auto expr_binop = [&](const Expr &a, const Expr &b) -> Expr {
                switch (op->op) {
                case VectorReduce::Add: return a + b;
                case VectorReduce::Mul: return a * b;
                case VectorReduce::Min: return min(a, b);
                case VectorReduce::Max: return max(a, b);
                case VectorReduce::And: return a && b;
                case VectorReduce::Or:  return a || b;
                case VectorReduce::SaturatingAdd: return saturating_add(a, b);
                }
                return Expr();
            };
            Expr value = Variable::make(op->value.type(), unique_name('t'));
            std::vector<Expr> lanes;
            for (int outer = 0; outer < out_lanes; outer++) {
                Expr acc = Shuffle::make_extract_element(value, outer * factor);
                for (int inner = 1; inner < factor; inner++) {
                    Expr lane = Shuffle::make_extract_element(value, outer * factor + inner);
                    acc = expr_binop(acc, lane);
                }
                lanes.push_back(acc);
            }
            Expr result = (lanes.size() == 1) ? lanes[0] : Shuffle::make_concat(lanes);
            Let::make(value.as<Variable>()->name, op->value, result).accept(this);
            return;
        }

        // Emit the input tile.
        op->value.accept(this);
        uint32_t src_id = current_id;
        const int dim = out_lanes == 1 ? 0 : 1;
        if (dim == 1) {
            uint32_t elem_idx = module.types.add_scalar(elem_t);
            src_id = emit_reshape(src_id, module.types.add_tile({out_lanes, factor}, elem_idx));
        }

        // Build the reduction body region into a sub-encoder so we can
        // count ops and splice the bytes back. Block args: [cur, acc]
        // (per the ODS doc: first half = operand_i_current_iter, second
        // half = operand_i_prev_iter/identity).
        BlockScope scope = begin_block_scope();
        uint32_t cur_id = alloc_id();
        uint32_t acc_id = alloc_id();

        uint32_t combined = do_binop(acc_id, cur_id);
        internal_assert(combined != UINT32_MAX);

        // YieldOp(combined) closes the block.
        emit_op(OpYieldOp);
        body().write_varint(0);         // numResults = 0 (isVariadic)
        body().write_varint(1);         // numOperands = 1
        body().write_varint(combined);

        uint32_t block_op_count = op_count;
        Encoder block_body;
        std::swap(block_body, function.body);
        std::swap(scope.saved_body, function.body);
        op_count = scope.saved_op_count;
        function.next_ssa_id = scope.saved_next_ssa_id;
        current_token = scope.saved_current_token;

        // Now emit the ReduceOp itself.
        uint32_t result_tidx = type_idx(op->type);
        // Plain scalar type (for IntegerAttr/FloatAttr type field).
        uint32_t scalar_tidx = module.types.add_scalar(elem_t);
        // Rank-0 tile type (for region block args — region ops must be
        // cuda_tile ops on 0-rank tile values).
        uint32_t zero_rank_tile_tidx = module.types.add_tile({}, scalar_tidx);

        emit_op(OpReduceOp);
        body().write_varint(1);             // numResults
        body().write_varint(result_tidx);   // result type

        // NOTE: attributes precede operands in the bytecode, matching the
        // generator order in the cuda_tile BytecodeReaderGen (results →
        // flags → attrs → operands → regions).

        // dim attribute (I32Attr, not self-contained): just the value.
        body().write_varint(dim);

        // identities (ArrayAttr, not self-contained): count + per-element
        // self-contained TypedAttrs (IntegerAttr / FloatAttr).
        body().write_varint(1);  // one identity (one operand)
        if (elem_t.is_float()) {
            body().write_varint((uint64_t)AttrFloat);  // tag
            body().write_varint(scalar_tidx);           // type index
            // APFloat::bitcastToAPInt → writeAPInt. For bitWidth <= 64:
            // writeSignedVarInt(limitedValue). For <= 8: single byte.
            uint64_t bits = 0;
            if (elem_t.bits() == 32) {
                float fv = 0.0f;
                if (op->op == VectorReduce::Mul) fv = 1.0f;
                else if (op->op == VectorReduce::Min) fv = std::numeric_limits<float>::infinity();
                else if (op->op == VectorReduce::Max) fv = -std::numeric_limits<float>::infinity();
                uint32_t u = 0; memcpy(&u, &fv, 4);
                bits = u;
            } else if (elem_t.bits() == 64) {
                double fv = 0.0;
                if (op->op == VectorReduce::Mul) fv = 1.0;
                else if (op->op == VectorReduce::Min) fv = std::numeric_limits<double>::infinity();
                else if (op->op == VectorReduce::Max) fv = -std::numeric_limits<double>::infinity();
                memcpy(&bits, &fv, 8);
            }
            if (elem_t.bits() <= 8) {
                body().write_byte((uint8_t)(bits & 0xFF));
            } else {
                body().write_signed_varint((int64_t)bits);
            }
        } else {
            body().write_varint((uint64_t)AttrInteger);  // tag
            body().write_varint(scalar_tidx);             // type index
            // IntegerAttr value: unsigned varint (must fit in width).
            int width = elem_t.bits();
            uint64_t mask = (width >= 64) ? ~(uint64_t)0 : (((uint64_t)1 << width) - 1);
            uint64_t ident = 0;
            switch (op->op) {
            case VectorReduce::Add:
            case VectorReduce::SaturatingAdd:
            case VectorReduce::Or:
                ident = 0; break;
            case VectorReduce::Mul:
                ident = 1; break;
            case VectorReduce::And:
                ident = mask; break;
            case VectorReduce::Min:
                ident = elem_t.is_uint() ? mask
                                         : (((uint64_t)1 << (width - 1)) - 1);
                break;
            case VectorReduce::Max:
                ident = elem_t.is_uint() ? 0
                                         : ((uint64_t)1 << (width - 1)) & mask;
                break;
            }
            // BoolAttr (width==1) is written as a single byte in the
            // inline path; everything else is unsigned varint.
            if (width == 1) {
                body().write_byte((uint8_t)(ident & 1));
            } else {
                body().write_varint(ident & mask);
            }
        }

        // Now the operands (variadic): count + ssa ids.
        body().write_varint(1);
        body().write_varint(src_id);

        // Region: 1 region, 1 block, 2 block args (cur, acc).
        body().write_varint(1);            // numRegions
        body().write_varint(1);            // numBlocks
        body().write_varint(2);            // numBlockArgs
        body().write_varint(zero_rank_tile_tidx);
        body().write_varint(zero_rank_tile_tidx);
        body().write_varint(block_op_count);
        body().write_bytes(block_body.data().data(), block_body.size());

        // Allocate the ReduceOp's result SSA id (after the block).
        current_id = alloc_id();
    }

    void visit(const Allocate *op) override {
        // Heap allocations were hoisted to host-side device_malloc and
        // entered as kernel args; nothing for us to do at the Allocate.
        if (op->memory_type == MemoryType::Heap) {
            op->body.accept(this);
            return;
        }
        // Otherwise promote it to a register tile if possible, and fall back
        // to an alloca.
        int64_t total_extent = 1;
        for (const Expr &e : op->extents) {
            const IntImm *imm = e.as<IntImm>();
            user_assert(imm) << "Tile IR codegen: allocation '" << op->name
                             << "' has non-constant extent\n";
            total_extent *= imm->value;
        }

        RegisterTileAnalyzer ana;
        ana.buf_name = op->name;
        ana.total_extent = (int)total_extent;
        ana.active_lets = active_lets;
        op->body.accept(&ana);
        if (!ana.ok || !ana.canonical.defined()) {
            debug(3) << "Allocating " << op->name << " with alloca: "
                     << total_extent << " elements\n";
            uint32_t ptr_tidx =
                module.types.add_tile({}, module.types.add_pointer(module.types.add_scalar(op->type)));
            uint32_t id = alloc_id();
            emit_op(OpAllocaOp);
            body().write_varint(ptr_tidx);
            body().write_varint(0);  // flags (not global)
            body().write_varint((uint64_t)total_extent);
            body().write_varint((uint64_t)std::max(16, op->type.bytes()));
            ScopedBinding<uint32_t> binding(symbol_table, op->name, id);
            auto prev_elem = buffer_elem_types.find(op->name);
            std::optional<Halide::Type> saved_elem;
            if (prev_elem != buffer_elem_types.end()) {
                saved_elem = prev_elem->second;
            }
            buffer_elem_types[op->name] = op->type;
            op->body.accept(this);
            if (saved_elem) {
                buffer_elem_types[op->name] = *saved_elem;
            } else {
                buffer_elem_types.erase(op->name);
            }
            return;
        }

        debug(3) << "Promoting " << op->name << " to a register tile of "
                 << total_extent << " elements, canonical index "
                 << ana.canonical << "\n";

        RegTile rt;
        rt.halide_type = ana.halide_type;
        rt.tile_type_idx = type_idx(ana.halide_type);
        // Initial value is undefined until first Store. We give it a
        // sentinel id; if a Load occurs before any Store we'll error.
        rt.current_id = UINT32_MAX;
        ScopedBinding<RegTile> binding(reg_tiles, op->name, rt);
        // Track the canonical Expr alongside.
        Expr saved_canon;
        bool had_prev = (reg_tile_index.count(op->name) > 0);
        if (had_prev) saved_canon = reg_tile_index[op->name];
        reg_tile_index[op->name] = ana.canonical;

        op->body.accept(this);

        if (had_prev) reg_tile_index[op->name] = saved_canon;
        else reg_tile_index.erase(op->name);
    }

    void visit(const Free *op) override {
    }

    // Emit OpIotaOp returning a tile<lanes x int_t>. Caller chooses
    // bitwidth via int_t (typically Int(32)).
    uint32_t emit_iota_1d(int lanes, const Halide::Type &int_t) {
        uint32_t tidx = module.types.get_exact_1d_tile_type_idx(int_t, lanes);
        uint32_t id = alloc_id();
        emit_op(OpIotaOp);
        body().write_varint(tidx);
        return id;
    }

    // Emit OpReshapeOp from src to result.
    uint32_t emit_reshape(uint32_t src_id, uint32_t result_tidx) {
        uint32_t id = alloc_id();
        emit_op(OpReshapeOp);
        body().write_varint(result_tidx);
        body().write_varint(src_id);
        return id;
    }

    // Emit OpBroadcastOp from src to result.
    uint32_t emit_broadcast_op(uint32_t src_id, uint32_t result_tidx) {
        uint32_t id = alloc_id();
        emit_op(OpBroadcastOp);
        body().write_varint(result_tidx);
        body().write_varint(src_id);
        return id;
    }

    // ---------------------------------------------------------------
    // TMA-style matrix loads via tensor_view + partition_view + load_view_tko.
    // This is the path that triggers tileiras to emit actual MMA ops.
    // ---------------------------------------------------------------

    // Emit OpMakeTensorViewOp on a kernel-arg buffer pointer.
    // shape and strides are static (passed via the type, no dynamic
    // operands).
    uint32_t emit_make_tensor_view_static(uint32_t buf_id,
                                          uint32_t tensor_view_tidx) {
        uint32_t out = alloc_id();
        emit_op(OpMakeTensorViewOp);
        body().write_varint(1);                      // numResults
        body().write_varint(tensor_view_tidx);       // result type
        // AttrSizedOperandSegments: base (required, 1), dynShape (variadic,
        // count + ids), dynStrides (variadic, count + ids).
        body().write_varint(buf_id);                 // base
        body().write_varint(0);                      // dynShape count = 0
        body().write_varint(0);                      // dynStrides count = 0
        return out;
    }

    // Emit OpMakePartitionViewOp.
    uint32_t emit_make_partition_view(uint32_t tensor_view_id,
                                      uint32_t partition_view_tidx) {
        uint32_t out = alloc_id();
        emit_op(OpMakePartitionViewOp);
        // MakePartitionView: 1 fixed result, 1 fixed operand, no variadics.
        // Operator::isVariadic() == false → no numResults varint.
        body().write_varint(partition_view_tidx);     // result type
        body().write_varint(tensor_view_id);          // operand
        return out;
    }

    // Flag bits for LoadViewTko:
    //   bit 0 = memory_scope, bit 1 = optimization_hints, bit 2 = token.
    static constexpr uint32_t LoadViewFlagOptHints = 0x2;
    static constexpr uint32_t LoadViewFlagToken = 0x4;

    void write_load_view_opt_hints() {
        body().write_varint(1);
        body().write_varint(module.strings.add(arch));
        body().write_varint(AttrDictionary);
        body().write_varint(1);
        body().write_varint(module.strings.add("allow_tma"));
        body().write_varint(AttrBool);
        body().write_byte(1);
    }

    // Emit OpLoadViewTkoOp on a partition_view at the given 2D tile index.
    // Returns the loaded tile SSA id.
    uint32_t emit_load_view_tko(uint32_t partition_view_id,
                                uint32_t result_tile_tidx,
                                const std::vector<uint32_t> &index_ids) {
        uint32_t result_id = alloc_id();
        uint32_t token_out = alloc_id();
        (void)token_out;
        emit_op(OpLoadViewTkoOp);
        body().write_varint(2);
        body().write_varint(result_tile_tidx);
        body().write_varint(module.types.add_token());
        uint32_t flags = LoadViewFlagOptHints;
        if (current_token != UINT32_MAX) {
            flags |= LoadViewFlagToken;
        }
        body().write_varint(flags);
        body().write_varint(static_cast<uint32_t>(MemOrderWeak));
        write_load_view_opt_hints();
        // inbounds: one bool per index dim
        body().write_varint(index_ids.size());
        for (size_t i = 0; i < index_ids.size(); i++) {
            body().write_byte(0);
        }
        body().write_varint(partition_view_id);
        body().write_varint(index_ids.size());
        for (uint32_t id : index_ids) {
            body().write_varint(id);
        }
        if (flags & LoadViewFlagToken) {
            body().write_varint(current_token);
        }
        current_token = token_out;
        return result_id;
    }

    // Store a vector as one multi-dimensional tile, with the contiguous
    // dimension last so that tileiras can vectorize it. Returns false if it
    // isn't a tile store.
    bool emit_tile_store(const Store *op, uint32_t buf_id, const Halide::Type &buf_elem) {
        MultiRamp mr;
        std::vector<int64_t> strides, extents;
        if (!is_tile_store(op, &mr, &strides, &extents)) {
            return false;
        }
        const int d = (int)extents.size();
        Halide::Type elem = op->value.type().element_of();

        op->value.accept(this);
        uint32_t val_id = current_id;

        uint32_t i32_idx = module.types.add_scalar(Int(32));
        uint32_t offsets_tidx = module.types.add_tile(extents, i32_idx);
        uint32_t offsets = UINT32_MAX;
        for (int i = 0; i < d; i++) {
            Halide::Type t = Int(32, (int)extents[i]);
            uint32_t stride = emit_broadcast(t, emit_constant_int(Int(32), strides[i]));
            uint32_t dim = emit_int_binop_overflow(OpMulIOp, t, emit_iota_1d(extents[i], Int(32)), stride);
            if (d > 1) {
                std::vector<int64_t> shape(d, 1);
                shape[i] = extents[i];
                dim = emit_reshape(dim, module.types.add_tile(shape, i32_idx));
                dim = emit_broadcast_op(dim, offsets_tidx);
            }
            if (offsets == UINT32_MAX) {
                offsets = dim;
            } else {
                uint32_t sum = alloc_id();
                emit_op(OpAddIOp);
                body().write_varint(offsets_tidx);
                body().write_varint(0);
                body().write_varint(offsets);
                body().write_varint(dim);
                offsets = sum;
            }
        }

        uint32_t elem_idx = module.types.add_scalar(elem);
        uint32_t ptr_idx = module.types.add_pointer(elem_idx);
        uint32_t ptr = buf_id;
        if (buf_elem != elem) {
            ptr = alloc_id();
            emit_op(OpPtrToPtrOp);
            body().write_varint(module.types.add_tile({}, ptr_idx));
            body().write_varint(buf_id);
        }
        ptr = emit_offset_buf(ptr, emit_scalar_i32(mr.base), elem);
        ptr = emit_assume_aligned_ptr(ptr, op->param, mr.base, elem);
        ptr = emit_reshape(ptr, module.types.add_tile(std::vector<int64_t>(d, 1), ptr_idx));
        uint32_t ptrs_tidx = module.types.add_tile(extents, ptr_idx);
        ptr = emit_broadcast_op(ptr, ptrs_tidx);
        uint32_t ptrs = alloc_id();
        emit_op(OpOffsetOp);
        body().write_varint(ptrs_tidx);
        body().write_varint(ptr);
        body().write_varint(offsets);
        if (strides[d - 1] == 1) {
            Expr row_start = mr.base;
            for (int i = 0; i + 1 < d; i++) {
                row_start += Variable::make(Int(32), unique_name('r')) * (int)strides[i];
            }
            int64_t align = pointer_alignment(op->param, row_start, elem);
            if (align > elem.bytes()) {
                ptrs = emit_assume_div_by(ptrs, ptrs_tidx, align, extents[d - 1], d - 1);
            }
        }

        emit_store(ptrs, emit_reshape(val_id, module.types.add_tile(extents, elem_idx)));
        return true;
    }

    // Build a tile-coordinate scalar SSA id (rank-0 i32 tile) from a Halide
    // Expr by first accepting the Expr to produce a scalar, then ensuring
    // the result type is rank-0 tile<i32>.
    uint32_t emit_scalar_i32(const Expr &e) {
        e.accept(this);
        return current_id;
    }

    // Emit a TMA-style 2D matrix load:
    //   tv = make_tensor_view(buf, shape=[shape0, shape1], strides=[s0, s1])
    //   pv = make_partition_view(tv) with tile=(M, K)
    //   tile = load_view_tko(pv, [i_tile, k_tile])
    uint32_t emit_tma_matrix_load(uint32_t buf_id,
                                  int64_t shape0, int64_t shape1,
                                  int64_t stride0, int64_t stride1,
                                  int64_t M, int64_t K,
                                  uint32_t tile_i_id, uint32_t tile_j_id,
                                  const Halide::Type &elem_type) {
        uint32_t scalar_idx = module.types.add_scalar(elem_type);
        // tileiras only vectorizes loads along the last tensor_view
        // dimension, so list the dimensions in decreasing stride order and
        // map the tile dimensions onto them with dim_map.
        uint32_t tv_tidx, pv_tidx;
        if (stride0 < stride1) {
            tv_tidx = module.types.add_tensor_view(scalar_idx,
                                                   {shape1, shape0},
                                                   {stride1, stride0});
            pv_tidx = module.types.add_partition_view({(int32_t)M, (int32_t)K},
                                                      tv_tidx, {1, 0});
        } else {
            tv_tidx = module.types.add_tensor_view(scalar_idx,
                                                   {shape0, shape1},
                                                   {stride0, stride1});
            pv_tidx = module.types.add_partition_view({(int32_t)M, (int32_t)K},
                                                      tv_tidx, {0, 1});
        }
        uint32_t result_tidx = module.types.add_tile({M, K}, scalar_idx);

        uint32_t tv_id = emit_make_tensor_view_static(buf_id, tv_tidx);
        uint32_t pv_id = emit_make_partition_view(tv_id, pv_tidx);
        return emit_load_view_tko(pv_id, result_tidx, {tile_i_id, tile_j_id});
    }

    // tile_ir_mmaf intrinsic arg layout:
    //   0:  A_id_load           6:  B_id_load
    //   1:  A_i_tile (Expr)     7:  B_k_tile (Expr)
    //   2:  A_k_tile (Expr)     8:  B_n_tile (Expr)
    //   3:  A_row_stride (Expr) 9:  B_row_stride (Expr)
    //   4:  A_col_stride (Expr) 10: B_col_stride (Expr)
    //   5:  A_extra (Expr,      11: B_extra (Expr,
    //       flat element                   flat element
    //       offset into A)                 offset into B)
    //  12:  acc_load
    //  13:  M (IntImm)
    //  14:  K (IntImm)
    //  15:  N (IntImm)
    static int mmaf_num_args() { return 16; }

    // Emit OffsetOp on a scalar (rank-0) buffer pointer: returns a fresh
    // scalar tile<ptr<elem>> shifted by `extra_id` elements.
    uint32_t emit_offset_buf(uint32_t buf_id, uint32_t extra_id,
                             const Halide::Type &elem_type) {
        uint32_t scalar_elem_idx = module.types.add_scalar(elem_type);
        uint32_t ptr_type_idx = module.types.add_pointer(scalar_elem_idx);
        uint32_t scalar_ptr_tile = module.types.add_tile({}, ptr_type_idx);
        uint32_t out = alloc_id();
        emit_op(OpOffsetOp);
        body().write_varint(scalar_ptr_tile);
        body().write_varint(buf_id);
        body().write_varint(extra_id);
        return out;
    }

public:
    // The alignment in bytes of a pointer to `elem_offset` elements past the
    // start of a buffer, implied by the buffer's host_alignment.
    int64_t pointer_alignment(const Parameter &p, const Expr &elem_offset,
                              const Halide::Type &elem_type) {
        const int64_t max_align = 128;
        auto pow2_factor = [&](int64_t v) -> int64_t {
            return v == 0 ? max_align : std::min(v & -v, max_align);
        };
        int64_t base_align = p.defined() ? p.host_alignment() : elem_type.bytes();
        ModulusRemainder mr = modulus_remainder(simplify(elem_offset));
        int64_t offset_align = std::min(pow2_factor(mr.modulus), pow2_factor(mr.remainder)) *
                               elem_type.bytes();
        return std::min({pow2_factor(base_align), offset_align, max_align});
    }

    // Wrap a tile of pointers in `assume div_by<align>`, optionally only
    // for the first of each group of `every` consecutive pointers along
    // dimension `along`.
    uint32_t emit_assume_div_by(uint32_t ptr_id, uint32_t ptr_tile_tidx, int64_t align,
                                int64_t every = 0, int64_t along = 0) {
        uint32_t out = alloc_id();
        emit_op(OpAssumeOp);
        body().write_varint(ptr_tile_tidx);
        body().write_varint(AttrDivBy);
        body().write_varint((uint64_t)align);
        if (every > 0) {
            body().write_varint(3);
            body().write_signed_varint(every);
            body().write_signed_varint(along);
        } else {
            body().write_varint(0);
        }
        body().write_varint(ptr_id);
        return out;
    }

    // Wrap a scalar pointer in `assume div_by<N>` for the alignment implied
    // by the buffer's host_alignment and the element offset applied to it.
    uint32_t emit_assume_aligned_ptr(uint32_t ptr_id, const Parameter &p,
                                     const Expr &elem_offset,
                                     const Halide::Type &elem_type) {
        int64_t align = pointer_alignment(p, elem_offset, elem_type);
        if (align <= elem_type.bytes()) {
            return ptr_id;
        }
        uint32_t scalar_elem_idx = module.types.add_scalar(elem_type);
        uint32_t ptr_type_idx = module.types.add_pointer(scalar_elem_idx);
        return emit_assume_div_by(ptr_id, module.types.add_tile({}, ptr_type_idx), align);
    }

private:

    // Lower a tile_ir_mmaf intrinsic to a TMA load of each operand tile, an
    // MmaFOp onto the accumulator tile, and a reshape back to the 1-D vector
    // the enclosing Store expects.
    void emit_tile_ir_mmaf(const Call *op) {
        internal_assert((int)op->args.size() == mmaf_num_args());
        const IntImm *M_imm = op->args[13].as<IntImm>();
        const IntImm *K_imm = op->args[14].as<IntImm>();
        const IntImm *N_imm = op->args[15].as<IntImm>();
        internal_assert(M_imm && K_imm && N_imm);
        int64_t M = M_imm->value, K = K_imm->value, N = N_imm->value;
        Halide::Type elem_op = op->args[0].type().element_of();
        Halide::Type elem_acc = op->type.element_of();

        op->args[12].accept(this);
        uint32_t scalar_acc_idx = module.types.add_scalar(elem_acc);
        uint32_t C_mn_tidx = module.types.add_tile({M, N}, scalar_acc_idx);
        uint32_t acc_2d = emit_reshape(current_id, C_mn_tidx);

        // Each operand tile is exactly the set of elements the vectorized
        // load it replaces would have read, so it is in bounds and the view
        // never needs to clip. Its shape is just large enough not to.
        const int64_t unbounded = std::numeric_limits<int32_t>::max();
        auto load_operand = [&](int load_arg, int64_t rows, int64_t cols) {
            const Load *ld = op->args[load_arg].as<Load>();
            internal_assert(ld && symbol_table.contains(ld->name));
            const IntImm *row_stride = op->args[load_arg + 3].as<IntImm>();
            const IntImm *col_stride = op->args[load_arg + 4].as<IntImm>();
            internal_assert(row_stride && col_stride)
                << "tile_ir_mmaf requires constant strides\n";
            const Expr &offset = op->args[load_arg + 5];
            uint32_t buf = emit_offset_buf(symbol_table.get(ld->name),
                                           emit_scalar_i32(offset), elem_op);
            buf = emit_assume_aligned_ptr(buf, ld->param, offset, elem_op);
            uint32_t row_tile = emit_scalar_i32(op->args[load_arg + 1]);
            uint32_t col_tile = emit_scalar_i32(op->args[load_arg + 2]);
            return emit_tma_matrix_load(buf, unbounded, unbounded,
                                        row_stride->value, col_stride->value,
                                        rows, cols, row_tile, col_tile, elem_op);
        };
        uint32_t A_tile = load_operand(0, M, K);
        uint32_t B_tile = load_operand(6, K, N);

        uint32_t result_2d = alloc_id();
        emit_op(OpMmaFOp);
        body().write_varint(C_mn_tidx);
        body().write_varint(0);  // flags
        body().write_varint(A_tile);
        body().write_varint(B_tile);
        body().write_varint(acc_2d);
        current_id = emit_reshape(result_2d, type_idx(op->type));
    }

    void visit(const Call *op) override {
        if (op->is_intrinsic(Call::bitwise_and)) {
            op->args[0].accept(this);
            uint32_t a = current_id;
            op->args[1].accept(this);
            uint32_t b = current_id;
            current_id = emit_simple_binop(OpAndIOp, op->type, a, b);
        } else if (op->is_intrinsic(Call::bitwise_or)) {
            op->args[0].accept(this);
            uint32_t a = current_id;
            op->args[1].accept(this);
            uint32_t b = current_id;
            current_id = emit_simple_binop(OpOrIOp, op->type, a, b);
        } else if (op->is_intrinsic(Call::bitwise_xor)) {
            op->args[0].accept(this);
            uint32_t a = current_id;
            op->args[1].accept(this);
            uint32_t b = current_id;
            current_id = emit_simple_binop(OpXOrIOp, op->type, a, b);
        } else if (op->is_intrinsic(Call::div_round_to_zero)) {
            op->args[0].accept(this);
            uint32_t a = current_id;
            op->args[1].accept(this);
            uint32_t b = current_id;
            current_id = emit_divi(op->type, a, b);
        } else if (op->is_intrinsic(Call::mod_round_to_zero)) {
            op->args[0].accept(this);
            uint32_t a = current_id;
            op->args[1].accept(this);
            uint32_t b = current_id;
            uint32_t id = alloc_id();
            emit_op(OpRemIOp);
            body().write_varint(type_idx(op->type));
            body().write_varint(static_cast<uint32_t>(
                op->type.is_uint() ? SignednessUnsigned : SignednessSigned));
            body().write_varint(a);
            body().write_varint(b);
            current_id = id;
        } else if (op->is_intrinsic(Call::bitwise_not)) {
            op->args[0].accept(this);
            uint32_t a = current_id;
            uint32_t ones = emit_constant_int(op->type, -1);
            current_id = emit_simple_binop(OpXOrIOp, op->type, a, ones);
        } else if (op->is_intrinsic(Call::shift_left)) {
            op->args[0].accept(this);
            uint32_t a = current_id;
            op->args[1].accept(this);
            uint32_t b = current_id;
            current_id = emit_int_binop_overflow(OpShLIOp, op->type, a, b);
        } else if (op->is_intrinsic(Call::shift_right)) {
            op->args[0].accept(this);
            uint32_t a = current_id;
            op->args[1].accept(this);
            uint32_t b = current_id;
            // ShRIOp: resultType | signedness(enum) | lhs | rhs
            uint32_t id = alloc_id();
            emit_op(OpShRIOp);
            body().write_varint(type_idx(op->type));
            body().write_varint(static_cast<uint32_t>(
                op->type.is_uint() ? SignednessUnsigned : SignednessSigned));
            body().write_varint(a);
            body().write_varint(b);
            current_id = id;
        } else if (op->is_intrinsic(Call::abs)) {
            op->args[0].accept(this);
            uint32_t a = current_id;
            Opcode abs_op = op->args[0].type().is_float() ? OpAbsFOp : OpAbsIOp;
            current_id = emit_unary_op(abs_op, op->type, a);
        } else if (op->is_intrinsic(Call::if_then_else)) {
            op->args[0].accept(this);
            uint32_t cond = current_id;
            op->args[1].accept(this);
            uint32_t tv = current_id;
            op->args[2].accept(this);
            uint32_t fv = current_id;
            uint32_t id = alloc_id();
            emit_op(OpSelectOp);
            body().write_varint(type_idx(op->type));
            body().write_varint(cond);
            body().write_varint(tv);
            body().write_varint(fv);
            current_id = id;
        } else if (op->is_intrinsic(Call::undef)) {
            current_id = emit_constant_int(op->type, 0);
        } else if (op->is_intrinsic(Call::likely) ||
                   op->is_intrinsic(Call::likely_if_innermost)) {
            op->args[0].accept(this);
        } else if (op->name == "tile_ir_mmaf") {
            emit_tile_ir_mmaf(op);
        } else if (op->name == "floor_f16" || op->name == "floor_f32" || op->name == "floor_f64") {
            op->args[0].accept(this);
            current_id = emit_unary_op(OpFloorOp, op->type, current_id);
        } else if (op->name == "ceil_f16" || op->name == "ceil_f32" || op->name == "ceil_f64") {
            op->args[0].accept(this);
            current_id = emit_unary_op(OpCeilOp, op->type, current_id);
        } else if (op->name == "sqrt_f16" || op->name == "sqrt_f32" || op->name == "sqrt_f64") {
            // SqrtOp: resultType | flags(1 bit: flush_to_zero) | rounding_mode | source
            op->args[0].accept(this); uint32_t val = current_id;
            uint32_t id = alloc_id();
            emit_op(OpSqrtOp);
            body().write_varint(type_idx(op->type));
            body().write_varint(0);  // flags: no flush_to_zero
            body().write_varint(static_cast<uint32_t>(RoundNearestEven));
            body().write_varint(val);
            current_id = id;
        } else if (op->name == "trunc_f16" || op->name == "trunc_f32" || op->name == "trunc_f64") {
            // trunc via FToI(RoundNearestIntToZero) + IToF
            op->args[0].accept(this); uint32_t val = current_id;
            Halide::Type ft = op->type;
            Halide::Type it = ft.bits() <= 32 ? Int(32) : Int(64);
            if (ft.lanes() > 1) it = it.with_lanes(ft.lanes());
            uint32_t as_int = alloc_id();
            emit_op(OpFToIOp);
            body().write_varint(type_idx(it));
            body().write_varint(0);  // flags
            body().write_varint(static_cast<uint32_t>(SignednessSigned));
            body().write_varint(static_cast<uint32_t>(RoundNearestIntToZero));
            body().write_varint(val);
            uint32_t id = alloc_id();
            emit_op(OpIToFOp);
            body().write_varint(type_idx(ft));
            body().write_varint(static_cast<uint32_t>(SignednessSigned));
            body().write_varint(static_cast<uint32_t>(RoundNearestEven));
            body().write_varint(as_int);
            current_id = id;
        } else if (op->is_intrinsic(Call::round)) {
            // Halide's round is round-half-to-even (banker's rounding).
            // Lower via a Halide expression:
            //   if x is already integer: return x
            //   else r = floor(x + 0.5); if r-x == 0.5 and r is odd, subtract 1
            Expr x = op->args[0];
            Halide::Type ft = op->type;
            Expr half = make_const(ft, 0.5);
            Expr fl = floor(x);
            Expr already_int = (fl == x);
            Expr r = floor(x + half);
            Expr on_half = (r - x == half);
            Halide::Type it = ft.bits() <= 32 ? Int(32) : Int(64);
            if (ft.lanes() > 1) it = it.with_lanes(ft.lanes());
            Expr r_int = cast(it, r);
            Expr is_odd = (r_int & 1) == 1;
            Expr adjusted = select(on_half && is_odd, r - make_const(ft, 1.0), r);
            Expr result = select(already_int, x, adjusted);
            result.accept(this);
        } else if (op->name == "sin_f16" || op->name == "sin_f32" || op->name == "sin_f64") {
            op->args[0].accept(this); uint32_t val = current_id;
            current_id = emit_unary_op(OpSinOp, op->type, val);
        } else if (op->name == "cos_f16" || op->name == "cos_f32" || op->name == "cos_f64") {
            op->args[0].accept(this); uint32_t val = current_id;
            current_id = emit_unary_op(OpCosOp, op->type, val);
        } else if (op->name == "tan_f16" || op->name == "tan_f32" || op->name == "tan_f64") {
            op->args[0].accept(this); uint32_t val = current_id;
            current_id = emit_unary_op(OpTanOp, op->type, val);
        } else if (op->name == "atan2_f16" || op->name == "atan2_f32" || op->name == "atan2_f64") {
            op->args[0].accept(this); uint32_t y = current_id;
            op->args[1].accept(this); uint32_t x = current_id;
            current_id = emit_simple_binop(OpAtan2Op, op->type, y, x);
        } else if (starts_with(op->name, "atan_") || starts_with(op->name, "asin_") ||
                   starts_with(op->name, "acos_") || starts_with(op->name, "asinh_") ||
                   starts_with(op->name, "acosh_") || starts_with(op->name, "atanh_")) {
            const std::string suffix = "_f" + std::to_string(op->type.bits());
            auto math = [&](const std::string &fn, const std::vector<Expr> &args) {
                return Call::make(op->type, fn + suffix, args, Call::PureExtern);
            };
            const Expr &x = op->args[0];
            Expr one = make_one(op->type);
            Expr result;
            if (starts_with(op->name, "atan_")) {
                result = math("atan2", {x, one});
            } else if (starts_with(op->name, "asin_")) {
                result = math("atan2", {x, math("sqrt", {one - x * x})});
            } else if (starts_with(op->name, "acos_")) {
                result = math("atan2", {math("sqrt", {one - x * x}), x});
            } else if (starts_with(op->name, "asinh_")) {
                Expr ax = abs(x);
                Expr r = math("log", {ax + math("sqrt", {ax * ax + one})});
                result = select(x < make_zero(op->type), -r, r);
            } else if (starts_with(op->name, "acosh_")) {
                result = math("log", {x + math("sqrt", {x * x - one})});
            } else {
                result = make_const(op->type, 0.5) * math("log", {(one + x) / (one - x)});
            }
            result.accept(this);
        } else if (op->name == "sinh_f16" || op->name == "sinh_f32" || op->name == "sinh_f64") {
            op->args[0].accept(this); uint32_t val = current_id;
            current_id = emit_unary_op(OpSinHOp, op->type, val);
        } else if (op->name == "cosh_f16" || op->name == "cosh_f32" || op->name == "cosh_f64") {
            op->args[0].accept(this); uint32_t val = current_id;
            current_id = emit_unary_op(OpCosHOp, op->type, val);
        } else if (op->name == "tanh_f16" || op->name == "tanh_f32" || op->name == "tanh_f64") {
            op->args[0].accept(this); uint32_t val = current_id;
            uint32_t id = alloc_id();
            emit_op(OpTanHOp);
            body().write_varint(type_idx(op->type));
            body().write_varint(static_cast<uint32_t>(RoundFull));
            body().write_varint(val);
            current_id = id;
        } else if (op->name == "exp_f16" || op->name == "exp_f32" || op->name == "exp_f64") {
            op->args[0].accept(this); uint32_t val = current_id;
            uint32_t id = alloc_id();
            emit_op(OpExpOp);
            body().write_varint(type_idx(op->type));
            body().write_varint(static_cast<uint32_t>(RoundFull));
            body().write_varint(val);
            current_id = id;
        } else if (op->name == "log_f16" || op->name == "log_f32" || op->name == "log_f64") {
            op->args[0].accept(this); uint32_t val = current_id;
            current_id = emit_unary_op(OpLogOp, op->type, val);
        } else if (op->name == "pow_f16" || op->name == "pow_f32" || op->name == "pow_f64") {
            op->args[0].accept(this); uint32_t a = current_id;
            op->args[1].accept(this); uint32_t b = current_id;
            uint32_t id = alloc_id();
            emit_op(OpPowOp);
            body().write_varint(type_idx(op->type));
            body().write_varint(a);
            body().write_varint(b);
            current_id = id;
        } else if (op->name == "fast_inverse_f16" || op->name == "fast_inverse_f32") {
            // 1 / x
            op->args[0].accept(this); uint32_t val = current_id;
            uint32_t one = emit_constant_float(op->type.element_of(), 1.0);
            if (op->type.lanes() > 1) {
                one = emit_broadcast(op->type, one);
            }
            current_id = emit_float_binop(OpDivFOp, op->type, one, val);
        } else if (op->name == "fast_inverse_sqrt_f16" || op->name == "fast_inverse_sqrt_f32" ||
                   op->name == "rsqrt_f16" || op->name == "rsqrt_f32" || op->name == "rsqrt_f64") {
            // RsqrtOp format: type | flags(1 bit flush_to_zero) | source
            op->args[0].accept(this); uint32_t val = current_id;
            uint32_t id = alloc_id();
            emit_op(OpRsqrtOp);
            body().write_varint(type_idx(op->type));
            body().write_varint(0);  // flags
            body().write_varint(val);
            current_id = id;
        } else if (op->is_intrinsic(Call::strict_fma)) {
            // Must preserve FMA semantics (single rounding); don't unstrictify.
            op->args[0].accept(this); uint32_t a = current_id;
            op->args[1].accept(this); uint32_t b = current_id;
            op->args[2].accept(this); uint32_t c = current_id;
            uint32_t id = alloc_id();
            emit_op(OpFmaOp);
            body().write_varint(type_idx(op->type));
            body().write_varint(0);  // flags
            body().write_varint(static_cast<uint32_t>(RoundNearestEven));
            body().write_varint(a);
            body().write_varint(b);
            body().write_varint(c);
            current_id = id;
        } else if (op->is_strict_float_intrinsic()) {
            Expr lowered = unstrictify_float(op);
            lowered.accept(this);
        } else if (op->name == "is_inf_f16" || op->name == "is_inf_f32" ||
                   op->name == "is_inf_f64") {
            // is_inf(x) = (abs(x) == inf)
            Halide::Type ft = op->args[0].type();
            Expr inf = make_const(ft, std::numeric_limits<double>::infinity());
            Expr expr = (abs(op->args[0]) == inf);
            if (op->type != Bool(ft.lanes())) {
                expr = cast(op->type, expr);
            }
            expr.accept(this);
        } else if (op->name == "is_finite_f16" || op->name == "is_finite_f32" ||
                   op->name == "is_finite_f64") {
            Halide::Type ft = op->args[0].type();
            Expr inf = make_const(ft, std::numeric_limits<double>::infinity());
            Expr expr = (abs(op->args[0]) < inf);
            if (op->type != Bool(ft.lanes())) {
                expr = cast(op->type, expr);
            }
            expr.accept(this);
        } else if (op->name == "is_nan_f16" || op->name == "is_nan_f32" ||
                   op->name == "is_nan_f64") {
            // is_nan(x) = (x != x) using unordered compare
            op->args[0].accept(this); uint32_t val = current_id;
            Halide::Type bool_type = Bool(op->args[0].type().lanes());
            uint32_t id = alloc_id();
            emit_op(OpCmpFOp);
            body().write_varint(type_idx(bool_type));
            body().write_varint(static_cast<uint32_t>(CmpNotEqual));
            body().write_varint(static_cast<uint32_t>(CmpUnordered));
            body().write_varint(val);
            body().write_varint(val);
            current_id = id;
            // Cast bool result to op->type (usually uint8)
            if (op->type != bool_type) {
                // Extend from i1 to the result type
                uint32_t ext_id = alloc_id();
                emit_op(OpExtIOp);
                body().write_varint(type_idx(op->type));
                body().write_varint(static_cast<uint32_t>(SignednessUnsigned));
                body().write_varint(id);
                current_id = ext_id;
            }
        } else if (op->is_intrinsic(Call::mux)) {
            lower_mux(op).accept(this);
        } else if (op->is_intrinsic(Call::absd)) {
            const Expr &a = op->args[0];
            const Expr &b = op->args[1];
            cast(op->type, select(a < b, b - a, a - b)).accept(this);
        } else if (op->is_intrinsic()) {
            // For any other intrinsic, lower it to primitive Halide IR and
            // re-visit. This handles the fixed-point math intrinsics:
            // saturating_cast, saturating_add/sub, widen_right_add/sub/mul,
            // widening_add/sub/mul, halving_add/sub, rounding_shift_left/right, etc.
            Expr lowered = lower_intrinsic(op);
            if (lowered.defined()) {
                lowered.accept(this);
            } else {
                internal_error << "Unsupported intrinsic in Tile IR codegen: "
                               << op->name << "\n";
            }
        } else {
            internal_error << "Unsupported call in Tile IR codegen: "
                           << op->name << "\n";
        }
    }

    // Unsupported IR nodes
    void visit(const Fork *) override {
        internal_error << "Fork not supported in Tile IR\n";
    }
    void visit(const Acquire *) override {
        internal_error << "Acquire not supported in Tile IR\n";
    }
    // Tile IR AtomicRMWMode enum values (from cuda-tile ODS).
    enum AtomicRMWMode : uint32_t {
        RMWAnd = 0,
        RMWOr = 1,
        RMWXor = 2,
        RMWAdd = 3,
        RMWAddF = 4,
        RMWMax = 5,
        RMWMin = 6,
        RMWUMax = 7,
        RMWUMin = 8,
        RMWXchg = 9,
    };

    // Try to match `buf[idx] = buf[idx] OP rhs` (where rhs doesn't
    // reference buf). Returns true on match and fills out mode/rhs.
    // Matches Add, Min, Max, And, Or, Xor.
    // Emit a CAS-retry loop implementing `buf[idx] = F(buf[idx])`
    // atomically. Uses OpLoadPtrTkoOp for the initial read, then an
    // OpLoopOp whose body does: compute `new = F(prev)`, `atomic_cas`,
    // compare-equal, and break-on-success.
    void emit_atomic_cas_loop(const Store *store,
                              const std::vector<std::pair<std::string, Expr>> &lets) {
        internal_assert(symbol_table.contains(store->name))
            << "atomic cas: buffer not found " << store->name << "\n";
        uint32_t buf_id = symbol_table.get(store->name);

        // Re-emit the enclosing lets so references in index/value resolve.
        std::vector<ScopedBinding<uint32_t>> let_bindings;
        let_bindings.reserve(lets.size());
        for (auto &[name, value] : lets) {
            value.accept(this);
            let_bindings.emplace_back(symbol_table, name, current_id);
        }

        // Compute the pointer.
        store->index.accept(this);
        uint32_t idx_id = current_id;
        Halide::Type value_t = store->value.type();
        Halide::Type buf_elem =
            lookup_buffer_elem_type(store->name, value_t);
        uint32_t ptr_id = emit_offset_ptr(buf_id, idx_id, value_t, buf_elem);

        // Initial load: OpLoadPtrTkoOp with no mask, no token.
        uint32_t saved_outer_token = current_token;
        current_token = UINT32_MAX;
        emit_load(value_t, ptr_id);
        uint32_t initial_prev_id = current_id;

        // Substitute the matching load in store->value with a placeholder
        // variable so we can re-emit the expression against the loop's
        // prev iter-arg.
        const std::string placeholder = "__tileir_atomic_prev";
        Expr find = Load::make(value_t, store->name, store->index,
                               Buffer<>(), Parameter(),
                               const_true(value_t.lanes()),
                               ModulusRemainder(), false);
        Expr replace = Variable::make(value_t, placeholder);
        Expr new_value_expr = substitute(find, replace, store->value);

        // Capture the loop body into a sub-encoder.
        BlockScope scope = begin_block_scope();
        uint32_t prev_arg_id = alloc_id();  // block arg: prev
        // Region ops are in a fresh memory-token scope.
        current_token = UINT32_MAX;

        {
            ScopedBinding<uint32_t> prev_binding(symbol_table, placeholder,
                                                 prev_arg_id);
            // Emit new_val = F(prev).
            new_value_expr.accept(this);
        }
        uint32_t new_val_id = current_id;

        // Emit atomic_cas_tko with no mask, no token.
        uint32_t token_type_idx = module.types.add_token();
        uint32_t actual_id = alloc_id();
        uint32_t cas_tok_id = alloc_id();
        (void)cas_tok_id;

        emit_op(OpAtomicCASTkoOp);
        body().write_varint(type_idx(value_t));       // result type
        body().write_varint(token_type_idx);          // result_token type
        body().write_varint(0);                        // flags: no mask, no token
        body().write_varint(static_cast<uint32_t>(MemOrderRelaxed));
        body().write_varint(1);                        // MemoryScope::DEVICE
        body().write_varint(ptr_id);                   // pointers
        body().write_varint(prev_arg_id);              // cmp
        body().write_varint(new_val_id);               // val

        // Compare actual == prev -> tile<i1>. Tile IR's atomic_cas uses
        // bitwise equality on floats, so for float types we bitcast the
        // two scalar tiles to same-width int before comparing.
        uint32_t lhs_id = actual_id;
        uint32_t rhs_id = prev_arg_id;
        Halide::Type cmp_t = value_t;
        if (value_t.is_float()) {
            Halide::Type int_t = Int(value_t.bits(), value_t.lanes());
            uint32_t lhs_cast = alloc_id();
            emit_op(OpBitcastOp);
            body().write_varint(type_idx(int_t));
            body().write_varint(lhs_id);
            uint32_t rhs_cast = alloc_id();
            emit_op(OpBitcastOp);
            body().write_varint(type_idx(int_t));
            body().write_varint(rhs_id);
            lhs_id = lhs_cast;
            rhs_id = rhs_cast;
            cmp_t = int_t;
        }
        Halide::Type bool_t = UInt(1, value_t.lanes());
        uint32_t same_id = alloc_id();
        emit_op(OpCmpIOp);
        body().write_varint(type_idx(bool_t));
        body().write_varint(static_cast<uint32_t>(CmpEqual));
        body().write_varint(static_cast<uint32_t>(
            cmp_t.is_uint() ? SignednessUnsigned : SignednessSigned));
        body().write_varint(lhs_id);
        body().write_varint(rhs_id);

        // Build `if (same) { break actual }` (else is empty).
        BlockScope then_scope = begin_block_scope();
        emit_op(OpBreakOp);
        body().write_varint(0);            // numResults=0 (isVariadic)
        body().write_varint(1);            // numOperands=1
        body().write_varint(actual_id);
        uint32_t then_op_count = op_count;
        Encoder then_bytes;
        std::swap(then_bytes, function.body);
        std::swap(then_scope.saved_body, function.body);
        op_count = then_scope.saved_op_count;
        function.next_ssa_id = then_scope.saved_next_ssa_id;
        current_token = then_scope.saved_current_token;

        // Emit IfOp(same) { break actual } (no else region).
        emit_op(OpIfOp);
        body().write_varint(0);            // numResults=0
        body().write_varint(same_id);
        body().write_varint(2);            // numRegions
        // then region: 1 block, 0 block args, <then_op_count> ops
        body().write_varint(1);
        body().write_varint(0);
        body().write_varint(then_op_count);
        body().write_bytes(then_bytes.data().data(), then_bytes.size());
        // else region: 0 blocks
        body().write_varint(0);

        // Continue with actual as next prev.
        emit_op(OpContinueOp);
        body().write_varint(0);            // numResults=0 (isVariadic)
        body().write_varint(1);            // numOperands=1
        body().write_varint(actual_id);

        // Capture the loop-body bytes and restore the outer encoder.
        uint32_t loop_op_count = op_count;
        Encoder loop_bytes;
        std::swap(loop_bytes, function.body);
        std::swap(scope.saved_body, function.body);
        op_count = scope.saved_op_count;
        function.next_ssa_id = scope.saved_next_ssa_id;
        current_token = saved_outer_token;

        // Now emit OpLoopOp proper.
        //   numResults(vi) + resultType x N   (isVariadic)
        //   numOperands(vi) + initIds x N
        //   numRegions=1, numBlocks=1, numBlockArgs=1, blockArgType
        //   numOps(vi) + body bytes
        emit_op(OpLoopOp);
        body().write_varint(1);                        // numResults=1
        body().write_varint(type_idx(value_t));        // result type = tile<T>
        body().write_varint(1);                        // numOperands=1
        body().write_varint(initial_prev_id);
        body().write_varint(1);                        // numRegions
        body().write_varint(1);                        // numBlocks
        body().write_varint(1);                        // numBlockArgs
        body().write_varint(type_idx(value_t));        // block arg type
        body().write_varint(loop_op_count);
        body().write_bytes(loop_bytes.data().data(), loop_bytes.size());

        // Allocate the loop's result SSA id (discarded).
        current_id = alloc_id();
    }

    static bool match_atomic_rmw(const Store *store, AtomicRMWMode &mode,
                                 Expr &rhs) {
        const Load *load_a = nullptr;
        const Expr *other = nullptr;

        auto try_binop = [&](const Expr &a, const Expr &b, AtomicRMWMode m,
                             bool commutative) -> bool {
            if (auto *la = a.as<Load>();
                la && la->name == store->name &&
                equal(la->index, store->index) &&
                !expr_uses_var(b, store->name)) {
                load_a = la; other = &b; mode = m; return true;
            }
            if (commutative) {
                if (auto *lb = b.as<Load>();
                    lb && lb->name == store->name &&
                    equal(lb->index, store->index) &&
                    !expr_uses_var(a, store->name)) {
                    load_a = lb; other = &a; mode = m; return true;
                }
            }
            return false;
        };

        const Expr &v = store->value;
        bool matched = false;
        bool is_float = v.type().is_float();
        bool is_uint = v.type().is_uint();
        if (const Add *add = v.as<Add>())
            matched = try_binop(add->a, add->b, is_float ? RMWAddF : RMWAdd, true);
        else if (const Min *mn = v.as<Min>())
            matched = try_binop(mn->a, mn->b, is_uint ? RMWUMin : RMWMin, true);
        else if (const Max *mx = v.as<Max>())
            matched = try_binop(mx->a, mx->b, is_uint ? RMWUMax : RMWMax, true);
        else if (const Call *c = v.as<Call>()) {
            if (c->is_intrinsic(Call::bitwise_and))
                matched = try_binop(c->args[0], c->args[1], RMWAnd, true);
            else if (c->is_intrinsic(Call::bitwise_or))
                matched = try_binop(c->args[0], c->args[1], RMWOr, true);
            else if (c->is_intrinsic(Call::bitwise_xor))
                matched = try_binop(c->args[0], c->args[1], RMWXor, true);
        }
        if (!matched) return false;
        rhs = *other;
        (void)load_a;
        return true;
    }

    // Find the Store at the bottom of an Atomic body, peeling off any
    // enclosing LetStmts and Blocks and tracking the lets so that
    // the arg expression (and the index) get them in scope.
    void visit(const Atomic *op) override {
        // Walk into nested lets and blocks looking for a single Store.
        std::vector<std::pair<std::string, Expr>> lets;
        std::vector<Stmt> stack;
        stack.push_back(op->body);
        const Store *store = nullptr;
        while (!stack.empty()) {
            Stmt s = stack.back(); stack.pop_back();
            if (const LetStmt *ls = s.as<LetStmt>()) {
                lets.emplace_back(ls->name, ls->value);
                stack.push_back(ls->body);
            } else if (const Block *b = s.as<Block>()) {
                // Process first before rest; stack is LIFO, push rest first.
                if (b->rest.defined()) stack.push_back(b->rest);
                stack.push_back(b->first);
            } else if (const Store *st = s.as<Store>()) {
                if (store) { store = nullptr; break; }  // multiple stores
                store = st;
            } else if (const Evaluate *ev = s.as<Evaluate>()) {
                (void)ev;  // ignore
            } else {
                store = nullptr;  // unsupported shape
                break;
            }
        }

        AtomicRMWMode mode = RMWAdd;
        Expr rhs;
        if (!store || !is_const_one(store->predicate)) {
            // Unrecognized atomic body shape: fall back to non-atomic.
            op->body.accept(this);
            return;
        }

        const bool is_rmw = match_atomic_rmw(store, mode, rhs);
        if (!is_rmw) {
            // Arbitrary update: emit a CAS loop around the body.
            emit_atomic_cas_loop(store, lets);
            return;
        }

        internal_assert(symbol_table.contains(store->name))
            << "atomic: buffer not found " << store->name << "\n";
        uint32_t buf_id = symbol_table.get(store->name);

        // Re-emit the enclosing lets so that any references in the
        // index / rhs resolve correctly.
        std::vector<ScopedBinding<uint32_t>> let_bindings;
        let_bindings.reserve(lets.size());
        for (auto &[name, value] : lets) {
            value.accept(this);
            let_bindings.emplace_back(symbol_table, name, current_id);
        }

        store->index.accept(this);
        uint32_t idx_id = current_id;
        rhs.accept(this);
        uint32_t arg_id = current_id;

        Halide::Type value_t = store->value.type();
        Halide::Type buf_elem =
            lookup_buffer_elem_type(store->name, value_t);
        uint32_t ptr_id = emit_offset_ptr(buf_id, idx_id, value_t, buf_elem);

        // Emit OpAtomicRMWTkoOp.
        // Layout (from cuda-tile ODS + Bytecode writer):
        //   opcode
        //   resultType (tile), result_token_type
        //   flags (bit 0 = mask present, bit 1 = token present)
        //   attrs (ODS order): memory_ordering_semantics, memory_scope, mode
        //   operands (AttrSizedOperandSegments, fixed order):
        //     pointers (1), arg (1), mask (0 or 1), token (0 or 1)
        uint32_t token_type_idx = module.types.add_token();
        uint32_t result_id = alloc_id();
        uint32_t token_out = alloc_id();

        // Flag bits for optional operands (order: mask bit 0, token bit 1).
        uint32_t flags = 0;
        constexpr uint32_t RMWFlagToken = 0x2;
        if (current_token != UINT32_MAX) flags |= RMWFlagToken;

        emit_op(OpAtomicRMWTkoOp);
        body().write_varint(type_idx(value_t));     // result type
        body().write_varint(token_type_idx);        // result_token type
        body().write_varint(flags);

        // Attributes: memory_ordering_semantics, memory_scope, mode
        // (I32EnumAttr values written as inline varints).
        body().write_varint(static_cast<uint32_t>(MemOrderRelaxed));
        body().write_varint(1);  // MemoryScope::DEVICE
        body().write_varint(static_cast<uint32_t>(mode));

        // Operands: pointers, arg, [mask], [token]
        body().write_varint(ptr_id);
        body().write_varint(arg_id);
        // mask not present (flag bit 0 = 0): nothing to write
        if (flags & RMWFlagToken) {
            body().write_varint(current_token);
        }

        // The atomic_rmw returns a new token; thread it through.
        current_token = token_out;
        current_id = result_id;
        (void)result_id;  // result value is dead here (we don't use it)
    }
    void visit(const Provide *) override {
        internal_error << "Provide not supported in Tile IR\n";
    }
    void visit(const Realize *) override {
        internal_error << "Realize not supported in Tile IR\n";
    }
    void visit(const Block *op) override {
        op->first.accept(this);
        if (op->rest.defined()) {
            op->rest.accept(this);
        }
    }
    void visit(const Prefetch *) override { /* ignore */
    }
};

class CodeGen_TileIR_Dev : public CodeGen_GPU_Dev {
public:
    explicit CodeGen_TileIR_Dev(const Target &target)
        : target(target) {
    }

    void add_kernel(Stmt stmt,
                    const std::string &name,
                    const std::vector<DeviceArgument> &args) override {
        debug(2) << "CodeGen_TileIR_Dev::add_kernel " << name << "\n"
                 << stmt << "\n";

        TileIR::Function func;
        func.name = name;
        func.name_idx = module.strings.add(name);
        func.flags = FuncKindKernel;
        // tileiras sizes its shared-memory pipeline from the occupancy hint,
        // and does much worse with none at all, so default to 4 blocks per
        // SM.
        const std::string arch = "sm_" + std::to_string(target.get_cuda_capability_lower_bound());
        func.optimization_hints[arch]["occupancy"] =
            kernel_min_resident_blocks > 0 ? kernel_min_resident_blocks : 4;

        current_kernel_name = name;

        TileIR_Emitter emitter(module, func, arch);
        std::vector<uint32_t> param_type_idxs;

        for (const auto &arg : args) {
            debug(2) << "  arg: " << arg.name << " is_buffer=" << arg.is_buffer << "\n";
            uint32_t type_idx;
            if (arg.is_buffer) {
                // Buffer args: tile<ptr<element_type>>
                uint32_t elem_idx = module.types.add_scalar(arg.type);
                uint32_t ptr_idx = module.types.add_pointer(elem_idx);
                // Scalar tile wrapping the pointer
                type_idx = module.types.add_tile({}, ptr_idx);
            } else {
                // Scalar args: tile<scalar_type> (scalar tile)
                type_idx = module.types.get_type_idx(arg.type);
            }
            param_type_idxs.push_back(type_idx);

            uint32_t arg_id = func.alloc_id();
            emitter.symbol_table.push(arg.name, arg_id);
            if (arg.is_buffer) {
                emitter.buffer_elem_types[arg.name] = arg.type;
            }
        }

        func.func_type_idx = module.types.add_function(
            static_cast<uint32_t>(param_type_idxs.size()), param_type_idxs,
            0, {});

        // Attach the alignment of each buffer pointer, so tileiras can
        // vectorize the accesses through it.
        std::map<std::string, Parameter> buffer_params;
        visit_with(stmt.get(),
                   [&](auto *self, const Load *op) {
                       if (op->param.defined()) {
                           buffer_params[op->name] = op->param;
                       }
                       self->visit_base(op);
                   },
                   [&](auto *self, const Store *op) {
                       if (op->param.defined()) {
                           buffer_params[op->name] = op->param;
                       }
                       self->visit_base(op);
                   });
        for (const auto &arg : args) {
            auto it = buffer_params.find(arg.name);
            if (arg.is_buffer && it != buffer_params.end()) {
                uint32_t id = emitter.symbol_table.get(arg.name);
                uint32_t aligned = emitter.emit_assume_aligned_ptr(id, it->second, 0, arg.type);
                emitter.symbol_table.pop(arg.name);
                emitter.symbol_table.push(arg.name, aligned);
            }
        }

        // Rewrite Euclidean Div/Mod into div_round_to_zero / mod_round_to_zero
        // plus sign correction, so the emitter can use Tile IR's truncating
        // DivIOp/RemIOp directly.
        stmt = LowerEuclideanDivMod()(stmt);
        stmt = lower_concat_bits(stmt);

        // Emit the body
        stmt.accept(&emitter);

        // ReturnOp (isVariadic due to Variadic operands): numResults + numOperands
        func.body.write_varint(static_cast<uint64_t>(OpReturnOp));
        func.body.write_varint(0);  // numResults = 0
        func.body.write_varint(0);  // numOperands = 0

        module.functions.push_back(std::move(func));
    }

    std::vector<char> compile_to_src() override {
        std::vector<char> output;
        module.encode(output);
        debug(2) << "Tile IR bytecode: " << output.size() << " bytes\n";
        if (const char *path = getenv("HL_TILEIR_DUMP_FILE")) {
            std::ofstream f(path, std::ios::binary);
            f.write(output.data(), output.size());
        }
        return output;
    }

    std::string get_current_kernel_name() override {
        return current_kernel_name;
    }

    void dump() override {
    }

    std::string api_unique_name() override {
        // We share a runtime module with the ptx backend.
        return "cuda";
    }

    std::string print_gpu_name(const std::string &name) override {
        return name;
    }

    void init_module() override {
        module = TileIR::Module();
    }

    bool kernel_run_takes_types() const override {
        return false;
    }

    void set_kernel_min_resident_blocks(int n) override {
        kernel_min_resident_blocks = n;
    }

private:
    Target target;
    TileIR::Module module;
    std::string current_kernel_name;
    int kernel_min_resident_blocks = 0;
};

}  // namespace

std::unique_ptr<CodeGen_GPU_Dev> new_CodeGen_TileIR_Dev(const Target &target) {
    return std::make_unique<CodeGen_TileIR_Dev>(target);
}

Stmt lower_cuda_tile_mma(const Stmt &s) {
    return LowerMma()(s);
}

}  // namespace Internal
}  // namespace Halide
