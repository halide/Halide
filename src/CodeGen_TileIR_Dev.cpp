// The CUDA Tile IR backend. Tile IR is a block-level SSA IR: a kernel is a
// single logical thread per GPU block whose values are whole tiles
// (power-of-two-shaped multi-dimensional arrays), and tileiras decides how
// to spread them over the block's threads. There is no shared memory and no
// thread index.
//
// The backend therefore maps a Halide GPU block to a Tile IR block, and a
// Halide vector to a rank-1 tile. Enable it with the cuda_tile_ir target
// feature, which requires cuda too, e.g. host-cuda-cuda_capability_120-
// cuda_tile_ir. Lowering gets the IR into that shape before this file sees
// it:
//
//   select_gpu_api                Routes CUDA loops to DeviceAPI::CUDATileIR
//                                 when the target has cuda_tile_ir.
//   remap_cuda_tile_ir_loops      Turns GPU thread loops into vectorized
//                                 loops padded to a power of two, and GPU
//                                 shared allocations, and register ones
//                                 that aren't per-thread registers, into
//                                 ordinary ones (RemapCUDATileIRLoops.cpp).
//   vectorize_loops               Produces the vectors that become tiles.
//   fuse_gpu_thread_loops         Places allocations as if inside a thread
//                                 loop: on the stack if constant-sized,
//                                 otherwise on the heap, which is allocated
//                                 by the host and passed in as a kernel
//                                 argument.
//   promote_gpu_registers         Checks that the accesses to each register
//                                 allocation are to fixed, disjoint
//                                 subtiles, and gives each a dense index.
//   lower_cuda_tile_mma           LowerMma below. Must run before
//                                 flatten_nested_ramps, which FlattenRamps
//                                 skips inside Tile IR loops anyway.
//   inject_gpu_offload            Hands each kernel to CodeGen_TileIR_Dev
//                                 and launches it with one thread per block
//                                 dimension, since tileiras picks the real
//                                 thread count (OffloadGPULoops.cpp).
//
// This file contains, in order:
//
// - LowerEuclideanDivMod: rewrites signed Div and Mod, which are Euclidean
//   in Halide, into the round-to-zero ops Tile IR has. Runs on each kernel
//   body in add_kernel.
//
// - LowerMma: a lowering pass that recognizes a vectorized floating-point
//   matrix multiply (a Store of VectorReduce(Add, A * B) + acc inside a
//   serial loop over k tiles, with A and B loads of multiramps) and
//   replaces it with a "tile_ir_mmaf" call that names the operand
//   buffers, tile coordinates, and strides. The product being reduced has
//   M * N * K lanes, which is why Type has 32-bit lane counts.
//
// - is_tile_store: decides whether a vector Store's index is a multiramp
//   that can be written as one multi-dimensional tile store. Other vector
//   stores (and loads) are a single scatter (gather) through a rank-1 tile
//   of pointers, masked by the predicate and any padding lanes.
//
// - TileIR_Emitter: an IRVisitor that walks a kernel body and writes Tile IR
//   ops into a TileIR::Function, using the encoder in TileIR.h. Each Expr
//   visitor leaves the SSA id of its result in current_id; codegen(e) wraps
//   that. Ids are implicit in the bytecode, so they're allocated in the
//   order the decoder numbers values. emit_result_op allocates the id of a
//   single-result op; ops with a token result, and region block arguments,
//   call alloc_id directly. Notable pieces:
//   - Every store and atomic consumes the current memory token and
//     produces the next one (current_token), so writes stay in program
//     order. Loads of buffers the kernel writes order after current_token,
//     and the next write orders after all of them (write_token). Loads of
//     other buffers need no ordering. The token is also carried through For
//     and If regions.
//   - Stack allocations whose accesses are dense, identical or disjoint,
//     and don't move inside the allocation become register tiles
//     (RegisterTileAnalyzer): one plain SSA value per distinct access,
//     carried through For and If regions as loop-carried and yielded
//     values. Other stack allocations use AllocaOp. Register allocations
//     always qualify, because promote_gpu_registers has already given
//     their accesses dense constant indices. Heap allocations are
//     kernel arguments, so they emit nothing.
//   - Serial loops become ForOp, IfThenElse becomes IfOp, and GPU block
//     loops read GetTileBlockIdOp. Regions are emitted into a temporary
//     encoder (begin_block_scope/end_block_scope) and written after the
//     owning op's operands.
//   - Nested vectors become 2-D tiles, VectorReduce becomes ReduceOp, and
//     tile_ir_mmaf becomes tensor-view (TMA) loads of the operands plus an
//     MmaFOp.
//   - In an Atomic node, a Store whose value loads from the stored buffer
//     becomes AtomicRMWTkoOp where there's a matching RMW mode, and
//     otherwise, for each lane, a LoopOp that retries AtomicCASTkoOp until
//     it succeeds, leaving via an IfOp containing a BreakOp. In the loop,
//     loads of the element being updated read the compared value, and other
//     loads of the buffer are relaxed. Other Stores in an Atomic node are
//     relaxed.
//   - Pointers get `assume div_by` ops from the buffers' base alignment: the
//     device_alignment of pipeline parameters, and the alignment
//     halide_device_malloc guarantees for everything else. This lets
//     tileiras vectorize memory accesses and use TMA.
//
// - CodeGen_TileIR_Dev: the CodeGen_GPU_Dev that inject_gpu_offload calls.
//   add_kernel sets up the kernel's arguments and optimization hints and
//   runs TileIR_Emitter on the body. The occupancy hint comes from
//   gpu_min_resident_blocks, defaulting to 4. (The PTX backend uses that
//   directive for nvvm.minctasm, and sets nothing by default.)
//   compile_to_src encodes all the kernels into one bytecode module (see
//   TileIR.h for the version), which the CUDA runtime passes to
//   cuModuleLoadData in place of PTX, and the driver compiles it.

#include "CodeGen_TileIR_Dev.h"

#include "CSE.h"
#include "CanonicalizeGPUVars.h"
#include "CodeGen_GPU_Dev.h"
#include "CodeGen_Internal.h"
#include "Debug.h"
#include "Deinterleave.h"
#include "DeviceArgument.h"
#include "ExprUsesVar.h"
#include "FindIntrinsics.h"
#include "FlattenNestedRamps.h"
#include "IREquality.h"
#include "IRMutator.h"
#include "IROperator.h"
#include "IRVisitor.h"
#include "ModulusRemainder.h"
#include "MultiRamp.h"
#include "Scope.h"
#include "Simplify.h"
#include "StrictifyFloat.h"
#include "Substitute.h"
#include "TileIR.h"

#include <array>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>

namespace Halide {
namespace Internal {

namespace {

using namespace TileIR;

// Halide's signed Div and Mod are Euclidean, but Tile IR's DivIOp and RemIOp
// round toward zero. Rewrite them as shifts and masks for power-of-two
// divisors, and otherwise as div_round_to_zero and mod_round_to_zero plus a
// sign correction.
class LowerEuclideanDivMod : public IRMutator {
    using IRMutator::visit;

    Expr visit(const Div *op) override {
        if (!op->type.is_int()) {
            return IRMutator::visit(op);
        } else if (auto bits = is_const_power_of_two_integer(op->b)) {
            return mutate(op->a) >> make_const(op->type, *bits);
        }
        return mutate(lower_euclidean_div(op->a, op->b));
    }

    Expr visit(const Mod *op) override {
        if (!op->type.is_int()) {
            return IRMutator::visit(op);
        } else if (auto bits = is_const_power_of_two_integer(op->b)) {
            return mutate(op->a) & make_const(op->type, ((int64_t)1 << *bits) - 1);
        }
        return mutate(lower_euclidean_mod(op->a, op->b));
    }
};

// Pattern-match a Halide VectorReduce(Add, Mul(A, B), M*N) + Load(acc)
// inside a Store and rewrite it to a Call to "tile_ir_mmaf" carrying
// the 2D-tile flat loads as first-class 1D Halide vectors. The Tile IR
// backend lowers that call to cuda_tile.mmaf via reshape ops.
class LowerMma : public IRMutator {
    using IRMutator::visit;

    // The innermost enclosing Serial or Unrolled loop.
    std::string loop_var;

