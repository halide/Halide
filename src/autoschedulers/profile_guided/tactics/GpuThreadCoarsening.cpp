#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "synthesis/Tiling.h"

#include <algorithm>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Applies register-bounded `(cx, cy)` per-thread coarsening over warp-aligned GPU threadblocks.
class GpuThreadCoarseningTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "GpuThreadCoarsening";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::ComputeBound | TacticTrigger::MemoryBound;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        if (!ctx.hw_model.caps.is_gpu) {
            return;
        }
        const HardwareProfile &hw = ctx.hw_model.raw_profile;
        const int warp = (std::max)(16, ctx.hw_model.caps.warp_width);
        const int max_rdim = (std::max)(1, ctx.tuning.grammar.max_register_tile_dim);
        const double prio = ctx.tuning.tactics.local_rewrite_priority;

        int proposed_funcs = 0;
        for (const FuncNode &node : ctx.dag.nodes) {
            if (proposed_funcs >= 4) {
                break;
            }
            if (is_extern_func(node) || node.root_bounds.size() < 2 || node.stages.empty()) {
                continue;
            }
            const FuncScheduleSpec *orig = base_tree.find_func(node.name);
            if (!orig || orig->placement != PlacementKind::ComputeRoot || orig->unroll_factor > 1 ||
                orig->has_lock(ScheduleLock::Stages) || orig->has_lock(ScheduleLock::SplitFactors) ||
                has_upstream_attached_producers(base_tree, node.name)) {
                continue;
            }
            const int64_t ext_x = node.root_bounds[0].extent_est;
            const int64_t ext_y = node.root_bounds[1].extent_est;
            if (ext_x < 64 || ext_y < 32) {
                continue;
            }
            const int reg_cap = max_live_ssa_unroll(
                node, 0, hw, /*is_gpu=*/true, ctx.tuning.grammar.register_accum_utilization_cap);
            const int cxy = (std::min)({4, max_rdim, reg_cap >= 4 ? 2 : 1});
            if (cxy < 2) {
                continue;
            }
            const int bx = (std::min)(warp, 32);
            const int by = (std::max)(1, (std::min)(8, ctx.hw_model.caps.max_gpu_workgroup_threads / bx));
            if (ext_x < static_cast<int64_t>(bx) * cxy || ext_y < static_cast<int64_t>(by) * cxy) {
                continue;
            }
            ScheduleTree cand = base_tree;
            FuncScheduleSpec *fs = cand.find_func(node.name);
            if (fs == nullptr) {
                continue;
            }
            GPUCandidateConfig gcfg;
            gcfg.bx = bx;
            gcfg.by = by;
            gcfg.coarsen_x = cxy;
            gcfg.coarsen_y = cxy;
            gcfg.lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
            apply_stage_schedules(*fs, node, ctx.trace, ctx.target, hw,
                                  CPUCandidateConfig{}, gcfg, ctx.tuning.grammar);
            if (cand.structural_hash() != base_tree.structural_hash()) {
                emit_move(out, std::string(name()), node.name, std::move(cand),
                          node.subgraph_id, {node.name}, prio,
                          "applied " + std::to_string(cxy) + "x" + std::to_string(cxy) +
                              " per-thread coarsening over " + std::to_string(bx) + "x" +
                              std::to_string(by) + " blocks to amortize memory loads",
                          ScheduleLock::Stages | ScheduleLock::SplitFactors);
                ++proposed_funcs;
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_gpu_thread_coarsening_tactic() {
    return std::make_unique<GpuThreadCoarseningTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
