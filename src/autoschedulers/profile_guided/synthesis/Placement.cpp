#include "synthesis/Placement.h"

#include "analysis/Dataflow.h"
#include "analysis/Fusion.h"
#include "hardware/Model.h"
#include "schedule/Guards.h"
#include "schedule/State.h"
#include "synthesis/CandidateConfig.h"
#include "synthesis/Storage.h"
#include "synthesis/TensorTiler.h"
#include "synthesis/Tiling.h"
#include "util/SaturatingMath.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Fallback sizes when the hardware profile omits them.
constexpr uint64_t kDefaultL1DBytes = 32768;
constexpr uint64_t kDefaultL2Bytes = 1048576;
constexpr uint64_t kDefaultThreadStackBytes = 1048576;
constexpr uint64_t kDefaultGPUSharedBudgetBytes = 24576;

// Largest `RVar` slice extent pinned with `bound_extent` on a dim bound 1:1 to an `RVar`.
constexpr int64_t kMaxBoundedRVarSliceExtent = 128;
// Largest compile-time-constant trailing channel extent a thread may read whole.
constexpr int64_t kMaxThreadPrivateChannelExtent = 8;
// Inlining evaluations above this multiple of the producer's points count as broadcasting.
constexpr double kBroadcastEvalSlack = 1.1;
// GPU gather tables / grids at least this large are inlined instead of materialized.
constexpr uint64_t kLargeGpuTableBytes = uint64_t{64} << 20;

struct RVarFusionCandidate {
    bool valid = false;
    int lcp_pos = -1;
    std::vector<int64_t> box_extents;
    uint64_t box_bytes = 0;
};

// Computes per-thread/workgroup L1D, sliding-segment L1D, L2, and GPU shared-memory byte budgets
// from `hw` and `gtune`. Pure function with no side effects.
CacheBudgets compute_cache_budgets(const HardwareProfile &hw,
                                   const GrammarConfig &gtune) {
    CacheBudgets budgets;
    const uint64_t l1_bytes = hw.cache_hierarchy.l1d_bytes_per_core > 0 ?
                                  hw.cache_hierarchy.l1d_bytes_per_core :
                                  kDefaultL1DBytes;
    budgets.l1_budget = static_cast<uint64_t>(gtune.l1d_budget_fraction * static_cast<double>(l1_bytes));
    budgets.sliding_l1_segment_budget =
        static_cast<uint64_t>(gtune.sliding_l1_segment_mult * static_cast<double>(l1_bytes));

    const int smt = (std::max)(1, hw.core_topology.smt_threads_per_core);
    const int cluster_cores = hw.cache_hierarchy.l2_shared_across_cluster ?
                                  (std::max)(1, hw.cache_hierarchy.cores_per_l2_cluster) :
                                  1;
    const uint64_t l2_bytes = hw.cache_hierarchy.l2_bytes_per_core > 0 ?
                                  hw.cache_hierarchy.l2_bytes_per_core :
                                  kDefaultL2Bytes;
    const double eff_sharers =
        static_cast<double>(cluster_cores) * (smt > 1 ? gtune.l2_smt_sharer_factor : 1.0);
    budgets.l2_budget =
        static_cast<uint64_t>(gtune.l2_budget_fraction * static_cast<double>(l2_bytes) / eff_sharers);

    budgets.gpu_shared_budget =
        hw.gpu.threadgroup_memory_bytes > 0 ?
            static_cast<uint64_t>(gtune.gpu_shared_utilization_cap *
                                  static_cast<double>(hw.gpu.threadgroup_memory_bytes)) :
            kDefaultGPUSharedBudgetBytes;
    const uint64_t thread_stack = hw.core_topology.thread_stack_bytes > 0 ?
                                      hw.core_topology.thread_stack_bytes :
                                      kDefaultThreadStackBytes;
    const uint64_t os_stack_cap =
        static_cast<uint64_t>(gtune.stack_thread_fraction * static_cast<double>(thread_stack));
    budgets.stack_budget =
        (std::min)({budgets.l1_budget, os_stack_cap,
                    static_cast<uint64_t>((std::max)(0, gtune.stack_alloc_max_bytes))});
    return budgets;
}

// Simulates stage loop nests for `node` under `spec` and records outer-to-inner
// scope paths starting after `enclosing_prefix` into `state.stage_scopes[idx]`.
void record_simulated_stage_scopes(PlacementState &state,
                                   int idx,
                                   const FuncNode &node,
                                   const FuncScheduleSpec &spec,
                                   const TraceReport *trace,
                                   const std::vector<ScopeEntry> &enclosing_prefix) {
    state.stage_scopes[idx] = build_stage_scope_paths(node, spec, trace, enclosing_prefix);
}

// Shrinks `box[d]` for pure dims `d` in `[first_dim, end_dim)` to the per-task extent implied by
// `stage`: 1 when the dim itself is an `outer_vars` loop, otherwise the factor of the first pure
// split of the dim whose outer loop is in `outer_vars`.
void clamp_box_to_outer_splits(std::vector<int64_t> &box,
                               const FuncNode &node,
                               const StageScheduleSpec &stage,
                               const std::set<std::string> &outer_vars,
                               size_t first_dim,
                               size_t end_dim) {
    for (size_t d = first_dim; d < end_dim && d < box.size() && d < node.root_bounds.size(); ++d) {
        const std::string &vname = node.root_bounds[d].var;
        if (outer_vars.count(vname)) {
            box[d] = 1;
            continue;
        }
        for (const SplitDirective &sp : stage.splits) {
            if (!sp.is_rvar && sp.old_var == vname && outer_vars.count(sp.outer_var)) {
                box[d] = (std::min)(box[d], static_cast<int64_t>((std::max)(1, sp.factor)));
                break;
            }
        }
    }
}

// Initializes per-task tile, base-strip, and single-scanline (`yi`) box extents for a
// `ComputeRoot` function `idx`. Mutates `state`.
void init_root_tile_box(PlacementState &state,
                        const PlacementContext &ctx,
                        const ScheduleTree &tree,
                        int idx) {
    const FuncNode &node = ctx.dag.nodes[idx];
    const FuncScheduleSpec &spec = tree.funcs[idx];
    std::vector<int64_t> box(node.root_bounds.size(), 1);
    for (size_t d = 0; d < node.root_bounds.size(); ++d) {
        box[d] = (std::max)(int64_t{1}, node.root_bounds[d].extent_est);
    }
    if (!spec.stages.empty() && ctx.caps.is_gpu) {
        // Compute exact per-threadblock box across all pure dimensions (regardless of which axis
        // `prefer_reuse_axis` bound to `GPULane`/`GPUThread`) from `GPUBlock` splits/fuses.
        const StageScheduleSpec &st0 = spec.stages[0];
        std::set<std::string> blk_vars;
        for (const LoopBinding &lb : st0.bindings) {
            if (lb.annotation == LoopAnnotation::GPUBlock) {
                blk_vars.insert(lb.var);
            }
        }
        close_over_fuses(blk_vars, st0);
        clamp_box_to_outer_splits(box, node, st0, blk_vars, 0, node.root_bounds.size());
    } else {
        std::set<std::string> task_outer_vars;
        if (!spec.stages.empty()) {
            const StageScheduleSpec &st0 = spec.stages[0];
            const auto &rv = st0.reorder_vars;
            if (!rv.empty()) {
                task_outer_vars.insert(rv.back());
            }
            for (const LoopBinding &lb : st0.bindings) {
                if (lb.annotation == LoopAnnotation::Parallel) {
                    task_outer_vars.insert(lb.var);
                }
            }
            close_over_fuses(task_outer_vars, st0);
        }
        if (!spec.tile_extents.empty() && !spec.stages.empty()) {
            clamp_box_to_outer_splits(box, node, spec.stages[0], task_outer_vars, 0, spec.tile_extents.size());
        } else if (!spec.tile_extents.empty()) {
            for (size_t d = 0; d < box.size() && d < spec.tile_extents.size(); ++d) {
                if (spec.tile_extents[d] >= 1) {
                    box[d] = (std::min)(box[d], static_cast<int64_t>(spec.tile_extents[d]));
                }
            }
        } else {
            if (!box.empty() && spec.tile_x > 1 && ctx.cpu_cfg.tile_x > 0) {
                box[0] = (std::min)(box[0], static_cast<int64_t>(spec.tile_x));
            }
            if (box.size() >= 2 && spec.tile_y >= 1 && spec.tile_y < box[1]) {
                box[1] = static_cast<int64_t>(spec.tile_y);
            }
        }
        if (!spec.stages.empty() && box.size() >= 3) {
            clamp_box_to_outer_splits(box, node, spec.stages[0], task_outer_vars, 2, node.root_bounds.size());
        }
    }
    std::vector<int64_t> yi_box = box;
    if (yi_box.size() >= 2) {
        int64_t inner_y_step = 1;
        if (!spec.stages.empty() && node.root_bounds.size() >= 2) {
            const std::string &y_var = node.root_bounds[1].var;
            for (const SplitDirective &sp : spec.stages[0].splits) {
                if (!sp.is_rvar && sp.old_var == y_var && is_unrolled(spec.stages[0], sp.inner_var)) {
                    inner_y_step = (std::max)(int64_t{1}, static_cast<int64_t>(sp.factor));
                }
            }
        }
        yi_box[1] = (std::min)(box[1], inner_y_step);
    }
    state.root_host_of[idx] = idx;
    state.outer_box_of[idx] = box;
    state.base_strip_box_of[idx] = std::move(box);
    state.yi_box_of[idx] = std::move(yi_box);
}

// Applies Rules 2 and 3 to `tree.funcs[idx]` and records its simulated loop scope paths
// in `state.stage_scopes[idx]` relative to `enclosing_prefix`.
void populate_node_stage_schedules_and_scopes(PlacementState &state,
                                              ScheduleTree &tree,
                                              const PlacementContext &ctx,
                                              int idx,
                                              const std::vector<ScopeEntry> &enclosing_prefix,
                                              const std::vector<int64_t> *compute_box_extents = nullptr) {
    const FuncNode &node = ctx.dag.nodes[idx];
    FuncScheduleSpec &spec = tree.funcs[idx];
    apply_stage_schedules(spec, node, ctx.trace, ctx.target, ctx.hw, ctx.cpu_cfg, ctx.gpu_cfg, ctx.gtune, compute_box_extents);
    record_simulated_stage_scopes(state, idx, node, spec, ctx.trace, enclosing_prefix);
}

// Places `idx` at `ComputeRoot`, schedules its stages, and initializes its root tile boxes.
void place_at_root(PlacementState &state, ScheduleTree &tree, const PlacementContext &ctx, int idx) {
    tree.funcs[idx].placement = PlacementKind::ComputeRoot;
    populate_node_stage_schedules_and_scopes(state, tree, ctx, idx, {});
    init_root_tile_box(state, ctx, tree, idx);
}

// Commits `idx` (whose placement fields the caller already set) as nested at `lcp[anchor_pos]`
// under `root_host`: records its outer/base-strip/scanline boxes, then schedules its stages for
// `compute_box` and records their scope paths below the anchor loop.
void commit_nested(PlacementState &state,
                   ScheduleTree &tree,
                   const PlacementContext &ctx,
                   const LatticeSite &site,
                   int anchor_pos,
                   const std::vector<int64_t> &yi_box,
                   const std::vector<int64_t> &compute_box) {
    state.root_host_of[site.idx] = site.common_root_host;
    state.outer_box_of[site.idx] = site.prop_outer_box;
    state.base_strip_box_of[site.idx] = site.prop_base_box;
    state.yi_box_of[site.idx] = yi_box;
    const std::vector<ScopeEntry> prefix(site.lcp.begin(), site.lcp.begin() + anchor_pos + 1);
    populate_node_stage_schedules_and_scopes(state, tree, ctx, site.idx, prefix, &compute_box);
}

// Populates `state.stage_scopes` and root tile boxes for DAG nodes outside `state.sg_set`
// using their existing schedules in `tree`.
void initialize_external_subgraph_scopes(PlacementState &state,
                                         const PlacementContext &ctx,
                                         const ScheduleTree &tree) {
    for (int i = static_cast<int>(ctx.dag.nodes.size()) - 1; i >= 0; --i) {
        if (state.sg_set.count(i)) {
            continue;
        }
        const FuncNode &node = ctx.dag.nodes[i];
        const FuncScheduleSpec &spec = tree.funcs[i];
        const int n_st = num_func_stages(node);
        state.stage_scopes[i].assign((std::max)(1, n_st), {});
        if (spec.placement == PlacementKind::ComputeRoot) {
            record_simulated_stage_scopes(state, i, node, spec, ctx.trace, {});
            init_root_tile_box(state, ctx, tree, i);
        }
    }
}

// Resolves scope prefixes, optional stage tiling, and box/working-set accounting for a node
// with `ScheduleLock::Placement` set. Mutates `tree.funcs[idx]` and `state`.
void apply_locked_node_placement(PlacementState &state,
                                 ScheduleTree &tree,
                                 const PlacementContext &ctx,
                                 int idx) {
    const FuncNode &node = ctx.dag.nodes[idx];
    FuncScheduleSpec &spec = tree.funcs[idx];
    const bool stages_locked = spec.has_lock(ScheduleLock::Stages);
    spec.func_index = idx;
    spec.func_name = node.name;

    if (is_extern_func(node)) {
        spec.placement = PlacementKind::ComputeRoot;
        init_root_tile_box(state, ctx, tree, idx);
        return;
    }

    if (spec.placement == PlacementKind::ComputeInline) {
        auto read_sites = collect_effective_read_sites(ctx.dag, tree, idx);
        const int64_t alu_ops = total_node_alu_ops(node);
        for (const auto &[c_idx, _] : read_sites) {
            if (c_idx >= 0 && static_cast<size_t>(c_idx) < state.realized_ast_ops.size()) {
                state.realized_ast_ops[c_idx] += alu_ops;
            }
        }
        return;
    }

    std::vector<ScopeEntry> enc_prefix;
    int host_root = idx;
    if (spec.placement == PlacementKind::ComputeAt ||
        spec.placement == PlacementKind::StoreAtComputeAt) {
        const FuncNode *cnode = ctx.dag.find_node(spec.compute_at_func);
        if (cnode && cnode->topo_index >= 0 &&
            cnode->topo_index < static_cast<int>(state.stage_scopes.size()) &&
            !state.stage_scopes[cnode->topo_index].empty()) {
            const auto &cpath = state.stage_scopes[cnode->topo_index][0];
            int comp_pos = -1;
            for (int k = 0; k < static_cast<int>(cpath.size()); ++k) {
                if (cpath[k].func_name == spec.compute_at_func &&
                    cpath[k].var_name == spec.compute_at_var) {
                    comp_pos = k;
                    break;
                }
            }
            if (comp_pos >= 0) {
                enc_prefix.assign(cpath.begin(), cpath.begin() + comp_pos + 1);
                host_root = state.root_host_of[cnode->topo_index] >= 0 ?
                                state.root_host_of[cnode->topo_index] :
                                cnode->topo_index;
            }
        }
        if (enc_prefix.empty()) {
            spec.placement = PlacementKind::ComputeRoot;
            spec.compute_at_func.clear();
            spec.compute_at_var.clear();
            spec.store_at_func.clear();
            spec.store_at_var.clear();
            host_root = idx;
        }
    }

    if (!stages_locked) {
        populate_node_stage_schedules_and_scopes(
            state, tree, ctx, idx, enc_prefix);
    } else {
        record_simulated_stage_scopes(state, idx, node, spec, ctx.trace, enc_prefix);
    }

    if (spec.placement == PlacementKind::ComputeRoot) {
        init_root_tile_box(state, ctx, tree, idx);
        return;
    }

    state.root_host_of[idx] = host_root;
    const FuncNode *cnode = ctx.dag.find_node(spec.compute_at_func);
    if (!cnode || state.outer_box_of[cnode->topo_index].empty()) {
        init_root_tile_box(state, ctx, tree, idx);
        return;
    }

    state.outer_box_of[idx] = compute_exact_producer_box_extents(
        ctx.dag, node, *cnode, state.outer_box_of[cnode->topo_index]);
    state.base_strip_box_of[idx] = compute_exact_producer_box_extents(
        ctx.dag, node, *cnode, state.base_strip_box_of[cnode->topo_index]);
    state.yi_box_of[idx] = compute_exact_producer_box_extents(
        ctx.dag, node, *cnode, state.yi_box_of[cnode->topo_index]);
    const uint64_t b_bytes = compute_box_bytes(node, state.outer_box_of[idx]);
    if (ctx.caps.is_gpu && spec.memory_type == MemoryType::GPUShared) {
        state.reserve_gpu_shared(host_root, idx, cnode->topo_index, b_bytes);
    } else {
        state.active_l2_per_root[host_root] += b_bytes;
    }
}

