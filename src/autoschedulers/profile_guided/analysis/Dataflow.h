#ifndef HALIDE_PROFILE_GUIDED_ANALYSIS_DATAFLOW_H
#define HALIDE_PROFILE_GUIDED_ANALYSIS_DATAFLOW_H

// Read-only dataflow queries over analyzed Funcs and the Func graph: stage structure,
// dimension bounds, edge shapes, producer-box propagation, and schedule-independent work bounds.

#include "analysis/Analyzer.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Profile.h"
#include "util/SaturatingMath.h"

#include <array>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct StageDimsInfo {
    std::vector<DimBound> pure_dims;
    std::vector<DimBound> rvars;
};

struct AssocCheckInfo {
    bool associative = false;
    bool commutative = false;
    bool all_binary_self_update = false;
    bool lhs_self_referential = false;
};

Type widest_output_type(const FuncNode &node);
int natural_vector_lanes(const FuncNode &node, const HardwareProfile &hw);
int effective_vector_lanes(int natural_v, int64_t dim_extent);

bool is_extern_func(const FuncNode &node);
bool can_inline_func(const FuncNode &node);
// Returns true when `node` requires a mandatory `ComputeRoot` buffer boundary under Halide semantics
// (`pipeline_output`, `extern_stage`, `pyramid_octave >= 1`, `multiscale_boundary`, `histogram_scatter`,
// 0D `sequential_recurrence`, or `data_dependent_gather`). Soft multi-consumer / large-DAG cuts return false.
bool is_hard_semantic_cut_node(const FuncNode &node);
bool is_pure_undef_stage(const FuncNode &node, int stage_index);
int num_func_stages(const FuncNode &node);

const StageAnalysis *find_stage_analysis(const FuncNode &node, int stage_index);
const FuncTraceSummary *find_trace_summary(const TraceReport *trace, const std::string &func_name);
std::vector<std::string> get_pure_storage_args(const FuncNode &node);
StageDimsInfo extract_stage_dims(const FuncNode &node, const TraceReport *trace, int stage_index);
int64_t min_safe_extent_for_dim(const FuncNode &node, const TraceReport *trace, const DimBound &dim);

AssocCheckInfo check_update_associativity(const FuncNode &node, int stage_index);
std::set<std::string> collect_all_func_var_names(const FuncNode &node, const TraceReport *trace);
std::string make_unique_var(const std::string &base, std::set<std::string> &used);

int64_t total_node_alu_ops(const FuncNode &node);
int64_t total_node_work_ops(const FuncNode &node);
bool is_pure_input_boundary_wrapper(const FuncGraphInfo &dag,
                                    const FuncNode &node,
                                    int64_t alu_ops,
                                    int max_ops = 16);
bool all_outgoing_edges_pointwise(const FuncGraphInfo &dag, const FuncNode &producer);
bool any_outgoing_edge_has_gather(const FuncGraphInfo &dag, const FuncNode &producer);
int64_t max_outgoing_stencil_span(const FuncGraphInfo &dag, const FuncNode &producer, int dim_index);
const Subgraph *resolve_subgraph(const FuncGraphInfo &dag, int subgraph_id, Subgraph *fallback_storage);

// Additional read-only DAG structural queries shared across proposals and tactics.
bool is_pure_dim_decoupled(const FuncNode &node, int pure_dim);
bool has_crossed_io_or_edge_stride1(const FuncGraphInfo &dag, const FuncNode &node);
bool is_zero_alu_alias(const FuncGraphInfo &dag,
                       const FuncNode &node,
                       bool allow_gpu_shared_hub_producer = false);
bool has_resample_or_stencil_out(const FuncGraphInfo &dag, const FuncNode &node);
bool is_spatially_thread_private(const FuncGraphInfo &dag, const FuncNode &node);
bool all_in_subgraph_edges_pointwise(const FuncGraphInfo &dag,
                                     const FuncNode &producer,
                                     const FuncBitSet &sg_mask);
bool all_in_subgraph_edges_pointwise(const FuncGraphInfo &dag,
                                     const FuncNode &producer,
                                     const std::set<int> &sg_set);
bool is_sparse_work_reducing_producer(const FuncGraphInfo &dag,
                                      const FuncNode &node,
                                      double sparse_inline_max_work_ratio);
bool is_cegar_hard_cut(const FuncNode &node);
bool has_directed_path(const FuncGraphInfo &dag, FuncId src_idx, FuncId dst_idx);
bool share_upstream_producer(const FuncGraphInfo &dag, FuncId func_a, FuncId func_b);
std::vector<const FuncNode *> find_gather_consumers(
    const FuncGraphInfo &dag,
    const FuncNode &producer,
    const std::set<std::pair<std::string, std::string>> &sparse_gather_edges);
