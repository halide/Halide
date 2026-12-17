#ifndef HALIDE_PROFILE_GUIDED_PROPOSALS_PROPOSALS_H
#define HALIDE_PROFILE_GUIDED_PROPOSALS_PROPOSALS_H

// Unified `Estimate -> Propose -> Synthesize -> Constrain` tactic pipeline backed by composable
// plain-data `EditOp` scripts (zero `ScheduleTree` copies during `Propose`) and `DecisionCursor`.

#include "search/Diagnostics.h"
#include "synthesis/Synthesis.h"
#include "tactics/Tactics.h"

#include <cstdint>
#include <initializer_list>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct PlaceInlineOp {
    int func_idx = -1;
    double scale_roofline = 1.0;
};

struct PlaceRootOp {
    int func_idx = -1;
    bool keep_loops = false;
    bool parallelize_outermost = false;
};

struct PlaceComputeAtOp {
    int func_idx = -1;
    std::string host_func{};
    std::string compute_var{};
    std::string store_var{};
    std::string fold_dim{};
    int fold_factor = 0;
    MemoryType mem_type = MemoryType::Auto;
    bool hoist_storage = false;
    bool clear_bound_extents = false;
    bool retile_after = false;
    bool retile_gpu_shared = false;
    FusionDepth retile_depth = FusionDepth::OuterTileComputeAt;
    std::vector<int64_t> retile_box{};
    bool async_producer = false;
    double scale_roofline = 1.0;
    uint32_t add_lock_mask = ScheduleLock::None;
};

struct BindStorageOp {
    int func_idx = -1;
    std::vector<std::string> storage_order{};
    std::string align_dim{};
    int align_modulus = 0;
    bool reset_storage_order = false;
    bool clear_alignment = false;
    MemoryType mem_type = MemoryType::Auto;
    bool set_mem_type = false;
    std::vector<BoundExtentSpec> bound_extents{};
    bool replace_bounds = false;
};

struct SetStagePlanOp {
    int func_idx = -1;
    StageScheduleSpec plan{};
    int tile_x = -1;
    int tile_y = -1;
    int unroll_factor = -1;
    bool resync_gpu_shared = false;
    bool check_split_factors_lock = false;
    std::string adjust_fold_dim{};
    uint32_t add_lock_mask = ScheduleLock::None;
    std::vector<int> tile_extents{};
};

struct SetLoopBindingsOp {
    int func_idx = -1;
    int stage_idx = 0;
    std::vector<LoopBinding> bindings{};
    std::vector<TargetDirective> stage_directives{};
    std::vector<TargetDirective> func_directives{};
    MemoryType mem_override = MemoryType::Auto;
};

struct FuseSiblingsOp {
    int func_idx = -1;
    std::string peer_func{};
    std::string var_name{};
    LoopAlignStrategy align = LoopAlignStrategy::Auto;
};

struct AddStagingOp {
    int func_idx = -1;
    StagingSpec spec{};
    bool replace_matching = false;
};

struct SetRFactorOp {
    int func_idx = -1;
    int stage_idx = 1;
    std::string rvar_name{};
    int factor = 4;
    bool vectorize_intermediate = true;
};

struct SetNeverPartitionOp {
    int func_idx = -1;
    bool enable = true;
};

struct AddPrefetchOp {
    int func_idx = -1;
    int stage_idx = 0;
    PrefetchSpec prefetch{};
};

struct SpecializeFuncOp {
    int func_idx = -1;
    std::vector<DimSpecializationSpec> dim_specs{};
    std::vector<ParamGuardSpec> param_guards{};
    std::vector<StageSpecialization> stage_specs{};
    bool replace = true;
};

struct ReplaceFuncSpecOp {
    int func_idx = -1;
    FuncScheduleSpec spec{};
    uint32_t required_unlocked_mask = ScheduleLock::None;
};

using EditOp = std::variant<PlaceInlineOp,
                            PlaceRootOp,
                            PlaceComputeAtOp,
                            BindStorageOp,
                            SetStagePlanOp,
                            SetLoopBindingsOp,
                            FuseSiblingsOp,
                            AddStagingOp,
                            SetRFactorOp,
                            SetNeverPartitionOp,
                            AddPrefetchOp,
                            SpecializeFuncOp,
                            ReplaceFuncSpecOp>;

// Plain-data transactional edit script emitted during `Propose` and materialized in `Synthesize`.
struct Proposal {
    DecisionStage stage = DecisionStage::Topology;
    std::string tactic_name;
    std::string target_func;
    int subgraph_id = -1;
    double estimated_delta_ns = 0.0;
    uint32_t domains_mask = 0;
    std::set<std::string> mutated_funcs;
    std::string rationale;
    bool clear_compute_with_on_targets = false;
    std::vector<EditOp> edits;
};

