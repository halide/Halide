#include "Simplify_Internal.h"

namespace Halide {
namespace Internal {

Expr Simplify::visit(const Add *op, ExprInfo *info) {
    ExprInfo a_info, b_info;
    Expr a = mutate(op->a, &a_info);
    Expr b = mutate(op->b, &b_info);

    if (info) {
        info->bounds = a_info.bounds + b_info.bounds;
        // a + b is the difference (a - (-b)), so the facts can say more about
        // it than the two sides do apart.
        if (has_facts() && no_overflow_int(op->type)) {
            ConstantInterval d = known_linear_difference(a.get(), 1, b.get(), -1);
            if (!info->bounds.intersect_if_nonempty(d)) {
                // The facts contradict the bounds, so this code is unreachable.
                in_unreachable = true;
                return unreachable(op->type);
            }
        }
        info->alignment = a_info.alignment + b_info.alignment;
        info->cast_to(op->type);
        info->trim_bounds_using_alignment();
    }

    // Order commutative operations by node type
    if (should_commute(a, b)) {
        std::swap(a, b);
        std::swap(a_info, b_info);
    }

    // Reassociate/commute Param variables to the right, unless doing so would
    // fold two constants into signed integer overflow.
    auto is_param = [](const Expr &e) {
        const auto *v = e.as<Variable>();
        return v && v->param.defined();
    };
    auto would_const_add_overflow = [&](const Expr &x, const Expr &y) {
        if (!no_overflow_int(op->type)) {
            return false;
        }
        auto cx = as_const_int(x);
        auto cy = as_const_int(y);
        return cx && cy && add_would_overflow(op->type.bits(), *cx, *cy);
    };
    if (!is_param(b) && !is_const(b)) {
        if (const Add *add_a = a.as<Add>()) {
            if (is_param(add_a->a) && !would_const_add_overflow(add_a->b, b)) {
                // (p + x) + y => (x + y) + p
                return mutate((add_a->b + b) + add_a->a, info);
            }
            if (is_param(add_a->b) && !would_const_add_overflow(add_a->a, b)) {
                // (x + p) + y => (x + y) + p
                return mutate((add_a->a + b) + add_a->b, info);
            }
        }
        if (const Add *add_b = b.as<Add>()) {
            if (is_param(add_b->a) && !would_const_add_overflow(a, add_b->b)) {
                // x + (p + y) => (x + y) + p
                return mutate((a + add_b->b) + add_b->a, info);
            }
            if (is_param(add_b->b) && !would_const_add_overflow(a, add_b->a)) {
                // x + (y + p) => (x + y) + p
                return mutate((a + add_b->a) + add_b->b, info);
            }
        }
    }

    auto rewrite = IRMatcher::rewriter(IRMatcher::add(a, b), op->type, this);

    if (rewrite(IRMatcher::Overflow() + x, a) ||
        rewrite(x + IRMatcher::Overflow(), b) ||
        rewrite(x + 0, a) ||
        rewrite(0 + x, b)) {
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

    if (EVAL_IN_LAMBDA  //
        (rewrite(c0 + c1, fold(c0 + c1)) ||
         // Simple linear combinations of one Expr:
         rewrite(x + x, x * 2) ||
         rewrite(x * y + x, x * (y + 1), !const_add_overflows(y, 1)) ||
         rewrite(x + x * y, x * (y + 1), !const_add_overflows(y, 1)) ||
         rewrite(x * y + z * y, (x + z) * y, !const_add_overflows(x, z)) ||
         rewrite(x * y + y * z, (x + z) * y, !const_add_overflows(x, z)) ||
         rewrite(y * x + z * y, y * (x + z), !const_add_overflows(x, z)) ||
         rewrite(y * x + y * z, y * (x + z), !const_add_overflows(x, z)) ||

         rewrite(ramp(x, y, c0) + ramp(z, w, c0), ramp(x + z, y + w, c0),
                 !const_add_overflows(x, z) && !const_add_overflows(y, w)) ||
         rewrite(ramp(x, y, c0) + broadcast(z, c0), ramp(x + z, y, c0),
                 !const_add_overflows(x, z)) ||
         rewrite(broadcast(x, c0) + broadcast(y, c1), broadcast(x + broadcast(y, fold(c1 / c0)), c0), c1 % c0 == 0) ||
         rewrite(broadcast(y, c1) + broadcast(x, c0), broadcast(x + broadcast(y, fold(c1 / c0)), c0), c1 % c0 == 0) ||

         rewrite((x + broadcast(y, c0)) + broadcast(z, c1), x + broadcast(y + broadcast(z, fold(c1 / c0)), c0), c1 % c0 == 0) ||
         rewrite((x + broadcast(z, c1)) + broadcast(y, c0), x + broadcast(y + broadcast(z, fold(c1 / c0)), c0), c1 % c0 == 0) ||
         rewrite((broadcast(y, c0) + x) + broadcast(z, c1), x + broadcast(y + broadcast(z, fold(c1 / c0)), c0), c1 % c0 == 0) ||
         rewrite((broadcast(z, c1) + x) + broadcast(y, c0), x + broadcast(y + broadcast(z, fold(c1 / c0)), c0), c1 % c0 == 0) ||
         rewrite((x - broadcast(y, c0)) + broadcast(z, c1), x + broadcast(broadcast(z, fold(c1 / c0)) - y, c0), c1 % c0 == 0) ||
         rewrite((x - broadcast(z, c1)) + broadcast(y, c0), x + broadcast(y - broadcast(z, fold(c1 / c0)), c0), c1 % c0 == 0) ||
         rewrite((broadcast(y, c0) - x) + broadcast(z, c1), broadcast(y + broadcast(z, fold(c1 / c0)), c0) - x, c1 % c0 == 0) ||
         rewrite((broadcast(z, c1) - x) + broadcast(y, c0), broadcast(y + broadcast(z, fold(c1 / c0)), c0) - x, c1 % c0 == 0) ||
         rewrite(select(x, y, z) + select(x, w, u), select(x, y + w, z + u),
                 !const_add_overflows(y, w) && !const_add_overflows(z, u)) ||
         rewrite(select(x, c0, c1) + c2, select(x, fold(c0 + c2), fold(c1 + c2))) ||
         rewrite(select(x, y + c0, c1) + c2, select(x, y + fold(c0 + c2), fold(c1 + c2))) ||
         rewrite(select(x, c0, z + c1) + c2, select(x, fold(c0 + c2), z + fold(c1 + c2))) ||
         rewrite(select(x, y + c0, z + c1) + c2, select(x, y + fold(c0 + c2), z + fold(c1 + c2))) ||

         rewrite(ramp(broadcast(x, c0), y, c1) + broadcast(z, c2), ramp(broadcast(x + z, c0), y, c1), c2 == c0 * c1) ||
         rewrite(ramp(ramp(x, y, c0), z, c1) + broadcast(w, c2), ramp(ramp(x + w, y, c0), z, c1), c2 == c0 * c1) ||
         rewrite(select(x, y, z) + (select(x, u, v) + w), select(x, y + u, z + v) + w,
                 !const_add_overflows(y, u) && !const_add_overflows(z, v)) ||
         rewrite(select(x, y, z) + (w + select(x, u, v)), select(x, y + u, z + v) + w,
                 !const_add_overflows(y, u) && !const_add_overflows(z, v)) ||
         rewrite(select(x, y, z) + (select(x, u, v) - w), select(x, y + u, z + v) - w,
                 !const_add_overflows(y, u) && !const_add_overflows(z, v)) ||
         rewrite(select(x, y, z) + (w - select(x, u, v)), select(x, y - u, z - v) + w,
                 !const_sub_overflows(y, u) && !const_sub_overflows(z, v)) ||
         rewrite(select(x, c0 - y, c1) + c2, select(x, fold(c0 + c2) - y, fold(c1 + c2))) ||
         rewrite(select(x, y, z + c0) + c1, select(x, y + c1, z), !const_add_overflows(y, c1) && (c0 + c1) == 0) ||
         rewrite(select(x, c0 - y, c1) + c2, fold(c0 + c2) - select(x, y, fold(c0 - c1)))) ||

        EVAL_IN_LAMBDA  //
        (rewrite(x + y * (-1), x - y) ||
         rewrite(x * (-1) + y, y - x) ||

         rewrite((x + c0) + c1, x + fold(c0 + c1)) ||
         rewrite((x + c0) + y, (x + y) + c0, !const_add_overflows(c0, y)) ||
         rewrite(x + (y + c0), (x + y) + c0) ||
         rewrite((c0 - x) + c1, fold(c0 + c1) - x) ||
         rewrite((c0 - x) + y, (y - x) + c0, !const_add_overflows(c0, y)) ||
         (no_overflow(op->type) &&
          rewrite(max(x, y * c0 + z) + (u - y) * c0, max(x - y * c0, z) + u * c0)) ||

         // Collect a repeated term across a nested sum.
         rewrite((x + y) + y, x + y * 2, !const_mul_overflows(y, 2)) ||
         rewrite((y + x) + y, x + y * 2, !const_mul_overflows(y, 2)) ||
         rewrite((x + (y + z)) + z, z * 2 + (x + y), !const_mul_overflows(z, 2) && !const_add_overflows(x, y)) ||
         rewrite((x + (z + y)) + z, z * 2 + (x + y), !const_mul_overflows(z, 2) && !const_add_overflows(x, y)) ||
         rewrite(((y + z) + x) + z, z * 2 + (x + y), !const_mul_overflows(z, 2) && !const_add_overflows(x, y)) ||
         rewrite(((z + y) + x) + z, z * 2 + (x + y), !const_mul_overflows(z, 2) && !const_add_overflows(x, y)) ||

         rewrite((x - y) + y, x) ||
         rewrite(x + (y - x), y) ||

         rewrite(((x - y) + z) + y, x + z, !const_add_overflows(x, z)) ||
         rewrite((z + (x - y)) + y, z + x, !const_add_overflows(z, x)) ||
         rewrite(x + ((y - x) + z), y + z, !const_add_overflows(y, z)) ||
         rewrite(x + (z + (y - x)), z + y, !const_add_overflows(z, y)) ||

         rewrite(x + (c0 - y), (x - y) + c0) ||
         rewrite((x - y) + (y - z), x - z, !const_sub_overflows(x, z)) ||
         rewrite((x - y) + (z - x), z - y, !const_sub_overflows(z, y)) ||

         rewrite((x - y) + (y + z), x + z, !const_add_overflows(x, z)) ||
         rewrite((x - y) + (z + y), x + z, !const_add_overflows(x, z)) ||

         rewrite((x - y) * z + (y * z + w), x * z + w) ||
         rewrite((x - y) * z + (w + y * z), x * z + w) ||
         rewrite((x - y) * z + (y * z - w), x * z - w) ||

         rewrite(x + ((y - x) - z), y - z, !const_sub_overflows(y, z)) ||
         rewrite(((x - y) - z) + y, x - z, !const_sub_overflows(x, z)) ||

         rewrite(x + (y - (x + z)), y - z, !const_sub_overflows(y, z)) ||
         rewrite(x + (y - (z + x)), y - z, !const_sub_overflows(y, z)) ||
         rewrite((x - (y + z)) + y, x - z, !const_sub_overflows(x, z)) ||
         rewrite((x - (y + z)) + z, x - y, !const_sub_overflows(x, y)) ||

         rewrite(x + ((0 - y) - z), x - (y + z), !const_add_overflows(y, z)) ||
         rewrite(((0 - x) - y) + z, z - (x + y), !const_add_overflows(x, y)) ||
         rewrite(((c0 - x) - y) + c1, (fold(c0 + c1) - y) - x) ||

         rewrite((x * y) + (z - (w * x)), z + (x * (y - w)), !const_sub_overflows(y, w)) ||
         rewrite((x * y) + (z - (w * y)), z + (y * (x - w)), !const_sub_overflows(x, w)) ||
         rewrite((x * y) + (z - (x * w)), z + (x * (y - w)), !const_sub_overflows(y, w)) ||
         rewrite((x * y) + (z - (y * w)), z + (y * (x - w)), !const_sub_overflows(x, w)) ||

         // Hoist shuffles. The Shuffle visitor wants to sink
         // extract_elements to the leaves, and those count as degenerate
         // slices, so only hoist shuffles that grab more than one lane.
         rewrite(slice(x, c0, c1, c2) + slice(y, c0, c1, c2), slice(x + y, c0, c1, c2), c2 > 1 && lanes_of(x) == lanes_of(y)) ||
         rewrite(slice(x, c0, c1, c2) + (z + slice(y, c0, c1, c2)), slice(x + y, c0, c1, c2) + z, c2 > 1 && lanes_of(x) == lanes_of(y)) ||
         rewrite(slice(x, c0, c1, c2) + (slice(y, c0, c1, c2) + z), slice(x + y, c0, c1, c2) + z, c2 > 1 && lanes_of(x) == lanes_of(y)) ||
         rewrite(slice(x, c0, c1, c2) + (z - slice(y, c0, c1, c2)), slice(x - y, c0, c1, c2) + z, c2 > 1 && lanes_of(x) == lanes_of(y)) ||
         rewrite(slice(x, c0, c1, c2) + (slice(y, c0, c1, c2) - z), slice(x + y, c0, c1, c2) - z, c2 > 1 && lanes_of(x) == lanes_of(y)) ||
         rewrite(transpose(x, c0) + transpose(y, c0), transpose(x + y, c0))) ||

        (no_overflow(op->type) &&
         EVAL_IN_LAMBDA  //
         (rewrite(x + x * y, x * (y + 1), !const_add_overflows(y, 1)) ||
          rewrite(x + y * x, (y + 1) * x, !const_add_overflows(y, 1)) ||
          rewrite(x * y + x, x * (y + 1), !const_add_overflows(y, 1)) ||
          rewrite(y * x + x, (y + 1) * x, !is_const(x) && !const_add_overflows(y, 1)) ||

          rewrite(x + (x + y) / c0, (fold(c0 + 1) * x + y) / c0, c0 != 0 && !overflows(c0 + 1) && !const_mul_overflows(x, fold(c0 + 1))) ||
          rewrite(x + (y + x) / c0, (fold(c0 + 1) * x + y) / c0, c0 != 0 && !overflows(c0 + 1) && !const_mul_overflows(x, fold(c0 + 1))) ||
          rewrite(x + (y - x) / c0, (fold(c0 - 1) * x + y) / c0, c0 != 0 && !overflows(c0 - 1) && !const_mul_overflows(x, fold(c0 - 1))) ||
          rewrite(x + (x - y) / c0, (fold(c0 + 1) * x - y) / c0, c0 != 0 && !overflows(c0 + 1) && !const_mul_overflows(x, fold(c0 + 1))) ||
          rewrite((x - y) / c0 + x, (fold(c0 + 1) * x - y) / c0, c0 != 0 && !overflows(c0 + 1) && !const_mul_overflows(x, fold(c0 + 1))) ||
          rewrite((y - x) / c0 + x, (y + fold(c0 - 1) * x) / c0, c0 != 0 && !overflows(c0 - 1) && !const_mul_overflows(x, fold(c0 - 1))) ||
          rewrite((x + y) / c0 + x, (fold(c0 + 1) * x + y) / c0, c0 != 0 && !overflows(c0 + 1) && !const_mul_overflows(x, fold(c0 + 1))) ||
          rewrite((y + x) / c0 + x, (y + fold(c0 + 1) * x) / c0, c0 != 0 && !overflows(c0 + 1) && !const_mul_overflows(x, fold(c0 + 1))) ||
          rewrite(min(x, y - z) + z, min(x + z, y), !const_add_overflows(x, z)) ||
          rewrite(min(y - z, x) + z, min(y, x + z), !const_add_overflows(x, z)) ||
          rewrite(min(x, y + c0) + c1, min(x + c1, y), c0 + c1 == 0 && !const_add_overflows(x, c1)) ||
          rewrite(min(y + c0, x) + c1, min(y, x + c1), c0 + c1 == 0 && !const_add_overflows(x, c1)) ||
          rewrite(z + min(x, y - z), min(z + x, y), !const_add_overflows(z, x)) ||
          rewrite(z + min(y - z, x), min(y, z + x), !const_add_overflows(z, x)) ||
          rewrite(z + max(x, y - z), max(z + x, y), !const_add_overflows(z, x)) ||
          rewrite(z + max(y - z, x), max(y, z + x), !const_add_overflows(z, x)) ||
          rewrite(max(x, y - z) + z, max(x + z, y), !const_add_overflows(x, z)) ||
          rewrite(max(y - z, x) + z, max(y, x + z), !const_add_overflows(x, z)) ||
          rewrite(max(x, y + c0) + c1, max(x + c1, y), c0 + c1 == 0 && !const_add_overflows(x, c1)) ||
          rewrite(max(y + c0, x) + c1, max(y, x + c1), c0 + c1 == 0 && !const_add_overflows(x, c1)) ||
          rewrite(max(x, y) + min(x, y), x + y) ||
          rewrite(max(x, y) + min(y, x), x + y) ||

          rewrite(min(x, y + (z * c0)) + (z * c1), min(x + (z * c1), y), (c0 + c1) == 0) ||
          rewrite(min(x, (y * c0) + z) + (y * c1), min(x + (y * c1), z), (c0 + c1) == 0) ||
          rewrite(min(x, y * c0) + (y * c1), min(x + (y * c1), 0), (c0 + c1) == 0) ||
          rewrite(min(x + (y * c0), z) + (y * c1), min((y * c1) + z, x), (c0 + c1) == 0) ||
          rewrite(min((x * c0) + y, z) + (x * c1), min(y, (x * c1) + z), (c0 + c1) == 0) ||
          rewrite(min(x * c0, y) + (x * c1), min((x * c1) + y, 0), (c0 + c1) == 0) ||
          rewrite(max(x, y + (z * c0)) + (z * c1), max(x + (z * c1), y), (c0 + c1) == 0) ||
          rewrite(max(x, (y * c0) + z) + (y * c1), max(x + (y * c1), z), (c0 + c1) == 0) ||
          rewrite(max(x, y * c0) + (y * c1), max(x + (y * c1), 0), (c0 + c1) == 0) ||
          rewrite(max(x + (y * c0), z) + (y * c1), max(x, (y * c1) + z), (c0 + c1) == 0) ||
          rewrite(max((x * c0) + y, z) + (x * c1), max((x * c1) + z, y), (c0 + c1) == 0) ||
          rewrite(max(x * c0, y) + (x * c1), max((x * c1) + y, 0), (c0 + c1) == 0) ||

          false)) ||
        (no_overflow_int(op->type) &&
         EVAL_IN_LAMBDA  //
         (rewrite((x * (y / x)) + (y % x), select(x == 0, 0, y)) ||
          rewrite(((x / y) * y) + (x % y), select(y == 0, 0, x)) ||
          rewrite(w * (z + x / w) + x % w, select(w == 0, 0, z * w + x)) ||
          rewrite((z + x / w) * w + x % w, select(w == 0, 0, z * w + x)) ||
          rewrite(w * (x / w + z) + x % w, select(w == 0, 0, x + z * w)) ||
          rewrite((x / w + z) * w + x % w, select(w == 0, 0, x + z * w)) ||
          rewrite(x % w + (w * (x / w) + z), select(w == 0, 0, x) + z) ||
          rewrite(x % w + ((x / w) * w + z), select(w == 0, 0, x) + z) ||
          rewrite(x % w + (w * (x / w) - z), select(w == 0, 0, x) - z) ||
          rewrite(x % w + ((x / w) * w - z), select(w == 0, 0, x) - z) ||
          rewrite(x % w + (z + w * (x / w)), select(w == 0, 0, x) + z) ||
          rewrite(x % w + (z + (x / w) * w), select(w == 0, 0, x) + z) ||
          rewrite(w * (x / w) + (x % w + z), select(w == 0, 0, x) + z) ||
          rewrite((x / w) * w + (x % w + z), select(w == 0, 0, x) + z) ||
          rewrite(w * (x / w) + (x % w - z), select(w == 0, 0, x) - z) ||
          rewrite((x / w) * w + (x % w - z), select(w == 0, 0, x) - z) ||
          rewrite(w * (x / w) + (z + x % w), select(w == 0, 0, x) + z) ||
          rewrite((x / w) * w + (z + x % w), select(w == 0, 0, x) + z) ||
          rewrite(x / 2 + x % 2, (x + 1) / 2) ||

          rewrite(x + ((c0 - x) / c1) * c1, c0 - ((c0 - x) % c1), c1 > 0) ||
          rewrite(x + ((c0 - x) / c1 + y) * c1, y * c1 - ((c0 - x) % c1) + c0, c1 > 0) ||
          rewrite(x + (y + (c0 - x) / c1) * c1, y * c1 - ((c0 - x) % c1) + c0, c1 > 0) ||

          // Very specific form that shows up with working with aligned_splits:
          rewrite(((c2 - x) / c0) + ((x % c0 + c1) / c0), fold(c2 / c0 + c1 / c0) - (x / c0), c0 > 0 && (c1 + 1) % c0 == 0 && c2 % c0 == 0) ||

          false))) {
        return mutate(rewrite.result, info);
    }

    if (a.same_as(op->a) && b.same_as(op->b)) {
        return op;
    } else {
        return Add::make(a, b);
    }
}

}  // namespace Internal
}  // namespace Halide