std::vector<int> collect_clone_candidates(const FuncGraphInfo &dag, const FuncNode &focus_node);
const FuncNode *find_amx_rhs_operand(const FuncGraphInfo &dag, const FuncNode &prod_node);
const FuncNode *find_mma_epilogue_node(const FuncGraphInfo &dag,
                                       const FuncNode &prod_node,
                                       int min_tile_n,
                                       int min_tile_m);

std::map<std::string, Expr> build_argument_estimate_substitutions(
    const std::vector<Argument> &inferred_args);

std::vector<int64_t> compute_direct_producer_box_extents(
    const FuncGraphInfo &dag,
    const FuncNode &producer,
    const FuncNode &consumer,
    const std::vector<int64_t> &consumer_box_extents,
    const std::map<std::string, int64_t> *fixed_rvar_extents = nullptr,
    bool *matched_out = nullptr);
std::vector<int64_t> compute_exact_producer_box_extents(
    const FuncGraphInfo &dag,
    const FuncNode &producer,
    const FuncNode &consumer,
    const std::vector<int64_t> &consumer_box_extents,
    const std::map<std::string, int64_t> *fixed_rvar_extents = nullptr);
uint64_t compute_box_bytes(const FuncNode &producer, const std::vector<int64_t> &box_extents);

// Schedule-independent lower bounds on what any schedule of a pipeline must do: every Func
// stage evaluated exactly once over its estimated domain (no recompute), and every pipeline
// input read and output written exactly once.
struct StageWork {
    std::string func_name;
    int stage_index = 0;
    int64_t points = 0;
    OpCounts ops_per_point;
};

// A producer read through data-dependent indices. On gathered dims each consumer point needs
// only `distinct_index_exprs_per_dim` values, not the whole extent bounds inference assumes, so
// recomputing the producer per consumer point evaluates `points_if_recomputed` points instead of
// the `points_at_root` that materializing all of it costs.
struct GatherWork {
    std::string producer;
    std::string consumer;
    int64_t points_at_root = 0;
    int64_t points_if_recomputed = 0;
};

struct PipelineWork {
    std::vector<StageWork> stages;
    std::vector<GatherWork> gathers;
    int64_t input_bytes = 0;
    int64_t output_bytes = 0;
    int64_t float_ops = 0;
    int64_t int_ops = 0;
    int64_t narrow_ops = 0;
    int64_t transcendental_ops = 0;
};

PipelineWork compute_pipeline_work(const FuncGraphInfo &dag);

namespace detail {

class SmallFuncIdStack {
public:
    static constexpr size_t kInlineCap = FuncBitSet::kInlineBits;

    bool empty() const {
        return size_ == 0;
    }

    void push_back(FuncId id) {
        if (size_ < kInlineCap) {
            inline_[size_++] = id;
            return;
        }
        extra_.push_back(id);
        ++size_;
    }

    FuncId pop_back() {
        --size_;
        if (size_ < kInlineCap) {
            return inline_[size_];
        }
        const FuncId id = extra_.back();
        extra_.pop_back();
        return id;
    }

private:
    size_t size_ = 0;
    std::array<FuncId, kInlineCap> inline_{};
    std::vector<FuncId> extra_;
};

template<typename Fn>
void for_each_direct_producer_id(const FuncGraphInfo &dag, const FuncNode &node, Fn &&fn) {
    if (!node.producer_indices.empty()) {
        for (FuncId pid : node.producer_indices) {
            if (dag.node_at(pid) != nullptr) {
                fn(pid);
            }
        }
        return;
    }
    for (const std::string &pname : node.producers) {
        const FuncId pid = dag.find_node_index(pname);
        if (pid != kInvalidFuncId) {
            fn(pid);
        }
    }
}

template<typename Fn>
void for_each_direct_consumer_id(const FuncGraphInfo &dag, const FuncNode &node, Fn &&fn) {
    if (!node.consumer_indices.empty()) {
        for (FuncId cid : node.consumer_indices) {
            if (dag.node_at(cid) != nullptr) {
                fn(cid);
            }
        }
        return;
    }
    for (const std::string &cname : node.consumers) {
        const FuncId cid = dag.find_node_index(cname);
        if (cid != kInvalidFuncId) {
            fn(cid);
        }
    }
}

template<typename Fn>
bool invoke_cone_visitor(Fn &fn, FuncId id, const FuncNode &node) {
    if constexpr (std::is_invocable_v<Fn, FuncId, const FuncNode &>) {
        if constexpr (std::is_same_v<decltype(fn(id, node)), bool>) {
            return fn(id, node);
        } else {
            fn(id, node);
            return true;
        }
    } else if constexpr (std::is_invocable_v<Fn, const FuncNode &>) {
        if constexpr (std::is_same_v<decltype(fn(node)), bool>) {
            return fn(node);
        } else {
            fn(node);
            return true;
        }
    } else {
        static_assert(std::is_invocable_v<Fn, FuncId>,
                      "Cone visitor must accept (FuncId, const FuncNode &), (const FuncNode &), or (FuncId)");
        if constexpr (std::is_same_v<decltype(fn(id)), bool>) {
            return fn(id);
        } else {
            fn(id);
            return true;
        }
    }
}

template<typename State, typename Fn>
State invoke_fold_step(Fn &fn, State state, FuncId id, const FuncNode &node) {
    if constexpr (std::is_invocable_v<Fn, State, FuncId, const FuncNode &>) {
        return fn(std::move(state), id, node);
    } else if constexpr (std::is_invocable_v<Fn, State, const FuncNode &>) {
        return fn(std::move(state), node);
    } else {
        static_assert(std::is_invocable_v<Fn, State, FuncId>,
                      "Fold step must accept (State, FuncId, const FuncNode &), (State, const FuncNode &), or (State, FuncId)");
        return fn(std::move(state), id);
    }
}

}  // namespace detail

