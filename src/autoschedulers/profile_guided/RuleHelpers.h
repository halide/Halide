#ifndef HALIDE_PGAS_RULE_HELPERS_H
#define HALIDE_PGAS_RULE_HELPERS_H

#include "DAGAnalyzer.h"
#include "HardwareProfile.h"
#include "PGASTuningConfig.h"
#include "ScheduleTree.h"
#include "TraceAnalyzer.h"

#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

enum class SubgraphPlacementMode {
    BaselineRoot = 0,
    BalancedStrip = 1,
    SlidingWindow = 2,
    CheckpointedChain = 3,
    AggressiveFusion = 4,
    ConservativeRoot = 5,
};

enum class RDomStrategy {
    RegisterAccum = 0,
    RFactorParallel = 1,
    AtomicParallel = 2,
};

struct CPUCandidateConfig {
    int vec_width_mult = 1;
    int tx_mult = 1;
    int unroll_x = 1;
    int ty = 32;
    bool unroll_y = false;
    bool fuse_outer_parallel = true;
    bool interleave_channels = false;
    bool tile_2d_l2 = false;
    SubgraphPlacementMode placement_mode = SubgraphPlacementMode::BalancedStrip;
    int checkpoint_span = 10;
    bool enable_explicit_fold = false;
    bool enable_compute_with = false;
    RDomStrategy rdom_strategy = RDomStrategy::RegisterAccum;
    int rfactor_split = 4;
};

struct GPUCandidateConfig {
    int bx = 16;
    int by = 16;
    int coarsen_x = 1;
    int coarsen_y = 1;
    SubgraphPlacementMode placement_mode = SubgraphPlacementMode::BalancedStrip;
    RDomStrategy rdom_strategy = RDomStrategy::RegisterAccum;
    int rfactor_split = 8;
};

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

struct SimulatedLoop {
    std::string var;
    bool is_rvar = false;
    bool constant_extent = false;
    int rvar_ordinal = -1;
    LoopAnnotation annotation = LoopAnnotation::Serial;
};

struct SimulatedStage {
    bool valid = true;
    std::vector<SimulatedLoop> inner_to_outer;
};

struct ScopeEntry {
    std::string func_name;
    std::string var_name;
    LoopAnnotation annotation = LoopAnnotation::Serial;

    bool operator==(const ScopeEntry &other) const {
        return func_name == other.func_name &&
               var_name == other.var_name &&
               annotation == other.annotation;
    }
};

int next_power_of_two_int(int64_t v);
int clamp_int(int v, int lo, int hi);
Type widest_output_type(const FuncNode &node);
int natural_vector_lanes(const FuncNode &node, const Target &target, const HardwareProfile &hw);
int effective_vector_lanes(int natural_v, int64_t dim_extent);

bool is_extern_func(const FuncNode &node);
bool can_inline_func(const FuncNode &node);
bool is_pure_undef_stage(const FuncNode &node, int stage_index);
int num_func_stages(const FuncNode &node);

const StageAnalysis *find_stage_analysis(const FuncNode &node, int stage_index);
const FuncTraceSummary *find_trace_summary(const TraceReport *trace, const std::string &func_name);
std::vector<std::string> get_pure_storage_args(const FuncNode &node);
StageDimsInfo extract_stage_dims(const FuncNode &node, const TraceReport *trace, int stage_index);
int64_t min_safe_extent_for_dim(const FuncNode &node, const TraceReport *trace, const DimBound &dim);

TailStrategy select_tail_strategy(int stage_index,
                                  bool is_rvar,
                                  int64_t safe_extent,
                                  int factor,
                                  const Target &target,
                                  bool outer_is_parallel,
                                  bool is_internal_alloc = false);

AssocCheckInfo check_update_associativity(const FuncNode &node, int stage_index);
std::set<std::string> collect_all_func_var_names(const FuncNode &node, const TraceReport *trace);
std::string make_unique_var(const std::string &base, std::set<std::string> &used);

int64_t total_node_alu_ops(const FuncNode &node);
int64_t total_node_work_ops(const FuncNode &node);
bool is_pure_input_boundary_wrapper(const DAGInfo &dag,
                                    const FuncNode &node,
                                    int64_t alu_ops,
                                    int max_ops = 16);
bool all_outgoing_edges_pointwise(const DAGInfo &dag, const FuncNode &producer);
bool any_outgoing_edge_has_gather(const DAGInfo &dag, const FuncNode &producer);
int64_t max_outgoing_stencil_span(const DAGInfo &dag, const FuncNode &producer, int dim_index);

SimulatedStage simulate_stage_loops(const FuncNode &node,
                                    const TraceReport *trace,
                                    const StageScheduleSpec &spec);
bool is_parallel_like_annotation(LoopAnnotation a);
std::vector<std::pair<int, int>> collect_effective_read_sites(const DAGInfo &dag,
                                                              const ScheduleTree &tree,
                                                              int func_idx);
std::vector<ScopeEntry> longest_common_scope_prefix(const std::vector<std::vector<ScopeEntry>> &paths);
const Subgraph *resolve_subgraph(const DAGInfo &dag, int subgraph_id, Subgraph *fallback_storage);

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PGAS_RULE_HELPERS_H
