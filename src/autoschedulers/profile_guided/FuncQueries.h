#ifndef HALIDE_PROFILE_GUIDED_FUNC_QUERIES_H
#define HALIDE_PROFILE_GUIDED_FUNC_QUERIES_H

// Read-only queries over analyzed Funcs and the Func graph: stage structure, dimension bounds,
// edge shapes, and producer box footprints.

#include "Analyzer.h"
#include "HardwareProfile.h"
#include "ProxyTrace.h"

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

int next_power_of_two_int(int64_t v);
int clamp_int(int v, int lo, int hi);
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

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_FUNC_QUERIES_H