// True when any stage of `node` scatters or carries a sequential self-dependency, which blocks
// Halide's `SlidingWindow` and per-thread register placement.
bool has_slide_hazard(const FuncNode &node) {
    return std::any_of(node.stages.begin(), node.stages.end(), [](const StageAnalysis &sa) {
        return sa.has_scatter_store || sa.has_sequential_self_dep;
    });
}

// Number of parallel tasks / blocks root host `rnode` launches along pure dim `d` when each task
// covers `base_box[d]` points.
uint64_t host_tasks_along(const FuncNode &rnode, const std::vector<int64_t> &base_box, size_t d) {
    const int64_t full_d = (std::max)(int64_t{1}, rnode.root_bounds[d].extent_est);
    const int64_t tile_d = (std::max)(int64_t{1}, base_box[d]);
    return static_cast<uint64_t>((full_d + tile_d - 1) / tile_d);
}

// Total parallel tasks / blocks launched by root host `root_host` over its base-strip boxes.
uint64_t count_host_tasks(const PlacementState &state, const FuncGraphInfo &dag, int root_host) {
    const FuncNode &rnode = dag.nodes[root_host];
    const std::vector<int64_t> &base_box = state.base_strip_box_of[root_host];
    uint64_t tasks = 1ULL;
    for (size_t d = 0; d < rnode.root_bounds.size() && d < base_box.size(); ++d) {
        tasks *= host_tasks_along(rnode, base_box, d);
    }
    return tasks;
}

// When `node`'s only read site is the `RVar`-loop owner `spec.compute_at_func` binding an `RVar`
// directly to one of `node`'s pure dims, bounds dim 0 to the `RVar` slice `rvar_box[0]` (if it is
// a proper sub-range of at most 128 points) so the slice allocation has a constant size.
void bound_direct_rvar_dim0(FuncScheduleSpec &spec,
                            const FuncGraphInfo &dag,
                            const FuncNode &node,
                            const std::vector<std::pair<int, int>> &read_sites,
                            const std::vector<int64_t> &rvar_box) {
    if (read_sites.size() != 1 || dag.nodes[read_sites[0].first].name != spec.compute_at_func) {
        return;
    }
    bool direct_1to1_rvar = false;
    for (const EdgeFootprint &ef : dag.nodes[read_sites[0].first].incoming_edges) {
        if (ef.producer_name == node.name && ef.binds_rvar_to_pure_dim) {
            direct_1to1_rvar = true;
            break;
        }
    }
    const std::vector<std::string> p_args = get_pure_storage_args(node);
    if (direct_1to1_rvar && !p_args.empty() && !rvar_box.empty() && !node.root_bounds.empty() &&
        rvar_box[0] < node.root_bounds[0].extent_est && rvar_box[0] <= kMaxBoundedRVarSliceExtent) {
        spec.bound_extents.push_back(
            BoundExtentSpec{p_args[0], static_cast<int>((std::max)(int64_t{1}, rvar_box[0]))});
    }
}

// True when every outgoing edge of `node` is pointwise along spatial GPU block/thread axes
// (`d < 2`) and any wider span on trailing dims (`d >= 2`, e.g. reading channels `c` and `3`) is a
// small compile-time-constant channel axis (`<= 8`) not bound to threads.
bool outgoing_edges_spatially_thread_private(const FuncGraphInfo &dag, const FuncNode &node) {
    if (all_outgoing_edges_pointwise(dag, node)) {
        return true;
    }
    if (node.root_bounds.size() < 3) {
        return false;
    }
    return !any_outgoing_edge(dag, node, [&](const FuncNode &, const EdgeFootprint &ef) {
        if (ef.has_data_dependent_gather || ef.is_downsample || ef.is_upsample ||
            ef.binds_rvar_to_pure_dim) {
            return true;
        }
        for (size_t d = 0; d < ef.stencil_span_per_dim.size(); ++d) {
            if (ef.stencil_span_per_dim[d] <= 1) {
                continue;
            }
            if (d < 2 || d >= node.root_bounds.size() ||
                !node.root_bounds[d].is_constant || node.root_bounds[d].extent_est > kMaxThreadPrivateChannelExtent) {
                return true;
            }
        }
        return false;
    });
}

// Invariant 1 (Footprint-Invariance Hoisting: `Delta box(u, L) = 0`) — Parallel/Block Hoist Guard.
// Approach: Computes the number of parallel tasks / threadblocks `n_host_tasks` launched by
//   `common_root_host` and checks whether producer `node`'s per-task required footprint
//   `outer_box_bytes` fails to shrink relative to its full `ComputeRoot` domain `root_bytes_u64`.
// Key Points:
//   - Whenever `outer_box_bytes >= root_bytes_u64` across `n_host_tasks > 1`, `node`'s domain is
//     invariant to the consumer's parallel coordinates (e.g., 0D scalars, small calibration matrices,
//     1D tone-curve LUTs); placing `node` inside the parallel loop multiplies work by `n_host_tasks`
//     with zero working-set reduction, so hoisting to `ComputeRoot` is strictly optimal.
//   - Inputs: `state`, `dag`, `node`, `common_root_host`, `outer_box_bytes`, `n_host_tasks_out`.
//   - Outputs: true if `node` is invariant to the parallel partition and must hoist to `ComputeRoot`.
bool should_hoist_invariant_producer_to_root(const PlacementState &state,
                                             const FuncGraphInfo &dag,
                                             const FuncNode &node,
                                             int common_root_host,
                                             uint64_t outer_box_bytes,
                                             const std::vector<int64_t> *prop_outer_box = nullptr,
                                             bool is_gpu = false,
                                             uint64_t *n_host_tasks_out = nullptr) {
    uint64_t n_tasks = 1ULL;
    bool duplicates_full_outer_block_reduction = false;
    if (common_root_host >= 0 && static_cast<size_t>(common_root_host) < dag.nodes.size()) {
        const FuncNode &rnode = dag.nodes[common_root_host];
        const auto &base_box = state.base_strip_box_of[common_root_host];
        for (size_t d = 0; d < rnode.root_bounds.size() && d < base_box.size(); ++d) {
            const uint64_t d_tasks = host_tasks_along(rnode, base_box, d);
            n_tasks *= d_tasks;

            // Partial-axis Invariant 1 on GPU outer block axes (`d >= 2`): if `common_root_host`
            // dispatches `d_tasks >= 2` independent blocks along axis `d`, and multi-stage reduction
            // `node` requires its entire axis-`d` extent (`prop_outer_box[d] >= root_bounds[d] >= 2`)
            // inside every single `d`-block (i.e. `Delta box_d = 0`), fusing `node` inside `GPUBlock`
            // multiplies the entire reduction and its `RVar`-bound producers by `d_tasks`.
            if (is_gpu && d >= 2 && d_tasks >= 2 && prop_outer_box != nullptr &&
                d < prop_outer_box->size() && d < node.root_bounds.size() &&
                node.root_bounds[d].extent_est >= 2 &&
                (*prop_outer_box)[d] >= node.root_bounds[d].extent_est &&
                num_func_stages(node) >= 2) {
                for (const StageAnalysis &sa : node.stages) {
                    if (!sa.rvars.empty() || sa.has_rvar_bound_producer) {
                        duplicates_full_outer_block_reduction = true;
                        break;
                    }
                }
            }
        }
    }
    if (n_host_tasks_out != nullptr) {
        *n_host_tasks_out = n_tasks;
    }
    if (node.is_wrapper && node.producers.empty()) {
        return false;
    }
    if (duplicates_full_outer_block_reduction) {
        return true;
    }
    const uint64_t root_bytes_u64 = static_cast<uint64_t>((std::max)(int64_t{1}, node.estimated_root_bytes));
    return (n_tasks > 1ULL && outer_box_bytes >= root_bytes_u64);
}

// Returns true when inlining pure producer `node` into its direct consumers executes at most
// `sparse_inline_max_work_ratio * node.estimated_root_points` evaluations (e.g. sparse LUT/level
// selection along a channel or octave dimension).
bool is_work_reducing_sparse_inline(const FuncGraphInfo &dag,
                                    const FuncNode &node,
                                    const GrammarConfig &gtune) {
    if (gtune.sparse_inline_max_work_ratio <= 0.0 || node.consumers.empty() ||
        node.estimated_root_points < 64) {
        return false;
    }
    double total_inline_evals = 0.0;
    for (const std::string &cname : node.consumers) {
        const FuncNode *cnode = dag.find_node(cname);
        if (cnode == nullptr || is_extern_func(*cnode)) {
            return false;
        }
        int edge_sites = 0;
        for (const EdgeFootprint &ef : cnode->incoming_edges) {
            if (ef.producer_name != node.name) {
                continue;
            }
            const StageAnalysis *csa = find_stage_analysis(*cnode, ef.consumer_stage);
            if (csa != nullptr && !csa->rvars.empty()) {
                return false;
            }
            edge_sites += (std::max)(1, ef.call_site_count);
        }
        total_inline_evals += static_cast<double>((std::max)(1, edge_sites)) *
                              static_cast<double>((std::max)(int64_t{1}, cnode->estimated_root_points));
    }
    return total_inline_evals <=
           gtune.sparse_inline_max_work_ratio *
               static_cast<double>((std::max)(int64_t{1}, node.estimated_root_points));
}

// How producer `node` is read by its effective consumer read sites, shared by the inlining
// predicates below.
struct InlineFacts {
    size_t eff_fanout = 1;         // Effective read sites (at least 1)
    int64_t max_host_ast_ops = 0;  // Largest substituted AST size among the reading consumers
    bool pointwise_out = false;    // Every outgoing edge is pointwise
    int64_t distinct_taps = 1;     // Distinct stencil taps per consumer point (1..4)
    int64_t added_ast_ops = 0;     // AST ops substituted into each consumer
    double total_out_evals = 0.0;  // Evaluations of `node` if inlined into every consumer
    bool broadcasts_across_extra_dims = false;
    bool has_incoming_gather = false;
    bool gather_out = false;
};

InlineFacts collect_inline_facts(const PlacementState &state,
                                 const PlacementContext &ctx,
                                 const FuncNode &node,
                                 const std::vector<std::pair<int, int>> &read_sites,
                                 int64_t alu_ops,
                                 bool gather_out) {
    InlineFacts f;
    f.gather_out = gather_out;
    f.eff_fanout = (std::max)(size_t{1}, read_sites.size());
    for (const auto &[c_idx, _] : read_sites) {
        if (c_idx >= 0 && static_cast<size_t>(c_idx) < ctx.dag.nodes.size()) {
            f.max_host_ast_ops = (std::max)(f.max_host_ast_ops, state.realized_ast_ops[c_idx]);
        }
    }

    const int64_t max_span_x = max_outgoing_stencil_span(ctx.dag, node, 0);
    const int64_t max_span_y = max_outgoing_stencil_span(ctx.dag, node, 1);
    f.pointwise_out = all_outgoing_edges_pointwise(ctx.dag, node);
    f.distinct_taps = std::clamp<int64_t>(
        f.pointwise_out ? int64_t{1} :
                          (std::min)(int64_t{4}, (max_span_x > 1 ? int64_t{2} : int64_t{1}) *
                                                     (max_span_y > 1 ? int64_t{2} : int64_t{1})),
        1, 4);
    f.added_ast_ops = alu_ops * f.distinct_taps;

    for (const std::string &cname : node.consumers) {
        if (const FuncNode *cn = ctx.dag.find_node(cname)) {
            int sites_in_cn = 0;
            for (const EdgeFootprint &ef : cn->incoming_edges) {
                if (ef.producer_name == node.name) {
                    sites_in_cn += (std::max)(1, ef.call_site_count);
                }
            }
            f.total_out_evals += static_cast<double>((std::max)(1, sites_in_cn)) *
                                 static_cast<double>((std::max)(int64_t{1}, cn->estimated_root_points));
        }
    }
    f.broadcasts_across_extra_dims =
        (f.total_out_evals > kBroadcastEvalSlack * static_cast<double>((std::max)(int64_t{1}, node.estimated_root_points)));

    for (const EdgeFootprint &ef : node.incoming_edges) {
        if (ef.has_data_dependent_gather) {
            f.has_incoming_gather = true;
            break;
        }
    }
    return f;
}

// GPU: inline a large (>= 64 MiB) cheap single-stage gather table or 3D+ grid read by at most two
// sites rather than materializing it in DRAM.
bool is_large_gpu_table_inline(const PlacementContext &ctx, const FuncNode &node, const InlineFacts &f, int64_t alu_ops) {
    return ctx.caps.is_gpu && f.eff_fanout <= 2 && num_func_stages(node) == 1 &&
           (f.has_incoming_gather || f.gather_out || node.root_bounds.size() >= 3) && alu_ops <= 48 &&
           static_cast<uint64_t>(node.estimated_root_bytes) >= kLargeGpuTableBytes &&
           f.total_out_evals <= 4.0 * static_cast<double>((std::max)(int64_t{1}, node.estimated_root_points)) &&
           can_inline_func(node) &&
           f.max_host_ast_ops + f.added_ast_ops <= ctx.gtune.max_inlined_ast_ops * 2;
}

// Preserve SIMD vectorization on single-consumer pure producers (`eff_fanout == 1`, `alu_ops >= 3`)
// when read solely by a scalar scatter/histogram update stage; multi-consumer producers (e.g. a luma
// conversion read by both a histogram and the output) stay inlineable so a cross-subgraph consumer
// does not materialize a full-frame DRAM buffer.
bool feeds_only_scalar_scatter(const PlacementContext &ctx,
                               const FuncNode &node,
                               const std::vector<std::pair<int, int>> &read_sites,
                               const InlineFacts &f,
                               int64_t alu_ops) {
    if (ctx.caps.is_gpu || f.eff_fanout != 1 || alu_ops < 3 ||
        node.root_bounds.size() < 2 || node.root_bounds[0].extent_est < 8) {
        return false;
    }
    for (const auto &rs : read_sites) {
        const FuncNode &cn = ctx.dag.nodes[rs.first];
        if (rs.second >= 0 && static_cast<size_t>(rs.second) < cn.stages.size() &&
            cn.stages[rs.second].has_scatter_store) {
            return true;
        }
    }
    return false;
}

// Inline cheap 1-call-site-per-consumer pixel conversions directly over raw/wrapped inputs
// (e.g. a luma conversion that a histogram row pass and the output each call once per point)
// on CPU so cross-subgraph consumers avoid writing/reading a full-frame DRAM buffer, while
// keeping multi-tap stencil conversions (e.g. grayscale feeding 3-tap gradients) materialized.
bool is_cheap_cpu_input_conversion(const PlacementContext &ctx, const FuncNode &node, const InlineFacts &f, int64_t alu_ops) {
    if (ctx.caps.is_gpu || node.stages.size() != 1 || node.producers.empty() ||
        alu_ops > 24 || f.gather_out || f.has_incoming_gather ||
        f.total_out_evals > 4.0 * static_cast<double>((std::max)(int64_t{1}, node.estimated_root_points)) ||
        f.max_host_ast_ops + alu_ops > ctx.gtune.max_inlined_ast_ops) {
        return false;
    }
    const bool single_site_edges = !any_outgoing_edge(ctx.dag, node, [](const FuncNode &, const EdgeFootprint &ef) {
        const int64_t s0 = ef.stencil_span_per_dim.size() > 0 ? ef.stencil_span_per_dim[0] : 1;
        const int64_t s1 = ef.stencil_span_per_dim.size() > 1 ? ef.stencil_span_per_dim[1] : 1;
        const bool ok_edge =
            !ef.is_downsample && !ef.is_upsample && !ef.has_data_dependent_gather &&
            (ef.binds_rvar_to_pure_dim ? (ef.call_site_count <= 2) : (ef.is_pointwise && s0 <= 1 && s1 <= 1));
        return !ok_edge;
    });
    if (!single_site_edges) {
        return false;
    }
    for (const std::string &pname : node.producers) {
        const FuncNode *pn = ctx.dag.find_node(pname);
        if (!pn || !is_pure_input_boundary_wrapper(ctx.dag, *pn, total_node_alu_ops(*pn), 16)) {
            return false;
        }
    }
    return true;
}

