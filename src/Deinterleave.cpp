#include "Deinterleave.h"

#include <algorithm>
#include <utility>

#include "CSE.h"
#include "Debug.h"
#include "FlattenNestedRamps.h"
#include "IREquality.h"
#include "IRMutator.h"
#include "IROperator.h"
#include "IRPrinter.h"
#include "ModulusRemainder.h"
#include "Scope.h"
#include "Simplify.h"
#include "Substitute.h"

namespace Halide {
namespace Internal {

namespace {

class StoreCollector : public IRMutator {
public:
    const std::string store_name;
    const int store_stride, max_stores;
    std::vector<std::pair<std::string, Expr>> &let_stmts;
    std::vector<Stmt> &stores;

    StoreCollector(const std::string &name, int stride, int ms,
                   std::vector<std::pair<std::string, Expr>> &lets,
                   std::vector<Stmt> &ss)
        : store_name(name), store_stride(stride), max_stores(ms),
          let_stmts(lets), stores(ss) {
    }

private:
    using IRMutator::mutate;
    using IRMutator::visit;

    // Once we stop collecting, leave everything else untouched.
    Expr mutate(const Expr &e) override {
        return collecting ? IRMutator::mutate(e) : e;
    }

    Stmt mutate(const Stmt &s) override {
        return collecting ? IRMutator::mutate(s) : s;
    }

    // Don't enter any inner constructs for which it's not safe to pull out stores.
    Stmt visit(const For *op) override {
        collecting = false;
        return op;
    }
    Stmt visit(const IfThenElse *op) override {
        collecting = false;
        return op;
    }
    Stmt visit(const ProducerConsumer *op) override {
        collecting = false;
        return op;
    }
    Stmt visit(const Allocate *op) override {
        collecting = false;
        return op;
    }
    Stmt visit(const Realize *op) override {
        collecting = false;
        return op;
    }

    bool collecting = true;
    // These are lets that we've encountered since the last collected
    // store. If we collect another store, these "potential" lets
    // become lets used by the collected stores.
    std::vector<std::pair<std::string, Expr>> potential_lets;

    Expr visit(const Load *op) override {
        // If we hit a load from the buffer we're trying to collect
        // stores for, stop collecting to avoid reordering loads and
        // stores from the same buffer.
        if (op->name == store_name) {
            collecting = false;
            return op;
        } else {
            return IRMutator::visit(op);
        }
    }

    Stmt visit(const Store *op) override {
        if (stores.size() >= (size_t)max_stores) {
            // Already have enough stores.
            collecting = false;
            return op;
        }

        // Make sure this Store doesn't do anything that causes us to
        // stop collecting.
        Stmt stmt = IRMutator::visit(op);
        if (!collecting) {
            return stmt;
        }

        if (op->name != store_name) {
            // Not a store to the buffer we're looking for.
            return stmt;
        }

        const Ramp *r = op->index.as<Ramp>();
        if (!r || !is_const(r->stride, store_stride)) {
            // Store doesn't store to the ramp we're looking
            // for. Can't interleave it. Since we don't want to
            // reorder stores, stop collecting.
            collecting = false;
            return stmt;
        }

        // This store is good, collect it and replace with a no-op.
        stores.emplace_back(op);

        // Because we collected this store, we need to save the
        // potential lets since the last collected store.
        let_stmts.insert(let_stmts.end(), potential_lets.begin(), potential_lets.end());
        potential_lets.clear();
        return Evaluate::make(0);
    }

    Expr visit(const Call *op) override {
        if (!op->is_pure()) {
            // Avoid reordering calls to impure functions
            collecting = false;
            return op;
        } else {
            return IRMutator::visit(op);
        }
    }

    Stmt visit(const LetStmt *op) override {
        potential_lets.emplace_back(op->name, op->value);
        return IRMutator::visit(op);
    }
};

Stmt collect_strided_stores(const Stmt &stmt, const std::string &name, int stride, int max_stores,
                            std::vector<std::pair<std::string, Expr>> &lets,
                            std::vector<Stmt> &stores) {

    return StoreCollector(name, stride, max_stores, lets, stores)(stmt);
}

// The name of the let holding every lane_stride'th lane of the vector let
// 'name', starting at starting_lane.
std::string split_let_name(const std::string &name, int starting_lane, int lane_stride) {
    return name + ".lanes_" + std::to_string(starting_lane) + "_of_" + std::to_string(lane_stride);
}

class Deinterleaver : public IRGraphMutator {
public:
    Deinterleaver(std::vector<int> lanes, const Scope<> &lets)
        : lanes(std::move(lanes)),
          new_lanes((int)this->lanes.size()),
          external_lets(lets) {
        init_lane_properties();
    }

