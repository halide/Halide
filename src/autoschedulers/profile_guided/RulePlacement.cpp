#include "RulePlacement.h"

#include "RuleReduction.h"
#include "RuleTiling.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

namespace {

struct CacheBudgets {
    uint64_t l1_budget = 0;
    uint64_t l2_budget = 0;
    uint64_t gpu_shared_budget = 0;
};

struct PlacementState {
    std::unordered_set<int> sg_set;
    std::unordered_set<int> root_cut_set;
    CacheBudgets budgets;
    DominanceLatticeLevel lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
    bool allow_inline = true;

    std::vector<int> root_host_of;
    std::vector<std::vector<int64_t>> outer_box_of;
    std::vector<std::vector<int64_t>> base_strip_box_of;
    std::vector<uint64_t> active_l2_per_root;
    std::vector<uint64_t> active_shared_per_root;
    std::vector<std::vector<std::vector<ScopeEntry>>> stage_scopes;
    std::vector<int64_t> realized_ast_ops;
};

// Computes per-thread/workgroup L1D, L2, and GPU shared-memory byte budgets from
// `hw` and `gtune`. Pure function with no side effects.
CacheBudgets compute_cache_budgets(const HardwareProfile &hw,
                                   const GrammarTuningConfig &gtune) {
    CacheBudgets budgets;
    const uint64_t l1_bytes = hw.cache_hierarchy.l1d_bytes_per_core > 0 ?
                                  hw.cache_hierarchy.l1d_bytes_per_core :
                                  32768ULL;
    budgets.l1_budget = (l1_bytes * 3ULL) / 4ULL;

    const int smt = (std::max)(1, hw.core_topology.smt_threads_per_core);
    const int cluster_cores = hw.cache_hierarchy.l2_shared_across_cluster ?
                                  (std::max)(1, hw.cache_hierarchy.cores_per_l2_cluster) :
                                  1;
    const uint64_t l2_bytes = hw.cache_hierarchy.l2_bytes_per_core > 0 ?
                                  hw.cache_hierarchy.l2_bytes_per_core :
                                  1048576ULL;
    const double eff_sharers = static_cast<double>(cluster_cores) * (smt > 1 ? 1.25 : 1.0);
    budgets.l2_budget = static_cast<uint64_t>(0.85 * static_cast<double>(l2_bytes) / eff_sharers);

    budgets.gpu_shared_budget =
        hw.gpu.threadgroup_memory_bytes > 0 ?
            static_cast<uint64_t>(gtune.gpu_shared_utilization_cap *
                                  static_cast<double>(hw.gpu.threadgroup_memory_bytes)) :
            24576ULL;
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
    const int n_st = num_func_stages(node);
    state.stage_scopes[idx].assign((std::max)(1, n_st), enclosing_prefix);
    for (int s = 0; s < n_st; ++s) {
        StageScheduleSpec empty_s;
        empty_s.stage_index = s;
        const StageScheduleSpec *s_ptr = &empty_s;
        for (const StageScheduleSpec &cand_s : spec.stages) {
            if (cand_s.stage_index == s) {
                s_ptr = &cand_s;
                break;
            }
        }
        SimulatedStage sim = simulate_stage_loops(node, trace, *s_ptr);
        std::vector<ScopeEntry> path = enclosing_prefix;
        if (sim.valid) {
            for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
                path.push_back({node.name, sim.inner_to_outer[k].var, sim.inner_to_outer[k].annotation});
            }
        }
        state.stage_scopes[idx][s] = std::move(path);
    }
}

// Initializes per-task tile and base-strip box extents for a `ComputeRoot` function `idx`.
// Mutates `state.root_host_of[idx]`, `state.outer_box_of[idx]`, and `state.base_strip_box_of[idx]`.
void init_root_tile_box(PlacementState &state,
                        const DAGInfo &dag,
                        const ScheduleTree &tree,
                        const Target &target,
                        const CPUCandidateConfig &cpu_cfg,
                        int idx) {
    const FuncNode &node = dag.nodes[idx];
    const FuncScheduleSpec &spec = tree.funcs[idx];
    std::vector<int64_t> box(node.root_bounds.size(), 1);
    for (size_t d = 0; d < node.root_bounds.size(); ++d) {
        box[d] = (std::max)(int64_t{1}, node.root_bounds[d].extent_est);
    }
    if (!box.empty() && spec.tile_x > 1 &&
        (target.has_gpu_feature() || cpu_cfg.tile_x > 0)) {
        box[0] = (std::min)(box[0], static_cast<int64_t>(spec.tile_x));
    }
    if (box.size() >= 2 && spec.tile_y >= 1 && spec.tile_y < box[1]) {
        box[1] = static_cast<int64_t>(spec.tile_y);
    }
    // Outer dimensions bound to Parallel/GPUBlock or sitting outside tile loops have extent 1 per task.
    if (!spec.stages.empty() && box.size() >= 3) {
        const auto &rv = spec.stages[0].reorder_vars;
        for (size_t d = 2; d < node.root_bounds.size(); ++d) {
            const std::string &vname = node.root_bounds[d].var;
            if (!rv.empty() && rv.back() == vname) {
                box[d] = 1;
            }
            for (const FuseDirective &fd : spec.stages[0].fuses) {
                if (fd.var1 == vname || fd.var2 == vname) {
                    box[d] = 1;
                }
            }
        }
    }
    state.root_host_of[idx] = idx;
    state.outer_box_of[idx] = box;
    state.base_strip_box_of[idx] = std::move(box);
}

