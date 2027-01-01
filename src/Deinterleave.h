#ifndef DEINTERLEAVE_H
#define DEINTERLEAVE_H

/** \file
 *
 * Defines methods for splitting up a vector into the even lanes and
 * the odd lanes. Useful for optimizing expressions such as select(x %
 * 2, f(x/2), g(x/2))
 */

#include <vector>

#include "Expr.h"

namespace Halide {
namespace Internal {

/** Extract the odd-numbered lanes in a vector */
Expr extract_odd_lanes(const Expr &a);

/** Extract the even-numbered lanes in a vector */
Expr extract_even_lanes(const Expr &a);

/** Extract the nth lane of a vector */
Expr extract_lane(const Expr &vec, int lane);

/** Extract an arbitrary list of lanes from a vector (or scalar), pushing the
 * lane selection down through lane-wise operations and composing it with
 * shuffles and broadcasts. Each index in `lanes` must be in
 * `[0, vec.type().lanes())`.
 *
 * Unlike `extract_even_lanes`, `extract_odd_lanes`, and `extract_lane`, this
 * runs `substitute_in_all_lets` and preserves sharing as an IR DAG without
 * running `common_subexpression_elimination` afterward. That lets callers
 * compare multiple extracted slices with `graph_equal` without fresh CSE let
 * names breaking equality, but callers that keep the result or pass it to
 * non-DAG-aware passes (including codegen) should run
 * `common_subexpression_elimination` on it to avoid exponential tree blowup. */
Expr extract_lanes(const Expr &vec, const std::vector<int> &lanes);

/** Look through a statement for expressions of the form select(ramp %
 * 2 == 0, a, b) and replace them with calls to an interleave
 * intrinsic */
Stmt rewrite_interleavings(const Stmt &s);

}  // namespace Internal
}  // namespace Halide

#endif
