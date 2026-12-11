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
// Inlining evaluations above this multiple of the producer's points count as broadcasting.
constexpr double kBroadcastEvalSlack = 1.1;
// GPU gather tables / grids at least this large are inlined instead of materialized.
constexpr uint64_t kLargeGpuTableBytes = uint64_t{64} << 20;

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

bool has_slide_hazard(const FuncNode &node) {
    return std::any_of(node.stages.begin(), node.stages.end(), [](const StageAnalysis &sa) {
        return sa.has_scatter_store || sa.has_sequential_self_dep;
    });
}

// Number of parallel tasks / blocks root host `rnode` launches along pure dim `d` when each task
// covers `base_box[d]` points.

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
                                             const std::vector<int64_t> *prop_outer_box,
                                             bool is_gpu,
                                             uint64_t *n_host_tasks_out) {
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