// Applies Rules 2 and 3 to `tree.funcs[idx]` and records its simulated loop scope paths
// in `state.stage_scopes[idx]` relative to `enclosing_prefix`.
void populate_node_stage_schedules_and_scopes(PlacementState &state,
                                              ScheduleTree &tree,
                                              const DAGInfo &dag,
                                              const TraceReport *trace,
                                              const Target &target,
                                              const HardwareProfile &hw,
                                              const CPUCandidateConfig &cpu_cfg,
                                              const GPUCandidateConfig &gpu_cfg,
                                              const GrammarTuningConfig &gtune,
                                              int idx,
                                              const std::vector<ScopeEntry> &enclosing_prefix,
                                              const std::vector<int64_t> *compute_box_extents = nullptr) {
    const FuncNode &node = dag.nodes[idx];
    FuncScheduleSpec &spec = tree.funcs[idx];
    apply_rule2_canonical_tiling(spec, node, trace, target, hw, cpu_cfg, gpu_cfg, gtune, compute_box_extents);
    apply_rule3_rdom_decomposition(spec, node, trace, target, hw, cpu_cfg, gpu_cfg);
    record_simulated_stage_scopes(state, idx, node, spec, trace, enclosing_prefix);
}

// Populates `state.stage_scopes` and root tile boxes for DAG nodes outside `state.sg_set`
// using their existing schedules in `tree`.
void initialize_external_subgraph_scopes(PlacementState &state,
                                         const DAGInfo &dag,
                                         const ScheduleTree &tree,
                                         const TraceReport *trace,
                                         const Target &target,
                                         const CPUCandidateConfig &cpu_cfg) {
    for (int i = static_cast<int>(dag.nodes.size()) - 1; i >= 0; --i) {
        if (state.sg_set.count(i)) {
            continue;
        }
        const FuncNode &node = dag.nodes[i];
        const FuncScheduleSpec &spec = tree.funcs[i];
        const int n_st = num_func_stages(node);
        state.stage_scopes[i].assign((std::max)(1, n_st), {});
        if (spec.placement == PlacementKind::ComputeRoot) {
            record_simulated_stage_scopes(state, i, node, spec, trace, {});
            init_root_tile_box(state, dag, tree, target, cpu_cfg, i);
        }
    }
}

// Resolves scope prefixes, optional stage tiling, and box/working-set accounting for a node
// with `ScheduleLock::Placement` set. Mutates `tree.funcs[idx]` and `state`.
void apply_locked_node_placement(PlacementState &state,
                                 ScheduleTree &tree,
                                 const DAGInfo &dag,
                                 const TraceReport *trace,
                                 const Target &target,
                                 const HardwareProfile &hw,
                                 const CPUCandidateConfig &cpu_cfg,
                                 const GPUCandidateConfig &gpu_cfg,
                                 const GrammarTuningConfig &gtune,
                                 int idx) {
    const FuncNode &node = dag.nodes[idx];
    FuncScheduleSpec &spec = tree.funcs[idx];
    const bool stages_locked = spec.has_lock(ScheduleLock::Stages);
    spec.func_index = idx;
    spec.func_name = node.name;

    if (is_extern_func(node)) {
        spec.placement = PlacementKind::ComputeRoot;
        init_root_tile_box(state, dag, tree, target, cpu_cfg, idx);
        return;
    }

    if (spec.placement == PlacementKind::ComputeInline) {
        auto read_sites = collect_effective_read_sites(dag, tree, idx);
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
        const FuncNode *cnode = dag.find_node(spec.compute_at_func);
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
            state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, enc_prefix);
    } else {
        record_simulated_stage_scopes(state, idx, node, spec, trace, enc_prefix);
    }

    if (spec.placement == PlacementKind::ComputeRoot) {
        init_root_tile_box(state, dag, tree, target, cpu_cfg, idx);
        return;
    }

    state.root_host_of[idx] = host_root;
    const FuncNode *cnode = dag.find_node(spec.compute_at_func);
    if (!cnode || state.outer_box_of[cnode->topo_index].empty()) {
        init_root_tile_box(state, dag, tree, target, cpu_cfg, idx);
        return;
    }

    state.outer_box_of[idx] = compute_exact_producer_box_extents(
        dag, node, *cnode, state.outer_box_of[cnode->topo_index]);
    state.base_strip_box_of[idx] = compute_exact_producer_box_extents(
        dag, node, *cnode, state.base_strip_box_of[cnode->topo_index]);
    const uint64_t b_bytes = compute_box_bytes(node, state.outer_box_of[idx]);
    if (target.has_gpu_feature() && spec.memory_type == MemoryType::GPUShared) {
        state.active_shared_per_root[host_root] += b_bytes;
    } else {
        state.active_l2_per_root[host_root] += b_bytes;
    }
}

