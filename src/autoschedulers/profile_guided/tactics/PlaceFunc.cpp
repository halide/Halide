#include "proposals/PlacementProposals.h"
#include "tactics/TacticSupport.h"

#include "estimates/Estimates.h"

#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Unified 1D placement-lattice navigator (`Inline <-> InnerLoop <-> StoreAt+ComputeAt <->
// OuterTile <-> ComputeRoot`) combining Phase 2/3 `GroupMerge`, analytical `RecomputeOrStore`,
// and Phase 4 CEGAR `OutwardHoist`, `InwardFusion`, `LcaLadderStep`, and `RootParallelFuse`.
std::string diagnose_missed(const ExplainContext &ctx, int func_idx) {
    if (func_idx < 0 || static_cast<size_t>(func_idx) >= ctx.dag.nodes.size() ||
        static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
        return {};
    }
    const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(func_idx)];
    const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
    if (ctx.hw_model.caps.is_gpu || node.is_output || spec.placement != PlacementKind::ComputeRoot ||
        node.consumers.size() != 1 || node.stages.size() != 1) {
        return {};
    }
    if (!sparse_gather_diagnostic(ctx, func_idx).empty()) {
        return {};
    }
    const MemoryTierSpec *llc = ctx.hw_model.memory.find_tier(MemoryTierId::SLCOrLLC);
    const double llc_cap = llc != nullptr && llc->capacity_bytes > 0 ?
                               static_cast<double>(llc->capacity_bytes) :
                               static_cast<double>(ctx.hw_model.raw_profile.cache_hierarchy.slc_or_l3_bytes);
    const double buffer_bytes = effective_root_buffer_bytes(node, spec);
    if (llc_cap > 0.0 && buffer_bytes > llc_cap) {
        return "single-consumer intermediate larger than the last-level cache; fusing it into " +
               node.consumers[0] + " would avoid the DRAM round trip.";
    }
    return {};
}

}  // namespace

const TacticDef place_func_tactic{
    "PlaceFunc",
    TacticTrigger::Seed | TacticTrigger::GroupMerge | TacticTrigger::CegarPhase |
        TacticTrigger::MemoryBound | TacticTrigger::ComputeBound | TacticTrigger::LaunchBound,
    make_place_func_proposals,
    nullptr,
    diagnose_missed};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