// Pure zero-arithmetic `Select`/`mux` input-dispatch tables (e.g. `layer_muxed(x, y, k) = mux(k, layers)`
// over raw input buffers): materializing eagerly loads all $N$ input buffers unconditionally, whereas
// inlining evaluates only the active predicated/unrolled branch (`1` load vs. $N$ loads + store + load).
// Restricted to raw-input producers so recursive multi-octave `BoundaryConditions` (`repeat_edge`)
// are never inlined across pyramid levels (which causes $O(2^L)$ `Select` blowup in `BoundsInference`).
bool is_pure_select_mux_table(const PlacementContext &ctx, const FuncNode &node, const InlineFacts &f) {
    if (node.stages.size() != 1 || !node.stages[0].is_pure ||
        f.eff_fanout != 1 || f.distinct_taps != 1 || node.producers.empty() ||
        !node.stages[0].algebra.branch_folding.is_pure_select_mux_only) {
        return false;
    }
    for (const std::string &pname : node.producers) {
        const FuncNode *pn = ctx.dag.find_node(pname);
        if (pn == nullptr || !(pn->is_wrapper && pn->producers.empty())) {
            return false;
        }
    }
    return true;
}

// Zero-arithmetic single-load channel/slice projections (e.g. `g_gr(x, y) = deinterleaved(x, y, 0)`
// in Bayer demosaicing) add zero ALU ops and zero memory loads when substituted directly into
// their consumers, eliminating redundant intermediate ring/shared buffers and barriers.
// Requires pointwise incoming coordinates (excluding transposes like `tr(x, y) = scan(y, x)`),
// `max_pyramid_depth <= 1`, and `!has_boundary_clamp_select`.
bool is_identity_slice_projection(const PlacementContext &ctx, const FuncNode &node, const InlineFacts &f,
                                  bool has_scale_change_out) {
    const bool all_incoming_identity_slice =
        !node.incoming_edges.empty() &&
        std::all_of(node.incoming_edges.begin(), node.incoming_edges.end(),
                    [](const EdgeFootprint &ef) {
                        const int n_cons = ef.relation.consumer_pure_dims;
                        if (n_cons <= 0 || static_cast<int>(ef.relation.dims.size()) < n_cons) {
                            return false;
                        }
                        for (int d = 0; d < n_cons; ++d) {
                            if (!ef.relation.dims[static_cast<size_t>(d)].is_identity_on(d)) {
                                return false;
                            }
                        }
                        return true;
                    });
    return node.stages.size() == 1 && node.stages[0].is_pure && node.stages[0].rvars.empty() &&
           node.stages[0].algebra.ops.total_alu_ops() == 0 && node.stages[0].algebra.ops.loads == 1 &&
           node.producers.size() == 1 && all_incoming_identity_slice && !node.has_boundary_clamp_select &&
           ctx.dag.max_pyramid_depth <= 1 && !f.gather_out && !f.has_incoming_gather &&
           !has_scale_change_out;
}

// Single-consumer sub-lattice leaf feeding a `Select`/`mux` interleave dispatcher (e.g.
// `interleave_x(r_gr, r_r) = select((x % 2) == 0, r_gr(x/2, y), r_r(x/2, y))`): each pixel of
// the consumer evaluates only the active branch (zero work amplification) and unrolling
// collapses inactive branches, eliminating per-branch ring/shared buffers and barriers.
bool is_single_branch_select_leaf(const PlacementContext &ctx, const FuncNode &node, const InlineFacts &f, int64_t alu_ops) {
    const bool safe_sublattice_octave =
        (node.pyramid_octave == 0) || (node.pyramid_octave == 1 && ctx.dag.max_pyramid_depth <= 1);
    if (node.stages.size() != 1 || node.consumers.size() != 1 || f.eff_fanout != 1 ||
        !safe_sublattice_octave || alu_ops > 48 ||
        f.max_host_ast_ops + f.added_ast_ops > ctx.gtune.max_inlined_ast_ops * 4) {
        return false;
    }
    const FuncNode *cn = ctx.dag.find_node(node.consumers[0]);
    if (!cn || cn->stages.size() != 1 || !cn->stages[0].is_pure ||
        !cn->stages[0].algebra.branch_folding.has_select_or_mux) {
        return false;
    }
    for (const EdgeFootprint &ef : cn->incoming_edges) {
        if (ef.producer_name == node.name &&
            (ef.call_site_count > 1 || ef.is_downsample || ef.has_data_dependent_gather)) {
            return false;
        }
    }
    return true;
}

// Decides whether pure producer `node` should be inlined (`ComputeInline`) while respecting
// the compiler AST tractability bound `gtune.max_inlined_ast_ops`. Writes substituted AST ops per
// consumer into `*added_ast_ops_out`.
bool should_inline_producer(const PlacementState &state,
                            const PlacementContext &ctx,
                            const FuncNode &node,
                            const std::vector<std::pair<int, int>> &read_sites,
                            int64_t alu_ops,
                            bool gather_out,
                            int64_t *added_ast_ops_out) {
    if (!can_inline_func(node)) {
        return false;
    }

    const InlineFacts f = collect_inline_facts(state, ctx, node, read_sites, alu_ops, gather_out);
    *added_ast_ops_out = f.added_ast_ops;
    const GrammarConfig &gtune = ctx.gtune;

    if (node.is_wrapper && node.producers.empty()) {
        return !should_stage_wrapper_edge_panel(state, ctx, node, read_sites, alu_ops, f.distinct_taps);
    }

    const bool sparse_work_reducing = is_work_reducing_sparse_inline(ctx.dag, node, gtune);
    if (is_large_gpu_table_inline(ctx, node, f, alu_ops)) {
        return true;
    }

    const bool duplicates_gather =
        f.has_incoming_gather && !sparse_work_reducing &&
        (f.eff_fanout > 1 || !f.pointwise_out || f.broadcasts_across_extra_dims);
    if (gather_out || duplicates_gather) {
        return false;
    }
    if (feeds_only_scalar_scatter(ctx, node, read_sites, f, alu_ops)) {
        return false;
    }

    if (is_pure_input_boundary_wrapper(ctx.dag, node, alu_ops, (std::max)(24, gtune.max_inlined_ast_ops / 2))) {
        return !should_stage_wrapper_edge_panel(state, ctx, node, read_sites, alu_ops, f.distinct_taps);
    }
    if (is_cheap_cpu_input_conversion(ctx, node, f, alu_ops)) {
        return true;
    }

    const bool has_scale_change_out = any_outgoing_edge(ctx.dag, node, [](const FuncNode &, const EdgeFootprint &ef) {
        return ef.is_downsample || ef.is_upsample;
    });
    if (has_scale_change_out && f.eff_fanout >= 2) {
        return false;
    }

    if (is_pure_select_mux_table(ctx, node, f) && f.added_ast_ops <= gtune.max_inlined_ast_ops) {
        return true;
    }
    if (is_identity_slice_projection(ctx, node, f, has_scale_change_out)) {
        return true;
    }
    if (is_single_branch_select_leaf(ctx, node, f, alu_ops)) {
        return true;
    }

    // Single-consumer work-preserving pointwise substitution or sparse-domain work-reducing substitution.
    const int64_t inlined_ast_ops = f.max_host_ast_ops + f.added_ast_ops;
    if (((f.eff_fanout == 1 && f.pointwise_out && !f.broadcasts_across_extra_dims) ||
         sparse_work_reducing) &&
        inlined_ast_ops <= gtune.max_inlined_ast_ops * 2) {
        return true;
    }

    if (inlined_ast_ops > gtune.max_inlined_ast_ops) {
        return false;
    }
    if (node.is_wrapper && f.distinct_taps <= 2 &&
        static_cast<int>(f.eff_fanout) <= gtune.inline_max_fanout) {
        return true;
    }
    return state.allow_inline &&
           ((alu_ops * f.distinct_taps <= gtune.inline_small_alu_ops &&
             static_cast<int>(f.eff_fanout) <= gtune.inline_max_fanout) ||
            (alu_ops * static_cast<int64_t>(f.eff_fanout) * f.distinct_taps <= gtune.max_inlined_ast_ops / 3));
}

// Searches `lcp` after `outer_anchor_pos` (stopping before any parallel/vectorized/GPUThread loop)
// for the innermost consumer `RVar` scope whose sliced producer footprint `box_bytes` satisfies
// `rvar_trips * box_bytes <= rvar_fusion_max_recompute_ratio * outer_box_bytes` (or cooperative
// GPU input-wrapper reuse). Pure function.
RVarFusionCandidate find_rvar_fusion_candidate(const PlacementState &state,
                                               const FuncGraphInfo &dag,
                                               const FuncNode &node,
                                               const std::vector<std::pair<int, int>> &read_sites,
                                               const std::vector<ScopeEntry> &lcp,
                                               int outer_anchor_pos,
                                               uint64_t outer_box_bytes,
                                               bool allow_gpu_input_panel,
                                               const GrammarConfig &gtune) {
    RVarFusionCandidate res;
    if (outer_anchor_pos < 0 || outer_anchor_pos + 1 >= static_cast<int>(lcp.size())) {
        return res;
    }

    struct RVarScopeCandidate {
        int pos = -1;
        uint64_t trips = 1;
    };
    std::vector<RVarScopeCandidate> rvar_cands;
    uint64_t rvar_trips = 1;
    for (int k = outer_anchor_pos + 1; k < static_cast<int>(lcp.size()); ++k) {
        if (is_parallel_like_annotation(lcp[k].annotation)) {
            break;
        }
        if (lcp[k].is_rvar && !lcp[k].origin_rvar.empty()) {
            const uint64_t tc = static_cast<uint64_t>((std::max)(int64_t{1}, lcp[k].trip_count_est));
            rvar_trips = saturating_mul_u64(rvar_trips, tc);
            rvar_cands.push_back({k, rvar_trips});
        }
    }
    if (rvar_cands.empty()) {
        return res;
    }

    // Evaluate candidate RVar scopes from innermost (`ri` / `s_dom.x`) outward (`ro` / `s_dom.y`)
    // so chunked stride-1 reductions (computed at `pg_ro` with `step_extent = 16 >= 8`) succeed
    // cleanly when the scalar inner loop `pg_ri` (`step_extent = 1 < 8`) is too narrow for SIMD.
    for (int ci = static_cast<int>(rvar_cands.size()) - 1; ci >= 0; --ci) {
        const int rvar_pos = rvar_cands[ci].pos;
        const uint64_t cand_trips = rvar_cands[ci].trips;
        const std::string cand_scope_key = lcp[rvar_pos].func_name + "." + lcp[rvar_pos].var_name;
        bool all_consumers_inside_rvar = !read_sites.empty();
        std::vector<int64_t> rvar_box(node.root_bounds.size(), 1);
        for (const auto &[c_idx, _] : read_sites) {
            const FuncNode &cnode = dag.nodes[c_idx];
            if (lcp[rvar_pos].func_name == cnode.name) {
                all_consumers_inside_rvar = false;
            }
            std::map<std::string, int64_t> fixed_rv;
            for (int k = 0; k <= rvar_pos; ++k) {
                if (lcp[k].func_name == cnode.name && lcp[k].is_rvar && !lcp[k].origin_rvar.empty()) {
                    auto it = fixed_rv.find(lcp[k].origin_rvar);
                    if (it == fixed_rv.end()) {
                        fixed_rv[lcp[k].origin_rvar] = lcp[k].step_extent;
                    } else {
                        it->second = (std::min)(it->second, lcp[k].step_extent);
                    }
                }
            }
            const std::vector<int64_t> &c_box =
                (!state.rvar_scope_key_of[c_idx].empty() &&
                 state.rvar_scope_key_of[c_idx] == cand_scope_key &&
                 !state.rvar_box_of[c_idx].empty()) ?
                    state.rvar_box_of[c_idx] :
                    state.outer_box_of[c_idx];
            std::vector<int64_t> pb = compute_exact_producer_box_extents(
                dag, node, cnode, c_box, fixed_rv.empty() ? nullptr : &fixed_rv);
            for (size_t d = 0; d < rvar_box.size() && d < pb.size(); ++d) {
                rvar_box[d] = (std::max)(rvar_box[d], pb[d]);
            }
        }

        // Never collapse a CPU producer's stride-1 vectorized dimension below SIMD width.
        if (!allow_gpu_input_panel && !node.root_bounds.empty() &&
            node.root_bounds[0].extent_est >= 8 && !rvar_box.empty() && rvar_box[0] < 8) {
            continue;
        }

        const uint64_t rvar_bytes = compute_box_bytes(node, rvar_box);
        const uint64_t eff_trips = all_consumers_inside_rvar ? uint64_t{1} : cand_trips;
        const bool shrinks_footprint = (rvar_bytes < outer_box_bytes) ||
                                       allow_gpu_input_panel ||
                                       (all_consumers_inside_rvar && rvar_bytes <= outer_box_bytes);
        const bool work_preserved =
            (static_cast<double>(eff_trips) * static_cast<double>(rvar_bytes) <=
             gtune.rvar_fusion_max_recompute_ratio *
                 static_cast<double>((std::max)(uint64_t{1}, outer_box_bytes)));

        if (!shrinks_footprint || !work_preserved) {
            continue;
        }

        res.valid = true;
        res.lcp_pos = rvar_pos;
        res.box_extents = std::move(rvar_box);
        res.box_bytes = rvar_bytes;
        return res;
    }

    return res;
}