    Deinterleaver(int starting_lane, int lane_stride, int new_lanes, const Scope<> &lets)
        : new_lanes(new_lanes),
          external_lets(lets) {
        lanes.reserve(new_lanes);
        for (int i = 0; i < new_lanes; i++) {
            lanes.push_back(starting_lane + i * lane_stride);
        }
        init_lane_properties();
    }

private:
    std::vector<int> lanes;
    int new_lanes;
    bool is_regular_slice = false;
    int starting_lane = 0;
    int lane_stride = 0;
    bool has_duplicates = false;

    // Vector lets which also have split versions named by split_let_name
    const Scope<> &external_lets;

    void init_lane_properties() {
        internal_assert(!lanes.empty());
        starting_lane = lanes[0];
        if (new_lanes == 1) {
            is_regular_slice = true;
            lane_stride = 0;
            has_duplicates = false;
            return;
        }
        lane_stride = lanes[1] - lanes[0];
        is_regular_slice = true;
        for (int i = 2; i < new_lanes; i++) {
            if (lanes[i] - lanes[i - 1] != lane_stride) {
                is_regular_slice = false;
                break;
            }
        }
        if (is_regular_slice) {
            has_duplicates = (lane_stride == 0);
        } else {
            std::vector<int> sorted = lanes;
            std::sort(sorted.begin(), sorted.end());
            has_duplicates = std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end();
        }
    }

    bool is_identity_for(int input_lanes) const {
        if (new_lanes != input_lanes) {
            return false;
        }
        for (int i = 0; i < input_lanes; i++) {
            if (lanes[i] != i) {
                return false;
            }
        }
        return true;
    }

    Expr make_shuffle(const Expr &e) const {
        if (is_identity_for(e.type().lanes())) {
            return e;
        }
        return Shuffle::make({e}, lanes);
    }

    using IRGraphMutator::mutate;
    using IRMutator::visit;

    Expr mutate(const Expr &e) override {
        // Scalars are the same in every lane.
        if (!e.defined() || e.type().is_scalar()) {
            return e;
        }
        if (is_identity_for(e.type().lanes()) && !e.as<Shuffle>()) {
            return e;
        }
        return IRGraphMutator::mutate(e);
    }

    Expr visit(const VectorReduce *op) override {
        std::vector<int> input_lanes;
        int factor = op->value.type().lanes() / op->type.lanes();
        input_lanes.reserve(lanes.size() * factor);
        for (int l : lanes) {
            for (int j = 0; j < factor; j++) {
                input_lanes.push_back(l * factor + j);
            }
        }
        Expr in = Shuffle::make({op->value}, input_lanes);
        return VectorReduce::make(op->op, in, new_lanes);
    }

    Expr visit(const Broadcast *op) override {
        int v_lanes = op->value.type().lanes();
        if (v_lanes == 1) {
            return new_lanes == 1 ? op->value : Broadcast::make(op->value, new_lanes);
        }
        std::vector<int> sub_lanes;
        sub_lanes.reserve(lanes.size());
        for (int l : lanes) {
            sub_lanes.push_back(l % v_lanes);
        }
        return Deinterleaver(std::move(sub_lanes), external_lets)(op->value);
    }

