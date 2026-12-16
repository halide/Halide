#include "proposals/PyramidProposals.h"
#include "tactics/TacticSupport.h"

#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

std::string explain_applied(const ExplainContext &ctx, int func_idx) {
    if (func_idx < 0 || static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
        return {};
    }
    const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
    if (spec.placement == PlacementKind::ComputeAt && spec.compute_at_var == "pg_zc_par" &&
        spec.hoist_storage) {
        return "Hoisted into the outer slice-parallel loop (" + spec.compute_at_func +
               ".pg_zc_par) so each 2D pyramid octave slice stays cache-resident per thread.";
    }
    if (spec.placement == PlacementKind::ComputeRoot && !spec.stages.empty()) {
        for (const FuseDirective &fu : spec.stages[0].fuses) {
            if (fu.fused_var == "pg_zc_par") {
                return "Fuses outer slice dimensions (" + fu.var1 + ", " + fu.var2 +
                       ") for parallel per-slice pyramid execution.";
            }
        }
    }
    return {};
}

std::string diagnose_missed(const ExplainContext &ctx, int func_idx) {
    if (ctx.hw_model.caps.is_gpu || func_idx < 0 ||
        static_cast<size_t>(func_idx) >= ctx.dag.nodes.size() ||
        static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
        return {};
    }
    const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(func_idx)];
    const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
    if (!node.is_output && node.has_slice_independent_pyramid && node.pyramid_octave >= 1 &&
        spec.placement == PlacementKind::ComputeRoot && node.root_bounds.size() >= 4) {
        return "slice-independent 4D pyramid octave is materialized at root instead of hoisted inside outer slice loops.";
    }
    return {};
}

}  // namespace

const TacticDef schedule_pyramid_tactic{
    "SchedulePyramid",
    TacticTrigger::Seed | TacticTrigger::GroupMerge,
    make_schedule_pyramid_proposals,
    explain_applied,
    diagnose_missed};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
