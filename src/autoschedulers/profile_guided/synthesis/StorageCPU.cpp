#include "synthesis/Storage.h"

#include "analysis/Dataflow.h"
#include "schedule/State.h"
#include "util/SaturatingMath.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Largest scanline span folded into an explicit `fold_storage` ring.
constexpr int64_t kMaxExplicitFoldRows = 128;

}  // namespace

// Folds monotonic sliding rings (including multi-octave upsampling pyramids and multi-stage
// stencil chains) into an explicit power-of-two `fold_storage` whenever the scanline warm-up
// span `yi_prod_box[1]` is at most `kMaxExplicitFoldRows`.
void try_fold_sliding_storage(FuncScheduleSpec &spec,
                              const PlacementContext &ctx,
                              const LatticeSite &site,
                              bool can_slide_func,
                              const std::vector<int64_t> &yi_prod_box,
                              int64_t max_span_y) {
    const FuncNode &node = ctx.dag.nodes[site.idx];
    const bool has_downsample_out = any_outgoing_edge(ctx.dag, node, [](const FuncNode &, const EdgeFootprint &ef) {
        return ef.is_downsample;
    });

    if (can_slide_func &&
        ctx.cpu_cfg.enable_explicit_fold &&
        !node.is_wrapper &&
        !has_downsample_out &&
        num_func_stages(node) <= 2 &&
        site.read_sites.size() <= 2) {
        std::vector<std::string> p_args = get_pure_storage_args(node);
        if (p_args.size() >= 2 && ctx.cpu_cfg.tile_y >= 4) {
            int64_t y_ext = node.root_bounds.size() > 1 ? node.root_bounds[1].extent_est : 0;
            int64_t y_safe = node.root_bounds.size() > 1 ?
                                 min_safe_extent_for_dim(node, ctx.trace, node.root_bounds[1]) :
                                 0;
            const int explicit_fold_k = next_power_of_two_int(
                (std::max)(yi_prod_box[1], max_span_y) + 1);
            if (yi_prod_box[1] >= 2 && yi_prod_box[1] <= kMaxExplicitFoldRows &&
                y_ext > explicit_fold_k * 2 &&
                y_safe > explicit_fold_k) {
                StorageFoldSpec fold;
                fold.dim_var = p_args[1];
                fold.factor = explicit_fold_k;
                fold.fold_forward = true;
                spec.fold_storage = fold;
            }
        }
    }
}

// Forward-topological pass for guarded CPU `.async()` double-buffering on leaf folded
// `StoreAtComputeAt` stages after all upstream placements in `sg` are finalized.
void mark_async_ring_producers(PlacementState &state,
                               ScheduleTree &tree,
                               const PlacementContext &ctx,
                               const Subgraph &sg) {
    if (!ctx.gtune.enable_cpu_async || !ctx.cpu_cfg.enable_async_ring ||
        !ctx.caps.supports_cpu_threads) {
        return;
    }
    for (int idx : sg.func_indices) {
        if (state.async_count >= ctx.gtune.max_async_producers_per_subgraph) {
            break;
        }
        const FuncNode &node = ctx.dag.nodes[idx];
        FuncScheduleSpec &spec = tree.funcs[idx];
        if (spec.placement != PlacementKind::StoreAtComputeAt ||
            !spec.fold_storage.has_value() ||
            spec.fold_storage->factor < 2 ||
            !spec.fold_storage->fold_forward ||
            is_extern_func(node) ||
            node.num_tuple_elements != 1 ||
            num_func_stages(node) != 1 ||
            total_node_work_ops(node) < static_cast<int64_t>(ctx.gtune.min_parallel_work_ops) * 4) {
            continue;
        }
        bool all_upstreams_safe = true;
        std::vector<int> p_stack = {idx};
        std::unordered_set<int> visited_up;
        while (!p_stack.empty() && all_upstreams_safe) {
            const int cur_u = p_stack.back();
            p_stack.pop_back();
            for (const std::string &up_name : ctx.dag.nodes[cur_u].producers) {
                const FuncNode *up_n = ctx.dag.find_node(up_name);
                if (!up_n || !visited_up.insert(up_n->topo_index).second) {
                    continue;
                }
                const FuncScheduleSpec &up_sp = tree.funcs[up_n->topo_index];
                if (up_sp.placement == PlacementKind::ComputeInline) {
                    p_stack.push_back(up_n->topo_index);
                } else if (up_sp.placement != PlacementKind::ComputeRoot) {
                    all_upstreams_safe = false;
                    break;
                }
            }
        }
        if (all_upstreams_safe) {
            spec.hoist_storage = false;
            spec.async_producer = true;
            ++state.async_count;
        }
    }
}