// 1. Update-stage `RVar` / `ro` cooperative `GPUShared` slice/panel fusion (Invariant 2 + 7 + 8).
//    On GPU, `GPUShared` barriers inside an `RVar` loop require the `RVar`'s owning `Func` to be
//    either `ComputeRoot` or a block-level `MemoryType::Register` accumulator (never nested inside
//    another `GPUShared` stage's `RVar` loop).
bool try_place_gpu_rvar_panel(PlacementState &state,
                              ScheduleTree &tree,
                              const PlacementContext &ctx,
                              const PlacementContext &eff_ctx,
                              const LatticeSite &site,
                              int innermost_block_pos) {
    const FuncNode &node = ctx.dag.nodes[site.idx];
    FuncScheduleSpec &spec = tree.funcs[site.idx];
    const GPUCandidateConfig &eff_gpu_cfg = eff_ctx.gpu_cfg;
    const bool is_raw_in_wrap = (node.is_wrapper && node.producers.empty() && eff_gpu_cfg.stage_rvar_in_shared);
    RVarFusionCandidate rvar_cand = find_rvar_fusion_candidate(
        state, ctx.dag, node, site.read_sites, site.lcp, innermost_block_pos,
        site.outer_box_bytes, is_raw_in_wrap, ctx.gtune);
    bool rvar_host_ok = false;
    int rvar_owner_idx = site.common_root_host;
    if (rvar_cand.valid) {
        if (const FuncNode *rv_owner = ctx.dag.find_node(site.lcp[rvar_cand.lcp_pos].func_name)) {
            rvar_owner_idx = rv_owner->topo_index;
            const FuncScheduleSpec &rv_spec = tree.funcs[rv_owner->topo_index];
            rvar_host_ok = (rv_spec.placement == PlacementKind::ComputeRoot ||
                            rv_spec.memory_type == MemoryType::Register);
        }
    }
    const int rvar_birth = is_raw_in_wrap ? rvar_owner_idx : site.idx;
    if (rvar_cand.valid && rvar_host_ok &&
        state.can_fit_gpu_shared(site.common_root_host, rvar_birth, rvar_owner_idx, rvar_cand.box_bytes)) {
        if (is_raw_in_wrap && site.read_sites.size() == 1) {
            // Stage raw `Input<Buffer>` panel via `f.in(consumer)` ONLY when distinct threads
            // in the CTA actually share elements of the panel (`N_threads * B_1thread >= 2 * B_CTA`);
            // thread-disjoint panels (e.g. a per-channel filter on a 1-warp channel-lane CTA) have no
            // cross-thread reuse and are better served from L1/constant cache than from `GPUShared`.
            const FuncNode &cnode = ctx.dag.nodes[site.read_sites[0].first];
            const FuncNode *anchor_node = ctx.dag.find_node(site.lcp[rvar_cand.lcp_pos].func_name);
            bool has_cross_thread_sharing = true;
            if (anchor_node != nullptr && eff_gpu_cfg.by <= 1 && rvar_cand.box_bytes >= 8192) {
                std::vector<int64_t> c_tbox;
                std::vector<bool> c_tconst;
                compute_gpu_per_thread_consumer_box(
                    cnode, tree.funcs[cnode.topo_index], state.outer_box_of[cnode.topo_index],
                    eff_gpu_cfg, c_tbox, c_tconst);
                std::map<std::string, int64_t> fixed_rv;
                for (int k = 0; k <= rvar_cand.lcp_pos; ++k) {
                    if (site.lcp[k].func_name == cnode.name && site.lcp[k].is_rvar && !site.lcp[k].origin_rvar.empty()) {
                        fixed_rv[site.lcp[k].origin_rvar] = site.lcp[k].step_extent;
                    }
                }
                const std::vector<int64_t> pb_1t = compute_exact_producer_box_extents(
                    ctx.dag, node, cnode, c_tbox, fixed_rv.empty() ? nullptr : &fixed_rv);
                const uint64_t bytes_1t = compute_box_bytes(node, pb_1t);
                const uint64_t n_thr =
                    static_cast<uint64_t>((std::max)(1, eff_gpu_cfg.bx)) *
                    static_cast<uint64_t>((std::max)(1, eff_gpu_cfg.by));
                has_cross_thread_sharing = (n_thr * bytes_1t >= 2ULL * rvar_cand.box_bytes);
            }
            if (anchor_node != nullptr && has_cross_thread_sharing) {
                spec.placement = PlacementKind::ComputeInline;
                StagingSpec vn;
                vn.kind = StagingKind::WrapEdge;
                vn.consumer_funcs.push_back(cnode.name);
                vn.anchor_func = anchor_node->name;
                vn.compute_at_var = site.lcp[rvar_cand.lcp_pos].var_name;
                vn.memory_type = MemoryType::GPUShared;
                const int64_t p_e0 = !rvar_cand.box_extents.empty() ? rvar_cand.box_extents[0] : 1;
                adapt_gpu_shared_in_threads(
                    node, ctx.target, ctx.hw, p_e0, eff_gpu_cfg.bx, eff_gpu_cfg.by,
                    vn.bx, vn.by, vn.vec_lanes);
                vn.align_modulus = compute_coprime_stride_modulus(
                    node, rvar_cand.box_extents, /*is_gpu_shared=*/true,
                    vn.vec_lanes, ctx.hw, ctx.gtune);
                vn.est_bytes = rvar_cand.box_bytes;
                const FuncNode &const_ref_node =
                    (!anchor_node->root_bounds.empty() && anchor_node->root_bounds[0].is_constant) ?
                        *anchor_node :
                        ctx.dag.nodes[site.common_root_host];
                try_upgrade_to_gpu_shared_async(
                    node, const_ref_node, PlacementKind::ComputeInline, rvar_cand.box_extents,
                    ctx.target, eff_gpu_cfg, ctx.gtune, vn);
                try_attach_register_load_stage_in(
                    ctx.dag, node, cnode, tree.funcs[cnode.topo_index],
                    state.outer_box_of[cnode.topo_index], eff_gpu_cfg, ctx.gtune, vn);
                spec.stagings.push_back(std::move(vn));
                state.reserve_gpu_shared(site.common_root_host, anchor_node->topo_index, anchor_node->topo_index, rvar_cand.box_bytes);
                return true;
            }
            spec.placement = PlacementKind::ComputeInline;
            return true;
        }
        spec.placement = PlacementKind::ComputeAt;
        spec.compute_at_func = site.lcp[rvar_cand.lcp_pos].func_name;
        spec.compute_at_var = site.lcp[rvar_cand.lcp_pos].var_name;
        spec.memory_type = MemoryType::GPUShared;
        bound_direct_rvar_dim0(spec, ctx.dag, node, site.read_sites, rvar_cand.box_extents);
        state.reserve_gpu_shared(site.common_root_host, site.idx, rvar_owner_idx, rvar_cand.box_bytes);
        state.rvar_box_of[site.idx] = rvar_cand.box_extents;
        state.rvar_scope_key_of[site.idx] =
            site.lcp[rvar_cand.lcp_pos].func_name + "." + site.lcp[rvar_cand.lcp_pos].var_name;
        commit_nested(state, tree, eff_ctx, site, rvar_cand.lcp_pos, rvar_cand.box_extents, rvar_cand.box_extents);
        return true;
    }
    return false;
}

// 2. Law 1 & Law 2 — Block-Level `MemoryType::Register` Contraction Promotion (Checked BEFORE
//    `GPUThread` placement so `pg_ro` stays *outside* `GPUThread` for cooperative `GPUShared` /
//    `GPUSharedAsync` `.in()` operand panels of GEMM / convolution contractions).
bool try_place_gpu_block_register(PlacementState &state,
                                  ScheduleTree &tree,
                                  const PlacementContext &ctx,
                                  const PlacementContext &eff_ctx,
                                  const LatticeSite &site,
                                  int innermost_block_pos) {
    const FuncNode &node = ctx.dag.nodes[site.idx];
    FuncScheduleSpec &spec = tree.funcs[site.idx];
    const GPUCandidateConfig &eff_gpu_cfg = eff_ctx.gpu_cfg;
    const FuncNode &cnode0 = ctx.dag.nodes[site.read_sites[0].first];
    const FuncScheduleSpec &cspec0 = tree.funcs[cnode0.topo_index];
    const int warp = gpu_warp(ctx.hw);
    bool reuse_lane_mode = false;
    uint64_t reuse_cta_threads = static_cast<uint64_t>(warp);
    if (eff_gpu_cfg.prefer_reuse_axis && ctx.gtune.enable_reuse_matrix_axis &&
        node.preferred_reuse_lane_dim >= 0 &&
        node.root_bounds.size() >= 3 &&
        cnode0.root_bounds.size() == node.root_bounds.size() &&
        static_cast<size_t>(node.preferred_reuse_lane_dim) < site.prop_outer_box.size() &&
        site.prop_outer_box[node.preferred_reuse_lane_dim] >= 8) {
        reuse_lane_mode = true;
        StageDimsInfo cdims = extract_stage_dims(cnode0, ctx.trace, 0);
        TensorTilePlan tplan = solve_gpu_nd_contraction_plan(
            cnode0, cdims, ctx.hw, ctx.gpu_cfg, ctx.gtune);
        if (tplan.valid) {
            reuse_cta_threads = static_cast<uint64_t>(
                tplan.lane_width * tplan.warp_y * tplan.warp_z);
        } else {
            reuse_lane_mode = false;
        }
        for (size_t d = 0; reuse_lane_mode && d < cnode0.root_bounds.size(); ++d) {
            if (site.prop_outer_box[d] > 1 &&
                (!cnode0.root_bounds[d].is_constant ||
                 (cnode0.root_bounds[d].extent_est % site.prop_outer_box[d]) != 0)) {
                reuse_lane_mode = false;
                break;
            }
        }
    }
    const bool spatial_block_mode =
        (!reuse_lane_mode &&
         node.root_bounds.size() >= 2 &&
         site.prop_outer_box.size() >= 2 &&
         node.root_bounds[0].extent_est > 4 &&
         cnode0.root_bounds[0].is_constant &&
         cnode0.root_bounds[1].is_constant &&
         site.prop_outer_box[0] >= eff_gpu_cfg.bx &&
         site.prop_outer_box[1] >= eff_gpu_cfg.by &&
         (site.prop_outer_box[0] % (std::max)(1, eff_gpu_cfg.bx)) == 0 &&
         (site.prop_outer_box[1] % (std::max)(1, eff_gpu_cfg.by)) == 0 &&
         (cnode0.root_bounds[0].extent_est % site.prop_outer_box[0]) == 0 &&
         (cnode0.root_bounds[1].extent_est % site.prop_outer_box[1]) == 0);

    bool can_block_register =
        ((reuse_lane_mode || spatial_block_mode) &&
         cnode0.topo_index == site.common_root_host &&
         cspec0.placement == PlacementKind::ComputeRoot &&
         cnode0.root_bounds.size() == node.root_bounds.size() &&
         outgoing_edges_spatially_thread_private(ctx.dag, node) &&
         !any_outgoing_edge_has_gather(ctx.dag, node));
    if (can_block_register && !reuse_lane_mode) {
        for (size_t d = 2; d < node.root_bounds.size(); ++d) {
            if (site.prop_outer_box[d] > 1 && !node.root_bounds[d].is_constant) {
                can_block_register = false;
                break;
            }
        }
    }
    if (can_block_register) {
        for (int s = 0; s < num_func_stages(node); ++s) {
            StageDimsInfo sd = extract_stage_dims(node, ctx.trace, s);
            const StageAnalysis *sa = find_stage_analysis(node, s);
            if (sd.pure_dims.size() != node.root_bounds.size() ||
                (sa && (sa->has_scatter_store || sa->has_sequential_self_dep))) {
                can_block_register = false;
                break;
            }
        }
    }
    const uint64_t threads_per_blk =
        reuse_lane_mode ?
            reuse_cta_threads :
            (static_cast<uint64_t>((std::max)(1, eff_gpu_cfg.bx)) *
             static_cast<uint64_t>((std::max)(1, eff_gpu_cfg.by)));
    if (can_block_register &&
        site.outer_box_bytes / threads_per_blk <= static_cast<uint64_t>(ctx.gtune.gpu_thread_local_max_bytes)) {
        const std::vector<std::string> p_args = get_pure_storage_args(node);
        if (p_args.size() == site.prop_outer_box.size()) {
            spec.placement = PlacementKind::ComputeAt;
            spec.compute_at_func = site.lcp[innermost_block_pos].func_name;
            spec.compute_at_var = site.lcp[innermost_block_pos].var_name;
            spec.memory_type = MemoryType::Register;
            for (size_t d = 0; d < p_args.size(); ++d) {
                spec.bound_extents.push_back(
                    BoundExtentSpec{p_args[d], static_cast<int>((std::max)(int64_t{1}, site.prop_outer_box[d]))});
            }
            commit_nested(state, tree, eff_ctx, site, innermost_block_pos, site.prop_outer_box, site.prop_outer_box);
            return true;
        }
    }
    return false;
}

// 3. Per-thread (`GPUThread`) `MemoryType::Register` fusion (Law 1: Pure Byte-Capacity Residency).
//    Fires on `InnerSubtileComputeAt`, whenever a producer is 100% thread-private (`pointwise_thread_private`
//    with zero cross-thread stencil sharing, e.g. structure-tensor products or per-pixel maxima, or
//    thread-private associative reductions), or when its block footprint
//    exceeds `gpu_shared_budget`. Never promote raw-input boundary wrappers (`is_pure_input_boundary_wrapper`)
//    into thread registers with RDom-dilated symbolic bounds; fall back to `ComputeInline` for them.
bool try_place_gpu_thread_register(PlacementState &state,
                                   ScheduleTree &tree,
                                   const PlacementContext &ctx,
                                   const PlacementContext &eff_ctx,
                                   const LatticeSite &site,
                                   int innermost_block_pos,
                                   int innermost_thread_pos,
                                   bool gpu_shared_stages_ok,
                                   bool has_scatter_or_seq,
                                   bool is_boundary_wrap,
                                   int block_death_step) {
    const FuncNode &node = ctx.dag.nodes[site.idx];
    FuncScheduleSpec &spec = tree.funcs[site.idx];
    const GPUCandidateConfig &eff_gpu_cfg = eff_ctx.gpu_cfg;
    const bool pointwise_thread_private =
        !has_scatter_or_seq &&
        !is_boundary_wrap &&
        innermost_thread_pos >= 0 &&
        site.lcp[innermost_thread_pos].func_name == ctx.dag.nodes[site.common_root_host].name &&
        node.root_bounds.size() <= ctx.dag.nodes[site.common_root_host].root_bounds.size() &&
        outgoing_edges_spatially_thread_private(ctx.dag, node) &&
        !any_outgoing_edge_has_gather(ctx.dag, node);
    const bool block_exceeds_shared =
        (innermost_block_pos < 0 ||
         !state.can_fit_gpu_shared(site.common_root_host, site.idx, block_death_step, site.outer_box_bytes) ||
         num_func_stages(node) > 2 ||
         (eff_gpu_cfg.prefer_reuse_axis && num_func_stages(node) >= 2 && node.preferred_reuse_lane_dim >= 0));
    if (!(node.is_wrapper && node.producers.empty()) &&
        !is_boundary_wrap &&
        (state.lattice_level == DominanceLatticeLevel::InnerSubtileComputeAt ||
         block_exceeds_shared || pointwise_thread_private) &&
        innermost_thread_pos >= 0 && gpu_shared_stages_ok) {
        std::vector<int64_t> thread_box(node.root_bounds.size(), 1);
        std::vector<bool> thread_dim_const(node.root_bounds.size(), true);
        std::vector<bool> cons_dim_const_all(node.root_bounds.size(), true);
        uint64_t max_threads_in_block = 1;
        bool consumer_has_nonconst_rdom = false;
        for (const auto &[c_idx, c_st] : site.read_sites) {
            const FuncNode &cnode = ctx.dag.nodes[c_idx];
            const FuncScheduleSpec &cspec = tree.funcs[c_idx];
            if (const StageAnalysis *csa = find_stage_analysis(cnode, c_st)) {
                for (const DimBound &rv : csa->rvars) {
                    if (!rv.is_constant) {
                        consumer_has_nonconst_rdom = true;
                        break;
                    }
                }
            }
            std::vector<int64_t> c_tbox;
            std::vector<bool> c_dim_const;
            compute_gpu_per_thread_consumer_box(
                cnode, cspec, state.outer_box_of[c_idx], eff_gpu_cfg, c_tbox, c_dim_const);
            const uint64_t bx_u = static_cast<uint64_t>((std::max)(1, eff_gpu_cfg.bx));
            const uint64_t by_u = static_cast<uint64_t>((std::max)(1, eff_gpu_cfg.by));
            max_threads_in_block = (std::max)(max_threads_in_block, bx_u * by_u);
            std::vector<int64_t> pb = compute_exact_producer_box_extents(ctx.dag, node, cnode, c_tbox);
            bool affine_same_rank = !consumer_has_nonconst_rdom &&
                                    (c_dim_const.size() >= node.root_bounds.size()) &&
                                    outgoing_edges_spatially_thread_private(ctx.dag, node);
            for (const EdgeFootprint &ef : cnode.incoming_edges) {
                if (ef.producer_name == node.name &&
                    (ef.has_data_dependent_gather || ef.is_downsample ||
                     ef.is_upsample || ef.binds_rvar_to_pure_dim)) {
                    affine_same_rank = false;
                    break;
                }
            }
            for (size_t d = 0; d < thread_box.size() && d < pb.size(); ++d) {
                thread_box[d] = (std::max)(thread_box[d], pb[d]);
                const bool dim_matches_cons =
                    (affine_same_rank && d < c_dim_const.size() && c_dim_const[d] &&
                     d < cnode.root_bounds.size() &&
                     (node.root_bounds[d].extent_est == cnode.root_bounds[d].extent_est ||
                      (d >= 2 && pb[d] <= 4 && node.root_bounds[d].extent_est <= 4)));
                if (!dim_matches_cons) {
                    cons_dim_const_all[d] = false;
                }
                if (pb[d] > 1 && !node.root_bounds[d].is_constant && !dim_matches_cons) {
                    thread_dim_const[d] = false;
                }
            }
        }
        const uint64_t thread_box_bytes = compute_box_bytes(node, thread_box);
        const bool thread_recompute_ok =
            (static_cast<double>(max_threads_in_block) * static_cast<double>(thread_box_bytes) <=
             ctx.gtune.gpu_thread_local_max_recompute *
                 static_cast<double>((std::max)(uint64_t{1}, site.outer_box_bytes)));
        const std::vector<std::string> p_args = get_pure_storage_args(node);
        bool all_thread_dims_const = (p_args.size() == thread_box.size() && p_args.size() == node.root_bounds.size());
        if (all_thread_dims_const) {
            for (size_t d = 0; d < thread_box.size(); ++d) {
                if (thread_box[d] > 1 && !thread_dim_const[d]) {
                    all_thread_dims_const = false;
                    break;
                }
            }
        }
        // Only place inside `GPUThread` when all non-unit per-thread extents are compile-time constant
        // so `MemoryType::Register` succeeds (otherwise `MemoryType::Auto` spills to massive `global_alloc` VRAM).
        // Attach `.bound_extent()` on every pure dim whose required box comes solely from constant
        // per-thread consumer splits (ignoring `node`'s own RDom, which does not widen pure bounds),
        // preventing unprovable host-only error assertions inside GPU PTX kernels.
        if (!has_scatter_or_seq && all_thread_dims_const &&
            thread_box_bytes <= static_cast<uint64_t>(ctx.gtune.gpu_thread_local_max_bytes) &&
            thread_recompute_ok) {
            spec.placement = PlacementKind::ComputeAt;
            spec.compute_at_func = site.lcp[innermost_thread_pos].func_name;
            spec.compute_at_var = site.lcp[innermost_thread_pos].var_name;
            spec.memory_type = MemoryType::Register;
            if (!consumer_has_nonconst_rdom) {
                for (size_t d = 0; d < p_args.size(); ++d) {
                    if (thread_box[d] <= 1 || node.root_bounds[d].is_constant || cons_dim_const_all[d]) {
                        spec.bound_extents.push_back(
                            BoundExtentSpec{p_args[d], static_cast<int>((std::max)(int64_t{1}, thread_box[d]))});
                    }
                }
            }
            commit_nested(state, tree, eff_ctx, site, innermost_thread_pos, site.prop_outer_box, thread_box);
            return true;
        }
    }
    return false;
}