    Expr visit(const Load *op) override {
        Expr new_index = mutate(op->index);
        Expr new_predicate = mutate(op->predicate);

        auto make_sub_load = [&](const Expr &idx, const Expr &pred, ModulusRemainder align) -> Expr {
            if (const Broadcast *b = idx.as<Broadcast>();
                b && b->value.type().is_scalar() && is_const_one(pred)) {
                Expr scalar = Load::make(op->type.element_of(), op->name, b->value,
                                         op->image, op->param, const_true(), align, op->is_streaming);
                return Broadcast::make(scalar, b->lanes);
            }
            Type t = op->type.with_lanes(idx.type().lanes());
            return Load::make(t, op->name, idx, op->image, op->param, pred, align, op->is_streaming);
        };

        if (const Shuffle *s = new_index.as<Shuffle>();
            s && is_const_one(new_predicate)) {
            // Only push the Load inside the Shuffle if every lane of every
            // input vector is referenced in s->indices, so we never load
            // unreferenced (potentially out-of-bounds) lanes.
            int total_in_lanes = 0;
            for (const Expr &v : s->vectors) {
                total_in_lanes += v.type().lanes();
            }
            std::vector<bool> used(total_in_lanes, false);
            for (int idx : s->indices) {
                used[idx] = true;
            }
            if (std::all_of(used.begin(), used.end(), [](bool u) { return u; })) {
                std::vector<Expr> sub_loads;
                sub_loads.reserve(s->vectors.size());
                for (size_t i = 0; i < s->vectors.size(); i++) {
                    const Expr &idx_vec = s->vectors[i];
                    ModulusRemainder align;
                    if (i == 0 && lanes[0] == 0 && !s->indices.empty() && s->indices[0] == 0) {
                        align = op->alignment;
                    }
                    sub_loads.push_back(make_sub_load(idx_vec, const_true(idx_vec.type().lanes()), align));
                }
                if (sub_loads.size() == 1 && (int)s->indices.size() == sub_loads[0].type().lanes()) {
                    bool identity = true;
                    for (size_t i = 0; i < s->indices.size(); i++) {
                        if (s->indices[i] != (int)i) {
                            identity = false;
                            break;
                        }
                    }
                    if (identity) {
                        return sub_loads[0];
                    }
                }
                return Shuffle::make(sub_loads, s->indices);
            }
        }

        ModulusRemainder align = op->alignment;
        // The alignment of a Load refers to the alignment of the first
        // lane, so we can preserve the existing alignment metadata if the
        // extracted lanes start at the first lane. Otherwise we just drop it.
        if (lanes[0] != 0) {
            align = ModulusRemainder();
        }
        return make_sub_load(new_index, new_predicate, align);
    }

    Expr visit(const Ramp *op) override {
        int base_lanes = op->base.type().lanes();
        if (base_lanes == 1) {
            if (new_lanes == 1) {
                return simplify(op->base + make_const(op->base.type(), lanes[0]) * op->stride);
            }
            if (is_regular_slice) {
                Expr base = simplify(op->base + make_const(op->base.type(), starting_lane) * op->stride);
                if (lane_stride == 0) {
                    return Broadcast::make(base, new_lanes);
                }
                return Ramp::make(base, simplify(op->stride * lane_stride), new_lanes);
            }
            // Split non-uniform lane selections into maximal arithmetic runs.
            std::vector<Expr> parts;
            size_t i = 0;
            while (i < lanes.size()) {
                if (i + 1 == lanes.size()) {
                    parts.push_back(simplify(op->base + make_const(op->base.type(), lanes[i]) * op->stride));
                    break;
                }
                int step = lanes[i + 1] - lanes[i];
                size_t j = i + 2;
                while (j < lanes.size() && lanes[j] - lanes[j - 1] == step) {
                    j++;
                }
                int run_len = (int)(j - i);
                Expr run_base = simplify(op->base + make_const(op->base.type(), lanes[i]) * op->stride);
                if (step == 0) {
                    parts.push_back(Broadcast::make(run_base, run_len));
                } else {
                    parts.push_back(Ramp::make(run_base, simplify(op->stride * step), run_len));
                }
                i = j;
            }
            bool all_equal = parts.size() > 1 &&
                             std::all_of(parts.begin() + 1, parts.end(),
                                         [&](const Expr &p) { return graph_equal(parts[0], p); });
            if (all_equal) {
                return Shuffle::make_broadcast(parts[0], (int)parts.size());
            }
            return Shuffle::make_concat(parts);
        }

        // Nested ramp (base_lanes > 1): lane l is base[l % base_lanes] +
        // (l / base_lanes) * stride[l % base_lanes].
        if (new_lanes == 1) {
            int index = lanes[0] / base_lanes;
            Expr expr = simplify(op->base + make_const(op->base.type(), index) * op->stride);
            return Deinterleaver({lanes[0] % base_lanes}, external_lets)(expr);
        }

        int q0 = lanes[0] / base_lanes;
        int inner_len = 1;
        while (inner_len < new_lanes && lanes[inner_len] / base_lanes == q0) {
            inner_len++;
        }
        if (inner_len == new_lanes) {
            // All requested lanes fall in the same outer slice q0.
            Expr slice = (q0 == 0) ? op->base : simplify(op->base + make_const(op->base.type(), q0) * op->stride);
            std::vector<int> sub_lanes;
            sub_lanes.reserve(lanes.size());
            for (int l : lanes) {
                sub_lanes.push_back(l % base_lanes);
            }
            return Deinterleaver(std::move(sub_lanes), external_lets)(slice);
        }
        if (new_lanes % inner_len == 0) {
            int outer_count = new_lanes / inner_len;
            int dq = (lanes[inner_len] / base_lanes) - q0;
            bool separable = true;
            for (int m = 0; m < outer_count && separable; m++) {
                for (int j = 0; j < inner_len; j++) {
                    int l = lanes[m * inner_len + j];
                    if (l / base_lanes != q0 + m * dq || l % base_lanes != lanes[j] % base_lanes) {
                        separable = false;
                        break;
                    }
                }
            }
            if (separable) {
                std::vector<int> inner(inner_len);
                for (int j = 0; j < inner_len; j++) {
                    inner[j] = lanes[j] % base_lanes;
                }
                Expr new_base = Deinterleaver(inner, external_lets)(op->base);
                Expr new_stride = Deinterleaver(inner, external_lets)(op->stride);
                if (q0 != 0) {
                    new_base = simplify(new_base + make_const(new_base.type(), q0) * new_stride);
                }
                if (dq == 0) {
                    return Broadcast::make(new_base, outer_count);
                }
                if (dq != 1) {
                    new_stride = simplify(new_stride * make_const(new_stride.type(), dq));
                }
                return Ramp::make(new_base, new_stride, outer_count);
            }
        }
        return mutate(flatten_nested_ramps(op));
    }