    Stmt visit(const For *op) override {
        const bool serial = op->for_type == ForType::Serial || op->for_type == ForType::Unrolled;
        ScopedValue<std::string> s(loop_var, serial ? op->name : loop_var);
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
        Expr a1, b1, a2, b2;
        auto decomp_both = [&](const auto *op) {
            return linear_decomp(op->a, var, a1, b1) && linear_decomp(op->b, var, a2, b2);
        };
        if (!expr_uses_var(e, var)) {
            a = make_zero(e.type());
            b = e;
            return true;
        } else if (e.as<Variable>()) {
            a = make_one(e.type());
            b = make_zero(e.type());
            return true;
        } else if (const Add *op = e.as<Add>(); op && decomp_both(op)) {
            a = a1 + a2;
            b = b1 + b2;
        } else if (const Sub *op = e.as<Sub>(); op && decomp_both(op)) {
            a = a1 - a2;
            b = b1 - b2;
        } else if (const Mul *op = e.as<Mul>(); op && decomp_both(op) &&
                                                (is_const_zero(a1) || is_const_zero(a2))) {
            a = a1 * b2 + b1 * a2;
            b = b1 * b2;
        } else {
            return false;
        }
        a = simplify(a);
        b = simplify(b);
        return true;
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

    // Decompose an operand's base address as k_tile * K * k_stride + tile *
    // extent * stride + offset, where k_tile = c1 * loop_var + c2 for integer
    // constants c1 > 0 and c2. c1 > 1 comes from unrolling the loop over k
    // tiles.
    static bool operand_tile_coords(const Expr &base, const std::string &loop_var,
                                    int K, const Expr &k_stride, int extent, const Expr &stride,
                                    Expr &k_tile, Expr &tile, Expr &offset) {
        const int64_t k_step = K * *as_const_int(k_stride);
        Expr coeff, rest;
        if (k_step <= 0 || !linear_decomp(base, loop_var, coeff, rest)) {
            return false;
        }
        auto c1 = as_const_int(coeff);
        if (!c1 || *c1 <= 0 || *c1 % k_step) {
            return false;
        }
        int64_t c;
        split_off_const(rest, rest, c);
        const int64_t c2 = c / k_step;
        if (c != c2 * k_step) {
            rest = simplify(rest + IntImm::make(Int(32), c - c2 * k_step));
        }
        k_tile = simplify(IntImm::make(Int(32), *c1 / k_step) * Variable::make(Int(32), loop_var) +
                          IntImm::make(Int(32), c2));
        return tile_coord(rest, extent, stride, tile, offset);
    }

    Expr match_mma(const Store *store) {
        auto fail = [&](const char *why) {
            debug(3) << "LowerMma: not matching " << store->name << ": " << why << "\n";
            return Expr();
        };
        if (loop_var.empty()) {
            return fail("not in a serial loop");
        }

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
        if (!mul->type.is_float()) {
            return fail("not a floating-point product");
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
        if (!is_const(A_is) || !is_const(A_os) || !is_const(B_is) || !is_const(B_os)) {
            return fail("non-constant operand strides");
        }

        Expr A_i_tile, A_k_tile, A_extra, B_k_tile, B_n_tile, B_extra;
        if (!operand_tile_coords(mr[a_idx].base, loop_var, K, A_is, M, A_os, A_k_tile, A_i_tile, A_extra) ||
            !operand_tile_coords(mr[b_idx].base, loop_var, K, B_is, N, B_os, B_k_tile, B_n_tile, B_extra)) {
            return fail("can't find the operands' tile coordinates");
        }

        // For each of A and B: a Load naming the buffer, the row and column
        // tile coordinates, the row and column strides, and the element
        // offset of the tile grid. Then the accumulator, M, K, and N.
        auto buffer_ref = [](const Load *l) {
            return Load::make(l->type.element_of(), l->name, 0, l->image, l->param,
                              const_true(), ModulusRemainder(), false);
        };
        return Call::make(vr->type, "tile_ir_mmaf",
                          {buffer_ref(A_ld), A_i_tile, A_k_tile, A_os, A_is, A_extra,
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
        if (!s || s->value <= 0 || !is_power_of_two(e)) {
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

    // A pointer to elements of type t, and a rank-0 tile of one.
    uint32_t ptr_type_idx(const Halide::Type &t) {
        return module.types.add_pointer(module.types.add_scalar(t.element_of()));
    }
    uint32_t ptr_tile_type_idx(const Halide::Type &t) {
        return module.types.add_tile({}, ptr_type_idx(t));
    }

    uint32_t current_id = 0;
    Scope<uint32_t> symbol_table;
    // The sm_XX that optimization hints are keyed on. tileiras ignores hints
    // keyed on any other architecture than the one it compiles for.
    const std::string arch;
    Scope<Halide::Type> buffer_elem_types;
    // The alignment in bytes of the start of each buffer. Buffers not listed
    // are only assumed aligned to their element size.
    std::map<std::string, int64_t> base_alignment;

    // ---- Register tiles ------------------------------------------------
    // Allocations whose every Load/Store is a dense access to one of a set of
    // disjoint subtiles get promoted to live entirely as SSA tile values, one
    // per subtile. No global allocation, no Load/Store traffic — the value of
    // a subtile is just whatever its current id says, threaded through
    // enclosing serial For loops as iter_args.
    struct RegTile {
        Halide::Type halide_type;           // Halide vector type of a subtile
        std::vector<Expr> indices;          // Canonical index of each subtile
        std::vector<uint32_t> current_ids;  // SSA id of each subtile's current value
    };
    Scope<RegTile> reg_tiles;

    // Inside an Atomic node.
    bool emit_atomic_stores = false;

    // The compare-and-swap loop being emitted, which atomically stores to
    // buffer[index], where prev is the value last seen there.
    struct ActiveCAS {
        std::string buffer;
        Expr index, prev;
    };
    std::optional<ActiveCAS> active_cas;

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
        std::optional<Expr> prev_value;
        LetTracker(std::map<std::string, Expr> &lets, const std::string &n, const Expr &v)
            : lets(lets), name(n) {
            auto it = lets.find(n);
            if (it != lets.end()) {
                prev_value = it->second;
            }
            lets[n] = v;
        }
        ~LetTracker() {
            if (prev_value) {
                lets[name] = *prev_value;
            } else {
                lets.erase(name);
            }
        }
    };

    // Walks the body of an Allocate and decides whether the named buffer's
    // accesses all (a) have the same type, (b) are dense, (c) have a base
    // that doesn't vary inside the Allocate, and (d) are either identical or
    // disjoint. If so, `indices` holds the canonical index of each distinct
    // access, which later Loads/Stores are matched against.
    class RegisterTileAnalyzer : public IRVisitor {
    public:
        std::string buf_name;
        bool ok = true;
        std::vector<Expr> indices;
        Halide::Type halide_type;
        std::map<std::string, Expr> active_lets;
        // Names of loop variables introduced inside the body. If a Store
        // index depends on one of these, the access isn't loop-invariant
        // and we can't canonicalize.
        std::vector<std::string> inner_loop_vars;

        using IRVisitor::visit;
        template<typename LetOrLetStmt>
        void visit_let(const LetOrLetStmt *op) {
            op->value.accept(this);
            LetTracker lt(active_lets, op->name, op->value);
            op->body.accept(this);
        }
        void visit(const LetStmt *op) override {
            visit_let(op);
        }
        void visit(const Let *op) override {
            visit_let(op);
        }
        void visit(const For *op) override {
            inner_loop_vars.push_back(op->name);
            IRVisitor::visit(op);
            inner_loop_vars.pop_back();
        }
        static Expr base_of(const Expr &index) {
            const Ramp *r = index.as<Ramp>();
            return r ? r->base : index;
        }
        bool is_promotable(const Expr &idx, const Halide::Type &val_type) {
            if (!indices.empty() && val_type != halide_type) {
                return false;
            }
            Expr canon = canonicalize_index(active_lets, idx);
            const Ramp *r = canon.as<Ramp>();
            if (val_type.is_vector() && !(r && is_const_one(r->stride))) {
                return false;
            }
            Expr base = base_of(canon);
            for (const std::string &v : inner_loop_vars) {
                if (expr_uses_var(base, v)) {
                    return false;
                }
            }
            const int lanes = val_type.lanes();
            for (const Expr &other : indices) {
                if (equal(other, canon)) {
                    return true;
                }
                Expr other_base = base_of(other);
                if (!can_prove(base + lanes <= other_base || other_base + lanes <= base)) {
                    return false;
                }
            }
            indices.push_back(canon);
            halide_type = val_type;
            return true;
        }
        void check(const std::string &name, const Expr &idx, const Halide::Type &val_type) {
            if (ok && name == buf_name) {
                ok = is_promotable(idx, val_type);
            }
        }
        void visit(const Load *op) override {
            check(op->name, op->index, op->type);
            IRVisitor::visit(op);
        }
        void visit(const Store *op) override {
            check(op->name, op->index, op->value.type());
            IRVisitor::visit(op);
        }
        // We don't try to handle nested Allocates of the same name.
        void visit(const Allocate *op) override {
            if (op->name == buf_name) {
                ok = false;
                return;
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

    // Write an opcode and the op's leading varint fields. Ops are encoded as
    // cuda-tile-tblgen lays them out:
    //   opcode
    //   [numResults, if the op has any variadic operands or results]
    //   resultTypeIndices
    //   [flags, if the op has any optional attributes or operands]
    //   attributes, in ODS declaration order: enums inline, others
    //     self-contained
    //   operands, with a size prefix if variadic or optional
    //   [regions]
    void emit_op(Opcode opcode, std::initializer_list<uint64_t> fields = {}) {
        body().write_varint(static_cast<uint64_t>(opcode));
        write_varints(fields);
        op_count++;
    }

    // Emit an op with a single result and return the result's id.
    uint32_t emit_result_op(Opcode opcode, std::initializer_list<uint64_t> fields = {}) {
        emit_op(opcode, fields);
        return alloc_id();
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

    // The outer encoder, op count, SSA ids, and token, saved while emitting a
    // region's block.
    struct BlockScope {
        Encoder saved_body;
        uint32_t saved_op_count;
        uint32_t saved_next_ssa_id;
        uint32_t saved_current_token;
        std::vector<uint32_t> saved_pending_load_tokens;
    };

    BlockScope begin_block_scope() {
        BlockScope scope;
        scope.saved_op_count = op_count;
        scope.saved_next_ssa_id = function.next_ssa_id;
        scope.saved_current_token = current_token;
        std::swap(scope.saved_pending_load_tokens, pending_load_tokens);
        op_count = 0;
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
        pending_load_tokens = std::move(scope.saved_pending_load_tokens);
        return block;
    }

    // Write a region holding one block:
    // numBlocks | numArgs | argTypes | numOps | ops
    void write_region(const CapturedBlock &block, const std::vector<uint32_t> &arg_types = {}) {
        body().write_varint(1);
        write_list(arg_types);
        body().write_varint(block.op_count);
        body().write_bytes(block.bytes);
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

    static uint32_t signedness(const Halide::Type &t) {
        return t.is_uint() ? SignednessUnsigned : SignednessSigned;
    }

    // Binary ops: resultType | attrs | lhs | rhs, where the attrs depend on
    // the op.
    uint32_t emit_binop(Opcode op, const Halide::Type &t, uint32_t lhs, uint32_t rhs) {
        uint32_t id = emit_result_op(op, {type_idx(t)});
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
        uint32_t id = emit_result_op(op, {type_idx(t)});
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
        return emit_result_op(OpExtractOp, {1,  // numResults
                                            type_idx_1d(elem_t, lanes),
                                            2,  // numOperands
                                            src_id,
                                            idx});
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
                next.push_back(emit_result_op(OpCatOp, {type_idx(elem_t.with_lanes(lanes)),
                                                        0,  // dim
                                                        pieces[i],
                                                        pieces[i + 1]}));
            }
            pieces.swap(next);
        }
        return pieces[0];
    }

    // The bits of a scalar constant, masked to its width.
    static uint64_t constant_bits(const Expr &value) {
        const Halide::Type &t = value.type();
        if (const FloatImm *f = value.as<FloatImm>()) {
            if (t.is_bfloat()) {
                return bfloat16_t(f->value).to_bits();
            } else if (t.bits() == 16) {
                return float16_t(f->value).to_bits();
            } else if (t.bits() == 32) {
                return reinterpret_bits<uint32_t>((float)f->value);
            }
            return reinterpret_bits<uint64_t>(f->value);
        }
        uint64_t bits = as_const_int(value) ? (uint64_t)*as_const_int(value) : *as_const_uint(value);
        return t.bits() < 64 ? bits & (((uint64_t)1 << t.bits()) - 1) : bits;
    }

    // A ConstantOp splatting a scalar constant across type t. Its value is
    // an index into the constant pool of the little-endian element bytes.
    uint32_t emit_constant(const Halide::Type &t, const Expr &value) {
        uint64_t bits = constant_bits(value);
        std::vector<uint8_t> raw(t.bytes());
        if (t.is_bool()) {
            // i1 payloads are bit-packed; one all-ones byte is a valid
            // splat for any lane count.
            raw[0] = bits ? 0xFF : 0;
        } else {
            for (size_t i = 0; i < raw.size(); i++) {
                raw[i] = (uint8_t)(bits >> (i * 8));
            }
        }
        return emit_result_op(OpConstantOp, {type_idx(t), module.constants.add(raw)});
    }

    uint32_t emit_constant_int(const Halide::Type &t, int64_t value) {
        return emit_constant(t, make_const(t.element_of(), value));
    }

    using IRVisitor::visit;

    void visit(const IntImm *op) override {
        current_id = emit_constant(op->type, op);
    }

    void visit(const UIntImm *op) override {
        current_id = emit_constant(op->type, op);
    }

    void visit(const FloatImm *op) override {
        current_id = emit_constant(op->type, op);
    }

    void visit(const StringImm *op) override {
        internal_error << "StringImm not supported in Tile IR codegen\n";
    }

    void visit(const Variable *op) override {
        current_id = symbol_table.get(op->name);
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
        current_id = emit_unary(OpBitcastOp, op->type, codegen(op->value));
    }

    uint32_t emit_fma(const Halide::Type &t, uint32_t a, uint32_t b, uint32_t c) {
        return emit_result_op(OpFmaOp, {type_idx(t),
                                        0,  // flags
                                        RoundNearestEven,
                                        a,
                                        b,
                                        c});
    }

    void visit(const Add *op) override {
        // Like the LLVM backends, contract a float multiply-add into an fma.
        // Strict float multiplies are still strict_mul calls here, so they
        // aren't contracted.
        if (op->type.is_float()) {
            const Mul *mul = op->a.as<Mul>();
            Expr c = op->b;
            if (!mul) {
                mul = op->b.as<Mul>();
                c = op->a;
            }
            if (mul) {
                uint32_t a = codegen(mul->a);
                uint32_t b = codegen(mul->b);
                current_id = emit_fma(op->type, a, b, codegen(c));
                return;
            }
        }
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
    // Float comparisons with a NaN are false, except for not-equal.
    uint32_t emit_cmp(ComparisonPredicate pred, const Halide::Type &operand_t, uint32_t a, uint32_t b) {
        const bool f = operand_t.is_float();
        const uint32_t ordering = pred == CmpNotEqual ? CmpUnordered : CmpOrdered;
        return emit_result_op(f ? OpCmpFOp : OpCmpIOp, {type_idx(Bool(operand_t.lanes())), pred,
                                                        f ? ordering : signedness(operand_t), a, b});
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
        uint32_t a = codegen(op->a);
        current_id = emit_binop(OpXOrIOp, op->type, a, emit_constant_int(op->type, 1));
    }

    void visit(const Select *op) override {
        uint32_t cond = codegen(op->condition);
        uint32_t tv = codegen(op->true_value);
        uint32_t fv = codegen(op->false_value);
        // SelectOp: resultType | cond | true | false (no attrs)
        current_id = emit_result_op(OpSelectOp, {type_idx(op->type), cond, tv, fv});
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
        uint32_t base = emit_nested_broadcast(codegen(op->base), op->base.type(), n);
        uint32_t stride = emit_nested_broadcast(codegen(op->stride), op->stride.type(), n);

        uint32_t elem_idx = module.types.add_scalar(t.element_of());
        uint32_t iota = emit_iota_1d(n, t);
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
        uint32_t iota = emit_iota_1d(t.lanes(), t);
        uint32_t scaled = emit_binop(t.is_float() ? OpMulFOp : OpMulIOp, t, iota, stride);
        current_id = emit_binop(t.is_float() ? OpAddFOp : OpAddIOp, t, scaled, base);
    }

    void visit(const Broadcast *op) override {
        if (op->value.type().is_vector()) {
            if (is_tile_shape(op->lanes, op->value.type().lanes())) {
                current_id = emit_nested_broadcast(codegen(op->value), op->value.type(), op->lanes);
            } else {
                flatten_nested_ramps(Expr(op)).accept(this);
            }
            return;
        }
        current_id = codegen(op->value);
        if (op->type.lanes() > 1) {
            current_id = emit_broadcast(op->type, current_id);
        }
        // lanes==1 broadcast is a no-op (already a scalar tile)
    }

    // The token of the last write, which orders later memory ops after it
    // so the Tile IR compiler can't reorder loads across stores (which
    // breaks serial scans). UINT32_MAX means no token yet (first memory op
    // in scope).
    uint32_t current_token = UINT32_MAX;

    // The tokens of loads since the last write. Loads needn't be ordered
    // among themselves, but the next write must follow all of them.
    std::vector<uint32_t> pending_load_tokens;

    void ensure_current_token() {
        if (current_token == UINT32_MAX) {
            current_token = emit_result_op(OpMakeTokenOp, {module.types.add_token()});
        }
    }

    // A token that follows all reads since the last write.
    uint32_t read_token() {
        if (pending_load_tokens.empty()) {
            ensure_current_token();
            return current_token;
        }
        if (pending_load_tokens.size() > 1) {
            uint32_t joined = emit_result_op(OpJoinTokensOp, {1,  // numResults
                                                              module.types.add_token(),
                                                              pending_load_tokens.size()});
            for (uint32_t t : pending_load_tokens) {
                body().write_varint(t);
            }
            pending_load_tokens = {joined};
        }
        return pending_load_tokens[0];
    }

    // The token a write consumes, which follows all prior memory ops.
    uint32_t write_token() {
        if (!pending_load_tokens.empty()) {
            current_token = read_token();
            pending_load_tokens.clear();
        }
        return current_token;
    }

    // The buffers the kernel stores to.
    std::set<std::string> written_buffers;

    // The token a load of a buffer consumes, or UINT32_MAX if the load
    // needs no ordering.
    uint32_t load_token(const std::string &buffer, bool atomic) {
        if (atomic) {
            return write_token();
        } else if (written_buffers.count(buffer)) {
            return current_token;
        } else {
            return UINT32_MAX;
        }
    }

    // Record the token result of a load.
    void record_load_token(const std::string &buffer, uint32_t token_out, bool atomic) {
        if (atomic) {
            current_token = token_out;
        } else if (written_buffers.count(buffer)) {
            pending_load_tokens.push_back(token_out);
        }
    }

    // LoadPtrTkoOp flags (verified via bit experimentation):
    //   bit 0 = memory_scope, bit 1 = optimization_hints,
    //   bit 2 = mask, bit 3 = paddingValue, bit 4 = token.
    static constexpr uint32_t MemFlagScope = 0x1;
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

    // Memory ordering operands for a load or store: relaxed at device scope
    // if atomic, otherwise weak with no scope.
    void write_ordering(bool atomic) {
        if (atomic) {
            write_varints({MemOrderRelaxed, MemScopeDevice});
        } else {
            body().write_varint(MemOrderWeak);
        }
    }

    // mask_id: UINT32_MAX = no mask; otherwise a tile<Nxi1> SSA id
    //   matching the result/value lane count.
    void emit_load(const std::string &buffer, const Halide::Type &result_type, uint32_t ptr_id,
                   uint32_t mask_id = UINT32_MAX, bool atomic = false) {
        const uint32_t token_in = load_token(buffer, atomic);
        uint32_t result_id = alloc_id();
        uint32_t token_out = alloc_id();  // token result

        uint32_t flags = (atomic ? MemFlagScope : 0) |
                         flag_if_present(mask_id, LoadFlagMask) |
                         flag_if_present(token_in, LoadFlagToken);
        emit_op(OpLoadPtrTkoOp, {type_idx(result_type), module.types.add_token(), flags});
        write_ordering(atomic);
        body().write_varint(ptr_id);
        write_if_present(mask_id);
        write_if_present(token_in);
        record_load_token(buffer, token_out, atomic);
        current_id = result_id;
    }

    void emit_store(uint32_t ptr_id, uint32_t val_id,
                    uint32_t mask_id = UINT32_MAX, bool atomic = false) {
        write_token();
        uint32_t token_out = alloc_id();  // token result

        uint32_t flags = (atomic ? MemFlagScope : 0) |
                         flag_if_present(mask_id, StoreFlagMask) |
                         flag_if_present(current_token, StoreFlagToken);
        emit_op(OpStorePtrTkoOp, {module.types.add_token(), flags});
        write_ordering(atomic);
        write_varints({ptr_id, val_id});
        write_if_present(mask_id);
        write_if_present(current_token);
        current_token = token_out;
    }

    // A pointer, or a vector of pointers, to elements at idx_id of a buffer.
    // OffsetOp requires the pointer and the offsets to have the same shape.
    uint32_t emit_offset_ptr(uint32_t ptr_id, uint32_t idx_id, const Halide::Type &elem_type,
                             const Halide::Type &buffer_elem_type) {
        if (buffer_elem_type != elem_type.element_of()) {
            ptr_id = emit_ptr_cast(ptr_id, elem_type);
        }
        uint32_t result_tidx = ptr_tile_type_idx(elem_type);
        if (elem_type.is_vector()) {
            int lanes = next_power_of_two(elem_type.lanes());
            ptr_id = emit_reshape(ptr_id, module.types.add_tile({1}, ptr_type_idx(elem_type)));
            result_tidx = module.types.add_tile({lanes}, ptr_type_idx(elem_type));
            ptr_id = emit_broadcast_op(ptr_id, result_tidx);
        }
        return emit_result_op(OpOffsetOp, {result_tidx, ptr_id, idx_id});
    }

    // Reinterpret a scalar pointer as a pointer to elements of type t.
    uint32_t emit_ptr_cast(uint32_t ptr_id, const Halide::Type &t) {
        return emit_result_op(OpPtrToPtrOp, {ptr_tile_type_idx(t), ptr_id});
    }

    // Lower a Halide predicate Expr to a Tile IR mask SSA id, or
    // UINT32_MAX if no lanes need masking. Lanes added by padding the vector
    // to a power of two are masked off.
    uint32_t emit_predicate_mask(const Expr &predicate) {
        uint32_t mask_id = UINT32_MAX;
        if (!is_const_one(predicate)) {
            mask_id = codegen(predicate);
        }
        int lanes = predicate.type().lanes();
        if (lanes == 1 || is_const_power_of_two_integer((int64_t)lanes)) {
            return mask_id;
        }
        Halide::Type i32_t = Int(32, lanes);
        uint32_t idx = emit_iota_1d(lanes, Int(32));
        uint32_t limit = emit_constant_int(i32_t, lanes);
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

    // If `name` is a register tile, the current id of the subtile at `idx`.
    uint32_t *reg_subtile(const std::string &name, const Expr &idx) {
        RegTile *rt = reg_tiles.shallow_find(name);
        if (!rt) {
            return nullptr;
        }
        Expr canon = canonicalize_index(active_lets, idx);
        for (size_t i = 0; i < rt->indices.size(); i++) {
            if (equal(canon, rt->indices[i])) {
                return &rt->current_ids[i];
            }
        }
        internal_error << "Access to register tile " << name << " at unknown index " << idx << "\n";
        return nullptr;
    }

    // A load whose index is a multiramp with zero-stride dimensions reads
    // each distinct element once and broadcasts it along those dimensions.
    bool emit_broadcast_load(const Load *op) {
        MultiRamp mr;
        if (op->type.is_scalar() || !is_const_one(op->predicate) ||
            !is_multiramp(op->index, Scope<Expr>::empty_scope(), &mr)) {
            return false;
        }
        const int d = mr.dimensions();
        std::vector<Expr> strides;
        std::vector<int> lanes;
        std::vector<int64_t> full(d), compact(d);
        for (int i = 0; i < d; i++) {
            if (!is_power_of_two(mr.lanes[i])) {
                return false;
            }
            full[d - 1 - i] = mr.lanes[i];
            compact[d - 1 - i] = is_const_zero(mr.strides[i]) ? 1 : mr.lanes[i];
            if (!is_const_zero(mr.strides[i])) {
                strides.push_back(mr.strides[i]);
                lanes.push_back(mr.lanes[i]);
            }
        }
        if (strides.size() == (size_t)d) {
            return false;
        }
        MultiRamp distinct(mr.base, strides, lanes);
        uint32_t loaded = codegen(op->with(distinct.to_expr(), const_true(distinct.total_lanes()),
                                           op->alignment));
        uint32_t elem_idx = module.types.add_scalar(op->type.element_of());
        loaded = emit_reshape(loaded, module.types.add_tile(compact, elem_idx));
        loaded = emit_broadcast_op(loaded, module.types.add_tile(full, elem_idx));
        current_id = emit_reshape(loaded, type_idx(op->type));
        return true;
    }

    void visit(const Load *op) override {
        if (const uint32_t *id = reg_subtile(op->name, op->index)) {
            current_id = *id;
            user_assert(current_id != UINT32_MAX)
                << "Tile IR codegen: register tile '" << op->name
                << "' loaded before any store\n";
            return;
        }
        // Inside a compare-and-swap loop, loads of the element being updated
        // read the compared value, and other loads of that buffer are atomic.
        Expr same, prev;
        if (active_cas && op->name == active_cas->buffer) {
            const int lanes = op->type.lanes();
            Expr index = active_cas->index;
            prev = active_cas->prev;
            if (lanes > 1) {
                index = Broadcast::make(index, lanes);
                prev = Broadcast::make(prev, lanes);
            }
            same = simplify(op->index == index);
            if (is_const_one(same)) {
                current_id = codegen(prev);
                return;
            }
        }

        if (!same.defined() && emit_broadcast_load(op)) {
            return;
        }

        uint32_t buf_id = symbol_table.get(op->name);
        uint32_t idx_id = codegen(op->index);
        uint32_t mask_id = emit_predicate_mask(op->predicate);

        Halide::Type buf_elem = lookup_buffer_elem_type(op->name, op->type);
        uint32_t offset_ptr = emit_offset_ptr(buf_id, idx_id, op->type, buf_elem);
        emit_load(op->name, op->type, offset_ptr, mask_id, same.defined());
        if (same.defined() && !is_const_zero(same)) {
            uint32_t loaded = current_id;
            uint32_t same_id = codegen(same);
            current_id = emit_result_op(OpSelectOp, {type_idx(op->type), same_id, codegen(prev), loaded});
        }
    }

    void visit(const Store *op) override {
        if (reg_tiles.contains(op->name)) {
            uint32_t value = codegen(op->value);
            if (!is_const_one(op->predicate)) {
                init_reg_tile(op->name);
                uint32_t pred = codegen(op->predicate);
                value = emit_result_op(OpSelectOp, {type_idx(op->value.type()), pred, value,
                                                    *reg_subtile(op->name, op->index)});
            }
            *reg_subtile(op->name, op->index) = value;
            return;
        }
        if (emit_atomic_stores && expr_uses_var(op->value, op->name)) {
            emit_atomic_update(op);
            return;
        }
        uint32_t buf_id = symbol_table.get(op->name);
        Halide::Type buf_elem = lookup_buffer_elem_type(op->name, op->value.type());
        if (!emit_atomic_stores && emit_tile_store(op, buf_id, buf_elem)) {
            return;
        }
        uint32_t idx_id = codegen(op->index);
        uint32_t val_id = codegen(op->value);
        uint32_t mask_id = emit_predicate_mask(op->predicate);

        uint32_t offset_ptr = emit_offset_ptr(buf_id, idx_id, op->value.type(), buf_elem);
        emit_store(offset_ptr, val_id, mask_id, emit_atomic_stores);
    }

    // Give the subtiles of a register tile values if they have none. The
    // contents before the first store are undefined, so any value will do.
    void init_reg_tile(const std::string &name) {
        RegTile &rt = reg_tiles.ref(name);
        for (uint32_t &id : rt.current_ids) {
            if (id == UINT32_MAX) {
                id = codegen(make_zero(rt.halide_type));
            }
        }
    }

    template<typename LetOrLetStmt>
    void visit_let(const LetOrLetStmt *op) {
        ScopedBinding<uint32_t> binding(symbol_table, op->name, codegen(op->value));
        LetTracker lt(active_lets, op->name, op->value);
        op->body.accept(this);
    }

    void visit(const Let *op) override {
        visit_let(op);
    }

    void visit(const LetStmt *op) override {
        visit_let(op);
    }

    void visit(const AssertStmt *op) override {
        uint32_t cond = codegen(op->condition);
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
            // ForOp takes an exclusive upper bound.
            uint32_t min_id = codegen(op->min);
            uint32_t extent_id = codegen(op->extent());
            uint32_t ub_id = emit_binop(OpAddIOp, Int(32), min_id, extent_id);
            uint32_t step_id = emit_constant_int(Int(32), 1);

            CarriedValues carried = carried_values_of({op->body});
            std::vector<uint32_t> init_ids = carried_values(carried);
            std::vector<uint32_t> types = carried_types(carried);

            BlockScope scope = begin_block_scope();
            uint32_t iv_id = alloc_id();
            bind_carried_results(carried);
            {
                ScopedBinding<uint32_t> binding(symbol_table, op->name, iv_id);
                op->body.accept(this);
            }
            emit_carried_terminator(OpContinueOp, carried);
            CapturedBlock block = end_block_scope(scope);

            std::vector<uint32_t> operands = {min_id, ub_id, step_id};
            operands.insert(operands.end(), init_ids.begin(), init_ids.end());
            emit_op(OpForOp);
            write_list(types);
            body().write_varint(0);  // flags
            write_list(operands);
            body().write_varint(1);                          // numRegions
            types.insert(types.begin(), type_idx(Int(32)));  // induction var
            write_region(block, types);
            bind_carried_results(carried);
        } else {
            internal_error << "Unsupported for_type in Tile IR codegen: "
                           << op->for_type << "\n";
        }
    }

    // Values carried through a For or If region are a memory token,
    // followed by the register tiles written inside the region. If the
    // region writes memory, the token is the write token. Otherwise, the
    // region's loads order after the outer write token, and the carried token
    // follows all reads (read_token).
    struct CarriedValues {
        std::vector<std::string> tiles;
        bool writes_memory = false;
    };

    CarriedValues carried_values_of(std::initializer_list<Stmt> stmts) {
        ensure_current_token();
        CarriedValues c;
        std::set<std::string> inner_reg_tiles;
        for (const Stmt &s : stmts) {
            if (!s.defined()) {
                continue;
            }
            visit_with(
                s,
                [&](auto *self, const Allocate *op) {
                    auto it = stack_allocations.find(op);
                    if (it != stack_allocations.end() && it->second.reg_tile) {
                        inner_reg_tiles.insert(op->name);
                    }
                    self->visit_base(op);
                },
                [&](auto *self, const Store *op) {
                    if (!inner_reg_tiles.count(op->name)) {
                        if (!reg_tiles.contains(op->name)) {
                            c.writes_memory = true;
                        } else if (std::find(c.tiles.begin(), c.tiles.end(), op->name) == c.tiles.end()) {
                            c.tiles.push_back(op->name);
                        }
                    }
                    self->visit_base(op);
                },
                [&](auto *self, const Atomic *op) {
                    c.writes_memory = true;
                    self->visit_base(op);
                });
        }
        for (const std::string &n : c.tiles) {
            init_reg_tile(n);
        }
        return c;
    }

    std::vector<uint32_t> carried_types(const CarriedValues &c) {
        std::vector<uint32_t> types = {module.types.add_token()};
        for (const std::string &n : c.tiles) {
            const RegTile &rt = reg_tiles.get(n);
            types.insert(types.end(), rt.current_ids.size(), type_idx(rt.halide_type));
        }
        return types;
    }

    // Emits any token join first, so it must not be called mid-op.
    std::vector<uint32_t> carried_values(const CarriedValues &c) {
        std::vector<uint32_t> ids = {c.writes_memory ? write_token() : read_token()};
        for (const std::string &n : c.tiles) {
            const RegTile &rt = reg_tiles.get(n);
            ids.insert(ids.end(), rt.current_ids.begin(), rt.current_ids.end());
        }
        return ids;
    }

    void set_carried_values(const CarriedValues &c, const std::vector<uint32_t> &ids) {
        if (c.writes_memory) {
            current_token = ids[0];
            pending_load_tokens.clear();
        } else {
            pending_load_tokens = {ids[0]};
        }
        size_t i = 1;
        for (const std::string &n : c.tiles) {
            for (uint32_t &id : reg_tiles.ref(n).current_ids) {
                id = ids[i++];
            }
        }
    }

    // A ContinueOp or YieldOp passing on the carried values.
    void emit_carried_terminator(Opcode opcode, const CarriedValues &c) {
        const std::vector<uint32_t> values = carried_values(c);
        emit_op(opcode, {0});  // numResults
        write_list(values);
    }

    // Bind the carried values to fresh ids: a region's block arguments, or
    // the results of the region op just emitted.
    void bind_carried_results(const CarriedValues &c) {
        std::vector<uint32_t> ids(carried_types(c).size());
        for (uint32_t &id : ids) {
            id = alloc_id();
        }
        set_carried_values(c, ids);
    }

    CapturedBlock capture_branch(const Stmt &stmt, const CarriedValues &c,
                                 const std::vector<uint32_t> &entry_ids) {
        BlockScope scope = begin_block_scope();
        set_carried_values(c, entry_ids);
        if (stmt.defined()) {
            stmt.accept(this);
        }
        emit_carried_terminator(OpYieldOp, c);
        return end_block_scope(scope);
    }

    void visit(const IfThenElse *op) override {
        uint32_t cond_id = codegen(op->condition);

        // Branches yield the carried values, so an else block is always
        // emitted.
        CarriedValues carried = carried_values_of({op->then_case, op->else_case});
        std::vector<uint32_t> entry_ids = carried_values(carried);
        CapturedBlock then_block = capture_branch(op->then_case, carried, entry_ids);
        CapturedBlock else_block = capture_branch(op->else_case, carried, entry_ids);

        emit_op(OpIfOp);
        write_list(carried_types(carried));
        write_varints({cond_id, 2});  // numRegions
        write_region(then_block);
        write_region(else_block);
        bind_carried_results(carried);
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

    // A shuffle in which each bit of the output lane index either copies one
    // bit of the source lane index or is ignored (a broadcast), with the
    // remaining source bits fixed, is a reshape, extract, permute, and
    // broadcast of the concatenated source tile. This covers interleaves,
    // strided and aligned slices, transposes, and broadcasts.
    bool emit_bit_permute_shuffle(const Shuffle *op) {
        const int piece_lanes = op->vectors[0].type().lanes();
        for (const Expr &v : op->vectors) {
            if (v.type().lanes() != piece_lanes) {
                return false;
            }
        }
        // A lone vector is stored padded to a power of two.
        const int64_t src_lanes = op->vectors.size() == 1 ?
                                      next_power_of_two(piece_lanes) :
                                      (int64_t)piece_lanes * (int64_t)op->vectors.size();
        const int out_lanes = op->type.lanes();
        if (op->type.is_scalar() || !is_power_of_two(out_lanes) || !is_power_of_two(src_lanes) ||
            (op->vectors.size() > 1 && !is_power_of_two(piece_lanes))) {
            return false;
        }
        const int src_bits = ctz64(src_lanes), out_bits = ctz64(out_lanes);
        const int base = op->indices[0];

        // The source bit copied by each output bit, or -1.
        std::vector<int> src_bit(out_bits, -1);
        std::vector<int> out_bit(src_bits, -1);
        for (int k = 0; k < out_bits; k++) {
            const int d = op->indices[1 << k] - base;
            if (d == 0) {
                continue;
            }
            if (d < 0 || !is_power_of_two(d)) {
                return false;
            }
            const int j = ctz64(d);
            if (j >= src_bits || out_bit[j] != -1 || ((base >> j) & 1)) {
                return false;
            }
            src_bit[k] = j;
            out_bit[j] = k;
        }
        for (int o = 0; o < out_lanes; o++) {
            int idx = base;
            for (int k = 0; k < out_bits; k++) {
                if (((o >> k) & 1) && src_bit[k] >= 0) {
                    idx += 1 << src_bit[k];
                }
            }
            if (idx != op->indices[o]) {
                return false;
            }
        }

        // Group bits into runs that move together. A copied run is a maximal
        // sequence of source bits copied to consecutive output bits.
        struct Run {
            int first, bits;
            bool copied;
        };
        auto runs_of = [](const std::vector<int> &other) {
            std::vector<Run> runs;
            for (int j = 0; j < (int)other.size(); j++) {
                const bool copied = other[j] >= 0;
                if (!runs.empty() && runs.back().copied == copied &&
                    (!copied || other[j] == other[j - 1] + 1)) {
                    runs.back().bits++;
                } else {
                    runs.push_back({j, 1, copied});
                }
            }
            return runs;
        };
        const std::vector<Run> src_runs = runs_of(out_bit);
        const std::vector<Run> out_runs = runs_of(src_bit);

        uint32_t elem_idx = module.types.add_scalar(op->type.element_of());
        auto tile_type = [&](const std::vector<int64_t> &shape) {
            return module.types.add_tile(shape.empty() ? std::vector<int64_t>{1} : shape, elem_idx);
        };

        uint32_t id;
        if (op->vectors.size() == 1) {
            id = codegen(op->vectors[0]);
            if (op->vectors[0].type().is_scalar()) {
                id = emit_reshape(id, tile_type({}));
            }
        } else {
            std::vector<uint32_t> pieces;
            for (const Expr &v : op->vectors) {
                pieces.push_back(codegen(v));
                if (v.type().is_scalar()) {
                    pieces.back() = emit_reshape(pieces.back(), tile_type({}));
                }
            }
            id = emit_concat(pieces, op->vectors[0].type());
        }
        std::vector<int64_t> cur_shape = {src_lanes};
        auto reshape_to = [&](const std::vector<int64_t> &shape) {
            const std::vector<int64_t> s = shape.empty() ? std::vector<int64_t>{1} : shape;
            if (s != cur_shape) {
                id = emit_reshape(id, tile_type(s));
                cur_shape = s;
            }
        };

        // Tile shapes list the most significant dimension first. Split the
        // source into its runs, and extract the fixed ones, leaving the
        // copied runs labeled by the first output bit each one supplies.
        std::vector<int64_t> shape, extracted, copied_shape;
        std::vector<int> copied_out_bit;
        std::vector<uint32_t> digits;
        bool any_fixed = false;
        for (auto r = src_runs.rbegin(); r != src_runs.rend(); r++) {
            const int64_t size = (int64_t)1 << r->bits;
            shape.push_back(size);
            extracted.push_back(r->copied ? size : 1);
            digits.push_back(emit_constant_int(Int(32), r->copied ? 0 : (base >> r->first) & (size - 1)));
            if (r->copied) {
                copied_shape.push_back(size);
                copied_out_bit.push_back(out_bit[r->first]);
            }
            any_fixed |= !r->copied;
        }
        reshape_to(shape);
        if (any_fixed) {
            const uint32_t src = id;
            id = emit_result_op(OpExtractOp, {1,  // numResults
                                              tile_type(extracted),
                                              1 + digits.size(),
                                              src});
            for (uint32_t d : digits) {
                body().write_varint(d);
            }
            cur_shape = extracted;
            reshape_to(copied_shape);
        }

        // Permute the copied runs into output order.
        std::vector<int> perm;
        std::vector<int64_t> permuted_shape, unbroadcast, out_shape;
        for (auto r = out_runs.rbegin(); r != out_runs.rend(); r++) {
            const int64_t size = (int64_t)1 << r->bits;
            if (r->copied) {
                const int i = std::find(copied_out_bit.begin(), copied_out_bit.end(), r->first) -
                              copied_out_bit.begin();
                perm.push_back(i);
                permuted_shape.push_back(size);
            }
            unbroadcast.push_back(r->copied ? size : 1);
            out_shape.push_back(size);
        }
        for (int i = 0; i < (int)perm.size(); i++) {
            if (perm[i] != i) {
                const uint32_t src = id;
                id = emit_result_op(OpPermuteOp, {tile_type(permuted_shape), (uint32_t)perm.size()});
                for (int p : perm) {
                    body().write_le<int32_t>(p);
                }
                body().write_varint(src);
                cur_shape = permuted_shape;
                break;
            }
        }

        // Broadcast along the ignored output bits.
        if (unbroadcast != out_shape) {
            reshape_to(unbroadcast);
            id = emit_broadcast_op(id, tile_type(out_shape));
            cur_shape = out_shape;
        }
        reshape_to({out_lanes});
        current_id = id;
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
        } else if (op->is_extract_element()) {
            current_id = emit_extract(op->type, codegen(op->vectors[0]),
                                      op->vectors[0].type().lanes(), op->indices[0]);
        } else if (!emit_bit_permute_shuffle(op)) {
            // General shuffle: extract each element and concatenate them.
            std::vector<uint32_t> vec_ids;
            vec_ids.reserve(op->vectors.size());
            for (const Expr &v : op->vectors) {
                vec_ids.push_back(codegen(v));
            }
            Halide::Type elem_t = op->type.element_of();
            std::vector<uint32_t> elems;
            elems.reserve(op->indices.size());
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
        uint64_t bits = constant_bits(value);
        body().write_varint((uint64_t)(t.is_float() ? AttrFloat : AttrInteger));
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
        // tile, so both must be powers of two. Other shapes are scalarized.
        if (out_lanes != 1 && !is_tile_shape(out_lanes, factor)) {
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

        uint32_t src_id = codegen(op->value);
        uint32_t in_range = emit_predicate_mask(const_true(in_lanes));
        if (in_range != UINT32_MAX) {
            // Padding lanes must not contribute to the reduction.
            uint32_t ident_id = emit_constant(op->value.type(), identity);
            src_id = emit_result_op(OpSelectOp, {type_idx(op->value.type()), in_range, src_id, ident_id});
        }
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

    // Each stack allocation in the kernel becomes either register tiles or an
    // alloca. Allocas are all emitted at kernel entry, because an alloca
    // inside a loop allocates afresh on every iteration.
    struct StackAllocation {
        std::optional<RegTile> reg_tile;
        uint32_t alloca_id = UINT32_MAX;
    };
    std::map<const Allocate *, StackAllocation> stack_allocations;

    void plan_stack_allocations(const Stmt &s) {
        std::map<std::string, Expr> lets;
        auto visit_let = [&](auto *self, const auto *op) {
            op->value.accept(self);
            LetTracker lt(lets, op->name, op->value);
            op->body.accept(self);
        };
        visit_with(
            s,
            [&](auto *self, const LetStmt *op) { visit_let(self, op); },
            [&](auto *self, const Let *op) { visit_let(self, op); },
            [&](auto *self, const Allocate *op) {
                if (op->memory_type != MemoryType::Heap) {
                    plan_stack_allocation(op, lets);
                }
                self->visit_base(op);
            });
    }

    void plan_stack_allocation(const Allocate *op, const std::map<std::string, Expr> &lets) {
        int64_t total_extent = 1;
        for (const Expr &e : op->extents) {
            const IntImm *imm = e.as<IntImm>();
            user_assert(imm) << "Tile IR codegen: allocation '" << op->name
                             << "' has non-constant extent\n";
            total_extent *= imm->value;
        }

        RegisterTileAnalyzer ana;
        ana.buf_name = op->name;
        ana.active_lets = lets;
        op->body.accept(&ana);
        StackAllocation &sa = stack_allocations[op];
        if (ana.ok) {
            debug(3) << "Promoting " << op->name << " to " << ana.indices.size()
                     << " register tiles of type " << ana.halide_type << "\n";
            sa.reg_tile = RegTile{ana.halide_type, ana.indices,
                                  std::vector<uint32_t>(ana.indices.size(), UINT32_MAX)};
        } else {
            internal_assert(op->memory_type != MemoryType::Register)
                << "Register allocation " << op->name << " was not split into subtiles\n";
            debug(3) << "Allocating " << op->name << " with alloca: "
                     << total_extent << " elements\n";
            const int align = std::max(16, op->type.bytes());
            base_alignment[op->name] = align;
            sa.alloca_id = emit_result_op(OpAllocaOp, {ptr_tile_type_idx(op->type),
                                                       0,  // flags (not global)
                                                       (uint64_t)total_extent,
                                                       (uint64_t)align});
        }
    }

    void visit(const Allocate *op) override {
        // Heap allocations were hoisted to host-side device_malloc and
        // entered as kernel args; nothing for us to do at the Allocate.
        if (op->memory_type == MemoryType::Heap) {
            op->body.accept(this);
            return;
        }
        const StackAllocation &sa = stack_allocations.at(op);
        if (sa.reg_tile) {
            ScopedBinding<RegTile> binding(reg_tiles, op->name, *sa.reg_tile);
            op->body.accept(this);
        } else {
            ScopedBinding<uint32_t> binding(symbol_table, op->name, sa.alloca_id);
            ScopedBinding<Halide::Type> elem_binding(buffer_elem_types, op->name, op->type);
            op->body.accept(this);
        }
    }

    void visit(const Free *op) override {
    }

    // The rank-1 tile 0, 1, ..., lanes - 1.
    uint32_t emit_iota_1d(int lanes, const Halide::Type &elem_type) {
        return emit_result_op(OpIotaOp, {type_idx_1d(elem_type, lanes)});
    }

    // Emit OpReshapeOp from src to result.
    uint32_t emit_reshape(uint32_t src_id, uint32_t result_tidx) {
        return emit_result_op(OpReshapeOp, {result_tidx, src_id});
    }

    // Emit OpBroadcastOp from src to result.
    uint32_t emit_broadcast_op(uint32_t src_id, uint32_t result_tidx) {
        return emit_result_op(OpBroadcastOp, {result_tidx, src_id});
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

        uint32_t val_id = codegen(op->value);

        uint32_t i32_idx = module.types.add_scalar(Int(32));
        uint32_t offsets_tidx = module.types.add_tile(extents, i32_idx);
        uint32_t offsets = UINT32_MAX;
        for (int i = 0; i < d; i++) {
            Halide::Type t = Int(32, (int)extents[i]);
            uint32_t stride = emit_constant_int(t, strides[i]);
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
                offsets = emit_result_op(OpAddIOp, {offsets_tidx, 0, offsets, dim});
            }
        }

        uint32_t elem_idx = module.types.add_scalar(elem);
        uint32_t ptr_idx = ptr_type_idx(elem);
        uint32_t ptr = buf_elem == elem ? buf_id : emit_ptr_cast(buf_id, elem);
        ptr = emit_offset_buf(ptr, codegen(mr.base), elem);
        ptr = emit_assume_aligned_ptr(ptr, op->name, mr.base, elem);
        ptr = emit_reshape(ptr, module.types.add_tile(std::vector<int64_t>(d, 1), ptr_idx));
        uint32_t ptrs_tidx = module.types.add_tile(extents, ptr_idx);
        ptr = emit_broadcast_op(ptr, ptrs_tidx);
        uint32_t ptrs = emit_result_op(OpOffsetOp, {ptrs_tidx, ptr, offsets});
        if (strides[d - 1] == 1) {
            Expr row_start = mr.base;
            for (int i = 0; i + 1 < d; i++) {
                row_start += Variable::make(Int(32), unique_name('r')) * (int)strides[i];
            }
            int64_t align = pointer_alignment(op->name, row_start, elem);
            if (align > elem.bytes()) {
                ptrs = emit_assume_div_by(ptrs, ptrs_tidx, align, extents[d - 1], d - 1);
            }
        }

        emit_store(ptrs, emit_reshape(val_id, module.types.add_tile(extents, elem_idx)));
        return true;
    }

    // Load a rows x cols tile at tile coordinates (tile_i, tile_j) from a 2D
    // tensor view of a buffer. Each operand tile is exactly the set of
    // elements the vectorized load it replaces would have read, so the
    // view's shape is just large enough never to clip.
    uint32_t emit_tma_matrix_load(const std::string &buffer, uint32_t buf_id, int64_t stride0, int64_t stride1,
                                  int64_t rows, int64_t cols, uint32_t tile_i, uint32_t tile_j,
                                  const Halide::Type &elem_type) {
        const int64_t unbounded = std::numeric_limits<int32_t>::max();
        uint32_t scalar_idx = module.types.add_scalar(elem_type);
        // tileiras only vectorizes loads along the last tensor_view
        // dimension, so list the dimensions in decreasing stride order and
        // map the tile dimensions onto them with dim_map.
        const bool transpose = stride0 < stride1;
        if (transpose) {
            std::swap(stride0, stride1);
        }
        uint32_t tv_tidx = module.types.add_tensor_view(scalar_idx, {unbounded, unbounded},
                                                        {stride0, stride1});
        uint32_t pv_tidx = module.types.add_partition_view({(int32_t)rows, (int32_t)cols}, tv_tidx,
                                                           transpose ? std::vector<int32_t>{1, 0} : std::vector<int32_t>{0, 1});
        uint32_t result_tidx = module.types.add_tile({rows, cols}, scalar_idx);

        // The shape and strides are static, so the dynamic operand lists are
        // empty.
        uint32_t tv_id = emit_result_op(OpMakeTensorViewOp, {1,  // numResults
                                                             tv_tidx,
                                                             buf_id,
                                                             0,    // numDynShape
                                                             0});  // numDynStrides
        uint32_t pv_id = emit_result_op(OpMakePartitionViewOp, {pv_tidx, tv_id});

        // LoadViewTkoOp flags: bit 0 = memory_scope, bit 1 =
        // optimization_hints, bit 2 = token.
        const uint32_t token_in = load_token(buffer, false);
        uint32_t result_id = alloc_id();
        uint32_t token_out = alloc_id();
        uint32_t flags = 0x2 | flag_if_present(token_in, 0x4);
        emit_op(OpLoadViewTkoOp, {2,  // numResults
                                  result_tidx,
                                  module.types.add_token(),
                                  flags,
                                  MemOrderWeak,
                                  1,  // optimization hints for one arch
                                  module.strings.add(arch),
                                  AttrDictionary,
                                  1,
                                  module.strings.add("allow_tma"),
                                  AttrBool});
        body().write_byte(1);
        // inbounds: false for each index
        write_varints({2, 0, 0});
        write_varints({pv_id, 2, tile_i, tile_j});
        write_if_present(token_in);
        record_load_token(buffer, token_out, false);
        return result_id;
    }

    // Emit OffsetOp on a scalar (rank-0) buffer pointer: returns a fresh
    // scalar tile<ptr<elem>> shifted by `extra_id` elements.
    uint32_t emit_offset_buf(uint32_t buf_id, uint32_t extra_id,
                             const Halide::Type &elem_type) {
        return emit_result_op(OpOffsetOp, {ptr_tile_type_idx(elem_type), buf_id, extra_id});
    }

    // The alignment in bytes of a pointer to `elem_offset` elements past the
    // start of a buffer.
    int64_t pointer_alignment(const std::string &buf, const Expr &elem_offset,
                              const Halide::Type &elem_type) {
        const int64_t max_align = 128;
        auto pow2_factor = [&](int64_t v) -> int64_t {
            return v == 0 ? max_align : std::min(v & -v, max_align);
        };
        auto it = base_alignment.find(buf);
        int64_t base_align = it != base_alignment.end() ? it->second : elem_type.bytes();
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
        uint32_t out = emit_result_op(OpAssumeOp, {ptr_tile_tidx, AttrDivBy, (uint64_t)align});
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

public:
    // Wrap a scalar pointer in `assume div_by<N>` for the alignment implied
    // by the buffer's base alignment and the element offset applied to it.
    uint32_t emit_assume_aligned_ptr(uint32_t ptr_id, const std::string &buf,
                                     const Expr &elem_offset,
                                     const Halide::Type &elem_type) {
        int64_t align = pointer_alignment(buf, elem_offset, elem_type);
        if (align <= elem_type.bytes()) {
            return ptr_id;
        }
        return emit_assume_div_by(ptr_id, ptr_tile_type_idx(elem_type), align);
    }

    void emit_kernel_body(const Stmt &s) {
        plan_stack_allocations(s);
        visit_with(s, [&](auto *self, const Store *op) {
            written_buffers.insert(op->name);
            self->visit_base(op);
        });
        s.accept(this);
        emit_op(OpReturnOp, {0,    // numResults
                             0});  // numOperands
    }

private:
    // Lower a tile_ir_mmaf intrinsic to a TMA load of each operand tile, an
    // MmaFOp onto the accumulator tile, and a reshape back to the 1-D vector
    // the enclosing Store expects.
    void emit_tile_ir_mmaf(const Call *op) {
        internal_assert(op->args.size() == 16);
        const IntImm *M_imm = op->args[13].as<IntImm>();
        const IntImm *K_imm = op->args[14].as<IntImm>();
        const IntImm *N_imm = op->args[15].as<IntImm>();
        internal_assert(M_imm && K_imm && N_imm);
        int64_t M = M_imm->value, K = K_imm->value, N = N_imm->value;
        Halide::Type elem_op = op->args[0].type().element_of();
        Halide::Type elem_acc = op->type.element_of();

        uint32_t acc = codegen(op->args[12]);
        uint32_t scalar_acc_idx = module.types.add_scalar(elem_acc);
        uint32_t C_mn_tidx = module.types.add_tile({M, N}, scalar_acc_idx);
        uint32_t acc_2d = emit_reshape(acc, C_mn_tidx);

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
            buf = emit_assume_aligned_ptr(buf, ld->name, offset, elem_op);
            uint32_t row_tile = codegen(op->args[load_arg + 1]);
            uint32_t col_tile = codegen(op->args[load_arg + 2]);
            return emit_tma_matrix_load(ld->name, buf, row_stride->value, col_stride->value,
                                        rows, cols, row_tile, col_tile, elem_op);
        };
        uint32_t A_tile = load_operand(0, M, K);
        uint32_t B_tile = load_operand(6, K, N);

        uint32_t result_2d = emit_result_op(OpMmaFOp, {C_mn_tidx,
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
            select(x < make_zero(t), ceil(x), floor(x)).accept(this);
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
            current_id = emit_cmp(CmpNotEqual, x.type(), val, val);
            if (!t.is_bool()) {
                current_id = emit_result_op(OpExtIOp, {type_idx(t), SignednessUnsigned, current_id});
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
            current_id = emit_fma(t, a, b, c);
        } else if (op->is_strict_float_intrinsic()) {
            unstrictify_float(op).accept(this);
        } else if (op->is_intrinsic(Call::mux)) {
            codegen_lowered(lower_mux(op));
        } else if (op->is_intrinsic(Call::absd)) {
            const Expr &b = op->args[1];
            codegen_lowered(cast(t, select(x < b, b - x, x - b)));
        } else if (op->is_intrinsic()) {
            Expr lowered = lower_intrinsic(op);
            internal_assert(lowered.defined())
                << "Unsupported intrinsic in Tile IR codegen: " << op->name << "\n";
            codegen_lowered(lowered);
        } else {
            internal_error << "Unsupported call in Tile IR codegen: " << op->name << "\n";
        }
    }

    // Lowered intrinsics can mention their arguments more than once, which
    // nested intrinsics turn into exponential code size.
    void codegen_lowered(const Expr &e) {
        common_subexpression_elimination(e).accept(this);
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
        Expr v = store->value;
        if (const Call *op = v.as<Call>(); op && op->is_intrinsic()) {
            if (Expr lowered = lower_intrinsic(op); lowered.defined()) {
                v = lowered;
            }
        }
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
    // AtomicCASTkoOp: resultType | tokenType | flags | ordering | scope |
    // ptr | cmp | val | [mask] | [token]
    static constexpr uint32_t AtomicFlagMask = 0x1;
    static constexpr uint32_t AtomicFlagToken = 0x2;

    void emit_atomic_rmw(AtomicRMWMode mode, const Halide::Type &t, uint32_t ptr_id, uint32_t arg_id,
                         uint32_t mask_id) {
        write_token();
        current_id = alloc_id();
        uint32_t token_out = alloc_id();
        emit_op(OpAtomicRMWTkoOp, {type_idx(t),
                                   module.types.add_token(),
                                   flag_if_present(mask_id, AtomicFlagMask) |
                                       flag_if_present(current_token, AtomicFlagToken),
                                   MemOrderRelaxed,
                                   MemScopeDevice,
                                   mode,
                                   ptr_id,
                                   arg_id});
        write_if_present(mask_id);
        write_if_present(current_token);
        current_token = token_out;
    }

    // Atomically store a scalar value to buffer[index], which ptr_id points
    // to, where the value may load from buffer. This is a loop, carrying the
    // previously seen value and the memory token, that computes the value
    // and compare-and-swaps it in, until the swap succeeds. Loads in the
    // value of buffer[index] read the previously seen value (see
    // visit(Load)).
    void emit_atomic_cas_loop(uint32_t ptr_id, const std::string &buffer, const Expr &index,
                              const Expr &value) {
        const Halide::Type &t = value.type();
        internal_assert(t.is_scalar());
        emit_load(buffer, t, ptr_id, UINT32_MAX, true);
        const std::vector<uint32_t> carried_types = {type_idx(t), module.types.add_token()};
        const std::vector<uint32_t> initial = {current_id, current_token};

        BlockScope scope = begin_block_scope();
        uint32_t prev_id = alloc_id();
        current_token = alloc_id();
        uint32_t new_id;
        {
            const std::string prev = unique_name('t');
            ScopedBinding<uint32_t> binding(symbol_table, prev, prev_id);
            ScopedValue<std::optional<ActiveCAS>> cas(active_cas, ActiveCAS{buffer, index, Variable::make(t, prev)});
            new_id = codegen(value);
        }

        write_token();
        uint32_t actual_id = alloc_id();
        uint32_t token_out = alloc_id();
        emit_op(OpAtomicCASTkoOp, {type_idx(t),
                                   module.types.add_token(),
                                   AtomicFlagToken,
                                   MemOrderRelaxed,
                                   MemScopeDevice,
                                   ptr_id,
                                   prev_id,
                                   new_id,
                                   current_token});
        const std::vector<uint32_t> next = {actual_id, token_out};

        // The swap compares bits, so compare floats as ints.
        uint32_t lhs = actual_id, rhs = prev_id;
        Halide::Type cmp_t = t;
        if (t.is_float()) {
            cmp_t = Int(t.bits());
            lhs = emit_unary(OpBitcastOp, cmp_t, lhs);
            rhs = emit_unary(OpBitcastOp, cmp_t, rhs);
        }
        uint32_t same_id = emit_cmp(CmpEqual, cmp_t, lhs, rhs);

        BlockScope then_scope = begin_block_scope();
        emit_op(OpBreakOp, {0});  // numResults
        write_list(next);
        CapturedBlock then_block = end_block_scope(then_scope);

        emit_op(OpIfOp, {0,  // numResults
                         same_id,
                         2});  // numRegions
        write_region(then_block);
        body().write_varint(0);  // empty else region

        emit_op(OpContinueOp, {0});  // numResults
        write_list(next);
        CapturedBlock loop_block = end_block_scope(scope);

        emit_op(OpLoopOp);
        write_list(carried_types);
        write_list(initial);
        body().write_varint(1);  // numRegions
        write_region(loop_block, carried_types);
        current_id = alloc_id();
        current_token = alloc_id();
    }

    // An atomic store of a value that depends on the stored buffer. Lowering
    // guarantees that no let outside the Store depends on it.
    void emit_atomic_update(const Store *store) {
        const Halide::Type &t = store->value.type();
        user_assert(t.bits() >= 32) << "CUDA: 8-bit or 16-bit atomics are not supported.\n";
        const uint32_t buf_id = symbol_table.get(store->name);
        AtomicRMWMode mode;
        Expr rhs;
        if (match_atomic_rmw(store, mode, rhs)) {
            uint32_t ptr_id = emit_offset_ptr(buf_id, codegen(store->index), t,
                                              lookup_buffer_elem_type(store->name, t));
            uint32_t mask_id = emit_predicate_mask(store->predicate);
            emit_atomic_rmw(mode, t, ptr_id, codegen(rhs), mask_id);
            return;
        }

        user_assert(is_const_one(store->predicate)) << "Atomic predicated store is not supported.\n";
        // Compare-and-swap one lane at a time.
        const Halide::Type elem_t = t.element_of();
        for (int i = 0; i < t.lanes(); i++) {
            Expr index = t.is_scalar() ? store->index : extract_lane(store->index, i);
            Expr value = t.is_scalar() ? store->value : extract_lane(store->value, i);
            uint32_t ptr_id = emit_offset_ptr(buf_id, codegen(index), elem_t,
                                              lookup_buffer_elem_type(store->name, elem_t));
            emit_atomic_cas_loop(ptr_id, store->name, index, value);
        }
    }

    void visit(const Atomic *op) override {
        user_assert(op->mutex_name.empty())
            << "The atomic update requires a mutex lock, which is not supported in CUDA Tile IR.\n";
        ScopedValue<bool> atomic(emit_atomic_stores, true);
        op->body.accept(this);
    }

    void visit(const Provide *) override {
        internal_error << "Provide not supported in Tile IR\n";
    }
    void visit(const Realize *) override {
        internal_error << "Realize not supported in Tile IR\n";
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
            param_type_idxs.push_back(arg.is_buffer ?
                                          emitter.ptr_tile_type_idx(arg.type) :
                                          module.types.get_type_idx(arg.type));

            uint32_t arg_id = func.alloc_id();
            emitter.symbol_table.push(arg.name, arg_id);
            if (arg.is_buffer) {
                emitter.buffer_elem_types.push(arg.name, arg.type);
            }
        }

        func.func_type_idx = module.types.add_function(param_type_idxs, {});

        // Attach the alignment of each buffer pointer, so tileiras can
        // vectorize the accesses through it. Pipeline parameters may be
        // device crops, so they're only as aligned as their device_alignment
        // says, and embedded images only to their element size. Anything
        // else came from halide_device_malloc, which returns allocations
        // aligned at least as much as pointer_alignment ever assumes.
        std::map<std::string, int64_t> param_alignment;
        auto record = [&](const std::string &name, const Parameter &p, const Buffer<> &image) {
            if (p.defined()) {
                param_alignment[name] = p.device_alignment();
            } else if (image.defined()) {
                param_alignment[name] = image.type().bytes();
            }
        };
        visit_with(
            stmt.get(),
            [&](auto *self, const Load *op) {
                record(op->name, op->param, op->image);
                self->visit_base(op);
            },
            [&](auto *self, const Store *op) {
                record(op->name, op->param, Buffer<>());
                self->visit_base(op);
            });
        for (const auto &arg : args) {
            if (arg.is_buffer) {
                auto it = param_alignment.find(arg.name);
                emitter.base_alignment[arg.name] = it != param_alignment.end() ? it->second : 128;
                uint32_t id = emitter.symbol_table.get(arg.name);
                emitter.symbol_table.push(arg.name, emitter.emit_assume_aligned_ptr(id, arg.name, 0, arg.type));
            }
        }

        emitter.emit_kernel_body(LowerEuclideanDivMod()(stmt));
        module.functions.push_back(std::move(func));
    }

    std::vector<char> compile_to_src() override {
        std::vector<char> output;
        module.encode(output);
        debug(2) << "Tile IR bytecode: " << output.size() << " bytes\n";
        if (const char *path = getenv("HL_TILEIR_DUMP_FILE")) {
            std::ofstream f(path, std::ios::binary | std::ios::app);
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
