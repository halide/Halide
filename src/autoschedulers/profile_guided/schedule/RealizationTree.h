#ifndef HALIDE_PROFILE_GUIDED_SCHEDULE_REALIZATION_TREE_H
#define HALIDE_PROFILE_GUIDED_SCHEDULE_REALIZATION_TREE_H

// Canonical hierarchical realization view (`RealizationTree`), Halide `visit_with`-style
// overload-lambda visitor (`visit_realization_tree`), and demand-driven memoized query
// cache (`ScheduleQuery`) unifying group-sink resolution, loop provenance, virtual staging
// instances, effective producer boxes, and shared-memory liveness.

#include "Config.h"
#include "analysis/Analyzer.h"
#include "analysis/ProxyTrace.h"
#include "estimates/Footprint.h"
#include "hardware/Model.h"
#include "schedule/Schedule.h"
#include "schedule/Simulation.h"
#include "util/FuncBitSet.h"

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Sentinel group sink for `ComputeInline` Funcs and unscheduled zero-producer `_im` wrappers.
inline constexpr FuncId kInlinedGroupSink = -1;

enum class LoopRole : uint8_t {
    GridOuter = 0,       // Parallel CPU task loop or GPUBlock loop
    TileOuter = 1,       // Outer spatial cache/CTA tile loop
    SubtileInner = 2,    // Inner spatial subtile loop (e.g. X strip inside Y)
    ReductionOuter = 3,  // Outer RVar tile/step loop (`ro`)
    SubgroupOrLane = 4,  // GPULane / GPUThread / SIMD lane loop
    VectorOrUnroll = 5,  // Vectorized or unrolled inner micro-tile loop (`ri` / `xi` / `ci`)
    SerialScan = 6,      // Sequential pure or recurrence RVar loop
};

enum class StageInstanceKind : uint8_t {
    PureStage = 0,
    UpdateStage = 1,
    WrapEdge = 2,
    SelfWrapRoot = 3,
    SplitCone = 4,
    FactorReduction = 5,
};

struct LoopLevelNode {
    int loop_id = -1;
    FuncId owner_func = kInvalidFuncId;
    int stage_index = 0;
    std::string var_name;
    LoopAnnotation annotation = LoopAnnotation::Serial;
    ExecutionScope exec_scope = ExecutionScope::Thread;
    LoopRole role = LoopRole::TileOuter;
    bool is_rvar = false;
    bool constant_extent = false;
    int origin_dim = -1;           // [0..D-1] if derived from a single pure dim; -1 if RVar or fused multi-dim
    uint32_t origin_dim_mask = 0;  // Bit `d` set for each pure dim [0..31] contributing via split/fuse
    std::string origin_rvar;
    int64_t step_extent = 1;
    int64_t trip_count_est = 1;
    int parent_loop_id = -1;
    std::vector<int> child_loops;
    std::vector<FuncId> store_at_funcs;
    std::vector<int> compute_at_instances;

    bool touches_pure_dim(int dim_idx) const {
        return dim_idx >= 0 && dim_idx < 32 && (origin_dim_mask & (uint32_t{1} << dim_idx)) != 0u;
    }
};

struct StageInstanceNode {
    int instance_id = -1;
    FuncId func_id = kInvalidFuncId;
    StageInstanceKind kind = StageInstanceKind::PureStage;
    int stage_index = 0;
    int staging_index = -1;            // Index into `FuncScheduleSpec::stagings` (or parent's `nested_stagings`)
    int parent_staging_instance = -1;  // Enclosing staging `StageInstanceNode::instance_id` for `nested_stagings`
    FuncId group_sink = kInvalidFuncId;
    int attach_loop_id = -1;
    int store_loop_id = -1;
    MemoryTierId memory_tier = MemoryTierId::DRAM;
    ExecutionScope active_scope = ExecutionScope::Thread;
    std::vector<int> outer_to_inner_loops;
    std::vector<int64_t> compute_box;
    uint64_t alloc_bytes = 0;
    uint64_t active_tier_bytes = 0;
    double recompute_multiplier = 1.0;
    std::array<int, 3> gpu_threads = {1, 1, 1};
};

struct ResolvedEdgeNode {
    int edge_id = -1;
    FuncId producer_func = kInvalidFuncId;
    FuncId consumer_func = kInvalidFuncId;
    int consumer_stage = 0;
    int enclosing_loop_id = -1;
    bool via_split_cone = false;
    MemoryTierId source_tier = MemoryTierId::DRAM;
    int call_site_count = 1;
    double reuse_ratio = 1.0;
    std::vector<int64_t> req_box;
    AccessRelation relation;
};

struct FusionGroupNode {
    int group_id = -1;
    FuncId sink_func = kInvalidFuncId;
    std::vector<FuncId> compute_with_peers;
    FuncBitSet realized_members;
    FuncBitSet inlined_members;
    std::vector<FuncId> external_producer_sinks;
    std::vector<int> stage_instances;
    std::vector<int> resolved_edges;
    std::array<int, 3> max_gpu_threads = {1, 1, 1};
    uint64_t peak_shared_bytes = 0;
    uint64_t intermediate_sink_bytes = 0;
    bool uses_gpu = false;

