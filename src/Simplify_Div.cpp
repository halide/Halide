#include "Simplify_Internal.h"

namespace Halide {
namespace Internal {

Expr Simplify::visit(const Div *op, ExprInfo *info) {
    ExprInfo a_info, b_info;
    Expr a = mutate(op->a, &a_info);
    Expr b = mutate(op->b, &b_info);

    ExprInfo div_info;

    if (op->type.is_int_or_uint()) {
        // ConstantInterval division is integer division, so we can't use
        // this code path for floats.
        div_info.bounds = a_info.bounds / b_info.bounds;
        div_info.alignment = a_info.alignment / b_info.alignment;
        div_info.cast_to(op->type);
        div_info.trim_bounds_using_alignment();

        // Bounded numerator divided by constantish bounded denominator can
        // sometimes collapse things to a constant at this point. This
        // mostly happens when the denominator is a constant and the
        // numerator span is small (e.g. [23, 29]/10 = 2), but there are
        // also cases with a bounded denominator (e.g. [5, 7]/[4, 5] = 1).
        if (div_info.bounds.is_single_point()) {
            if (op->type.can_represent(div_info.bounds.min)) {
                return make_const(op->type, div_info.bounds.min, info);
            } else {
                // Even though this is 'no-overflow-int', if the result
                // we calculate can't fit into the destination type,
                // we're better off returning an overflow condition than
                // a known-wrong value. (Note that no_overflow_int() should
                // only be true for signed integers.)
                internal_assert(no_overflow_int(op->type)) << op->type << " " << div_info.bounds;
                clear_expr_info(info);
                return make_signed_integer_overflow(op->type);
            }
        }
    } else {
        // TODO: Tracking constant integer bounds of floating point values isn't
        // so useful right now, but if we want integer bounds for floating point
        // division later, here's the place to put it. Just leave div_info empty
        // for now (i.e. nothing is known).
    }

    if (info) {
        *info = div_info;
    }

    bool denominator_non_zero =
        (no_overflow_int(op->type) &&
         (!b_info.bounds.contains(0) ||
          b_info.alignment.remainder != 0));

    int lanes = op->type.lanes();

    auto rewrite = IRMatcher::rewriter(IRMatcher::div(a, b), op->type, this);

    if (rewrite(IRMatcher::Overflow() / x, a) ||
        rewrite(x / IRMatcher::Overflow(), b) ||
        rewrite(x / 1, a) ||
        rewrite(0 / x, a) ||
        false) {
        if (info) {
            if (rewrite.result.same_as(a)) {
                info->intersect(a_info);
            } else {
                internal_assert(rewrite.result.same_as(b));
                info->intersect(b_info);
            }
        }
        return rewrite.result;
    }

    int64_t a_mod = a_info.alignment.modulus;
    int64_t a_rem = a_info.alignment.remainder;
    bool a_alignment_usable = (a_mod > 0 && op->type.can_represent(a_rem));

    if (EVAL_IN_LAMBDA  //
        (rewrite(c0 / c1, fold(c0 / c1)) ||
         (!op->type.is_float() && rewrite(x / 0, 0)) ||
         (!op->type.is_float() && denominator_non_zero && rewrite(x / x, 1)) ||
         rewrite(broadcast(x, c0) / broadcast(y, c0), broadcast(x / y, c0)) ||
         rewrite(select(x, c0, c1) / c2, select(x, fold(c0 / c2), fold(c1 / c2))) ||
         (!op->type.is_float() &&
          rewrite(x / x, select(x == 0, 0, 1))) ||

         // Facts learned higher up may say which side of a max or min
         // survives the division. Test them before the rewrites below, which
         // would destroy the form.
         //
         // For c0 > 0 and floor division, x >= y/c0 iff c0*x - y >= 1 - c0,
         // and x <= y/c0 iff c0*x - y <= 0. The c0 on x isn't in x's own IR,
         // so linear_{min,max}_diff take it explicitly. Learning peels
         // divisions too, so a fact spelled either way round (c0*x < y or
         // x < y/c0) is stored in the multiplied-out form asked for here.
         // Unlike can_prove this only looks facts up, never building an Expr
         // and so never recursing back into the simplifier.
         (no_overflow(op->type) && has_facts() &&
          (rewrite(max(x * c0, y) / c0, x, c0 > 0 && linear_min_diff(x, c0, y, 1) >= fold(1 - c0)) ||
           rewrite(max(y, x * c0) / c0, x, c0 > 0 && linear_min_diff(x, c0, y, 1) >= fold(1 - c0)) ||
           rewrite(min(x * c0, y) / c0, x, c0 > 0 && linear_max_diff(x, c0, y, 1) <= 0) ||
           rewrite(min(y, x * c0) / c0, x, c0 > 0 && linear_max_diff(x, c0, y, 1) <= 0) ||
           false))) ||

        (no_overflow(op->type) &&
         (                   // Fold repeated division
             EVAL_IN_LAMBDA  //
             (rewrite((x / c0) / c2, x / fold(c0 * c2), c0 > 0 && c2 > 0 && !overflows(c0 * c2)) ||
              rewrite((x / c0 + c1) / c2, (x + fold(c1 * c0)) / fold(c0 * c2), c0 > 0 && c2 > 0 && !overflows(c0 * c2) && !overflows(c0 * c1)) ||
              rewrite((x * c0) / c1, x / fold(c1 / c0), c1 % c0 == 0 && c0 > 0) ||
              // Pull out terms that are a multiple of the denominator
              rewrite((x * c0) / c1, x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0) ||
              rewrite(min((x * c0), c1) / c2, min(x * fold(c0 / c2), fold(c1 / c2)), c0 % c2 == 0 && c2 > 0) ||
              rewrite(max((x * c0), c1) / c2, max(x * fold(c0 / c2), fold(c1 / c2)), c0 % c2 == 0 && c2 > 0) ||

              rewrite((x * c0 + y) / c1, y / c1 + x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0) ||
              rewrite((x * c0 - y) / c0, x + (0 - y) / c0, c0 != 0 && !const_sub_overflows(0, y)) ||
              rewrite((x * c1 - y) / c0, (0 - y) / c0 - x, c0 != 0 && c0 + c1 == 0 && !const_sub_overflows(0, y)) ||
              rewrite((y + x * c0) / c1, y / c1 + x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0) ||
              rewrite((y - x * c0) / c1, y / c1 - x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0) ||

              (!op->type.is_float() &&
               (rewrite((x * c0 + y) / c1, x / fold(c1 / c0), c0 > 0 && c1 % c0 == 0 && in_range(y, 0, c0)) ||
                rewrite((y + x * c0) / c1, x / fold(c1 / c0), c0 > 0 && c1 % c0 == 0 && in_range(y, 0, c0)))) ||

              rewrite(((x * c0 + y) + z) / c1, (y + z) / c1 + x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_add_overflows(y, z)) ||
              rewrite(((x * c0 - y) + z) / c1, (z - y) / c1 + x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_sub_overflows(z, y)) ||
              rewrite(((x * c0 + y) - z) / c1, (y - z) / c1 + x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_sub_overflows(y, z)) ||
              rewrite(((x * c0 - y) - z) / c0, x + (0 - y - z) / c0, c0 != 0 && !const_sub_overflows(0, y) && !const_add_overflows(y, z)) ||
              rewrite(((x * c1 - y) - z) / c0, (0 - y - z) / c0 - x, c0 != 0 && c0 + c1 == 0 && !const_sub_overflows(0, y) && !const_add_overflows(y, z)) ||

              rewrite(((y + x * c0) + z) / c1, (y + z) / c1 + x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_add_overflows(y, z)) ||
              rewrite(((y + x * c0) - z) / c1, (y - z) / c1 + x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_sub_overflows(y, z)) ||
              rewrite(((y - x * c0) - z) / c1, (y - z) / c1 - x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_sub_overflows(y, z)) ||
              rewrite(((y - x * c0) + z) / c1, (y + z) / c1 - x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_add_overflows(y, z)) ||

              rewrite((z + (x * c0 + y)) / c1, (z + y) / c1 + x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_add_overflows(z, y)) ||
              rewrite((z + (x * c0 - y)) / c1, (z - y) / c1 + x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_sub_overflows(z, y)) ||
              rewrite((z - (x * c0 - y)) / c1, (z + y) / c1 - x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_add_overflows(z, y)) ||
              rewrite((z - (x * c0 + y)) / c1, (z - y) / c1 + x * fold(-c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_sub_overflows(z, y)) ||

              rewrite((z + (y + x * c0)) / c1, (z + y) / c1 + x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_add_overflows(z, y)) ||
              rewrite((z - (y + x * c0)) / c1, (z - y) / c1 + x * fold(-c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_sub_overflows(z, y)) ||
              rewrite((z + (y - x * c0)) / c1, (z + y) / c1 - x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_add_overflows(z, y)) ||
              rewrite((z - (y - x * c0)) / c1, (z - y) / c1 + x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_sub_overflows(z, y))) ||

             // For the next depth, stick to addition
             EVAL_IN_LAMBDA  //
             (rewrite((((x * c0 + y) + z) + w) / c1, (y + z + w) / c1 + x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_add_overflows(y, z) && !const_add_overflows(z, w) && !const_add_overflows(y, w)) ||
              rewrite((((y + x * c0) + z) + w) / c1, (y + z + w) / c1 + x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_add_overflows(y, z) && !const_add_overflows(z, w) && !const_add_overflows(y, w)) ||
              rewrite(((z + (x * c0 + y)) + w) / c1, (y + z + w) / c1 + x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_add_overflows(y, z) && !const_add_overflows(z, w) && !const_add_overflows(y, w)) ||
              rewrite(((z + (y + x * c0)) + w) / c1, (y + z + w) / c1 + x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_add_overflows(y, z) && !const_add_overflows(z, w) && !const_add_overflows(y, w)) ||
              rewrite((w + ((x * c0 + y) + z)) / c1, (y + z + w) / c1 + x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_add_overflows(y, z) && !const_add_overflows(z, w) && !const_add_overflows(y, w)) ||
              rewrite((w + ((y + x * c0) + z)) / c1, (y + z + w) / c1 + x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_add_overflows(y, z) && !const_add_overflows(z, w) && !const_add_overflows(y, w)) ||
              rewrite((w + (z + (x * c0 + y))) / c1, (y + z + w) / c1 + x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_add_overflows(y, z) && !const_add_overflows(z, w) && !const_add_overflows(y, w)) ||
              rewrite((w + (z + (y + x * c0))) / c1, (y + z + w) / c1 + x * fold(c0 / c1), c0 % c1 == 0 && c1 > 0 && !const_add_overflows(y, z) && !const_add_overflows(z, w) && !const_add_overflows(y, w)) ||

              rewrite(((0 - x) - x) / 2, -x) ||

              /** In (x + c0) / c1, when can we pull the constant
                  addition out of the numerator? An obvious answer is
                  the constant is a multiple of the denominator, but
                  there are other cases too. The condition for the
                  rewrite to be correct is:

                  (x + c0) / c1 == x / c1 + c2

                  Say we know (x + c0) = a_mod * y + a_rem

                  (a_mod * y + a_rem) / c1 == (a_mod * y + a_rem - c0) / c1 + c2

                  If a_mod % c1 == 0, we can subtract the term in y
                  from both sides and get:

                  a_rem / c1 == (a_rem - c0) / c1 + c2

                  c2 == a_rem / c1 - (a_rem - c0) / c1

                  This is a sufficient and necessary condition for the case when x_mod % c1 == 0.
              */
              (no_overflow_int(op->type) &&
               ((a_alignment_usable &&
                 (rewrite((x + c0) / c1, x / c1 + fold(a_rem / c1 - (a_rem - c0) / c1),
                          c1 != 0 && a_mod % c1 == 0 && !overflows(a_rem / c1 - (a_rem - c0) / c1)) ||

                  /**
                     Now do the same thing for subtraction from a constant.

                     (c0 - x) / c1 == c2 - x / c1

                     where c0 - x == a_mod * y + a_rem

                     So x = c0 - a_mod * y - a_rem

                     (a_mod * y + a_rem) / c1 == c2 - (c0 - a_mod * y - a_rem) / c1

                     If a_mod % c1 == 0, we can pull that term out and cancel it:

                     a_rem / c1 == c2 - (c0 - a_rem) / c1

                     c2 == a_rem / c1 + (c0 - a_rem) / c1

                  */
                  rewrite((c0 - x) / c1, fold(a_rem / c1 + (c0 - a_rem) / c1) - x / c1,
                          c1 != 0 && a_mod % c1 == 0 && !overflows(a_rem / c1 + (c0 - a_rem) / c1)))) ||

                // We can also pull it out when the constant is a
                // multiple of the denominator.
                rewrite((x + c0) / c1, x / c1 + fold(c0 / c1), c1 != 0 && c0 % c1 == 0 && !overflows(c0 / c1)) ||
                rewrite((c0 - x) / c1, fold(c0 / c1) - x / c1, c1 != 0 && (c0 + 1) % c1 == 0 && !overflows(c0 / c1)))) ||

              (denominator_non_zero &&
               (rewrite((x + y) / x, y / x + 1) ||
                rewrite((y + x) / x, y / x + 1) ||
                rewrite((x - y) / x, (-y) / x + 1, !const_sub_overflows(0, y)) ||
                rewrite((y - x) / x, y / x - 1) ||
                rewrite(((x + y) + z) / x, (y + z) / x + 1, !const_add_overflows(y, z)) ||
                rewrite(((y + x) + z) / x, (y + z) / x + 1, !const_add_overflows(y, z)) ||
                rewrite((z + (x + y)) / x, (z + y) / x + 1, !const_add_overflows(z, y)) ||
                rewrite((z + (y + x)) / x, (z + y) / x + 1, !const_add_overflows(z, y)) ||
                rewrite((x * y) / x, y) ||
                rewrite((y * x) / x, y) ||
                rewrite((x * y + z) / x, y + z / x) ||
                rewrite((y * x + z) / x, y + z / x) ||
                rewrite((z + x * y) / x, z / x + y) ||
                rewrite((z + y * x) / x, z / x + y) ||
                rewrite((x * y - z) / x, y + (-z) / x, !const_sub_overflows(0, z)) ||
                rewrite((y * x - z) / x, y + (-z) / x, !const_sub_overflows(0, z)) ||
                rewrite((z - x * y) / x, z / x - y) ||
                rewrite((z - y * x) / x, z / x - y) ||
                false)) ||

              (op->type.is_float() && rewrite(x / c0, x * fold(1 / c0)))))) ||
        (no_overflow_int(op->type) &&
         EVAL_IN_LAMBDA  //
         (rewrite(ramp(x, c0, lanes) / broadcast(c1, lanes), ramp(x / c1, fold(c0 / c1), lanes),
                  c1 != 0 && c0 % c1 == 0 && !overflows(c0 / c1)) ||
          // Every lane gives the same quotient when the base is a multiple of
          // the denominator and the ramp doesn't span far enough to reach the
          // next one. In the affine case the offset just has to leave room
          // within its own multiple for the rest of the ramp.
          rewrite(ramp(x * c1, c0, lanes) / broadcast(c2, lanes),
                  broadcast(x * fold(c1 / c2), lanes),
                  c2 > 0 && c1 % c2 == 0 && c0 >= 0 && c0 * (lanes - 1) < c2) ||
          rewrite(ramp(x * c1 + c5, c0, lanes) / broadcast(c2, lanes),
                  broadcast(x * fold(c1 / c2) + fold(c5 / c2), lanes),
                  c2 > 0 && c1 % c2 == 0 && c0 >= 0 &&
                      c5 % c2 + c0 * (lanes - 1) < c2) ||
          // More generally, every lane gives the same quotient when the ramp
          // stays within one multiple of the denominator. This is the Div
          // twin of Mod's ramp rule, and catches bases whose alignment or
          // bounds are known via modulus_remainder / ExprInfo (e.g. sums of
          // products or aligned variables), which the syntactic rules above
          // can't see.
          rewrite(ramp(x, c0, lanes) / broadcast(c1, lanes),
                  broadcast(x / c1, lanes),
                  (c0 >= 0 && (c0 * (lanes - 1)) / c1 == 0 && (max_mod(x, c1) + c0 * (lanes - 1)) / c1 == 0) ||
                      (c0 < 0 && (c0 * (1 - lanes)) / c1 == 0 && min_mod(x, c1) + c0 * (lanes - 1) >= 0)) ||
          // The rules above require the numerator and the denominator to be
          // vectorized the same way, which they aren't when the numerator is
          // a nested vector. Push the division inwards to line them up.
          rewrite(broadcast(x, c0) / broadcast(y, c1),
                  broadcast(x / broadcast(y, fold(c1 / c0)), c0),
                  c0 < c1 && c1 % c0 == 0) ||
          // The same argument, for a ramp whose lanes are each repeated by an
          // inner broadcast. Repeating a lane doesn't change the set of
          // values, so the span condition is unchanged.
          rewrite(ramp(broadcast(x * c1, c3), broadcast(c0, c3), c4) / broadcast(c2, lanes),
                  broadcast(x * fold(c1 / c2), lanes),
                  c2 > 0 && c1 % c2 == 0 && c0 >= 0 && c0 * (c4 - 1) < c2 &&
                      c3 * c4 == lanes) ||
          rewrite(ramp(broadcast(x * c1 + c5, c3), broadcast(c0, c3), c4) / broadcast(c2, lanes),
                  broadcast(x * fold(c1 / c2) + fold(c5 / c2), lanes),
                  c2 > 0 && c1 % c2 == 0 && c0 >= 0 &&
                      c5 % c2 + c0 * (c4 - 1) < c2 && c3 * c4 == lanes))) ||
        (no_overflow_scalar_int(op->type) &&
         EVAL_IN_LAMBDA  //
         (rewrite(x / -1, -x) ||
          (denominator_non_zero && rewrite(c0 / y, select(y < 0, fold(-c0), c0), c0 == -1)) ||
          rewrite((x * c0 + c1) / c2,
                  (x + fold(c1 / c0)) / fold(c2 / c0),
                  c2 > 0 && c0 > 0 && c2 % c0 == 0) ||
          rewrite((x * c0 + c1) / c2,
                  x * fold(c0 / c2) + fold(c1 / c2),
                  c2 > 0 && c0 % c2 == 0) ||
          // A very specific pattern that comes up in bounds in upsampling code.
          rewrite((x % 2 + c0) / 2, x % 2 + fold(c0 / 2), c0 % 2 == 1) ||
          rewrite((0 - x % 2) / 2, (0 - x % 2)) ||
          false))) {
        return mutate(rewrite.result, info);
    }

    if (a.same_as(op->a) && b.same_as(op->b)) {
        return op;
    } else {
        return Div::make(a, b);
    }
}

}  // namespace Internal
}  // namespace Halide