// Decides whether pure producer `node` should be inlined (`ComputeInline`) while respecting
// the compiler AST tractability bound `gtune.max_inlined_ast_ops` (accounting for Halide CSE
// deduplicating repeated calls within the same consumer stage). Writes substituted AST ops per
// consumer into `*added_ast_ops_out`.
bool should_inline_producer(const PlacementState &state,
                            const DAGInfo &dag,
                            const FuncNode &node,
                            const std::vector<std::pair<int, int>> &read_sites,
                            int64_t alu_ops,
                            bool gather_out,
                            const GrammarTuningConfig &gtune,
                            int64_t *added_ast_ops_out) {
    if (!can_inline_func(node)) {
        return false;
    }

    const size_t eff_fanout = (std::max)(size_t{1}, read_sites.size());
    int64_t max_host_ast_ops = 0;
    for (const auto &[c_idx, _] : read_sites) {
        if (c_idx >= 0 && static_cast<size_t>(c_idx) < dag.nodes.size()) {
            max_host_ast_ops = (std::max)(max_host_ast_ops, state.realized_ast_ops[c_idx]);
        }
    }

    const int64_t max_span_x = max_outgoing_stencil_span(dag, node, 0);
    const int64_t max_span_y = max_outgoing_stencil_span(dag, node, 1);
    const bool pointwise_out = all_outgoing_edges_pointwise(dag, node);
    const int64_t distinct_taps = std::clamp<int64_t>(
        pointwise_out ? int64_t{1} :
                        (std::min)(int64_t{4}, (max_span_x > 1 ? int64_t{2} : int64_t{1}) *
                                                   (max_span_y > 1 ? int64_t{2} : int64_t{1})),
        1, 4);
    const int64_t added_ast_ops = alu_ops * distinct_taps;
    *added_ast_ops_out = added_ast_ops;

    if (node.is_wrapper && node.producers.empty()) {
        return true;
    }

    bool has_incoming_gather = false;
    for (const EdgeFootprint &ef : node.incoming_edges) {
        if (ef.has_data_dependent_gather) {
            has_incoming_gather = true;
            break;
        }
    }
    const bool duplicates_gather = has_incoming_gather && (eff_fanout > 1 || !pointwise_out);
    if (gather_out || duplicates_gather) {
        return false;
    }

    if (is_pure_input_boundary_wrapper(dag, node, alu_ops, (std::max)(16, gtune.max_inlined_ast_ops / 4))) {
        return true;
    }

    bool has_scale_change_out = false;
    for (const std::string &cname : node.consumers) {
        if (const FuncNode *cn = dag.find_node(cname)) {
            for (const EdgeFootprint &ef : cn->incoming_edges) {
                if (ef.producer_name == node.name && (ef.is_downsample || ef.is_upsample)) {
                    has_scale_change_out = true;
                    break;
                }
            }
        }
    }
    if (has_scale_change_out && eff_fanout >= 2) {
        return false;
    }

    // Single-consumer pointwise substitution has zero work amplification.
    if (eff_fanout == 1 && pointwise_out &&
        max_host_ast_ops + added_ast_ops <= gtune.max_inlined_ast_ops * 2) {
        return true;
    }

    if (max_host_ast_ops + added_ast_ops > gtune.max_inlined_ast_ops) {
        return false;
    }
    if (node.is_wrapper && distinct_taps <= 2 && eff_fanout <= 2) {
        return true;
    }
    return state.allow_inline &&
           ((alu_ops <= 8 && eff_fanout <= 2) ||
            (alu_ops * static_cast<int64_t>(eff_fanout) * distinct_taps <= gtune.max_inlined_ast_ops / 3));
}

