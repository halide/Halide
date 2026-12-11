#include "tactics/TacticHelpers.h"

#include <algorithm>
#include <iterator>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Steps a nested `compute_at` / `store_at` Func outward and inward along its host's loop nest
// (bounded by `max_lca_outward_steps` / `max_lca_inward_steps`).
class LcaLadderStepTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "LcaLadderStep";
    }
    uint32_t triggers() const override {
        return TacticTrigger::MemoryBound | TacticTrigger::ComputeBound;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        const bool is_gpu = ctx.hw_model.caps.is_gpu;
        const TacticsConfig &ttune = ctx.tuning.tactics;
        const double prio = ttune.local_rewrite_priority;

        for (int b_idx : resolve_cegar_bottlenecks(ctx)) {
            if (b_idx < 0 || b_idx >= static_cast<int>(ctx.dag.nodes.size())) {
                continue;
            }
            const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(b_idx)];
            const FuncScheduleSpec *orig = base_tree.find_func(node.name);
            const bool hard_cut = node.is_output || node.is_extern || node.pyramid_octave >= 1 ||
                                  node.cut_reason == CutReason::MultiscaleBoundary ||
                                  node.cut_reason == CutReason::HistogramScatter ||
                                  node.cut_reason == CutReason::SequentialRecurrence ||
                                  node.cut_reason == CutReason::DataDependentGather;
            if (orig == nullptr || hard_cut || orig->has_lock(ScheduleLock::Placement)) {
                continue;
            }
            if ((orig->placement != PlacementKind::ComputeAt &&
                 orig->placement != PlacementKind::StoreAtComputeAt) ||
                orig->compute_at_func.empty() || orig->compute_at_var.empty()) {
                continue;
            }
            const FuncScheduleSpec *cons = base_tree.find_func(orig->compute_at_func);
            if (cons == nullptr) {
                continue;
            }

            for (const StageScheduleSpec &cst : cons->stages) {
                const auto &rvars = cst.reorder_vars;
                auto it = std::find(rvars.begin(), rvars.end(), orig->compute_at_var);
                if (it == rvars.end()) {
                    continue;
                }
                const int cur_pos = static_cast<int>(std::distance(rvars.begin(), it));

                int outward_added = 0;
                for (int k = cur_pos + 1;
                     k < static_cast<int>(rvars.size()) && outward_added < ttune.max_lca_outward_steps; ++k) {
                    const std::string &outer_v = rvars[static_cast<size_t>(k)];
                    if (is_fused_source_var(cst, outer_v)) {
                        continue;
                    }
                    const LoopAnnotation ann = get_loop_annotation(cst, outer_v);
                    if (ann == LoopAnnotation::Vectorize || ann == LoopAnnotation::GPULane) {
                        continue;
                    }
                    if (is_gpu && ann == LoopAnnotation::GPUBlock) {
                        bool has_inner_gpu_block = false;
                        for (int bk = 0; bk < k; ++bk) {
                            if (get_loop_annotation(cst, rvars[static_cast<size_t>(bk)]) ==
                                LoopAnnotation::GPUBlock) {
                                has_inner_gpu_block = true;
                                break;
                            }
                        }
                        if (has_inner_gpu_block) {
                            continue;
                        }
                    }
                    ScheduleTree cand = base_tree;
                    clear_compute_with_links(cand, node.name);
                    const MemoryType mem = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
                    if (attach_compute_at(cand, ctx.dag, node.topo_index, orig->compute_at_func, outer_v,
                                          mem, /*hoist_storage=*/!is_gpu)) {
                        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                            fs->bound_extents.clear();
                        }
                        emit_local_move(out, std::string(name()), node.name, std::move(cand), node.subgraph_id,
                                        {node.name, orig->compute_at_func}, prio,
                                        "stepped compute_at outward along host ladder to " +
                                            orig->compute_at_func + "." + outer_v,
                                        ScheduleLock::Placement);
                        ++outward_added;
                    }
                }

                int inward_added = 0;
                for (int k = cur_pos - 1; k >= 0 && inward_added < ttune.max_lca_inward_steps; --k) {
                    const std::string &inner_v = rvars[static_cast<size_t>(k)];
                    if (is_fused_source_var(cst, inner_v)) {
                        continue;
                    }
                    const LoopAnnotation ann = get_loop_annotation(cst, inner_v);
                    if (ann == LoopAnnotation::Vectorize || ann == LoopAnnotation::GPULane ||
                        ann == LoopAnnotation::Unroll) {
                        continue;
                    }
                    if (is_gpu && ann == LoopAnnotation::GPUThread &&
                        (orig->memory_type == MemoryType::Register || node.stages.size() >= 2)) {
                        continue;
                    }
                    ScheduleTree cand = base_tree;
                    clear_compute_with_links(cand, node.name);
                    MemoryType target_mem = orig->memory_type;
                    if ((is_gpu && ann == LoopAnnotation::GPUThread) ||
                        orig->memory_type == MemoryType::Stack ||
                        orig->memory_type == MemoryType::Register) {
                        target_mem = MemoryType::Auto;
                    }
                    if (attach_compute_at(cand, ctx.dag, node.topo_index, orig->compute_at_func, inner_v,
                                          target_mem, orig->hoist_storage)) {
                        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                            fs->bound_extents.clear();
                        }
                        emit_local_move(out, std::string(name()), node.name, std::move(cand), node.subgraph_id,
                                        {node.name, orig->compute_at_func}, prio,
                                        "stepped compute_at inward along host ladder to " +
                                            orig->compute_at_func + "." + inner_v,
                                        ScheduleLock::Placement);
                        ++inward_added;
                    }
                }
                break;
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_lca_ladder_step_tactic() {
    return std::make_unique<LcaLadderStepTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
