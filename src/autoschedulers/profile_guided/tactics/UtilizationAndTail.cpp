#include "tactics/TacticHelpers.h"

#include <algorithm>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

void propose_cegar_utilization_moves(const TacticalContext &ctx,
                                     const ScheduleTree &base_tree,
                                     const FuncNode &node,
                                     const FuncProfileMetrics &metrics,
                                     std::vector<ScheduleMove> &out) {
    if (node.is_extern || ctx.hw_model.caps.is_gpu) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement != PlacementKind::ComputeRoot || orig->stages.empty()) {
        return;
    }

    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const int eff_threads = (std::max)(1, hw.core_topology.effective_threads());
    if (eff_threads <= 1) {
        return;
    }

    const SearchConfig &stune = ctx.tuning.search;
    const double eta = metrics.avg_active_threads > 0.0 ?
                           (metrics.avg_active_threads / static_cast<double>(eff_threads)) :
                           1.0;
    const bool underutilized = (eta < stune.cegar_low_utilization_ratio) ||
                               (metrics.parallel_tasks > 0 &&
                                static_cast<int>(metrics.parallel_tasks) < 2 * eff_threads);
    if (!underutilized) {
        return;
    }

    const double prio = ctx.tuning.tactics.local_rewrite_priority;
    const StageScheduleSpec &st0 = orig->stages[0];
    if (!orig->has_lock(ScheduleLock::Stages) && st0.fuses.empty() && st0.reorder_vars.size() >= 3) {
        const std::string &v_inner = st0.reorder_vars[st0.reorder_vars.size() - 2];
        const std::string &v_outer = st0.reorder_vars.back();
        const LoopAnnotation a_inner = get_loop_annotation(st0, v_inner);
        const LoopAnnotation a_outer = get_loop_annotation(st0, v_outer);
        if (a_inner == LoopAnnotation::Serial &&
            (a_outer == LoopAnnotation::Parallel || a_outer == LoopAnnotation::Serial) &&
            !is_var_referenced_externally(base_tree, node.name, v_inner) &&
            !is_var_referenced_externally(base_tree, node.name, v_outer)) {
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            StageScheduleSpec mst = st0;
            const std::string par_fused = v_outer + "_cegar_par";
            set_loop_annotation(mst, v_outer, LoopAnnotation::Serial);
            mst.fuses.push_back(FuseDirective{v_inner, v_outer, par_fused});
            mst.reorder_vars.pop_back();
            mst.reorder_vars.back() = par_fused;
            set_loop_annotation(mst, par_fused, LoopAnnotation::Parallel);
            if (tile_and_order_stage(cand, ctx.dag, node.topo_index, std::move(mst))) {
                emit_local_move(out, "UtilizationAndTail", node.name, std::move(cand), node.subgraph_id,
                                {node.name}, prio,
                                "fused outer loops (" + v_inner + ", " + v_outer +
                                    ") into parallel work to raise thread utilization",
                                ScheduleLock::Stages);
            }
        }
    }

    if (!orig->has_lock(ScheduleLock::Stages) && st0.stage_index == 0 && !ctx.hw_model.caps.sanitizer_active) {
        for (size_t sp_i = 0; sp_i < st0.splits.size(); ++sp_i) {
            const SplitDirective &sp = st0.splits[sp_i];
            if (sp.is_rvar || sp.tail != TailStrategy::GuardWithIf) {
                continue;
            }
            int64_t dim_ext = 0;
            for (const DimBound &db : node.root_bounds) {
                if (db.var == sp.old_var) {
                    dim_ext = db.extent_est;
                    break;
                }
            }
            if (dim_ext < 2 * static_cast<int64_t>(sp.factor)) {
                continue;
            }
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            StageScheduleSpec mst = st0;
            mst.splits[sp_i].tail = TailStrategy::ShiftInwards;
            if (tile_and_order_stage(cand, ctx.dag, node.topo_index, std::move(mst))) {
                emit_local_move(out, "UtilizationAndTail", node.name, std::move(cand), node.subgraph_id,
                                {node.name}, prio,
                                "switched " + sp.old_var + " split tail from GuardWithIf to ShiftInwards to remove boundary branches",
                                ScheduleLock::Stages);
            }
        }
    }

    const int elem_bytes = (std::max)(1, !node.output_types.empty() ? node.output_types[0].bytes() : 4);
    const int natural_v = (std::max)(2, cegar_lanes(node, ctx.hw_model));
    const int cache_line_elems =
        (std::max)(natural_v,
                   (hw.cache_hierarchy.cache_line_bytes > 0 ?
                        hw.cache_hierarchy.cache_line_bytes :
                        64) /
                       elem_bytes);
    if (!node.is_output && !node.root_bounds.empty() && orig->align_modulus < cache_line_elems &&
        !orig->has_lock(ScheduleLock::Storage)) {
        ScheduleTree cand = base_tree;
        const std::string align_dim =
            !orig->storage_order.empty() ? orig->storage_order[0] : node.root_bounds[0].var;
        if (align_and_order_storage(cand, node.topo_index, {}, align_dim, cache_line_elems)) {
            emit_local_move(out, "UtilizationAndTail", node.name, std::move(cand), node.subgraph_id,
                            {node.name}, prio,
                            "aligned storage along " + align_dim + " to " +
                                std::to_string(cache_line_elems) + "-element cache lines to prevent false sharing",
                            ScheduleLock::Storage);
        }
    }
}

class UtilizationAndTailTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "UtilizationAndTail";
    }
    uint32_t triggers() const override {
        return TacticTrigger::LowParallelism;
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
            propose_cegar_utilization_moves(ctx, base_tree, node, metrics, out);
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_utilization_and_tail_tactic() {
    return std::make_unique<UtilizationAndTailTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