// 4. Block-level `GPUShared` tile at the innermost `GPUBlock` loop, optionally staging shared->register loads for its consumers.
bool try_place_gpu_block_shared(PlacementState &state,
                                ScheduleTree &tree,
                                const PlacementContext &ctx,
                                const PlacementContext &eff_ctx,
                                const LatticeSite &site,
                                int innermost_block_pos,
                                int block_death_step) {
    const FuncNode &node = ctx.dag.nodes[site.idx];
    FuncScheduleSpec &spec = tree.funcs[site.idx];
    const GPUCandidateConfig &eff_gpu_cfg = eff_ctx.gpu_cfg;
    if (!(node.is_wrapper && node.producers.empty()) &&
        state.can_fit_gpu_shared(site.common_root_host, site.idx, block_death_step, site.outer_box_bytes)) {
        spec.placement = PlacementKind::ComputeAt;
        spec.compute_at_func = site.lcp[innermost_block_pos].func_name;
        spec.compute_at_var = site.lcp[innermost_block_pos].var_name;
        spec.memory_type = MemoryType::GPUShared;
        state.reserve_gpu_shared(site.common_root_host, site.idx, block_death_step, site.outer_box_bytes);
        commit_nested(state, tree, eff_ctx, site, innermost_block_pos, site.prop_outer_box, site.prop_outer_box);
        // When this `GPUShared` tile feeds realized consumers with an unrolled `RVar` dim-0
        // split (e.g. a depthwise -> pointwise convolution) or a 2D stencil window on an
        // unrolled thread tile (e.g. a gradient feeding a 3x3 box sum), stage shared->register loads via
        // `Register` `WrapEdge`. Multi-consumer `ComputeAt` tiles use `f.in()` (`consumer_funcs`
        // empty) so Halide never rejects partial wrapper definitions across inlined siblings.
        if (ctx.gtune.enable_two_level_in_staging && !site.read_sites.empty() &&
            node.num_tuple_elements == 1 && node.root_bounds.size() <= 4) {
            std::vector<int> distinct_cons;
            std::set<int> seen_cons_idx;
            for (const auto &[c_idx_rs, _] : site.read_sites) {
                if (seen_cons_idx.insert(c_idx_rs).second) {
                    distinct_cons.push_back(c_idx_rs);
                }
            }
            for (int c_idx_rs : distinct_cons) {
                const FuncNode &cnode = ctx.dag.nodes[c_idx_rs];
                const FuncScheduleSpec &cspec = tree.funcs[cnode.topo_index];
                StagingSpec reg_vn;
                reg_vn.kind = StagingKind::WrapEdge;
                reg_vn.consumer_funcs.push_back(cnode.name);
                reg_vn.anchor_func = site.lcp[innermost_block_pos].func_name;
                reg_vn.compute_at_var = site.lcp[innermost_block_pos].var_name;
                reg_vn.memory_type = MemoryType::GPUShared;
                try_attach_register_load_stage_in(
                    ctx.dag, node, cnode, cspec, state.outer_box_of[cnode.topo_index],
                    eff_gpu_cfg, ctx.gtune, reg_vn);
                if (reg_vn.stage_loads_in_registers && !reg_vn.reg_compute_at_var.empty()) {
                    reg_vn.memory_type = MemoryType::Register;
                    if (reg_vn.anchor_func == site.lcp[innermost_block_pos].func_name &&
                        reg_vn.compute_at_var == site.lcp[innermost_block_pos].var_name) {
                        bool on_cnode_stage = false;
                        for (const StageScheduleSpec &cst : cspec.stages) {
                            for (const SplitDirective &sp : cst.splits) {
                                if (sp.is_rvar && sp.outer_var == reg_vn.reg_compute_at_var) {
                                    on_cnode_stage = true;
                                    break;
                                }
                            }
                        }
                        reg_vn.anchor_func =
                            (!on_cnode_stage &&
                             cspec.placement == PlacementKind::ComputeAt &&
                             cspec.memory_type == MemoryType::Register &&
                             !cspec.compute_at_func.empty()) ?
                                cspec.compute_at_func :
                                cnode.name;
                        reg_vn.compute_at_var = reg_vn.reg_compute_at_var;
                    }
                    if (distinct_cons.size() >= 2) {
                        // Verify every sibling read site lives at/inside `(reg_vn.anchor_func, reg_vn.reg_compute_at_var)`
                        // before emitting a shared `f.in()` wrapper covering all consumers.
                        bool all_under_reg_anchor = true;
                        for (int other_idx : distinct_cons) {
                            const FuncNode &onode = ctx.dag.nodes[other_idx];
                            const FuncScheduleSpec &ospec = tree.funcs[onode.topo_index];
                            if (onode.name == reg_vn.anchor_func) {
                                continue;
                            }
                            if (ospec.placement != PlacementKind::ComputeAt ||
                                ospec.compute_at_func != reg_vn.anchor_func ||
                                ospec.compute_at_var != reg_vn.reg_compute_at_var) {
                                all_under_reg_anchor = false;
                                break;
                            }
                        }
                        if (!all_under_reg_anchor) {
                            continue;
                        }
                        reg_vn.consumer_funcs.clear();
                    }
                    spec.stagings.push_back(std::move(reg_vn));
                    break;
                }
            }
        }
        return true;
    }
    return false;
}

// 5. `ComputeRoot` global kernel (or `ComputeInline` raw `Input<Buffer>` wrapper), optionally
//    staging stencil/contraction/sublinear-brick reads into `GPUShared`/`GPUSharedAsync` via
//    `Func::in(consumer)` with hardware-parametric vectorized loads & coprime bank padding.
void place_gpu_root_with_in_staging(PlacementState &state,
                                    ScheduleTree &tree,
                                    const PlacementContext &ctx,
                                    const PlacementContext &eff_ctx,
                                    const LatticeSite &site,
                                    int innermost_block_pos,
                                    int block_death_step) {
    const FuncNode &node = ctx.dag.nodes[site.idx];
    FuncScheduleSpec &spec = tree.funcs[site.idx];
    const GPUCandidateConfig &eff_gpu_cfg = eff_ctx.gpu_cfg;
    const bool is_raw_wrap = (node.is_wrapper && node.producers.empty() && can_inline_func(node));
    spec.placement = is_raw_wrap ? PlacementKind::ComputeInline : PlacementKind::ComputeRoot;
    if (eff_gpu_cfg.stage_rvar_in_shared && innermost_block_pos >= 0 && site.read_sites.size() == 1 &&
        (!all_outgoing_edges_pointwise(ctx.dag, node) || is_raw_wrap) &&
        !any_outgoing_edge_has_gather(ctx.dag, node) &&
        state.can_fit_gpu_shared(site.common_root_host, is_raw_wrap ? site.read_sites[0].first : site.idx, block_death_step, site.outer_box_bytes)) {
        const FuncNode &cnode = ctx.dag.nodes[site.read_sites[0].first];
        const FuncNode *anchor_node = ctx.dag.find_node(site.lcp[innermost_block_pos].func_name);
        if (anchor_node != nullptr) {
            StagingSpec vn;
            vn.kind = StagingKind::WrapEdge;
            vn.consumer_funcs.push_back(cnode.name);
            vn.anchor_func = anchor_node->name;
            vn.compute_at_var = site.lcp[innermost_block_pos].var_name;
            vn.memory_type = MemoryType::GPUShared;
            const int64_t p_e0 = !site.prop_outer_box.empty() ? site.prop_outer_box[0] : 1;
            adapt_gpu_shared_in_threads(
                node, ctx.target, ctx.hw, p_e0, eff_gpu_cfg.bx, eff_gpu_cfg.by,
                vn.bx, vn.by, vn.vec_lanes);
            vn.align_modulus = compute_coprime_stride_modulus(
                node, site.prop_outer_box, /*is_gpu_shared=*/true,
                vn.vec_lanes, ctx.hw, ctx.gtune);
            vn.est_bytes = site.outer_box_bytes;
            try_upgrade_to_gpu_shared_async(
                node, *anchor_node, spec.placement, site.prop_outer_box,
                ctx.target, eff_gpu_cfg, ctx.gtune, vn);
            try_attach_register_load_stage_in(
                ctx.dag, node, cnode, tree.funcs[cnode.topo_index],
                state.outer_box_of[cnode.topo_index], eff_gpu_cfg, ctx.gtune, vn);
            spec.stagings.push_back(std::move(vn));
            state.reserve_gpu_shared(site.common_root_host, is_raw_wrap ? cnode.topo_index : site.idx, block_death_step, site.outer_box_bytes);
        }
    }
    if (!is_raw_wrap) {
        place_at_root(state, tree, ctx, site.idx);
    }
}

// Places producer `idx` along the GPU dominance lattice (`RVar` panel `GPUShared` ->
// `GPUThread` local -> `GPUBlock` `GPUShared` -> `ComputeRoot` with optional `Func::in()` `GPUShared`)
// and populates its stage schedules, scopes, and shared-memory accounting.
void place_producer_on_gpu_lattice(PlacementState &state,
                                   ScheduleTree &tree,
                                   const PlacementContext &ctx,
                                   const LatticeSite &site) {
    const FuncNode &node = ctx.dag.nodes[site.idx];
    FuncScheduleSpec &spec = tree.funcs[site.idx];

    int innermost_block_pos = -1;
    int innermost_thread_pos = -1;
    for (int k = 0; k < static_cast<int>(site.lcp.size()); ++k) {
        if (site.lcp[k].annotation == LoopAnnotation::GPUBlock) {
            innermost_block_pos = k;
        } else if (site.lcp[k].annotation == LoopAnnotation::GPUThread ||
                   site.lcp[k].annotation == LoopAnnotation::GPULane) {
            innermost_thread_pos = k;
        }
    }

    bool gpu_shared_stages_ok = true;
    for (int s = 0; s < num_func_stages(node); ++s) {
        StageDimsInfo sd = extract_stage_dims(node, ctx.trace, s);
        const StageAnalysis *sa = find_stage_analysis(node, s);
        if (sd.pure_dims.empty() || (sa && sa->has_sequential_self_dep)) {
            gpu_shared_stages_ok = false;
            break;
        }
    }

    // Invariant 1: Hoist loop-invariant producers (`outer_box >= root_box` across >1 blocks) to `ComputeRoot`.
    uint64_t n_gpu_blocks = 1ULL;
    if (should_hoist_invariant_producer_to_root(
            state, ctx.dag, node, site.common_root_host, site.outer_box_bytes, &site.prop_outer_box, /*is_gpu=*/true, &n_gpu_blocks)) {
        place_at_root(state, tree, ctx, site.idx);
        return;
    }

    const auto [host_eff_bx, host_eff_by] =
        extract_effective_gpu_threads(tree.funcs[site.common_root_host], ctx.gpu_cfg);
    GPUCandidateConfig eff_gpu_cfg = ctx.gpu_cfg;
    eff_gpu_cfg.bx = host_eff_bx;
    eff_gpu_cfg.by = host_eff_by;
    const PlacementContext eff_ctx = ctx.with_gpu_cfg(eff_gpu_cfg);

    if (innermost_block_pos >= 0 && gpu_shared_stages_ok &&
        try_place_gpu_rvar_panel(state, tree, ctx, eff_ctx, site, innermost_block_pos)) {
        return;
    }
    if (innermost_block_pos >= 0 && gpu_shared_stages_ok && num_func_stages(node) >= 2 &&
        site.read_sites.size() == 1 && eff_gpu_cfg.rdom_strategy == RDomStrategy::RegisterAccum &&
        try_place_gpu_block_register(state, tree, ctx, eff_ctx, site, innermost_block_pos)) {
        return;
    }
    const bool has_scatter_or_seq = has_slide_hazard(node);
    const int block_death_step = compute_gpu_shared_death_step(ctx.dag, tree, site.common_root_host, site.idx, site.read_sites);
    const bool is_boundary_wrap =
        is_pure_input_boundary_wrapper(ctx.dag, node, total_node_alu_ops(node), (std::max)(24, ctx.gtune.max_inlined_ast_ops / 2));
    if (try_place_gpu_thread_register(state, tree, ctx, eff_ctx, site, innermost_block_pos, innermost_thread_pos,
                                      gpu_shared_stages_ok, has_scatter_or_seq, is_boundary_wrap, block_death_step)) {
        return;
    }

    // 4. Block-Level `GPUShared` Tile:
    // Skip `GPUShared` for zero-cross-thread-reuse 1:1 pointwise inlineable stages (where threads
    // never share elements across the CTA), avoiding pointless shared allocations and `__syncthreads()`.
    const bool zero_cross_thread_reuse_1to1 =
        !has_scatter_or_seq && num_func_stages(node) <= 1 &&
        node.root_bounds.size() == ctx.dag.nodes[site.common_root_host].root_bounds.size() &&
        all_outgoing_edges_pointwise(ctx.dag, node) &&
        !any_outgoing_edge_has_gather(ctx.dag, node) &&
        max_outgoing_stencil_span(ctx.dag, node, 0) <= 1 &&
        max_outgoing_stencil_span(ctx.dag, node, 1) <= 1 &&
        can_inline_func(node) && total_node_alu_ops(node) <= ctx.gtune.max_inlined_ast_ops;
    if (zero_cross_thread_reuse_1to1 && !(node.is_wrapper && node.producers.empty())) {
        spec.placement = PlacementKind::ComputeInline;
        return;
    }
    if (innermost_block_pos >= 0 && gpu_shared_stages_ok &&
        try_place_gpu_block_shared(state, tree, ctx, eff_ctx, site, innermost_block_pos, block_death_step)) {
        return;
    }

    // If a derived input-boundary wrapper (`select(clamp(...))` over an input buffer) did not fit
    // in `GPUShared`, inline it directly into its consumer instead of launching a separate global
    // kernel; raw `ImageParam` wrappers continue to step 5 so they can emit `WrapEdge` panels.
    if (is_boundary_wrap && !(node.is_wrapper && node.producers.empty()) && can_inline_func(node)) {
        spec.placement = PlacementKind::ComputeInline;
        return;
    }

    place_gpu_root_with_in_staging(state, tree, ctx, eff_ctx, site, innermost_block_pos, block_death_step);
}