// Adds up to two `.prefetch()`s of large `ComputeRoot` producers along the innermost serial
// scanline loop of each CPU `ComputeRoot` stage in `sg`.
void attach_cpu_prefetches(const PlacementState &state,
                           ScheduleTree &tree,
                           const PlacementContext &ctx,
                           const Subgraph &sg) {
    if (!ctx.cpu_cfg.enable_prefetch || ctx.gtune.cpu_prefetch_offset <= 0) {
        return;
    }
    for (int idx : sg.func_indices) {
        const FuncNode &node = ctx.dag.nodes[idx];
        FuncScheduleSpec &spec = tree.funcs[idx];
        if (is_extern_func(node) || spec.placement != PlacementKind::ComputeRoot || spec.stages.empty()) {
            continue;
        }
        StageScheduleSpec &st0 = spec.stages[0];
        SimulatedStage sim = simulate_stage_loops(node, ctx.trace, st0);
        if (!sim.valid || sim.inner_to_outer.size() < 2) {
            continue;
        }
        std::string scan_var;
        for (const SimulatedLoop &sl : sim.inner_to_outer) {
            if (!sl.is_rvar && sl.annotation == LoopAnnotation::Serial && sl.total_extent_est >= 4) {
                scan_var = sl.var;
                break;
            }
        }
        if (scan_var.empty()) {
            continue;
        }
        for (const std::string &pname : node.producers) {
            if (st0.prefetches.size() >= 2) {
                break;
            }
            const FuncNode *pnode = ctx.dag.find_node(pname);
            if (!pnode || is_extern_func(*pnode) ||
                tree.funcs[pnode->topo_index].placement != PlacementKind::ComputeRoot ||
                static_cast<uint64_t>(pnode->estimated_root_bytes) < state.budgets.l1_budget) {
                continue;
            }
            st0.prefetches.push_back(PrefetchSpec{pnode->name, scan_var, scan_var, ctx.gtune.cpu_prefetch_offset});
        }
    }
}

namespace {

// Finds the innermost non-vectorized pure scanline loop (and total outer pure trip count) of a
// scalar scatter update stage on `node`. Returns empty string if no eligible scatter stage exists.
std::string find_scatter_scanline_anchor(const FuncNode &node,
                                         const FuncScheduleSpec &spec,
                                         const TraceReport *trace,
                                         int64_t &outer_pure_ext_out) {
    outer_pure_ext_out = 1;
    for (size_t si = 1; si < node.stages.size(); ++si) {
        if (!node.stages[si].has_scatter_store || node.stages[si].rvars.empty()) {
            continue;
        }
        const StageScheduleSpec *u_st = nullptr;
        for (const StageScheduleSpec &cand_st : spec.stages) {
            if (cand_st.stage_index == static_cast<int>(si)) {
                u_st = &cand_st;
                break;
            }
        }
        if (!u_st) {
            continue;
        }
        const SimulatedStage u_sim = simulate_stage_loops(node, trace, *u_st);
        if (!u_sim.valid) {
            continue;
        }
        const bool rvar_vectorized = std::any_of(
            u_sim.inner_to_outer.begin(), u_sim.inner_to_outer.end(),
            [](const SimulatedLoop &sl) {
                return sl.is_rvar && sl.annotation == LoopAnnotation::Vectorize;
            });
        if (rvar_vectorized) {
            continue;
        }
        std::string scan_var;
        for (const SimulatedLoop &sl : u_sim.inner_to_outer) {
            if (sl.is_rvar || sl.annotation == LoopAnnotation::Vectorize) {
                continue;
            }
            if (scan_var.empty()) {
                scan_var = sl.var;
            }
            outer_pure_ext_out = saturating_mul_i64(outer_pure_ext_out, (std::max)(int64_t{1}, sl.total_extent_est));
        }
        if (!scan_var.empty()) {
            return scan_var;
        }
    }
    return {};
}

}  // namespace