// Places producer `idx` along the GPU dominance lattice (`GPUThread` local -> `GPUShared` at
// `GPUBlock` -> `ComputeRoot`) and populates its stage schedules, scopes, and shared-memory accounting.
void place_producer_on_gpu_lattice(PlacementState &state,
                                   ScheduleTree &tree,
                                   const DAGInfo &dag,
                                   const TraceReport *trace,
                                   const Target &target,
                                   const HardwareProfile &hw,
                                   const CPUCandidateConfig &cpu_cfg,
                                   const GPUCandidateConfig &gpu_cfg,
                                   const GrammarTuningConfig &gtune,
                                   int idx,
                                   int common_root_host,
                                   const std::vector<ScopeEntry> &lcp,
                                   const std::vector<int64_t> &prop_outer_box,
                                   const std::vector<int64_t> &prop_base_box,
                                   uint64_t outer_box_bytes) {
    const FuncNode &node = dag.nodes[idx];
    FuncScheduleSpec &spec = tree.funcs[idx];

    int innermost_block_pos = -1;
    int innermost_thread_pos = -1;
    for (int k = 0; k < static_cast<int>(lcp.size()); ++k) {
        if (lcp[k].annotation == LoopAnnotation::GPUBlock) {
            innermost_block_pos = k;
        } else if (lcp[k].annotation == LoopAnnotation::GPUThread) {
            innermost_thread_pos = k;
        }
    }

    bool gpu_shared_stages_ok = true;
    for (int s = 0; s < num_func_stages(node); ++s) {
        StageDimsInfo sd = extract_stage_dims(node, trace, s);
        const StageAnalysis *sa = find_stage_analysis(node, s);
        if (sd.pure_dims.empty() || (sa && sa->has_sequential_self_dep)) {
            gpu_shared_stages_ok = false;
            break;
        }
    }

    const bool pointwise_out = all_outgoing_edges_pointwise(dag, node);
    if (state.lattice_level == DominanceLatticeLevel::InnerSubtileComputeAt &&
        innermost_thread_pos >= 0 &&
        pointwise_out &&
        gpu_shared_stages_ok &&
        node.bytes_per_point * gpu_cfg.coarsen_x * gpu_cfg.coarsen_y <= 64) {
        spec.placement = PlacementKind::ComputeAt;
        spec.compute_at_func = lcp[innermost_thread_pos].func_name;
        spec.compute_at_var = lcp[innermost_thread_pos].var_name;
        spec.memory_type = MemoryType::Auto;
        state.root_host_of[idx] = common_root_host;
        state.outer_box_of[idx] = prop_outer_box;
        state.base_strip_box_of[idx] = prop_base_box;
        std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + innermost_thread_pos + 1);
        populate_node_stage_schedules_and_scopes(
            state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, prefix);
        return;
    }

    if (innermost_block_pos >= 0 &&
        gpu_shared_stages_ok &&
        state.active_shared_per_root[common_root_host] + outer_box_bytes <= state.budgets.gpu_shared_budget) {
        spec.placement = PlacementKind::ComputeAt;
        spec.compute_at_func = lcp[innermost_block_pos].func_name;
        spec.compute_at_var = lcp[innermost_block_pos].var_name;
        spec.memory_type = MemoryType::GPUShared;
        state.active_shared_per_root[common_root_host] += outer_box_bytes;
        state.root_host_of[idx] = common_root_host;
        state.outer_box_of[idx] = prop_outer_box;
        state.base_strip_box_of[idx] = prop_base_box;
        std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + innermost_block_pos + 1);
        populate_node_stage_schedules_and_scopes(
            state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, prefix);
        return;
    }

    spec.placement = PlacementKind::ComputeRoot;
    populate_node_stage_schedules_and_scopes(
        state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, {});
    init_root_tile_box(state, dag, tree, target, cpu_cfg, idx);
}