// Visits reachable upstream `FuncNode`s from `seeds` without crossing `stop_mask`.
// Supports visitors taking `(FuncId, const FuncNode &)`, `(const FuncNode &)`, or `(FuncId)`
// returning `void` or `bool` (`false` stops early).
template<typename Fn>
void for_each_in_producer_cone(const FuncGraphInfo &dag,
                               const FuncBitSet &seeds,
                               const FuncBitSet &stop_mask,
                               Fn &&fn) {
    FuncBitSet visited(dag.nodes.size());
    detail::SmallFuncIdStack stack;
    seeds.for_each([&](FuncId s) {
        if (dag.node_at(s) != nullptr && !stop_mask.test(s) && !visited.test(s)) {
            visited.set(s);
            stack.push_back(s);
        }
    });

    while (!stack.empty()) {
        const FuncId u = stack.pop_back();
        const FuncNode *node = dag.node_at(u);
        if (node == nullptr) {
            continue;
        }
        if (!detail::invoke_cone_visitor(fn, u, *node)) {
            return;
        }
        detail::for_each_direct_producer_id(dag, *node, [&](FuncId pid) {
            if (!stop_mask.test(pid) && !visited.test(pid)) {
                visited.set(pid);
                stack.push_back(pid);
            }
        });
    }
}

// Visits reachable downstream `FuncNode`s from `seeds` without crossing `stop_mask`.
// Supports visitors taking `(FuncId, const FuncNode &)`, `(const FuncNode &)`, or `(FuncId)`
// returning `void` or `bool` (`false` stops early).
template<typename Fn>
void for_each_in_consumer_cone(const FuncGraphInfo &dag,
                               const FuncBitSet &seeds,
                               const FuncBitSet &stop_mask,
                               Fn &&fn) {
    FuncBitSet visited(dag.nodes.size());
    detail::SmallFuncIdStack stack;
    seeds.for_each([&](FuncId s) {
        if (dag.node_at(s) != nullptr && !stop_mask.test(s) && !visited.test(s)) {
            visited.set(s);
            stack.push_back(s);
        }
    });

    while (!stack.empty()) {
        const FuncId u = stack.pop_back();
        const FuncNode *node = dag.node_at(u);
        if (node == nullptr) {
            continue;
        }
        if (!detail::invoke_cone_visitor(fn, u, *node)) {
            return;
        }
        detail::for_each_direct_consumer_id(dag, *node, [&](FuncId cid) {
            if (!stop_mask.test(cid) && !visited.test(cid)) {
                visited.set(cid);
                stack.push_back(cid);
            }
        });
    }
}

// Folds `init` across `FuncNode`s in `mask` in ascending topological order (`0 -> N-1`).
template<typename State, typename Fn>
State fold_topological(const FuncGraphInfo &dag,
                       const FuncBitSet &mask,
                       State init,
                       Fn &&fn) {
    State acc = std::move(init);
    mask.for_each([&](FuncId id) {
        if (const FuncNode *node = dag.node_at(id)) {
            acc = detail::invoke_fold_step(fn, std::move(acc), id, *node);
        }
    });
    return acc;
}

// Folds `init` across `FuncNode`s in `mask` in descending reverse-topological order (`N-1 -> 0`).
template<typename State, typename Fn>
State fold_reverse_topological(const FuncGraphInfo &dag,
                               const FuncBitSet &mask,
                               State init,
                               Fn &&fn) {
    State acc = std::move(init);
    mask.for_each_reverse([&](FuncId id) {
        if (const FuncNode *node = dag.node_at(id)) {
            acc = detail::invoke_fold_step(fn, std::move(acc), id, *node);
        }
    });
    return acc;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_ANALYSIS_DATAFLOW_H
