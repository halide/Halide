#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "util/Format.h"

#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

constexpr uint64_t kFallbackStackBudgetBytes = 16384;
constexpr uint64_t kFallbackGpuSharedBudgetBytes = 24576;

// Promotes nested `ComputeAt` buffers from `MemoryType::Auto` into fast on-chip tiers
// (`MemoryType::Stack` on CPU, `MemoryType::GPUShared` on GPU) based on `MemoryHierarchy` budgets.
class MemoryTierPromotionTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "MemoryTierPromotion";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::GroupMerge | TacticTrigger::MemoryBound;
    }

    std::string diagnose_missed(const ExplainContext &ctx, int func_idx) const override {
        if (!ctx.hw_model.caps.is_gpu || func_idx < 0 ||
            static_cast<size_t>(func_idx) >= ctx.dag.nodes.size() ||
            static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
            return {};
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(func_idx)];
        const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
        if (node.is_output || is_extern_func(node) || spec.placement != PlacementKind::ComputeAt ||
            spec.memory_type != MemoryType::Auto || spec.est_l1_bytes == 0) {
            return {};
        }
        const uint64_t sh_budget = ctx.hw_model.memory.effective_budget(
            MemoryTierId::GPUShared, kFallbackGpuSharedBudgetBytes);
        const bool has_stencil_reuse =
            max_outgoing_stencil_span(ctx.dag, node, 0) > 1 ||
            max_outgoing_stencil_span(ctx.dag, node, 1) > 1 ||
            node.consumers.size() >= 2;
        if (has_stencil_reuse && spec.est_l1_bytes <= sh_budget / 2) {
            return "nested GPU producer (" + format_bytes(static_cast<double>(spec.est_l1_bytes)) +
                   ") fits comfortably in GPU shared memory but uses default memory.";
        }
        return {};
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        const bool is_gpu = ctx.hw_model.caps.is_gpu;
        const uint64_t stack_budget = ctx.hw_model.memory.effective_budget(
            MemoryTierId::CPUStack, kFallbackStackBudgetBytes);
        const uint64_t shared_budget = ctx.hw_model.memory.effective_budget(
            MemoryTierId::GPUShared, kFallbackGpuSharedBudgetBytes);
        const double prio = ctx.tuning.tactics.local_rewrite_priority;

        for (const FuncNode &node : ctx.dag.nodes) {
            if (node.is_output || is_extern_func(node)) {
                continue;
            }
            const FuncScheduleSpec *orig = base_tree.find_func(node.name);
            if (!orig || orig->placement != PlacementKind::ComputeAt ||
                orig->memory_type != MemoryType::Auto || orig->has_lock(ScheduleLock::Storage)) {
                continue;
            }
            const uint64_t bytes = orig->est_l1_bytes;
            if (bytes == 0) {
                continue;
            }
            if (!is_gpu && bytes <= stack_budget && !orig->hoist_storage) {
                ScheduleTree cand = base_tree;
                if (bind_execution_unit(cand, node.topo_index, 0, {}, {}, {}, MemoryType::Stack)) {
                    emit_move(out, std::string(name()), node.name, std::move(cand),
                              node.subgraph_id, {node.name}, prio,
                              "promoted nested tile buffer (" + format_bytes(static_cast<double>(bytes)) +
                                  " <= " + format_bytes(static_cast<double>(stack_budget)) +
                                  " stack budget) to MemoryType::Stack",
                              ScheduleLock::Storage);
                }
            } else if (is_gpu && bytes <= shared_budget / 2) {
                ScheduleTree cand = base_tree;
                if (bind_execution_unit(cand, node.topo_index, 0, {}, {}, {}, MemoryType::GPUShared)) {
                    emit_move(out, std::string(name()), node.name, std::move(cand),
                              node.subgraph_id, {node.name}, prio,
                              "promoted nested GPU tile (" + format_bytes(static_cast<double>(bytes)) +
                                  ") to GPUShared memory for cross-thread reuse",
                              ScheduleLock::Storage);
                }
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_memory_tier_promotion_tactic() {
    return std::make_unique<MemoryTierPromotionTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
