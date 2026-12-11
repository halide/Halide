#include "tactics/TacticHelpers.h"

#include <algorithm>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

void propose_cegar_vector_register_moves(const TacticalContext &ctx,
                                         const ScheduleTree &base_tree,
                                         const FuncNode &node,
                                         const FuncProfileMetrics &metrics,
                                         double alu_per_byte,
                                         std::vector<ScheduleMove> &out) {
    if (node.is_extern) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement == PlacementKind::ComputeInline || orig->stages.empty()) {
        return;
    }

    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const SearchConfig &stune = ctx.tuning.search;
    const bool is_scalarized =
        !is_gpu && (metrics.vector_loads == 0 && metrics.vector_stores == 0 && metrics.scalar_stores > 0);
    const bool high_alu = (metrics.bytes_loaded + metrics.bytes_stored > 0) &&
                          (alu_per_byte > stune.cegar_high_alu_per_byte);
    if (!is_scalarized && !high_alu) {
        return;
    }

    const double prio = ctx.tuning.tactics.local_rewrite_priority;
    if (is_scalarized && !node.is_output &&
        orig->placement == PlacementKind::ComputeAt &&
        !orig->compute_at_func.empty() && !orig->compute_at_var.empty()) {
        const FuncScheduleSpec *cons = base_tree.find_func(orig->compute_at_func);
        if (cons != nullptr && !cons->stages.empty()) {
            const auto &rvars = cons->stages[0].reorder_vars;
            auto it = std::find(rvars.begin(), rvars.end(), orig->compute_at_var);
            if (it != rvars.end() && (it + 1) != rvars.end()) {
                const std::string outer_var = *(it + 1);
                if (!is_fused_source_var(cons->stages[0], outer_var) &&
                    rvars.back() != outer_var) {
                    ScheduleTree cand = base_tree;
                    clear_compute_with_links(cand, node.name);
                    if (attach_sliding_ring(cand, ctx.dag, node.topo_index, orig->compute_at_func,
                                            rvars.back(), outer_var, "", 0)) {
                        emit_local_move(out, "VectorAndLocality", node.name, std::move(cand), node.subgraph_id,
                                        {node.name, orig->compute_at_func}, prio,
                                        "hoisted scalarized producer to StoreAtComputeAt at " +
                                            orig->compute_at_func + "." + outer_var + " to restore SIMD width",
                                        ScheduleLock::Placement | ScheduleLock::Storage);
                    }
                }
            }
        }
    }

    if (is_gpu) {
        return;
    }

    const int natural_v = (std::max)(2, cegar_lanes(node, ctx.hw_model));
    const StageScheduleSpec &st0 = orig->stages[0];
    for (size_t sp_i = 0; sp_i < st0.splits.size(); ++sp_i) {
        const SplitDirective &sp = st0.splits[sp_i];
        if (sp.is_rvar || get_loop_annotation(st0, sp.inner_var) != LoopAnnotation::Vectorize ||
            sp.factor <= natural_v || min_downstream_split_factor(st0, sp.inner_var) != 1) {
            continue;
        }
        ScheduleTree cand = base_tree;
        clear_compute_with_links(cand, node.name);
        int FuncScheduleSpec::*tile_ptr = (orig->tile_x == sp.factor) ? &FuncScheduleSpec::tile_x : nullptr;
        if (update_stage_split_factor(cand, node.topo_index, st0.stage_index, sp_i, natural_v, tile_ptr)) {
            emit_local_move(out, "VectorAndLocality", node.name, std::move(cand), node.subgraph_id,
                            {node.name}, prio,
                            "trimmed vector split on " + sp.old_var + " from " + std::to_string(sp.factor) +
                                " to native " + std::to_string(natural_v) + " lanes to cut register spills",
                            ScheduleLock::Stages | ScheduleLock::SplitFactors);
        }
        break;
    }
}

void propose_cegar_locality_moves(const TacticalContext &ctx,
                                  const ScheduleTree &base_tree,
                                  const FuncNode &node,
                                  const FuncProfileMetrics &metrics,
                                  double alu_per_byte,
                                  std::vector<ScheduleMove> &out) {
    if (node.is_extern || ctx.hw_model.caps.is_gpu) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement != PlacementKind::ComputeRoot || orig->stages.empty() ||
        orig->has_lock(ScheduleLock::Stages)) {
        return;
    }
    const SearchConfig &stune = ctx.tuning.search;
    if (metrics.bytes_loaded + metrics.bytes_stored == 0 ||
        alu_per_byte >= stune.cegar_low_alu_per_byte) {
        return;
    }

    const int natural_v = (std::max)(2, cegar_lanes(node, ctx.hw_model));
    if (node.root_bounds.empty() || node.root_bounds[0].extent_est < natural_v * 32) {
        return;
    }

    const double prio = ctx.tuning.tactics.local_rewrite_priority;
    const StageScheduleSpec &st0 = orig->stages[0];
    const std::string &x_var = node.root_bounds[0].var;
    for (size_t sp_i = 0; sp_i < st0.splits.size(); ++sp_i) {
        const SplitDirective &sp = st0.splits[sp_i];
        if (sp.is_rvar || sp.old_var != x_var ||
            get_loop_annotation(st0, sp.inner_var) != LoopAnnotation::Vectorize ||
            is_fused_source_var(st0, sp.outer_var) ||
            is_var_referenced_externally(base_tree, node.name, sp.outer_var)) {
            continue;
        }
        const int sub_factor = (std::max)(2, stune.cegar_l2_subtile_factor);
        if (node.root_bounds[0].extent_est >= static_cast<int64_t>(sp.factor * sub_factor * 2)) {
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            StageScheduleSpec mst = st0;
            const std::string x_out = sp.outer_var + "_l2o";
            split_loop_in_place(mst, sp.outer_var, x_out, sp.outer_var + "_l2i", sub_factor,
                                st0.stage_index == 0 ? TailStrategy::ShiftInwards : TailStrategy::GuardWithIf,
                                /*is_rvar=*/false);
            for (LoopBinding &lb : mst.bindings) {
                if (lb.var == sp.outer_var && lb.annotation == LoopAnnotation::Parallel) {
                    lb.var = x_out;
                }
            }
            if (tile_and_order_stage(cand, ctx.dag, node.topo_index, std::move(mst))) {
                if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                    fs->tile_x = sp.factor * sub_factor;
                }
                emit_local_move(out, "VectorAndLocality", node.name, std::move(cand), node.subgraph_id,
                                {node.name}, prio,
                                "sub-tiled " + x_var + " into " + std::to_string(sp.factor * sub_factor) +
                                    "-element L2 chunks to improve cache locality",
                                ScheduleLock::Stages);
            }
        }
        break;
    }
}

class VectorAndLocalityTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "VectorAndLocality";
    }
    uint32_t triggers() const override {
        return TacticTrigger::ComputeBound | TacticTrigger::MemoryBound;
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
            const double alu_per_byte = estimate_func_alu_per_byte(node, metrics);
            propose_cegar_vector_register_moves(ctx, base_tree, node, metrics, alu_per_byte, out);
            propose_cegar_locality_moves(ctx, base_tree, node, metrics, alu_per_byte, out);
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_vector_and_locality_tactic() {
    return std::make_unique<VectorAndLocalityTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
