#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

void propose_gather_scatter_moves(const TacticalContext &ctx,
                                  const ScheduleTree &base_tree,
                                  const FuncNode &node,
                                  const FuncProfileMetrics &metrics,
                                  std::vector<ScheduleMove> &out) {
    if (metrics.gathers + metrics.scatters == 0) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement == PlacementKind::ComputeInline || orig->stages.empty()) {
        return;
    }
    if (node.stages.empty() || node.stages[0].pure_dims.size() < 2) {
        return;
    }
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    if (!node.is_output && !node.is_extern && !node.is_structural_cut && node.root_bounds.size() >= 2 &&
        !orig->has_lock(ScheduleLock::Storage)) {
        ScheduleTree cand = base_tree;
        const std::string &d0 = node.root_bounds[0].var;
        const bool currently_planar = orig->storage_order.empty() || orig->storage_order[0] == d0;
        if (currently_planar) {
            std::vector<std::string> order;
            if (node.root_bounds.size() >= 3) {
                order.push_back(node.root_bounds[2].var);
                order.push_back(node.root_bounds[0].var);
                order.push_back(node.root_bounds[1].var);
                for (size_t d = 3; d < node.root_bounds.size(); ++d) {
                    order.push_back(node.root_bounds[d].var);
                }
            } else {
                order.push_back(node.root_bounds[1].var);
                order.push_back(node.root_bounds[0].var);
            }
            const std::string align_dim = order[0];
            if (align_and_order_storage(cand, node.topo_index, order, align_dim, 0)) {
                emit_local_move(out, "ReorderStorage:GatherScatterLayout", node.name, std::move(cand), node.subgraph_id,
                                {node.name}, prio,
                                "transposed storage order to put " + align_dim +
                                    " innermost to reduce gather/scatter strides",
                                ScheduleLock::Storage);
            }
        } else {
            if (align_and_order_storage(cand, node.topo_index, {}, "", 0,
                                        /*reset_storage_order=*/true, /*clear_alignment=*/true)) {
                emit_local_move(out, "ReorderStorage:GatherScatterLayout", node.name, std::move(cand), node.subgraph_id,
                                {node.name}, prio,
                                "restored planar storage order to improve contiguous gather/scatter access",
                                ScheduleLock::Storage);
            }
        }
    }

    const StageScheduleSpec &st0 = orig->stages[0];
    if (orig->has_lock(ScheduleLock::Stages) || st0.stage_index != 0 || st0.reorder_vars.size() < 2) {
        return;
    }
    const std::string &v0 = st0.reorder_vars[0];
    const std::string &v1 = st0.reorder_vars[1];
    const LoopAnnotation a0 = get_loop_annotation(st0, v0);
    const LoopAnnotation a1 = get_loop_annotation(st0, v1);

    const bool safe_to_swap =
        a0 != LoopAnnotation::Parallel && a1 != LoopAnnotation::Parallel &&
        a0 != LoopAnnotation::GPUBlock && a1 != LoopAnnotation::GPUBlock &&
        !is_var_referenced_externally(base_tree, node.name, v0) &&
        !is_var_referenced_externally(base_tree, node.name, v1);
    if (!safe_to_swap) {
        return;
    }

    ScheduleTree cand = base_tree;
    clear_compute_with_links(cand, node.name);
    StageScheduleSpec new_st = st0;
    std::swap(new_st.reorder_vars[0], new_st.reorder_vars[1]);

    if (a0 == LoopAnnotation::Vectorize && a1 == LoopAnnotation::Serial) {
        for (SplitDirective &sp : new_st.splits) {
            if (sp.inner_var == v1 && !sp.is_rvar) {
                if (orig->has_lock(ScheduleLock::SplitFactors)) {
                    break;
                }
                sp.factor = (std::max)(sp.factor, cegar_lanes(node, ctx.hw_model));
                set_loop_annotation(new_st, v0, LoopAnnotation::Serial);
                set_loop_annotation(new_st, v1, LoopAnnotation::Vectorize);
                if (tile_and_order_stage(cand, ctx.dag, node.topo_index, std::move(new_st))) {
                    emit_local_move(out, "ReorderStorage:GatherScatterLayout", node.name, std::move(cand), node.subgraph_id,
                                    {node.name}, prio,
                                    "swapped inner loops (" + v0 + ", " + v1 + ") and re-vectorized " + v1 +
                                        " to avoid gather/scatter SIMD penalty",
                                    ScheduleLock::Stages);
                }
                break;
            }
        }
    } else if (a0 != LoopAnnotation::Vectorize) {
        if (tile_and_order_stage(cand, ctx.dag, node.topo_index, std::move(new_st))) {
            emit_local_move(out, "ReorderStorage:GatherScatterLayout", node.name, std::move(cand), node.subgraph_id,
                            {node.name}, prio,
                            "swapped inner loops (" + v0 + ", " + v1 + ") to improve gather/scatter locality",
                            ScheduleLock::Stages);
        }
    }
}

void propose_cross_cut_storage_order_moves(const TacticalContext &ctx,
                                           const ScheduleTree &base_tree,
                                           const FuncNode &node,
                                           std::vector<ScheduleMove> &out) {
    if (node.is_output || node.is_extern || node.root_bounds.size() < 2 || node.consumers.empty()) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (!orig || orig->placement != PlacementKind::ComputeRoot || orig->has_lock(ScheduleLock::Storage)) {
        return;
    }
    const std::vector<std::string> p_args = get_pure_storage_args(node);
    if (p_args.size() < 2) {
        return;
    }
    const double prio = ctx.tuning.tactics.local_rewrite_priority;
    for (const std::string &cname : node.consumers) {
        const FuncNode *cn = ctx.dag.find_node(cname);
        if (!cn || cn->preferred_reuse_lane_dim < 1 ||
            static_cast<size_t>(cn->preferred_reuse_lane_dim) >= p_args.size()) {
            continue;
        }
        const int target_dim = cn->preferred_reuse_lane_dim;
        std::vector<std::string> new_order;
        new_order.reserve(p_args.size());
        new_order.push_back(p_args[static_cast<size_t>(target_dim)]);
        for (size_t d = 0; d < p_args.size(); ++d) {
            if (static_cast<int>(d) != target_dim) {
                new_order.push_back(p_args[d]);
            }
        }
        if (orig->storage_order == new_order) {
            continue;
        }
        ScheduleTree cand = base_tree;
        const std::string inner_dim = new_order[0];
        if (align_and_order_storage(cand, node.topo_index, new_order, inner_dim, 0)) {
            emit_local_move(out, "ReorderStorage:AlignStorage", node.name, std::move(cand), node.subgraph_id,
                            {node.name}, prio,
                            "reordered storage so consumer reuse dimension " + inner_dim + " is unit-stride",
                            ScheduleLock::Storage);
        }
        break;
    }
}

class ReorderStorageTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "ReorderStorage";
    }
    uint32_t triggers() const override {
        return TacticTrigger::CegarPhase | TacticTrigger::GatherScatter | TacticTrigger::MemoryBound;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        for (int b_idx : resolve_cegar_bottlenecks(ctx)) {
            if (b_idx < 0 || b_idx >= static_cast<int>(ctx.dag.nodes.size())) {
                continue;
            }
            const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(b_idx)];
            const FuncProfileMetrics metrics = lookup_func_metrics(ctx, node.name);
            propose_gather_scatter_moves(ctx, base_tree, node, metrics, out);
            propose_cross_cut_storage_order_moves(ctx, base_tree, node, out);
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_reorder_storage_tactic() {
    return std::make_unique<ReorderStorageTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