    Expr visit(const Variable *op) override {
        // The Interleaver below defines each vector let's even and odd
        // lanes, and its lanes split three ways. A partial or non-strided
        // extract doesn't correspond to any of them.
        if (is_regular_slice &&
            external_lets.contains(op->name) &&
            (lane_stride == 2 || lane_stride == 3) &&
            new_lanes * lane_stride == op->type.lanes()) {
            Type t = op->type.with_lanes(new_lanes);
            return Variable::make(t, split_let_name(op->name, starting_lane, lane_stride),
                                  op->image, op->param, op->reduction_domain);
        } else {
            return make_shuffle(op);
        }
    }

    Expr visit(const Cast *op) override {
        Type t = op->type.with_lanes(new_lanes);
        return Cast::make(t, mutate(op->value));
    }

    Expr visit(const Reinterpret *op) override {
        if (op->type.bits() != op->value.type().bits()) {
            // The lanes of the value don't line up with ours.
            return make_shuffle(op);
        } else {
            Type t = op->type.with_lanes(new_lanes);
            return Reinterpret::make(t, mutate(op->value));
        }
    }

    Expr visit(const Call *op) override {
        Type t = op->type.with_lanes(new_lanes);
        if (op->is_intrinsic(Call::dynamic_shuffle) && new_lanes > 1) {
            // The lookup table is not lane-parallel with the result; only
            // the indices are (and dynamic_shuffle requires a vector result).
            std::vector<Expr> args = op->args;
            args[1] = mutate(args[1]);
            return Call::make(t, op->name, args, op->call_type,
                              op->func, op->value_index, op->image, op->param);
        }
        if (!op->is_lanewise() || (!op->is_pure() && has_duplicates)) {
            return make_shuffle(op);
        }
        // Vector calls are otherwise parallel across the lanes, so we
        // can just extract the requested lanes of each vector argument.
        auto args = mutate(op->args);
        return Call::make(t, op->name, args, op->call_type,
                          op->func, op->value_index, op->image, op->param);
    }

