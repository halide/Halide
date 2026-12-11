#ifndef HALIDE_PROFILE_GUIDED_SYNTHESIS_STORAGE_H
#define HALIDE_PROFILE_GUIDED_SYNTHESIS_STORAGE_H

// Storage layout, sliding-window folding, GPU shared/register edge staging, async rings,
// CPU prefetching, and `SelfWrapRoot` scatter staging for `apply_placement_and_storage`.

#include "Config.h"
#include "analysis/Analyzer.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Model.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"
#include "schedule/State.h"
#include "synthesis/CandidateConfig.h"

#include <cstdint>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct CacheBudgets {
    uint64_t l1_budget = 0;
    uint64_t sliding_l1_segment_budget = 0;
    uint64_t l2_budget = 0;
    uint64_t stack_budget = 0;
    uint64_t gpu_shared_budget = 0;
};

// Read-only inputs shared by every placement routine during one `apply_placement_and_storage` call.
struct PlacementContext {
    const FuncGraphInfo &dag;
    const TraceReport *trace;
    const Target &target;
    const HardwareProfile &hw;
    const HardwareCapabilities caps;
    const CPUCandidateConfig &cpu_cfg;
    const GPUCandidateConfig &gpu_cfg;
    const GrammarConfig &gtune;

    // The same inputs with `gpu_cfg` replaced (e.g. by the host kernel's effective thread extents).
    PlacementContext with_gpu_cfg(const GPUCandidateConfig &cfg) const {
        return {dag, trace, target, hw, caps, cpu_cfg, cfg, gtune};
    }
};

struct PlacementState {
    std::unordered_set<int> sg_set;
    std::unordered_set<int> root_cut_set;
    CacheBudgets budgets;
    DominanceLatticeLevel lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
    bool allow_inline = true;

    std::vector<int> root_host_of;
    std::vector<std::vector<int64_t>> outer_box_of;
    std::vector<std::vector<int64_t>> base_strip_box_of;
    std::vector<std::vector<int64_t>> yi_box_of;
    std::vector<std::vector<int64_t>> rvar_box_of;
    std::vector<std::string> rvar_scope_key_of;
    std::vector<uint64_t> active_l2_per_root;
    std::vector<uint64_t> active_sliding_l1_per_root;
    SharedMemoryLivenessArena shared_arena;
    std::vector<std::vector<std::vector<ScopeEntry>>> stage_scopes;
    std::vector<int64_t> realized_ast_ops;
    int async_count = 0;

    uint64_t peak_gpu_shared_in_span(int root_host, int birth_step, int death_step) const {
        return shared_arena.peak_in_span(root_host, birth_step, death_step);
    }

    bool can_fit_gpu_shared(int root_host, int birth_step, int death_step, uint64_t add_bytes) const {
        return shared_arena.can_fit(root_host, birth_step, death_step, add_bytes);
    }

    void reserve_gpu_shared(int root_host, int birth_step, int death_step, uint64_t add_bytes) {
        shared_arena.reserve(root_host, birth_step, death_step, add_bytes);
    }
};

// Consumer-side facts shared by every lattice level considered for producer `idx`: its
// effective read sites, their common root host and loop-scope prefix `lcp`, and the producer
// boxes required per host task (`prop_outer_box`) and per base strip (`prop_base_box`).
struct LatticeSite {
    int idx;
    int common_root_host;
    const std::vector<std::pair<int, int>> &read_sites;
    const std::vector<ScopeEntry> &lcp;
    const std::vector<int64_t> &prop_outer_box;
    const std::vector<int64_t> &prop_base_box;
    uint64_t outer_box_bytes;
};

// Calls `pred(consumer, edge)` on each edge through which a consumer of `node` reads `node`
// and returns true as soon as one call does.
template<typename Pred>
bool any_outgoing_edge(const FuncGraphInfo &dag, const FuncNode &node, Pred &&pred) {
    for (const std::string &cname : node.consumers) {
        const FuncNode *cn = dag.find_node(cname);
        if (cn == nullptr) {
            continue;
        }
        for (const EdgeFootprint &ef : cn->incoming_edges) {
            if (ef.producer_name == node.name && pred(*cn, ef)) {
                return true;
            }
        }
    }
    return false;
}

bool is_unrolled(const StageScheduleSpec &stage, const std::string &var);

void close_over_fuses(std::set<std::string> &vars, const StageScheduleSpec &stage);

bool should_stage_wrapper_edge_panel(const PlacementState &state,
                                     const PlacementContext &ctx,
                                     const FuncNode &node,
                                     const std::vector<std::pair<int, int>> &read_sites,
                                     int64_t alu_ops,
                                     int64_t distinct_taps);

std::pair<int, int> extract_effective_gpu_threads(const FuncScheduleSpec &cspec,
                                                  const GPUCandidateConfig &fallback_cfg);

void adapt_gpu_shared_in_threads(const FuncNode &node,
                                 const Target &target,
                                 const HardwareProfile &hw,
                                 int64_t panel_ext0,
                                 int host_bx,
                                 int host_by,
                                 int &out_bx,
                                 int &out_by,
                                 int &out_vec);