// Loop positions in the consumers' common scope path `lcp` that anchor CPU nested placements:
// the innermost parallel loop `par_pos` (or the outermost loop), the scanline loop `yi_pos`
// directly inside it, and the innermost serial x-tile loop `xo_pos` (-1 when absent).
struct CPUAnchorScopes {
    int par_pos = 0;
    int yi_pos = -1;
    int xo_pos = -1;
};

CPUAnchorScopes find_cpu_anchor_scopes(const std::vector<ScopeEntry> &lcp, const FuncNode &node) {
    int par_pos = -1;
    for (int k = 0; k < static_cast<int>(lcp.size()); ++k) {
        if (lcp[k].annotation == LoopAnnotation::Parallel) {
            par_pos = k;
        }
    }
    if (par_pos < 0) {
        par_pos = 0;
    }

    const std::string &anchor_func = lcp[par_pos].func_name;
    int yi_pos = -1;
    int xo_pos = -1;
    // `yi_pos` for `SlidingRing` must be the immediate outer scanline loop `par_pos + 1`
    // (never inside an unfused `pg_xo` tile loop, which would re-warm the ring buffer per X-tile).
    if (par_pos + 1 < static_cast<int>(lcp.size()) &&
        lcp[par_pos + 1].func_name == anchor_func &&
        !lcp[par_pos + 1].is_rvar &&
        lcp[par_pos + 1].annotation == LoopAnnotation::Serial &&
        lcp[par_pos + 1].var_name.find(kVecTileOuterPrefix) != 0) {
        yi_pos = par_pos + 1;
    }
    const bool has_rvar_func_prod = node.has_nonwrapper_rvar_producer;
    for (int k = par_pos + 1; k < static_cast<int>(lcp.size()); ++k) {
        if (lcp[k].func_name != anchor_func || is_parallel_like_annotation(lcp[k].annotation)) {
            break;
        }
        if (!lcp[k].is_rvar && lcp[k].annotation == LoopAnnotation::Serial &&
            (lcp[k].var_name.find(kVecTileOuterPrefix) == 0 ||
             (!has_rvar_func_prod && lcp[k].var_name.find(kChannelTileOuterPrefix) == 0) ||
             (yi_pos >= 0 && k > yi_pos && (has_rvar_func_prod ? lcp[k].var_name.find(kChannelTileOuterPrefix) != 0 : true)))) {
            xo_pos = k;
        }
    }
    return {par_pos, yi_pos, xo_pos};
}

// 1. Update-stage `RVar` / `ro` producer slice fusion & Uniform Input Edge Staging (Invariants 2 + 7).
bool try_place_cpu_rvar_slice(PlacementState &state,
                              ScheduleTree &tree,
                              const PlacementContext &ctx,
                              const LatticeSite &site,
                              int par_pos) {
    const FuncNode &node = ctx.dag.nodes[site.idx];
    FuncScheduleSpec &spec = tree.funcs[site.idx];
    const bool is_raw_cpu_in_wrap = (node.is_wrapper && node.producers.empty() && ctx.cpu_cfg.rvar_chunk > 0);
    RVarFusionCandidate rvar_cand = find_rvar_fusion_candidate(
        state, ctx.dag, node, site.read_sites, site.lcp, par_pos,
        site.outer_box_bytes, is_raw_cpu_in_wrap, ctx.gtune);
    if (rvar_cand.valid &&
        state.active_l2_per_root[site.common_root_host] + rvar_cand.box_bytes <= state.budgets.l2_budget) {
        if (is_raw_cpu_in_wrap && site.read_sites.size() == 1 &&
            rvar_cand.box_bytes <= state.budgets.stack_budget) {
            const FuncNode &cnode = ctx.dag.nodes[site.read_sites[0].first];
            if (cnode.name == site.lcp[rvar_cand.lcp_pos].func_name) {
                spec.placement = PlacementKind::ComputeInline;
                StagingSpec vn;
                vn.kind = StagingKind::WrapEdge;
                vn.consumer_funcs.push_back(cnode.name);
                vn.anchor_func = cnode.name;
                vn.compute_at_var = site.lcp[rvar_cand.lcp_pos].var_name;
                vn.memory_type = MemoryType::Stack;
                vn.hoist_storage = false;
                vn.vec_lanes = natural_vector_lanes(node, ctx.hw);
                vn.align_modulus = compute_coprime_stride_modulus(
                    node, rvar_cand.box_extents, /*is_gpu_shared=*/false,
                    vn.vec_lanes, ctx.hw, ctx.gtune);
                vn.est_bytes = rvar_cand.box_bytes;
                spec.stagings.push_back(std::move(vn));
                return true;
            }
        }
        spec.placement = PlacementKind::ComputeAt;
        spec.compute_at_func = site.lcp[rvar_cand.lcp_pos].func_name;
        spec.compute_at_var = site.lcp[rvar_cand.lcp_pos].var_name;
        spec.memory_type = (rvar_cand.box_bytes <= state.budgets.stack_budget) ?
                               MemoryType::Stack :
                               MemoryType::Auto;
        spec.hoist_storage = (spec.memory_type != MemoryType::Stack);
        if (spec.memory_type == MemoryType::Stack) {
            bound_direct_rvar_dim0(spec, ctx.dag, node, site.read_sites, rvar_cand.box_extents);
        }
        state.active_l2_per_root[site.common_root_host] += rvar_cand.box_bytes;
        state.rvar_box_of[site.idx] = rvar_cand.box_extents;
        state.rvar_scope_key_of[site.idx] =
            site.lcp[rvar_cand.lcp_pos].func_name + "." + site.lcp[rvar_cand.lcp_pos].var_name;
        commit_nested(state, tree, ctx, site, rvar_cand.lcp_pos, rvar_cand.box_extents, rvar_cand.box_extents);
        return true;
    }
    return false;
}

// Producer box required by the consumers' inner x-tile (`xo_pos`) iteration: the root host's
// per-task tile extents (widened along dim 0 when a `pg_do` loop sits inside `xo`), or the
// configured unrolled micro-tile when the host has no tile extents.
std::vector<int64_t> inner_xo_producer_box(const ScheduleTree &tree,
                                           const PlacementContext &ctx,
                                           const LatticeSite &site,
                                           int xo_pos,
                                           const std::string &anchor_func) {
    const FuncNode &node = ctx.dag.nodes[site.idx];
    std::vector<int64_t> xo_prod_box(node.root_bounds.size(), 1);
    const int natural_v = natural_vector_lanes(node, ctx.hw);
    const FuncScheduleSpec &host_spec = tree.funcs[site.common_root_host];
    std::vector<int64_t> xo_cons_box(ctx.dag.nodes[site.common_root_host].root_bounds.size(), 1);
    if (!host_spec.tile_extents.empty()) {
        for (size_t d = 0; d < xo_cons_box.size() && d < host_spec.tile_extents.size(); ++d) {
            xo_cons_box[d] = (std::max)(int64_t{1}, static_cast<int64_t>(host_spec.tile_extents[d]));
        }
        bool do_is_inner_to_xo = false;
        for (size_t j = static_cast<size_t>(xo_pos) + 1; j < site.lcp.size(); ++j) {
            if (site.lcp[j].func_name == anchor_func && site.lcp[j].var_name.find(kChannelTileOuterPrefix) == 0) {
                do_is_inner_to_xo = true;
                break;
            }
        }
        if (do_is_inner_to_xo && !xo_cons_box.empty()) {
            xo_cons_box[0] = (std::max)(xo_cons_box[0], ctx.dag.nodes[site.common_root_host].root_bounds[0].extent_est);
        }
    } else {
        if (!xo_cons_box.empty()) {
            xo_cons_box[0] = (std::max)(8, natural_v * (std::max)(1, ctx.cpu_cfg.unroll_x));
        }
        if (xo_cons_box.size() >= 2 && ctx.cpu_cfg.unroll_y > 1) {
            xo_cons_box[1] = ctx.cpu_cfg.unroll_y;
        }
        if (xo_cons_box.size() >= 3 && ctx.cpu_cfg.unroll_c > 1) {
            xo_cons_box[2] = ctx.cpu_cfg.unroll_c;
        }
    }
    for (const auto &[c_idx, _] : site.read_sites) {
        auto pb = compute_exact_producer_box_extents(ctx.dag, node, ctx.dag.nodes[c_idx], xo_cons_box);
        for (size_t d = 0; d < xo_prod_box.size() && d < pb.size(); ++d) {
            xo_prod_box[d] = (std::max)(xo_prod_box[d], pb[d]);
        }
    }
    return xo_prod_box;
}

// Places producer `idx` along the CPU dominance lattice (`InnerSubtileComputeAt` -> `SlidingRing` ->
// `OuterTileComputeAt` -> `ComputeRoot`) under exact L1/L2 capacity and recomputation bounds.
// Mutates `tree.funcs[idx]`, stage scopes, boxes, and `state.active_l2_per_root`.
void place_producer_on_cpu_lattice(PlacementState &state,
                                   ScheduleTree &tree,
                                   const PlacementContext &ctx,
                                   const LatticeSite &site,
                                   int64_t alu_ops) {
    const FuncNode &node = ctx.dag.nodes[site.idx];
    FuncScheduleSpec &spec = tree.funcs[site.idx];

    const auto [par_pos, yi_pos, xo_pos] = find_cpu_anchor_scopes(site.lcp, node);
    const std::string &anchor_func = site.lcp[par_pos].func_name;

    // Invariant 1 (Footprint-Invariance Hoisting): if `node`'s required domain inside `par_pos`
    // equals its full `ComputeRoot` domain (`outer_box_bytes >= root_bytes_u64`) across `n_host_tasks > 1`,
    // hoist immediately above the parallel loop to `ComputeRoot`.
    uint64_t n_host_tasks = 1ULL;
    if (should_hoist_invariant_producer_to_root(
            state, ctx.dag, node, site.common_root_host, site.outer_box_bytes, nullptr, /*is_gpu=*/false, &n_host_tasks)) {
        place_at_root(state, tree, ctx, site.idx);
        return;
    }

    if (try_place_cpu_rvar_slice(state, tree, ctx, site, par_pos)) {
        return;
    }

    // Compute exact transitive cold-start row span `yi_prod_box` from `state.yi_box_of` so ring
    // folding reflects cumulative multi-stage stencil warm-up (`1 + sum_halo_y`) rather than single-edge span.
    std::vector<int64_t> yi_prod_box(node.root_bounds.size(), 1);
    for (const auto &[c_idx, _] : site.read_sites) {
        std::vector<int64_t> yi_cbox = !state.yi_box_of[c_idx].empty() ?
                                           state.yi_box_of[c_idx] :
                                           state.outer_box_of[c_idx];
        auto pb = compute_exact_producer_box_extents(ctx.dag, node, ctx.dag.nodes[c_idx], yi_cbox);
        for (size_t d = 0; d < yi_prod_box.size() && d < pb.size(); ++d) {
            yi_prod_box[d] = (std::max)(yi_prod_box[d], pb[d]);
        }
    }
    const uint64_t yi_row_bytes = compute_box_bytes(node, yi_prod_box);

    // Law 1 (Memory Placement & Staging Law — Zero Stage-Count Gate on Sliding & Subtile Fusion):
    // Halide's `SlidingWindow` pass supports multi-stage functions whenever no update stage scatters
    // or carries a sequential self-dependency along the sliding axis (`SlidingWindow.cpp`).
    const bool can_slide_func = !has_slide_hazard(node) && !is_extern_func(node);
    const uint64_t yi_trips = (yi_pos > par_pos && yi_pos < static_cast<int>(site.lcp.size())) ?
                                  static_cast<uint64_t>((std::max)(int64_t{1}, site.lcp[yi_pos].trip_count_est)) :
                                  uint64_t{1};
    const bool zero_spatial_halo =
        (max_outgoing_stencil_span(ctx.dag, node, 0) <= 1 &&
         max_outgoing_stencil_span(ctx.dag, node, 1) <= 1);
    const bool work_conserving_multistage =
        (site.read_sites.size() == 1 && !any_outgoing_edge_has_gather(ctx.dag, node) &&
         (zero_spatial_halo ||
          (yi_row_bytes < site.outer_box_bytes &&
           static_cast<double>(yi_trips) * static_cast<double>(yi_row_bytes) <=
               ctx.gtune.rvar_fusion_max_recompute_ratio *
                   static_cast<double>((std::max)(uint64_t{1}, site.outer_box_bytes)))));
    const bool can_subtile_func = (num_func_stages(node) <= 1) ||
                                  (site.read_sites.size() == 1 && all_outgoing_edges_pointwise(ctx.dag, node)) ||
                                  work_conserving_multistage;

    const uint64_t root_bytes_u64 = static_cast<uint64_t>((std::max)(int64_t{1}, node.estimated_root_bytes));
    const uint64_t total_tiled_bytes = saturating_mul_u64(n_host_tasks, site.outer_box_bytes);
    const double tiled_to_root_ratio =
        static_cast<double>(total_tiled_bytes) / static_cast<double>((std::max)(uint64_t{1}, root_bytes_u64));
    const bool coarse_recompute_excess =
        (node.estimated_root_points >= ctx.gtune.coarse_recompute_min_points &&
         ((num_func_stages(node) > 1 && tiled_to_root_ratio > ctx.gtune.coarse_recompute_multistage_ratio) ||
          (alu_ops >= ctx.gtune.coarse_recompute_heavy_alu_ops && tiled_to_root_ratio > ctx.gtune.coarse_recompute_heavy_ratio) ||
          tiled_to_root_ratio > ctx.gtune.coarse_recompute_max_ratio));

    const FuncTraceSummary *ts = find_trace_summary(ctx.trace, node.name);
    const bool non_monotonic = ts && ts->has_non_monotonic_access;
    const int64_t max_span_y = max_outgoing_stencil_span(ctx.dag, node, 1);
    std::vector<int64_t> ring_box = site.prop_outer_box;
    std::vector<int64_t> steady_ring_box = site.prop_outer_box;
    int64_t fold_rows = ring_box.size() >= 2 ? ring_box[1] : 1;
    if (!non_monotonic && can_slide_func && ring_box.size() >= 2) {
        const int64_t warmup_rows = (std::max)(yi_prod_box[1], max_span_y + 1);
        fold_rows = next_power_of_two_int((std::max)(int64_t{2}, warmup_rows));
        ring_box[1] = (std::min)(ring_box[1], fold_rows);
        steady_ring_box[1] = (std::min)(steady_ring_box[1], (std::max)(int64_t{2}, max_span_y));
    }
    const uint64_t ring_bytes = compute_box_bytes(node, ring_box);
    const uint64_t steady_ring_l1_bytes = compute_box_bytes(node, steady_ring_box);

    uint64_t inner_xo_bytes = (std::numeric_limits<uint64_t>::max)();
    std::vector<int64_t> xo_prod_box(node.root_bounds.size(), 1);
    if (xo_pos > par_pos && can_subtile_func) {
        xo_prod_box = inner_xo_producer_box(tree, ctx, site, xo_pos, anchor_func);
        inner_xo_bytes = compute_box_bytes(node, xo_prod_box);
    }

    // Do not place inside `xo` if `node` has pure-invariant RVar control (Invariant 4 prefers
    // row-level `yi` placement so `RDom::where`/`mux` branches hoist across the full scanline)
    // or if `inner_xo_bytes` does not shrink relative to `yi_row_bytes` (Invariant 1).
    bool prefer_scanline_for_rvar_control = false;
    for (const StageAnalysis &sa_chk : node.stages) {
        if (sa_chk.has_pure_invariant_rvar_control) {
            prefer_scanline_for_rvar_control = true;
            break;
        }
    }
    const uint64_t enclose_above_xo_bytes = (yi_pos > par_pos) ? yi_row_bytes : site.outer_box_bytes;
    const bool can_inner_xo = (!coarse_recompute_excess &&
                               state.lattice_level == DominanceLatticeLevel::InnerSubtileComputeAt &&
                               xo_pos > par_pos &&
                               can_subtile_func &&
                               max_span_y == 1 &&
                               !prefer_scanline_for_rvar_control &&
                               inner_xo_bytes < enclose_above_xo_bytes &&
                               inner_xo_bytes <= state.budgets.l1_budget);

    const bool can_scanline_yi = (yi_pos > par_pos &&
                                  (can_slide_func || (can_subtile_func && max_span_y == 1)));
    const bool want_sliding = (!coarse_recompute_excess &&
                               can_scanline_yi &&
                               (state.lattice_level == DominanceLatticeLevel::SlidingRing ||
                                (state.lattice_level == DominanceLatticeLevel::InnerSubtileComputeAt && !can_inner_xo) ||
                                prefer_scanline_for_rvar_control));

    if (can_inner_xo) {
        if (inner_xo_bytes <= state.budgets.stack_budget) {
            spec.placement = PlacementKind::ComputeAt;
            spec.compute_at_func = anchor_func;
            spec.compute_at_var = site.lcp[xo_pos].var_name;
            spec.memory_type = MemoryType::Stack;
        } else {
            spec.placement = PlacementKind::StoreAtComputeAt;
            spec.store_at_func = anchor_func;
            spec.store_at_var = site.lcp[par_pos].var_name;
            spec.compute_at_func = anchor_func;
            spec.compute_at_var = site.lcp[xo_pos].var_name;
            spec.hoist_storage = true;
        }
        commit_nested(state, tree, ctx, site, xo_pos, xo_prod_box, xo_prod_box);
        return;
    }

    const bool has_vertical_overlap =
        (can_slide_func && yi_prod_box.size() >= 2 &&
         (yi_prod_box[1] >= 2 || max_span_y >= 2));
    const uint64_t eff_yi_l2_bytes = has_vertical_overlap ? ring_bytes : yi_row_bytes;
    const uint64_t eff_yi_l1_bytes = has_vertical_overlap ? steady_ring_l1_bytes : yi_row_bytes;
    const bool zero_halo_multistage_stack =
        (zero_spatial_halo && num_func_stages(node) >= 4 && site.read_sites.size() == 1 &&
         !any_outgoing_edge_has_gather(ctx.dag, node) && yi_row_bytes <= state.budgets.stack_budget);
    const bool sliding_fits_segment =
        ((eff_yi_l2_bytes < site.outer_box_bytes || zero_halo_multistage_stack) &&
         state.active_l2_per_root[site.common_root_host] + eff_yi_l2_bytes <= state.budgets.l2_budget &&
         (state.active_sliding_l1_per_root[site.common_root_host] == 0 ||
          state.active_sliding_l1_per_root[site.common_root_host] + eff_yi_l1_bytes <=
              state.budgets.sliding_l1_segment_budget));

    if (want_sliding && yi_pos > par_pos && !non_monotonic && sliding_fits_segment) {
        if (!has_vertical_overlap) {
            // Law 4 (Ring Overlap Law): when adjacent `yi` iterations have zero overlap
            // (`yi_prod_box[1] <= 1`, e.g., horizontal stencils `blur_x`, `Ix`/`Iy`, `corrected`,
            // `blended`), Halide's `SlidingWindow` is a no-op (`min_req >= prev_max + 1`), so
            // `ComputeAt(yi)` allocates 1 L1-resident scanline instead of `tile_y` unfolded rows.
            spec.placement = PlacementKind::ComputeAt;
            spec.compute_at_func = anchor_func;
            spec.compute_at_var = site.lcp[yi_pos].var_name;
            if (yi_row_bytes <= state.budgets.stack_budget) {
                spec.memory_type = MemoryType::Stack;
            } else {
                spec.memory_type = MemoryType::Auto;
                spec.hoist_storage = true;
            }
        } else {
            spec.placement = PlacementKind::StoreAtComputeAt;
            spec.store_at_func = anchor_func;
            spec.store_at_var = site.lcp[par_pos].var_name;
            spec.compute_at_func = anchor_func;
            spec.compute_at_var = site.lcp[yi_pos].var_name;
            spec.hoist_storage = true;
        }

        try_fold_sliding_storage(spec, ctx, site, can_slide_func, yi_prod_box, max_span_y);

        state.active_l2_per_root[site.common_root_host] += eff_yi_l2_bytes;
        state.active_sliding_l1_per_root[site.common_root_host] += eff_yi_l1_bytes;
        commit_nested(state, tree, ctx, site, yi_pos, yi_prod_box, yi_prod_box);
        return;
    }

    const bool tile_fits_segment =
        (state.active_l2_per_root[site.common_root_host] + site.outer_box_bytes <= state.budgets.l2_budget &&
         (!want_sliding || state.active_sliding_l1_per_root[site.common_root_host] == 0));

    if (!coarse_recompute_excess && tile_fits_segment && site.outer_box_bytes <= root_bytes_u64) {
        spec.placement = PlacementKind::ComputeAt;
        spec.compute_at_func = anchor_func;
        spec.compute_at_var = site.lcp[par_pos].var_name;
        spec.memory_type = MemoryType::Auto;
        if (site.outer_box_bytes > state.budgets.stack_budget) {
            spec.hoist_storage = true;
        }
        state.active_l2_per_root[site.common_root_host] += site.outer_box_bytes;
        commit_nested(state, tree, ctx, site, par_pos, site.prop_outer_box, site.prop_outer_box);
        return;
    }

    // L1/L2 segment capacity saturated: checkpoint at `ComputeRoot` to start a fresh upstream segment.
    place_at_root(state, tree, ctx, site.idx);
}