// Places producer `idx` along the CPU dominance lattice (`InnerSubtileComputeAt` -> `SlidingRing` ->
// `OuterTileComputeAt` -> `ComputeRoot`) under exact L1/L2 capacity and recomputation bounds.
// Mutates `tree.funcs[idx]`, stage scopes, boxes, and `state.active_l2_per_root`.
void place_producer_on_cpu_lattice(PlacementState &state,
                                   ScheduleTree &tree,
                                   const DAGInfo &dag,
                                   const TraceReport *trace,
                                   const Target &target,
                                   const HardwareProfile &hw,
                                   const CPUCandidateConfig &cpu_cfg,
                                   const GPUCandidateConfig &gpu_cfg,
                                   const GrammarTuningConfig &gtune,
                                   int idx,
                                   int common_root_host,
                                   int64_t alu_ops,
                                   const std::vector<std::pair<int, int>> &read_sites,
                                   const std::vector<ScopeEntry> &lcp,
                                   const std::vector<int64_t> &prop_outer_box,
                                   const std::vector<int64_t> &prop_base_box,
                                   uint64_t outer_box_bytes) {
    const FuncNode &node = dag.nodes[idx];
    FuncScheduleSpec &spec = tree.funcs[idx];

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
        lcp[par_pos + 1].annotation == LoopAnnotation::Serial &&
        lcp[par_pos + 1].var_name.find("pg_xo") != 0) {
        yi_pos = par_pos + 1;
    }
    for (int k = par_pos + 1; k < static_cast<int>(lcp.size()); ++k) {
        if (lcp[k].func_name != anchor_func || is_parallel_like_annotation(lcp[k].annotation)) {
            break;
        }
        if (lcp[k].annotation == LoopAnnotation::Serial &&
            (lcp[k].var_name.find("pg_xo") == 0 || (yi_pos >= 0 && k > yi_pos))) {
            xo_pos = k;
        }
    }

    // Halide's `SlidingWindow` pass only slides single-stage pure definitions along the slid axis;
    // multi-stage `Func`s re-execute all update stages on every `compute_at` entry, so their legal
    // nested placement is `ComputeAt(par_pos)` rather than `SlidingRing`.
    const bool can_slide_func = (num_func_stages(node) <= 1);

    const FuncNode &root_host_node = dag.nodes[common_root_host];
    uint64_t n_host_tasks = 1ULL;
    for (size_t d = 0; d < root_host_node.root_bounds.size() && d < state.base_strip_box_of[common_root_host].size(); ++d) {
        int64_t full_d = (std::max)(int64_t{1}, root_host_node.root_bounds[d].extent_est);
        int64_t tile_d = (std::max)(int64_t{1}, state.base_strip_box_of[common_root_host][d]);
        n_host_tasks *= static_cast<uint64_t>((full_d + tile_d - 1) / tile_d);
    }
    const uint64_t root_bytes_u64 = static_cast<uint64_t>((std::max)(int64_t{1}, node.estimated_root_bytes));
    const uint64_t total_tiled_bytes =
        (n_host_tasks > (std::numeric_limits<uint64_t>::max)() / (std::max)(uint64_t{1}, outer_box_bytes)) ?
            (std::numeric_limits<uint64_t>::max)() :
            (n_host_tasks * outer_box_bytes);
    // Multi-stage or compute-heavy coarse-grid producers suffer redundant cross-tile evaluation when
    // fused into fine upsampled tiles; materialize at `ComputeRoot` once amplification exceeds threshold.
    const bool coarse_recompute_excess =
        (node.estimated_root_points >= 1024 &&
         ((num_func_stages(node) > 1 && total_tiled_bytes * 2ULL > root_bytes_u64 * 3ULL) ||
          (alu_ops >= 16 && total_tiled_bytes > root_bytes_u64 * 2ULL) ||
          total_tiled_bytes > root_bytes_u64 * 4ULL));

    const FuncTraceSummary *ts = find_trace_summary(trace, node.name);
    const bool non_monotonic = ts && ts->has_non_monotonic_access;
    const int64_t max_span_y = max_outgoing_stencil_span(dag, node, 1);
    std::vector<int64_t> ring_box = prop_outer_box;
    if (!non_monotonic && can_slide_func && ring_box.size() >= 2) {
        int64_t fold_rows = next_power_of_two_int((std::max)(int64_t{2}, max_span_y + 1));
        ring_box[1] = (std::min)(ring_box[1], fold_rows);
    }
    const uint64_t ring_bytes = compute_box_bytes(node, ring_box);

    uint64_t inner_xo_bytes = (std::numeric_limits<uint64_t>::max)();
    std::vector<int64_t> xo_prod_box(node.root_bounds.size(), 1);
    if (xo_pos > par_pos && can_slide_func) {
        const int natural_v = natural_vector_lanes(node, target, hw);
        std::vector<int64_t> xo_cons_box(dag.nodes[common_root_host].root_bounds.size(), 1);
        if (!xo_cons_box.empty()) {
            xo_cons_box[0] = (std::max)(8, natural_v * (std::max)(1, cpu_cfg.unroll_x));
        }
        for (const auto &[c_idx, _] : read_sites) {
            auto pb = compute_exact_producer_box_extents(dag, node, dag.nodes[c_idx], xo_cons_box);
            for (size_t d = 0; d < xo_prod_box.size() && d < pb.size(); ++d) {
                xo_prod_box[d] = (std::max)(xo_prod_box[d], pb[d]);
            }
        }
        inner_xo_bytes = compute_box_bytes(node, xo_prod_box);
    }

    const bool can_inner_xo = (!coarse_recompute_excess &&
                               state.lattice_level == DominanceLatticeLevel::InnerSubtileComputeAt &&
                               xo_pos > par_pos &&
                               can_slide_func &&
                               max_span_y == 1 &&
                               inner_xo_bytes <= state.budgets.l1_budget);

    const bool want_sliding = (!coarse_recompute_excess &&
                               can_slide_func &&
                               (state.lattice_level == DominanceLatticeLevel::SlidingRing ||
                                (state.lattice_level == DominanceLatticeLevel::InnerSubtileComputeAt && !can_inner_xo)));

    if (can_inner_xo) {
        if (inner_xo_bytes <= static_cast<uint64_t>(gtune.stack_alloc_max_bytes)) {
            spec.placement = PlacementKind::ComputeAt;
            spec.compute_at_func = anchor_func;
            spec.compute_at_var = lcp[xo_pos].var_name;
            spec.memory_type = MemoryType::Auto;
        } else {
            spec.placement = PlacementKind::StoreAtComputeAt;
            spec.store_at_func = anchor_func;
            spec.store_at_var = lcp[par_pos].var_name;
            spec.compute_at_func = anchor_func;
            spec.compute_at_var = lcp[xo_pos].var_name;
            spec.hoist_storage = true;
        }
        state.root_host_of[idx] = common_root_host;
        state.outer_box_of[idx] = prop_outer_box;
        state.base_strip_box_of[idx] = prop_base_box;
        std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + xo_pos + 1);
        populate_node_stage_schedules_and_scopes(
            state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, prefix, &xo_prod_box);
        return;
    }

    if (want_sliding && yi_pos > par_pos && !non_monotonic &&
        state.active_l2_per_root[common_root_host] + ring_bytes <= state.budgets.l2_budget) {
        spec.placement = PlacementKind::StoreAtComputeAt;
        spec.store_at_func = anchor_func;
        spec.store_at_var = lcp[par_pos].var_name;
        spec.compute_at_func = anchor_func;
        spec.compute_at_var = lcp[yi_pos].var_name;
        spec.hoist_storage = true;

        // Compute exact per-`yi` producer box so transposed 1-column slices keep `GuardWithIf`
        // while full-width scanlines use unpredicated `ShiftInwards`.
        std::vector<int64_t> yi_prod_box(node.root_bounds.size(), 1);
        for (const auto &[c_idx, _] : read_sites) {
            std::vector<int64_t> yi_cbox = state.outer_box_of[c_idx];
            if (yi_cbox.size() >= 2) {
                yi_cbox[1] = 1;
            }
            auto pb = compute_exact_producer_box_extents(dag, node, dag.nodes[c_idx], yi_cbox);
            for (size_t d = 0; d < yi_prod_box.size() && d < pb.size(); ++d) {
                yi_prod_box[d] = (std::max)(yi_prod_box[d], pb[d]);
            }
        }

        if (cpu_cfg.enable_explicit_fold &&
            !node.is_wrapper &&
            num_func_stages(node) == 1 &&
            read_sites.size() == 1) {
            std::vector<std::string> p_args = get_pure_storage_args(node);
            if (p_args.size() >= 2 && cpu_cfg.tile_y >= 4) {
                int64_t y_ext = node.root_bounds.size() > 1 ? node.root_bounds[1].extent_est : 0;
                int64_t y_safe = node.root_bounds.size() > 1 ?
                                     min_safe_extent_for_dim(node, trace, node.root_bounds[1]) :
                                     0;
                const bool direct_to_anchor = (dag.nodes[read_sites[0].first].name == anchor_func);
                if (direct_to_anchor && max_span_y >= 2 && max_span_y <= 32 &&
                    y_ext > cpu_cfg.tile_y * 2 && y_safe > cpu_cfg.tile_y) {
                    StorageFoldSpec fold;
                    fold.dim_var = p_args[1];
                    fold.factor = next_power_of_two_int(max_span_y + 2);
                    fold.fold_forward = true;
                    spec.fold_storage = fold;
                }
            }
        }

        state.active_l2_per_root[common_root_host] += ring_bytes;
        state.root_host_of[idx] = common_root_host;
        state.outer_box_of[idx] = prop_outer_box;
        state.base_strip_box_of[idx] = prop_base_box;
        std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + yi_pos + 1);
        populate_node_stage_schedules_and_scopes(
            state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, prefix, &yi_prod_box);
        return;
    }

    if (!coarse_recompute_excess &&
        state.active_l2_per_root[common_root_host] + outer_box_bytes <= state.budgets.l2_budget &&
        outer_box_bytes <= root_bytes_u64) {
        spec.placement = PlacementKind::ComputeAt;
        spec.compute_at_func = anchor_func;
        spec.compute_at_var = lcp[par_pos].var_name;
        spec.memory_type = MemoryType::Auto;
        if (outer_box_bytes > static_cast<uint64_t>(gtune.stack_alloc_max_bytes)) {
            spec.hoist_storage = true;
        }
        state.active_l2_per_root[common_root_host] += outer_box_bytes;
        state.root_host_of[idx] = common_root_host;
        state.outer_box_of[idx] = prop_outer_box;
        state.base_strip_box_of[idx] = prop_base_box;
        std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + par_pos + 1);
        populate_node_stage_schedules_and_scopes(
            state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, prefix, &prop_outer_box);
        return;
    }

    // L2 working-set capacity saturated: checkpoint at `ComputeRoot` to start a fresh upstream segment.
    spec.placement = PlacementKind::ComputeRoot;
    populate_node_stage_schedules_and_scopes(
        state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, {});
    init_root_tile_box(state, dag, tree, target, cpu_cfg, idx);
}

