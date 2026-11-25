#include "CodeGen_TileIR_Dev.h"

#include "CanonicalizeGPUVars.h"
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

#include <array>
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

    // Enclosing Serial/Unrolled loop names, innermost last.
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

    static Expr strip_cast(const Expr &e) {
        const Cast *c = e.as<Cast>();
        return c ? c->value : e;
    }

    // Split a simplify()'d expression into a (non-const part) + (const).
    static void split_off_const(const Expr &e_in, Expr &non_const_part, int64_t &const_part) {
        Expr e = simplify(e_in);
        const Add *a = e.as<Add>();
        if (auto c = as_const_int(e)) {
            const_part = *c;
            non_const_part = make_zero(e.type());
        } else if (auto c = a ? as_const_int(a->b) : std::nullopt) {
            const_part = *c;
            non_const_part = a->a;
        } else {
            const_part = 0;
            non_const_part = e;
        }
    }

    // Decompose e as a * var + b, where a and b don't depend on var.
    static bool linear_decomp(const Expr &e, const std::string &var, Expr &a, Expr &b) {
        b = simplify(substitute(var, make_zero(e.type()), e));
        a = simplify(substitute(var, make_one(e.type()), e) - b);
        return is_const_zero(simplify(e - (a * Variable::make(e.type(), var) + b)));
    }

    // Decompose base as tile * (extent * stride) + offset. The tile
    // coordinate is either an exact quotient, or a free variable of base
    // with coefficient extent * stride.
    static bool tile_coord(const Expr &base, int extent, const Expr &stride,
                           Expr &tile, Expr &offset) {
        Expr divisor = simplify(IntImm::make(Int(32), extent) * stride);
        tile = simplify(base / divisor);
        offset = make_zero(Int(32));
        if (is_const_zero(simplify(base - tile * divisor))) {
            return true;
        }
        std::vector<std::string> vars;
        visit_with(base, [&](auto *, const Variable *v) {
            if (std::find(vars.begin(), vars.end(), v->name) == vars.end()) {
                vars.push_back(v->name);
            }
        });
        for (const std::string &v : vars) {
            Expr coeff;
            if (linear_decomp(base, v, coeff, offset) &&
                is_const_zero(simplify(coeff - divisor))) {
                tile = Variable::make(Int(32), v);
                return true;
            }
        }
        return false;
    }

    Expr match_mma(const Store *store) {
        auto fail = [&](const char *why) {
            debug(3) << "LowerMma: not matching " << store->name << ": " << why << "\n";
            return Expr();
        };
        if (for_stack.empty()) {
            return fail("not in a serial loop");
        }
        const std::string &loop_var = for_stack.back();
        Expr lv = Variable::make(Int(32), loop_var);

        const Add *add = store->value.as<Add>();
        if (!add) {
            return fail("not an Add");
        }
        Expr reduce = strip_cast(add->a), acc = strip_cast(add->b);
        if (!reduce.as<VectorReduce>()) {
            std::swap(reduce, acc);
        }
        const VectorReduce *vr = reduce.as<VectorReduce>();
        const Mul *mul = (vr && vr->op == VectorReduce::Add) ? vr->value.as<Mul>() : nullptr;
        if (!mul) {
            return fail("not a sum of products");
        }
        const Load *acc_ld = acc.as<Load>();
        if (!acc_ld || acc_ld->name != store->name || !equal(acc_ld->index, store->index)) {
            return fail("not accumulating into the stored location");
        }
        const int MN = vr->type.lanes();
        if (mul->type.lanes() % MN) {
            return fail("reduction factor mismatch");
        }
        const int K = mul->type.lanes() / MN;

        // Each operand is a load of a multiramp. In lane order (k, n, m) from
        // innermost out, A doesn't depend on n and B doesn't depend on m.
        MultiRamp mr[2];
        const Load *ld[2] = {is_load_of_multiramp(mul->a, Scope<Expr>::empty_scope(), &mr[0]),
                             is_load_of_multiramp(mul->b, Scope<Expr>::empty_scope(), &mr[1])};
        if (!ld[0] || !ld[1]) {
            return fail("operands are not loads of multiramps");
        }
        int a_idx = -1, M = 0, N = 0;
        std::vector<Expr> s[2];
        for (int m = 1; m <= MN && a_idx < 0; m++) {
            const int n = MN / m;
            if (MN % m ||
                !mr[0].strides_for_shape({K, n, m}, &s[0]) ||
                !mr[1].strides_for_shape({K, n, m}, &s[1])) {
                continue;
            }
            for (int i = 0; i < 2; i++) {
                const std::vector<Expr> &sa = s[i], &sb = s[1 - i];
                if (is_const_zero(sa[1]) && !is_const_zero(sa[0]) && !is_const_zero(sa[2]) &&
                    is_const_zero(sb[2]) && !is_const_zero(sb[0]) && !is_const_zero(sb[1])) {
                    a_idx = i;
                    M = m;
                    N = n;
                }
            }
        }
        if (a_idx < 0) {
            return fail("operands are not an MxK by KxN matrix multiply");
        }
        const int b_idx = 1 - a_idx;
        const Load *A_ld = ld[a_idx], *B_ld = ld[b_idx];
        if (!is_const_one(A_ld->predicate) || !is_const_one(B_ld->predicate)) {
            return fail("predicated operand load");
        }
        const Expr &A_is = s[a_idx][0], &A_os = s[a_idx][2];
        const Expr &B_is = s[b_idx][0], &B_os = s[b_idx][1];

        // A's base is i_tile * M * A_os + k_tile * K * A_is + A_extra, where
        // only the k term depends on the loop variable.
        Expr A_k_coeff, A_ob, A_i_tile, A_k_tile, A_i_extra, A_k_extra;
        if (!linear_decomp(mr[a_idx].base, loop_var, A_k_coeff, A_ob) ||
            !tile_coord(A_ob, M, A_os, A_i_tile, A_i_extra) ||
            !tile_coord(simplify(A_k_coeff * lv), K, A_is, A_k_tile, A_k_extra)) {
            return fail("can't find A's tile coordinates");
        }

        // B's base is (c1 * loop_var + c2) * K * B_is + n_tile * N * B_os +
        // B_extra, for integer constants c1 > 0 and c2. c1 > 1 comes from
        // unrolling the loop over k tiles.
        Expr B_k_coeff, B_rest;
        auto k_stride = as_const_int(simplify(K * B_is));
        if (!k_stride || *k_stride <= 0 ||
            !linear_decomp(mr[b_idx].base, loop_var, B_k_coeff, B_rest)) {
            return fail("can't find B's k tile coordinate");
        }
        auto c1 = as_const_int(B_k_coeff);
        if (!c1 || *c1 <= 0 || *c1 % *k_stride) {
            return fail("B's k tile coordinate is not a positive multiple of the loop variable");
        }
        int64_t b_const;
        split_off_const(B_rest, B_rest, b_const);
        const int64_t c2 = b_const / *k_stride;
        if (int64_t residual = b_const - c2 * *k_stride) {
            B_rest = simplify(B_rest + IntImm::make(Int(32), residual));
        }
        Expr B_k_tile = simplify(IntImm::make(Int(32), *c1 / *k_stride) * lv + IntImm::make(Int(32), c2));
        Expr B_n_tile, B_extra;
        if (!tile_coord(B_rest, N, B_os, B_n_tile, B_extra)) {
            return fail("can't find B's n tile coordinate");
        }

        // See TileIR_Emitter::mmaf_num_args for the argument layout.
        auto buffer_ref = [](const Load *l) {
            return Load::make(l->type.element_of(), l->name, 0, l->image, l->param,
                              const_true(), ModulusRemainder(), false);
        };
        return Call::make(vr->type, "tile_ir_mmaf",
                          {buffer_ref(A_ld), A_i_tile, A_k_tile, A_os, A_is, simplify(A_i_extra + A_k_extra),
                           buffer_ref(B_ld), B_k_tile, B_n_tile, B_is, B_os, B_extra,
                           acc, M, K, N},
                          Call::Intrinsic);
    }

    Stmt visit(const Store *op) override {
        Expr mma = match_mma(op);
        if (mma.defined()) {
            return op->with(mma, op->index, op->predicate, op->alignment);
        }
        return IRMutator::visit(op);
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
    Scope<Halide::Type> buffer_elem_types;

    // ---- Register tiles ------------------------------------------------
    // Allocations whose every Load/Store is a full-tile access at one
    // canonical index get promoted to live entirely as SSA tile values.
    // No global allocation, no Load/Store traffic — the value is just
    // whatever `current_id` says, threaded through enclosing serial For
    // loops as iter_args.
    struct RegTile {
        uint32_t current_id = UINT32_MAX;  // SSA id of the tile's current value
        uint32_t tile_type_idx;            // Tile IR type index for the tile
        Halide::Type halide_type;          // Halide vector type
        Expr index;                        // Canonical index of every access
    };
    Scope<RegTile> reg_tiles;

    // Active LetStmt bindings (mirroring the IR scope). Used to
    // canonicalize index expressions when matching a Load/Store against
    // a register-tile's expected index. Distinct from `symbol_table`,
    // which holds SSA ids; this map holds the original Halide Exprs.
    std::map<std::string, Expr> active_lets;

    // Substitute all active lets and simplify, so two indices that are
    // equivalent after let-folding compare equal.
    static Expr canonicalize_index(const std::map<std::string, Expr> &lets, const Expr &e) {
        return simplify(substitute(lets, e));
    }

    // RAII helper that mirrors a let binding into a map of active lets, so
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
            LetTracker lt(active_lets, op->name, op->value);
            op->body.accept(this);
        }
        void visit(const Let *op) override {
            LetTracker lt(active_lets, op->name, op->value);
            op->body.accept(this);
        }
        void visit(const For *op) override {
            inner_loop_vars.push_back(op->name);
            IRVisitor::visit(op);
            inner_loop_vars.pop_back();
        }
        void check(const Expr &idx, const Halide::Type &val_type) {
            if (!ok) return;
            if (val_type.lanes() != total_extent) { ok = false; return; }
            Expr canon = canonicalize_index(active_lets, idx);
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

    // Write an opcode and the op's leading varint fields.
    void emit_op(Opcode opcode, std::initializer_list<uint64_t> fields = {}) {
        body().write_varint(static_cast<uint64_t>(opcode));
        write_varints(fields);
        op_count++;
    }

    void write_varints(std::initializer_list<uint64_t> fields) {
        for (uint64_t f : fields) {
            body().write_varint(f);
        }
    }

    // A count followed by that many varints.
    void write_list(const std::vector<uint32_t> &vals) {
        body().write_varint(vals.size());
        for (uint32_t v : vals) {
            body().write_varint(v);
        }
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

    // The ops of a region's single block, captured so the block can be
    // written after the owning op's operands.
    struct CapturedBlock {
        uint32_t op_count;
        Encoder bytes;
    };

    // End a block scope, restoring the outer encoder, op count, SSA ids, and
    // token.
    CapturedBlock end_block_scope(BlockScope &scope) {
        CapturedBlock block;
        block.op_count = op_count;
        std::swap(block.bytes, function.body);
        std::swap(scope.saved_body, function.body);
        op_count = scope.saved_op_count;
        function.next_ssa_id = scope.saved_next_ssa_id;
        current_token = scope.saved_current_token;
        return block;
    }

    // Write a region holding one block:
    // numBlocks | numArgs | argTypes | numOps | ops
    void write_region(const CapturedBlock &block, const std::vector<uint32_t> &arg_types = {}) {
        body().write_varint(1);
        write_list(arg_types);
        body().write_varint(block.op_count);
        body().write_bytes(block.bytes.data().data(), block.bytes.size());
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

    static uint32_t signedness(const Halide::Type &t) {
        return t.is_uint() ? SignednessUnsigned : SignednessSigned;
    }

    // Binary ops: resultType | attrs | lhs | rhs, where the attrs depend on
    // the op.
    uint32_t emit_binop(Opcode op, const Halide::Type &t, uint32_t lhs, uint32_t rhs) {
        uint32_t id = alloc_id();
        emit_op(op, {type_idx(t)});
        switch (op) {
        case OpAddFOp:
        case OpSubFOp:
        case OpMulFOp:
        case OpDivFOp:
            write_varints({0,  // flags
                           RoundNearestEven});
            break;
        case OpAddIOp:
        case OpSubIOp:
        case OpMulIOp:
        case OpShLIOp:
        case OpMinFOp:
        case OpMaxFOp:
            body().write_varint(0);  // flags
            break;
        case OpDivIOp:
            write_varints({signedness(t), RoundZero});
            break;
        case OpRemIOp:
        case OpMinIOp:
        case OpMaxIOp:
        case OpShRIOp:
            body().write_varint(signedness(t));
            break;
        default:
            break;
        }
        write_varints({lhs, rhs});
        return id;
    }

    // Emit an Expr and return its SSA id.
    uint32_t codegen(const Expr &e) {
        e.accept(this);
        return current_id;
    }

    void visit_binop(const Expr &a, const Expr &b, const Halide::Type &t, Opcode float_op, Opcode int_op) {
        uint32_t lhs = codegen(a);
        uint32_t rhs = codegen(b);
        current_id = emit_binop(t.is_float() ? float_op : int_op, t, lhs, rhs);
    }

    // Unary ops: resultType | attrs | source, where the attrs depend on the
    // op.
    uint32_t emit_unary(Opcode op, const Halide::Type &t, uint32_t src) {
        uint32_t id = alloc_id();
        emit_op(op, {type_idx(t)});
        switch (op) {
        case OpSqrtOp:
            write_varints({0,  // flags
                           RoundNearestEven});
            break;
        case OpRsqrtOp:
            body().write_varint(0);  // flags
            break;
        case OpTanHOp:
        case OpExpOp:
            body().write_varint(RoundFull);
            break;
        default:
            break;
        }
        body().write_varint(src);
        return id;
    }

    // Broadcast a scalar tile to a vector tile. BroadcastOp requires the
    // source and result ranks to match, so the scalar is first reshaped to
    // tile<1xT>.
    uint32_t emit_broadcast(const Halide::Type &result_type, uint32_t src) {
        internal_assert(result_type.lanes() > 1);
        uint32_t row = emit_reshape(src, type_idx_1d(result_type.element_of(), 1));
        return emit_broadcast_op(row, type_idx(result_type));
    }

    // ExtractOp: numResults | resultType | numOperands | source | index. The
    // result is a rank-1 tile of `lanes` elements, and the index counts
    // result-sized chunks.
    uint32_t emit_extract_1d(const Halide::Type &elem_t, int lanes, uint32_t src_id, int index) {
        uint32_t idx = emit_constant_int(Int(32), index);
        uint32_t id = alloc_id();
        emit_op(OpExtractOp, {1,  // numResults
                              type_idx_1d(elem_t, lanes),
                              2,  // numOperands
                              src_id,
                              idx});
        return id;
    }

    // ExtractOp requires the result to have the source's rank, so a scalar
    // extracted from a vector is reshaped from tile<1xT>.
    uint32_t emit_extract(const Halide::Type &result_type, uint32_t src_id,
                          int src_lanes, int index) {
        uint32_t id = emit_extract_1d(result_type.element_of(), result_type.lanes(), src_id, index);
        if (src_lanes > 1 && result_type.is_scalar()) {
            return emit_reshape(id, type_idx(result_type));
        }
        return id;
    }

    // Concatenate equal-sized rank-1 pieces with a balanced tree of CatOps.
    // Each piece has a power-of-two number of lanes, and the piece count is
    // padded with zeros to a power of two, so every intermediate result is a
    // power-of-two size.
    uint32_t emit_concat(std::vector<uint32_t> pieces, const Halide::Type &piece_t) {
        Halide::Type elem_t = piece_t.element_of();
        if (!is_power_of_two(pieces.size())) {
            uint32_t zero = codegen(make_zero(piece_t));
            if (piece_t.is_scalar()) {
                zero = emit_reshape(zero, type_idx_1d(elem_t, 1));
            }
            pieces.resize(next_power_of_two(pieces.size()), zero);
        }
        int lanes = piece_t.lanes();
        while (pieces.size() > 1) {
            lanes *= 2;
            std::vector<uint32_t> next;
            for (size_t i = 0; i < pieces.size(); i += 2) {
                next.push_back(alloc_id());
                emit_op(OpCatOp, {type_idx(elem_t.with_lanes(lanes)),
                                  0,  // dim
                                  pieces[i],
                                  pieces[i + 1]});
            }
            pieces.swap(next);
        }
        return pieces[0];
    }

    // Emit a ConstantOp for DenseIntOrFPElements
    // Format: opcode | resultType | value_attr(self-contained DenseElements)
    uint32_t emit_constant_int(const Halide::Type &t, int64_t value) {
        uint32_t id = alloc_id();
        emit_op(OpConstantOp, {type_idx(t)});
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
        emit_op(OpConstantOp, {type_idx(t)});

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

    // FToFOp: resultType | rounding | source
    // IToFOp: resultType | signedness | rounding | source
    // FToIOp: resultType | flags | signedness | rounding | source
    // ExtIOp: resultType | signedness | source
    // TruncIOp: resultType | overflow | source
    void visit(const Cast *op) override {
        uint32_t val_id = codegen(op->value);
        const Halide::Type &src = op->value.type();
        const Halide::Type &dst = op->type;
        const bool numeric = (src.is_int_or_uint() || src.is_float()) &&
                             (dst.is_int_or_uint() || dst.is_float());
        if (!numeric || (src.is_int_or_uint() && dst.is_int_or_uint() && src.bits() == dst.bits())) {
            current_id = emit_unary(OpBitcastOp, dst, val_id);
            return;
        }
        current_id = alloc_id();
        if (src.is_float() && dst.is_float()) {
            emit_op(OpFToFOp, {type_idx(dst), RoundNearestEven});
        } else if (dst.is_float()) {
            emit_op(OpIToFOp, {type_idx(dst), signedness(src), RoundNearestEven});
        } else if (src.is_float()) {
            emit_op(OpFToIOp, {type_idx(dst),
                               0,  // flags
                               signedness(dst),
                               RoundNearestIntToZero});
        } else if (dst.bits() > src.bits()) {
            emit_op(OpExtIOp, {type_idx(dst), signedness(src)});
        } else {
            emit_op(OpTruncIOp, {type_idx(dst), OverflowNone});
        }
        body().write_varint(val_id);
    }

    void visit(const Reinterpret *op) override {
        op->value.accept(this);
        current_id = emit_unary(OpBitcastOp, op->type, current_id);
    }

    void visit(const Add *op) override {
        visit_binop(op->a, op->b, op->type, OpAddFOp, OpAddIOp);
    }

    void visit(const Sub *op) override {
        visit_binop(op->a, op->b, op->type, OpSubFOp, OpSubIOp);
    }

    void visit(const Mul *op) override {
        visit_binop(op->a, op->b, op->type, OpMulFOp, OpMulIOp);
    }

    void visit(const Div *op) override {
        visit_binop(op->a, op->b, op->type, OpDivFOp, OpDivIOp);
    }

    void visit(const Mod *op) override {
        visit_binop(op->a, op->b, op->type, OpRemFOp, OpRemIOp);
    }

    void visit(const Min *op) override {
        visit_binop(op->a, op->b, op->type, OpMinFOp, OpMinIOp);
    }

    void visit(const Max *op) override {
        visit_binop(op->a, op->b, op->type, OpMaxFOp, OpMaxIOp);
    }

    // CmpFOp: resultType | predicate | ordering | lhs | rhs
    // CmpIOp: resultType | predicate | signedness | lhs | rhs
    uint32_t emit_cmp(ComparisonPredicate pred, const Halide::Type &operand_t, uint32_t a, uint32_t b,
                      ComparisonOrdering ordering = CmpOrdered) {
        uint32_t id = alloc_id();
        const bool f = operand_t.is_float();
        emit_op(f ? OpCmpFOp : OpCmpIOp, {type_idx(Bool(operand_t.lanes())), pred,
                                          f ? (uint32_t)ordering : signedness(operand_t), a, b});
        return id;
    }

    void visit_cmp(const Expr &a, const Expr &b, ComparisonPredicate pred) {
        uint32_t lhs = codegen(a);
        uint32_t rhs = codegen(b);
        current_id = emit_cmp(pred, a.type(), lhs, rhs);
    }

    void visit(const EQ *op) override {
        visit_cmp(op->a, op->b, CmpEqual);
    }
    void visit(const NE *op) override {
        visit_cmp(op->a, op->b, CmpNotEqual);
    }
    void visit(const LT *op) override {
        visit_cmp(op->a, op->b, CmpLessThan);
    }
    void visit(const LE *op) override {
        visit_cmp(op->a, op->b, CmpLessThanOrEqual);
    }
    void visit(const GT *op) override {
        visit_cmp(op->a, op->b, CmpGreaterThan);
    }
    void visit(const GE *op) override {
        visit_cmp(op->a, op->b, CmpGreaterThanOrEqual);
    }

    void visit(const And *op) override {
        visit_binop(op->a, op->b, op->type, OpAndIOp, OpAndIOp);
    }

    void visit(const Or *op) override {
        visit_binop(op->a, op->b, op->type, OpOrIOp, OpOrIOp);
    }

    void visit(const Not *op) override {
        // Not(x) = XOr(x, true)
        op->a.accept(this);
        uint32_t a = current_id;
        uint32_t true_id = emit_constant_int(op->type.element_of(), 1);
        if (op->type.lanes() > 1) {
            true_id = emit_broadcast(op->type, true_id);
        }
        current_id = emit_binop(OpXOrIOp, op->type, a, true_id);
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
        emit_op(OpSelectOp, {type_idx(op->type), cond, tv, fv});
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
        emit_op(OpIotaOp, {module.types.add_tile({n}, elem_idx)});
        uint32_t col = emit_reshape(iota, module.types.add_tile({n, 1}, elem_idx));
        uint32_t rows = emit_broadcast_op(col, module.types.add_tile({n, m}, elem_idx));
        rows = emit_reshape(rows, type_idx(t));

        uint32_t scaled = emit_binop(OpMulIOp, t, rows, stride);
        return emit_binop(OpAddIOp, t, scaled, base);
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
        const Halide::Type t = op->type;
        uint32_t base = emit_broadcast(t, codegen(op->base));
        uint32_t stride = emit_broadcast(t, codegen(op->stride));
        uint32_t iota = alloc_id();
        emit_op(OpIotaOp, {type_idx(t)});
        uint32_t scaled = emit_binop(t.is_float() ? OpMulFOp : OpMulIOp, t, iota, stride);
        current_id = emit_binop(t.is_float() ? OpAddFOp : OpAddIOp, t, scaled, base);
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
        emit_op(OpMakeTokenOp, {module.types.add_token()});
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
    static constexpr uint32_t LoadFlagToken = 0x10;
    // StorePtrTkoOp flags:
    //   bit 0 = memory_scope, bit 1 = optimization_hints,
    //   bit 2 = mask, bit 3 = token.
    static constexpr uint32_t StoreFlagMask = 0x4;
    static constexpr uint32_t StoreFlagToken = 0x8;

    // Optional operands are UINT32_MAX when absent. Their presence is
    // recorded in the op's flags.
    static uint32_t flag_if_present(uint32_t id, uint32_t flag) {
        return id == UINT32_MAX ? 0 : flag;
    }

    void write_if_present(uint32_t id) {
        if (id != UINT32_MAX) {
            body().write_varint(id);
        }
    }

    // mask_id: UINT32_MAX = no mask; otherwise a tile<Nxi1> SSA id
    //   matching the result/value lane count.
    void emit_load(const Halide::Type &result_type, uint32_t ptr_id,
                   uint32_t mask_id = UINT32_MAX) {
        uint32_t result_id = alloc_id();
        uint32_t token_out = alloc_id();  // token result

        uint32_t flags = flag_if_present(mask_id, LoadFlagMask) |
                         flag_if_present(current_token, LoadFlagToken);
        emit_op(OpLoadPtrTkoOp, {type_idx(result_type), module.types.add_token(), flags,
                                 static_cast<uint32_t>(MemOrderWeak), ptr_id});
        write_if_present(mask_id);
        write_if_present(current_token);
        current_token = token_out;
        current_id = result_id;
    }

    void emit_store(uint32_t ptr_id, uint32_t val_id,
                    uint32_t mask_id = UINT32_MAX) {
        uint32_t token_out = alloc_id();  // token result

        uint32_t flags = flag_if_present(mask_id, StoreFlagMask) |
                         flag_if_present(current_token, StoreFlagToken);
        emit_op(OpStorePtrTkoOp, {module.types.add_token(), flags,
                                  static_cast<uint32_t>(MemOrderWeak), ptr_id, val_id});
        write_if_present(mask_id);
        write_if_present(current_token);
        current_token = token_out;
    }

    // A pointer, or a vector of pointers, to elements at idx_id of a buffer.
    // OffsetOp requires the pointer and the offsets to have the same shape.
    uint32_t emit_offset_ptr(uint32_t ptr_id, uint32_t idx_id, const Halide::Type &elem_type,
                             const Halide::Type &buffer_elem_type) {
        uint32_t ptr_type_idx = module.types.add_pointer(module.types.add_scalar(elem_type.element_of()));
        if (buffer_elem_type != elem_type.element_of()) {
            ptr_id = emit_ptr_cast(ptr_id, ptr_type_idx);
        }
        uint32_t result_tidx = module.types.add_tile({}, ptr_type_idx);
        if (elem_type.is_vector()) {
            int lanes = next_power_of_two(elem_type.lanes());
            ptr_id = emit_reshape(ptr_id, module.types.add_tile({1}, ptr_type_idx));
            result_tidx = module.types.add_tile({lanes}, ptr_type_idx);
            ptr_id = emit_broadcast_op(ptr_id, result_tidx);
        }
        uint32_t id = alloc_id();
        emit_op(OpOffsetOp, {result_tidx, ptr_id, idx_id});
        return id;
    }

    // Reinterpret a scalar pointer as a pointer of another element type.
    uint32_t emit_ptr_cast(uint32_t ptr_id, uint32_t ptr_type_idx) {
        uint32_t id = alloc_id();
        emit_op(OpPtrToPtrOp, {module.types.add_tile({}, ptr_type_idx), ptr_id});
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
        uint32_t in_range = emit_cmp(CmpLessThan, i32_t, idx, limit);
        if (mask_id == UINT32_MAX) {
            return in_range;
        }
        return emit_binop(OpAndIOp, Bool(lanes), mask_id, in_range);
    }

    Halide::Type lookup_buffer_elem_type(const std::string &name, const Halide::Type &fallback) {
        const Halide::Type *t = buffer_elem_types.find(name);
        return t ? *t : fallback.element_of();
    }

    // Returns true if `name` is a register tile and `idx` matches its
    // canonical index after let substitution.
    bool reg_tile_index_matches(const std::string &name, const Expr &idx) {
        const RegTile *rt = reg_tiles.find(name);
        return rt && equal(canonicalize_index(active_lets, idx), rt->index);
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

    void update_reg_tile(const std::string &name, uint32_t new_id) {
        reg_tiles.ref(name).current_id = new_id;
    }
    uint32_t get_reg_tile_current(const std::string &name) {
        return reg_tiles.get(name).current_id;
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
        emit_op(OpAssertOp, {module.strings.add("Halide assertion failed in GPU kernel"), cond});
    }

    void visit(const ProducerConsumer *op) override {
        op->body.accept(this);
    }

    // The x, y, z results of a single GetTileBlockIdOp.
    std::optional<std::array<uint32_t, 3>> block_ids;

    uint32_t block_id(const std::string &loop_name) {
        if (!block_ids) {
            block_ids = {alloc_id(), alloc_id(), alloc_id()};
            uint32_t i32 = type_idx(Int(32));
            emit_op(OpGetTileBlockIdOp, {i32, i32, i32});
        }
        for (int i = 2; i > 0; i--) {
            if (ends_with(loop_name, gpu_block_name(i))) {
                return (*block_ids)[i];
            }
        }
        return (*block_ids)[0];
    }

    void visit(const For *op) override {
        if (op->for_type == ForType::GPUBlock) {
            uint32_t var_id = block_id(op->name);
            if (!is_const_zero(op->min)) {
                var_id = emit_binop(OpAddIOp, Int(32), var_id, codegen(op->min));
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
            uint32_t ub_id = emit_binop(OpAddIOp, Int(32), min_id, extent_id);

            uint32_t step_id = emit_constant_int(Int(32), 1);

            std::vector<std::string> tiles = carried_reg_tiles({op->body});
            std::vector<uint32_t> init_ids = carried_values(tiles);
            std::vector<uint32_t> types = carried_types(tiles);

            BlockScope scope = begin_block_scope();
            uint32_t iv_id = alloc_id();
            std::vector<uint32_t> iter_ids;
            for (size_t i = 0; i < types.size(); i++) {
                iter_ids.push_back(alloc_id());
            }
            set_carried_values(tiles, iter_ids);
            {
                ScopedBinding<uint32_t> binding(symbol_table, op->name, iv_id);
                op->body.accept(this);
            }
            emit_carried_terminator(OpContinueOp, tiles);
            CapturedBlock block = end_block_scope(scope);

            std::vector<uint32_t> operands = {min_id, ub_id, step_id};
            operands.insert(operands.end(), init_ids.begin(), init_ids.end());
            emit_op(OpForOp);
            write_list(types);
            body().write_varint(0);  // flags
            write_list(operands);
            body().write_varint(1);  // numRegions
            types.insert(types.begin(), type_idx(Int(32)));  // induction var
            write_region(block, types);
            bind_carried_results(tiles);
        } else {
            internal_error << "Unsupported for_type in Tile IR codegen: "
                           << op->for_type << "\n";
        }
    }

    // Values carried through a For or If region are the memory token,
    // followed by the register tiles written inside the region.
    std::vector<std::string> carried_reg_tiles(std::initializer_list<Stmt> stmts) {
        ensure_current_token();
        FindRegTileWrites finder;
        finder.reg_tiles = &reg_tiles;
        for (const Stmt &s : stmts) {
            if (s.defined()) {
                s.accept(&finder);
            }
        }
        for (const std::string &n : finder.written) {
            get_or_init_reg_tile(n);
        }
        return finder.written;
    }

    std::vector<uint32_t> carried_types(const std::vector<std::string> &tiles) {
        std::vector<uint32_t> types = {module.types.add_token()};
        for (const std::string &n : tiles) {
            types.push_back(reg_tiles.get(n).tile_type_idx);
        }
        return types;
    }

    std::vector<uint32_t> carried_values(const std::vector<std::string> &tiles) {
        std::vector<uint32_t> ids = {current_token};
        for (const std::string &n : tiles) {
            ids.push_back(get_reg_tile_current(n));
        }
        return ids;
    }

    void set_carried_values(const std::vector<std::string> &tiles, const std::vector<uint32_t> &ids) {
        current_token = ids[0];
        for (size_t i = 0; i < tiles.size(); i++) {
            update_reg_tile(tiles[i], ids[i + 1]);
        }
    }

    // A ContinueOp or YieldOp passing on the carried values.
    void emit_carried_terminator(Opcode opcode, const std::vector<std::string> &tiles) {
        emit_op(opcode, {0});  // numResults
        write_list(carried_values(tiles));
    }

    // Bind the carried values to the results of the region op just emitted.
    void bind_carried_results(const std::vector<std::string> &tiles) {
        std::vector<uint32_t> ids;
        for (size_t i = 0; i < tiles.size() + 1; i++) {
            ids.push_back(alloc_id());
        }
        set_carried_values(tiles, ids);
    }

    CapturedBlock capture_branch(const Stmt &stmt, const std::vector<std::string> &tiles,
                                 const std::vector<uint32_t> &entry_ids) {
        BlockScope scope = begin_block_scope();
        set_carried_values(tiles, entry_ids);
        if (stmt.defined()) {
            stmt.accept(this);
        }
        emit_carried_terminator(OpYieldOp, tiles);
        return end_block_scope(scope);
    }

    void visit(const IfThenElse *op) override {
        op->condition.accept(this);
        uint32_t cond_id = current_id;

        // Branches yield the carried values, so an else block is always
        // emitted.
        std::vector<std::string> tiles = carried_reg_tiles({op->then_case, op->else_case});
        std::vector<uint32_t> entry_ids = carried_values(tiles);
        CapturedBlock then_block = capture_branch(op->then_case, tiles, entry_ids);
        CapturedBlock else_block = capture_branch(op->else_case, tiles, entry_ids);

        emit_op(OpIfOp);
        write_list(carried_types(tiles));
        write_varints({cond_id, 2});  // numRegions
        write_region(then_block);
        write_region(else_block);
        bind_carried_results(tiles);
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
            std::vector<uint32_t> pieces;
            for (const Expr &v : op->vectors) {
                pieces.push_back(codegen(v));
                if (v.type().is_scalar()) {
                    // CatOp needs rank 1.
                    pieces.back() = emit_reshape(pieces.back(), type_idx_1d(v.type(), 1));
                }
            }
            current_id = emit_concat(pieces, op->vectors[0].type());
        } else if (auto cols = op->is_transpose();
                   cols && is_tile_shape(op->type.lanes() / *cols, *cols)) {
            // Transpose of a row-major [rows, cols] matrix: reshape, permute,
            // reshape back.
            const int rows = op->type.lanes() / *cols;
            uint32_t elem_idx = module.types.add_scalar(op->type.element_of());
            uint32_t mat = emit_reshape(codegen(op->vectors[0]), module.types.add_tile({rows, *cols}, elem_idx));
            uint32_t id = alloc_id();
            emit_op(OpPermuteOp, {module.types.add_tile({*cols, rows}, elem_idx), 2});
            body().write_le_i32(1);
            body().write_le_i32(0);
            body().write_varint(mat);
            current_id = emit_reshape(id, type_idx(op->type));
        } else if (auto slice = op->is_slice();
                   slice && slice->stride == 1 &&
                   is_power_of_two(op->type.lanes()) &&
                   slice->begin % op->type.lanes() == 0 &&
                   op->vectors[0].type().lanes() % op->type.lanes() == 0) {
            // A contiguous aligned slice is a single ExtractOp.
            current_id = emit_extract(op->type, codegen(op->vectors[0]),
                                      op->vectors[0].type().lanes(),
                                      slice->begin / op->type.lanes());
        } else if (op->is_extract_element()) {
            current_id = emit_extract(op->type, codegen(op->vectors[0]),
                                      op->vectors[0].type().lanes(), op->indices[0]);
        } else {
            // General shuffle: extract each element and concatenate them.
            std::vector<uint32_t> vec_ids;
            for (const Expr &v : op->vectors) {
                vec_ids.push_back(codegen(v));
            }
            Halide::Type elem_t = op->type.element_of();
            std::vector<uint32_t> elems;
            for (int idx : op->indices) {
                size_t vec = 0;
                while (idx >= op->vectors[vec].type().lanes()) {
                    idx -= op->vectors[vec].type().lanes();
                    vec++;
                }
                elems.push_back(emit_extract_1d(elem_t, 1, vec_ids[vec], idx));
            }
            current_id = emit_concat(elems, elem_t);
        }
    }

    // Write a constant as a self-contained IntegerAttr or FloatAttr:
    // tag | type | value. Float values are the bits as a signed varint and
    // integer values an unsigned varint, except that bools (BoolAttr) are a
    // single byte.
    void write_typed_attr(const Expr &value) {
        Halide::Type t = value.type();
        uint64_t bits = 0;
        if (const FloatImm *f = value.as<FloatImm>()) {
            body().write_varint((uint64_t)AttrFloat);
            if (t.bits() == 16) {
                bits = float16_t(f->value).to_bits();
            } else if (t.bits() == 32) {
                bits = reinterpret_bits<uint32_t>((float)f->value);
            } else {
                bits = reinterpret_bits<uint64_t>(f->value);
            }
        } else {
            body().write_varint((uint64_t)AttrInteger);
            if (auto i = as_const_int(value)) {
                bits = (uint64_t)*i;
            } else {
                bits = *as_const_uint(value);
            }
            if (t.bits() < 64) {
                bits &= ((uint64_t)1 << t.bits()) - 1;
            }
        }
        body().write_varint(module.types.add_scalar(t));
        if (t.is_bool()) {
            body().write_byte((uint8_t)bits);
        } else if (t.is_float()) {
            body().write_signed_varint((int64_t)bits);
        } else {
            body().write_varint(bits);
        }
    }

    // ReduceOp: numResults | resultTypes | dim | identities | numOperands |
    // operands | region. The region's block args are the current element
    // and the accumulator, and it yields their combination.
    void visit(const VectorReduce *op) override {
        int in_lanes = op->value.type().lanes();
        int out_lanes = op->type.lanes();
        internal_assert(in_lanes % out_lanes == 0);
        const int factor = in_lanes / out_lanes;
        Halide::Type elem_t = op->type.element_of();

        auto binop = [&](const Expr &a, const Expr &b) -> Expr {
            switch (op->op) {
            case VectorReduce::Add:
                return a + b;
            case VectorReduce::SaturatingAdd:
                return saturating_add(a, b);
            case VectorReduce::Mul:
                return a * b;
            case VectorReduce::Min:
                return min(a, b);
            case VectorReduce::Max:
                return max(a, b);
            case VectorReduce::And:
                return elem_t.is_bool() ? (a && b) : (a & b);
            case VectorReduce::Or:
                return elem_t.is_bool() ? (a || b) : (a | b);
            }
            return Expr();
        };

        // A reduction to out_lanes > 1 reduces dim 1 of an [out_lanes, factor]
        // tile, so both must be powers of two. Other shapes, and reductions
        // with no Tile IR identity, are scalarized.
        if ((out_lanes != 1 && !is_tile_shape(out_lanes, factor)) ||
            op->op == VectorReduce::SaturatingAdd) {
            Expr value = Variable::make(op->value.type(), unique_name('t'));
            std::vector<Expr> lanes;
            for (int outer = 0; outer < out_lanes; outer++) {
                Expr acc = Shuffle::make_extract_element(value, outer * factor);
                for (int inner = 1; inner < factor; inner++) {
                    acc = binop(acc, Shuffle::make_extract_element(value, outer * factor + inner));
                }
                lanes.push_back(acc);
            }
            Expr result = (lanes.size() == 1) ? lanes[0] : Shuffle::make_concat(lanes);
            Let::make(value.as<Variable>()->name, op->value, result).accept(this);
            return;
        }

        Expr identity;
        switch (op->op) {
        case VectorReduce::Add:
        case VectorReduce::SaturatingAdd:
        case VectorReduce::Or:
            identity = make_zero(elem_t);
            break;
        case VectorReduce::Mul:
            identity = make_one(elem_t);
            break;
        case VectorReduce::Min:
            identity = elem_t.max();
            break;
        case VectorReduce::Max:
            identity = elem_t.min();
            break;
        case VectorReduce::And:
            identity = elem_t.is_int() ? make_const(elem_t, -1) : elem_t.max();
            break;
        }

        op->value.accept(this);
        uint32_t src_id = current_id;
        const int dim = out_lanes == 1 ? 0 : 1;
        if (dim == 1) {
            uint32_t elem_idx = module.types.add_scalar(elem_t);
            src_id = emit_reshape(src_id, module.types.add_tile({out_lanes, factor}, elem_idx));
        }

        BlockScope scope = begin_block_scope();
        const std::string cur_name = unique_name('t'), acc_name = unique_name('t');
        {
            ScopedBinding<uint32_t> cur(symbol_table, cur_name, alloc_id());
            ScopedBinding<uint32_t> acc(symbol_table, acc_name, alloc_id());
            binop(Variable::make(elem_t, acc_name), Variable::make(elem_t, cur_name)).accept(this);
        }
        emit_op(OpYieldOp, {0,  // numResults
                            1,  // numOperands
                            current_id});
        CapturedBlock block = end_block_scope(scope);

        emit_op(OpReduceOp, {1,  // numResults
                             type_idx(op->type),
                             (uint64_t)dim,
                             1});  // numIdentities
        write_typed_attr(identity);
        write_varints({1,  // numOperands
                       src_id,
                       1});  // numRegions
        uint32_t elem_tidx = type_idx(elem_t);
        write_region(block, {elem_tidx, elem_tidx});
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
            emit_op(OpAllocaOp, {ptr_tidx,
                                 0,  // flags (not global)
                                 (uint64_t)total_extent,
                                 (uint64_t)std::max(16, op->type.bytes())});
            ScopedBinding<uint32_t> binding(symbol_table, op->name, id);
            ScopedBinding<Halide::Type> elem_binding(buffer_elem_types, op->name, op->type);
            op->body.accept(this);
            return;
        }

        debug(3) << "Promoting " << op->name << " to a register tile of "
                 << total_extent << " elements, canonical index "
                 << ana.canonical << "\n";

        RegTile rt;
        rt.halide_type = ana.halide_type;
        rt.tile_type_idx = type_idx(ana.halide_type);
        rt.index = ana.canonical;
        ScopedBinding<RegTile> binding(reg_tiles, op->name, rt);
        op->body.accept(this);
    }

    void visit(const Free *op) override {
    }

    // Emit OpIotaOp returning a tile<lanes x int_t>. Caller chooses
    // bitwidth via int_t (typically Int(32)).
    uint32_t emit_iota_1d(int lanes, const Halide::Type &int_t) {
        uint32_t tidx = module.types.get_exact_1d_tile_type_idx(int_t, lanes);
        uint32_t id = alloc_id();
        emit_op(OpIotaOp, {tidx});
        return id;
    }

    // Emit OpReshapeOp from src to result.
    uint32_t emit_reshape(uint32_t src_id, uint32_t result_tidx) {
        uint32_t id = alloc_id();
        emit_op(OpReshapeOp, {result_tidx, src_id});
        return id;
    }

    // Emit OpBroadcastOp from src to result.
    uint32_t emit_broadcast_op(uint32_t src_id, uint32_t result_tidx) {
        uint32_t id = alloc_id();
        emit_op(OpBroadcastOp, {result_tidx, src_id});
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
        emit_op(OpMakeTensorViewOp, {1,                   // numResults
                                     tensor_view_tidx});  // result type
        // AttrSizedOperandSegments: base (required, 1), dynShape (variadic,
        // count + ids), dynStrides (variadic, count + ids).
        write_varints({buf_id,  // base
                       0,       // dynShape count = 0
                       0});     // dynStrides count = 0
        return out;
    }

    // Emit OpMakePartitionViewOp.
    uint32_t emit_make_partition_view(uint32_t tensor_view_id,
                                      uint32_t partition_view_tidx) {
        uint32_t out = alloc_id();
        emit_op(OpMakePartitionViewOp);
        // MakePartitionView: 1 fixed result, 1 fixed operand, no variadics.
        // Operator::isVariadic() == false → no numResults varint.
        write_varints({partition_view_tidx,  // result type
                       tensor_view_id});     // operand
        return out;
    }

    // Flag bits for LoadViewTko:
    //   bit 0 = memory_scope, bit 1 = optimization_hints, bit 2 = token.
    static constexpr uint32_t LoadViewFlagOptHints = 0x2;
    static constexpr uint32_t LoadViewFlagToken = 0x4;

    void write_load_view_opt_hints() {
        write_varints({1,
                       module.strings.add(arch),
                       AttrDictionary,
                       1,
                       module.strings.add("allow_tma"),
                       AttrBool});
        body().write_byte(1);
    }

    // Emit OpLoadViewTkoOp on a partition_view at the given 2D tile index.
    // Returns the loaded tile SSA id.
    uint32_t emit_load_view_tko(uint32_t partition_view_id,
                                uint32_t result_tile_tidx,
                                const std::vector<uint32_t> &index_ids) {
        uint32_t result_id = alloc_id();
        uint32_t token_out = alloc_id();
        uint32_t flags = LoadViewFlagOptHints | flag_if_present(current_token, LoadViewFlagToken);
        emit_op(OpLoadViewTkoOp, {2, result_tile_tidx, module.types.add_token(), flags,
                                  static_cast<uint32_t>(MemOrderWeak)});
        write_load_view_opt_hints();
        // inbounds: one bool per index dim
        body().write_varint(index_ids.size());
        for (size_t i = 0; i < index_ids.size(); i++) {
            body().write_byte(0);
        }
        body().write_varint(partition_view_id);
        write_list(index_ids);
        write_if_present(current_token);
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
            uint32_t dim = emit_binop(OpMulIOp, t, emit_iota_1d(extents[i], Int(32)), stride);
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
                emit_op(OpAddIOp, {offsets_tidx, 0, offsets, dim});
                offsets = sum;
            }
        }

        uint32_t elem_idx = module.types.add_scalar(elem);
        uint32_t ptr_idx = module.types.add_pointer(elem_idx);
        uint32_t ptr = buf_elem == elem ? buf_id : emit_ptr_cast(buf_id, ptr_idx);
        ptr = emit_offset_buf(ptr, codegen(mr.base), elem);
        ptr = emit_assume_aligned_ptr(ptr, op->param, mr.base, elem);
        ptr = emit_reshape(ptr, module.types.add_tile(std::vector<int64_t>(d, 1), ptr_idx));
        uint32_t ptrs_tidx = module.types.add_tile(extents, ptr_idx);
        ptr = emit_broadcast_op(ptr, ptrs_tidx);
        uint32_t ptrs = alloc_id();
        emit_op(OpOffsetOp, {ptrs_tidx, ptr, offsets});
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
        emit_op(OpOffsetOp, {scalar_ptr_tile, buf_id, extra_id});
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
        emit_op(OpAssumeOp, {ptr_tile_tidx, AttrDivBy, (uint64_t)align});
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
                                           codegen(offset), elem_op);
            buf = emit_assume_aligned_ptr(buf, ld->param, offset, elem_op);
            uint32_t row_tile = codegen(op->args[load_arg + 1]);
            uint32_t col_tile = codegen(op->args[load_arg + 2]);
            return emit_tma_matrix_load(buf, unbounded, unbounded,
                                        row_stride->value, col_stride->value,
                                        rows, cols, row_tile, col_tile, elem_op);
        };
        uint32_t A_tile = load_operand(0, M, K);
        uint32_t B_tile = load_operand(6, K, N);

        uint32_t result_2d = alloc_id();
        emit_op(OpMmaFOp, {C_mn_tidx,
                           0,  // flags
                           A_tile,
                           B_tile,
                           acc_2d});
        current_id = emit_reshape(result_2d, type_idx(op->type));
    }

    void visit(const Call *op) override {
        static const std::pair<Call::IntrinsicOp, Opcode> int_binops[] = {
            {Call::bitwise_and, OpAndIOp},
            {Call::bitwise_or, OpOrIOp},
            {Call::bitwise_xor, OpXOrIOp},
            {Call::div_round_to_zero, OpDivIOp},
            {Call::mod_round_to_zero, OpRemIOp},
            {Call::shift_left, OpShLIOp},
            {Call::shift_right, OpShRIOp},
        };
        static const std::map<std::string, Opcode> math_unops = {
            {"floor", OpFloorOp},
            {"ceil", OpCeilOp},
            {"sqrt", OpSqrtOp},
            {"sin", OpSinOp},
            {"cos", OpCosOp},
            {"tan", OpTanOp},
            {"sinh", OpSinHOp},
            {"cosh", OpCosHOp},
            {"tanh", OpTanHOp},
            {"exp", OpExpOp},
            {"log", OpLogOp},
            {"rsqrt", OpRsqrtOp},
            {"fast_inverse_sqrt", OpRsqrtOp},
        };
        static const std::map<std::string, Opcode> math_binops = {
            {"atan2", OpAtan2Op},
            {"pow", OpPowOp},
        };

        // Float math functions are named fn_f16, fn_f32 or fn_f64.
        std::string fn;
        if (!op->is_intrinsic()) {
            for (const char *suffix : {"_f16", "_f32", "_f64"}) {
                if (ends_with(op->name, suffix)) {
                    fn = op->name.substr(0, op->name.size() - 4);
                }
            }
        }
        const Halide::Type &t = op->type;
        const Expr &x = op->args.empty() ? Expr() : op->args[0];
        auto math = [&](const std::string &name, const std::vector<Expr> &args) {
            return Call::make(t, name + "_f" + std::to_string(t.bits()), args, Call::PureExtern);
        };
        Expr one = t.is_float() ? make_one(t) : Expr();
        std::optional<Opcode> int_binop;
        for (const auto &[intrin, opcode] : int_binops) {
            if (op->is_intrinsic(intrin)) {
                int_binop = opcode;
            }
        }

        if (int_binop) {
            visit_binop(op->args[0], op->args[1], t, *int_binop, *int_binop);
        } else if (op->is_intrinsic(Call::bitwise_not)) {
            current_id = emit_binop(OpXOrIOp, t, codegen(x), emit_constant_int(t, -1));
        } else if (op->is_intrinsic(Call::abs)) {
            current_id = emit_unary(x.type().is_float() ? OpAbsFOp : OpAbsIOp, t, codegen(x));
        } else if (op->is_intrinsic(Call::if_then_else)) {
            internal_assert(op->args.size() == 3);
            Select::make(op->args[0], op->args[1], op->args[2]).accept(this);
        } else if (op->is_intrinsic(Call::undef)) {
            current_id = emit_constant_int(t, 0);
        } else if (op->is_intrinsic(Call::likely) ||
                   op->is_intrinsic(Call::likely_if_innermost)) {
            x.accept(this);
        } else if (op->name == "tile_ir_mmaf") {
            emit_tile_ir_mmaf(op);
        } else if (math_unops.count(fn)) {
            current_id = emit_unary(math_unops.at(fn), t, codegen(x));
        } else if (math_binops.count(fn)) {
            visit_binop(op->args[0], op->args[1], t, math_binops.at(fn), math_binops.at(fn));
        } else if (fn == "trunc") {
            cast(t, cast(Int(t.bits() <= 32 ? 32 : 64, t.lanes()), x)).accept(this);
        } else if (fn == "fast_inverse") {
            (one / x).accept(this);
        } else if (fn == "atan") {
            math("atan2", {x, one}).accept(this);
        } else if (fn == "asin") {
            math("atan2", {x, math("sqrt", {one - x * x})}).accept(this);
        } else if (fn == "acos") {
            math("atan2", {math("sqrt", {one - x * x}), x}).accept(this);
        } else if (fn == "asinh") {
            Expr ax = abs(x);
            Expr r = math("log", {ax + math("sqrt", {ax * ax + one})});
            select(x < make_zero(t), -r, r).accept(this);
        } else if (fn == "acosh") {
            math("log", {x + math("sqrt", {x * x - one})}).accept(this);
        } else if (fn == "atanh") {
            (make_const(t, 0.5) * math("log", {(one + x) / (one - x)})).accept(this);
        } else if (fn == "is_inf" || fn == "is_finite") {
            Expr inf = x.type().max();
            Expr a = abs(x);
            cast(t, fn == "is_inf" ? (a == inf) : (a < inf)).accept(this);
        } else if (fn == "is_nan") {
            uint32_t val = codegen(x);
            uint32_t id = emit_cmp(CmpNotEqual, x.type(), val, val, CmpUnordered);
            current_id = id;
            if (t != Bool(t.lanes())) {
                current_id = alloc_id();
                emit_op(OpExtIOp, {type_idx(t), SignednessUnsigned, id});
            }
        } else if (op->is_intrinsic(Call::round)) {
            // Round half to even.
            Expr r = floor(x + make_const(t, 0.5));
            Expr r_is_odd = (cast(Int(t.bits() <= 32 ? 32 : 64, t.lanes()), r) & 1) == 1;
            Expr adjusted = select(r - x == make_const(t, 0.5) && r_is_odd, r - one, r);
            select(floor(x) == x, x, adjusted).accept(this);
        } else if (op->is_intrinsic(Call::strict_fma)) {
            uint32_t a = codegen(op->args[0]);
            uint32_t b = codegen(op->args[1]);
            uint32_t c = codegen(op->args[2]);
            current_id = alloc_id();
            emit_op(OpFmaOp, {type_idx(t),
                              0,  // flags
                              RoundNearestEven,
                              a,
                              b,
                              c});
        } else if (op->is_strict_float_intrinsic()) {
            unstrictify_float(op).accept(this);
        } else if (op->is_intrinsic(Call::mux)) {
            lower_mux(op).accept(this);
        } else if (op->is_intrinsic(Call::absd)) {
            const Expr &b = op->args[1];
            cast(t, select(x < b, b - x, x - b)).accept(this);
        } else if (op->is_intrinsic()) {
            Expr lowered = lower_intrinsic(op);
            internal_assert(lowered.defined())
                << "Unsupported intrinsic in Tile IR codegen: " << op->name << "\n";
            lowered.accept(this);
        } else {
            internal_error << "Unsupported call in Tile IR codegen: " << op->name << "\n";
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

    // Match `buf[idx] = buf[idx] OP rhs` for an OP with an atomic RMW mode,
    // where rhs doesn't reference buf.
    static bool match_atomic_rmw(const Store *store, AtomicRMWMode &mode, Expr &rhs) {
        const Expr &v = store->value;
        const Halide::Type &t = v.type();
        Expr a, b;
        if (const Add *op = v.as<Add>()) {
            a = op->a, b = op->b, mode = t.is_float() ? RMWAddF : RMWAdd;
        } else if (const Min *op = v.as<Min>()) {
            a = op->a, b = op->b, mode = t.is_uint() ? RMWUMin : RMWMin;
        } else if (const Max *op = v.as<Max>()) {
            a = op->a, b = op->b, mode = t.is_uint() ? RMWUMax : RMWMax;
        } else if (const Call *op = Call::as_intrinsic(v, {Call::bitwise_and, Call::bitwise_or, Call::bitwise_xor})) {
            a = op->args[0], b = op->args[1];
            mode = op->is_intrinsic(Call::bitwise_and) ? RMWAnd :
                   op->is_intrinsic(Call::bitwise_or)  ? RMWOr :
                                                         RMWXor;
        } else {
            return false;
        }
        auto is_self_load = [&](const Expr &e) {
            const Load *l = e.as<Load>();
            return l && l->name == store->name && equal(l->index, store->index);
        };
        if (!is_self_load(a)) {
            std::swap(a, b);
        }
        if (!is_self_load(a) || expr_uses_var(b, store->name)) {
            return false;
        }
        rhs = b;
        return true;
    }

    // AtomicRMWTkoOp: resultType | tokenType | flags | ordering | scope |
    // mode | ptr | arg | [mask] | [token]
    void emit_atomic_rmw(AtomicRMWMode mode, const Halide::Type &t, uint32_t ptr_id, uint32_t arg_id) {
        constexpr uint32_t RMWFlagToken = 0x2;
        current_id = alloc_id();
        uint32_t token_out = alloc_id();
        emit_op(OpAtomicRMWTkoOp, {type_idx(t),
                                   module.types.add_token(),
                                   current_token != UINT32_MAX ? RMWFlagToken : 0,
                                   MemOrderRelaxed,
                                   1,  // MemoryScope::DEVICE
                                   mode,
                                   ptr_id,
                                   arg_id});
        if (current_token != UINT32_MAX) {
            body().write_varint(current_token);
        }
        current_token = token_out;
    }

    // `*ptr = F(*ptr)` atomically, where `new_value` computes F of the
    // variable `prev`. This is a loop that computes F of the previously seen
    // value and compare-and-swaps it in, until the swap succeeds.
    void emit_atomic_cas_loop(uint32_t ptr_id, const std::string &prev, const Expr &new_value) {
        const Halide::Type &t = new_value.type();
        uint32_t outer_token = current_token;
        current_token = UINT32_MAX;
        emit_load(t, ptr_id);
        uint32_t initial = current_id;
        current_token = outer_token;

        BlockScope scope = begin_block_scope();
        uint32_t prev_id = alloc_id();
        uint32_t new_id;
        {
            ScopedBinding<uint32_t> binding(symbol_table, prev, prev_id);
            new_id = codegen(new_value);
        }

        // AtomicCASTkoOp: resultType | tokenType | flags | ordering | scope |
        // ptr | cmp | val
        uint32_t actual_id = alloc_id();
        alloc_id();  // token
        emit_op(OpAtomicCASTkoOp, {type_idx(t),
                                   module.types.add_token(),
                                   0,  // flags: no mask, no token
                                   MemOrderRelaxed,
                                   1,  // MemoryScope::DEVICE
                                   ptr_id,
                                   prev_id,
                                   new_id});

        // The swap compares bits, so compare floats as ints.
        uint32_t lhs = actual_id, rhs = prev_id;
        Halide::Type cmp_t = t;
        if (t.is_float()) {
            cmp_t = Int(t.bits(), t.lanes());
            lhs = emit_unary(OpBitcastOp, cmp_t, lhs);
            rhs = emit_unary(OpBitcastOp, cmp_t, rhs);
        }
        uint32_t same_id = emit_cmp(CmpEqual, cmp_t, lhs, rhs);

        BlockScope then_scope = begin_block_scope();
        emit_op(OpBreakOp, {0,  // numResults
                            1,  // numOperands
                            actual_id});
        CapturedBlock then_block = end_block_scope(then_scope);

        emit_op(OpIfOp, {0,  // numResults
                         same_id,
                         2});  // numRegions
        write_region(then_block);
        body().write_varint(0);  // empty else region

        emit_op(OpContinueOp, {0,  // numResults
                               1,  // numOperands
                               actual_id});
        CapturedBlock loop_block = end_block_scope(scope);

        emit_op(OpLoopOp, {1,  // numResults
                           type_idx(t),
                           1,  // numOperands
                           initial,
                           1});  // numRegions
        write_region(loop_block, {type_idx(t)});
        current_id = alloc_id();
    }

    // An atomic body is a single unpredicated Store, possibly under lets.
    // Other shapes are emitted non-atomically.
    void visit(const Atomic *op) override {
        std::vector<std::pair<std::string, Expr>> lets;
        std::vector<Stmt> stack = {op->body};
        const Store *store = nullptr;
        bool ok = true;
        while (ok && !stack.empty()) {
            Stmt s = stack.back();
            stack.pop_back();
            if (const LetStmt *ls = s.as<LetStmt>()) {
                lets.emplace_back(ls->name, ls->value);
                stack.push_back(ls->body);
            } else if (const Block *b = s.as<Block>()) {
                stack.push_back(b->rest);
                stack.push_back(b->first);
            } else if (const Store *st = s.as<Store>()) {
                ok = !store;
                store = st;
            } else {
                ok = s.as<Evaluate>() != nullptr;
            }
        }
        if (!ok || !store || !is_const_one(store->predicate)) {
            op->body.accept(this);
            return;
        }

        std::vector<ScopedBinding<uint32_t>> let_bindings;
        let_bindings.reserve(lets.size());
        for (const auto &[name, value] : lets) {
            let_bindings.emplace_back(symbol_table, name, codegen(value));
        }

        const Halide::Type &t = store->value.type();
        uint32_t ptr_id = emit_offset_ptr(symbol_table.get(store->name), codegen(store->index),
                                          t, lookup_buffer_elem_type(store->name, t));
        AtomicRMWMode mode;
        Expr rhs;
        if (match_atomic_rmw(store, mode, rhs)) {
            emit_atomic_rmw(mode, t, ptr_id, codegen(rhs));
        } else {
            const std::string prev = unique_name('t');
            Expr self_load = Load::make(t, store->name, store->index, Buffer<>(), Parameter(),
                                        const_true(t.lanes()), ModulusRemainder(), false);
            emit_atomic_cas_loop(ptr_id, prev, substitute(self_load, Variable::make(t, prev), store->value));
        }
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
                emitter.buffer_elem_types.push(arg.name, arg.type);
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
