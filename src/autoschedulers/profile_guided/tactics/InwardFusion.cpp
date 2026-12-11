#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"

#include <algorithm>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// When profiling shows computing a Func one loop deeper grows work only slightly, moves its
// `compute_at` one legal loop inward (or fuses a single-consumer root Func at its consumer's
// outermost loop on CPU).
class InwardFusionTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "InwardFusion";
    }
    uint32_t triggers() const override {
        return TacticTrigger::MemoryBound | TacticTrigger::LaunchBound;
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
            const uint64_t prod_req = (std::max)(uint64_t{1}, metrics.points_required_at_production);
            if (metrics.points_required_inwards == 0 ||
                !(static_cast<double>(metrics.points_required_inwards) <=
                  stune.cegar_inward_max_growth * static_cast<double>(prod_req))) {
                continue;
            }

            if ((orig->placement == PlacementKind::ComputeAt ||
                 orig->placement == PlacementKind::StoreAtComputeAt) &&
                !orig->compute_at_func.empty() && !orig->compute_at_var.empty()) {
                if (const FuncScheduleSpec *cons = base_tree.find_func(orig->compute_at_func)) {
                    bool pushed_inward = false;
                    for (const StageScheduleSpec &cst : cons->stages) {
                        const auto &rvars = cst.reorder_vars;
                        auto it = std::find(rvars.begin(), rvars.end(), orig->compute_at_var);
                        if (it == rvars.end() || it == rvars.begin()) {
                            continue;
                        }
                        for (auto cand_it = it - 1;; --cand_it) {
                            const std::string &deeper_var = *cand_it;
                            const LoopAnnotation ann = get_loop_annotation(cst, deeper_var);
                            const bool legal_cpu =
                                (ann != LoopAnnotation::Vectorize && ann != LoopAnnotation::GPULane);
                            const bool legal_gpu =
                                !is_gpu || (ann != LoopAnnotation::GPUThread && ann != LoopAnnotation::GPULane);
                            if (legal_cpu && legal_gpu && !is_fused_source_var(cst, deeper_var)) {
                                ScheduleTree cand = base_tree;
                                clear_compute_with_links(cand, node.name);
                                bool applied = false;
                                if (orig->placement == PlacementKind::StoreAtComputeAt &&
                                    !orig->store_at_func.empty() && !orig->store_at_var.empty() &&
                                    orig->store_at_var != deeper_var) {
                                    const std::string fold_d =
                                        orig->fold_storage ? orig->fold_storage->dim_var : std::string{};
                                    const int fold_f = orig->fold_storage ? orig->fold_storage->factor : 0;
                                    applied = attach_sliding_ring(cand, ctx.dag, node.topo_index,
                                                                  orig->compute_at_func, orig->store_at_var,
                                                                  deeper_var, fold_d, fold_f);
                                } else {
                                    applied = attach_compute_at(cand, ctx.dag, node.topo_index,
                                                                orig->compute_at_func, deeper_var,
                                                                orig->memory_type, orig->hoist_storage);
                                }
                                if (applied) {
                                    emit_local_move(out, std::string(name()), node.name, std::move(cand),
                                                    node.subgraph_id, {node.name, orig->compute_at_func}, prio,
                                                    "pushed compute_at inward to " + orig->compute_at_func + "." +
                                                        deeper_var + " to shrink working set with low recompute growth",
                                                    ScheduleLock::Placement);
                                    pushed_inward = true;
                                }
                                break;
                            }
                            if (cand_it == rvars.begin()) {
                                break;
                            }
                        }
                        if (pushed_inward) {
                            break;
                        }
                    }
                }
            } else if (orig->placement == PlacementKind::ComputeRoot &&
                       !is_hard_semantic_cut_node(node) && node.consumers.size() == 1 && !is_gpu) {
                const std::string &cons_name = node.consumers[0];
                const FuncScheduleSpec *cons = base_tree.find_func(cons_name);
                if (cons != nullptr && cons->placement != PlacementKind::ComputeInline &&
                    !cons->stages.empty() && cons->stages[0].reorder_vars.size() >= 2) {
                    const std::string &outer_var = cons->stages[0].reorder_vars.back();
                    const LoopAnnotation ann = get_loop_annotation(cons->stages[0], outer_var);
                    if (ann != LoopAnnotation::Vectorize && !is_fused_source_var(cons->stages[0], outer_var)) {
                        ScheduleTree cand = base_tree;
                        clear_compute_with_links(cand, node.name);
                        if (attach_compute_at(cand, ctx.dag, node.topo_index, cons_name, outer_var,
                                              orig->memory_type, /*hoist_storage=*/true)) {
                            if (ann == LoopAnnotation::Parallel && !orig->has_lock(ScheduleLock::Stages)) {
                                if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                                    for (StageScheduleSpec &st : fs->stages) {
                                        for (LoopBinding &lb : st.bindings) {
                                            if (lb.annotation == LoopAnnotation::Parallel) {
                                                lb.annotation = LoopAnnotation::Serial;
                                            }
                                        }
                                    }
                                }
                            }
                            emit_local_move(out, std::string(name()), node.name, std::move(cand),
                                            node.subgraph_id, {node.name, cons_name}, prio,
                                            "fused single-consumer root Func into " + cons_name + "." + outer_var +
                                                " to avoid full-buffer round-trip",
                                            ScheduleLock::Placement);
                        }
                    }
                }
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_inward_fusion_tactic() {
    return std::make_unique<InwardFusionTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
