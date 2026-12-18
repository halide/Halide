#ifndef HALIDE_PROFILE_GUIDED_ANALYSIS_ANALYZER_H
#define HALIDE_PROFILE_GUIDED_ANALYSIS_ANALYZER_H

#include "Config.h"
#include "HalidePlugin.h"
#include "analysis/Algebra.h"
#include "hardware/Profile.h"
#include "util/FuncBitSet.h"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct OpCounts {
    int64_t int_ops = 0;
    int64_t float_ops = 0;
    int64_t narrow_ops = 0;
    int64_t transcendental_ops = 0;
    int64_t loads = 0;
    int64_t stores = 0;

    int64_t total_alu_ops() const {
        return int_ops + float_ops + narrow_ops + 8 * transcendental_ops;
    }
};

struct DimBound {
    std::string var;
    int64_t min_est = 0;
    int64_t extent_est = 64;
    bool is_constant = false;
    bool is_rvar = false;
};

struct EdgeFootprint {
    FuncId producer_idx = kInvalidFuncId;
    FuncId consumer_idx = kInvalidFuncId;
    std::string producer_name;
    std::string consumer_name;
    int consumer_stage = 0;
    bool is_pointwise = true;
    bool is_separable_x = false;
    bool is_separable_y = false;
    bool has_data_dependent_gather = false;
    bool is_downsample = false;
    bool is_upsample = false;
    bool binds_rvar_to_pure_dim = false;
    int call_site_count = 1;
    int decimation_factor = 1;
    int scale_num = 1;
    int scale_den = 1;
    std::vector<int64_t> stencil_span_per_dim;
    // Per producer dim: indexed by loaded data (a gather), and the number of distinct index
    // expressions across call sites (values read per consumer point on a gathered dim).
    std::vector<bool> data_dependent_dims;
    std::vector<int> distinct_index_exprs_per_dim;
    AccessRelation relation;
};

struct StageAnalysis {
    int stage_index = 0;  // 0 = pure stage, >= 1 = update(stage_index - 1)
    bool is_pure = true;
    std::vector<DimBound> pure_dims;
    std::vector<DimBound> rvars;
    OpCounts ops;
    StageAlgebra algebra;
    bool has_scatter_store = false;
    bool has_sequential_self_dep = false;
    bool has_transposed_access = false;
    bool has_rvar_bound_producer = false;
    bool has_pure_invariant_rvar_control = false;
    int rvar_mux_branch_factor = 1;
    int preferred_stride1_dim = 0;
    int reuse_lane_dim = -1;
    std::vector<int> broadcast_partner_dims;
    int live_ssa_values = 2;
    int64_t pure_parallelism_est = 1;
    std::vector<bool> rvar_is_associative;
};

// Why a Func is a structural cut (`FuncNode::is_structural_cut`), set by `solve_fusion_cuts`
// and subgraph partitioning.
enum class CutReason : uint8_t {
    None,
    PipelineOutput,
    ExternStage,
    HostOnlyType,
    HistogramScatter,
    ScatterConsumerRoot,
    SequentialRecurrence,
    SlicePyramidSink,
    MultiscaleBoundary,
    DataDependentGather,
    CoarseUpsampleSource,
    TinyInvariantTable,
    LargeFuncGraphPartition,
    GpuSubgraphPartition,
    IsolatedSink,
    SharedAcrossSubgraphs,
};

// Snake-case spelling of `r` used in decision logs and reports ("" for `None`).
const char *to_string(CutReason r);

struct FuncNode {
    int topo_index = 0;  // Exact index for Pipeline::get_func(topo_index)
    std::string name;
    Function func;
    bool is_output = false;
    bool is_extern = false;
    bool is_wrapper = false;
    bool can_be_inlined = false;
    bool has_explicit_bounds_or_estimates = false;
    bool has_user_specializations = false;
    bool is_pure_undef = false;
    std::vector<std::string> pure_args;
    int num_tuple_elements = 1;
    std::vector<Type> output_types;
    int bytes_per_point = 4;
    int min_ast_elem_bytes = 4;
    std::vector<DimBound> root_bounds;
    int64_t estimated_root_points = 1;
    int64_t estimated_root_bytes = 4;
    std::vector<StageAnalysis> stages;
    std::vector<std::string> producers;
    std::vector<std::string> consumers;
    std::vector<FuncId> producer_indices;
    std::vector<FuncId> consumer_indices;
    std::vector<EdgeFootprint> incoming_edges;

    bool is_structural_cut = false;
    CutReason cut_reason = CutReason::None;
    int subgraph_id = 0;
    int pyramid_octave = 0;
    int preferred_reuse_lane_dim = -1;
    bool has_nonwrapper_rvar_producer = false;
    int align_quantum_x = 1;
    int align_quantum_y = 1;
    std::vector<int> phase_period_per_dim;
    bool uses_fp64 = false;
    bool uses_int64 = false;
    bool has_interleaved_output_stride = false;
    bool has_boundary_clamp_select = false;
    bool has_slice_independent_pyramid = false;
    // True when `TailStrategy::RoundUp` may over-compute this Func without widening the region
    // required from any pipeline input or output buffer (see `mark_round_up_safe_funcs`).
    bool round_up_safe = false;
    // Estimated whole-pipeline cost of inlining this Func into all its consumers versus computing
    // it once at root (including allocation and DRAM traffic); `prefer_inline` when inlining is
    // cheaper (see `mark_cheaper_to_recompute`).
    bool prefer_inline = false;
    double recompute_ns = 0.0;
    double materialize_ns = 0.0;
};

