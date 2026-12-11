#include "tactics/TacticHelpers.h"

#include <algorithm>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

struct TileAxis {
    std::string dim;
    int FuncScheduleSpec::*tile;
    int FuncScheduleSpec::*cross_tile;
    int skip_split;
    int min_vectorized_factor;
    int min_factor;
    int max_factor;
    bool keep_inner_splits_divisible;
};

int propose_tile_axis_moves(const ScheduleTree &base_tree,
                            const FuncScheduleSpec &orig,
                            const FuncNode &node,
                            const TileAxis &axis,
                            const HardwareModel &hw_model,
                            const TacticsConfig &ttune,
                            std::vector<ScheduleMove> &out) {
    const StageScheduleSpec &st0 = orig.stages[0];
    const int cur_tile = orig.*axis.tile;
    int split_idx = -1;
    for (size_t i = 0; i < st0.splits.size(); ++i) {
        if (static_cast<int>(i) == axis.skip_split) {
            continue;
        }
        const SplitDirective &sp = st0.splits[i];
        if (!sp.is_rvar && (sp.old_var == axis.dim || (cur_tile > 1 && sp.factor == cur_tile))) {
            split_idx = static_cast<int>(i);
            break;
        }
    }
    if (split_idx < 0) {
        return -1;
    }

    const SplitDirective &tile_sp = st0.splits[static_cast<size_t>(split_idx)];
    const int old_f = tile_sp.factor;
    const LoopAnnotation inner_ann = get_loop_annotation(st0, tile_sp.inner_var);
    const int inner_min = min_downstream_split_factor(st0, tile_sp.inner_var);
    const int min_f = (std::max)(inner_min, inner_ann == LoopAnnotation::Vectorize ?
                                                axis.min_vectorized_factor :
                                                axis.min_factor);

    for (int new_f : {(std::max)(1, old_f / 2), old_f * 2}) {
        if (new_f < min_f || new_f > axis.max_factor || new_f == old_f) {
            continue;
        }
        if (axis.keep_inner_splits_divisible && inner_min > 1 && (new_f % inner_min) != 0) {
            continue;
        }
        if (hw_model.caps.is_gpu && inner_ann == LoopAnnotation::GPULane &&
            new_f > hw_model.caps.warp_width) {
            continue;
        }
        if (hw_model.caps.is_gpu &&
            (inner_ann == LoopAnnotation::GPUThread || inner_ann == LoopAnnotation::GPULane)) {
            const int cross = (std::max)(1, orig.*axis.cross_tile);
            if (new_f * cross >
                (std::max)(ttune.min_gpu_threads_per_block, hw_model.caps.max_gpu_workgroup_threads)) {
                continue;
            }
        }
        ScheduleTree cand = base_tree;
        clear_compute_with_links(cand, node.name);
        if (update_stage_split_factor(cand, node.topo_index, st0.stage_index,
                                      static_cast<size_t>(split_idx), new_f, axis.tile, axis.dim)) {
            emit_local_move(out, "TileAndUnroll", node.name, std::move(cand), node.subgraph_id,
                            {node.name}, ttune.local_rewrite_priority,
                            "resized " + axis.dim + " tile split from " + std::to_string(old_f) +
                                " to " + std::to_string(new_f),
                            ScheduleLock::Stages | ScheduleLock::SplitFactors);
        }
    }
    return split_idx;
}

