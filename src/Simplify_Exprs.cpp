#include "Simplify_Internal.h"

#include <algorithm>
#include <numeric>

#include "MultiRamp.h"

using std::string;

namespace Halide {
namespace Internal {

// Miscellaneous expression visitors that are too small to bother putting in their own files

Expr Simplify::visit(const IntImm *op, ExprInfo *info) {
    if (info) {
        info->bounds = ConstantInterval::single_point(op->value);
        info->alignment = ModulusRemainder(0, op->value);
        info->cast_to(op->type);
    } else {
        clear_expr_info(info);
    }
    return op;
}

Expr Simplify::visit(const UIntImm *op, ExprInfo *info) {
    if (info) {
        // Pretend it's an int constant that has been cast to uint.
        int64_t v = (int64_t)(op->value);
        info->bounds = ConstantInterval::single_point(v);
        info->alignment = ModulusRemainder(0, v);
        // If it's not representable as an int64, this will wrap the alignment appropriately:
        info->cast_to(op->type);
        // Be as informative as we can with bounds for out-of-range uint64s
        if ((int64_t)op->value < 0) {
            info->bounds = ConstantInterval::bounded_below(INT64_MAX);
        }
    } else {
        clear_expr_info(info);
    }
    return op;
}

Expr Simplify::visit(const FloatImm *op, ExprInfo *info) {
    clear_expr_info(info);
    return op;
}

Expr Simplify::visit(const StringImm *op, ExprInfo *info) {
    clear_expr_info(info);
    return op;
}

Expr Simplify::visit(const Broadcast *op, ExprInfo *info) {
    Expr value = mutate(op->value, info);

    const int lanes = op->lanes;

    auto rewrite = IRMatcher::rewriter(IRMatcher::broadcast(value, lanes), op->type, this);
    if (rewrite(broadcast(broadcast(x, c0), lanes), broadcast(x, c0 * lanes)) ||
        rewrite(broadcast(IRMatcher::Overflow(), lanes), IRMatcher::Overflow()) ||
        false) {
        return mutate(rewrite.result, info);
    }

    if (value.same_as(op->value)) {
        return op;
    } else {
        return Broadcast::make(value, op->lanes);
    }
}

Expr Simplify::visit(const VectorReduce *op, ExprInfo *info) {
    Expr value = mutate(op->value, info);

    const int lanes = op->type.lanes();
    const int arg_lanes = op->value.type().lanes();
    const int factor = arg_lanes / lanes;
    if (factor == 1) {
        return value;
    }

    if (info) {
        if (op->type.is_int_or_uint()) {
            switch (op->op) {
            case VectorReduce::Add: {
                // A horizontal add of `factor` lanes is the sum of `factor`
                // (possibly distinct) values each in `info->bounds` with
                // alignment `info->alignment`. Treating it as multiplication by
                // `factor` would be wrong -- that would claim a tighter modulus
                // than we actually have. Instead we add the per-lane alignment to
                // itself `factor` times.
                ModulusRemainder one_lane = info->alignment;
                info->bounds = info->bounds * factor;
                for (int i = 1; i < factor; i++) {
                    info->alignment = info->alignment + one_lane;
                }
                info->cast_to(op->type);
                break;
            }
            case VectorReduce::SaturatingAdd: {
                ConstantInterval unsaturated = info->bounds * factor;
                if (op->type.can_represent(unsaturated)) {
                    ModulusRemainder one_lane = info->alignment;
                    info->bounds = unsaturated;
                    for (int i = 1; i < factor; i++) {
                        info->alignment = info->alignment + one_lane;
                    }
                } else {
                    info->bounds = saturating_cast(op->type, unsaturated);
                    info->alignment = ModulusRemainder{};
                }
                break;
            }
            case VectorReduce::Mul: {
                // A horizontal product of `factor` lanes each with alignment
                // `one_lane` has alignment `one_lane^factor`.
                ModulusRemainder one_lane = info->alignment;
                info->bounds = ConstantInterval{};
                for (int i = 1; i < factor; i++) {
                    info->alignment = info->alignment * one_lane;
                    if (info->alignment.modulus == 1) {
                        break;
                    }
                }
                info->cast_to(op->type);
                info->trim_bounds_using_alignment();
                break;
            }
            case VectorReduce::Min:
            case VectorReduce::Max:
                // Bounds and alignment of the result are just the bounds and alignment of the arg.
                break;
            case VectorReduce::And:
            case VectorReduce::Or:
                // For integer types this is a bitwise operator. Don't try
                // to infer anything for now.
                info->bounds = ConstantInterval{};
                info->alignment = ModulusRemainder{};
                break;
            }
        } else if (op->op != VectorReduce::Min && op->op != VectorReduce::Max) {
            // For non-integer reductions other than Min/Max, the reduced result
            // does not inherit the per-lane bounds of op->value.
            *info = ExprInfo{};
        }
    }

    // We can pull multiplications by a broadcast out of horizontal
    // additions and do the horizontal addition earlier. This means we
    // do the multiplication on a vector with fewer lanes. This
    // approach applies whenever we have a distributive law. We'll
    // exploit the following distributive laws here:
    // - Multiplication distributes over addition
    // - min/max distributes over min/max
    // - and/or distributes over and/or

    // Further, we can collapse min/max/and/or of a broadcast down to
    // a narrower broadcast.

    // TODO: There are other rules we could apply here if they ever
    // come up in practice:
    // - a horizontal min/max/add of a ramp is a different ramp
    // - horizontal add of a broadcast is a broadcast + multiply
    // - horizontal reduce of an shuffle_vectors may be simplifiable to the
    //   underlying op on different shuffle_vectors calls

    switch (op->op) {
    case VectorReduce::Add: {
        auto rewrite = IRMatcher::rewriter(IRMatcher::h_add(value, lanes), op->type, this);
        if (rewrite(h_add(x * broadcast(y, arg_lanes), lanes), h_add(x, lanes) * broadcast(y, lanes)) ||
            rewrite(h_add(broadcast(x, arg_lanes) * y, lanes), h_add(y, lanes) * broadcast(x, lanes)) ||
            rewrite(h_add(broadcast(x, arg_lanes), lanes), broadcast(x * factor, lanes)) ||
            rewrite(h_add(broadcast(x, c0), lanes), broadcast(h_add(x, lanes / c0), c0), lanes % c0 == 0) ||
            rewrite(h_add(broadcast(x, c0), lanes), broadcast(h_add(x, 1) * cast(op->type.element_of(), (c0 / lanes)), lanes), c0 % lanes == 0) ||
            false) {
            return mutate(rewrite.result, info);
        }
        break;
    }
    case VectorReduce::Min: {
        auto rewrite = IRMatcher::rewriter(IRMatcher::h_min(value, lanes), op->type, this);
        if (rewrite(h_min(min(x, broadcast(y, arg_lanes)), lanes), min(h_min(x, lanes), broadcast(y, lanes))) ||
            rewrite(h_min(min(broadcast(x, arg_lanes), y), lanes), min(h_min(y, lanes), broadcast(x, lanes))) ||
            rewrite(h_min(max(x, broadcast(y, arg_lanes)), lanes), max(h_min(x, lanes), broadcast(y, lanes))) ||
            rewrite(h_min(max(broadcast(x, arg_lanes), y), lanes), max(h_min(y, lanes), broadcast(x, lanes))) ||
            rewrite(h_min(broadcast(x, arg_lanes), lanes), broadcast(x, lanes)) ||
            rewrite(h_min(broadcast(x, c0), 1), h_min(x, 1)) ||
            rewrite(h_min(broadcast(x, c0), lanes), broadcast(h_min(x, lanes / c0), c0), lanes % c0 == 0) ||
            rewrite(h_min(broadcast(x, c0), lanes), broadcast(h_min(x, 1), lanes), c0 % lanes == 0) ||
            (no_overflow(op->type) &&
             (rewrite(h_min(ramp(x, y, arg_lanes), 1), x + min(y * (arg_lanes - 1), 0)) ||
              rewrite(h_min(ramp(x, y, arg_lanes), lanes), ramp(x + min(y * (factor - 1), 0), y * factor, lanes)))) ||
            false) {
            return mutate(rewrite.result, info);
        }
        break;
    }
    case VectorReduce::Max: {
        auto rewrite = IRMatcher::rewriter(IRMatcher::h_max(value, lanes), op->type, this);
        if (rewrite(h_max(min(x, broadcast(y, arg_lanes)), lanes), min(h_max(x, lanes), broadcast(y, lanes))) ||
            rewrite(h_max(min(broadcast(x, arg_lanes), y), lanes), min(h_max(y, lanes), broadcast(x, lanes))) ||
            rewrite(h_max(max(x, broadcast(y, arg_lanes)), lanes), max(h_max(x, lanes), broadcast(y, lanes))) ||
            rewrite(h_max(max(broadcast(x, arg_lanes), y), lanes), max(h_max(y, lanes), broadcast(x, lanes))) ||
            rewrite(h_max(broadcast(x, arg_lanes), lanes), broadcast(x, lanes)) ||
            rewrite(h_max(broadcast(x, c0), 1), h_max(x, 1)) ||
            rewrite(h_max(broadcast(x, c0), lanes), broadcast(h_max(x, lanes / c0), c0), lanes % c0 == 0) ||
            rewrite(h_max(broadcast(x, c0), lanes), broadcast(h_max(x, 1), lanes), c0 % lanes == 0) ||
            (no_overflow(op->type) &&
             (rewrite(h_max(ramp(x, y, arg_lanes), 1), x + max(y * (arg_lanes - 1), 0)) ||
              rewrite(h_max(ramp(x, y, arg_lanes), lanes), ramp(x + max(y * (factor - 1), 0), y * factor, lanes)))) ||
            false) {
            return mutate(rewrite.result, info);
        }
        break;
    }
    case VectorReduce::And: {
        // The ramp/broadcast comparison rules below reason about the ramp's
        // endpoints using unbounded arithmetic, so they're only sound when
        // the *compared values'* type has no well-defined overflow. That's
        // not op->type -- the reduction of a comparison is always Bool(),
        // regardless of the operand type -- so pull the operand type out of
        // the comparison itself when there is one.
        auto cmp_operand_type = [&](const Expr &e) -> Type {
            if (const LT *lt = e.as<LT>()) {
                return lt->a.type();
            }
            if (const LE *le = e.as<LE>()) {
                return le->a.type();
            }
            return op->type;
        };
        Type cmp_type = cmp_operand_type(value);
        Type rhs_cmp_type = op->type;
        if (const And *and_op = value.as<And>()) {
            rhs_cmp_type = cmp_operand_type(and_op->b);
        }

        auto rewrite = IRMatcher::rewriter(IRMatcher::h_and(value, lanes), op->type, this);
        if (rewrite(h_and(x || broadcast(y, arg_lanes), lanes), h_and(x, lanes) || broadcast(y, lanes)) ||
            rewrite(h_and(broadcast(x, arg_lanes) || y, lanes), h_and(y, lanes) || broadcast(x, lanes)) ||
            rewrite(h_and(x && broadcast(y, arg_lanes), lanes), h_and(x, lanes) && broadcast(y, lanes)) ||
            rewrite(h_and(broadcast(x, arg_lanes) && y, lanes), h_and(y, lanes) && broadcast(x, lanes)) ||
            rewrite(h_and(broadcast(x, arg_lanes), lanes), broadcast(x, lanes)) ||
            rewrite(h_and(broadcast(x, c0), lanes), broadcast(h_and(x, lanes / c0), c0), lanes % c0 == 0) ||
            rewrite(h_and(broadcast(x, c0), lanes), broadcast(h_and(x, 1), lanes), c0 >= lanes) ||
            (no_overflow(cmp_type) &&
             (rewrite(h_and(ramp(x, y, arg_lanes) < broadcast(z, arg_lanes), 1),
                      x + max(y * (arg_lanes - 1), 0) < z) ||
              rewrite(h_and(ramp(x, y, arg_lanes) <= broadcast(z, arg_lanes), 1),
                      x + max(y * (arg_lanes - 1), 0) <= z) ||
              rewrite(h_and(broadcast(x, arg_lanes) < ramp(y, z, arg_lanes), 1),
                      x < y + min(z * (arg_lanes - 1), 0)) ||
              rewrite(h_and(broadcast(x, arg_lanes) <= ramp(y, z, arg_lanes), 1),
                      x <= y + min(z * (arg_lanes - 1), 0)))) ||

            // Same rules as above, but with a confounding w sub-Expr in the h_and.
            // This lets us peel clauses one by one.
            (no_overflow(rhs_cmp_type) &&
             (rewrite(h_and(w && (ramp(x, y, arg_lanes) < broadcast(z, arg_lanes)), 1),
                      h_and(w, 1) && (x + max(y * (arg_lanes - 1), 0) < z)) ||
              rewrite(h_and(w && (ramp(x, y, arg_lanes) <= broadcast(z, arg_lanes)), 1),
                      h_and(w, 1) && (x + max(y * (arg_lanes - 1), 0) <= z)) ||
              rewrite(h_and(w && (broadcast(x, arg_lanes) < ramp(y, z, arg_lanes)), 1),
                      h_and(w, 1) && (x < y + min(z * (arg_lanes - 1), 0))) ||
              rewrite(h_and(w && (broadcast(x, arg_lanes) <= ramp(y, z, arg_lanes)), 1),
                      h_and(w, 1) && (x <= y + min(z * (arg_lanes - 1), 0))))) ||
            false) {
            return mutate(rewrite.result, info);
        }
        break;
    }
    case VectorReduce::Or: {
        // See the comment in the And case above: op->type is always Bool()
        // here, so the overflow check needs the compared values' type instead.
        Type cmp_type = op->type;
        if (const LT *lt = value.as<LT>()) {
            cmp_type = lt->a.type();
        } else if (const LE *le = value.as<LE>()) {
            cmp_type = le->a.type();
        }

        auto rewrite = IRMatcher::rewriter(IRMatcher::h_or(value, lanes), op->type, this);
        if (rewrite(h_or(x || broadcast(y, arg_lanes), lanes), h_or(x, lanes) || broadcast(y, lanes)) ||
            rewrite(h_or(broadcast(x, arg_lanes) || y, lanes), h_or(y, lanes) || broadcast(x, lanes)) ||
            rewrite(h_or(x && broadcast(y, arg_lanes), lanes), h_or(x, lanes) && broadcast(y, lanes)) ||
            rewrite(h_or(broadcast(x, arg_lanes) && y, lanes), h_or(y, lanes) && broadcast(x, lanes)) ||
            rewrite(h_or(broadcast(x, arg_lanes), lanes), broadcast(x, lanes)) ||
            rewrite(h_or(broadcast(x, c0), lanes), broadcast(h_or(x, lanes / c0), c0), lanes % c0 == 0) ||
            rewrite(h_or(broadcast(x, c0), lanes), broadcast(h_or(x, 1), lanes), c0 >= lanes) ||
            (no_overflow(cmp_type) &&
             // type of arg_lanes is somewhat indeterminate
             (rewrite(h_or(ramp(x, y, arg_lanes) < broadcast(z, arg_lanes), 1),
                      x + min(y * (arg_lanes - 1), 0) < z) ||
              rewrite(h_or(ramp(x, y, arg_lanes) <= broadcast(z, arg_lanes), 1),
                      x + min(y * (arg_lanes - 1), 0) <= z) ||
              rewrite(h_or(broadcast(x, arg_lanes) < ramp(y, z, arg_lanes), 1),
                      x < y + max(z * (arg_lanes - 1), 0)) ||
              rewrite(h_or(broadcast(x, arg_lanes) <= ramp(y, z, arg_lanes), 1),
                      x <= y + max(z * (arg_lanes - 1), 0)))) ||
            false) {
            return mutate(rewrite.result, info);
        }
        break;
    }
    default:
        break;
    }

    if (value.same_as(op->value)) {
        return op;
    } else {
        return VectorReduce::make(op->op, value, op->type.lanes());
    }
}

bool Simplify::known_in_range(const BaseExprNode *e, int64_t lo, int64_t hi) {
    if (e->node_type == IRNodeType::Broadcast) {
        e = ((const Broadcast *)e)->value.get();
    }
    if (e->node_type == IRNodeType::IntImm) {
        const int64_t v = ((const IntImm *)e)->value;
        return lo <= v && v < hi;
    } else if (e->node_type == IRNodeType::Variable) {
        if (const ExprInfo *b = find_bounds_and_alignment_info(((const Variable *)e)->name)) {
            return (b->bounds.min_defined && lo <= b->bounds.min &&
                    b->bounds.max_defined && b->bounds.max < hi);
        }
    }
    return false;
}

Expr Simplify::visit(const Variable *op, ExprInfo *info) {
    if (const ExprInfo *b = find_bounds_and_alignment_info(op->name)) {
        if (info) {
            *info = *b;
        }
        if (b->bounds.is_single_point()) {
            return make_const(op->type, b->bounds.min, info);
        }
    } else if (info && !no_overflow_int(op->type)) {
        info->bounds = ConstantInterval::bounds_of_type(op->type);
    }

    if (auto *v_info = var_info.shallow_find(op->name)) {
        // if replacement is defined, we should substitute it in (unless
        // it's a var that has been hidden by a nested scope).
        if (v_info->replacement.defined()) {
            internal_assert(v_info->replacement.type() == op->type)
                << "Cannot replace variable " << op->name
                << " of type " << op->type
                << " with expression of type " << v_info->replacement.type() << "\n";
            v_info->new_uses++;
            // We want to remutate the replacement, because we may be
            // injecting it into a context where it is known to be a
            // constant (e.g. due to an if).
            return mutate(v_info->replacement, info);
        } else {
            // This expression was not something deemed
            // substitutable - no replacement is defined.
            v_info->old_uses++;
            return op;
        }
    } else {
        // We never encountered a let that defines this var. Must
        // be a uniform. Don't touch it.
        return op;
    }
}

Expr Simplify::visit(const Ramp *op, ExprInfo *info) {
    ExprInfo base_info, stride_info;
    Expr base = mutate(op->base, &base_info);
    Expr stride = mutate(op->stride, &stride_info);
    const int lanes = op->lanes;

    if (info) {
        info->bounds = base_info.bounds + stride_info.bounds * ConstantInterval(0, lanes - 1);
        // A ramp lane is b + l * s. Expanding b into mb * x + rb and s into ms * y + rs, we get:
        //   mb * x + rb + l * (ms * y + rs)
        // = mb * x + ms * l * y + rs * l + rb
        // = gcd(rs, ms, mb) * z + rb
        int64_t m = stride_info.alignment.modulus;
        m = gcd(m, stride_info.alignment.remainder);
        m = gcd(m, base_info.alignment.modulus);
        int64_t r = base_info.alignment.remainder;
        if (m != 0) {
            r = mod_imp(base_info.alignment.remainder, m);
        }
        info->alignment = {m, r};
        info->cast_to(op->type);
        info->trim_bounds_using_alignment();
    }

    // A somewhat torturous way to check if the stride is zero,
    // but it helps to have as many rules as possible written as
    // formal rewrites, so that they can be formally verified,
    // etc.
    auto rewrite = IRMatcher::rewriter(IRMatcher::ramp(base, stride, lanes), op->type, this);
    if (rewrite(ramp(x, 0, lanes), broadcast(x, lanes)) ||
        rewrite(ramp(ramp(x, c0, c2), broadcast(c1, c4), c3),
                ramp(x, c0, c2 * c3),
                // In the multiply below, it's important c0 is on the
                // right. When folding constants, binary ops take their type
                // from the RHS. c2 is an int64 lane count but c0 has the type
                // we want for the comparison.
                c1 == c2 * c0) ||

        false) {
        return mutate(rewrite.result, info);
    }

    if (base.same_as(op->base) &&
        stride.same_as(op->stride)) {
        return op;
    } else {
        return Ramp::make(base, stride, op->lanes);
    }
}

Expr Simplify::visit(const Load *op, ExprInfo *info) {
    found_buffer_reference(op->name);

    if (info) {
        info->bounds = ConstantInterval::bounds_of_type(op->type);
    }

    Expr predicate = mutate(op->predicate, nullptr);

    ExprInfo index_info;
    Expr index = mutate(op->index, &index_info);

    // If an unpredicated load is fully out of bounds, replace it with an
    // unreachable intrinsic.  This should only occur inside branches that make
    // the load unreachable, but perhaps the branch was hard to prove constant
    // true or false. This provides an alternative mechanism to simplify these
    // unreachable loads.
    if (is_const_one(op->predicate)) {
        string alloc_extent_name = op->name + ".total_extent_bytes";
        if (const auto *alloc_info = find_bounds_and_alignment_info(alloc_extent_name)) {
            if (index_info.bounds < 0 ||
                index_info.bounds * op->type.bytes() > alloc_info->bounds) {
                in_unreachable = true;
                return unreachable(op->type);
            }
        }
    }

    ExprInfo base_info;
    const Ramp *r_index = index.as<Ramp>();
    if (r_index) {
        mutate(r_index->base, &base_info);
    }

    base_info.alignment = ModulusRemainder::intersect(base_info.alignment, index_info.alignment);

    ModulusRemainder align = ModulusRemainder::intersect(op->alignment, base_info.alignment);
    int A;

    const Broadcast *b_index = index.as<Broadcast>();
    const Shuffle *s_index = index.as<Shuffle>();
    if (is_const_zero(predicate)) {
        // Predicate is always false
        return make_zero(op->type);
    } else if (b_index && is_const_one(predicate)) {
        // Load of a broadcast should be broadcast of the load
        Expr new_index = b_index->value;
        int new_lanes = new_index.type().lanes();
        Expr load = op->with(b_index->value, const_true(new_lanes, nullptr), align);
        return Broadcast::make(load, b_index->lanes);
    } else if (s_index &&
               (s_index->is_concat() ||
                s_index->is_interleave())) {
        // Loads of concats/interleaves should be concats/interleaves of
        // loads. We'll need to slice up the predicate though.
        std::vector<Expr> loaded_vecs;
        for (const Expr &new_index : s_index->vectors) {
            int new_lanes = new_index.type().lanes();
            Expr predicate_slice =
                is_const_one(predicate) ? const_true(new_lanes, nullptr) :
                s_index->is_concat() ?
                                          Shuffle::make_slice(predicate, (int)loaded_vecs.size() * new_lanes, 1, new_lanes) :
                                          Shuffle::make_slice(predicate, (int)loaded_vecs.size(), op->type.lanes() / new_lanes, new_lanes);
            predicate_slice = mutate(predicate_slice, nullptr);

            Expr load = op->with(new_index, predicate_slice, ModulusRemainder{});
            loaded_vecs.emplace_back(std::move(load));
        }
        return Shuffle::make(loaded_vecs, s_index->indices);
    } else if (auto repeat_factor = s_index ? s_index->is_repeat_each_lane() : std::nullopt;
               repeat_factor && is_const_one(predicate)) {
        // A load of a repeat of each lane of an index vector is a repeat of
        // each lane of the load.
        Expr new_index = s_index->vectors[0];
        int new_lanes = new_index.type().lanes();
        Expr load = op->with(new_index, const_true(new_lanes, nullptr), ModulusRemainder{});
        return Shuffle::make_repeat_each_lane(mutate(load, info), *repeat_factor);
    } else if (MultiRamp mr;
               index.type().is_vector() &&
               // Don't do expensive analysis in the common case of a load of a ramp of scalars.
               !(r_index && r_index->base.type().is_scalar()) &&
               // It's a multi-dimensional multiramp.
               is_multiramp(index, Scope<Expr>::empty_scope(), &mr, let_var_alignment()) &&
               mr.dimensions() > 1 &&
               // The innermost stride isn't already one.
               !is_const_one(mr.strides[0]) &&
               // We can successfully rotate a stride one dimension innermost.
               (A = mr.rotate_stride_one_innermost()) > 0) {
        // Rotating the stride one dimension innermost made the load dense, but
        // we must now transpose the predicate to match the transposed index,
        // and inverse-transpose the loaded value to restore the original lane
        // ordering.
        Expr permuted_predicate;
        const Broadcast *b_pred = predicate.as<Broadcast>();
        if (b_pred && b_pred->value.type().is_scalar()) {
            permuted_predicate = predicate;
        } else {
            permuted_predicate = Shuffle::make_transpose(predicate, A);
        }

        Expr permuted_load =
            op->with(mr.to_expr(), permuted_predicate, align);
        int B = op->type.lanes() / A;
        return mutate(Shuffle::make_transpose(permuted_load, B), info);
    } else if (mr.dimensions() >= 1 &&
               is_const_one(mr.strides[0]) &&
               !mr.matches_expr(index)) {
        // The index is a multiramp that is already dense innermost, but it's
        // spelled some other way (e.g. with vector div and mod). Write it as
        // nested ramps, which later become a concat of dense loads (or as a
        // single dense ramp, if it has one dim).
        return op->with(mr.to_expr(), predicate, align);
    } else {
        return op->with(index, predicate, align);
    }
}

}  // namespace Internal
}  // namespace Halide