// Invariant 6 (Multi-Consumer Cone Splitting via `Func::clone_in`) — Disjoint Cone Splitter.
// Approach: When a pure producer `node` feeds `2 <= m <= clone_in_max_consumers` consumers residing
//   in disjoint `ComputeRoot` loop trees (`LCA(C) = root`), evaluates the hardware Roofline inequality
//   comparing `(m - 1)` extra local ALU evaluations against `(m + 1)` global DRAM buffer passes:
//     `(m - 1) * alu_ops < ridge_point_flops_per_byte * (m + 1) * bytes_per_point`.
// Key Points:
//   - If Roofline-favorable and every consumer's per-tile producer footprint fits within L2 (CPU) or
//     `GPUShared` (GPU) under `clone_in_max_recompute_ratio`, attaches `CloneInSpec`s to consumers
//     `1 .. m-1` and leaves `read_sites` restricted to consumer `0` so `node` fuses into cone `0`
//     without a global `ComputeRoot` DRAM round-trip.
bool try_split_disjoint_consumer_cones(PlacementState &state,
                                       ScheduleTree &tree,
                                       const PlacementContext &ctx,
                                       const FuncNode &node,
                                       int idx,
                                       int64_t alu_ops,
                                       bool gather_out,
                                       std::vector<std::pair<int, int>> &read_sites) {
    if (gather_out || num_func_stages(node) != 1 || is_extern_func(node) ||
        ctx.gtune.clone_in_max_consumers < 2 || state.lattice_level == DominanceLatticeLevel::AllRoot) {
        return false;
    }

    std::vector<int> unique_cons;
    for (const auto &[c_idx, _] : read_sites) {
        if (std::find(unique_cons.begin(), unique_cons.end(), c_idx) == unique_cons.end()) {
            unique_cons.push_back(c_idx);
        }
    }
    const size_t m = unique_cons.size();
    if (m < 2 || static_cast<int>(m) > ctx.gtune.clone_in_max_consumers) {
        return false;
    }

    const double ridge = (std::max)(1.0, ctx.hw.memory_system.ridge_point_flops_per_byte);
    const double lhs_flops = static_cast<double>(m - 1) * static_cast<double>((std::max)(int64_t{1}, alu_ops));
    const double rhs_dram_equiv = ridge * static_cast<double>(m + 1) *
                                  static_cast<double>((std::max)(1, node.bytes_per_point));
    if (lhs_flops >= rhs_dram_equiv) {
        return false;
    }

    const bool is_gpu = ctx.caps.is_gpu;
    const uint64_t root_bytes = static_cast<uint64_t>((std::max)(int64_t{1}, node.estimated_root_bytes));
    std::vector<StagingSpec> clones;
    clones.reserve(m - 1);

    for (size_t j = 0; j < m; ++j) {
        const int c_idx = unique_cons[j];
        if (c_idx < 0 || c_idx >= static_cast<int>(state.stage_scopes.size()) ||
            state.stage_scopes[c_idx].empty() || state.outer_box_of[c_idx].empty()) {
            return false;
        }
        std::vector<std::vector<ScopeEntry>> c_paths;
        for (const auto &[rs_c, rs_st] : read_sites) {
            if (rs_c == c_idx && rs_st >= 0 &&
                rs_st < static_cast<int>(state.stage_scopes[c_idx].size()) &&
                !state.stage_scopes[c_idx][rs_st].empty()) {
                c_paths.push_back(state.stage_scopes[c_idx][rs_st]);
            }
        }
        if (c_paths.empty()) {
            return false;
        }
        const std::vector<ScopeEntry> cpath = longest_common_scope_prefix(c_paths);
        if (cpath.empty()) {
            return false;
        }
        const int rh = state.root_host_of[c_idx] >= 0 ? state.root_host_of[c_idx] : c_idx;
        int anchor_pos = -1;
        for (int k = 0; k < static_cast<int>(cpath.size()); ++k) {
            if ((is_gpu && cpath[k].annotation == LoopAnnotation::GPUBlock) ||
                (!is_gpu && cpath[k].annotation == LoopAnnotation::Parallel)) {
                anchor_pos = k;
            }
        }
        if (anchor_pos < 0 || cpath[anchor_pos].func_name != ctx.dag.nodes[c_idx].name) {
            return false;
        }
        const std::vector<int64_t> c_box =
            compute_exact_producer_box_extents(ctx.dag, node, ctx.dag.nodes[c_idx], state.outer_box_of[c_idx]);
        const uint64_t c_bytes = compute_box_bytes(node, c_box);
        if (is_gpu) {
            if (!state.can_fit_gpu_shared(rh, idx, c_idx, c_bytes)) {
                return false;
            }
        } else {
            if (state.active_l2_per_root[rh] + c_bytes > state.budgets.l2_budget) {
                return false;
            }
        }
        const uint64_t tasks = count_host_tasks(state, ctx.dag, rh);
        if (static_cast<double>(tasks) * static_cast<double>(c_bytes) >
            ctx.gtune.clone_in_max_recompute_ratio * static_cast<double>(root_bytes)) {
            return false;
        }
        if (j >= 1) {
            // Find the direct AST caller of `node` whose `ComputeInline` chain reaches `c_idx`.
            std::string direct_caller;
            for (const std::string &dc : node.consumers) {
                const FuncNode *dcn = ctx.dag.find_node(dc);
                if (!dcn) {
                    continue;
                }
                if (dcn->topo_index == c_idx) {
                    direct_caller = dc;
                    break;
                }
                std::vector<int> q = {dcn->topo_index};
                std::unordered_set<int> vis;
                bool reaches = false;
                bool reaches_other = false;
                while (!q.empty()) {
                    const int cur = q.back();
                    q.pop_back();
                    if (cur == c_idx) {
                        reaches = true;
                        continue;
                    }
                    if (tree.funcs[cur].placement != PlacementKind::ComputeInline) {
                        reaches_other = true;
                        continue;
                    }
                    for (const std::string &nx : ctx.dag.nodes[cur].consumers) {
                        if (const FuncNode *nxn = ctx.dag.find_node(nx)) {
                            if (vis.insert(nxn->topo_index).second) {
                                q.push_back(nxn->topo_index);
                            }
                        }
                    }
                }
                if (reaches && !reaches_other) {
                    direct_caller = dc;
                    break;
                }
            }
            if (direct_caller.empty()) {
                return false;
            }
            StagingSpec ci;
            ci.kind = StagingKind::SplitCone;
            ci.consumer_funcs.push_back(std::move(direct_caller));
            ci.anchor_func = ctx.dag.nodes[c_idx].name;
            ci.compute_at_var = cpath[anchor_pos].var_name;
            ci.memory_type = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
            ci.hoist_storage = (!is_gpu && c_bytes > state.budgets.stack_budget);
            ci.vec_lanes = is_gpu ? 1 : natural_vector_lanes(node, ctx.hw);
            ci.bx = ctx.gpu_cfg.bx;
            ci.by = ctx.gpu_cfg.by;
            clones.push_back(std::move(ci));
        }
    }

    for (StagingSpec &vn : clones) {
        tree.funcs[idx].stagings.push_back(std::move(vn));
    }
    read_sites = collect_effective_read_sites(ctx.dag, tree, idx);
    return !read_sites.empty();
}

// Sizes the per-node placement state for `ctx.dag` and derives the cache budgets, lattice
// level, and inlining policy for subgraph `sg`.
PlacementState init_placement_state(const PlacementContext &ctx, const Subgraph &sg) {
    const size_t num_nodes = ctx.dag.nodes.size();
    PlacementState state;
    const bool is_gpu = ctx.caps.is_gpu;
    state.sg_set.insert(sg.func_indices.begin(), sg.func_indices.end());
    state.root_cut_set.insert(sg.root_cut_func_indices.begin(), sg.root_cut_func_indices.end());
    state.budgets = compute_cache_budgets(ctx.hw, ctx.gtune);
    state.lattice_level = is_gpu ? ctx.gpu_cfg.lattice_level : ctx.cpu_cfg.lattice_level;
    state.allow_inline = is_gpu ? ctx.gpu_cfg.allow_inline : ctx.cpu_cfg.allow_inline;
    state.root_host_of.assign(num_nodes, -1);
    state.outer_box_of.resize(num_nodes);
    state.base_strip_box_of.resize(num_nodes);
    state.yi_box_of.resize(num_nodes);
    state.rvar_box_of.resize(num_nodes);
    state.rvar_scope_key_of.assign(num_nodes, "");
    state.active_l2_per_root.assign(num_nodes, 0);
    state.active_sliding_l1_per_root.assign(num_nodes, 0);
    state.shared_arena.reset(num_nodes, state.budgets.gpu_shared_budget);
    state.stage_scopes.resize(num_nodes);
    state.realized_ast_ops.resize(num_nodes, 0);
    for (size_t i = 0; i < num_nodes; ++i) {
        state.realized_ast_ops[i] = total_node_alu_ops(ctx.dag.nodes[i]);
    }

    return state;
}

// Computes the longest common loop-scope prefix `out_lcp` over all effective consumer read sites
// and their shared root host `out_root_host` (-1 when unknown, -2 when the sites span hosts).
// `out_lcp` is empty when any read site has no recorded scope path.
void compute_consumer_lca(const PlacementState &state,
                          const FuncGraphInfo &dag,
                          const std::vector<std::pair<int, int>> &read_sites,
                          std::vector<ScopeEntry> &out_lcp,
                          int &out_root_host) {
    std::vector<std::vector<ScopeEntry>> site_paths;
    site_paths.reserve(read_sites.size());
    bool all_paths_known = true;
    out_root_host = -1;
    for (const auto &[c_idx, c_stage] : read_sites) {
        if (c_idx < 0 || c_idx >= static_cast<int>(state.stage_scopes.size()) ||
            is_extern_func(dag.nodes[c_idx]) ||
            c_stage < 0 || c_stage >= static_cast<int>(state.stage_scopes[c_idx].size())) {
            all_paths_known = false;
            break;
        }
        site_paths.push_back(state.stage_scopes[c_idx][c_stage]);
        int rh = state.root_host_of[c_idx] >= 0 ? state.root_host_of[c_idx] : c_idx;
        if (out_root_host < 0) {
            out_root_host = rh;
        } else if (out_root_host != rh) {
            out_root_host = -2;
        }
    }
    out_lcp = all_paths_known ? longest_common_scope_prefix(site_paths) : std::vector<ScopeEntry>{};
}

