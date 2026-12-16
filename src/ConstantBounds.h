#ifndef HALIDE_CONSTANT_BOUNDS_H
#define HALIDE_CONSTANT_BOUNDS_H

#include "Bounds.h"
#include "ConstantInterval.h"
#include "Expr.h"
#include "Scope.h"

/** \file
 * Methods for computing compile-time constant int64_t upper and lower bounds of
 * an expression. Cheaper than symbolic bounds inference, and useful for things
 * like instruction selection.
 */

namespace Halide {
namespace Internal {

/** Return [-2^p, 2^p], the largest contiguous range of integers that
 * floating-point type `t` represents without rounding (where `p` is the
 * significand precision including the implicit leading bit). */
ConstantInterval float_exact_integer_bounds(Type t);

/** Deduce constant integer bounds on an expression. This can be useful to
 * decide if, for example, the expression can be cast to another type, be
 * negated, be incremented, etc without risking overflow.
 *
 * For floating-point expressions, a bounded interval is returned only when
 * the expression provably evaluates to an exact integer within that interval
 * without rounding in floating-point arithmetic; otherwise the result is
 * unbounded (`ConstantInterval::everything()`).
 *
 * Also optionally accepts a scope containing the integer bounds of any
 * variables that may be referenced, a cache of constant integer bounds on
 * known Exprs, which this function will update, and previously-computed
 * FuncValueBounds for any Halide Call nodes encountered, which lets a call to
 * a producer Func (e.g. one known to be the result of a clamp) get a tighter
 * bound than its type's full range. The cache is helpful to short-circuit
 * large numbers of redundant queries, but it should not be used in contexts
 * where the same Expr object may take on different values within a single
 * Expr (i.e. before uniquify_variable_names).
 */
ConstantInterval constant_integer_bounds(const Expr &e,
                                         const Scope<ConstantInterval> &scope = Scope<ConstantInterval>::empty_scope(),
                                         std::map<Expr, ConstantInterval, ExprCompare> *cache = nullptr,
                                         const FuncValueBounds *func_bounds = nullptr);

}  // namespace Internal
}  // namespace Halide

#endif