    int total_workgroup_threads() const {
        return max_gpu_threads[0] * max_gpu_threads[1] * max_gpu_threads[2];
    }
};

struct RealizationTree {
    std::vector<FuncId> func_group_sink;
    FuncBitSet anchored_target_mask;
    std::vector<std::vector<FuncId>> anchored_children;
    std::vector<FusionGroupNode> groups;
    std::vector<int> func_to_group_id;
    std::vector<LoopLevelNode> loops;
    std::vector<StageInstanceNode> instances;
    std::vector<ResolvedEdgeNode> edges;
    std::vector<int> primary_instance_for_func;
    SharedMemoryLivenessArena gpu_shared_arena;

    const FusionGroupNode *group_for_func(FuncId f) const {
        if (f < 0 || static_cast<size_t>(f) >= func_to_group_id.size()) {
            return nullptr;
        }
        const int gid = func_to_group_id[static_cast<size_t>(f)];
        if (gid < 0 || static_cast<size_t>(gid) >= groups.size()) {
            return nullptr;
        }
        return &groups[static_cast<size_t>(gid)];
    }

    const StageInstanceNode *primary_instance(FuncId f) const {
        if (f < 0 || static_cast<size_t>(f) >= primary_instance_for_func.size()) {
            return nullptr;
        }
        const int iid = primary_instance_for_func[static_cast<size_t>(f)];
        if (iid < 0 || static_cast<size_t>(iid) >= instances.size()) {
            return nullptr;
        }
        return &instances[static_cast<size_t>(iid)];
    }

    const LoopLevelNode *find_loop(FuncId owner, int stage_idx, const std::string &var_name) const;
    bool is_dim_tiled_at_or_outside(FuncId host_func,
                                    const std::string &at_var,
                                    int pure_dim,
                                    int64_t full_dim_extent) const;
    bool is_inner_subtile_loop(FuncId host_func,
                               const std::string &at_var,
                               int pure_dim,
                               int64_t full_dim_extent) const;

    // Propagates tile halos, sliding-window ring buffer auto-folds, and recompute multipliers
    // in reverse topological order across `sg` using this tree's simulated loop provenance.
    SubgraphFootprintPlan compute_footprints(const FuncGraphInfo &dag,
                                             const TraceReport *trace,
                                             const ScheduleTree &tree,
                                             const Subgraph &sg,
                                             const HardwareProfile &hw) const;

    static SubgraphFootprintPlan compute_footprints(const ScheduleTree &tree,
                                                    const FuncGraphInfo &dag,
                                                    const TraceReport *trace,
                                                    const Subgraph &sg,
                                                    const HardwareProfile &hw);
};

namespace Detail {
template<class... Ts>
struct OverloadedVisitor : Ts... {
    using Ts::operator()...;
};
template<class... Ts>
OverloadedVisitor(Ts...) -> OverloadedVisitor<Ts...>;
}  // namespace Detail

// Traverses `rt` top-down (`FusionGroupNode` -> outer-to-inner `LoopLevelNode`s -> attached
// `StageInstanceNode`s -> `ResolvedEdgeNode`s), invoking any matching visitor lambdas supplied in
// `visitors` and skipping unhandled node types cleanly (`Halide::Internal::visit_with` style).
template<typename... Visitors>
void visit_realization_tree(const RealizationTree &rt, Visitors &&...visitors) {
    auto fn = Detail::OverloadedVisitor{std::forward<Visitors>(visitors)...};

    auto visit_loop_rec = [&](auto &self, int loop_id) -> void {
        if (loop_id < 0 || static_cast<size_t>(loop_id) >= rt.loops.size()) {
            return;
        }
        const LoopLevelNode &ln = rt.loops[static_cast<size_t>(loop_id)];
        if constexpr (std::is_invocable_v<decltype(fn), const LoopLevelNode &>) {
            fn(ln);
        }
        for (int inst_id : ln.compute_at_instances) {
            if (inst_id >= 0 && static_cast<size_t>(inst_id) < rt.instances.size()) {
                const StageInstanceNode &sn = rt.instances[static_cast<size_t>(inst_id)];
                if constexpr (std::is_invocable_v<decltype(fn), const StageInstanceNode &>) {
                    fn(sn);
                }
                for (int top_loop : sn.outer_to_inner_loops) {
                    if (rt.loops[static_cast<size_t>(top_loop)].parent_loop_id < 0) {
                        self(self, top_loop);
                    }
                }
            }
        }
        for (int child_id : ln.child_loops) {
            self(self, child_id);
        }
    };

    for (const FusionGroupNode &gn : rt.groups) {
        if constexpr (std::is_invocable_v<decltype(fn), const FusionGroupNode &>) {
            fn(gn);
        }
        for (int inst_id : gn.stage_instances) {
            if (inst_id < 0 || static_cast<size_t>(inst_id) >= rt.instances.size()) {
                continue;
            }
            const StageInstanceNode &sn = rt.instances[static_cast<size_t>(inst_id)];
            if (sn.attach_loop_id >= 0) {
                continue;  // Visited when descending its enclosing `attach_loop_id`
            }
            if constexpr (std::is_invocable_v<decltype(fn), const StageInstanceNode &>) {
                fn(sn);
            }
            for (int top_loop : sn.outer_to_inner_loops) {
                if (rt.loops[static_cast<size_t>(top_loop)].parent_loop_id < 0) {
                    visit_loop_rec(visit_loop_rec, top_loop);
                }
            }
        }
        if constexpr (std::is_invocable_v<decltype(fn), const ResolvedEdgeNode &>) {
            for (int edge_id : gn.resolved_edges) {
                if (edge_id >= 0 && static_cast<size_t>(edge_id) < rt.edges.size()) {
                    fn(rt.edges[static_cast<size_t>(edge_id)]);
                }
            }
        }
    }
}

