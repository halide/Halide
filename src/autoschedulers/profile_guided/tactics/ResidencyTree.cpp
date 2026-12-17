#include "proposals/ResidencyProposals.h"
#include "tactics/TacticSupport.h"

#include "analysis/Dataflow.h"
#include "util/Format.h"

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
    for (const StagingSpec &vn : spec.stagings) {
        if (vn.kind == StagingKind::WrapEdge && vn.memory_type == MemoryType::GPUSharedAsync) {
            return "Uses hardware asynchronous global-to-shared copies (cp.async) to overlap operand staging with compute.";
        }
    }
    return {};
}

std::string diagnose_missed(const ExplainContext &ctx, int func_idx) {
    if (!ctx.hw_model.caps.is_gpu || func_idx < 0 ||
        static_cast<size_t>(func_idx) >= ctx.dag.nodes.size() ||
        static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
        return {};
    }
    const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(func_idx)];
    const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
    if (!ctx.hw_model.caps.async_copy_units.empty()) {
        for (const StagingSpec &vn : spec.stagings) {
            const FuncNode *anchor = ctx.dag.find_node(vn.effective_anchor_func());
            if (wrap_edge_supports_async_copy(node, anchor, vn, ctx.hw_model.caps)) {
                return "shared-memory .in() panel qualifies for hardware cp.async (GPUSharedAsync) to hide global load latency.";
            }
        }
    }
    if (!node.is_output && !is_extern_func(node) &&
        spec.placement == PlacementKind::ComputeAt &&
        spec.memory_type == MemoryType::Auto && spec.est_l1_bytes > 0) {
        const uint64_t sh_budget = tier_budget_bytes(ctx, MemoryTierId::GPUShared);
        const bool has_stencil_reuse =
            max_outgoing_stencil_span(ctx.dag, node, 0) > 1 ||
            max_outgoing_stencil_span(ctx.dag, node, 1) > 1 ||
            node.consumers.size() >= 2;
        if (has_stencil_reuse && spec.est_l1_bytes <= sh_budget / 2) {
            return "nested GPU producer (" + format_bytes(static_cast<double>(spec.est_l1_bytes)) +
                   ") fits comfortably in GPU shared memory but uses default memory.";
        }
    }
    return {};
}

}  // namespace

const TacticDef residency_tree_tactic{
    "ResidencyTree",
    TacticTrigger::Seed | TacticTrigger::GroupMerge | TacticTrigger::CegarPhase |
        TacticTrigger::MemoryBound | TacticTrigger::ComputeBound | TacticTrigger::GatherScatter,
    make_residency_proposals,
    explain_applied,
    diagnose_missed,
    DecisionStage::Residency};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
