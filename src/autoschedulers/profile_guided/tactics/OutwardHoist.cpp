#include "tactics/TacticHelpers.h"

#include <algorithm>
#include <set>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// When profiling shows a nested Func recomputes too much (`points_computed > ratio *
// points_required_at_root`), hoists its storage one loop outward (`StoreAtComputeAt` on CPU) or
// moves it back to `ComputeRoot`.
class OutwardHoistTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "OutwardHoist";
    }
    uint32_t triggers() const override {
        return TacticTrigger::ComputeBound | TacticTrigger::MemoryBound;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        const bool is_gpu = ctx.hw_model.caps.is_gpu;
        const SearchConfig &stune = ctx.tuning.search;
        const double prio = ctx.tuning.tactics.local_rewrite_priority;

        for (int b_idx : resolve_cegar_bottlenecks(ctx)) {
            if (b_idx < 0 || b_idx >= static_cast<int>(ctx.dag.nodes.size())) {
                continue;
            }
            const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(b_idx)];
            const FuncScheduleSpec *orig = base_tree.find_func(node.name);
            if (orig == nullptr || node.is_output || node.is_extern ||
                orig->has_lock(ScheduleLock::Placement)) {
                continue;
            }
            const FuncProfileMetrics metrics = lookup_func_metrics(ctx, node.name);
            if (metrics.points_required_at_root == 0 ||
                !(static_cast<double>(metrics.points_computed) >
                  stune.cegar_recompute_ratio * static_cast<double>(metrics.points_required_at_root))) {
                continue;
            }

            if (orig->placement == PlacementKind::ComputeAt &&
                !orig->compute_at_func.empty() && !orig->compute_at_var.empty() && !is_gpu) {
                const FuncScheduleSpec *cons = base_tree.find_func(orig->compute_at_func);
                if (cons != nullptr && !cons->stages.empty()) {
                    const auto &rvars = cons->stages[0].reorder_vars;
                    auto it = std::find(rvars.begin(), rvars.end(), orig->compute_at_var);
                    if (it != rvars.end() && (it + 1) != rvars.end()) {
                        const std::string outer_store_var = *(it + 1);
                        if (!is_fused_source_var(cons->stages[0], outer_store_var) &&
                            outer_store_var != orig->compute_at_var) {
                            ScheduleTree cand = base_tree;
                            clear_compute_with_links(cand, node.name);
                            if (attach_sliding_ring(cand, ctx.dag, node.topo_index, orig->compute_at_func,
                                                    outer_store_var, orig->compute_at_var, "", 0)) {
                                emit_local_move(out, std::string(name()), node.name, std::move(cand),
                                                node.subgraph_id, {node.name, orig->compute_at_func}, prio,
                                                "hoisted storage to " + orig->compute_at_func + "." +
                                                    outer_store_var + " (StoreAtComputeAt) to cut redundant recomputation",
                                                ScheduleLock::Placement | ScheduleLock::Storage);
                            }
                        }
                    }
                }
            }

            if (orig->placement != PlacementKind::ComputeRoot && ctx.baseline_tree != nullptr) {
                if (const FuncScheduleSpec *root_tmpl = ctx.baseline_tree->find_func(node.name)) {
                    ScheduleTree cand = base_tree;
                    clear_compute_with_links(cand, node.name);
                    std::set<std::string> mutated = {node.name};
                    if (!orig->compute_at_func.empty()) {
                        mutated.insert(orig->compute_at_func);
                    }
                    if (!has_upstream_attached_producers(cand, node.name) &&
                        !orig->has_lock(ScheduleLock::Storage) && !orig->has_lock(ScheduleLock::Stages)) {
                        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                            const uint32_t saved_lock = fs->lock_mask;
                            *fs = *root_tmpl;
                            fs->lock_mask = saved_lock;
                            emit_local_move(out, std::string(name()), node.name, std::move(cand),
                                            node.subgraph_id, std::move(mutated), prio,
                                            "hoisted over-recomputed producer to ComputeRoot",
                                            ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
                        }
                    } else if (!is_gpu && !orig->stages.empty()) {
                        if (hoist_to_root_preserving_stages(cand, ctx.dag, node.topo_index,
                                                            /*parallelize_outermost=*/true)) {
                            emit_local_move(out, std::string(name()), node.name, std::move(cand),
                                            node.subgraph_id, std::move(mutated), prio,
                                            "hoisted over-recomputed producer to ComputeRoot while preserving nested producers",
                                            ScheduleLock::Placement);
                        }
                    }
                }
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_outward_hoist_tactic() {
    return std::make_unique<OutwardHoistTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