// Lightweight plain-data cursor passed through the 4 stratified decision trees.
struct DecisionCursor {
    const TacticContext &ctx;
    const ScheduleTree &base;
    std::vector<Proposal> &out;
    DecisionLog *missed_log = nullptr;
    DecisionStage default_stage = DecisionStage::Topology;
    FuncBitSet anchored_mask;
    FuncBitSet attached_host_mask;

    DecisionCursor(const TacticContext &c,
                   const ScheduleTree &b,
                   std::vector<Proposal> &o,
                   DecisionLog *log = nullptr,
                   DecisionStage stage = DecisionStage::Topology)
        : ctx(c),
          base(b),
          out(o),
          missed_log(log),
          default_stage(stage),
          anchored_mask(compute_anchored_func_mask(c.dag, b)),
          attached_host_mask(compute_attached_host_mask(c.dag, b)) {
    }

    bool is_unanchored(FuncId id) const {
        return !anchored_mask.test(id);
    }
    bool is_unanchored(const FuncNode &node) const {
        return !anchored_mask.test(node.topo_index);
    }
    bool has_attached_producers(FuncId id) const {
        return attached_host_mask.test(id);
    }
    bool has_attached_producers(const FuncNode &node) const {
        return attached_host_mask.test(node.topo_index);
    }
    const FuncScheduleSpec *spec_for(const FuncNode &node) const {
        return base.spec_for(node);
    }
    const FuncScheduleSpec *spec_at(FuncId id) const {
        return base.spec_at(id);
    }
    const FuncNode *node_by_name(const std::string &name) const {
        return name.empty() ? nullptr : ctx.dag.node_at(ctx.dag.find_node_index(name));
    }

    void emit(std::string_view tactic_id,
              const FuncNode &target_node,
              int subgraph_id,
              double est_delta_ns,
              std::string rationale,
              std::vector<EditOp> edits,
              bool clear_compute_with = false,
              uint32_t domains_mask = 0,
              std::set<std::string> mutated = {}) const {
        Proposal p;
        p.stage = default_stage;
        p.tactic_name = std::string(tactic_id);
        p.target_func = target_node.name;
        p.subgraph_id = subgraph_id;
        p.estimated_delta_ns = est_delta_ns;
        p.domains_mask = domains_mask;
        p.mutated_funcs = std::move(mutated);
        p.rationale = std::move(rationale);
        p.clear_compute_with_on_targets = clear_compute_with;
        p.edits = std::move(edits);
        out.push_back(std::move(p));
    }

    void emit(std::string_view tactic_id,
              int subgraph_id,
              double est_delta_ns,
              std::string rationale,
              std::vector<EditOp> edits) const {
        Proposal p;
        p.stage = default_stage;
        p.tactic_name = std::string(tactic_id);
        p.subgraph_id = subgraph_id;
        p.estimated_delta_ns = est_delta_ns;
        p.rationale = std::move(rationale);
        p.edits = std::move(edits);
        out.push_back(std::move(p));
    }

    void emit(std::string_view tactic_id,
              int subgraph_id,
              double est_delta_ns,
              std::string rationale,
              std::initializer_list<EditOp> edits) const {
        emit(tactic_id, subgraph_id, est_delta_ns, std::move(rationale),
             std::vector<EditOp>(edits.begin(), edits.end()));
    }

    void skip(std::string_view tactic_id, int func_idx, std::string_view reason) const {
        if (missed_log != nullptr) {
            missed_log->record_skip(tactic_id, func_idx, reason);
        }
    }
};

// Populates omitted `domains_mask`, `mutated_funcs`, `target_func`, and `subgraph_id` from `p.edits`.
void infer_proposal_metadata(const FuncGraphInfo &dag, Proposal &proposal);

// Clones `base_tree` once, executes `proposal.edits` transactionally through `synthesis/Rewrites`,
// enforces `ScheduleLock` bits, and resynchronizes attached `GPUShared` children when requested.
bool synthesize_proposal(const TacticContext &ctx,
                         const ScheduleTree &base_tree,
                         Proposal &proposal,
                         ScheduleTree &cand_out);

// Executes `Estimate -> Propose -> Synthesize -> Constrain` across matching tactics in `registry`.
std::vector<ScheduleMove> run_tactic_pipeline(
    const TacticRegistry &registry,
    const TacticContext &ctx,
    const ScheduleTree &base_tree,
    uint32_t trigger_mask,
    std::optional<DecisionStage> stage_filter = std::nullopt);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_PROPOSALS_PROPOSALS_H