// Configures `storage_order` (for gather-read LUTs/grids) and SIMD row alignment on
// internal materialized buffers. Mutates `spec.storage_order`, `spec.align_dim_var`,
// and `spec.align_modulus`.
void configure_internal_storage_layout(FuncScheduleSpec &spec,
                                       const FuncNode &node,
                                       const Target &target,
                                       const HardwareProfile &hw,
                                       bool gather_out) {
    if (node.is_output || is_extern_func(node) || spec.placement == PlacementKind::ComputeInline) {
        return;
    }

    std::vector<std::string> p_args = get_pure_storage_args(node);
    if (p_args.size() < 2) {
        return;
    }

    // Reorder storage only for data-dependent trilinear/LUT gathers so neighboring taps share
    // cache lines; reordering planar stages vectorized along `x` would turn unit-stride SIMD
    // into strided gathers/scatters.
    if (gather_out && p_args.size() >= 3 && node.root_bounds.size() == p_args.size()) {
        std::vector<int> small_dims;
        std::vector<int> spatial_dims;
        for (int i = 0; i < static_cast<int>(p_args.size()); ++i) {
            if (node.root_bounds[i].extent_est <= 32) {
                small_dims.push_back(i);
            } else {
                spatial_dims.push_back(i);
            }
        }
        if (!small_dims.empty() && !spatial_dims.empty() && small_dims[0] != 0) {
            for (int idx_d : small_dims) {
                spec.storage_order.push_back(p_args[idx_d]);
            }
            for (int idx_d : spatial_dims) {
                spec.storage_order.push_back(p_args[idx_d]);
            }
        }
    }

    if (target.has_gpu_feature()) {
        return;
    }

    const int v_lanes = natural_vector_lanes(node, target, hw);
    const std::string &inner_storage = spec.storage_order.empty() ? p_args[0] : spec.storage_order[0];
    int64_t inner_ext = 64;
    for (const DimBound &rb : node.root_bounds) {
        if (rb.var == inner_storage) {
            inner_ext = rb.extent_est;
            break;
        }
    }
    if (v_lanes >= 2 && inner_ext >= v_lanes) {
        spec.align_dim_var = inner_storage;
        spec.align_modulus = v_lanes;
    }
}

}  // namespace