    Expr visit(const Shuffle *op) override {
        // Compute the flat starting offset of each input vector.
        std::vector<int> vec_offsets;
        vec_offsets.reserve(op->vectors.size());
        int offset = 0;
        for (const Expr &v : op->vectors) {
            vec_offsets.push_back(offset);
            offset += v.type().lanes();
        }

        // Deduplicate structurally equal input vectors so patterns like
        // Shuffle::make_concat({a, a}) collapse to a single source vector.
        std::vector<Expr> unique_vecs;
        std::vector<int> vec_to_unique(op->vectors.size());
        for (size_t i = 0; i < op->vectors.size(); i++) {
            int found = -1;
            for (size_t u = 0; u < unique_vecs.size(); u++) {
                if (unique_vecs[u].same_as(op->vectors[i]) ||
                    graph_equal(unique_vecs[u], op->vectors[i])) {
                    found = (int)u;
                    break;
                }
            }
            if (found < 0) {
                found = (int)unique_vecs.size();
                unique_vecs.push_back(op->vectors[i]);
            }
            vec_to_unique[i] = found;
        }

        // Map each requested output lane to (unique_vec_idx, local_lane).
        std::vector<std::pair<int, int>> lane_sources;
        lane_sources.reserve(lanes.size());
        std::vector<int> used_unique;
        std::vector<std::vector<int>> unique_used_lanes(unique_vecs.size());
        for (int l : lanes) {
            int flat = op->indices[l];
            size_t vi = 0;
            while (vi + 1 < op->vectors.size() && flat >= vec_offsets[vi + 1]) {
                vi++;
            }
            int local = flat - vec_offsets[vi];
            internal_assert(local >= 0 && local < op->vectors[vi].type().lanes())
                << "Shuffle index out of bounds: " << Expr(op) << " " << flat << "\n";
            int u = vec_to_unique[vi];
            lane_sources.emplace_back(u, local);
            if (unique_used_lanes[u].empty()) {
                used_unique.push_back(u);
            }
            unique_used_lanes[u].push_back(local);
        }

        // All selected lanes come from a single source vector: recurse directly.
        if (used_unique.size() == 1) {
            int u = used_unique[0];
            return Deinterleaver(std::move(unique_used_lanes[u]), external_lets)(unique_vecs[u]);
        }

        // Preserve the original order of op->vectors when emitting the new Shuffle.
        std::sort(used_unique.begin(), used_unique.end());

        // Multiple source vectors: extract only the distinct lanes used from
        // each vector (sorted for canonical order and dense sub-loads), then
        // flatten any returned Shuffles and deduplicate leaves.
        std::vector<Expr> flat_vecs;
        std::vector<int> flat_offsets;
        int flat_total = 0;
        auto add_leaf = [&](const Expr &leaf) -> int {
            for (size_t i = 0; i < flat_vecs.size(); i++) {
                if (flat_vecs[i].same_as(leaf) || graph_equal(flat_vecs[i], leaf)) {
                    return flat_offsets[i];
                }
            }
            int start = flat_total;
            flat_vecs.push_back(leaf);
            flat_offsets.push_back(start);
            flat_total += leaf.type().lanes();
            return start;
        };

        std::vector<std::vector<std::pair<int, int>>> u_lane_to_flat(unique_vecs.size());
        for (int u : used_unique) {
            auto &ul = unique_used_lanes[u];
            std::sort(ul.begin(), ul.end());
            ul.erase(std::unique(ul.begin(), ul.end()), ul.end());

            Expr sub = Deinterleaver(ul, external_lets)(unique_vecs[u]);
            u_lane_to_flat[u].reserve(ul.size());
            if (const Shuffle *s = sub.as<Shuffle>()) {
                std::vector<int> s_offsets;
                s_offsets.reserve(s->vectors.size());
                int so = 0;
                for (const Expr &sv : s->vectors) {
                    s_offsets.push_back(so);
                    so += sv.type().lanes();
                }
                std::vector<int> sv_flat_start(s->vectors.size());
                for (size_t si = 0; si < s->vectors.size(); si++) {
                    sv_flat_start[si] = add_leaf(s->vectors[si]);
                }
                for (size_t k = 0; k < ul.size(); k++) {
                    int sidx = s->indices[k];
                    size_t si = 0;
                    while (si + 1 < s->vectors.size() && sidx >= s_offsets[si + 1]) {
                        si++;
                    }
                    u_lane_to_flat[u].emplace_back(ul[k], sv_flat_start[si] + (sidx - s_offsets[si]));
                }
            } else {
                int start = add_leaf(sub);
                for (size_t k = 0; k < ul.size(); k++) {
                    u_lane_to_flat[u].emplace_back(ul[k], start + (int)k);
                }
            }
        }

        std::vector<int> out_indices;
        out_indices.reserve(lanes.size());
        for (const auto &[u, local] : lane_sources) {
            const auto &map = u_lane_to_flat[u];
            auto it = std::lower_bound(map.begin(), map.end(), std::make_pair(local, -1));
            internal_assert(it != map.end() && it->first == local);
            out_indices.push_back(it->second);
        }

        if (flat_vecs.size() == 1 && (int)out_indices.size() == flat_vecs[0].type().lanes()) {
            bool identity = true;
            for (size_t i = 0; i < out_indices.size(); i++) {
                if (out_indices[i] != (int)i) {
                    identity = false;
                    break;
                }
            }
            if (identity) {
                return flat_vecs[0];
            }
        }

        return Shuffle::make(flat_vecs, out_indices);
    }
};

Expr deinterleave(Expr e, int starting_lane, int lane_stride, int new_lanes, const Scope<> &lets) {
    e = substitute_in_all_lets(e);
    e = Deinterleaver(starting_lane, lane_stride, new_lanes, lets)(e);
    e = common_subexpression_elimination(e);
    return e;
}

}  // namespace

Expr extract_even_lanes(const Expr &e) {
    internal_assert(e.type().lanes() % 2 == 0);
    return deinterleave(e, 0, 2, e.type().lanes() / 2, Scope<>());
}

Expr extract_odd_lanes(const Expr &e) {
    internal_assert(e.type().lanes() % 2 == 0);
    return deinterleave(e, 1, 2, e.type().lanes() / 2, Scope<>());
}

Expr extract_lane(const Expr &e, int lane) {
    return deinterleave(e, lane, e.type().lanes(), 1, Scope<>());
}

Expr extract_lanes(const Expr &vec, const std::vector<int> &lanes) {
    internal_assert(vec.defined());
    internal_assert(!lanes.empty()) << "extract_lanes called with empty lane list\n";
    const int in_lanes = vec.type().lanes();
    for (int l : lanes) {
        internal_assert(l >= 0 && l < in_lanes)
            << "extract_lanes index " << l << " out of bounds for " << vec.type() << "\n";
    }
    if (vec.type().is_scalar()) {
        return lanes.size() == 1 ? vec : Broadcast::make(vec, (int)lanes.size());
    }
    Expr e = substitute_in_all_lets(vec);
    // Intentionally omit common_subexpression_elimination here (unlike
    // deinterleave() above): CSE introduces fresh unique let names, which
    // prevents comparing slices of the same expression with graph_equal().
    // Deinterleaver is an IRGraphMutator, so DAG sharing is preserved; callers
    // that retain the returned Expr are responsible for running CSE.
    return Deinterleaver(lanes, Scope<>())(e);
}

namespace {

class Interleaver : public IRMutator {
    Scope<> vector_lets;