// Single source of truth for resolving each Func's enclosing root group sink (`kInlinedGroupSink`
// for `ComputeInline` Funcs and unscheduled zero-producer `_im` input wrappers; `i` for outputs,
// `extern` stages, and `ComputeRoot` stages; transitive host sink for `ComputeAt`/`StoreAtComputeAt`).
std::vector<FuncId> resolve_canonical_group_sinks(const FuncGraphInfo &dag, const ScheduleTree &tree);

// Resolves `start_idx`'s enclosing `ComputeRoot` host Func index, using `canonical_sinks` when
// available and walking consumer links across `ComputeInline` stages.
FuncId resolve_enclosing_root_host(const FuncGraphInfo &dag,
                                   const ScheduleTree &tree,
                                   FuncId start_idx,
                                   const std::vector<FuncId> *canonical_sinks = nullptr);

// Returns true when planar dimension `dim_var` (`d >= 2`) sits outside all spatial (`x`/`y`)
// tile loops in `host_spec.stages[0]`, keeping only 1 plane active per tile.
bool is_dim_hoisted_outside_spatial_tile(const FuncNode &host_node,
                                         const FuncScheduleSpec &host_spec,
                                         const std::string &dim_var);

// Collects non-inlined leaf producer boxes `(need_x, need_y)` and external input bytes
// read at `consumer_idx`'s inner loop, walking transitively through `ComputeInline` producers.
void collect_realization_read_leaves(int consumer_idx,
                                     uint64_t curr_tx,
                                     uint64_t curr_ty,
                                     const ScheduleTree &candidate,
                                     const FuncGraphInfo &dag,
                                     std::map<int, std::pair<uint64_t, uint64_t>> *leaf_boxes,
                                     uint64_t *external_input_tile_bytes,
                                     std::unordered_set<int> *visited);

// Builds the canonical `RealizationTree` for `tree` (scoped to `subgraph_id`, or `-1` for all Funcs).
RealizationTree build_realization_tree(const FuncGraphInfo &dag,
                                       const TraceReport *trace,
                                       const ScheduleTree &tree,
                                       const HardwareModel &hw_model,
                                       const TuningConfig &tuning = TuningConfig{},
                                       int subgraph_id = -1);

// Demand-driven, lazily memoized query facade over `(dag, trace, tree, hw_model, tuning)`.
class ScheduleQuery {
public:
    ScheduleQuery(const FuncGraphInfo &dag,
                  const TraceReport *trace,
                  const ScheduleTree &tree,
                  const HardwareModel &hw_model,
                  const TuningConfig &tuning = TuningConfig{},
                  int subgraph_id = -1);

    const FuncGraphInfo &dag() const {
        return dag_;
    }
    const ScheduleTree &tree() const {
        return tree_;
    }
    const HardwareModel &hw_model() const {
        return hw_model_;
    }
    const TuningConfig &tuning() const {
        return tuning_;
    }
    int subgraph_id() const {
        return subgraph_id_;
    }

    const RealizationTree &realization_tree() const;
    const ScheduleSimulation &simulation() const;
    const SubgraphFootprintPlan &footprints(const Subgraph &sg) const;
    const SubgraphFootprintPlan &subgraph_footprints(int subgraph_id = -1) const;
    const SubgraphFootprintPlan &subgraph_footprints(const Subgraph &sg) const {
        return footprints(sg);
    }

    FuncId group_sink_of(FuncId f) const;
    bool has_anchored_children(FuncId f) const;
    const std::vector<FuncId> &anchored_children_of(FuncId f) const;
    std::vector<ScopeEntry> lca_scope_path(FuncId f) const;

    // Invalidates cached realization/simulation/footprint slots when `dirty_funcs` are edited.
    void invalidate_dirty_funcs(const FuncBitSet &dirty_funcs);

private:
    const FuncGraphInfo &dag_;
    const TraceReport *trace_ = nullptr;
    const ScheduleTree &tree_;
    const HardwareModel &hw_model_;
    TuningConfig tuning_;
    int subgraph_id_ = -1;

    mutable std::optional<RealizationTree> realization_tree_;
    mutable std::optional<ScheduleSimulation> simulation_;
    mutable std::map<int, SubgraphFootprintPlan> footprints_by_sg_;
};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SCHEDULE_REALIZATION_TREE_H