// Vectorized L1 scanline `SplitCone` (`p.clone_in(scatter_cons)`) for pure conversions
// (such as an RGB->luma conversion) shared with or inlined into a scalar scatter RVar stage,
// avoiding scalar per-bin recomputation while keeping downstream consumers fused/inlined.
void attach_scatter_scanline_cones(const PlacementState &state,
                                   ScheduleTree &tree,
                                   const PlacementContext &ctx,
                                   const Subgraph &sg) {
    for (int idx : sg.func_indices) {
        const FuncNode &node = ctx.dag.nodes[idx];
        const FuncScheduleSpec &spec = tree.funcs[idx];
        if (is_extern_func(node) || spec.placement != PlacementKind::ComputeRoot) {
            continue;
        }
        int64_t outer_pure_ext = 1;
        const std::string scan_var = find_scatter_scanline_anchor(node, spec, ctx.trace, outer_pure_ext);
        if (scan_var.empty()) {
            continue;
        }

        for (const std::string &pname : node.producers) {
            const FuncNode *pnode = ctx.dag.find_node(pname);
            if (!pnode || is_extern_func(*pnode) || !can_inline_func(*pnode) ||
                pnode->stages.size() != 1 || pnode->is_wrapper ||
                pnode->num_tuple_elements != 1 || pnode->producers.empty() ||
                pnode->root_bounds.empty()) {
                continue;
            }
            const int64_t p_ops = total_node_alu_ops(*pnode);
            if (p_ops < 3 || p_ops > ctx.gtune.max_inlined_ast_ops) {
                continue;
            }
            FuncScheduleSpec &espec = tree.funcs[pnode->topo_index];
            if (espec.has_lock(ScheduleLock::Placement) ||
                (pnode->consumers.size() < 2 && espec.placement != PlacementKind::ComputeInline)) {
                continue;
            }
            const bool already_staged = std::any_of(
                espec.stagings.begin(), espec.stagings.end(),
                [&](const StagingSpec &vn) {
                    return (vn.kind == StagingKind::SplitCone || vn.kind == StagingKind::WrapEdge) &&
                           (vn.effective_anchor_func() == node.name ||
                            std::find(vn.consumer_funcs.begin(), vn.consumer_funcs.end(),
                                      node.name) != vn.consumer_funcs.end());
                });
            if (already_staged) {
                continue;
            }
            const int nat_v = natural_vector_lanes(*pnode, ctx.hw);
            const int elem_bits = (std::max)(8, pnode->bytes_per_point * 8);
            const int wide_v = (std::max)(nat_v, (std::max)(128, ctx.hw.simd.vector_bits * 2) / elem_bits);
            if (pnode->root_bounds[0].extent_est < static_cast<int64_t>(nat_v) * 2) {
                continue;
            }
            const uint64_t est_scan_bytes = static_cast<uint64_t>(
                (std::max)(int64_t{1}, pnode->estimated_root_bytes) /
                (std::max)(int64_t{1}, outer_pure_ext));
            if (est_scan_bytes == 0 || est_scan_bytes > state.budgets.l1_budget / 2) {
                continue;
            }
            StagingSpec vn;
            vn.kind = StagingKind::SplitCone;
            vn.consumer_funcs.push_back(node.name);
            vn.anchor_func = node.name;
            vn.compute_at_var = scan_var;
            vn.memory_type = MemoryType::Stack;
            vn.vec_lanes = wide_v;
            vn.est_bytes = est_scan_bytes;
            espec.stagings.push_back(std::move(vn));
        }
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
