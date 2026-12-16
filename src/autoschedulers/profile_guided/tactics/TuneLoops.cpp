#include "proposals/LoopProposals.h"
#include "tactics/TacticSupport.h"

#include "analysis/Dataflow.h"
#include "util/Format.h"

#include <algorithm>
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
    if (spec.placement == PlacementKind::ComputeRoot && !spec.stages.empty()) {
        for (const SplitDirective &sp : spec.stages[0].splits) {
            if (sp.outer_var == "pg_inv_yo") {
                return "Inverts outer broadcast slice loops inside spatial strip parallelism to avoid redundant lower-dimensional producer work.";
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
    if (is_extern_func(node) || node.root_bounds.size() < 2) {
        return {};
    }
    if (!node.is_output && spec.placement == PlacementKind::StoreAtComputeAt &&
        !spec.fold_storage.has_value()) {
        const int64_t span_y = max_outgoing_stencil_span(ctx.dag, node, 1);
        if (span_y >= 2 && span_y <= ctx.tuning.tactics.max_sliding_span_y &&
            node.root_bounds[1].extent_est >= 32) {
            return "sliding window along " + node.root_bounds[1].var +
                   " has no explicit fold_storage; a power-of-two ring buffer bounds its L1/L2 footprint.";
        }
    }
    if (spec.placement == PlacementKind::ComputeRoot && !spec.stages.empty() &&
        spec.stages[0].splits.empty() && node.root_bounds[1].extent_est >= 64) {
        const uint64_t l1_budget = tier_budget_bytes(ctx, MemoryTierId::L1D);
        const uint64_t row_bytes =
            static_cast<uint64_t>((std::max<int64_t>)(1, node.root_bounds[0].extent_est)) *
            static_cast<uint64_t>((std::max)(1, node.bytes_per_point));
        if (row_bytes > l1_budget * 2) {
            return "large 2D root stage (row " + format_bytes(static_cast<double>(row_bytes)) +
                   " > L1D budget) has no spatial tiling splits.";
        }
    }
    return {};
}

}  // namespace

const TacticDef tune_loops_tactic{
    "TuneLoops",
    TacticTrigger::Seed | TacticTrigger::GroupMerge | TacticTrigger::CegarPhase |
        TacticTrigger::MemoryBound | TacticTrigger::ComputeBound | TacticTrigger::LowParallelism,
    make_tune_loops_proposals,
    explain_applied,
    diagnose_missed};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
