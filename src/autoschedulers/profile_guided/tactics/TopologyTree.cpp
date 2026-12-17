#include "proposals/TopologyProposals.h"
#include "tactics/TacticSupport.h"

#include "estimates/Estimates.h"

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
    if (func_idx < 0 || static_cast<size_t>(func_idx) >= ctx.dag.nodes.size() ||
        static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
        return {};
    }
    if (std::string sg_note = sparse_gather_diagnostic(ctx, func_idx); !sg_note.empty()) {
        return sg_note;
    }
    if (ctx.hw_model.caps.is_gpu) {
        return {};
    }
    const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(func_idx)];
    const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
    if (!node.is_output && node.has_slice_independent_pyramid && node.pyramid_octave >= 1 &&
        spec.placement == PlacementKind::ComputeRoot && node.root_bounds.size() >= 4) {
        return "slice-independent 4D pyramid octave is materialized at root instead of hoisted inside outer slice loops.";
    }
    if (!node.is_output && spec.placement == PlacementKind::ComputeRoot &&
        node.consumers.size() == 1 && node.stages.size() == 1) {
        const MemoryTierSpec *llc = ctx.hw_model.memory.find_tier(MemoryTierId::SLCOrLLC);
        const double llc_cap =
            llc != nullptr && llc->capacity_bytes > 0 ?
                static_cast<double>(llc->capacity_bytes) :
                static_cast<double>(ctx.hw_model.raw_profile.cache_hierarchy.slc_or_l3_bytes);
        const double buffer_bytes = effective_root_buffer_bytes(node, spec);
        if (llc_cap > 0.0 && buffer_bytes > llc_cap) {
            return "single-consumer intermediate larger than the last-level cache; fusing it into " +
                   node.consumers[0] + " would avoid the DRAM round trip.";
        }
    }
    return {};
}

}  // namespace

const TacticDef topology_tree_tactic{
    "TopologyTree",
    TacticTrigger::All,
    make_topology_proposals,
    explain_applied,
    diagnose_missed,
    DecisionStage::Topology};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