    using IRMutator::visit;

    bool should_deinterleave = false;
    int num_lanes;

    Expr deinterleave_expr(const Expr &e) {
        std::vector<Expr> exprs;
        exprs.reserve(num_lanes);
        for (int i = 0; i < num_lanes; i++) {
            exprs.emplace_back(deinterleave(e, i, num_lanes, e.type().lanes() / num_lanes, Scope<>()));
        }
        return Shuffle::make_interleave(exprs);
    }

    template<typename LetOrLetStmt>
    auto visit_let(const LetOrLetStmt *op) -> decltype(op->body) {
        // Visit an entire chain of lets in a single method to conserve stack space.
        struct Frame {
            const LetOrLetStmt *op;
            Expr new_value;
            ScopedBinding<> binding;
            Frame(const LetOrLetStmt *op, Expr v, Scope<void> &scope)
                : op(op),
                  new_value(std::move(v)),
                  binding(new_value.type().is_vector(), scope, op->name) {
            }
        };
        std::vector<Frame> frames;
        decltype(op->body) result;

        do {
            result = op->body;
            frames.emplace_back(op, mutate(op->value), vector_lets);
        } while ((op = result.template as<LetOrLetStmt>()));

        result = mutate(result);

        for (const auto &frame : reverse_view(frames)) {
            Expr value = std::move(frame.new_value);

            result = frame.op->with(value, result);

            // For vector lets, we may additionally need lets defining the even
            // and odd lanes, and the lanes split three ways.
            int lanes = value.type().lanes();
            for (int stride : {2, 3}) {
                if (lanes > 1 && lanes % stride == 0) {
                    for (int i = 0; i < stride; i++) {
                        result = LetOrLetStmt::make(split_let_name(frame.op->name, i, stride),
                                                    deinterleave(value, i, stride, lanes / stride, vector_lets),
                                                    result);
                    }
                }
            }
        }

        return result;
    }

    Expr visit(const Let *op) override {
        return visit_let(op);
    }

    Stmt visit(const LetStmt *op) override {
        return visit_let(op);
    }

    // The largest stride we'll deinterleave a ramp by. This is what decides
    // whether a vectorized loop over a repeating pattern -- a sensor's colour
    // filter array, say -- gets split into one slice per phase, so that each
    // slice has a phase known at compile time. Bayer needs two and X-Trans
    // needs six.
    //
    // It stops below eight because a permute with a period of eight is often
    // better done as a single shuffle than as eight slices: on Hexagon, for
    // instance, deinterleaving (x/8)*9 + x%8 displaces a single vdelta.
    static constexpr int max_deinterleave_stride = 7;