// Unions the exact boxes of `node` required by each consumer read site's per-task outer box
// (`prop_outer_box`) and base strip box (`prop_base_box`).
void propagate_consumer_boxes(const PlacementState &state,
                              const FuncGraphInfo &dag,
                              const FuncNode &node,
                              const std::vector<std::pair<int, int>> &read_sites,
                              std::vector<int64_t> &prop_outer_box,
                              std::vector<int64_t> &prop_base_box) {
    prop_outer_box.assign(node.root_bounds.size(), 1);
    prop_base_box.assign(node.root_bounds.size(), 1);
    for (const auto &[c_idx, _] : read_sites) {
        const FuncNode &cnode = dag.nodes[c_idx];
        std::vector<int64_t> p_outer = compute_exact_producer_box_extents(
            dag, node, cnode, state.outer_box_of[c_idx]);
        std::vector<int64_t> p_base = compute_exact_producer_box_extents(
            dag, node, cnode, state.base_strip_box_of[c_idx]);
        for (size_t d = 0; d < node.root_bounds.size() && d < p_outer.size(); ++d) {
            prop_outer_box[d] = (std::max)(prop_outer_box[d], p_outer[d]);
            prop_base_box[d] = (std::max)(prop_base_box[d], p_base[d]);
        }
    }
}

// Chooses the placement and storage of subgraph function `idx` once all of its consumers in the
// subgraph are placed: locked placements, externs, and required roots first, then inlining,
// disjoint-cone splitting, and finally the GPU / CPU dominance lattice under the consumers' LCA.
void place_subgraph_func(PlacementState &state, ScheduleTree &tree, const PlacementContext &ctx, int idx) {
    const bool is_gpu = ctx.caps.is_gpu;
    const FuncNode &node = ctx.dag.nodes[idx];
    FuncScheduleSpec &spec = tree.funcs[idx];

    if (spec.has_lock(ScheduleLock::Placement)) {
        apply_locked_node_placement(state, tree, ctx, idx);
        return;
    }

    spec = FuncScheduleSpec{};
    spec.func_index = idx;
    spec.func_name = node.name;

    if (is_extern_func(node)) {
        spec.placement = PlacementKind::ComputeRoot;
        init_root_tile_box(state, ctx, tree, idx);
        return;
    }

    const bool must_be_root = node.is_output || node.is_structural_cut ||
                              state.root_cut_set.count(idx) > 0;
    if (must_be_root) {
        place_at_root(state, tree, ctx, idx);
        try_attach_self_wrap_scatter(state, ctx, node, spec);
        return;
    }

    const int64_t alu_ops = total_node_alu_ops(node);
    const bool gather_out = any_outgoing_edge_has_gather(ctx.dag, node);
    std::vector<std::pair<int, int>> read_sites = collect_effective_read_sites(ctx.dag, tree, idx);

    int64_t added_ast_ops = 0;
    if (should_inline_producer(state, ctx, node, read_sites, alu_ops, gather_out, &added_ast_ops)) {
        spec.placement = PlacementKind::ComputeInline;
        for (const auto &[c_idx, _] : read_sites) {
            if (c_idx >= 0 && static_cast<size_t>(c_idx) < state.realized_ast_ops.size()) {
                state.realized_ast_ops[c_idx] += added_ast_ops;
            }
        }
        return;
    }

    bool has_external_consumer = false;
    for (const std::string &cname : node.consumers) {
        const FuncNode *cnode = ctx.dag.find_node(cname);
        if (cnode && !state.sg_set.count(cnode->topo_index)) {
            has_external_consumer = true;
            break;
        }
    }

    if (has_external_consumer &&
        try_split_disjoint_consumer_cones(state, tree, ctx, node, idx, alu_ops, gather_out, read_sites)) {
        has_external_consumer = false;
    }

    if (has_external_consumer || state.lattice_level == DominanceLatticeLevel::AllRoot || read_sites.empty()) {
        place_at_root(state, tree, ctx, idx);
        return;
    }

    std::vector<ScopeEntry> lcp;
    int common_root_host = -1;
    compute_consumer_lca(state, ctx.dag, read_sites, lcp, common_root_host);
    if ((lcp.empty() || common_root_host < 0) &&
        try_split_disjoint_consumer_cones(state, tree, ctx, node, idx, alu_ops, gather_out, read_sites)) {
        compute_consumer_lca(state, ctx.dag, read_sites, lcp, common_root_host);
    }
    if (lcp.empty() || common_root_host < 0) {
        place_at_root(state, tree, ctx, idx);
        return;
    }

    std::vector<int64_t> prop_outer_box;
    std::vector<int64_t> prop_base_box;
    propagate_consumer_boxes(state, ctx.dag, node, read_sites, prop_outer_box, prop_base_box);
    const uint64_t outer_box_bytes = compute_box_bytes(node, prop_outer_box);
    const uint64_t base_box_bytes = (std::max)(uint64_t{1}, compute_box_bytes(node, prop_base_box));

    // Module 2 (`Fusion` Roofline Trapezoid Checkpointing):
    // Compare extra halo ALU nanoseconds against saved DRAM round-trip + kernel/barrier launch
    // overhead rather than cutting on a fixed scalar apron ratio.
    uint64_t est_host_tasks = 1ULL;
    should_hoist_invariant_producer_to_root(
        state, ctx.dag, node, common_root_host, outer_box_bytes,
        &prop_outer_box, is_gpu, &est_host_tasks);
    const bool apron_saturated = should_checkpoint_trapezoid_by_roofline(
        node, outer_box_bytes, base_box_bytes, est_host_tasks, ctx.target, ctx.hw, ctx.gtune);

    const LatticeSite site{idx, common_root_host, read_sites, lcp, prop_outer_box, prop_base_box, outer_box_bytes};
    if (apron_saturated || gather_out) {
        place_at_root(state, tree, ctx, idx);
    } else if (is_gpu) {
        place_producer_on_gpu_lattice(state, tree, ctx, site);
    } else {
        place_producer_on_cpu_lattice(state, tree, ctx, site, alu_ops);
    }

    configure_internal_storage_layout(state, ctx, idx, spec, node, gather_out);
}

}  // namespace

void apply_placement_and_storage(ScheduleTree &tree,
                                 const FuncGraphInfo &dag,
                                 const TraceReport *trace,
                                 const Subgraph &sg,
                                 const Target &target,
                                 const HardwareProfile &hw,
                                 const CPUCandidateConfig &cpu_cfg,
                                 const GPUCandidateConfig &gpu_cfg,
                                 const GrammarConfig &gtune) {
    const PlacementContext ctx{dag, trace, target, hw, HardwareCapabilities::from_target(target),
                               cpu_cfg, gpu_cfg, gtune};
    const bool is_gpu = ctx.caps.is_gpu;
    PlacementState state = init_placement_state(ctx, sg);
    initialize_external_subgraph_scopes(state, ctx, tree);

    // Walk subgraph functions in reverse topological order (sinks to sources).
    for (int pos = static_cast<int>(sg.func_indices.size()) - 1; pos >= 0; --pos) {
        place_subgraph_func(state, tree, ctx, sg.func_indices[pos]);
    }

    if (is_gpu && gpu_cfg.stage_rvar_in_shared) {
        stage_external_producer_bricks(state, tree, ctx, sg);
        pair_cowrap_siblings(tree, dag);
    } else {
        mark_async_ring_producers(state, tree, ctx, sg);
        attach_cpu_prefetches(state, tree, ctx, sg);
        attach_scatter_scanline_cones(state, tree, ctx, sg);
    }

    propagate_never_partition_all(tree, dag, sg);
}

namespace {

// Copies the `FuncScheduleSpec` for `(f_idx, func_name)` from `src_tree` into `dst_spec`,
// checking direct index `f_idx` first when `prefer_direct_index` is true before `find_func`.
// Inputs: `src_tree`, `f_idx`, `func_name`, `prefer_direct_index`.
// Side effects: overwrites `dst_spec` and sets `dst_spec.func_index = f_idx` on match.
bool try_assign_func_from_tree(const ScheduleTree &src_tree,
                               int f_idx,
                               const std::string &func_name,
                               bool prefer_direct_index,
                               FuncScheduleSpec &dst_spec) {
    if (prefer_direct_index &&
        f_idx >= 0 && f_idx < static_cast<int>(src_tree.funcs.size()) &&
        src_tree.funcs[f_idx].func_name == func_name) {
        dst_spec = src_tree.funcs[f_idx];
        dst_spec.func_index = f_idx;
        return true;
    }
    if (const FuncScheduleSpec *found = src_tree.find_func(func_name)) {
        dst_spec = *found;
        dst_spec.func_index = f_idx;
        return true;
    }
    return false;
}

// Verifies that `spec`'s `compute_at` (and optional `store_at`) target Func is non-extern,
// non-inlined, and still exposes the referenced loop variables in `grafted`.
// Inputs: `dag`, `grafted`, `spec`. Outputs: true if target loops exist. Side effects: none.
bool has_valid_grafted_compute_at_target(const FuncGraphInfo &dag,
                                         const ScheduleTree &grafted,
                                         const FuncScheduleSpec &spec) {
    const FuncNode *target_node = dag.find_node(spec.compute_at_func);
    if (target_node == nullptr || is_extern_func(*target_node)) {
        return false;
    }
    const FuncScheduleSpec &tspec = grafted.funcs[target_node->topo_index];
    if (tspec.placement == PlacementKind::ComputeInline) {
        return false;
    }

    bool found_comp = false;
    bool found_store = (spec.placement != PlacementKind::StoreAtComputeAt);
    const int n_st = num_func_stages(*target_node);
    for (int s = 0; s < n_st; ++s) {
        SimulatedStage sim = simulate_func_stage(*target_node, nullptr, tspec, s);
        for (const SimulatedLoop &sl : sim.inner_to_outer) {
            if (sl.var == spec.compute_at_var) {
                found_comp = true;
            }
            if (spec.placement == PlacementKind::StoreAtComputeAt &&
                spec.store_at_func == spec.compute_at_func &&
                sl.var == spec.store_at_var) {
                found_store = true;
            }
        }
    }
    return found_comp && found_store;
}

}  // namespace

ScheduleTree graft_subgraph_schedules(const FuncGraphInfo &dag,
                                      const std::vector<ScheduleTree> &per_subgraph_trees) {
    const int n_funcs = static_cast<int>(dag.nodes.size());
    ScheduleTree grafted;
    grafted.funcs.resize(n_funcs);
    if (n_funcs == 0) {
        return grafted;
    }

    std::vector<uint8_t> assigned(n_funcs, 0);
    const size_t num_sg = (std::min)(dag.subgraphs.size(), per_subgraph_trees.size());

    for (size_t s = 0; s < num_sg; ++s) {
        const Subgraph &sg = dag.subgraphs[s];
        const ScheduleTree &src_tree = per_subgraph_trees[s];
        for (int f_idx : sg.func_indices) {
            if (f_idx < 0 || f_idx >= n_funcs) {
                continue;
            }
            if (try_assign_func_from_tree(
                    src_tree, f_idx, dag.nodes[f_idx].name, /*prefer_direct_index=*/true, grafted.funcs[f_idx])) {
                assigned[f_idx] = 1;
            }
        }
    }

    // Populate any Funcs not explicitly listed in `dag.subgraphs[s].func_indices`.
    for (int i = 0; i < n_funcs; ++i) {
        if (assigned[i]) {
            continue;
        }
        const FuncNode &node = dag.nodes[i];
        const int sg_id = node.subgraph_id;
        if (sg_id >= 0 && sg_id < static_cast<int>(per_subgraph_trees.size()) &&
            try_assign_func_from_tree(
                per_subgraph_trees[sg_id], i, node.name, /*prefer_direct_index=*/true, grafted.funcs[i])) {
            assigned[i] = 1;
            continue;
        }
        if (!per_subgraph_trees.empty() &&
            try_assign_func_from_tree(
                per_subgraph_trees[0], i, node.name, /*prefer_direct_index=*/false, grafted.funcs[i])) {
            assigned[i] = 1;
            continue;
        }
        grafted.funcs[i].func_index = i;
        grafted.funcs[i].func_name = node.name;
        grafted.funcs[i].placement = PlacementKind::ComputeRoot;
        grafted.funcs[i].tile_x = 1;
        grafted.funcs[i].tile_y = 1;
        grafted.funcs[i].unroll_factor = 1;
    }

    // Preserve cross-subgraph `.in(consumer)` staging specs attached by downstream consumer subgraphs.
    for (size_t s = 0; s < num_sg; ++s) {
        const Subgraph &sg = dag.subgraphs[s];
        const ScheduleTree &src_tree = per_subgraph_trees[s];
        std::unordered_set<std::string> sg_names;
        for (int f_idx : sg.func_indices) {
            if (f_idx >= 0 && f_idx < n_funcs) {
                sg_names.insert(dag.nodes[f_idx].name);
            }
        }
        for (int ext_idx : sg.external_producer_indices) {
            if (ext_idx < 0 || ext_idx >= n_funcs) {
                continue;
            }
            const FuncScheduleSpec *ext_src = src_tree.find_func(dag.nodes[ext_idx].name);
            if (!ext_src) {
                continue;
            }
            for (const StagingSpec &vn : ext_src->stagings) {
                if (vn.kind == StagingKind::WrapEdge || vn.kind == StagingKind::SplitCone) {
                    const std::string eff_anc = vn.effective_anchor_func();
                    if (!eff_anc.empty() && sg_names.count(eff_anc) > 0) {
                        auto &dst_vns = grafted.funcs[ext_idx].stagings;
                        auto dup_it = std::find_if(
                            dst_vns.begin(), dst_vns.end(), [&](const StagingSpec &cur) {
                                return cur.kind == vn.kind &&
                                       cur.effective_anchor_func() == eff_anc &&
                                       cur.consumer_funcs == vn.consumer_funcs;
                            });
                        if (dup_it != dst_vns.end()) {
                            *dup_it = vn;
                        } else {
                            dst_vns.push_back(vn);
                        }
                    }
                }
            }
        }
    }

    // Demote cross-subgraph `compute_at` / `store_at` placements whose consumer loop disappeared.
    for (int i = 0; i < n_funcs; ++i) {
        FuncScheduleSpec &spec = grafted.funcs[i];
        spec.func_index = i;
        spec.func_name = dag.nodes[i].name;
        if (!spec.stagings.empty()) {
            std::vector<StagingSpec> kept_vn;
            for (const StagingSpec &vn : spec.stagings) {
                if (vn.kind == StagingKind::WrapEdge || vn.kind == StagingKind::SplitCone) {
                    FuncScheduleSpec probe = spec;
                    probe.placement = PlacementKind::ComputeAt;
                    probe.compute_at_func = vn.effective_anchor_func();
                    probe.compute_at_var = vn.compute_at_var;
                    if (!vn.store_at_var.empty()) {
                        probe.placement = PlacementKind::StoreAtComputeAt;
                        probe.store_at_func = vn.effective_anchor_func();
                        probe.store_at_var = vn.store_at_var;
                    }
                    if (!has_valid_grafted_compute_at_target(dag, grafted, probe)) {
                        continue;
                    }
                }
                kept_vn.push_back(vn);
            }
            spec.stagings = std::move(kept_vn);
        }
        if (spec.placement != PlacementKind::ComputeAt &&
            spec.placement != PlacementKind::StoreAtComputeAt) {
            continue;
        }
        if (has_valid_grafted_compute_at_target(dag, grafted, spec)) {
            continue;
        }

        spec.placement = PlacementKind::ComputeRoot;
        spec.compute_at_func.clear();
        spec.compute_at_var.clear();
        spec.store_at_func.clear();
        spec.store_at_var.clear();
        spec.hoist_storage = false;
        spec.fold_storage = std::nullopt;
        if (spec.memory_type == MemoryType::GPUShared || spec.memory_type == MemoryType::Stack) {
            spec.memory_type = MemoryType::Auto;
        }
    }

    return grafted;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