void try_upgrade_to_gpu_shared_async(const FuncNode &node,
                                     const FuncNode &anchor_node,
                                     PlacementKind node_placement,
                                     const std::vector<int64_t> &box_extents,
                                     const Target &target,
                                     const GPUCandidateConfig &gpu_cfg,
                                     const GrammarConfig &gtune,
                                     StagingSpec &ss);

void compute_gpu_per_thread_consumer_box(const FuncNode &cnode,
                                         const FuncScheduleSpec &cspec,
                                         const std::vector<int64_t> &outer_box,
                                         const GPUCandidateConfig &eff_gpu_cfg,
                                         std::vector<int64_t> &c_tbox_out,
                                         std::vector<bool> &c_dim_const_out);

void try_attach_register_load_stage_in(const FuncGraphInfo &dag,
                                       const FuncNode &node,
                                       const FuncNode &cnode,
                                       const FuncScheduleSpec &cspec,
                                       const std::vector<int64_t> &c_outer_box,
                                       const GPUCandidateConfig &gpu_cfg,
                                       const GrammarConfig &gtune,
                                       StagingSpec &ss);

void try_fold_sliding_storage(FuncScheduleSpec &spec,
                              const PlacementContext &ctx,
                              const LatticeSite &site,
                              bool can_slide_func,
                              const std::vector<int64_t> &yi_prod_box,
                              int64_t max_span_y);

void configure_internal_storage_layout(const PlacementState &state,
                                       const PlacementContext &ctx,
                                       int idx,
                                       FuncScheduleSpec &spec,
                                       const FuncNode &node,
                                       bool gather_out);

void stage_external_producer_bricks(PlacementState &state,
                                    ScheduleTree &tree,
                                    const PlacementContext &ctx,
                                    const Subgraph &sg);

void pair_cowrap_siblings(ScheduleTree &tree, const FuncGraphInfo &dag);

void mark_async_ring_producers(PlacementState &state,
                               ScheduleTree &tree,
                               const PlacementContext &ctx,
                               const Subgraph &sg);

void attach_cpu_prefetches(const PlacementState &state,
                           ScheduleTree &tree,
                           const PlacementContext &ctx,
                           const Subgraph &sg);

void attach_scatter_scanline_cones(const PlacementState &state,
                                   ScheduleTree &tree,
                                   const PlacementContext &ctx,
                                   const Subgraph &sg);

void propagate_never_partition_all(ScheduleTree &tree, const FuncGraphInfo &dag, const Subgraph &sg);

void try_attach_self_wrap_scatter(const PlacementState &state,
                                  const PlacementContext &ctx,
                                  const FuncNode &node,
                                  FuncScheduleSpec &spec);

// Internal GPU spatial-scatter self-wrap helper (implemented in `synthesis/StorageGPU.cpp`).
void self_wrap_gpu_spatial_scatter(const FuncNode &node,
                                   FuncScheduleSpec &spec,
                                   int scatter_dim,
                                   uint64_t cap_b);

// Shared lattice-placement helpers used by both `Placement.cpp` (CPU) and `PlacementGPU.cpp` (GPU).
struct RVarFusionCandidate {
    bool valid = false;
    int lcp_pos = -1;
    std::vector<int64_t> box_extents;
    uint64_t box_bytes = 0;
};

void place_at_root(PlacementState &state, ScheduleTree &tree, const PlacementContext &ctx, int idx);

void commit_nested(PlacementState &state,
                   ScheduleTree &tree,
                   const PlacementContext &ctx,
                   const LatticeSite &site,
                   int anchor_pos,
                   const std::vector<int64_t> &yi_box,
                   const std::vector<int64_t> &compute_box);

bool has_slide_hazard(const FuncNode &node);

void bound_direct_rvar_dim0(FuncScheduleSpec &spec,
                            const FuncGraphInfo &dag,
                            const FuncNode &node,
                            const std::vector<std::pair<int, int>> &read_sites,
                            const std::vector<int64_t> &rvar_box);

bool should_hoist_invariant_producer_to_root(const PlacementState &state,
                                             const FuncGraphInfo &dag,
                                             const FuncNode &node,
                                             int common_root_host,
                                             uint64_t outer_box_bytes,
                                             const std::vector<int64_t> *prop_outer_box = nullptr,
                                             bool is_gpu = false,
                                             uint64_t *n_host_tasks_out = nullptr);

RVarFusionCandidate find_rvar_fusion_candidate(const PlacementState &state,
                                               const FuncGraphInfo &dag,
                                               const FuncNode &node,
                                               const std::vector<std::pair<int, int>> &read_sites,
                                               const std::vector<ScopeEntry> &lcp,
                                               int outer_anchor_pos,
                                               uint64_t outer_box_bytes,
                                               bool allow_gpu_input_panel,
                                               const GrammarConfig &gtune);

// CPU producer-placement lattice (implemented in `synthesis/PlacementCPU.cpp`).
void place_producer_on_cpu_lattice(PlacementState &state,
                                   ScheduleTree &tree,
                                   const PlacementContext &ctx,
                                   const LatticeSite &site,
                                   int64_t alu_ops);

// GPU producer-placement lattice (implemented in `synthesis/PlacementGPU.cpp`).
void place_producer_on_gpu_lattice(PlacementState &state,
                                   ScheduleTree &tree,
                                   const PlacementContext &ctx,
                                   const LatticeSite &site);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SYNTHESIS_STORAGE_H
