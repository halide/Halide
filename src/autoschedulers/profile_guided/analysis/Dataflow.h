#ifndef HALIDE_PROFILE_GUIDED_ANALYSIS_DATAFLOW_H
#define HALIDE_PROFILE_GUIDED_ANALYSIS_DATAFLOW_H

// Read-only dataflow queries over analyzed Funcs and the Func graph: stage structure,
// dimension bounds, edge shapes, producer-box propagation, and schedule-independent work bounds.

#include "analysis/Analyzer.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Profile.h"
#include "util/SaturatingMath.h"

#include <cstdint>
#include <map>
#include <set>
#include <string>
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
                                     const std::set<int> &sg_set);
bool is_sparse_work_reducing_producer(const FuncGraphInfo &dag,
                                      const FuncNode &node,
                                      double sparse_inline_max_work_ratio);
bool is_cegar_hard_cut(const FuncNode &node);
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

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_ANALYSIS_DATAFLOW_H