    Expr visit(const Ramp *op) override {
        if (op->stride.type().is_vector() &&
            is_const_one(op->stride) &&
            !op->base.as<Ramp>() &&
            !op->base.as<Broadcast>()) {
            // We have a ramp with a computed vector base.  If we
            // deinterleave we'll get ramps of stride 1 with a
            // computed scalar base.
            should_deinterleave = true;
            num_lanes = op->stride.type().lanes();
        }
        return IRMutator::visit(op);
    }

    // A ramp with a vector base (e.g. ramp(x4(0), x4(1), 4), which repeats
    // each element) does not become stride-one ramps when deinterleaved, so a
    // div or mod of one is no reason to deinterleave.
    static const Ramp *as_scalar_based_ramp(const Expr &e) {
        const Ramp *r = e.as<Ramp>();
        return r && r->base.type().is_scalar() ? r : nullptr;
    }

    Expr visit(const Mod *op) override {
        const Ramp *r = as_scalar_based_ramp(op->a);
        for (int i = 2; i <= max_deinterleave_stride; ++i) {
            if (r &&
                is_const(op->b, i) &&
                (r->type.lanes() % i) == 0) {
                should_deinterleave = true;
                num_lanes = i;
                break;
            }
        }
        return IRMutator::visit(op);
    }

    Expr visit(const Div *op) override {
        const Ramp *r = as_scalar_based_ramp(op->a);
        for (int i = 2; i <= max_deinterleave_stride; ++i) {
            if (r &&
                is_const(op->b, i) &&
                (r->type.lanes() % i) == 0 &&
                r->type.lanes() > i) {
                should_deinterleave = true;
                num_lanes = i;
                break;
            }
        }
        return IRMutator::visit(op);
    }

    Expr visit(const Call *op) override {
        if (!op->is_pure() &&
            !op->is_intrinsic(Call::unsafe_promise_clamped) &&
            !op->is_intrinsic(Call::promise_clamped)) {
            // deinterleaving potentially changes the order of execution.
            should_deinterleave = false;
        }
        return IRMutator::visit(op);
    }

    Expr visit(const VectorReduce *op) override {
        // The reduction changes the lane count, so a request to
        // deinterleave its input must not escape to the enclosing
        // expression, which may have too few lanes (or be scalar).
        // Loads inside the reduction are still deinterleaved locally.
        ScopedValue<bool> old_should_deinterleave(should_deinterleave);
        ScopedValue<int> old_num_lanes(num_lanes);
        return IRMutator::visit(op);
    }

    Expr visit(const Load *op) override {
        ScopedValue<bool> old_should_deinterleave(should_deinterleave);
        ScopedValue<int> old_num_lanes(num_lanes);

        should_deinterleave = false;
        Expr idx = mutate(op->index);
        bool should_deinterleave_idx = should_deinterleave;

        should_deinterleave = false;
        Expr predicate = mutate(op->predicate);
        bool should_deinterleave_predicate = should_deinterleave;

        if (should_deinterleave_idx && (should_deinterleave_predicate || is_const_one(predicate))) {
            // If we want to deinterleave both the index and predicate
            // (or the predicate is one), then deinterleave the
            // resulting load.
            return deinterleave_expr(op->with(idx, predicate, op->alignment));
        }

        // Otherwise deinterleave whichever child wants it prior to the
        // load, leaving the load itself interleaved.
        if (should_deinterleave_idx) {
            idx = deinterleave_expr(idx);
        } else if (should_deinterleave_predicate) {
            predicate = deinterleave_expr(predicate);
        }
        return op->with(idx, predicate, op->alignment);
    }

    Scope<MemoryType> allocation_scope;
    Stmt visit(const Allocate *op) override {
        ScopedBinding<MemoryType> bind(allocation_scope, op->name, op->memory_type);
        return IRMutator::visit(op);
    }

    Stmt visit(const Store *op) override {
        // Don't mess with stores to natively-2D tile memory.
        if (const auto *alloc = allocation_scope.find(op->name);
            alloc && is_tile_memory_type(*alloc)) {
            return op;
        }

        ScopedValue<bool> old_should_deinterleave(should_deinterleave);
        ScopedValue<int> old_num_lanes(num_lanes);

        should_deinterleave = false;
        Expr idx = mutate(op->index);
        if (should_deinterleave) {
            idx = deinterleave_expr(idx);
        }

        should_deinterleave = false;
        Expr value = mutate(op->value);
        if (should_deinterleave) {
            value = deinterleave_expr(value);
        }

        should_deinterleave = false;
        Expr predicate = mutate(op->predicate);
        if (should_deinterleave) {
            predicate = deinterleave_expr(predicate);
        }

        return op->with(value, idx, predicate, op->alignment);
    }

