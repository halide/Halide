#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"

#include <algorithm>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Checks whether `vn` on `node` satisfies an available `AsyncCopySpec` in `hw_model.caps`.
bool wrap_edge_supports_async_copy(const FuncNode &node,
                                   const FuncNode *anchor,
                                   const StagingSpec &vn,
                                   const HardwareCapabilities &caps) {
    if (vn.kind != StagingKind::WrapEdge || vn.memory_type != MemoryType::GPUShared ||
        caps.async_copy_units.empty()) {
        return false;
    }
    const bool is_identity_img =
        !node.stages.empty() && node.stages[0].algebra.branch_folding.is_identity_image_wrapper;
    if (!is_identity_img) {
        return false;
    }
    const int elem_bytes = (std::max)(1, widest_output_type(node).bytes());
    const int64_t ext0 = !node.root_bounds.empty() ? node.root_bounds[0].extent_est : 0;
    const bool anchor_const =
        anchor != nullptr && !anchor->root_bounds.empty() && anchor->root_bounds[0].is_constant;
    for (const AsyncCopySpec &spec : caps.async_copy_units) {
        if (spec.can_transfer_vector(elem_bytes, (std::max)(1, vn.vec_lanes), ext0, vn.bx, anchor_const)) {
            return true;
        }
    }
    return false;
}

// Upgrades eligible `GPUShared` `.in()` operand panels to `GPUSharedAsync` (`cp.async`) using
// `HardwareCapabilities::async_copy_units`.
class AsyncSharedCopyTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "AsyncSharedCopy";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::MemoryBound;
    }

    std::string explain_applied(const ExplainContext &ctx, int func_idx) const override {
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

    std::string diagnose_missed(const ExplainContext &ctx, int func_idx) const override {
        if (!ctx.hw_model.caps.is_gpu || ctx.hw_model.caps.async_copy_units.empty() ||
            func_idx < 0 || static_cast<size_t>(func_idx) >= ctx.dag.nodes.size() ||
            static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
            return {};
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(func_idx)];
        const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
        for (const StagingSpec &vn : spec.stagings) {
            const FuncNode *anchor = ctx.dag.find_node(vn.effective_anchor_func());
            if (wrap_edge_supports_async_copy(node, anchor, vn, ctx.hw_model.caps)) {
                return "shared-memory .in() panel qualifies for hardware cp.async (GPUSharedAsync) to hide global load latency.";
            }
        }
        return {};
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        if (!ctx.hw_model.caps.is_gpu || !ctx.tuning.grammar.enable_gpu_shared_async ||
            ctx.hw_model.caps.async_copy_units.empty()) {
            return;
        }
        const double prio = ctx.tuning.tactics.local_rewrite_priority;
        for (const FuncNode &node : ctx.dag.nodes) {
            const FuncScheduleSpec *orig = base_tree.find_func(node.name);
            if (!orig || orig->stagings.empty() || orig->has_lock(ScheduleLock::Storage)) {
                continue;
            }
            for (size_t si = 0; si < orig->stagings.size(); ++si) {
                const StagingSpec &vn = orig->stagings[si];
                const FuncNode *anchor = ctx.dag.find_node(vn.effective_anchor_func());
                if (!wrap_edge_supports_async_copy(node, anchor, vn, ctx.hw_model.caps)) {
                    continue;
                }
                ScheduleTree cand = base_tree;
                FuncScheduleSpec *fs = cand.find_func(node.name);
                if (fs == nullptr || si >= fs->stagings.size()) {
                    continue;
                }
                fs->stagings[si].memory_type = MemoryType::GPUSharedAsync;
                emit_move(out, std::string(name()), node.name, std::move(cand),
                          node.subgraph_id, {node.name}, prio,
                          "upgraded GPUShared .in() panel at " + vn.effective_anchor_func() + "." +
                              vn.compute_at_var + " to GPUSharedAsync (cp.async)",
                          ScheduleLock::Storage);
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_async_shared_copy_tactic() {
    return std::make_unique<AsyncSharedCopyTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