void propose_active_stage_unroll_moves(const TacticalContext &ctx,
                                       const ScheduleTree &base_tree,
                                       const FuncScheduleSpec &orig,
                                       const FuncNode &node,
                                       bool only_rvar_splits,
                                       std::vector<ScheduleMove> &out) {
    if (orig.has_lock(ScheduleLock::Stages) || orig.has_lock(ScheduleLock::SplitFactors)) {
        return;
    }
    const double prio = ctx.tuning.tactics.local_rewrite_priority;
    const size_t target_stage_pos = orig.stages.size() > 1 ? (orig.stages.size() - 1) : 0;
    const StageScheduleSpec &active_st = orig.stages[target_stage_pos];

    int existing_unroll_split = -1;
    std::string existing_unroll_var;
    for (size_t i = 0; i < active_st.splits.size(); ++i) {
        const SplitDirective &sp = active_st.splits[i];
        if (only_rvar_splits && !sp.is_rvar) {
            continue;
        }
        if (get_loop_annotation(active_st, sp.inner_var) == LoopAnnotation::Unroll &&
            min_downstream_split_factor(active_st, sp.inner_var) == 1) {
            existing_unroll_split = static_cast<int>(i);
            existing_unroll_var = sp.inner_var;
            break;
        }
    }

    for (int u : {1, 2, 4}) {
        if (u == orig.unroll_factor) {
            continue;
        }
        if (existing_unroll_split >= 0) {
            ScheduleTree cand = base_tree;
            StageScheduleSpec new_st = active_st;
            if (u == 1) {
                set_loop_annotation(new_st, existing_unroll_var, LoopAnnotation::Serial);
            } else {
                new_st.splits[static_cast<size_t>(existing_unroll_split)].factor = u;
                set_loop_annotation(new_st, existing_unroll_var, LoopAnnotation::Unroll);
            }
            if (tile_and_order_stage(cand, ctx.dag, node.topo_index, std::move(new_st))) {
                if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                    fs->unroll_factor = u;
                }
                emit_local_move(out, "TileAndUnroll", node.name, std::move(cand), node.subgraph_id,
                                {node.name}, prio,
                                u == 1 ? ("removed unroll on " + existing_unroll_var + " to reduce register pressure") :
                                         ("adjusted unroll factor on " + existing_unroll_var + " to " + std::to_string(u)),
                                ScheduleLock::Stages | ScheduleLock::SplitFactors);
            }
            continue;
        }
        if (u <= 1) {
            continue;
        }
        for (const std::string &rv : active_st.reorder_vars) {
            if (get_loop_annotation(active_st, rv) != LoopAnnotation::Serial ||
                is_fused_source_var(active_st, rv) ||
                is_var_referenced_externally(base_tree, node.name, rv)) {
                continue;
            }
            bool is_rvar = false;
            bool is_seq_rvar = false;
            classify_stage_loop_rvar(node, active_st.stage_index, rv, is_rvar, is_seq_rvar);
            if (is_seq_rvar || (only_rvar_splits && !is_rvar)) {
                continue;
            }
            ScheduleTree cand = base_tree;
            StageScheduleSpec new_st = active_st;
            const std::string u_inner = rv + "_cd_ui";
            split_loop_in_place(new_st, rv, rv + "_cd_uo", u_inner, u, TailStrategy::GuardWithIf, is_rvar);
            set_loop_annotation(new_st, u_inner, LoopAnnotation::Unroll, is_rvar);
            if (tile_and_order_stage(cand, ctx.dag, node.topo_index, std::move(new_st))) {
                if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                    fs->unroll_factor = u;
                }
                emit_local_move(out, "TileAndUnroll", node.name, std::move(cand), node.subgraph_id,
                                {node.name}, prio,
                                "unrolled " + rv + " by " + std::to_string(u) + "x for instruction-level parallelism",
                                ScheduleLock::Stages | ScheduleLock::SplitFactors);
            }
            break;
        }
    }
}

class TileAndUnrollTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "TileAndUnroll";
    }
    uint32_t triggers() const override {
        return TacticTrigger::MemoryBound | TacticTrigger::ComputeBound;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        const HardwareModel &hw_model = ctx.hw_model;
        const TacticsConfig &ttune = ctx.tuning.tactics;
        const bool is_gpu = hw_model.caps.is_gpu;

        for (int b_idx : resolve_cegar_bottlenecks(ctx)) {
            if (b_idx < 0 || b_idx >= static_cast<int>(ctx.dag.nodes.size())) {
                continue;
            }
            const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(b_idx)];
            const FuncScheduleSpec *orig = base_tree.find_func(node.name);
            if (orig == nullptr || orig->placement == PlacementKind::ComputeInline || orig->stages.empty() ||
                orig->has_lock(ScheduleLock::SplitFactors) || orig->has_lock(ScheduleLock::Stages)) {
                continue;
            }
            if (node.stages.empty() || node.stages[0].pure_dims.empty()) {
                continue;
            }

            const int natural_v = cegar_lanes(node, hw_model);
            bool has_gpu_block_reg_link = is_gpu && orig->memory_type == MemoryType::Register;
            if (is_gpu && !has_gpu_block_reg_link) {
                for (const FuncScheduleSpec &fs : base_tree.funcs) {
                    if (fs.placement == PlacementKind::ComputeAt &&
                        fs.compute_at_func == node.name &&
                        fs.memory_type == MemoryType::Register) {
                        has_gpu_block_reg_link = true;
                        break;
                    }
                }
            }
            if (!has_gpu_block_reg_link) {
                const TileAxis x_axis{node.stages[0].pure_dims[0].var, &FuncScheduleSpec::tile_x,
                                      &FuncScheduleSpec::tile_y, /*skip_split=*/-1,
                                      /*min_vectorized_factor=*/natural_v, /*min_factor=*/2,
                                      ttune.max_tile_x_factor,
                                      /*keep_inner_splits_divisible=*/true};
                const int tx_split_idx =
                    propose_tile_axis_moves(base_tree, *orig, node, x_axis, hw_model, ttune, out);
                if (node.stages[0].pure_dims.size() >= 2) {
                    const TileAxis y_axis{node.stages[0].pure_dims[1].var, &FuncScheduleSpec::tile_y,
                                          &FuncScheduleSpec::tile_x, tx_split_idx,
                                          /*min_vectorized_factor=*/1, /*min_factor=*/1,
                                          ttune.max_tile_y_factor,
                                          /*keep_inner_splits_divisible=*/false};
                    propose_tile_axis_moves(base_tree, *orig, node, y_axis, hw_model, ttune, out);
                }
            }
            propose_active_stage_unroll_moves(ctx, base_tree, *orig, node, has_gpu_block_reg_link, out);
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_tile_and_unroll_tactic() {
    return std::make_unique<TileAndUnrollTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