    HALIDE_NEVER_INLINE Stmt gather_stores(const Block *op) {
        // Gather all the let stmts surrounding the first.
        std::vector<std::pair<std::string, Expr>> let_stmts;
        const Store *store = peel_lets(op->first, &let_stmts).as<Store>();

        // There was no inner store.
        if (!store) {
            return Stmt();
        }

        // Don't mess with stores to natively-2D tile memory.
        if (const auto *alloc = allocation_scope.find(store->name);
            alloc && is_tile_memory_type(*alloc)) {
            return Stmt();
        }

        const Ramp *r0 = store->index.as<Ramp>();

        // It's not a store of a ramp index.
        if (!r0) {
            return Stmt();
        }

        auto optional_stride = as_const_int(r0->stride);

        // The stride isn't a constant or is <= 1
        if (!optional_stride || *optional_stride <= 1) {
            return Stmt();
        }

        const int64_t stride = *optional_stride;
        const int lanes = r0->lanes;

        // Collect the rest of the stores.
        std::vector<Stmt> stores;
        stores.emplace_back(store);
        Stmt rest = collect_strided_stores(op->rest, store->name,
                                           stride, stride,
                                           let_stmts, stores);

        // Check the store collector didn't collect too many
        // stores (that would be a bug).
        internal_assert(stores.size() <= (size_t)stride);

        // Not enough stores collected.
        if (stores.size() != (size_t)stride) {
            return Stmt();
        }

        // Too many stores and lanes to represent in a single vector type.
        // mul_would_overflow is for signed types, but vector lanes
        // are unsigned, so add a bit.
        if (mul_would_overflow(Type::kLanesBits + 1, stores.size(), lanes)) {
            return Stmt();
        }

        Expr base;
        std::vector<Expr> args(stores.size());
        std::vector<Expr> predicates(stores.size());

        int64_t min_offset = 0;
        std::vector<int64_t> offsets(stores.size());

        for (size_t i = 0; i < stores.size(); ++i) {
            const Ramp *ri = stores[i].as<Store>()->index.as<Ramp>();
            internal_assert(ri);

            // Mismatched store vector laness.
            if (ri->lanes != lanes) {
                return Stmt();
            }

            auto offs = as_const_int(simplify(ri->base - r0->base));

            // Difference between bases is not constant.
            if (!offs) {
                return Stmt();
            }

            offsets[i] = *offs;
            min_offset = std::min(min_offset, *offs);
        }

        // Gather the args for interleaving.
        for (size_t i = 0; i < stores.size(); ++i) {
            int64_t j = offsets[i] - min_offset;
            if (j == 0) {
                base = stores[i].as<Store>()->index.as<Ramp>()->base;
            }

            // The offset is not between zero and the stride.
            if (j < 0 || (size_t)j >= stores.size()) {
                return Stmt();
            }

            // We already have a store for this offset.
            if (args[j].defined()) {
                return Stmt();
            }

            args[j] = stores[i].as<Store>()->value;
            predicates[j] = stores[i].as<Store>()->predicate;
        }

        // One of the stores should have had the minimum offset.
        internal_assert(base.defined());

        // Generate a single interleaving store.
        Expr index = Ramp::make(base, make_one(base.type()), lanes * stride);
        Expr value = Shuffle::make_interleave(args);
        Expr predicate = Shuffle::make_interleave(predicates);
        Stmt new_store = store->with(value, index, predicate, ModulusRemainder());

        // Rewrap the let statements we pulled off. Stores from unrolled code
        // may each be wrapped in their own copy of the same let.
        std::vector<std::pair<std::string, Expr>> unique_lets;
        for (const auto &let : let_stmts) {
            auto it = std::find_if(unique_lets.begin(), unique_lets.end(),
                                   [&](const auto &l) { return l.first == let.first; });
            if (it == unique_lets.end()) {
                unique_lets.push_back(let);
            } else if (!equal(it->second, let.second)) {
                return Stmt();
            }
        }
        new_store = rewrap_all_lets(new_store, unique_lets);

        // Continue recursively into the stuff that
        // collect_strided_stores didn't collect.
        Stmt stmt = Block::make(new_store, mutate(rest));

        // Success!
        return stmt;
    }

    Stmt visit(const Block *op) override {
        Stmt s = gather_stores(op);
        if (s.defined()) {
            return s;
        } else {
            return IRMutator::visit(op);
        }
    }
};

}  // namespace

Stmt rewrite_interleavings(const Stmt &s) {
    return Interleaver()(s);
}

}  // namespace Internal
}  // namespace Halide