struct Subgraph {
    int id = 0;
    std::vector<int> func_indices;           // Indices into FuncGraphInfo::nodes in topological order
    std::vector<int> root_cut_func_indices;  // Sink structural-cut / output Func indices
    std::vector<int> external_producer_indices;

    FuncBitSet member_mask() const {
        FuncBitSet mask;
        for (int idx : func_indices) {
            mask.set(idx);
        }
        return mask;
    }
};

// Memo of direct producer-footprint queries (`Internal::box_required` + `simplify`, the dominant
// Phase 2 cost). Keys include every input the answer depends on, so entries stay valid when node
// bounds are refined after analysis.
struct BoxQueryCache {
    std::mutex mutex;
    std::map<std::string, std::pair<bool, std::vector<int64_t>>> entries;
};

struct FuncGraphInfo {
    std::vector<FuncNode> nodes;  // Topological order matching Pipeline::get_func(i)
    std::map<std::string, int> name_to_index;
    std::vector<Subgraph> subgraphs;
    int max_pyramid_depth = 0;
    std::vector<Argument> inferred_args;
    std::map<std::string, Expr> estimate_substitutions;
    std::map<std::string, int64_t> estimated_int_scalar_bounds;
    FuncValueBounds estimated_func_value_bounds;
    std::set<std::string> structural_scalar_params;
    std::set<std::pair<std::string, int>> structural_buffer_dims;
    std::shared_ptr<BoxQueryCache> box_cache = std::make_shared<BoxQueryCache>();

    FuncId find_node_index(const std::string &name) const {
        if (auto it = name_to_index.find(name); it != name_to_index.end()) {
            const int idx = it->second;
            if (idx >= 0 && static_cast<size_t>(idx) < nodes.size()) {
                return static_cast<FuncId>(idx);
            }
        }
        if (name_to_index.size() < nodes.size() && !name.empty()) {
            for (size_t i = 0; i < nodes.size(); ++i) {
                if (nodes[i].name == name) {
                    return static_cast<FuncId>(i);
                }
            }
        }
        return kInvalidFuncId;
    }

    const FuncNode *node_at(FuncId id) const {
        return (id >= 0 && static_cast<size_t>(id) < nodes.size()) ?
                   &nodes[static_cast<size_t>(id)] :
                   nullptr;
    }

    FuncNode *node_at(FuncId id) {
        return (id >= 0 && static_cast<size_t>(id) < nodes.size()) ?
                   &nodes[static_cast<size_t>(id)] :
                   nullptr;
    }

    const FuncNode *find_node(const std::string &name) const {
        return node_at(find_node_index(name));
    }

    FuncNode *find_node(const std::string &name) {
        return node_at(find_node_index(name));
    }

    // Populates `name_to_index`, `topo_index`, ascending `producer_indices` / `consumer_indices`,
    // and `EdgeFootprint::{producer_idx, consumer_idx}` across `nodes` (idempotent).
    void rebuild_index_links();
};

// Builds variable-name -> typed estimate `Expr` substitutions from `inferred_args`
// (`arg.name -> cast(arg.type, scalar_estimate)` for scalars with `scalar_estimate.defined()`,
// and `arg.name + ".min." + d` / `".extent." + d -> cast<int>(...)` for buffer estimates).
std::map<std::string, Expr> build_argument_estimate_substitutions(
    const std::vector<Argument> &inferred_args);

// Substitutes unshadowed matching-type `Variable`s from `subs` into `e`. Returns `e` untouched
// (without calling `simplify`) when `e` references no unshadowed variable in `subs`; otherwise
// alpha-renames any reused `Let` names in `e` before optionally calling `simplify`, preventing
// `Simplify_Exprs` type assertions on deserialized IR with reused `Let` names.
Expr substitute_argument_estimates_safe(const std::map<std::string, Expr> &subs,
                                        const Expr &e,
                                        bool simplify_if_changed = true);

// Target- and hardware-independent static program analysis (Layer 1).
// Extracts topological FuncNodes, root_bounds, StageAlgebra, AccessRelations, pyramid octaves,
// and round_up_safe invariants without consulting Target or HardwareProfile.
FuncGraphInfo analyze_program_graph(const Pipeline &pipeline,
                                    const FuncGraphConfig &dtune = FuncGraphConfig{});

// Applies target- and hardware-dependent cut selection, recompute-or-store decisions, and
// subgraph partitioning onto an already-analyzed `dag` (idempotent across repeated calls).
void partition_for_hardware(const Target &target,
                            const HardwareProfile &hw,
                            const TuningConfig &tuning,
                            FuncGraphInfo &dag);

// Composes `AccessRelation`s along directed paths from `producer_idx` to `consumer_idx`
// (representing the effective edge relation if intermediate stages along the path are inlined).
AccessRelation compose_effective_edge_relation(const FuncGraphInfo &dag,
                                               int producer_idx,
                                               int consumer_idx);

FuncGraphInfo analyze_func_graph(const Pipeline &pipeline,
                                 const Target &target,
                                 const HardwareProfile &hw,
                                 const TuningConfig &tuning = TuningConfig{});

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_ANALYSIS_ANALYZER_H
