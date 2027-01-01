#include "MatchMatmul.h"

#include "CSE.h"
#include "Deinterleave.h"
#include "IR.h"
#include "IREquality.h"
#include "IROperator.h"
#include "IRVisitor.h"
#include "Simplify.h"

#include <utility>

namespace Halide {
namespace Internal {

namespace {

// Peel at most one lossless widening Cast off an expression, looking through
// Broadcast and Shuffle wrappers so patterns like Broadcast(Cast(f32, bf16), n)
// expose their pre-widening operand type.
Expr peel_widening_cast(const Expr &e) {
    if (const Cast *c = e.as<Cast>();
        c && c->type.can_represent(c->value.type())) {
        return c->value;
    }
    if (const Broadcast *b = e.as<Broadcast>()) {
        Expr v = peel_widening_cast(b->value);
        if (v.type() != b->value.type()) {
            return Broadcast::make(v, b->lanes);
        }
        return e;
    }
    if (const Shuffle *s = e.as<Shuffle>()) {
        std::vector<Expr> peeled;
        peeled.reserve(s->vectors.size());
        Type elem_t;
        for (const Expr &v : s->vectors) {
            Expr pv = peel_widening_cast(v);
            if (pv.type() == v.type()) {
                return e;
            }
            if (!elem_t.bits()) {
                elem_t = pv.type().element_of();
            } else if (pv.type().element_of() != elem_t) {
                return e;
            }
            peeled.push_back(std::move(pv));
        }
        return Shuffle::make(peeled, s->indices);
    }
    return e;
}

// Build a flat (no nested Ramp) Load expression for a 0D, 1D, or 2D MultiRamp,
// preserving scalar/vector broadcasts so codegen emits vector loads rather than
// scalarized gathers.
Expr emit_flat_load(const Load *load, const MultiRamp &mr) {
    const int total = mr.total_lanes();
    auto make_scalar_load = [&](const Expr &idx) {
        return Load::make(load->type.element_of(), load->name, idx,
                          load->image, load->param, const_true(),
                          ModulusRemainder(), load->is_streaming);
    };

    if (mr.dimensions() == 0) {
        return make_scalar_load(mr.base);
    }

    if (mr.dimensions() == 1) {
        if (is_const_zero(mr.strides[0])) {
            return Broadcast::make(make_scalar_load(mr.base), mr.lanes[0]);
        }
        Type lt = load->type.with_lanes(total);
        return Load::make(lt, load->name, Ramp::make(mr.base, mr.strides[0], mr.lanes[0]),
                          load->image, load->param, const_true(total),
                          ModulusRemainder(), load->is_streaming);
    }

    internal_assert(mr.dimensions() == 2);
    if (is_const_zero(mr.strides[1])) {
        MultiRamp inner(mr.base, {mr.strides[0]}, {mr.lanes[0]});
        return Shuffle::make_broadcast(emit_flat_load(load, inner), mr.lanes[1]);
    }
    if (is_const_zero(mr.strides[0])) {
        std::vector<Expr> parts;
        parts.reserve(mr.lanes[1]);
        for (int i = 0; i < mr.lanes[1]; i++) {
            Expr idx = simplify(mr.base + make_const(mr.base.type(), i) * mr.strides[1]);
            parts.push_back(Broadcast::make(make_scalar_load(idx), mr.lanes[0]));
        }
        return Shuffle::make_concat(parts);
    }

    std::vector<Expr> ramps = mr.flatten();
    std::vector<Expr> sub_loads;
    sub_loads.reserve(ramps.size());
    for (const Expr &r : ramps) {
        Type lt = load->type.with_lanes(r.type().lanes());
        sub_loads.push_back(Load::make(lt, load->name, r,
                                       load->image, load->param, const_true(lt.lanes()),
                                       ModulusRemainder(), load->is_streaming));
    }
    return Shuffle::make_concat(sub_loads);
}

bool has_impure_call(const Expr &e) {
    struct Visitor : public IRGraphVisitor {
        using IRGraphVisitor::visit;
        bool found = false;

        void visit(const Call *op) override {
            if (!op->is_pure()) {
                found = true;
            } else {
                IRGraphVisitor::visit(op);
            }
        }
    };
    Visitor v;
    e.accept(&v);
    return v.found;
}

// Match an M * N * K-lane expression in canonical [K, N, M] lane order as an
// operand independent of `drop_dim` (1 for N -> M x K operand A; 2 for M ->
// N x K operand B).
bool match_operand(const Expr &e, int M, int N, int K, int drop_dim,
                   const Scope<Expr> &scope, bool require_loads,
                   MatmulOperand *out) {
    internal_assert(drop_dim == 1 || drop_dim == 2);
    const int keep_dim = (drop_dim == 1) ? 2 : 1;
    const int keep_extent = (drop_dim == 1) ? M : N;
    const int drop_extent = (drop_dim == 1) ? N : M;

    // Fast path: bare unpredicated Load of a MultiRamp.
    MultiRamp mr;
    if (const Load *load = is_load_of_multiramp(e, scope, &mr);
        load && is_const_one(load->predicate)) {
        std::vector<Expr> strides;
        if (mr.strides_for_shape({K, N, M}, &strides) &&
            is_const_zero(strides[drop_dim])) {
            MultiRamp sliced(mr.base, {strides[0], strides[keep_dim]}, {K, keep_extent});
            Expr sliced_expr = emit_flat_load(load, sliced);
            if (e.type().element_of() != load->type.element_of()) {
                sliced_expr = Cast::make(e.type().with_lanes(K * keep_extent), sliced_expr);
            }
            out->expr = std::move(sliced_expr);
            out->load = load;
            out->mr = std::move(mr);
            out->strides = std::move(strides);
            return true;
        }
    }

    if (require_loads) {
        return false;
    }

    // Dropping duplicate lanes of an impure call would change the number of
    // side effects. Loads from internal allocations are safe here because all
    // lanes are evaluated within the same expression with no intervening
    // stores; is_pure(e) would conservatively reject them.
    if (has_impure_call(e)) {
        return false;
    }

    // General path: extract each slice along drop_dim in canonical [K, N, M]
    // order (flat lane = k + K * (n + N * m)) and check that all slices agree.
    auto slice_indices = [&](int drop_pos) {
        std::vector<int> idx;
        idx.reserve(keep_extent * K);
        for (int p = 0; p < keep_extent; p++) {
            int m = (drop_dim == 1) ? p : drop_pos;
            int n = (drop_dim == 1) ? drop_pos : p;
            for (int k = 0; k < K; k++) {
                idx.push_back(k + K * (n + N * m));
            }
        }
        return idx;
    };

    Expr first = extract_lanes(e, slice_indices(0));
    for (int d = 1; d < drop_extent; d++) {
        Expr next = extract_lanes(e, slice_indices(d));
        if (!graph_equal(first, next)) {
            return false;
        }
    }

    out->expr = common_subexpression_elimination(first);
    out->load = nullptr;
    out->mr = MultiRamp();
    out->strides.clear();
    return true;
}

}  // namespace

bool unpack_matmul_product(const Expr &e, Expr *lhs, Expr *rhs) {
    if (!e.defined()) {
        return false;
    }
    if (const Cast *c = e.as<Cast>();
        c && c->type.can_represent(c->value.type())) {
        if (const Call *call = Call::as_intrinsic(c->value, {Call::widening_mul})) {
            *lhs = call->args[0];
            *rhs = call->args[1];
            return true;
        }
    }
    if (const Call *call = Call::as_intrinsic(e, {Call::widening_mul})) {
        *lhs = call->args[0];
        *rhs = call->args[1];
        return true;
    }
    if (const Mul *mul = e.as<Mul>()) {
        *lhs = peel_widening_cast(mul->a);
        *rhs = peel_widening_cast(mul->b);
        return true;
    }
    return false;
}

MatmulMatch match_matmul_vector_reduce(
    const VectorReduce *op,
    int M,
    int N,
    const Scope<Expr> &scope,
    bool require_loads) {

    MatmulMatch result;
    if (!op || op->op != VectorReduce::Add || M <= 0 || N <= 0) {
        return result;
    }

    const int mn = M * N;
    if (op->type.lanes() != mn ||
        op->value.type().lanes() <= 0 ||
        op->value.type().lanes() % mn != 0) {
        return result;
    }
    const int K = op->value.type().lanes() / mn;

    Expr lhs, rhs;
    if (!unpack_matmul_product(op->value, &lhs, &rhs)) {
        return result;
    }

    MatmulOperand a, b;
    if (match_operand(lhs, M, N, K, /*drop_dim=*/1, scope, require_loads, &a) &&
        match_operand(rhs, M, N, K, /*drop_dim=*/2, scope, require_loads, &b)) {
        result.M = M;
        result.N = N;
        result.K = K;
        result.a = std::move(a);
        result.b = std::move(b);
        return result;
    }

    a = MatmulOperand();
    b = MatmulOperand();
    if (match_operand(rhs, M, N, K, /*drop_dim=*/1, scope, require_loads, &a) &&
        match_operand(lhs, M, N, K, /*drop_dim=*/2, scope, require_loads, &b)) {
        result.M = M;
        result.N = N;
        result.K = K;
        result.a = std::move(a);
        result.b = std::move(b);
        return result;
    }

    return result;
}

}  // namespace Internal
}  // namespace Halide
