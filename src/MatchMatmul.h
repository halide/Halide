#ifndef HALIDE_MATCH_MATMUL_H
#define HALIDE_MATCH_MATMUL_H

/** \file
 * Defines a general matcher for matrix-multiply VectorReduce expressions,
 * supporting both affine memory loads (via MultiRamp) and lane-wise computed
 * register operands (via lane extraction).
 */

#include "Expr.h"
#include "MultiRamp.h"
#include "Scope.h"

#include <vector>

namespace Halide {
namespace Internal {

struct Load;
struct VectorReduce;

/** One operand of a matched M x N x K matrix multiply in the canonical
 * [K, N, M] (innermost first) coordinate system.
 *
 * For the left-hand side (A, shape M x K), `expr` has M * K lanes ordered
 * with K innermost: lane `m * K + k` holds A(m, k).
 * For the right-hand side (B, shape N x K), `expr` has N * K lanes ordered
 * with K innermost: lane `n * K + k` holds B(n, k).
 *
 * When the operand was recognized as an unpredicated Load of a MultiRamp,
 * `load`, `mr`, and `strides` (in [K, N, M] order) are also populated so
 * tile-memory passes can inspect its memory layout directly. */
struct MatmulOperand {
    Expr expr;
    const Load *load = nullptr;
    MultiRamp mr;
    std::vector<Expr> strides;
};

/** Result of matching a VectorReduce::Add as an M x N x K matrix multiply:
 *
 *     out[m * N + n] = sum_{k < K} widen(a[m * K + k]) * widen(b[n * K + k])
 *
 * where the reduction reduces M * N * K lanes (ordered [K, N, M], innermost
 * first) down to M * N lanes (ordered [N, M], innermost first). */
struct MatmulMatch {
    int M = 0;
    int N = 0;
    int K = 0;
    MatmulOperand a;
    MatmulOperand b;

    explicit operator bool() const {
        return M > 0 && N > 0 && K > 0 && a.expr.defined() && b.expr.defined();
    }
};

/** Unpack the multiplicands of a (possibly widening) multiply expression.
 * Handles `cast(widening_mul(x, y))` (for lossless widening casts),
 * `widening_mul(x, y)`, and `x * y` (peeling a lossless widening cast off
 * each operand, including through Broadcast and Shuffle wrappers). Returns
 * false if `e` is not a multiply. */
bool unpack_matmul_product(const Expr &e, Expr *lhs, Expr *rhs);

/** Match a VectorReduce::Add as an M x N x K matrix multiply in canonical
 * [K, N, M] lane order.
 *
 * Checks whether one multiplicand is independent of N (giving the M x K
 * operand `a`) and the other is independent of M (giving the N x K operand
 * `b`), trying both operand orders.
 *
 * Each operand is first checked with is_load_of_multiramp and
 * MultiRamp::strides_for_shape({K, N, M}). Unless `require_loads` is true,
 * non-MultiRamp operands (such as post-FlattenNestedRamps shuffles or
 * lane-wise computed register expressions) fall back to slicing with
 * extract_lanes and verifying slice equality across the dropped dimension. */
MatmulMatch match_matmul_vector_reduce(
    const VectorReduce *op,
    int M,
    int N,
    const Scope<Expr> &scope = Scope<Expr>::empty_scope(),
    bool require_loads = false);

}  // namespace Internal
}  // namespace Halide

#endif
