#include "Simplify_Internal.h"

namespace Halide {
namespace Internal {

Expr Simplify::visit(const LT *op, ExprInfo *info) {
    ExprInfo a_info, b_info;
    Expr a = mutate(op->a, &a_info);
    Expr b = mutate(op->b, &b_info);

    if (info) {
        info->cast_to(op->type);
    }

    const int lanes = op->type.lanes();
    Type ty = a.type();
    const int64_t ty_int_max = (ty.is_int() && ty.bits() == 64) ?
                                   std::numeric_limits<int64_t>::max() :
                                   std::numeric_limits<int32_t>::max();
    const int64_t ty_int_min = (ty.is_int() && ty.bits() == 64) ?
                                   std::numeric_limits<int64_t>::min() :
                                   std::numeric_limits<int32_t>::min();

    if (!truths.empty() || !falsehoods.empty()) {
        Expr mutated = (a.same_as(op->a) && b.same_as(op->b)) ? Expr(op) : LT::make(a, b);
        if (truths.count(mutated) || falsehoods.count(LE::make(b, a))) {
            return const_true(lanes, info);
        } else if (falsehoods.count(mutated) || truths.count(LE::make(b, a)) || truths.count(LT::make(b, a))) {
            return const_false(lanes, info);
        }
    }

    // Prove or disprove using bounds analysis
    if (a_info.bounds < b_info.bounds) {
        return const_true(lanes, info);
    } else if (a_info.bounds >= b_info.bounds) {
        return const_false(lanes, info);
    }

    // Or using what the facts (e.g. a loop variable's bounds) say about a - b,
    // rounded to the values its alignment allows: x * 64 < y with y a multiple
    // of 64 means y - x * 64 >= 64.
    if (has_difference_facts() && no_overflow_int(ty)) {
        ExprInfo diff;
        diff.bounds = known_difference(a.get(), b.get());
        if (diff.bounds.min_defined || diff.bounds.max_defined) {
            diff.alignment = a_info.alignment - b_info.alignment;
            diff.trim_bounds_using_alignment();
            if (diff.bounds < 0) {
                return const_true(lanes, info);
            } else if (diff.bounds >= 0) {
                return const_false(lanes, info);
            }
        }
    }

    auto rewrite = IRMatcher::rewriter(IRMatcher::lt(a, b), op->type, ty, this);

    if (EVAL_IN_LAMBDA  //
        (rewrite(c0 < c1, fold(c0 < c1)) ||
         rewrite(x < x, false) ||
         rewrite(x < ty.min(), false) ||
         rewrite(ty.max() < x, false) ||

         rewrite(max(x, y) < x, false) ||
         rewrite(max(y, x) < x, false) ||
         rewrite(x < min(x, y), false) ||
         rewrite(x < min(y, x), false) ||

         // From the simplifier synthesis project
         rewrite((max(y, z) < min(x, y)), false) ||
         rewrite((max(y, z) < min(y, x)), false) ||
         rewrite((max(z, y) < min(x, y)), false) ||
         rewrite((max(z, y) < min(y, x)), false) ||

         rewrite(broadcast(x, c0) < broadcast(y, c0), broadcast(x < y, c0)) ||

         rewrite(c0 < select(x, c1, c2), select(x, fold(c0 < c1), fold(c0 < c2))) ||
         rewrite(select(x, c1, c2) < c0, select(x, fold(c1 < c0), fold(c2 < c0)))) ||

        // We can learn more from equality than less with (Euclidean) mod.
        (!ty.is_float() &&
         EVAL_IN_LAMBDA  //
         (rewrite(x % y < 1, x % y == 0) ||
          rewrite(0 < x % y, x % y != 0) ||
          rewrite(x % c0 < c1, x % c0 != fold(c0 - 1), c1 + 1 == c0 && c0 > 0) ||
          rewrite(c0 < x % c1, x % c1 == fold(c1 - 1), c0 + 2 == c1 && c1 > 0))) ||

        (no_overflow(ty) &&
         (EVAL_IN_LAMBDA  //
          (rewrite(ramp(x, y, c0) < ramp(z, y, c0), broadcast(x < z, c0)) ||
           // Move constants to the RHS
           rewrite(x + c0 < x + c1, fold(c0 < c1)) ||
           rewrite(x + c0 < c1, x < fold(c1 - c0)) ||
           rewrite(x + c0 < y, x < y + fold(-c0), !const_sub_overflows(y, c0)) ||
           rewrite(c0 < c1 - x, x < fold(c1 - c0)) ||
           rewrite(c1 - x < c0, fold(c1 - c0) < x) ||

           // Merge RHS constant additions with a constant LHS
           rewrite(c0 < x + c1, fold(c0 - c1) < x) ||

           // Normalize subtractions to additions to cut down on cases to consider.
           // Avoid creating ty.max() < z + y or z + y < ty.min(), which would
           // fold to false even when the subtraction was in-bounds.
           rewrite(x - y < z, x < z + y, (!ty.is_int() || !is_const(x, ty_int_max)) && !const_add_overflows(z, y)) ||
           rewrite(z < x - y, z + y < x, (!ty.is_int() || !is_const(x, ty_int_min)) && !const_add_overflows(z, y)) ||

           rewrite((x - y) + z < w, x + z < y + w, !const_add_overflows(x, z) && !const_add_overflows(y, w)) ||
           rewrite(z + (x - y) < w, x + z < y + w, !const_add_overflows(x, z) && !const_add_overflows(y, w)) ||
           rewrite(w < (x - y) + z, w + y < x + z, !const_add_overflows(w, y) && !const_add_overflows(x, z)) ||
           rewrite(w < z + (x - y), w + y < x + z, !const_add_overflows(w, y) && !const_add_overflows(x, z)) ||

           rewrite(((x - y) + z) + u < w, x + z + u < w + y, !const_add_overflows(x, z) && !const_add_overflows(w, y)) ||
           rewrite((z + (x - y)) + u < w, x + z + u < w + y, !const_add_overflows(x, z) && !const_add_overflows(w, y)) ||
           rewrite(u + ((x - y) + z) < w, x + z + u < w + y, !const_add_overflows(x, z) && !const_add_overflows(w, y)) ||
           rewrite(u + (z + (x - y)) < w, x + z + u < w + y, !const_add_overflows(x, z) && !const_add_overflows(w, y)) ||

           rewrite(w < ((x - y) + z) + u, w + y < x + z + u, !const_add_overflows(w, y) && !const_add_overflows(x, z)) ||
           rewrite(w < (z + (x - y)) + u, w + y < x + z + u, !const_add_overflows(w, y) && !const_add_overflows(x, z)) ||
           rewrite(w < u + ((x - y) + z), w + y < x + z + u, !const_add_overflows(w, y) && !const_add_overflows(x, z)) ||
           rewrite(w < u + (z + (x - y)), w + y < x + z + u, !const_add_overflows(w, y) && !const_add_overflows(x, z))) ||

          // Cancellations in linear expressions
          // 1 < 2
          EVAL_IN_LAMBDA  //
          (rewrite(x < x + y, 0 < y) ||
           rewrite(x < y + x, 0 < y) ||

           // 2 < 1
           rewrite(x + y < x, y < 0) ||
           rewrite(y + x < x, y < 0) ||

           // 1 < 3
           rewrite(x < (x + y) + z, 0 < y + z, !const_add_overflows(y, z)) ||
           rewrite(x < (y + x) + z, 0 < y + z, !const_add_overflows(y, z)) ||
           rewrite(x < z + (x + y), 0 < z + y, !const_add_overflows(z, y)) ||
           rewrite(x < z + (y + x), 0 < z + y, !const_add_overflows(z, y)) ||

           // 3 < 1
           rewrite((x + y) + z < x, y + z < 0, !const_add_overflows(y, z)) ||
           rewrite((y + x) + z < x, y + z < 0, !const_add_overflows(y, z)) ||
           rewrite(z + (x + y) < x, z + y < 0, !const_add_overflows(z, y)) ||
           rewrite(z + (y + x) < x, z + y < 0, !const_add_overflows(z, y)) ||

           // 2 < 2
           rewrite(x + y < x + z, y < z) ||
           rewrite(x + y < z + x, y < z) ||
           rewrite(y + x < x + z, y < z) ||
           rewrite(y + x < z + x, y < z) ||

           // 3 < 2
           rewrite((x + y) + w < x + z, y + w < z) ||
           rewrite((y + x) + w < x + z, y + w < z) ||
           rewrite(w + (x + y) < x + z, y + w < z) ||
           rewrite(w + (y + x) < x + z, y + w < z) ||
           rewrite((x + y) + w < z + x, y + w < z) ||
           rewrite((y + x) + w < z + x, y + w < z) ||
           rewrite(w + (x + y) < z + x, y + w < z) ||
           rewrite(w + (y + x) < z + x, y + w < z) ||

           // 2 < 3
           rewrite(x + z < (x + y) + w, z < y + w) ||
           rewrite(x + z < (y + x) + w, z < y + w) ||
           rewrite(x + z < w + (x + y), z < y + w) ||
           rewrite(x + z < w + (y + x), z < y + w) ||
           rewrite(z + x < (x + y) + w, z < y + w) ||
           rewrite(z + x < (y + x) + w, z < y + w) ||
           rewrite(z + x < w + (x + y), z < y + w) ||
           rewrite(z + x < w + (y + x), z < y + w) ||

           // 3 < 3
           rewrite((x + y) + w < (x + z) + u, y + w < z + u) ||
           rewrite((y + x) + w < (x + z) + u, y + w < z + u) ||
           rewrite((x + y) + w < (z + x) + u, y + w < z + u) ||
           rewrite((y + x) + w < (z + x) + u, y + w < z + u) ||
           rewrite(w + (x + y) < (x + z) + u, y + w < z + u) ||
           rewrite(w + (y + x) < (x + z) + u, y + w < z + u) ||
           rewrite(w + (x + y) < (z + x) + u, y + w < z + u) ||
           rewrite(w + (y + x) < (z + x) + u, y + w < z + u) ||
           rewrite((x + y) + w < u + (x + z), y + w < z + u) ||
           rewrite((y + x) + w < u + (x + z), y + w < z + u) ||
           rewrite((x + y) + w < u + (z + x), y + w < z + u) ||
           rewrite((y + x) + w < u + (z + x), y + w < z + u) ||
           rewrite(w + (x + y) < u + (x + z), y + w < z + u) ||
           rewrite(w + (y + x) < u + (x + z), y + w < z + u) ||
           rewrite(w + (x + y) < u + (z + x), y + w < z + u) ||
           rewrite(w + (y + x) < u + (z + x), y + w < z + u)) ||

          // Cancel a multiplication
          EVAL_IN_LAMBDA  //
          (rewrite(x * c0 < y * c0, x < y, c0 > 0) ||
           rewrite(x * c0 < y * c0, y < x, c0 < 0) ||

           (ty.is_int() && rewrite(x * c0 < c1, x < fold((c1 + c0 - 1) / c0), c0 > 0)) ||
           (ty.is_float() && rewrite(x * c0 < c1, x < fold(c1 / c0), c0 > 0)) ||
           (ty.is_float() && rewrite(x * c0 < c1, fold(c1 / c0) < x, c0 < 0)) ||
           rewrite(c1 < x * c0, fold(c1 / c0) < x, c0 > 0) ||

           // Multiply-out a division
           rewrite(x / c0 < c1, x < fold(c1 * c0), c0 > 0 && !overflows(c1 * c0)) ||
           (ty.is_int() && rewrite(c0 < x / c1, fold((c0 + 1) * c1 - 1) < x, c1 > 0 && !overflows((c0 + 1) * c1 - 1))) ||
           (ty.is_float() && rewrite(c0 < x / c1, fold(c0 * c1) < x, c1 > 0)) ||
           (ty.is_float() && rewrite(c0 < x / c1, x < fold(c0 * c1), c1 < 0))) ||

          // We want to break max(x, y) < z into x < z && y <
          // z in cases where one of those two terms is going
          // to fold.
          EVAL_IN_LAMBDA  //
          (rewrite(min(x + c0, y) < x + c1, y < x + c1 || fold(c0 < c1)) ||
           rewrite(min(y, x + c0) < x + c1, y < x + c1 || fold(c0 < c1)) ||
           rewrite(max(x + c0, y) < x + c1, y < x + c1 && fold(c0 < c1)) ||
           rewrite(max(y, x + c0) < x + c1, y < x + c1 && fold(c0 < c1)) ||

           rewrite(x < min(x + c0, y) + c1, x < y + c1 && fold(0 < c0 + c1)) ||
           rewrite(x < min(y, x + c0) + c1, x < y + c1 && fold(0 < c0 + c1)) ||
           rewrite(x < max(x + c0, y) + c1, x < y + c1 || fold(0 < c0 + c1)) ||
           rewrite(x < max(y, x + c0) + c1, x < y + c1 || fold(0 < c0 + c1)) ||

           // Special cases where c0 == 0
           rewrite(min(x, y) < x + c1, y < x + c1 || fold(0 < c1)) ||
           rewrite(min(y, x) < x + c1, y < x + c1 || fold(0 < c1)) ||
           rewrite(max(x, y) < x + c1, y < x + c1 && fold(0 < c1)) ||
           rewrite(max(y, x) < x + c1, y < x + c1 && fold(0 < c1)) ||

           rewrite(x < min(x, y) + c1, x < y + c1 && fold(0 < c1)) ||
           rewrite(x < min(y, x) + c1, x < y + c1 && fold(0 < c1)) ||
           rewrite(x < max(x, y) + c1, x < y + c1 || fold(0 < c1)) ||
           rewrite(x < max(y, x) + c1, x < y + c1 || fold(0 < c1)) ||

           // Special cases where c1 == 0
           rewrite(min(x + c0, y) < x, y < x || fold(c0 < 0)) ||
           rewrite(min(y, x + c0) < x, y < x || fold(c0 < 0)) ||
           rewrite(max(x + c0, y) < x, y < x && fold(c0 < 0)) ||
           rewrite(max(y, x + c0) < x, y < x && fold(c0 < 0)) ||

           rewrite(x < min(x + c0, y), x < y && fold(0 < c0)) ||
           rewrite(x < min(y, x + c0), x < y && fold(0 < c0)) ||
           rewrite(x < max(x + c0, y), x < y || fold(0 < c0)) ||
           rewrite(x < max(y, x + c0), x < y || fold(0 < c0)) ||

           // Special cases where c0 == c1 == 0
           rewrite(min(x, y) < x, y < x) ||
           rewrite(min(y, x) < x, y < x) ||
           rewrite(x < max(x, y), x < y) ||
           rewrite(x < max(y, x), x < y) ||

           // Special case where x is constant
           rewrite(min(y, c0) < c1, y < c1 || fold(c0 < c1)) ||
           rewrite(max(y, c0) < c1, y < c1 && fold(c0 < c1)) ||
           rewrite(c1 < min(y, c0), c1 < y && fold(c1 < c0)) ||
           rewrite(c1 < max(y, c0), c1 < y || fold(c1 < c0))) ||

          // Cases where we can remove a min on one side because
          // one term dominates another. These rules were
          // synthesized then extended by hand.
          EVAL_IN_LAMBDA  //
          (rewrite(min(z, y) < min(x, y), z < min(x, y)) ||
           rewrite(min(z, y) < min(y, x), z < min(y, x)) ||
           rewrite(min(z, y) < min(x, y + c0), min(z, y) < x, c0 > 0) ||
           rewrite(min(z, y) < min(y + c0, x), min(z, y) < x, c0 > 0) ||
           rewrite(min(z, y + c0) < min(x, y), min(z, y + c0) < x, c0 < 0) ||
           rewrite(min(z, y + c0) < min(y, x), min(z, y + c0) < x, c0 < 0) ||

           rewrite(min(y, z) < min(x, y), z < min(x, y)) ||
           rewrite(min(y, z) < min(y, x), z < min(y, x)) ||
           rewrite(min(y, z) < min(x, y + c0), min(z, y) < x, c0 > 0) ||
           rewrite(min(y, z) < min(y + c0, x), min(z, y) < x, c0 > 0) ||
           rewrite(min(y + c0, z) < min(x, y), min(z, y + c0) < x, c0 < 0) ||
           rewrite(min(y + c0, z) < min(y, x), min(z, y + c0) < x, c0 < 0) ||

           // Equivalents with max
           rewrite(max(z, y) < max(x, y), max(z, y) < x) ||
           rewrite(max(z, y) < max(y, x), max(z, y) < x) ||
           rewrite(max(z, y) < max(x, y + c0), max(z, y) < x, c0 < 0) ||
           rewrite(max(z, y) < max(y + c0, x), max(z, y) < x, c0 < 0) ||
           rewrite(max(z, y + c0) < max(x, y), max(z, y + c0) < x, c0 > 0) ||
           rewrite(max(z, y + c0) < max(y, x), max(z, y + c0) < x, c0 > 0) ||

           rewrite(max(y, z) < max(x, y), max(z, y) < x) ||
           rewrite(max(y, z) < max(y, x), max(z, y) < x) ||
           rewrite(max(y, z) < max(x, y + c0), max(z, y) < x, c0 < 0) ||
           rewrite(max(y, z) < max(y + c0, x), max(z, y) < x, c0 < 0) ||
           rewrite(max(y + c0, z) < max(x, y), max(z, y + c0) < x, c0 > 0) ||
           rewrite(max(y + c0, z) < max(y, x), max(z, y + c0) < x, c0 > 0)) ||

          // Comparisons with selects:
          // x < select(c, t, f) == c && (x < t) || !c && (x < f)
          // This is profitable when x < t or x < f is statically provable
          EVAL_IN_LAMBDA  //
          (rewrite(x < select(y, x + c0, z), !y && (x < z), c0 <= 0) ||
           rewrite(x < select(y, x + c0, z), y || (x < z), c0 > 0) ||
           rewrite(x < select(y, z, x + c0), y && (x < z), c0 <= 0) ||
           rewrite(x < select(y, z, x + c0), !y || (x < z), c0 > 0) ||

           rewrite(x < select(y, x + c0, z) + c1, !y && (x < z + c1), c0 + c1 <= 0 && !const_add_overflows(z, c1)) ||
           rewrite(x < select(y, x + c0, z) + c1, y || (x < z + c1), c0 + c1 > 0 && !const_add_overflows(z, c1)) ||
           rewrite(x < select(y, z, x + c0) + c1, y && (x < z + c1), c0 + c1 <= 0 && !const_add_overflows(z, c1)) ||
           rewrite(x < select(y, z, x + c0) + c1, !y || (x < z + c1), c0 + c1 > 0 && !const_add_overflows(z, c1)) ||

           rewrite(select(y, x + c0, z) < x, !y && (z < x), c0 >= 0) ||
           rewrite(select(y, x + c0, z) < x, y || (z < x), c0 < 0) ||
           rewrite(select(y, z, x + c0) < x, y && (z < x), c0 >= 0) ||
           rewrite(select(y, z, x + c0) < x, !y || (z < x), c0 < 0) ||

           rewrite(select(y, x + c0, z) < x + c1, !y && (z < x + c1), c0 >= c1) ||
           rewrite(select(y, x + c0, z) < x + c1, y || (z < x + c1), c0 < c1) ||
           rewrite(select(y, z, x + c0) < x + c1, y && (z < x + c1), c0 >= c1) ||
           rewrite(select(y, z, x + c0) < x + c1, !y || (z < x + c1), c0 < c1) ||

           // Both sides of the select give the same answer when one is a
           // min or max of the other
           rewrite(select(x, y, min(y, z)) < z + c0, y < z + c0, c0 <= 0) ||
           rewrite(select(x, y, min(z, y)) < z + c0, y < z + c0, c0 <= 0) ||
           rewrite(select(x, min(y, z), y) < z + c0, y < z + c0, c0 <= 0) ||
           rewrite(select(x, min(z, y), y) < z + c0, y < z + c0, c0 <= 0) ||
           rewrite(z < select(x, y, max(y, z)) + c0, z < y + c0, c0 <= 0) ||
           rewrite(z < select(x, y, max(z, y)) + c0, z < y + c0, c0 <= 0) ||
           rewrite(z < select(x, max(y, z), y) + c0, z < y + c0, c0 <= 0) ||
           rewrite(z < select(x, max(z, y), y) + c0, z < y + c0, c0 <= 0)) ||

          // Normalize comparison of ramps to a comparison of a ramp and a broadcast
          EVAL_IN_LAMBDA  //
          (rewrite(ramp(x, y, lanes) < ramp(z, w, lanes), ramp(x - z, y - w, lanes) < 0,
                   !const_sub_overflows(x, z) && !const_sub_overflows(y, w)) ||

           // Rules of the form:
           // rewrite(ramp(x, y, lanes) < broadcast(z, lanes), ramp(x - z, y, lanes) < 0) ||
           // where x and z cancel usefully
           rewrite(ramp(x + z, y, lanes) < broadcast(x + w, lanes), ramp(z, y, lanes) < broadcast(w, lanes)) ||
           rewrite(ramp(z + x, y, lanes) < broadcast(x + w, lanes), ramp(z, y, lanes) < broadcast(w, lanes)) ||
           rewrite(ramp(x + z, y, lanes) < broadcast(w + x, lanes), ramp(z, y, lanes) < broadcast(w, lanes)) ||
           rewrite(ramp(z + x, y, lanes) < broadcast(w + x, lanes), ramp(z, y, lanes) < broadcast(w, lanes)) ||
           rewrite(ramp(x - z, y, lanes) < broadcast(x - w, lanes), ramp(0 - z, y, lanes) < broadcast(0 - w, lanes), !is_const(x, 0)) ||
           rewrite(ramp(z - x, y, lanes) < broadcast(w - x, lanes), ramp(z, y, lanes) < broadcast(w, lanes)) ||

           // z = 0
           rewrite(ramp(x, y, lanes) < broadcast(x + w, lanes), ramp(0, y, lanes) < broadcast(w, lanes)) ||
           rewrite(ramp(x, y, lanes) < broadcast(w + x, lanes), ramp(0, y, lanes) < broadcast(w, lanes)) ||
           rewrite(ramp(x, y, lanes) < broadcast(x - w, lanes), ramp(0, y, lanes) < broadcast(0 - w, lanes), !is_const(x, 0)) ||

           // w = 0
           rewrite(ramp(x + z, y, lanes) < broadcast(x, lanes), ramp(z, y, lanes) < 0) ||
           rewrite(ramp(z + x, y, lanes) < broadcast(x, lanes), ramp(z, y, lanes) < 0) ||
           rewrite(ramp(x - z, y, lanes) < broadcast(x, lanes), ramp(0 - z, y, lanes) < 0, !is_const(x, 0)) ||

           // With the args flipped
           rewrite(broadcast(x + w, lanes) < ramp(x + z, y, lanes), broadcast(w, lanes) < ramp(z, y, lanes)) ||
           rewrite(broadcast(x + w, lanes) < ramp(z + x, y, lanes), broadcast(w, lanes) < ramp(z, y, lanes)) ||
           rewrite(broadcast(w + x, lanes) < ramp(x + z, y, lanes), broadcast(w, lanes) < ramp(z, y, lanes)) ||
           rewrite(broadcast(w + x, lanes) < ramp(z + x, y, lanes), broadcast(w, lanes) < ramp(z, y, lanes)) ||
           rewrite(broadcast(x - w, lanes) < ramp(x - z, y, lanes), broadcast(0 - w, lanes) < ramp(0 - z, y, lanes), !is_const(x, 0)) ||
           rewrite(broadcast(w - x, lanes) < ramp(z - x, y, lanes), broadcast(w, lanes) < ramp(z, y, lanes)) ||

           // z = 0
           rewrite(broadcast(x + w, lanes) < ramp(x, y, lanes), broadcast(w, lanes) < ramp(0, y, lanes)) ||
           rewrite(broadcast(w + x, lanes) < ramp(x, y, lanes), broadcast(w, lanes) < ramp(0, y, lanes)) ||
           rewrite(broadcast(x - w, lanes) < ramp(x, y, lanes), broadcast(0 - w, lanes) < ramp(0, y, lanes), !is_const(x, 0)) ||

           // w = 0
           rewrite(broadcast(x, lanes) < ramp(x + z, y, lanes), 0 < ramp(z, y, lanes)) ||
           rewrite(broadcast(x, lanes) < ramp(z + x, y, lanes), 0 < ramp(z, y, lanes)) ||
           rewrite(broadcast(x, lanes) < ramp(x - z, y, lanes), 0 < ramp(0 - z, y, lanes), !is_const(x, 0)) ||

           // Comparisons of ramps and broadcasts. If the first
           // and last lanes are provably < or >= the broadcast
           // we can collapse the comparison.
           rewrite(ramp(x, c1, lanes) < broadcast(z, lanes), true,
                   can_prove(x + fold(max(0, c1 * (lanes - 1))) < z)) ||
           rewrite(ramp(x, c1, lanes) < broadcast(z, lanes), false,
                   can_prove(x + fold(min(0, c1 * (lanes - 1))) >= z)) ||
           rewrite(broadcast(z, lanes) < ramp(x, c1, lanes), true,
                   can_prove(z < x + fold(min(0, c1 * (lanes - 1))))) ||
           rewrite(broadcast(z, lanes) < ramp(x, c1, lanes), false,
                   can_prove(z >= x + fold(max(0, c1 * (lanes - 1))))) ||

           false))) ||
        (no_overflow_int(ty) &&
         (EVAL_IN_LAMBDA  //
          (rewrite(x * c0 < y * c1, x < y * fold(c1 / c0), c1 % c0 == 0 && c0 > 0) ||
           rewrite(x * c0 < y * c1, x * fold(c0 / c1) < y, c0 % c1 == 0 && c1 > 0) ||

           rewrite(x * c0 < y * c0 + c1, x < y + fold((c1 + c0 - 1) / c0), c0 > 0) ||
           rewrite(x * c0 + c1 < y * c0, x + fold(c1 / c0) < y, c0 > 0)) ||

          // Comparison of stair-step functions. The basic transformation is:
          //   ((x + y)/c1)*c1 < x
          // = (x + y) - (x + y) % c1 < x (when c1 > 0)
          // = y - (x + y) % c1 < 0
          // = y < (x + y) % c1
          // This cancels x but duplicates y, so we only do it when y is a constant.
          EVAL_IN_LAMBDA  //
          (
              // A more general version with extra terms w and z
              rewrite(((x + c0) / c1) * c1 + w < x + z, (w + c0) < ((x + c0) % c1) + z, c1 > 0) ||
              rewrite(w + ((x + c0) / c1) * c1 < x + z, (w + c0) < ((x + c0) % c1) + z, c1 > 0) ||
              rewrite(((x + c0) / c1) * c1 + w < z + x, (w + c0) < ((x + c0) % c1) + z, c1 > 0) ||
              rewrite(w + ((x + c0) / c1) * c1 < z + x, (w + c0) < ((x + c0) % c1) + z, c1 > 0) ||
              rewrite(x + z < ((x + c0) / c1) * c1 + w, ((x + c0) % c1) + z < w + c0, c1 > 0) ||
              rewrite(x + z < w + ((x + c0) / c1) * c1, ((x + c0) % c1) + z < w + c0, c1 > 0) ||
              rewrite(z + x < ((x + c0) / c1) * c1 + w, ((x + c0) % c1) + z < w + c0, c1 > 0) ||
              rewrite(z + x < w + ((x + c0) / c1) * c1, ((x + c0) % c1) + z < w + c0, c1 > 0) ||

              // w = 0
              rewrite(((x + c0) / c1) * c1 < x + z, c0 < ((x + c0) % c1) + z, c1 > 0) ||
              rewrite(((x + c0) / c1) * c1 < z + x, c0 < ((x + c0) % c1) + z, c1 > 0) ||
              rewrite(x + z < ((x + c0) / c1) * c1, ((x + c0) % c1) + z < c0, c1 > 0) ||
              rewrite(z + x < ((x + c0) / c1) * c1, ((x + c0) % c1) + z < c0, c1 > 0) ||

              // z = 0
              rewrite(((x + c0) / c1) * c1 + w < x, (w + c0) < ((x + c0) % c1), c1 > 0) ||
              rewrite(w + ((x + c0) / c1) * c1 < x, (w + c0) < ((x + c0) % c1), c1 > 0) ||
              rewrite(x < ((x + c0) / c1) * c1 + w, ((x + c0) % c1) < w + c0, c1 > 0) ||
              rewrite(x < w + ((x + c0) / c1) * c1, ((x + c0) % c1) < w + c0, c1 > 0) ||

              // c0 = 0
              rewrite((x / c1) * c1 + w < x + z, w < (x % c1) + z, c1 > 0) ||
              rewrite(w + (x / c1) * c1 < x + z, w < (x % c1) + z, c1 > 0) ||
              rewrite((x / c1) * c1 + w < z + x, w < (x % c1) + z, c1 > 0) ||
              rewrite(w + (x / c1) * c1 < z + x, w < (x % c1) + z, c1 > 0) ||
              rewrite(x + z < (x / c1) * c1 + w, (x % c1) + z < w, c1 > 0) ||
              rewrite(x + z < w + (x / c1) * c1, (x % c1) + z < w, c1 > 0) ||
              rewrite(z + x < (x / c1) * c1 + w, (x % c1) + z < w, c1 > 0) ||
              rewrite(z + x < w + (x / c1) * c1, (x % c1) + z < w, c1 > 0) ||

              // w = 0, z = 0
              rewrite(((x + c0) / c1) * c1 < x, c0 < ((x + c0) % c1), c1 > 0) ||
              rewrite(x < ((x + c0) / c1) * c1, ((x + c0) % c1) < c0, c1 > 0) ||

              // w = 0, c0 = 0
              rewrite((x / c1) * c1 < x + z, 0 < (x % c1) + z, c1 > 0) ||
              rewrite((x / c1) * c1 < z + x, 0 < (x % c1) + z, c1 > 0) ||
              rewrite(x + z < (x / c1) * c1, (x % c1) + z < 0, c1 > 0) ||
              rewrite(z + x < (x / c1) * c1, (x % c1) + z < 0, c1 > 0) ||

              // z = 0, c0 = 0
              rewrite((x / c1) * c1 + w < x, w < (x % c1), c1 > 0) ||
              rewrite(w + (x / c1) * c1 < x, w < (x % c1), c1 > 0) ||
              rewrite(x < (x / c1) * c1 + w, (x % c1) < w, c1 > 0) ||
              rewrite(x < w + (x / c1) * c1, (x % c1) < w, c1 > 0) ||

              // z = 0, c0 = 0, w = 0
              rewrite((x / c1) * c1 < x, (x % c1) != 0, c1 > 0) ||
              rewrite(x < (x / c1) * c1, false, c1 > 0)) ||

          // Cancel a division
          EVAL_IN_LAMBDA  //
          (rewrite((x + c1) / c0 < (x + c2) / c0, false, c0 > 0 && c1 >= c2) ||
           rewrite((x + c1) / c0 < (x + c2) / c0, true, c0 > 0 && c1 <= c2 - c0) ||
           // c1 == 0
           rewrite(x / c0 < (x + c2) / c0, false, c0 > 0 && 0 >= c2) ||
           rewrite(x / c0 < (x + c2) / c0, true, c0 > 0 && 0 <= c2 - c0) ||
           // c2 == 0
           rewrite((x + c1) / c0 < x / c0, false, c0 > 0 && c1 >= 0) ||
           rewrite((x + c1) / c0 < x / c0, true, c0 > 0 && c1 <= 0 - c0) ||

           // The addition on the right could be outside
           rewrite((x + c1) / c0 < x / c0 + c2, false, c0 > 0 && c1 >= c2 * c0) ||
           rewrite((x + c1) / c0 < x / c0 + c2, true, c0 > 0 && c1 <= c2 * c0 - c0) ||

           // The same, but with an offset in the division on the right. The
           // predicate says the left division can't exceed the right one by
           // more than -c3, using that (x + c2)/c0 >= (x + c1)/c0 - ceil((c2 - c1)/c0).
           rewrite((x + c1) / c0 < ((x + c2) / c0) + c3, false, c0 > 0 && c3 + ((c2 - c1 + c0 - 1) / c0) <= 0) ||
           rewrite(x / c0 < ((x + c2) / c0) + c3, false, c0 > 0 && c3 + ((c2 + c0 - 1) / c0) <= 0) ||

           // The same, with a max on both sides that clamps at the same value.
           rewrite(max(x, (y + c0) / c1) < (max((y + c2) / c1, x) + c3), false, c1 > 0 && c3 <= 0 && c3 + ((c2 - c0 + c1 - 1) / c1) <= 0) ||
           rewrite(max((x + c0) / c1, y) < (max((x + c2) / c1, y) + c3), false, c1 > 0 && c3 <= 0 && c3 + ((c2 - c0 + c1 - 1) / c1) <= 0) ||
           rewrite(max((x + c0) / c1, y) < (max(y, (x + c2) / c1) + c3), false, c1 > 0 && c3 <= 0 && c3 + ((c2 - c0 + c1 - 1) / c1) <= 0) ||
           rewrite(max(x, (y + c0) / c1) < (max(x, (y + c2) / c1) + c3), false, c1 > 0 && c3 <= 0 && c3 + ((c2 - c0 + c1 - 1) / c1) <= 0) ||

           // With a confounding max or min
           rewrite((x + c1) / c0 < (min(x / c0, y) + c2), false, c0 > 0 && c1 >= c2 * c0) ||
           rewrite((x + c1) / c0 < (max(x / c0, y) + c2), true, c0 > 0 && c1 <= c2 * c0 - c0) ||
           rewrite((x + c1) / c0 < min((x + c2) / c0, y), false, c0 > 0 && c1 >= c2) ||
           rewrite((x + c1) / c0 < max((x + c2) / c0, y), true, c0 > 0 && c1 <= c2 - c0) ||
           rewrite((x + c1) / c0 < min(x / c0, y), false, c0 > 0 && c1 >= 0) ||
           rewrite((x + c1) / c0 < max(x / c0, y), true, c0 > 0 && c1 <= 0 - c0) ||

           rewrite((x + c1) / c0 < (min(y, x / c0) + c2), false, c0 > 0 && c1 >= c2 * c0) ||
           rewrite((x + c1) / c0 < (max(y, x / c0) + c2), true, c0 > 0 && c1 <= c2 * c0 - c0) ||
           rewrite((x + c1) / c0 < min(y, (x + c2) / c0), false, c0 > 0 && c1 >= c2) ||
           rewrite((x + c1) / c0 < max(y, (x + c2) / c0), true, c0 > 0 && c1 <= c2 - c0) ||
           rewrite((x + c1) / c0 < min(y, x / c0), false, c0 > 0 && c1 >= 0) ||
           rewrite((x + c1) / c0 < max(y, x / c0), true, c0 > 0 && c1 <= 0 - c0) ||

           rewrite(max((x + c2) / c0, y) < (x + c1) / c0, false, c0 > 0 && c2 >= c1) ||
           rewrite(min((x + c2) / c0, y) < (x + c1) / c0, true, c0 > 0 && c2 <= c1 - c0) ||
           rewrite(max(x / c0, y) < (x + c1) / c0, false, c0 > 0 && 0 >= c1) ||
           rewrite(min(x / c0, y) < (x + c1) / c0, true, c0 > 0 && 0 <= c1 - c0) ||
           rewrite(max(y, (x + c2) / c0) < (x + c1) / c0, false, c0 > 0 && c2 >= c1) ||
           rewrite(min(y, (x + c2) / c0) < (x + c1) / c0, true, c0 > 0 && c2 <= c1 - c0) ||
           rewrite(max(y, x / c0) < (x + c1) / c0, false, c0 > 0 && 0 >= c1) ||
           rewrite(min(y, x / c0) < (x + c1) / c0, true, c0 > 0 && 0 <= c1 - c0) ||

           // Same as above with c1 outside the division, with redundant cases removed.
           rewrite(max((x + c2) / c0, y) < x / c0 + c1, false, c0 > 0 && c2 >= c1 * c0) ||
           rewrite(min((x + c2) / c0, y) < x / c0 + c1, true, c0 > 0 && c2 <= c1 * c0 - c0) ||
           rewrite(max(y, (x + c2) / c0) < x / c0 + c1, false, c0 > 0 && c2 >= c1 * c0) ||
           rewrite(min(y, (x + c2) / c0) < x / c0 + c1, true, c0 > 0 && c2 <= c1 * c0 - c0)) ||

          // Same as above with c1 = 0 and the predicates and redundant cases simplified accordingly.
          EVAL_IN_LAMBDA  //
          (rewrite(x / c0 < min((x + c2) / c0, y), false, c0 > 0 && c2 < 0) ||
           rewrite(x / c0 < max((x + c2) / c0, y), true, c0 > 0 && c0 <= c2) ||
           rewrite(x / c0 < min(y, (x + c2) / c0), false, c0 > 0 && c2 < 0) ||
           rewrite(x / c0 < max(y, (x + c2) / c0), true, c0 > 0 && c0 <= c2) ||
           rewrite(max((x + c2) / c0, y) < x / c0, false, c0 > 0 && c2 >= 0) ||
           rewrite(min((x + c2) / c0, y) < x / c0, true, c0 > 0 && c2 + c0 <= 0) ||
           rewrite(max(y, (x + c2) / c0) < x / c0, false, c0 > 0 && c2 >= 0) ||
           rewrite(min(y, (x + c2) / c0) < x / c0, true, c0 > 0 && c2 + c0 <= 0) ||

           rewrite(((max(x, (y * c0) + c1) + c2) / c0) < y, ((x + c2) / c0) < y, c0 > 0 && (c1 + c2) < 0) ||
           rewrite(((max(x, (y * c0) + c1) + c2) / c0) < y, false, c0 > 0 && (c1 + c2) >= 0) ||
           rewrite(((max(x, y * c0) + c1) / c0) < y, ((x + c1) / c0) < y, c0 > 0 && c1 < 0) ||
           rewrite(((max(x, y * c0) + c1) / c0) < y, false, c0 > 0 && c1 >= 0) ||
           rewrite(((max((x * c0) + c1, y) + c2) / c0) < x, ((y + c2) / c0) < x, c0 > 0 && (c1 + c2) < 0) ||
           rewrite(((max((x * c0) + c1, y) + c2) / c0) < x, false, c0 > 0 && (c1 + c2) >= 0) ||
           rewrite(((max(x * c0, y) + c1) / c0) < x, ((y + c1) / c0) < x, c0 > 0 && c1 < 0) ||
           rewrite(((max(x * c0, y) + c1) / c0) < x, false, c0 > 0 && c1 >= 0) ||
           rewrite((max(x, (y * c0) + c1) / c0) < y, (x / c0) < y, c0 > 0 && c1 < 0) ||
           rewrite((max(x, (y * c0) + c1) / c0) < y, false, c0 > 0 && c1 >= 0) ||
           rewrite((max(x, y * c0) / c0) < y, false, c0 > 0) ||
           rewrite((max((x * c0) + c1, y) / c0) < x, (y / c0) < x, c0 > 0 && c1 < 0) ||
           rewrite((max((x * c0) + c1, y) / c0) < x, false, c0 > 0 && c1 >= 0) ||
           rewrite((max(x * c0, y) / c0) < x, false, c0 > 0)) ||

          EVAL_IN_LAMBDA  //
          (rewrite(((min(x, (y * c0) + c1) + c2) / c0) < y, true, c0 > 0 && (c1 + c2) < 0) ||
           rewrite(((min(x, (y * c0) + c1) + c2) / c0) < y, ((x + c2) / c0) < y, c0 > 0 && (c1 + c2) >= 0) ||
           rewrite(((min(x, y * c0) + c1) / c0) < y, true, c0 > 0 && c1 < 0) ||
           rewrite(((min(x, y * c0) + c1) / c0) < y, ((x + c1) / c0) < y, c0 > 0 && c1 >= 0) ||
           rewrite(((min((x * c0) + c1, y) + c2) / c0) < x, true, c0 > 0 && (c1 + c2) < 0) ||
           rewrite(((min((x * c0) + c1, y) + c2) / c0) < x, ((y + c2) / c0) < x, c0 > 0 && (c1 + c2) >= 0) ||
           rewrite(((min(x * c0, y) + c1) / c0) < x, true, c0 > 0 && c1 < 0) ||
           rewrite(((min(x * c0, y) + c1) / c0) < x, ((y + c1) / c0) < x, c0 > 0 && c1 >= 0) ||
           rewrite((min(x, (y * c0) + c1) / c0) < y, true, c0 > 0 && c1 < 0) ||
           rewrite((min(x, (y * c0) + c1) / c0) < y, (x / c0) < y, c0 > 0 && c1 >= 0) ||
           rewrite((min(x, y * c0) / c0) < y, (x / c0) < y, c0 > 0) ||
           rewrite((min((x * c0) + c1, y) / c0) < x, true, c0 > 0 && c1 < 0) ||
           rewrite((min((x * c0) + c1, y) / c0) < x, (y / c0) < x, c0 > 0 && c1 >= 0) ||
           rewrite((min(x * c0, y) / c0) < x, (y / c0) < x, c0 > 0)) ||

          // Comparison of two mins/maxes that don't cancel when subtracted
          EVAL_IN_LAMBDA  //
          (rewrite(min(x, c0) < min(x, c1), false, c0 >= c1) ||
           rewrite(min(x, c0) < min(x, c1) + c2, false, c0 >= c1 + c2 && c2 <= 0) ||
           rewrite(max(x, c0) < max(x, c1), false, c0 >= c1) ||
           rewrite(max(x, c0) < max(x, c1) + c2, false, c0 >= c1 + c2 && c2 <= 0) ||

           // Comparison of aligned ramps can simplify to a comparison of the base
           rewrite(ramp(x * c3 + c2, c1, lanes) < broadcast(z * c0, lanes),
                   broadcast(x * fold(c3 / c0) + fold(c2 / c0) < z, lanes),
                   (c0 > 0 && (c3 % c0 == 0) &&
                    (c2 % c0) + c1 * (lanes - 1) < c0 &&
                    (c2 % c0) + c1 * (lanes - 1) >= 0)) ||
           // c2 = 0
           rewrite(ramp(x * c3, c1, lanes) < broadcast(z * c0, lanes),
                   broadcast(x * fold(c3 / c0) < z, lanes),
                   c0 > 0 && (c3 % c0 == 0) &&
                       c1 * (lanes - 1) < c0 &&
                       c1 * (lanes - 1) >= 0))))) {
        return mutate(rewrite.result, info);
    }

    if (a.same_as(op->a) && b.same_as(op->b)) {
        return op;
    } else {
        return LT::make(a, b);
    }
}

// The other comparison operators redirect to the less-than operator
Expr Simplify::visit(const LE *op, ExprInfo *info) {
    Expr mutated = mutate(!(op->b < op->a), info);
    if (const LE *le = mutated.as<LE>()) {
        if (le->a.same_as(op->a) && le->b.same_as(op->b)) {
            return op;
        }
    }
    return mutated;
}

Expr Simplify::visit(const GT *op, ExprInfo *info) {
    return mutate(op->b < op->a, info);
}

Expr Simplify::visit(const GE *op, ExprInfo *info) {
    return mutate(!(op->a < op->b), info);
}

}  // namespace Internal
}  // namespace Halide
