#include "Deinterleave.h"
#include "IROperator.h"
#include "Simplify_Internal.h"

namespace Halide {
namespace Internal {

using std::vector;

Expr Simplify::visit(const Shuffle *op, ExprInfo *info) {
    if (op->is_extract_element()) {
        int index = op->indices[0];
        internal_assert(index >= 0);
        for (const Expr &vector : op->vectors) {
            if (index < vector.type().lanes()) {
                if (vector.as<Variable>()) {
                    // If we try to extract_lane of a variable, we'll just get
                    // the same shuffle back.
                    break;
                } else {
                    Expr new_vec = mutate(vector, nullptr);
                    if (new_vec.as<Variable>()) {
                        break;
                    }
                    if (const Reinterpret *r = new_vec.as<Reinterpret>();
                        r && r->type.bits() != r->value.type().bits()) {
                        break;
                    }
                    if (const Call *c = new_vec.as<Call>();
                        c && !c->is_lanewise()) {
                        break;
                    }
                    return mutate(extract_lane(new_vec, index), info);
                }
            }
            index -= vector.type().lanes();
        }
    }

    // Mutate the vectors
    vector<Expr> new_vectors;
    bool changed = false;
    for (const Expr &vector : op->vectors) {
        ExprInfo v_info;
        Expr new_vector = mutate(vector, &v_info);
        if (!vector.same_as(new_vector)) {
            changed = true;
        }
        if (info) {
            if (new_vectors.empty()) {
                *info = v_info;
            } else {
                info->bounds = ConstantInterval::make_union(info->bounds, v_info.bounds);
                info->alignment = ModulusRemainder::unify(info->alignment, v_info.alignment);
            }
        }
        new_vectors.push_back(new_vector);
    }

    // Try to convert a load with shuffled indices into a
    // shuffle of a dense load.
    if (const Load *first_load = new_vectors[0].as<Load>()) {
        vector<Expr> load_predicates;
        vector<Expr> load_indices;
        bool unpredicated = true;
        for (const Expr &e : new_vectors) {
            const Load *load = e.as<Load>();
            if (load && load->name == first_load->name) {
                load_predicates.push_back(load->predicate);
                load_indices.push_back(load->index);
                unpredicated = unpredicated && is_const_one(load->predicate);
            } else {
                break;
            }
        }

        if (load_indices.size() == new_vectors.size()) {
            Type t = load_indices[0].type().with_lanes(op->indices.size());
            Expr shuffled_index = Shuffle::make(load_indices, op->indices);
            ExprInfo shuffled_index_info;
            shuffled_index = mutate(shuffled_index, &shuffled_index_info);
            if (shuffled_index.as<Ramp>()) {
                ExprInfo base_info;
                if (const Ramp *r = shuffled_index.as<Ramp>()) {
                    mutate(r->base, &base_info);
                }

                ModulusRemainder alignment =
                    ModulusRemainder::intersect(base_info.alignment, shuffled_index_info.alignment);

                Expr shuffled_predicate;
                if (unpredicated) {
                    shuffled_predicate = const_true(t.lanes(), nullptr);
                } else {
                    shuffled_predicate = Shuffle::make(load_predicates, op->indices);
                    shuffled_predicate = mutate(shuffled_predicate, nullptr);
                }
                t = first_load->type;
                t = t.with_lanes(op->indices.size());
                return Load::make(t, first_load->name, shuffled_index, first_load->image,
                                  first_load->param, shuffled_predicate, alignment, first_load->is_streaming);
            }
        }
    }

    // Try to collapse a shuffle of broadcasts into a single
    // broadcast. Note that it doesn't matter what the indices
    // are.
    const Broadcast *b1 = new_vectors[0].as<Broadcast>();
    if (b1 && b1->value.type().is_scalar()) {
        bool can_collapse = true;
        for (size_t i = 1; i < new_vectors.size() && can_collapse; i++) {
            if (const Broadcast *b2 = new_vectors[i].as<Broadcast>();
                b2 && b2->value.type().is_scalar()) {
                Expr check = mutate(b1->value - b2->value, nullptr);
                can_collapse &= is_const_zero(check);
            } else {
                can_collapse = false;
            }
        }
        if (can_collapse) {
            if (op->indices.size() == 1) {
                return b1->value;
            } else {
                return Broadcast::make(b1->value, op->indices.size());
            }
        }
    }

    // An interleave of a vector with itself repeats each lane.
    if (op->is_interleave() &&
        new_vectors.size() > 1 &&
        new_vectors[0].type().lanes() > 1) {
        bool self_interleave = true;
        for (size_t i = 1; i < new_vectors.size() && self_interleave; i++) {
            self_interleave = equal(new_vectors[i], new_vectors[0]);
        }
        if (self_interleave) {
            return Shuffle::make_repeat_each_lane(new_vectors[0], (int)new_vectors.size());
        }
    }

    if (auto transpose_cols = op->is_transpose()) {
        const int cols = *transpose_cols;
        const Shuffle *inner = new_vectors[0].as<Shuffle>();
        if (inner && inner->vectors.size() == 1) {
            const Expr &v = inner->vectors[0];
            // Transposing k copies of a vector gives k copies of each lane.
            if (auto factor = inner->is_broadcast(); factor && cols == v.type().lanes()) {
                return Shuffle::make_repeat_each_lane(v, *factor);
            }
            // Transposing k copies of each lane gives k copies of the vector.
            if (inner->is_repeat_each_lane() == cols) {
                return Shuffle::make_broadcast(v, cols);
            }
        } else if (const Broadcast *b = new_vectors[0].as<Broadcast>();
                   b && b->value.type().is_vector() && cols == b->value.type().lanes()) {
            // A Broadcast node of a vector is equivalent to a broadcast shuffle.
            return Shuffle::make_repeat_each_lane(b->value, b->lanes);
        }
    }

    // A shuffle of a single vector that is itself a shuffle of a single
    // vector, where the two compose to the identity (e.g. two transposes
    // that undo each other), is just that vector.
    if (new_vectors.size() == 1) {
        if (const Shuffle *inner = new_vectors[0].as<Shuffle>();
            inner && inner->vectors.size() == 1 &&
            inner->vectors[0].type().lanes() == op->type.lanes()) {
            bool identity = true;
            for (size_t i = 0; i < op->indices.size() && identity; i++) {
                identity = inner->indices[op->indices[i]] == (int)i;
            }
            if (identity) {
                return inner->vectors[0];
            }
        }
    }

    // Simplify a slice of a broadcast, where the slice lies within a single
    // copy of the value being broadcast, into a slice of that value.
    if (auto slice = op->is_slice(); slice && new_vectors.size() == 1) {
        if (const Broadcast *b = new_vectors[0].as<Broadcast>()) {
            int lanes = b->value.type().lanes();
            int first = op->indices.front(), last = op->indices.back();
            if (first / lanes == last / lanes) {
                return mutate(Shuffle::make_slice(b->value, first % lanes, slice->stride,
                                                  (int)op->indices.size()),
                              info);
            }
        }
    }

    if (op->is_interleave()) {
        int terms = (int)new_vectors.size();

        // Try to collapse an interleave of ramps into a single ramp.
        const Ramp *r = new_vectors[0].as<Ramp>();
        if (r && r->base.type().is_scalar()) {
            bool can_collapse = true;
            Expr new_stride;
            for (size_t i = 1; i < new_vectors.size() && can_collapse; i++) {
                // If we collapse these terms into a single ramp,
                // the new stride is going to be the difference between
                // adjacent terms, and terms * new_stride must equal the
                // original ramp stride.
                Expr diff = mutate(new_vectors[i] - new_vectors[i - 1], nullptr);
                const Broadcast *b = diff.as<Broadcast>();
                if (b && b->value.type().is_scalar()) {
                    if (!new_stride.defined()) {
                        new_stride = b->value;
                    } else if (!equal(b->value, new_stride)) {
                        can_collapse = false;
                        break;
                    }
                    Expr check = mutate(b->value * make_const(b->value.type(), (int64_t)terms, nullptr) - r->stride, nullptr);
                    can_collapse &= is_const_zero(check);
                } else {
                    can_collapse = false;
                }
            }
            if (can_collapse && new_stride.defined()) {
                return mutate(Ramp::make(r->base, new_stride, r->lanes * terms), info);
            }
        }

        // Try to collapse an interleave of slices of vectors from
        // the same vector into a single vector.
        if (const Shuffle *first_shuffle = new_vectors[0].as<Shuffle>()) {
            if (first_shuffle->is_slice()) {
                bool can_collapse = true;
                for (size_t i = 0; i < new_vectors.size() && can_collapse; i++) {
                    const Shuffle *i_shuffle = new_vectors[i].as<Shuffle>();

                    // Check that the current shuffle is a slice...
                    auto i_slice = i_shuffle ? i_shuffle->is_slice() : std::nullopt;
                    if (!i_slice) {
                        can_collapse = false;
                        break;
                    }

                    // ... and that it is a slice in the right place...
                    // If the shuffle is a single element, we don't care what the stride is.
                    if (i_slice->begin != (int)i ||
                        (i_shuffle->indices.size() != 1 && i_slice->stride != terms)) {
                        can_collapse = false;
                        break;
                    }

                    if (i > 0) {
                        // ... and that the vectors being sliced are the same.
                        if (first_shuffle->vectors.size() != i_shuffle->vectors.size()) {
                            can_collapse = false;
                            break;
                        }

                        for (size_t j = 0; j < first_shuffle->vectors.size() && can_collapse; j++) {
                            if (!equal(first_shuffle->vectors[j], i_shuffle->vectors[j])) {
                                can_collapse = false;
                            }
                        }
                    }
                }

                if (can_collapse) {
                    // It's possible the slices didn't use all of the vector, in which case we need to slice it.
                    Expr result = Shuffle::make_concat(first_shuffle->vectors);
                    if (result.type().lanes() != op->type.lanes()) {
                        result = Shuffle::make_slice(result, 0, 1, op->type.lanes());
                    }
                    return result;
                }
            }
        }

        // Try to collapse an interleave of a series of extract_bits into a vector reinterpret.
        if (const Call *extract = new_vectors[0].as<Call>()) {
            if (extract->is_intrinsic(Call::extract_bits) &&
                is_const_zero(extract->args[1])) {
                int n = (int)new_vectors.size();
                Expr base = extract->args[0];
                bool can_collapse = base.type().bits() == n * op->type.bits();
                for (int i = 1; can_collapse && i < n; i++) {
                    const Call *c = new_vectors[i].as<Call>();
                    if (!c ||
                        !(c->is_intrinsic(Call::extract_bits) &&
                          is_const(c->args[1], i * op->type.bits()) &&
                          equal(base, c->args[0]))) {
                        can_collapse = false;
                    }
                }
                if (can_collapse) {
                    return Reinterpret::make(op->type, base);
                }
            }
        }

    } else if (op->is_concat()) {
        // Bypass concat of a single vector (identity shuffle)
        if (new_vectors.size() == 1) {
            return new_vectors[0];
        }

        // Try to collapse a concat of ramps into a single ramp.
        const Ramp *r = new_vectors[0].as<Ramp>();
        if (r && r->base.type().is_scalar()) {
            bool can_collapse = true;
            for (size_t i = 1; i < new_vectors.size() && can_collapse; i++) {
                Expr diff;
                if (new_vectors[i].type().lanes() == new_vectors[i - 1].type().lanes()) {
                    diff = mutate(new_vectors[i] - new_vectors[i - 1], nullptr);
                }

                const Broadcast *b = diff.as<Broadcast>();
                if (b && b->value.type().is_scalar()) {
                    Expr lanes_const = make_const(r->stride.type(), (int64_t)new_vectors[i - 1].type().lanes(), nullptr);
                    Expr check = mutate(b->value - r->stride * lanes_const, nullptr);
                    can_collapse &= is_const_zero(check);
                } else {
                    can_collapse = false;
                }
            }
            if (can_collapse) {
                return mutate(Ramp::make(r->base, r->stride, op->indices.size()), info);
            }
        }

        // Try to collapse a concat of scalars into a ramp.
        if (new_vectors[0].type().is_scalar() && new_vectors[1].type().is_scalar()) {
            bool can_collapse = true;
            Expr stride = mutate(new_vectors[1] - new_vectors[0], nullptr);
            for (size_t i = 1; i < new_vectors.size() && can_collapse; i++) {
                if (!new_vectors[i].type().is_scalar()) {
                    can_collapse = false;
                    break;
                }

                Expr check = mutate(new_vectors[i] - new_vectors[i - 1] - stride, nullptr);
                if (!is_const_zero(check)) {
                    can_collapse = false;
                }
            }

            if (can_collapse) {
                return mutate(Ramp::make(new_vectors[0], stride, op->indices.size()), info);
            }
        }
    }

    // Pull a widening cast outside of a slice
    if (new_vectors.size() == 1 &&
        op->type.lanes() < new_vectors[0].type().lanes()) {
        if (const Cast *cast = new_vectors[0].as<Cast>()) {
            if (cast->type.bits() > cast->value.type().bits()) {
                return mutate(Cast::make(cast->type.with_lanes(op->type.lanes()),
                                         Shuffle::make({cast->value}, op->indices)),
                              info);
            }
        }
    }

    if (auto slice = op->is_slice(); slice && new_vectors.size() == 1) {
        if (const Shuffle *inner_shuffle = new_vectors[0].as<Shuffle>()) {
            // Try to collapse a slice of slice.
            if (auto inner_slice = inner_shuffle->is_slice();
                inner_slice && inner_shuffle->vectors.size() == 1) {
                // Indices of the slice are ramp, so nested slice is a1 * (a2 * x + b2) + b1 =
                // = a1 * a2 * x + a1 * b2 + b1.
                return mutate(Shuffle::make_slice(inner_shuffle->vectors[0],
                                                  slice->begin * inner_slice->stride + inner_slice->begin,
                                                  slice->stride * inner_slice->stride,
                                                  op->indices.size()),
                              info);
            }
            // Check if we really need to concat all vectors before slicing.
            if (inner_shuffle->is_concat()) {
                int slice_min = op->indices.front();
                int slice_max = op->indices.back();
                int concat_index = 0;
                int new_slice_start = -1;
                vector<Expr> new_concat_vectors;
                for (const auto &v : inner_shuffle->vectors) {
                    // Check if current concat vector overlaps with slice.
                    // Standard interval overlap: [a, b] and [c, d] overlap
                    // iff a <= d && c <= b.
                    int v_start = concat_index;
                    int v_end = concat_index + v.type().lanes() - 1;
                    if (v_start <= slice_max && slice_min <= v_end) {
                        if (new_slice_start < 0) {
                            new_slice_start = concat_index;
                        }
                        new_concat_vectors.push_back(v);
                    }

                    concat_index += v.type().lanes();
                }
                if (new_concat_vectors.size() < inner_shuffle->vectors.size()) {
                    return mutate(Shuffle::make_slice(Shuffle::make_concat(new_concat_vectors),
                                                      slice->begin - new_slice_start,
                                                      slice->stride, op->indices.size()),
                                  info);
                }
            }
        }
    }

    if (!changed) {
        return op;
    } else {
        return Shuffle::make(new_vectors, op->indices);
    }
}

}  // namespace Internal
}  // namespace Halide