void apply_rule1_placement_and_storage(ScheduleTree &tree,
                                       const DAGInfo &dag,
                                       const TraceReport *trace,
                                       const Subgraph &sg,
                                       const Target &target,
                                       const HardwareProfile &hw,
                                       const CPUCandidateConfig &cpu_cfg,
                                       const GPUCandidateConfig &gpu_cfg,
                                       const GrammarTuningConfig &gtune) {
    const size_t num_nodes = dag.nodes.size();
    PlacementState state;
    state.sg_set.insert(sg.func_indices.begin(), sg.func_indices.end());
    state.root_cut_set.insert(sg.root_cut_func_indices.begin(), sg.root_cut_func_indices.end());
    state.budgets = compute_cache_budgets(hw, gtune);
    state.lattice_level = target.has_gpu_feature() ? gpu_cfg.lattice_level : cpu_cfg.lattice_level;
    state.allow_inline = target.has_gpu_feature() ? gpu_cfg.allow_inline : cpu_cfg.allow_inline;
    state.root_host_of.assign(num_nodes, -1);
    state.outer_box_of.resize(num_nodes);
    state.base_strip_box_of.resize(num_nodes);
    state.active_l2_per_root.assign(num_nodes, 0);
    state.active_shared_per_root.assign(num_nodes, 0);
    state.stage_scopes.resize(num_nodes);
    state.realized_ast_ops.resize(num_nodes, 0);
    for (size_t i = 0; i < num_nodes; ++i) {
        state.realized_ast_ops[i] = total_node_alu_ops(dag.nodes[i]);
    }

    initialize_external_subgraph_scopes(state, dag, tree, trace, target, cpu_cfg);

    // Walk subgraph functions in reverse topological order (sinks to sources).
    for (int pos = static_cast<int>(sg.func_indices.size()) - 1; pos >= 0; --pos) {
        const int idx = sg.func_indices[pos];
        const FuncNode &node = dag.nodes[idx];
        FuncScheduleSpec &spec = tree.funcs[idx];

        if (spec.has_lock(ScheduleLock::Placement)) {
            apply_locked_node_placement(
                state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx);
            continue;
        }

        spec = FuncScheduleSpec{};
        spec.func_index = idx;
        spec.func_name = node.name;

        if (is_extern_func(node)) {
            spec.placement = PlacementKind::ComputeRoot;
            init_root_tile_box(state, dag, tree, target, cpu_cfg, idx);
            continue;
        }

        const bool must_be_root = node.is_output || node.is_structural_cut ||
                                  state.root_cut_set.count(idx) > 0;
        if (must_be_root) {
            spec.placement = PlacementKind::ComputeRoot;
            populate_node_stage_schedules_and_scopes(
                state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, {});
            init_root_tile_box(state, dag, tree, target, cpu_cfg, idx);
            continue;
        }

        const int64_t alu_ops = total_node_alu_ops(node);
        const bool gather_out = any_outgoing_edge_has_gather(dag, node);
        std::vector<std::pair<int, int>> read_sites = collect_effective_read_sites(dag, tree, idx);

        int64_t added_ast_ops = 0;
        if (should_inline_producer(state, dag, node, read_sites, alu_ops, gather_out, gtune, &added_ast_ops)) {
            spec.placement = PlacementKind::ComputeInline;
            for (const auto &[c_idx, _] : read_sites) {
                if (c_idx >= 0 && static_cast<size_t>(c_idx) < state.realized_ast_ops.size()) {
                    state.realized_ast_ops[c_idx] += added_ast_ops;
                }
            }
            continue;
        }

        bool has_external_consumer = false;
        for (const std::string &cname : node.consumers) {
            const FuncNode *cnode = dag.find_node(cname);
            if (cnode && !state.sg_set.count(cnode->topo_index)) {
                has_external_consumer = true;
                break;
            }
        }

        if (has_external_consumer || state.lattice_level == DominanceLatticeLevel::AllRoot || read_sites.empty()) {
            spec.placement = PlacementKind::ComputeRoot;
            populate_node_stage_schedules_and_scopes(
                state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, {});
            init_root_tile_box(state, dag, tree, target, cpu_cfg, idx);
            continue;
        }

        // Compute Lowest Common Ancestor loop path across all effective consumer read sites.
        std::vector<std::vector<ScopeEntry>> site_paths;
        site_paths.reserve(read_sites.size());
        bool all_paths_known = true;
        int common_root_host = -1;
        for (const auto &[c_idx, c_stage] : read_sites) {
            if (c_idx < 0 || c_idx >= static_cast<int>(state.stage_scopes.size()) ||
                is_extern_func(dag.nodes[c_idx]) ||
                c_stage < 0 || c_stage >= static_cast<int>(state.stage_scopes[c_idx].size())) {
                all_paths_known = false;
                break;
            }
            site_paths.push_back(state.stage_scopes[c_idx][c_stage]);
            int rh = state.root_host_of[c_idx] >= 0 ? state.root_host_of[c_idx] : c_idx;
            if (common_root_host < 0) {
                common_root_host = rh;
            } else if (common_root_host != rh) {
                common_root_host = -2;
            }
        }

        std::vector<ScopeEntry> lcp = all_paths_known ? longest_common_scope_prefix(site_paths) : std::vector<ScopeEntry>{};
        if (lcp.empty() || common_root_host < 0) {
            spec.placement = PlacementKind::ComputeRoot;
            populate_node_stage_schedules_and_scopes(
                state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, {});
            init_root_tile_box(state, dag, tree, target, cpu_cfg, idx);
            continue;
        }

        std::vector<int64_t> prop_outer_box(node.root_bounds.size(), 1);
        std::vector<int64_t> prop_base_box(node.root_bounds.size(), 1);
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
        const uint64_t outer_box_bytes = compute_box_bytes(node, prop_outer_box);
        const uint64_t base_box_bytes = (std::max)(uint64_t{1}, compute_box_bytes(node, prop_base_box));

        // Checkpoint at `ComputeRoot` once cumulative stencil halos more than double tile evaluation volume,
        // preventing quadratic halo growth across deep stencil chains.
        const bool apron_saturated = (node.estimated_root_points >= 4096 &&
                                      outer_box_bytes > 2ULL * base_box_bytes);

        if (apron_saturated || gather_out) {
            spec.placement = PlacementKind::ComputeRoot;
            populate_node_stage_schedules_and_scopes(
                state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, {});
            init_root_tile_box(state, dag, tree, target, cpu_cfg, idx);
        } else if (target.has_gpu_feature()) {
            place_producer_on_gpu_lattice(
                state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune,
                idx, common_root_host, lcp, prop_outer_box, prop_base_box, outer_box_bytes);
        } else {
            place_producer_on_cpu_lattice(
                state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune,
                idx, common_root_host, alu_ops, read_sites, lcp,
                prop_outer_box, prop_base_box, outer_box_bytes);
        }

        configure_internal_storage_layout(spec, node, target, hw, gather_out);
    }
}

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
