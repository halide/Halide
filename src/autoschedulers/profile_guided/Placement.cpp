#include "Placement.h"

#include "Fusion.h"
#include "GuardSynthesizer.h"
#include "Reduction.h"
#include "TensorTiler.h"
#include "Tiling.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

struct CacheBudgets {
    uint64_t l1_budget = 0;
    uint64_t sliding_l1_segment_budget = 0;
    uint64_t l2_budget = 0;
    uint64_t stack_budget = 0;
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
    std::vector<std::vector<int64_t>> yi_box_of;
    std::vector<std::vector<int64_t>> rvar_box_of;
    std::vector<std::string> rvar_scope_key_of;
    std::vector<uint64_t> active_l2_per_root;
    std::vector<uint64_t> active_sliding_l1_per_root;
    std::vector<uint64_t> active_shared_per_root;
    // Per-kernel live `GPUShared` bytes indexed by topological step (`FuseGPUThreadLoops` packs
    // non-overlapping `GPUShared` liveness intervals into one shared arena).
    std::vector<std::vector<uint64_t>> live_shared_steps_per_root;
    std::vector<std::vector<std::vector<ScopeEntry>>> stage_scopes;
    std::vector<int64_t> realized_ast_ops;
    int async_count = 0;

    uint64_t peak_gpu_shared_in_span(int root_host, int birth_step, int death_step) const {
        if (root_host < 0 || static_cast<size_t>(root_host) >= live_shared_steps_per_root.size()) {
            return 0;
        }
        const auto &steps = live_shared_steps_per_root[static_cast<size_t>(root_host)];
        if (steps.empty()) {
            return active_shared_per_root[static_cast<size_t>(root_host)];
        }
        const int n = static_cast<int>(steps.size());
        const int lo = std::clamp((std::min)(birth_step, death_step), 0, n - 1);
        const int hi = std::clamp((std::max)(birth_step, death_step), 0, n - 1);
        uint64_t peak = 0;
        for (int s = lo; s <= hi; ++s) {
            peak = (std::max)(peak, steps[static_cast<size_t>(s)]);
        }
        return peak;
    }

    bool can_fit_gpu_shared(int root_host, int birth_step, int death_step, uint64_t add_bytes) const {
        const uint64_t aligned = (add_bytes + 15ULL) & ~uint64_t{15};
        return peak_gpu_shared_in_span(root_host, birth_step, death_step) + aligned <=
               budgets.gpu_shared_budget;
    }

    void reserve_gpu_shared(int root_host, int birth_step, int death_step, uint64_t add_bytes) {
        if (root_host < 0 || static_cast<size_t>(root_host) >= active_shared_per_root.size()) {
            return;
        }
        const uint64_t aligned = (add_bytes + 15ULL) & ~uint64_t{15};
        auto &steps = live_shared_steps_per_root[static_cast<size_t>(root_host)];
        if (steps.empty()) {
            steps.assign(active_shared_per_root.size(), 0);
        }
        const int n = static_cast<int>(steps.size());
        const int lo = std::clamp((std::min)(birth_step, death_step), 0, n - 1);
        const int hi = std::clamp((std::max)(birth_step, death_step), 0, n - 1);
        for (int s = lo; s <= hi; ++s) {
            steps[static_cast<size_t>(s)] += aligned;
            active_shared_per_root[static_cast<size_t>(root_host)] =
                (std::max)(active_shared_per_root[static_cast<size_t>(root_host)],
                           steps[static_cast<size_t>(s)]);
        }
    }
};

struct RVarFusionCandidate {
    bool valid = false;
    int lcp_pos = -1;
    uint64_t rvar_trips = 1;
    std::vector<int64_t> box_extents;
    uint64_t box_bytes = 0;
};

// Computes per-thread/workgroup L1D, sliding-segment L1D, L2, and GPU shared-memory byte budgets
// from `hw` and `gtune`. Pure function with no side effects.
CacheBudgets compute_cache_budgets(const HardwareProfile &hw,
                                   const GrammarTuningConfig &gtune) {
    CacheBudgets budgets;
    const uint64_t l1_bytes = hw.cache_hierarchy.l1d_bytes_per_core > 0 ?
                                  hw.cache_hierarchy.l1d_bytes_per_core :
                                  32768ULL;
    budgets.l1_budget = static_cast<uint64_t>(gtune.l1d_budget_fraction * static_cast<double>(l1_bytes));
    budgets.sliding_l1_segment_budget =
        static_cast<uint64_t>(gtune.sliding_l1_segment_mult * static_cast<double>(l1_bytes));

    const int smt = (std::max)(1, hw.core_topology.smt_threads_per_core);
    const int cluster_cores = hw.cache_hierarchy.l2_shared_across_cluster ?
                                  (std::max)(1, hw.cache_hierarchy.cores_per_l2_cluster) :
                                  1;
    const uint64_t l2_bytes = hw.cache_hierarchy.l2_bytes_per_core > 0 ?
                                  hw.cache_hierarchy.l2_bytes_per_core :
                                  1048576ULL;
    const double eff_sharers =
        static_cast<double>(cluster_cores) * (smt > 1 ? gtune.l2_smt_sharer_factor : 1.0);
    budgets.l2_budget =
        static_cast<uint64_t>(gtune.l2_budget_fraction * static_cast<double>(l2_bytes) / eff_sharers);

    budgets.gpu_shared_budget =
        hw.gpu.threadgroup_memory_bytes > 0 ?
            static_cast<uint64_t>(gtune.gpu_shared_utilization_cap *
                                  static_cast<double>(hw.gpu.threadgroup_memory_bytes)) :
            24576ULL;
    const uint64_t thread_stack = hw.core_topology.thread_stack_bytes > 0 ?
                                      hw.core_topology.thread_stack_bytes :
                                      1048576ULL;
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
                const SimulatedLoop &sl = sim.inner_to_outer[k];
                path.push_back({node.name, sl.var, sl.annotation,
                                sl.is_rvar, sl.origin_rvar, sl.step_extent, sl.total_extent_est});
            }
        }
        state.stage_scopes[idx][s] = std::move(path);
    }
}

// Initializes per-task tile, base-strip, and single-scanline (`yi`) box extents for a
// `ComputeRoot` function `idx`. Mutates `state`.
void init_root_tile_box(PlacementState &state,
                        const FuncGraphInfo &dag,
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
    if (!spec.stages.empty() && target.has_gpu_feature()) {
        // Compute exact per-threadblock box across all pure dimensions (regardless of which axis
        // `prefer_reuse_axis` bound to `GPULane`/`GPUThread`) from `GPUBlock` splits/fuses.
        const StageScheduleSpec &st0 = spec.stages[0];
        std::set<std::string> blk_vars;
        for (const LoopBinding &lb : st0.bindings) {
            if (lb.annotation == LoopAnnotation::GPUBlock) {
                blk_vars.insert(lb.var);
            }
        }
        for (int pass = 0; pass < 3; ++pass) {
            for (const FuseDirective &fd : st0.fuses) {
                if (blk_vars.count(fd.fused_var)) {
                    blk_vars.insert(fd.var1);
                    blk_vars.insert(fd.var2);
                }
            }
        }
        for (size_t d = 0; d < node.root_bounds.size(); ++d) {
            const std::string &vname = node.root_bounds[d].var;
            if (blk_vars.count(vname)) {
                box[d] = 1;
                continue;
            }
            for (const SplitDirective &sp : st0.splits) {
                if (!sp.is_rvar && sp.old_var == vname && blk_vars.count(sp.outer_var)) {
                    box[d] = (std::min)(box[d], static_cast<int64_t>((std::max)(1, sp.factor)));
                    break;
                }
            }
        }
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
            for (int pass = 0; pass < 3; ++pass) {
                for (const FuseDirective &fd : st0.fuses) {
                    if (task_outer_vars.count(fd.fused_var)) {
                        task_outer_vars.insert(fd.var1);
                        task_outer_vars.insert(fd.var2);
                    }
                }
            }
        }
        if (!spec.tile_extents.empty() && !spec.stages.empty()) {
            const StageScheduleSpec &st0 = spec.stages[0];
            for (size_t d = 0; d < box.size() && d < spec.tile_extents.size() && d < node.root_bounds.size(); ++d) {
                const std::string &vname = node.root_bounds[d].var;
                if (task_outer_vars.count(vname)) {
                    box[d] = 1;
                    continue;
                }
                for (const SplitDirective &sp : st0.splits) {
                    if (!sp.is_rvar && sp.old_var == vname && task_outer_vars.count(sp.outer_var)) {
                        box[d] = (std::min)(box[d], static_cast<int64_t>((std::max)(1, sp.factor)));
                        break;
                    }
                }
            }
        } else if (!spec.tile_extents.empty()) {
            for (size_t d = 0; d < box.size() && d < spec.tile_extents.size(); ++d) {
                if (spec.tile_extents[d] >= 1) {
                    box[d] = (std::min)(box[d], static_cast<int64_t>(spec.tile_extents[d]));
                }
            }
        } else {
            if (!box.empty() && spec.tile_x > 1 && cpu_cfg.tile_x > 0) {
                box[0] = (std::min)(box[0], static_cast<int64_t>(spec.tile_x));
            }
            if (box.size() >= 2 && spec.tile_y >= 1 && spec.tile_y < box[1]) {
                box[1] = static_cast<int64_t>(spec.tile_y);
            }
        }
        if (!spec.stages.empty() && box.size() >= 3) {
            const StageScheduleSpec &st0 = spec.stages[0];
            for (size_t d = 2; d < node.root_bounds.size(); ++d) {
                const std::string &vname = node.root_bounds[d].var;
                if (task_outer_vars.count(vname)) {
                    box[d] = 1;
                    continue;
                }
                for (const SplitDirective &sp : st0.splits) {
                    if (!sp.is_rvar && sp.old_var == vname && task_outer_vars.count(sp.outer_var)) {
                        box[d] = (std::min)(box[d], static_cast<int64_t>((std::max)(1, sp.factor)));
                        break;
                    }
                }
            }
        }
    }
    std::vector<int64_t> yi_box = box;
    if (yi_box.size() >= 2) {
        int64_t inner_y_step = 1;
        if (!spec.stages.empty() && node.root_bounds.size() >= 2) {
            const std::string &y_var = node.root_bounds[1].var;
            for (const SplitDirective &sp : spec.stages[0].splits) {
                if (!sp.is_rvar && sp.old_var == y_var) {
                    for (const LoopBinding &lb : spec.stages[0].bindings) {
                        if (lb.var == sp.inner_var && lb.annotation == LoopAnnotation::Unroll) {
                            inner_y_step = (std::max)(int64_t{1}, static_cast<int64_t>(sp.factor));
                            break;
                        }
                    }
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
                                              const FuncGraphInfo &dag,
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
    apply_canonical_tiling(spec, node, trace, target, hw, cpu_cfg, gpu_cfg, gtune, compute_box_extents);
    apply_rdom_decomposition(spec, node, trace, target, hw, cpu_cfg, gpu_cfg, gtune, compute_box_extents);
    record_simulated_stage_scopes(state, idx, node, spec, trace, enclosing_prefix);
}

// Populates `state.stage_scopes` and root tile boxes for DAG nodes outside `state.sg_set`
// using their existing schedules in `tree`.
void initialize_external_subgraph_scopes(PlacementState &state,
                                         const FuncGraphInfo &dag,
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
                                 const FuncGraphInfo &dag,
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
    state.yi_box_of[idx] = compute_exact_producer_box_extents(
        dag, node, *cnode, state.yi_box_of[cnode->topo_index]);
    const uint64_t b_bytes = compute_box_bytes(node, state.outer_box_of[idx]);
    if (target.has_gpu_feature() && spec.memory_type == MemoryType::GPUShared) {
        state.reserve_gpu_shared(host_root, idx, cnode->topo_index, b_bytes);
    } else {
        state.active_l2_per_root[host_root] += b_bytes;
    }
}

// Computes the last block-level topological realization step inside `root_host`'s GPU kernel at
// which `read_sites` consume a `GPUShared` stage `idx`.
int compute_gpu_shared_death_step(const FuncGraphInfo &dag,
                                  const ScheduleTree &tree,
                                  int root_host,
                                  int idx,
                                  const std::vector<std::pair<int, int>> &read_sites) {
    int death_step = idx;
    for (const auto &[c_idx, _] : read_sites) {
        int cur = c_idx;
        for (int hop = 0; hop < 16 && cur >= 0 && cur < static_cast<int>(tree.funcs.size()); ++hop) {
            if (cur == root_host) {
                break;
            }
            const FuncScheduleSpec &cs = tree.funcs[static_cast<size_t>(cur)];
            if (cs.placement != PlacementKind::ComputeAt &&
                cs.placement != PlacementKind::StoreAtComputeAt) {
                cur = root_host;
                break;
            }
            if (cs.compute_at_func == dag.nodes[root_host].name &&
                cs.memory_type == MemoryType::GPUShared) {
                break;  // `cur` is a sibling block-level stage inside `root_host`
            }
            const FuncNode *hn = dag.find_node(cs.compute_at_func);
            if (!hn) {
                cur = root_host;
                break;
            }
            cur = hn->topo_index;
        }
        death_step = (std::max)(death_step, cur);
    }
    return death_step;
}

// True when every outgoing edge of `node` is pointwise along spatial GPU block/thread axes
// (`d < 2`) and any wider span on trailing dims (`d >= 2`, e.g. reading channels `c` and `3` in
// `non_local_means_sum`) is a small compile-time-constant channel axis (`<= 8`) not bound to threads.
bool outgoing_edges_spatially_thread_private(const FuncGraphInfo &dag, const FuncNode &node) {
    if (all_outgoing_edges_pointwise(dag, node)) {
        return true;
    }
    if (node.root_bounds.size() < 3) {
        return false;
    }
    for (const std::string &cname : node.consumers) {
        const FuncNode *cn = dag.find_node(cname);
        if (!cn) {
            continue;
        }
        for (const EdgeFootprint &ef : cn->incoming_edges) {
            if (ef.producer_name != node.name) {
                continue;
            }
            if (ef.has_data_dependent_gather || ef.is_downsample || ef.is_upsample ||
                ef.binds_rvar_to_pure_dim) {
                return false;
            }
            for (size_t d = 0; d < ef.stencil_span_per_dim.size(); ++d) {
                if (ef.stencil_span_per_dim[d] <= 1) {
                    continue;
                }
                if (d < 2 || d >= node.root_bounds.size() ||
                    !node.root_bounds[d].is_constant || node.root_bounds[d].extent_est > 8) {
                    return false;
                }
            }
        }
    }
    return true;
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
            const int64_t full_d = (std::max)(int64_t{1}, rnode.root_bounds[d].extent_est);
            const int64_t tile_d = (std::max)(int64_t{1}, base_box[d]);
            const uint64_t d_tasks = static_cast<uint64_t>((full_d + tile_d - 1) / tile_d);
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

// Invariant 2 & Invariant 9 (Uniform `.in()` Edge Staging & Boundary-Clamp Amortization).
// Approach: Evaluates producer->consumer read edge reuse uniformly across raw `Input<Buffer>`
//   wrappers (`is_wrapper && producers.empty()`) and boundary-clamp wrappers (`has_boundary_clamp_select`)
//   inside consumer `RVar` chunk (`pg_ro`) or block scopes on both GPU (`GPUShared`) and CPU (`Stack`).
// Key Points:
//   - Credits both DRAM byte reuse (`block_evals / panel_pts >= gpu_shared_stage_min_reuse`) and
//     eliminated multi-tap boundary-clamp ALU ops (`(taps - 1) * alu_ops / bpp >= clamp_stage_min_saved_ops_per_byte`).
//   - Inputs: `state`, `dag`, `node`, `read_sites`, `alu_ops`, `distinct_taps`, `target`, `cpu_cfg`, `gpu_cfg`, `gtune`.
//   - Outputs: true when `node` should NOT be inlined so it can stage into L1/`GPUShared`.
bool should_stage_wrapper_edge_panel(const PlacementState &state,
                                     const FuncGraphInfo &dag,
                                     const FuncNode &node,
                                     const std::vector<std::pair<int, int>> &read_sites,
                                     int64_t alu_ops,
                                     int64_t distinct_taps,
                                     const Target &target,
                                     const CPUCandidateConfig &cpu_cfg,
                                     const GPUCandidateConfig &gpu_cfg,
                                     const GrammarTuningConfig &gtune) {
    // Invariant 9: Multi-tap boundary-clamp wrapper amortization when materialization is requested
    // (skipped on `enable_async_ring` so boundary clamps fuse into the async producer thread).
    if (node.has_boundary_clamp_select && (distinct_taps >= 2 || read_sites.size() > 1) &&
        !state.allow_inline && !cpu_cfg.enable_async_ring) {
        const double saved_ops_per_byte =
            static_cast<double>((std::max)(int64_t{1}, distinct_taps - 1) * (std::max)(int64_t{1}, alu_ops)) /
            static_cast<double>((std::max)(1, node.bytes_per_point));
        if (saved_ops_per_byte >= gtune.clamp_stage_min_saved_ops_per_byte) {
            return true;
        }
    }

    if (!(node.is_wrapper && node.producers.empty()) || read_sites.size() != 1) {
        return false;
    }
    const auto [c_idx, c_stage] = read_sites[0];
    if (c_idx < 0 || c_idx >= static_cast<int>(state.stage_scopes.size()) ||
        c_stage < 1 || c_stage >= static_cast<int>(state.stage_scopes[c_idx].size())) {
        return false;
    }

    const bool is_gpu = target.has_gpu_feature();
    if (is_gpu && !gpu_cfg.stage_rvar_in_shared) {
        return false;
    }
    if (!is_gpu && cpu_cfg.rvar_chunk <= 0) {
        return false;
    }

    const auto &cpath = state.stage_scopes[c_idx][c_stage];
    bool seen_outer = false;
    int block_pos = -1;
    int rvar_pos = -1;
    for (int k = 0; k < static_cast<int>(cpath.size()); ++k) {
        if (is_gpu && cpath[k].annotation == LoopAnnotation::GPUBlock) {
            seen_outer = true;
            block_pos = k;
        } else if (!is_gpu && cpath[k].annotation == LoopAnnotation::Parallel) {
            seen_outer = true;
        }
        if (is_gpu && (cpath[k].annotation == LoopAnnotation::GPUThread ||
                       cpath[k].annotation == LoopAnnotation::GPULane)) {
            break;
        }
        if (!is_gpu && cpath[k].annotation == LoopAnnotation::Vectorize) {
            break;
        }
        if (seen_outer && cpath[k].is_rvar && !cpath[k].origin_rvar.empty()) {
            rvar_pos = k;
        }
    }
    if (rvar_pos < 0 && !(is_gpu && block_pos >= 0)) {
        return false;
    }

    const FuncNode &cnode = dag.nodes[c_idx];
    std::map<std::string, int64_t> fixed_rv;
    if (rvar_pos >= 0) {
        for (int k = 0; k <= rvar_pos; ++k) {
            if (cpath[k].func_name == cnode.name && cpath[k].is_rvar && !cpath[k].origin_rvar.empty()) {
                fixed_rv[cpath[k].origin_rvar] = cpath[k].step_extent;
            }
        }
    }
    const std::vector<int64_t> panel_box = compute_exact_producer_box_extents(
        dag, node, cnode, state.outer_box_of[c_idx], rvar_pos >= 0 ? &fixed_rv : nullptr);
    const uint64_t panel_bytes = compute_box_bytes(node, panel_box);
    const uint64_t cap_bytes = is_gpu ?
                                   state.budgets.gpu_shared_budget :
                                   state.budgets.stack_budget;
    if (panel_bytes == 0 || panel_bytes > cap_bytes) {
        return false;
    }
    const uint64_t panel_pts = (std::max)(uint64_t{1}, panel_bytes / (std::max)(1, node.bytes_per_point));
    uint64_t tile_evals = 1;
    for (int64_t ce : state.outer_box_of[c_idx]) {
        tile_evals *= static_cast<uint64_t>((std::max)(int64_t{1}, ce));
    }
    if (rvar_pos >= 0) {
        for (const auto &kv : fixed_rv) {
            tile_evals *= static_cast<uint64_t>((std::max)(int64_t{1}, kv.second));
        }
    } else if (const StageAnalysis *csa = find_stage_analysis(cnode, c_stage)) {
        for (const DimBound &rv : csa->rvars) {
            tile_evals *= static_cast<uint64_t>((std::max)(int64_t{1}, rv.extent_est));
        }
    }
    return static_cast<double>(tile_evals) >=
           gtune.gpu_shared_stage_min_reuse * static_cast<double>(panel_pts);
}

// Returns true when inlining pure producer `node` into its direct consumers executes at most
// `sparse_inline_max_work_ratio * node.estimated_root_points` evaluations (e.g. sparse LUT/level
// selection along a channel or octave dimension).
bool is_work_reducing_sparse_inline(const FuncGraphInfo &dag,
                                    const FuncNode &node,
                                    const GrammarTuningConfig &gtune) {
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

// Decides whether pure producer `node` should be inlined (`ComputeInline`) while respecting
// the compiler AST tractability bound `gtune.max_inlined_ast_ops`. Writes substituted AST ops per
// consumer into `*added_ast_ops_out`.
bool should_inline_producer(const PlacementState &state,
                            const FuncGraphInfo &dag,
                            const FuncNode &node,
                            const std::vector<std::pair<int, int>> &read_sites,
                            int64_t alu_ops,
                            bool gather_out,
                            const Target &target,
                            const CPUCandidateConfig &cpu_cfg,
                            const GPUCandidateConfig &gpu_cfg,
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
        if (should_stage_wrapper_edge_panel(
                state, dag, node, read_sites, alu_ops, distinct_taps, target, cpu_cfg, gpu_cfg, gtune)) {
            return false;
        }
        return true;
    }

    double total_out_evals = 0.0;
    for (const std::string &cname : node.consumers) {
        if (const FuncNode *cn = dag.find_node(cname)) {
            int sites_in_cn = 0;
            for (const EdgeFootprint &ef : cn->incoming_edges) {
                if (ef.producer_name == node.name) {
                    sites_in_cn += (std::max)(1, ef.call_site_count);
                }
            }
            total_out_evals += static_cast<double>((std::max)(1, sites_in_cn)) *
                               static_cast<double>((std::max)(int64_t{1}, cn->estimated_root_points));
        }
    }
    const bool broadcasts_across_extra_dims =
        (total_out_evals > 1.1 * static_cast<double>((std::max)(int64_t{1}, node.estimated_root_points)));

    const bool sparse_work_reducing = is_work_reducing_sparse_inline(dag, node, gtune);

    bool has_incoming_gather = false;
    for (const EdgeFootprint &ef : node.incoming_edges) {
        if (ef.has_data_dependent_gather) {
            has_incoming_gather = true;
            break;
        }
    }
    const bool allow_large_table_inline =
        (target.has_gpu_feature() && eff_fanout <= 2 && num_func_stages(node) == 1 &&
         (has_incoming_gather || gather_out || node.root_bounds.size() >= 3) && alu_ops <= 48 &&
         node.estimated_root_bytes >= (64ULL << 20) &&
         total_out_evals <= 4.0 * static_cast<double>((std::max)(int64_t{1}, node.estimated_root_points)) &&
         can_inline_func(node) &&
         max_host_ast_ops + added_ast_ops <= gtune.max_inlined_ast_ops * 2);
    if (allow_large_table_inline) {
        return true;
    }

    const bool duplicates_gather =
        has_incoming_gather && !sparse_work_reducing &&
        (eff_fanout > 1 || !pointwise_out || broadcasts_across_extra_dims);
    if (gather_out || duplicates_gather) {
        return false;
    }

    // Preserve SIMD vectorization on single-consumer pure producers (`eff_fanout == 1`, `alu_ops >= 3`)
    // when read solely by a scalar scatter/histogram update stage; multi-consumer producers (e.g. `Y`
    // in `hist`) stay inlineable so cross-subgraph `output` does not materialize a full-frame DRAM buffer.
    if (!target.has_gpu_feature() && eff_fanout == 1 && alu_ops >= 3 &&
        node.root_bounds.size() >= 2 && node.root_bounds[0].extent_est >= 8) {
        for (const auto &rs : read_sites) {
            const FuncNode &cn = dag.nodes[rs.first];
            if (rs.second >= 0 && static_cast<size_t>(rs.second) < cn.stages.size() &&
                cn.stages[rs.second].has_scatter_store) {
                return false;
            }
        }
    }

    if (is_pure_input_boundary_wrapper(dag, node, alu_ops, (std::max)(24, gtune.max_inlined_ast_ops / 2))) {
        if (should_stage_wrapper_edge_panel(
                state, dag, node, read_sites, alu_ops, distinct_taps, target, cpu_cfg, gpu_cfg, gtune)) {
            return false;
        }
        return true;
    }

    // Inline cheap 1-call-site-per-consumer pixel conversions directly over raw/wrapped inputs
    // (e.g. `Y` in `hist`, where `hist_rows` calls `Y(rx, y)` once and `output` calls `Y(x, y)` once)
    // on CPU so cross-subgraph consumers avoid writing/reading a full-frame DRAM buffer, while
    // keeping multi-tap stencil conversions (`gray` -> 3-tap `Ix`/`Iy`) materialized.
    if (!target.has_gpu_feature() && node.stages.size() == 1 && !node.producers.empty() &&
        alu_ops <= 24 && !gather_out && !has_incoming_gather &&
        total_out_evals <= 4.0 * static_cast<double>((std::max)(int64_t{1}, node.estimated_root_points)) &&
        max_host_ast_ops + alu_ops <= gtune.max_inlined_ast_ops) {
        bool single_site_edges = true;
        for (const std::string &cname : node.consumers) {
            const FuncNode *cn = dag.find_node(cname);
            if (!cn) {
                continue;
            }
            for (const EdgeFootprint &ef : cn->incoming_edges) {
                if (ef.producer_name == node.name) {
                    const int64_t s0 = ef.stencil_span_per_dim.size() > 0 ? ef.stencil_span_per_dim[0] : 1;
                    const int64_t s1 = ef.stencil_span_per_dim.size() > 1 ? ef.stencil_span_per_dim[1] : 1;
                    const bool ok_edge =
                        !ef.is_downsample && !ef.is_upsample && !ef.has_data_dependent_gather &&
                        (ef.binds_rvar_to_pure_dim ? (ef.call_site_count <= 2) : (ef.is_pointwise && s0 <= 1 && s1 <= 1));
                    if (!ok_edge) {
                        single_site_edges = false;
                        break;
                    }
                }
            }
            if (!single_site_edges) {
                break;
            }
        }
        bool all_raw_or_wrap = single_site_edges;
        for (const std::string &pname : node.producers) {
            if (!all_raw_or_wrap) {
                break;
            }
            const FuncNode *pn = dag.find_node(pname);
            if (!pn || !is_pure_input_boundary_wrapper(dag, *pn, total_node_alu_ops(*pn), 16)) {
                all_raw_or_wrap = false;
            }
        }
        if (all_raw_or_wrap) {
            return true;
        }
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

    // Pure zero-arithmetic `Select`/`mux` input-dispatch tables (e.g. `layer_muxed(x, y, k) = mux(k, layers)`
    // over raw input buffers): materializing eagerly loads all $N$ input buffers unconditionally, whereas
    // inlining evaluates only the active predicated/unrolled branch (`1` load vs. $N$ loads + store + load).
    // Restricted to raw-input producers so recursive multi-octave `BoundaryConditions` (`repeat_edge`)
    // are never inlined across pyramid levels (which causes $O(2^L)$ `Select` blowup in `BoundsInference`).
    const bool is_pure_select_mux_table = [&]() {
        if (node.stages.size() != 1 || eff_fanout != 1 || distinct_taps != 1 ||
            node.producers.empty() ||
            !node.func.get_contents().defined() || !node.func.has_pure_definition()) {
            return false;
        }
        for (const std::string &pname : node.producers) {
            const FuncNode *pn = dag.find_node(pname);
            if (pn == nullptr || !(pn->is_wrapper && pn->producers.empty())) {
                return false;
            }
        }
        bool saw_select = false;
        bool saw_arith = false;
        for (const Expr &val : node.func.definition().values()) {
            if (!val.defined()) {
                continue;
            }
            visit_with(
                val,
                [&](auto *self, const Call *op) {
                    if (saw_arith) {
                        return;
                    }
                    if (op->is_intrinsic(Call::mux)) {
                        saw_select = true;
                    }
                    self->visit_base(op);
                },
                [&](auto *self, const auto *op) {
                    if (saw_arith) {
                        return;
                    }
                    if (op->node_type == IRNodeType::Select) {
                        saw_select = true;
                    } else if (op->node_type == IRNodeType::Add ||
                               op->node_type == IRNodeType::Sub ||
                               op->node_type == IRNodeType::Mul ||
                               op->node_type == IRNodeType::Div ||
                               op->node_type == IRNodeType::Mod) {
                        saw_arith = true;
                        return;
                    }
                    self->visit_base(op);
                });
        }
        return saw_select && !saw_arith;
    }();
    if (is_pure_select_mux_table && added_ast_ops <= gtune.max_inlined_ast_ops) {
        return true;
    }

    // Single-consumer sub-lattice leaf feeding a `Select`/`mux` interleave dispatcher (e.g.
    // `interleave_x(r_gr, r_r) = select((x % 2) == 0, r_gr(x/2, y), r_r(x/2, y))`): each pixel of
    // the consumer evaluates only the active branch (zero work amplification) and unrolling
    // collapses inactive branches, eliminating per-branch ring/shared buffers and barriers.
    const bool is_single_branch_select_leaf = [&]() {
        if (node.stages.size() != 1 || node.consumers.size() != 1 || eff_fanout != 1 ||
            node.pyramid_octave != 0 || alu_ops > 24 ||
            max_host_ast_ops + added_ast_ops > gtune.max_inlined_ast_ops * 4) {
            return false;
        }
        const FuncNode *cn = dag.find_node(node.consumers[0]);
        if (!cn || cn->stages.size() != 1 || !cn->func.get_contents().defined() ||
            !cn->func.has_pure_definition()) {
            return false;
        }
        for (const EdgeFootprint &ef : cn->incoming_edges) {
            if (ef.producer_name == node.name &&
                (ef.call_site_count > 1 || ef.is_downsample || ef.has_data_dependent_gather)) {
                return false;
            }
        }
        bool has_branch = false;
        for (const Expr &val : cn->func.definition().values()) {
            if (!val.defined()) {
                continue;
            }
            visit_with(
                val,
                [&](auto *self, const Call *op) {
                    if (op->is_intrinsic(Call::mux)) {
                        has_branch = true;
                    }
                    self->visit_base(op);
                },
                [&](auto *self, const Select *op) {
                    has_branch = true;
                    self->visit_base(op);
                });
        }
        return has_branch;
    }();
    if (is_single_branch_select_leaf) {
        return true;
    }

    // Single-consumer work-preserving pointwise substitution or sparse-domain work-reducing substitution.
    if (((eff_fanout == 1 && pointwise_out && !broadcasts_across_extra_dims) ||
         sparse_work_reducing) &&
        max_host_ast_ops + added_ast_ops <= gtune.max_inlined_ast_ops * 2) {
        return true;
    }

    if (max_host_ast_ops + added_ast_ops > gtune.max_inlined_ast_ops) {
        return false;
    }
    if (node.is_wrapper && distinct_taps <= 2 &&
        static_cast<int>(eff_fanout) <= gtune.inline_max_fanout) {
        return true;
    }
    return state.allow_inline &&
           ((alu_ops * distinct_taps <= gtune.inline_small_alu_ops &&
             static_cast<int>(eff_fanout) <= gtune.inline_max_fanout) ||
            (alu_ops * static_cast<int64_t>(eff_fanout) * distinct_taps <= gtune.max_inlined_ast_ops / 3));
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
                                               const GrammarTuningConfig &gtune) {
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
            rvar_trips = (rvar_trips > (std::numeric_limits<uint64_t>::max)() / tc) ?
                             (std::numeric_limits<uint64_t>::max)() :
                             (rvar_trips * tc);
            rvar_cands.push_back({k, rvar_trips});
        }
    }
    if (rvar_cands.empty()) {
        return res;
    }

    // Evaluate candidate RVar scopes from innermost (`ri` / `s_dom.x`) outward (`ro` / `s_dom.y`)
    // so chunked stride-1 reductions (`depthwise_convolved` at `pg_ro` with `step_extent = 16 >= 8`)
    // succeed cleanly when the scalar inner loop `pg_ri` (`step_extent = 1 < 8`) is too narrow for SIMD.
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
        res.rvar_trips = cand_trips;
        res.box_extents = std::move(rvar_box);
        res.box_bytes = rvar_bytes;
        return res;
    }

    return res;
}

// Extracts the effective `(bx, by)` `GPUThread`/`GPULane` extents actually emitted on `cspec`'s
// Stage 0 (accounting for small-grid occupancy shrinking in `apply_gpu_root_tiling`).
std::pair<int, int> extract_effective_gpu_threads(const FuncScheduleSpec &cspec,
                                                  const GPUCandidateConfig &fallback_cfg) {
    int eff_bx = (std::max)(2, fallback_cfg.bx);
    int eff_by = (std::max)(2, fallback_cfg.by);
    if (cspec.stages.empty()) {
        return {eff_bx, eff_by};
    }
    const StageScheduleSpec &st0 = cspec.stages[0];
    std::vector<std::string> thread_vars;
    for (const LoopBinding &lb : st0.bindings) {
        if (lb.annotation == LoopAnnotation::GPUThread ||
            lb.annotation == LoopAnnotation::GPULane) {
            thread_vars.push_back(lb.var);
        }
    }
    auto find_var_ext = [&](const std::string &vname) -> int {
        for (const SplitDirective &sp : st0.splits) {
            if (sp.inner_var == vname) {
                return sp.factor;
            }
        }
        // When coarsened (`split(dx, bx_var, txf, bx*cx)` + `split(txf, tx_var, txi_var, cx)`),
        // `tx_var` is `sp.outer_var` of the inner split (`txf / cx`).
        for (const SplitDirective &sp_in : st0.splits) {
            if (sp_in.outer_var == vname && sp_in.factor >= 1) {
                for (const SplitDirective &sp_out : st0.splits) {
                    if (sp_out.inner_var == sp_in.old_var && sp_out.factor >= sp_in.factor) {
                        return sp_out.factor / sp_in.factor;
                    }
                }
            }
        }
        return 0;
    };
    if (!thread_vars.empty()) {
        const int bx0 = find_var_ext(thread_vars[0]);
        if (bx0 >= 2) {
            eff_bx = bx0;
        }
    }
    if (thread_vars.size() >= 2) {
        int by_prod = 1;
        for (size_t ti = 1; ti < thread_vars.size(); ++ti) {
            const int bk = find_var_ext(thread_vars[ti]);
            if (bk >= 1) {
                by_prod *= bk;
            }
        }
        eff_by = (std::max)(1, by_prod);
    } else if (thread_vars.size() == 1) {
        eff_by = 1;
    }
    return {eff_bx, eff_by};
}

// Adapts `(bx, by)` and `vec_lanes` for a cooperative `.in()` `GPUShared` panel of width `panel_ext0`
// without ever growing `out_bx > host_bx` or `out_by > host_by` (which would bloat `FuseGPUThreadLoops`
// `blockDim` and leave whole warps idle behind `if (thread_id < ...)` predicates during compute!).
void adapt_gpu_shared_in_threads(const FuncNode &node,
                                 const Target &target,
                                 const HardwareProfile &hw,
                                 int64_t panel_ext0,
                                 int host_bx,
                                 int host_by,
                                 int &out_bx,
                                 int &out_by,
                                 int &out_vec) {
    out_bx = (std::max)(2, host_bx);
    out_by = (std::max)(1, host_by);
    if (panel_ext0 >= 2 && panel_ext0 < out_bx) {
        out_bx = static_cast<int>(panel_ext0);
    }
    out_vec = compute_gpu_vector_load_lanes(node, target, hw, panel_ext0, out_bx);
    // If the panel width `panel_ext0` is too narrow for `out_bx * vec_lanes` (`out_vec == 1`, e.g.
    // `16`-channel `cp.async` tile with `out_bx == 16`), choose the `cand_bx <= out_bx` that maximizes
    // `cand_vec` so 128-bit `float4` global->shared transfers fire. When `out_vec >= 2` is already
    // achieved at `out_bx`, keep `out_bx` intact so peer `compute_with` panels retain matching thread layouts.
    if (out_vec == 1 && panel_ext0 >= 4) {
        int best_bx = out_bx;
        int best_vec = out_vec;
        for (int cand_bx = out_bx / 2; cand_bx >= 2; cand_bx /= 2) {
            const int cand_vec = compute_gpu_vector_load_lanes(node, target, hw, panel_ext0, cand_bx);
            if (cand_vec > best_vec) {
                best_vec = cand_vec;
                best_bx = cand_bx;
            }
        }
        out_bx = best_bx;
        out_vec = best_vec;
    }
}

// Extension 4 (`MemoryType::GPUSharedAsync` `cp.async` Legality Verifier).
// Approach: Upgrades a `VirtualStageSpec` (`WrapEdge`) from `MemoryType::GPUShared` to
//   `MemoryType::GPUSharedAsync` on CUDA `sm_80+` only when all `CodeGen_PTX_Dev::codegen_async_copy`
//   preconditions hold:
//   (1) `target` has CUDA capability >= 80 and `gpu_cfg.use_async_shared_copy` is enabled;
//   (2) `node` is a single-tuple global-memory source (`ComputeRoot` internal allocation, or a pure
//       raw `Call::Image` wrapper with identity pure-variable arguments and constant-one predicate);
//   (3) transaction width `elem_bytes * vec_lanes` is 4, 8, or 16 bytes; and
//   (4) loads/stores are unpredicated and row-stride aligned (`vec_lanes == 1` for 4B/8B elements,
//       or exact constant divisibility of `box_ext0` and `align_modulus` by `vec_lanes`).
void try_upgrade_to_gpu_shared_async(const FuncNode &node,
                                     const FuncNode &anchor_node,
                                     PlacementKind node_placement,
                                     const std::vector<int64_t> &box_extents,
                                     const Target &target,
                                     const GPUCandidateConfig &gpu_cfg,
                                     const GrammarTuningConfig &gtune,
                                     VirtualStageSpec &ss) {
    if (!gtune.enable_gpu_shared_async || !gpu_cfg.use_async_shared_copy ||
        !target.has_feature(Target::CUDA) || target.get_cuda_capability_lower_bound() < 80 ||
        node.num_tuple_elements != 1 || node.has_boundary_clamp_select || is_extern_func(node)) {
        return;
    }

    bool valid_global_source = (node_placement == PlacementKind::ComputeRoot);
    if (!valid_global_source && node.is_wrapper && node.producers.empty() &&
        node.func.get_contents().defined() && node.func.has_pure_definition() &&
        node.func.updates().empty()) {
        const Definition &def = node.func.definition();
        if (!def.predicate().defined() || is_const_one(def.predicate())) {
            if (def.values().size() == 1 && def.values()[0].defined()) {
                if (const Call *c = def.values()[0].as<Call>()) {
                    if (c->call_type == Call::Image && c->args.size() == def.args().size()) {
                        bool identity_args = true;
                        for (size_t i = 0; i < c->args.size(); ++i) {
                            const Variable *va = c->args[i].as<Variable>();
                            const Variable *vd = def.args()[i].as<Variable>();
                            if (!va || !vd || va->name != vd->name) {
                                identity_args = false;
                                break;
                            }
                        }
                        valid_global_source = identity_args;
                    }
                }
            }
        }
    }
    if (!valid_global_source) {
        return;
    }

    const int elem_bytes = (std::max)(1, widest_output_type(node).bytes());
    const int64_t ext0 = !box_extents.empty() ? box_extents[0] : 1;
    if (ext0 < 4) {
        return;
    }
    const bool anchor_dim0_const =
        (!anchor_node.root_bounds.empty() && anchor_node.root_bounds[0].is_constant) ||
        (!node.root_bounds.empty() && node.root_bounds[0].is_constant);

    if (ss.vec_lanes >= 2) {
        const int tx_bytes = elem_bytes * ss.vec_lanes;
        const bool exact_unpredicated =
            (tx_bytes == 4 || tx_bytes == 8 || tx_bytes == 16) &&
            anchor_dim0_const &&
            (ext0 % (ss.bx * ss.vec_lanes)) == 0;
        if (exact_unpredicated) {
            if (ss.align_modulus > 0 && (ss.align_modulus % ss.vec_lanes) != 0) {
                ss.align_modulus = ((ss.align_modulus + ss.vec_lanes - 1) / ss.vec_lanes) * ss.vec_lanes;
            }
            ss.memory_type = MemoryType::GPUSharedAsync;
            return;
        }
    }

    if (elem_bytes == 4 || elem_bytes == 8) {
        ss.vec_lanes = 1;
        ss.memory_type = MemoryType::GPUSharedAsync;
    }
}

// Extracts per-thread consumer subtile extents and tracks which dimensions have compile-time
// constant upper bounds (`root_bounds[d].is_constant` or split/bound by a constant factor).
void compute_gpu_per_thread_consumer_box(const FuncNode &cnode,
                                         const FuncScheduleSpec &cspec,
                                         const std::vector<int64_t> &outer_box,
                                         const GPUCandidateConfig &eff_gpu_cfg,
                                         std::vector<int64_t> &c_tbox_out,
                                         std::vector<bool> &c_dim_const_out) {
    c_tbox_out = outer_box;
    c_dim_const_out.assign(cnode.root_bounds.size(), false);
    for (size_t d = 0; d < cnode.root_bounds.size(); ++d) {
        c_dim_const_out[d] = cnode.root_bounds[d].is_constant ||
                             (d < c_tbox_out.size() && c_tbox_out[d] <= 1);
    }
    if (cspec.stages.empty()) {
        if (!c_tbox_out.empty()) {
            c_tbox_out[0] = (std::max)(1, eff_gpu_cfg.coarsen_x);
            c_dim_const_out[0] = true;
        }
        if (c_tbox_out.size() >= 2) {
            c_tbox_out[1] = (std::max)(1, eff_gpu_cfg.coarsen_y);
            c_dim_const_out[1] = true;
        }
        return;
    }

    const StageScheduleSpec &st0 = cspec.stages[0];
    if (cspec.placement == PlacementKind::ComputeAt &&
        cspec.memory_type == MemoryType::Register) {
        // A `ComputeAt(..., GPUThread)` `Register` consumer already runs per thread; its per-thread
        // box comes from its own `bound_extents` / unrolled splits rather than block `outer_box`.
        for (size_t d = 0; d < cnode.root_bounds.size() && d < c_tbox_out.size(); ++d) {
            const std::string &vname = cnode.root_bounds[d].var;
            bool resolved = false;
            for (const BoundExtentSpec &be : cspec.bound_extents) {
                if (be.dim_var == vname && be.extent >= 1) {
                    c_tbox_out[d] = be.extent;
                    c_dim_const_out[d] = true;
                    resolved = true;
                    break;
                }
            }
            if (!resolved) {
                for (const SplitDirective &sp : st0.splits) {
                    if (!sp.is_rvar && sp.old_var == vname && sp.factor >= 1) {
                        bool inner_unrolled = false;
                        for (const LoopBinding &lb : st0.bindings) {
                            if (lb.var == sp.inner_var && lb.annotation == LoopAnnotation::Unroll) {
                                inner_unrolled = true;
                                break;
                            }
                        }
                        if (inner_unrolled) {
                            c_tbox_out[d] = sp.factor;
                            c_dim_const_out[d] = true;
                            resolved = true;
                            break;
                        }
                    }
                }
            }
            if (!resolved && c_tbox_out[d] <= 1) {
                c_dim_const_out[d] = true;
            }
        }
        return;
    }

    std::set<std::string> parallel_vars;
    for (const LoopBinding &lb : st0.bindings) {
        if (lb.annotation == LoopAnnotation::GPUBlock ||
            lb.annotation == LoopAnnotation::GPUThread ||
            lb.annotation == LoopAnnotation::GPULane) {
            parallel_vars.insert(lb.var);
        }
    }
    for (int pass = 0; pass < 3; ++pass) {
        for (const FuseDirective &fd : st0.fuses) {
            if (parallel_vars.count(fd.fused_var)) {
                parallel_vars.insert(fd.var1);
                parallel_vars.insert(fd.var2);
            }
        }
    }

    for (size_t d = 0; d < cnode.root_bounds.size() && d < c_tbox_out.size(); ++d) {
        const std::string &vname = cnode.root_bounds[d].var;
        if (parallel_vars.count(vname)) {
            c_tbox_out[d] = 1;
            c_dim_const_out[d] = true;
            continue;
        }
        for (const SplitDirective &sp : st0.splits) {
            if (sp.is_rvar || sp.old_var != vname) {
                continue;
            }
            if (parallel_vars.count(sp.inner_var)) {
                c_tbox_out[d] = 1;
                c_dim_const_out[d] = true;
                break;
            }
            if (parallel_vars.count(sp.outer_var)) {
                int sub_ext = sp.factor;
                for (const SplitDirective &sp2 : st0.splits) {
                    if (sp2.is_rvar || sp2.old_var != sp.inner_var) {
                        continue;
                    }
                    if (parallel_vars.count(sp2.outer_var)) {
                        sub_ext = sp2.factor;
                        break;
                    }
                    if (parallel_vars.count(sp2.inner_var)) {
                        sub_ext = (sp.factor + (std::max)(1, sp2.factor) - 1) / (std::max)(1, sp2.factor);
                        break;
                    }
                }
                c_tbox_out[d] = (std::max)(1, sub_ext);
                c_dim_const_out[d] = true;
                break;
            }
        }
    }
}

// Extension 1 (Two-Level `.in().in()` Shared/Stack -> Register Vector Staging).
// Intent & outcome: Attaches `stage_loads_in_registers` onto a `WrapEdge` (`Stack` on CPU, or
//   unpaired `GPUShared`/`GPUSharedAsync` on GPU when full N-D `bound_extent` fits within
//   `gpu_thread_local_max_bytes`) whenever an associative reduction `cnode` has an inner unrolled
//   `RVar` split (`factor` in {2, 4}) indexing `node`'s contiguous dimension 0, enabling vectorized
//   `GPUShared -> Register` loads without `.local` spills.
void try_attach_register_load_stage_in(const FuncGraphInfo &dag,
                                       const FuncNode &node,
                                       const FuncNode &cnode,
                                       const FuncScheduleSpec &cspec,
                                       const std::vector<int64_t> &c_outer_box,
                                       const GPUCandidateConfig &gpu_cfg,
                                       const GrammarTuningConfig &gtune,
                                       VirtualStageSpec &ss) {
    if (!gtune.enable_two_level_in_staging || ss.kind != VirtualNodeKind::WrapEdge ||
        node.num_tuple_elements != 1 || !ss.compute_with_peer_func.empty()) {
        return;
    }
    const bool is_gpu_sh =
        (ss.memory_type == MemoryType::GPUShared || ss.memory_type == MemoryType::GPUSharedAsync);
    bool rvar_indexes_dim0 = false;
    bool has_2d_stencil_window = false;
    bool matched_direct_edge = false;
    for (const EdgeFootprint &ef : cnode.incoming_edges) {
        if (ef.producer_name != node.name) {
            continue;
        }
        matched_direct_edge = true;
        if (ef.binds_rvar_to_pure_dim &&
            !node.root_bounds.empty() && node.root_bounds[0].extent_est >= 4) {
            rvar_indexes_dim0 = true;
        }
        if (ef.stencil_span_per_dim.size() >= 2 &&
            ef.stencil_span_per_dim[0] >= 3 && ef.stencil_span_per_dim[1] >= 3) {
            has_2d_stencil_window = true;
        }
    }
    if (!matched_direct_edge && !cnode.root_bounds.empty() && node.root_bounds.size() >= 2) {
        // Handle multi-hop stencils through `ComputeInline` intermediates (e.g. `Ix -> Ixx -> Sxx`).
        std::vector<int64_t> unit_box(cnode.root_bounds.size(), 1);
        std::vector<int64_t> unit_pbox = compute_exact_producer_box_extents(dag, node, cnode, unit_box);
        if (unit_pbox.size() >= 2 && unit_pbox[0] >= 3 && unit_pbox[1] >= 3) {
            has_2d_stencil_window = true;
        }
    }
    const std::string eff_anchor_fn = ss.effective_anchor_func();
    if (rvar_indexes_dim0) {
        for (const StageScheduleSpec &cst : cspec.stages) {
            if (cst.stage_index < 1) {
                continue;
            }
            for (const SplitDirective &sp : cst.splits) {
                if (!sp.is_rvar || (sp.factor != 2 && sp.factor != 4)) {
                    continue;
                }
                bool ri_unrolled = false;
                for (const LoopBinding &lb : cst.bindings) {
                    if (lb.var == sp.inner_var && lb.annotation == LoopAnnotation::Unroll) {
                        ri_unrolled = true;
                        break;
                    }
                }
                if (ri_unrolled &&
                    (eff_anchor_fn != cnode.name || sp.outer_var != ss.compute_at_var)) {
                    if (is_gpu_sh) {
                        if (node.root_bounds.size() > 4 || c_outer_box.empty()) {
                            return;
                        }
                        std::vector<int64_t> c_tbox;
                        std::vector<bool> c_dim_const;
                        compute_gpu_per_thread_consumer_box(
                            cnode, cspec, c_outer_box, gpu_cfg, c_tbox, c_dim_const);
                        std::map<std::string, int64_t> fixed_rv = {{sp.old_var, static_cast<int64_t>(sp.factor)}};
                        const std::vector<int64_t> reg_box = compute_exact_producer_box_extents(
                            dag, node, cnode, c_tbox, &fixed_rv);
                        const uint64_t reg_bytes = compute_box_bytes(node, reg_box);
                        if (reg_box.empty() || reg_box[0] < sp.factor ||
                            reg_bytes == 0 ||
                            reg_bytes > static_cast<uint64_t>(gtune.gpu_thread_local_max_bytes)) {
                            return;
                        }
                        // Only attach `bound_extent` on dim 0 (guaranteed by the constant `RVar` split)
                        // and on higher dims when compile-time constant or statically unrolled per thread,
                        // preventing unprovable host-only error calls inside GPU PTX kernels.
                        ss.bound_extents.clear();
                        for (size_t d = 0; d < reg_box.size() && d < node.root_bounds.size(); ++d) {
                            if (d == 0 || node.root_bounds[d].is_constant ||
                                (d < c_dim_const.size() && c_dim_const[d] && c_tbox[d] <= 1)) {
                                ss.bound_extents.push_back(BoundExtentSpec{
                                    node.root_bounds[d].var,
                                    static_cast<int>((std::max)(int64_t{1}, reg_box[d]))});
                            }
                        }
                        ss.reg_unroll_x = static_cast<int>((std::max)(int64_t{1}, reg_box[0] / sp.factor));
                        ss.reg_unroll_y = reg_box.size() >= 2 ? static_cast<int>((std::max)(int64_t{1}, reg_box[1])) : 1;
                    } else {
                        ss.reg_unroll_x = 1;
                        ss.reg_unroll_y = 1;
                    }
                    ss.stage_loads_in_registers = true;
                    ss.reg_compute_at_var = sp.outer_var;
                    ss.reg_vec_lanes = sp.factor;
                    if (ss.memory_type == MemoryType::Register) {
                        ss.anchor_func = cnode.name;
                        ss.compute_at_var = sp.outer_var;
                    }
                    return;
                }
            }
        }
    }
    if (is_gpu_sh && has_2d_stencil_window && cspec.unroll_factor >= 4 && cnode.stages.size() == 1 &&
        !cspec.stages.empty() && !c_outer_box.empty() && node.root_bounds.size() <= 4) {
        const StageScheduleSpec &st0 = cspec.stages[0];
        std::string inner_thread_var;
        for (const std::string &rv : st0.reorder_vars) {
            for (const LoopBinding &lb : st0.bindings) {
                if (lb.var == rv && (lb.annotation == LoopAnnotation::GPUThread ||
                                     lb.annotation == LoopAnnotation::GPULane)) {
                    inner_thread_var = rv;
                    break;
                }
            }
            if (!inner_thread_var.empty()) {
                break;
            }
        }
        std::string reg_anchor = cnode.name;
        if (inner_thread_var.empty() && cspec.placement == PlacementKind::ComputeAt &&
            cspec.memory_type == MemoryType::Register &&
            !cspec.compute_at_func.empty() && !cspec.compute_at_var.empty()) {
            reg_anchor = cspec.compute_at_func;
            inner_thread_var = cspec.compute_at_var;
        }
        if (!inner_thread_var.empty() &&
            (reg_anchor != eff_anchor_fn || inner_thread_var != ss.compute_at_var)) {
            std::vector<int64_t> c_tbox;
            std::vector<bool> c_dim_const;
            compute_gpu_per_thread_consumer_box(
                cnode, cspec, c_outer_box, gpu_cfg, c_tbox, c_dim_const);
            const std::vector<int64_t> reg_box = compute_exact_producer_box_extents(
                dag, node, cnode, c_tbox);
            const uint64_t reg_bytes = compute_box_bytes(node, reg_box);
            bool reg_dims_const = (reg_box.size() == node.root_bounds.size());
            if (reg_dims_const && c_dim_const.size() == node.root_bounds.size()) {
                for (size_t d = 0; d < reg_box.size(); ++d) {
                    if (reg_box[d] > 1 && !node.root_bounds[d].is_constant && !c_dim_const[d]) {
                        reg_dims_const = false;
                        break;
                    }
                }
            }
            if (reg_dims_const && reg_bytes > 0 &&
                reg_bytes <= static_cast<uint64_t>(gtune.gpu_thread_local_max_bytes)) {
                const int elem_b = (std::max)(1, widest_output_type(node).bytes());
                ss.stage_loads_in_registers = true;
                ss.reg_compute_at_var = inner_thread_var;
                if (ss.memory_type == MemoryType::Register) {
                    ss.anchor_func = reg_anchor;
                    ss.compute_at_var = inner_thread_var;
                }
                ss.reg_vec_lanes = (elem_b <= 4) ? 2 : 1;
                ss.reg_unroll_x = static_cast<int>((std::max)(int64_t{1}, reg_box[0] / ss.reg_vec_lanes));
                ss.reg_unroll_y = reg_box.size() >= 2 ? static_cast<int>((std::max)(int64_t{1}, reg_box[1])) : 1;
                // Only attach `bound_extent` on dims that are statically provable inside CUDA PTX
                // (`root_bounds[d].is_constant` or constant per-thread consumer unroll without GuardWithIf dilation).
                ss.bound_extents.clear();
                for (size_t d = 0; d < reg_box.size() && d < node.root_bounds.size(); ++d) {
                    if (node.root_bounds[d].is_constant ||
                        (d < c_dim_const.size() && c_dim_const[d] && c_tbox[d] <= 1)) {
                        ss.bound_extents.push_back(BoundExtentSpec{
                            node.root_bounds[d].var,
                            static_cast<int>((std::max)(int64_t{1}, reg_box[d]))});
                    }
                }
            }
        }
    }
}

// Places producer `idx` along the GPU dominance lattice (`RVar` panel `GPUShared` ->
// `GPUThread` local -> `GPUBlock` `GPUShared` -> `ComputeRoot` with optional `Func::in()` `GPUShared`)
// and populates its stage schedules, scopes, and shared-memory accounting.
void place_producer_on_gpu_lattice(PlacementState &state,
                                   ScheduleTree &tree,
                                   const FuncGraphInfo &dag,
                                   const TraceReport *trace,
                                   const Target &target,
                                   const HardwareProfile &hw,
                                   const CPUCandidateConfig &cpu_cfg,
                                   const GPUCandidateConfig &gpu_cfg,
                                   const GrammarTuningConfig &gtune,
                                   int idx,
                                   int common_root_host,
                                   const std::vector<std::pair<int, int>> &read_sites,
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
        } else if (lcp[k].annotation == LoopAnnotation::GPUThread ||
                   lcp[k].annotation == LoopAnnotation::GPULane) {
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

    // Invariant 1: Hoist loop-invariant producers (`outer_box >= root_box` across >1 blocks) to `ComputeRoot`.
    uint64_t n_gpu_blocks = 1ULL;
    if (should_hoist_invariant_producer_to_root(
            state, dag, node, common_root_host, outer_box_bytes, &prop_outer_box, /*is_gpu=*/true, &n_gpu_blocks)) {
        spec.placement = PlacementKind::ComputeRoot;
        populate_node_stage_schedules_and_scopes(
            state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, {});
        init_root_tile_box(state, dag, tree, target, cpu_cfg, idx);
        return;
    }

    const auto [host_eff_bx, host_eff_by] =
        extract_effective_gpu_threads(tree.funcs[common_root_host], gpu_cfg);
    GPUCandidateConfig eff_gpu_cfg = gpu_cfg;
    eff_gpu_cfg.bx = host_eff_bx;
    eff_gpu_cfg.by = host_eff_by;

    // 1. Update-stage `RVar` / `ro` cooperative `GPUShared` slice/panel fusion (Invariant 2 + 7 + 8).
    //    On GPU, `GPUShared` barriers inside an `RVar` loop require the `RVar`'s owning `Func` to be
    //    either `ComputeRoot` or a block-level `MemoryType::Register` accumulator (never nested inside
    //    another `GPUShared` stage's `RVar` loop).
    if (innermost_block_pos >= 0 && gpu_shared_stages_ok) {
        const bool is_raw_in_wrap = (node.is_wrapper && node.producers.empty() && eff_gpu_cfg.stage_rvar_in_shared);
        RVarFusionCandidate rvar_cand = find_rvar_fusion_candidate(
            state, dag, node, read_sites, lcp, innermost_block_pos,
            outer_box_bytes, is_raw_in_wrap, gtune);
        bool rvar_host_ok = false;
        int rvar_owner_idx = common_root_host;
        if (rvar_cand.valid) {
            if (const FuncNode *rv_owner = dag.find_node(lcp[rvar_cand.lcp_pos].func_name)) {
                rvar_owner_idx = rv_owner->topo_index;
                const FuncScheduleSpec &rv_spec = tree.funcs[rv_owner->topo_index];
                rvar_host_ok = (rv_spec.placement == PlacementKind::ComputeRoot ||
                                rv_spec.memory_type == MemoryType::Register);
            }
        }
        const int rvar_birth = is_raw_in_wrap ? rvar_owner_idx : idx;
        if (rvar_cand.valid && rvar_host_ok &&
            state.can_fit_gpu_shared(common_root_host, rvar_birth, rvar_owner_idx, rvar_cand.box_bytes)) {
            if (is_raw_in_wrap && read_sites.size() == 1) {
                // Stage raw `Input<Buffer>` panel via `f.in(consumer)` ONLY when distinct threads
                // in the CTA actually share elements of the panel (`N_threads * B_1thread >= 2 * B_CTA`);
                // thread-disjoint panels (e.g., `filter(c, ...)` on a 1-warp `c`-lane CTA) get 1.0x
                // cross-thread reuse and are served faster from L1/constant cache without wasting `GPUShared`.
                const FuncNode &cnode = dag.nodes[read_sites[0].first];
                const FuncNode *anchor_node = dag.find_node(lcp[rvar_cand.lcp_pos].func_name);
                bool has_cross_thread_sharing = true;
                if (anchor_node != nullptr && eff_gpu_cfg.by <= 1 && rvar_cand.box_bytes >= 8192) {
                    std::vector<int64_t> c_tbox;
                    std::vector<bool> c_tconst;
                    compute_gpu_per_thread_consumer_box(
                        cnode, tree.funcs[cnode.topo_index], state.outer_box_of[cnode.topo_index],
                        eff_gpu_cfg, c_tbox, c_tconst);
                    std::map<std::string, int64_t> fixed_rv;
                    for (int k = 0; k <= rvar_cand.lcp_pos; ++k) {
                        if (lcp[k].func_name == cnode.name && lcp[k].is_rvar && !lcp[k].origin_rvar.empty()) {
                            fixed_rv[lcp[k].origin_rvar] = lcp[k].step_extent;
                        }
                    }
                    const std::vector<int64_t> pb_1t = compute_exact_producer_box_extents(
                        dag, node, cnode, c_tbox, fixed_rv.empty() ? nullptr : &fixed_rv);
                    const uint64_t bytes_1t = compute_box_bytes(node, pb_1t);
                    const uint64_t n_thr =
                        static_cast<uint64_t>((std::max)(1, eff_gpu_cfg.bx)) *
                        static_cast<uint64_t>((std::max)(1, eff_gpu_cfg.by));
                    has_cross_thread_sharing = (n_thr * bytes_1t >= 2ULL * rvar_cand.box_bytes);
                }
                if (anchor_node != nullptr && has_cross_thread_sharing) {
                    spec.placement = PlacementKind::ComputeInline;
                    VirtualStageSpec vn;
                    vn.kind = VirtualNodeKind::WrapEdge;
                    vn.consumer_funcs.push_back(cnode.name);
                    vn.anchor_func = anchor_node->name;
                    vn.compute_at_var = lcp[rvar_cand.lcp_pos].var_name;
                    vn.memory_type = MemoryType::GPUShared;
                    const int64_t p_e0 = !rvar_cand.box_extents.empty() ? rvar_cand.box_extents[0] : 1;
                    adapt_gpu_shared_in_threads(
                        node, target, hw, p_e0, eff_gpu_cfg.bx, eff_gpu_cfg.by,
                        vn.bx, vn.by, vn.vec_lanes);
                    vn.align_modulus = compute_coprime_stride_modulus(
                        node, rvar_cand.box_extents, /*is_gpu_shared=*/true,
                        vn.vec_lanes, hw, gtune);
                    vn.est_bytes = rvar_cand.box_bytes;
                    const FuncNode &const_ref_node =
                        (!anchor_node->root_bounds.empty() && anchor_node->root_bounds[0].is_constant) ?
                            *anchor_node :
                            dag.nodes[common_root_host];
                    try_upgrade_to_gpu_shared_async(
                        node, const_ref_node, PlacementKind::ComputeInline, rvar_cand.box_extents,
                        target, eff_gpu_cfg, gtune, vn);
                    try_attach_register_load_stage_in(
                        dag, node, cnode, tree.funcs[cnode.topo_index],
                        state.outer_box_of[cnode.topo_index], eff_gpu_cfg, gtune, vn);
                    spec.virtual_nodes.push_back(std::move(vn));
                    state.reserve_gpu_shared(common_root_host, anchor_node->topo_index, anchor_node->topo_index, rvar_cand.box_bytes);
                    return;
                }
                spec.placement = PlacementKind::ComputeInline;
                return;
            }
            spec.placement = PlacementKind::ComputeAt;
            spec.compute_at_func = lcp[rvar_cand.lcp_pos].func_name;
            spec.compute_at_var = lcp[rvar_cand.lcp_pos].var_name;
            spec.memory_type = MemoryType::GPUShared;
            if (read_sites.size() == 1 &&
                dag.nodes[read_sites[0].first].name == spec.compute_at_func) {
                bool direct_1to1_rvar = false;
                for (const EdgeFootprint &ef : dag.nodes[read_sites[0].first].incoming_edges) {
                    if (ef.producer_name == node.name && ef.binds_rvar_to_pure_dim) {
                        direct_1to1_rvar = true;
                        break;
                    }
                }
                const std::vector<std::string> p_args_rv = get_pure_storage_args(node);
                if (direct_1to1_rvar && !p_args_rv.empty() && !rvar_cand.box_extents.empty() &&
                    !node.root_bounds.empty() &&
                    rvar_cand.box_extents[0] < node.root_bounds[0].extent_est &&
                    rvar_cand.box_extents[0] <= 128) {
                    spec.bound_extents.push_back(
                        BoundExtentSpec{p_args_rv[0], static_cast<int>((std::max)(int64_t{1}, rvar_cand.box_extents[0]))});
                }
            }
            state.reserve_gpu_shared(common_root_host, idx, rvar_owner_idx, rvar_cand.box_bytes);
            state.root_host_of[idx] = common_root_host;
            state.outer_box_of[idx] = prop_outer_box;
            state.base_strip_box_of[idx] = prop_base_box;
            state.yi_box_of[idx] = rvar_cand.box_extents;
            state.rvar_box_of[idx] = rvar_cand.box_extents;
            state.rvar_scope_key_of[idx] =
                lcp[rvar_cand.lcp_pos].func_name + "." + lcp[rvar_cand.lcp_pos].var_name;
            std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + rvar_cand.lcp_pos + 1);
            populate_node_stage_schedules_and_scopes(
                state, tree, dag, trace, target, hw, cpu_cfg, eff_gpu_cfg, gtune, idx, prefix, &rvar_cand.box_extents);
            return;
        }
    }

    // 2. Law 1 & Law 2 — Block-Level `MemoryType::Register` Contraction Promotion (Checked BEFORE
    //    `GPUThread` placement so `pg_ro` stays *outside* `GPUThread` for cooperative `GPUShared` /
    //    `GPUSharedAsync` `.in()` operand panels on `cuda_mat_mul`, `conv_layer`, `depthwise_separable_conv`).
    if (innermost_block_pos >= 0 && gpu_shared_stages_ok && num_func_stages(node) >= 2 &&
        read_sites.size() == 1 && eff_gpu_cfg.rdom_strategy == RDomStrategy::RegisterAccum) {
        const FuncNode &cnode0 = dag.nodes[read_sites[0].first];
        const FuncScheduleSpec &cspec0 = tree.funcs[cnode0.topo_index];
        const int warp = (std::max)(16, hw.gpu.warp_or_simdgroup_width > 0 ?
                                            hw.gpu.warp_or_simdgroup_width :
                                            32);
        bool reuse_lane_mode = false;
        uint64_t reuse_cta_threads = static_cast<uint64_t>(warp);
        if (eff_gpu_cfg.prefer_reuse_axis && gtune.enable_reuse_matrix_axis &&
            node.preferred_reuse_lane_dim >= 0 &&
            node.root_bounds.size() >= 3 &&
            cnode0.root_bounds.size() == node.root_bounds.size() &&
            static_cast<size_t>(node.preferred_reuse_lane_dim) < prop_outer_box.size() &&
            prop_outer_box[node.preferred_reuse_lane_dim] >= 8) {
            reuse_lane_mode = true;
            StageDimsInfo cdims = extract_stage_dims(cnode0, trace, 0);
            TensorTilePlan tplan = solve_gpu_nd_contraction_plan(
                cnode0, cdims, target, hw, gpu_cfg, gtune);
            if (tplan.valid) {
                reuse_cta_threads = static_cast<uint64_t>(
                    tplan.lane_width * tplan.warp_y * tplan.warp_z);
            } else {
                reuse_lane_mode = false;
            }
            for (size_t d = 0; reuse_lane_mode && d < cnode0.root_bounds.size(); ++d) {
                if (prop_outer_box[d] > 1 &&
                    (!cnode0.root_bounds[d].is_constant ||
                     (cnode0.root_bounds[d].extent_est % prop_outer_box[d]) != 0)) {
                    reuse_lane_mode = false;
                    break;
                }
            }
        }
        const bool spatial_block_mode =
            (!reuse_lane_mode &&
             node.root_bounds.size() >= 2 &&
             prop_outer_box.size() >= 2 &&
             node.root_bounds[0].extent_est > 4 &&
             cnode0.root_bounds[0].is_constant &&
             cnode0.root_bounds[1].is_constant &&
             prop_outer_box[0] >= eff_gpu_cfg.bx &&
             prop_outer_box[1] >= eff_gpu_cfg.by &&
             (prop_outer_box[0] % (std::max)(1, eff_gpu_cfg.bx)) == 0 &&
             (prop_outer_box[1] % (std::max)(1, eff_gpu_cfg.by)) == 0 &&
             (cnode0.root_bounds[0].extent_est % prop_outer_box[0]) == 0 &&
             (cnode0.root_bounds[1].extent_est % prop_outer_box[1]) == 0);

        bool can_block_register =
            ((reuse_lane_mode || spatial_block_mode) &&
             cnode0.topo_index == common_root_host &&
             cspec0.placement == PlacementKind::ComputeRoot &&
             cnode0.root_bounds.size() == node.root_bounds.size() &&
             outgoing_edges_spatially_thread_private(dag, node) &&
             !any_outgoing_edge_has_gather(dag, node));
        if (can_block_register && !reuse_lane_mode) {
            for (size_t d = 2; d < node.root_bounds.size(); ++d) {
                if (prop_outer_box[d] > 1 && !node.root_bounds[d].is_constant) {
                    can_block_register = false;
                    break;
                }
            }
        }
        if (can_block_register) {
            for (int s = 0; s < num_func_stages(node); ++s) {
                StageDimsInfo sd = extract_stage_dims(node, trace, s);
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
            outer_box_bytes / threads_per_blk <= static_cast<uint64_t>(gtune.gpu_thread_local_max_bytes)) {
            const std::vector<std::string> p_args = get_pure_storage_args(node);
            if (p_args.size() == prop_outer_box.size()) {
                spec.placement = PlacementKind::ComputeAt;
                spec.compute_at_func = lcp[innermost_block_pos].func_name;
                spec.compute_at_var = lcp[innermost_block_pos].var_name;
                spec.memory_type = MemoryType::Register;
                for (size_t d = 0; d < p_args.size(); ++d) {
                    spec.bound_extents.push_back(
                        BoundExtentSpec{p_args[d], static_cast<int>((std::max)(int64_t{1}, prop_outer_box[d]))});
                }
                state.root_host_of[idx] = common_root_host;
                state.outer_box_of[idx] = prop_outer_box;
                state.base_strip_box_of[idx] = prop_base_box;
                state.yi_box_of[idx] = prop_outer_box;
                std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + innermost_block_pos + 1);
                populate_node_stage_schedules_and_scopes(
                    state, tree, dag, trace, target, hw, cpu_cfg, eff_gpu_cfg, gtune, idx, prefix, &prop_outer_box);
                return;
            }
        }
    }

    // 3. Per-thread (`GPUThread`) `MemoryType::Register` fusion (Law 1: Pure Byte-Capacity Residency).
    //    Fires on `InnerSubtileComputeAt`, whenever a producer is 100% thread-private (`pointwise_thread_private`
    //    with zero cross-thread stencil sharing, e.g. `Sxx`/`Syy`, `maximum`, `non_local_means_sum`, or
    //    thread-private associative reductions like `pointwise_convolved`), or when its block footprint
    //    exceeds `gpu_shared_budget`. Never promote raw-input boundary wrappers (`is_pure_input_boundary_wrapper`)
    //    into thread registers with RDom-dilated symbolic bounds; fall back to `ComputeInline` for them.
    bool has_scatter_or_seq = false;
    for (const StageAnalysis &sa_chk : node.stages) {
        if (sa_chk.has_scatter_store || sa_chk.has_sequential_self_dep) {
            has_scatter_or_seq = true;
            break;
        }
    }
    const int block_death_step = compute_gpu_shared_death_step(dag, tree, common_root_host, idx, read_sites);
    const bool is_boundary_wrap =
        is_pure_input_boundary_wrapper(dag, node, total_node_alu_ops(node), (std::max)(24, gtune.max_inlined_ast_ops / 2));
    const bool pointwise_thread_private =
        !has_scatter_or_seq &&
        !is_boundary_wrap &&
        innermost_thread_pos >= 0 &&
        lcp[innermost_thread_pos].func_name == dag.nodes[common_root_host].name &&
        node.root_bounds.size() <= dag.nodes[common_root_host].root_bounds.size() &&
        outgoing_edges_spatially_thread_private(dag, node) &&
        !any_outgoing_edge_has_gather(dag, node);
    const bool block_exceeds_shared =
        (innermost_block_pos < 0 ||
         !state.can_fit_gpu_shared(common_root_host, idx, block_death_step, outer_box_bytes) ||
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
        for (const auto &[c_idx, c_st] : read_sites) {
            const FuncNode &cnode = dag.nodes[c_idx];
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
            std::vector<int64_t> pb = compute_exact_producer_box_extents(dag, node, cnode, c_tbox);
            bool affine_same_rank = !consumer_has_nonconst_rdom &&
                                    (c_dim_const.size() >= node.root_bounds.size()) &&
                                    outgoing_edges_spatially_thread_private(dag, node);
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
             gtune.gpu_thread_local_max_recompute *
                 static_cast<double>((std::max)(uint64_t{1}, outer_box_bytes)));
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
            thread_box_bytes <= static_cast<uint64_t>(gtune.gpu_thread_local_max_bytes) &&
            thread_recompute_ok) {
            spec.placement = PlacementKind::ComputeAt;
            spec.compute_at_func = lcp[innermost_thread_pos].func_name;
            spec.compute_at_var = lcp[innermost_thread_pos].var_name;
            spec.memory_type = MemoryType::Register;
            if (!consumer_has_nonconst_rdom) {
                for (size_t d = 0; d < p_args.size(); ++d) {
                    if (thread_box[d] <= 1 || node.root_bounds[d].is_constant || cons_dim_const_all[d]) {
                        spec.bound_extents.push_back(
                            BoundExtentSpec{p_args[d], static_cast<int>((std::max)(int64_t{1}, thread_box[d]))});
                    }
                }
            }
            state.root_host_of[idx] = common_root_host;
            state.outer_box_of[idx] = prop_outer_box;
            state.base_strip_box_of[idx] = prop_base_box;
            state.yi_box_of[idx] = prop_outer_box;
            std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + innermost_thread_pos + 1);
            populate_node_stage_schedules_and_scopes(
                state, tree, dag, trace, target, hw, cpu_cfg, eff_gpu_cfg, gtune, idx, prefix, &thread_box);
            return;
        }
    }

    // 4. Block-Level `GPUShared` Tile:
    // Skip `GPUShared` for zero-cross-thread-reuse 1:1 pointwise inlineable stages (where threads
    // never share elements across the CTA), avoiding pointless shared allocations and `__syncthreads()`.
    const bool zero_cross_thread_reuse_1to1 =
        !has_scatter_or_seq && num_func_stages(node) <= 1 &&
        node.root_bounds.size() == dag.nodes[common_root_host].root_bounds.size() &&
        all_outgoing_edges_pointwise(dag, node) &&
        !any_outgoing_edge_has_gather(dag, node) &&
        max_outgoing_stencil_span(dag, node, 0) <= 1 &&
        max_outgoing_stencil_span(dag, node, 1) <= 1 &&
        can_inline_func(node) && total_node_alu_ops(node) <= gtune.max_inlined_ast_ops;
    if (zero_cross_thread_reuse_1to1 && !(node.is_wrapper && node.producers.empty())) {
        spec.placement = PlacementKind::ComputeInline;
        return;
    }
    if (innermost_block_pos >= 0 && gpu_shared_stages_ok) {
        if (!(node.is_wrapper && node.producers.empty()) &&
            state.can_fit_gpu_shared(common_root_host, idx, block_death_step, outer_box_bytes)) {
            spec.placement = PlacementKind::ComputeAt;
            spec.compute_at_func = lcp[innermost_block_pos].func_name;
            spec.compute_at_var = lcp[innermost_block_pos].var_name;
            spec.memory_type = MemoryType::GPUShared;
            state.reserve_gpu_shared(common_root_host, idx, block_death_step, outer_box_bytes);
            state.root_host_of[idx] = common_root_host;
            state.outer_box_of[idx] = prop_outer_box;
            state.base_strip_box_of[idx] = prop_base_box;
            state.yi_box_of[idx] = prop_outer_box;
            std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + innermost_block_pos + 1);
            populate_node_stage_schedules_and_scopes(
                state, tree, dag, trace, target, hw, cpu_cfg, eff_gpu_cfg, gtune, idx, prefix, &prop_outer_box);
            // When this `GPUShared` tile feeds realized consumers with an unrolled `RVar` dim-0
            // split (e.g. `depthwise_convolved -> pointwise_convolved`) or a 2D stencil window on an
            // unrolled thread tile (e.g. `Ix -> Sxx`/`output`), stage shared->register loads via
            // `Register` `WrapEdge`. Multi-consumer `ComputeAt` tiles use `f.in()` (`consumer_funcs`
            // empty) so Halide never rejects partial wrapper definitions across inlined siblings.
            if (gtune.enable_two_level_in_staging && !read_sites.empty() &&
                node.num_tuple_elements == 1 && node.root_bounds.size() <= 4) {
                std::vector<int> distinct_cons;
                std::set<int> seen_cons_idx;
                for (const auto &[c_idx_rs, _] : read_sites) {
                    if (seen_cons_idx.insert(c_idx_rs).second) {
                        distinct_cons.push_back(c_idx_rs);
                    }
                }
                for (int c_idx_rs : distinct_cons) {
                    const FuncNode &cnode = dag.nodes[c_idx_rs];
                    const FuncScheduleSpec &cspec = tree.funcs[cnode.topo_index];
                    VirtualStageSpec reg_vn;
                    reg_vn.kind = VirtualNodeKind::WrapEdge;
                    reg_vn.consumer_funcs.push_back(cnode.name);
                    reg_vn.anchor_func = lcp[innermost_block_pos].func_name;
                    reg_vn.compute_at_var = lcp[innermost_block_pos].var_name;
                    reg_vn.memory_type = MemoryType::GPUShared;
                    try_attach_register_load_stage_in(
                        dag, node, cnode, cspec, state.outer_box_of[cnode.topo_index],
                        eff_gpu_cfg, gtune, reg_vn);
                    if (reg_vn.stage_loads_in_registers && !reg_vn.reg_compute_at_var.empty()) {
                        reg_vn.memory_type = MemoryType::Register;
                        if (reg_vn.anchor_func == lcp[innermost_block_pos].func_name &&
                            reg_vn.compute_at_var == lcp[innermost_block_pos].var_name) {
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
                                const FuncNode &onode = dag.nodes[other_idx];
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
                        spec.virtual_nodes.push_back(std::move(reg_vn));
                        break;
                    }
                }
            }
            return;
        }
    }

    // If a derived input-boundary wrapper (`select(clamp(...))` over an input buffer) did not fit
    // in `GPUShared`, inline it directly into its consumer instead of launching a separate global
    // kernel; raw `ImageParam` wrappers continue to Section 4 so they can emit `WrapEdge` panels.
    if (is_boundary_wrap && !(node.is_wrapper && node.producers.empty()) && can_inline_func(node)) {
        spec.placement = PlacementKind::ComputeInline;
        return;
    }

    // 4. `ComputeRoot` global kernel (or `ComputeInline` raw `Input<Buffer>` wrapper), optionally
    //    staging stencil/contraction/sublinear-brick reads into `GPUShared`/`GPUSharedAsync` via
    //    `Func::in(consumer)` with hardware-parametric vectorized loads & coprime bank padding.
    const bool is_raw_wrap = (node.is_wrapper && node.producers.empty() && can_inline_func(node));
    spec.placement = is_raw_wrap ? PlacementKind::ComputeInline : PlacementKind::ComputeRoot;
    if (eff_gpu_cfg.stage_rvar_in_shared && innermost_block_pos >= 0 && read_sites.size() == 1 &&
        (!all_outgoing_edges_pointwise(dag, node) || is_raw_wrap) &&
        !any_outgoing_edge_has_gather(dag, node) &&
        state.can_fit_gpu_shared(common_root_host, is_raw_wrap ? read_sites[0].first : idx, block_death_step, outer_box_bytes)) {
        const FuncNode &cnode = dag.nodes[read_sites[0].first];
        const FuncNode *anchor_node = dag.find_node(lcp[innermost_block_pos].func_name);
        if (anchor_node != nullptr) {
            VirtualStageSpec vn;
            vn.kind = VirtualNodeKind::WrapEdge;
            vn.consumer_funcs.push_back(cnode.name);
            vn.anchor_func = anchor_node->name;
            vn.compute_at_var = lcp[innermost_block_pos].var_name;
            vn.memory_type = MemoryType::GPUShared;
            const int64_t p_e0 = !prop_outer_box.empty() ? prop_outer_box[0] : 1;
            adapt_gpu_shared_in_threads(
                node, target, hw, p_e0, eff_gpu_cfg.bx, eff_gpu_cfg.by,
                vn.bx, vn.by, vn.vec_lanes);
            vn.align_modulus = compute_coprime_stride_modulus(
                node, prop_outer_box, /*is_gpu_shared=*/true,
                vn.vec_lanes, hw, gtune);
            vn.est_bytes = outer_box_bytes;
            try_upgrade_to_gpu_shared_async(
                node, *anchor_node, spec.placement, prop_outer_box,
                target, eff_gpu_cfg, gtune, vn);
            try_attach_register_load_stage_in(
                dag, node, cnode, tree.funcs[cnode.topo_index],
                state.outer_box_of[cnode.topo_index], eff_gpu_cfg, gtune, vn);
            spec.virtual_nodes.push_back(std::move(vn));
            state.reserve_gpu_shared(common_root_host, is_raw_wrap ? cnode.topo_index : idx, block_death_step, outer_box_bytes);
        }
    }
    if (!is_raw_wrap) {
        populate_node_stage_schedules_and_scopes(
            state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, {});
        init_root_tile_box(state, dag, tree, target, cpu_cfg, idx);
    }
}

// Places producer `idx` along the CPU dominance lattice (`InnerSubtileComputeAt` -> `SlidingRing` ->
// `OuterTileComputeAt` -> `ComputeRoot`) under exact L1/L2 capacity and recomputation bounds.
// Mutates `tree.funcs[idx]`, stage scopes, boxes, and `state.active_l2_per_root`.
void place_producer_on_cpu_lattice(PlacementState &state,
                                   ScheduleTree &tree,
                                   const FuncGraphInfo &dag,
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
        !lcp[par_pos + 1].is_rvar &&
        lcp[par_pos + 1].annotation == LoopAnnotation::Serial &&
        lcp[par_pos + 1].var_name.find("pg_xo") != 0) {
        yi_pos = par_pos + 1;
    }
    const bool has_rvar_func_prod = node.has_nonwrapper_rvar_producer;
    for (int k = par_pos + 1; k < static_cast<int>(lcp.size()); ++k) {
        if (lcp[k].func_name != anchor_func || is_parallel_like_annotation(lcp[k].annotation)) {
            break;
        }
        if (!lcp[k].is_rvar && lcp[k].annotation == LoopAnnotation::Serial &&
            (lcp[k].var_name.find("pg_xo") == 0 ||
             (!has_rvar_func_prod && lcp[k].var_name.find("pg_do") == 0) ||
             (yi_pos >= 0 && k > yi_pos && (has_rvar_func_prod ? lcp[k].var_name.find("pg_do") != 0 : true)))) {
            xo_pos = k;
        }
    }

    // Invariant 1 (Footprint-Invariance Hoisting): if `node`'s required domain inside `par_pos`
    // equals its full `ComputeRoot` domain (`outer_box_bytes >= root_bytes_u64`) across `n_host_tasks > 1`,
    // hoist immediately above the parallel loop to `ComputeRoot`.
    uint64_t n_host_tasks = 1ULL;
    if (should_hoist_invariant_producer_to_root(
            state, dag, node, common_root_host, outer_box_bytes, nullptr, /*is_gpu=*/false, &n_host_tasks)) {
        spec.placement = PlacementKind::ComputeRoot;
        populate_node_stage_schedules_and_scopes(
            state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, {});
        init_root_tile_box(state, dag, tree, target, cpu_cfg, idx);
        return;
    }

    // 1. Update-stage `RVar` / `ro` producer slice fusion & Uniform Input Edge Staging (Invariants 2 + 7).
    const bool is_raw_cpu_in_wrap = (node.is_wrapper && node.producers.empty() && cpu_cfg.rvar_chunk > 0);
    RVarFusionCandidate rvar_cand = find_rvar_fusion_candidate(
        state, dag, node, read_sites, lcp, par_pos,
        outer_box_bytes, is_raw_cpu_in_wrap, gtune);
    if (rvar_cand.valid &&
        state.active_l2_per_root[common_root_host] + rvar_cand.box_bytes <= state.budgets.l2_budget) {
        if (is_raw_cpu_in_wrap && read_sites.size() == 1 &&
            rvar_cand.box_bytes <= state.budgets.stack_budget) {
            const FuncNode &cnode = dag.nodes[read_sites[0].first];
            if (cnode.name == lcp[rvar_cand.lcp_pos].func_name) {
                spec.placement = PlacementKind::ComputeInline;
                VirtualStageSpec vn;
                vn.kind = VirtualNodeKind::WrapEdge;
                vn.consumer_funcs.push_back(cnode.name);
                vn.anchor_func = cnode.name;
                vn.compute_at_var = lcp[rvar_cand.lcp_pos].var_name;
                vn.memory_type = MemoryType::Stack;
                vn.hoist_storage = false;
                vn.vec_lanes = natural_vector_lanes(node, target, hw);
                vn.align_modulus = compute_coprime_stride_modulus(
                    node, rvar_cand.box_extents, /*is_gpu_shared=*/false,
                    vn.vec_lanes, hw, gtune);
                vn.est_bytes = rvar_cand.box_bytes;
                spec.virtual_nodes.push_back(std::move(vn));
                return;
            }
        }
        spec.placement = PlacementKind::ComputeAt;
        spec.compute_at_func = lcp[rvar_cand.lcp_pos].func_name;
        spec.compute_at_var = lcp[rvar_cand.lcp_pos].var_name;
        spec.memory_type = (rvar_cand.box_bytes <= state.budgets.stack_budget) ?
                               MemoryType::Stack :
                               MemoryType::Auto;
        spec.hoist_storage = (spec.memory_type != MemoryType::Stack);
        if (spec.memory_type == MemoryType::Stack &&
            read_sites.size() == 1 &&
            dag.nodes[read_sites[0].first].name == spec.compute_at_func) {
            bool direct_1to1_rvar = false;
            for (const EdgeFootprint &ef : dag.nodes[read_sites[0].first].incoming_edges) {
                if (ef.producer_name == node.name && ef.binds_rvar_to_pure_dim) {
                    direct_1to1_rvar = true;
                    break;
                }
            }
            const std::vector<std::string> p_args_rv = get_pure_storage_args(node);
            if (direct_1to1_rvar && !p_args_rv.empty() && !rvar_cand.box_extents.empty() &&
                !node.root_bounds.empty() &&
                rvar_cand.box_extents[0] < node.root_bounds[0].extent_est &&
                rvar_cand.box_extents[0] <= 128) {
                spec.bound_extents.push_back(
                    BoundExtentSpec{p_args_rv[0], static_cast<int>((std::max)(int64_t{1}, rvar_cand.box_extents[0]))});
            }
        }
        state.active_l2_per_root[common_root_host] += rvar_cand.box_bytes;
        state.root_host_of[idx] = common_root_host;
        state.outer_box_of[idx] = prop_outer_box;
        state.base_strip_box_of[idx] = prop_base_box;
        state.yi_box_of[idx] = rvar_cand.box_extents;
        state.rvar_box_of[idx] = rvar_cand.box_extents;
        state.rvar_scope_key_of[idx] =
            lcp[rvar_cand.lcp_pos].func_name + "." + lcp[rvar_cand.lcp_pos].var_name;
        std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + rvar_cand.lcp_pos + 1);
        populate_node_stage_schedules_and_scopes(
            state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, prefix, &rvar_cand.box_extents);
        return;
    }

    // Compute exact transitive cold-start row span `yi_prod_box` from `state.yi_box_of` so ring
    // folding reflects cumulative multi-stage stencil warm-up (`1 + sum_halo_y`) rather than single-edge span.
    std::vector<int64_t> yi_prod_box(node.root_bounds.size(), 1);
    for (const auto &[c_idx, _] : read_sites) {
        std::vector<int64_t> yi_cbox = !state.yi_box_of[c_idx].empty() ?
                                           state.yi_box_of[c_idx] :
                                           state.outer_box_of[c_idx];
        auto pb = compute_exact_producer_box_extents(dag, node, dag.nodes[c_idx], yi_cbox);
        for (size_t d = 0; d < yi_prod_box.size() && d < pb.size(); ++d) {
            yi_prod_box[d] = (std::max)(yi_prod_box[d], pb[d]);
        }
    }
    const uint64_t yi_row_bytes = compute_box_bytes(node, yi_prod_box);

    // Law 1 (Memory Placement & Staging Law — Zero Stage-Count Gate on Sliding & Subtile Fusion):
    // Halide's `SlidingWindow` pass supports multi-stage functions whenever no update stage scatters
    // or carries a sequential self-dependency along the sliding axis (`SlidingWindow.cpp`).
    bool has_stage_slide_hazard = false;
    for (const StageAnalysis &sa_chk : node.stages) {
        if (sa_chk.has_scatter_store || sa_chk.has_sequential_self_dep) {
            has_stage_slide_hazard = true;
            break;
        }
    }
    const bool can_slide_func = !has_stage_slide_hazard && !is_extern_func(node);
    const uint64_t yi_trips = (yi_pos > par_pos && yi_pos < static_cast<int>(lcp.size())) ?
                                  static_cast<uint64_t>((std::max)(int64_t{1}, lcp[yi_pos].trip_count_est)) :
                                  uint64_t{1};
    const bool zero_spatial_halo =
        (max_outgoing_stencil_span(dag, node, 0) <= 1 &&
         max_outgoing_stencil_span(dag, node, 1) <= 1);
    const bool work_conserving_multistage =
        (read_sites.size() == 1 && !any_outgoing_edge_has_gather(dag, node) &&
         (zero_spatial_halo ||
          (yi_row_bytes < outer_box_bytes &&
           static_cast<double>(yi_trips) * static_cast<double>(yi_row_bytes) <=
               gtune.rvar_fusion_max_recompute_ratio *
                   static_cast<double>((std::max)(uint64_t{1}, outer_box_bytes)))));
    const bool can_subtile_func = (num_func_stages(node) <= 1) ||
                                  (read_sites.size() == 1 && all_outgoing_edges_pointwise(dag, node)) ||
                                  work_conserving_multistage;

    const uint64_t root_bytes_u64 = static_cast<uint64_t>((std::max)(int64_t{1}, node.estimated_root_bytes));
    const uint64_t total_tiled_bytes =
        (n_host_tasks > (std::numeric_limits<uint64_t>::max)() / (std::max)(uint64_t{1}, outer_box_bytes)) ?
            (std::numeric_limits<uint64_t>::max)() :
            (n_host_tasks * outer_box_bytes);
    const double tiled_to_root_ratio =
        static_cast<double>(total_tiled_bytes) / static_cast<double>((std::max)(uint64_t{1}, root_bytes_u64));
    const bool coarse_recompute_excess =
        (node.estimated_root_points >= gtune.coarse_recompute_min_points &&
         ((num_func_stages(node) > 1 && tiled_to_root_ratio > gtune.coarse_recompute_multistage_ratio) ||
          (alu_ops >= gtune.coarse_recompute_heavy_alu_ops && tiled_to_root_ratio > gtune.coarse_recompute_heavy_ratio) ||
          tiled_to_root_ratio > gtune.coarse_recompute_max_ratio));

    const FuncTraceSummary *ts = find_trace_summary(trace, node.name);
    const bool non_monotonic = ts && ts->has_non_monotonic_access;
    const int64_t max_span_y = max_outgoing_stencil_span(dag, node, 1);
    std::vector<int64_t> ring_box = prop_outer_box;
    std::vector<int64_t> steady_ring_box = prop_outer_box;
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
        const int natural_v = natural_vector_lanes(node, target, hw);
        const FuncScheduleSpec &host_spec = tree.funcs[common_root_host];
        std::vector<int64_t> xo_cons_box(dag.nodes[common_root_host].root_bounds.size(), 1);
        if (!host_spec.tile_extents.empty()) {
            for (size_t d = 0; d < xo_cons_box.size() && d < host_spec.tile_extents.size(); ++d) {
                xo_cons_box[d] = (std::max)(int64_t{1}, static_cast<int64_t>(host_spec.tile_extents[d]));
            }
            bool do_is_inner_to_xo = false;
            for (size_t j = static_cast<size_t>(xo_pos) + 1; j < lcp.size(); ++j) {
                if (lcp[j].func_name == anchor_func && lcp[j].var_name.find("pg_do") == 0) {
                    do_is_inner_to_xo = true;
                    break;
                }
            }
            if (do_is_inner_to_xo && !xo_cons_box.empty()) {
                xo_cons_box[0] = (std::max)(xo_cons_box[0], dag.nodes[common_root_host].root_bounds[0].extent_est);
            }
        } else {
            if (!xo_cons_box.empty()) {
                xo_cons_box[0] = (std::max)(8, natural_v * (std::max)(1, cpu_cfg.unroll_x));
            }
            if (xo_cons_box.size() >= 2 && cpu_cfg.unroll_y > 1) {
                xo_cons_box[1] = cpu_cfg.unroll_y;
            }
            if (xo_cons_box.size() >= 3 && cpu_cfg.unroll_c > 1) {
                xo_cons_box[2] = cpu_cfg.unroll_c;
            }
        }
        for (const auto &[c_idx, _] : read_sites) {
            auto pb = compute_exact_producer_box_extents(dag, node, dag.nodes[c_idx], xo_cons_box);
            for (size_t d = 0; d < xo_prod_box.size() && d < pb.size(); ++d) {
                xo_prod_box[d] = (std::max)(xo_prod_box[d], pb[d]);
            }
        }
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
    const uint64_t enclose_above_xo_bytes = (yi_pos > par_pos) ? yi_row_bytes : outer_box_bytes;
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
            spec.compute_at_var = lcp[xo_pos].var_name;
            spec.memory_type = MemoryType::Stack;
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
        state.yi_box_of[idx] = xo_prod_box;
        std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + xo_pos + 1);
        populate_node_stage_schedules_and_scopes(
            state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, prefix, &xo_prod_box);
        return;
    }

    const bool has_vertical_overlap =
        (can_slide_func && yi_prod_box.size() >= 2 &&
         (yi_prod_box[1] >= 2 || max_span_y >= 2));
    const uint64_t eff_yi_l2_bytes = has_vertical_overlap ? ring_bytes : yi_row_bytes;
    const uint64_t eff_yi_l1_bytes = has_vertical_overlap ? steady_ring_l1_bytes : yi_row_bytes;
    const bool zero_halo_multistage_stack =
        (zero_spatial_halo && num_func_stages(node) >= 4 && read_sites.size() == 1 &&
         !any_outgoing_edge_has_gather(dag, node) && yi_row_bytes <= state.budgets.stack_budget);
    const bool sliding_fits_segment =
        ((eff_yi_l2_bytes < outer_box_bytes || zero_halo_multistage_stack) &&
         state.active_l2_per_root[common_root_host] + eff_yi_l2_bytes <= state.budgets.l2_budget &&
         (state.active_sliding_l1_per_root[common_root_host] == 0 ||
          state.active_sliding_l1_per_root[common_root_host] + eff_yi_l1_bytes <=
              state.budgets.sliding_l1_segment_budget));

    if (want_sliding && yi_pos > par_pos && !non_monotonic && sliding_fits_segment) {
        if (!has_vertical_overlap) {
            // Law 4 (Ring Overlap Law): when adjacent `yi` iterations have zero overlap
            // (`yi_prod_box[1] <= 1`, e.g., horizontal stencils `blur_x`, `Ix`/`Iy`, `corrected`,
            // `blended`), Halide's `SlidingWindow` is a no-op (`min_req >= prev_max + 1`), so
            // `ComputeAt(yi)` allocates 1 L1-resident scanline instead of `tile_y` unfolded rows.
            spec.placement = PlacementKind::ComputeAt;
            spec.compute_at_func = anchor_func;
            spec.compute_at_var = lcp[yi_pos].var_name;
            if (yi_row_bytes <= state.budgets.stack_budget) {
                spec.memory_type = MemoryType::Stack;
            } else {
                spec.memory_type = MemoryType::Auto;
                spec.hoist_storage = true;
            }
        } else {
            spec.placement = PlacementKind::StoreAtComputeAt;
            spec.store_at_func = anchor_func;
            spec.store_at_var = lcp[par_pos].var_name;
            spec.compute_at_func = anchor_func;
            spec.compute_at_var = lcp[yi_pos].var_name;
            spec.hoist_storage = true;
        }

        bool has_downsample_out = false;
        for (const std::string &cname : node.consumers) {
            if (const FuncNode *cn = dag.find_node(cname)) {
                for (const EdgeFootprint &ef : cn->incoming_edges) {
                    if (ef.producer_name == node.name && ef.is_downsample) {
                        has_downsample_out = true;
                        break;
                    }
                }
            }
        }

        // Fold monotonic sliding rings (including multi-octave upsampling pyramids `outGPyramid`,
        // `interpolated`, and multi-stage stencil chains) whenever `yi_prod_box[1] <= 128`.
        if (can_slide_func &&
            cpu_cfg.enable_explicit_fold &&
            !node.is_wrapper &&
            !has_downsample_out &&
            num_func_stages(node) <= 2 &&
            read_sites.size() <= 2) {
            std::vector<std::string> p_args = get_pure_storage_args(node);
            if (p_args.size() >= 2 && cpu_cfg.tile_y >= 4) {
                int64_t y_ext = node.root_bounds.size() > 1 ? node.root_bounds[1].extent_est : 0;
                int64_t y_safe = node.root_bounds.size() > 1 ?
                                     min_safe_extent_for_dim(node, trace, node.root_bounds[1]) :
                                     0;
                const int explicit_fold_k = next_power_of_two_int(
                    (std::max)(yi_prod_box[1], max_span_y) + 1);
                if (yi_prod_box[1] >= 2 && yi_prod_box[1] <= 128 &&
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

        state.active_l2_per_root[common_root_host] += eff_yi_l2_bytes;
        state.active_sliding_l1_per_root[common_root_host] += eff_yi_l1_bytes;
        state.root_host_of[idx] = common_root_host;
        state.outer_box_of[idx] = prop_outer_box;
        state.base_strip_box_of[idx] = prop_base_box;
        state.yi_box_of[idx] = yi_prod_box;
        std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + yi_pos + 1);
        populate_node_stage_schedules_and_scopes(
            state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, prefix, &yi_prod_box);
        return;
    }

    const bool tile_fits_segment =
        (state.active_l2_per_root[common_root_host] + outer_box_bytes <= state.budgets.l2_budget &&
         (!want_sliding || state.active_sliding_l1_per_root[common_root_host] == 0));

    if (!coarse_recompute_excess && tile_fits_segment && outer_box_bytes <= root_bytes_u64) {
        spec.placement = PlacementKind::ComputeAt;
        spec.compute_at_func = anchor_func;
        spec.compute_at_var = lcp[par_pos].var_name;
        spec.memory_type = MemoryType::Auto;
        if (outer_box_bytes > state.budgets.stack_budget) {
            spec.hoist_storage = true;
        }
        state.active_l2_per_root[common_root_host] += outer_box_bytes;
        state.root_host_of[idx] = common_root_host;
        state.outer_box_of[idx] = prop_outer_box;
        state.base_strip_box_of[idx] = prop_base_box;
        state.yi_box_of[idx] = prop_outer_box;
        std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + par_pos + 1);
        populate_node_stage_schedules_and_scopes(
            state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, prefix, &prop_outer_box);
        return;
    }

    // L1/L2 segment capacity saturated: checkpoint at `ComputeRoot` to start a fresh upstream segment.
    spec.placement = PlacementKind::ComputeRoot;
    populate_node_stage_schedules_and_scopes(
        state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, {});
    init_root_tile_box(state, dag, tree, target, cpu_cfg, idx);
}

// Configures `storage_order` (for gather-read LUTs/grids) and SIMD row alignment on
// internal materialized buffers. Mutates `spec.storage_order`, `spec.align_dim_var`,
// and `spec.align_modulus`.
void configure_internal_storage_layout(const PlacementState &state,
                                       int idx,
                                       FuncScheduleSpec &spec,
                                       const FuncNode &node,
                                       const Target &target,
                                       const HardwareProfile &hw,
                                       const CPUCandidateConfig &cpu_cfg,
                                       const GrammarTuningConfig &gtune,
                                       bool gather_out) {
    if (node.is_output || is_extern_func(node) || spec.placement == PlacementKind::ComputeInline) {
        return;
    }

    std::vector<std::string> p_args = get_pure_storage_args(node);
    if (p_args.size() < 2) {
        return;
    }

    // Extension 1: When `prefer_reuse_axis` selects a non-zero pure axis `d*` as the SIMD vector
    // axis on an internal allocation (e.g. `conv(x, y, c, n)` vectorized along `c`), permute `d*`
    // first in memory so both Stage 0 initialization and Stage 1 FMA updates execute unit-stride.
    if (!target.has_gpu_feature() && cpu_cfg.prefer_reuse_axis && gtune.enable_reuse_matrix_axis &&
        node.preferred_reuse_lane_dim >= 1 &&
        static_cast<size_t>(node.preferred_reuse_lane_dim) < p_args.size() &&
        spec.storage_order.empty()) {
        spec.storage_order.push_back(p_args[node.preferred_reuse_lane_dim]);
        for (size_t i = 0; i < p_args.size(); ++i) {
            if (static_cast<int>(i) != node.preferred_reuse_lane_dim) {
                spec.storage_order.push_back(p_args[i]);
            }
        }
    }

    // Reorder storage only for data-dependent trilinear/LUT gathers so neighboring taps share
    // cache lines; reordering planar stages vectorized along `x` would turn unit-stride SIMD
    // into strided gathers/scatters.
    if (spec.storage_order.empty() && gather_out && p_args.size() >= 3 &&
        node.root_bounds.size() == p_args.size()) {
        std::vector<int> small_dims;
        std::vector<int> spatial_dims;
        for (int i = 0; i < static_cast<int>(p_args.size()); ++i) {
            if (node.root_bounds[i].extent_est <= gtune.gather_reorder_max_small_extent) {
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
        if (spec.memory_type == MemoryType::GPUShared &&
            idx >= 0 && static_cast<size_t>(idx) < state.outer_box_of.size() &&
            !state.outer_box_of[idx].empty()) {
            const std::string &inner_s = spec.storage_order.empty() ? p_args[0] : spec.storage_order[0];
            const int pad_mod = compute_coprime_stride_modulus(
                node, state.outer_box_of[idx], /*is_gpu_shared=*/true, 1, hw, gtune);
            if (pad_mod > 0) {
                spec.align_dim_var = inner_s;
                spec.align_modulus = pad_mod;
            }
        }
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
        const std::vector<int64_t> *active_box =
            (spec.placement != PlacementKind::ComputeRoot &&
             idx >= 0 && static_cast<size_t>(idx) < state.yi_box_of.size() &&
             !state.yi_box_of[idx].empty()) ?
                &state.yi_box_of[idx] :
                nullptr;
        spec.align_modulus = (active_box != nullptr && spec.storage_order.empty()) ?
                                 compute_coprime_stride_modulus(
                                     node, *active_box, /*is_gpu_shared=*/false, v_lanes, hw, gtune) :
                                 v_lanes;
    }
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
                                       const FuncGraphInfo &dag,
                                       const FuncNode &node,
                                       int idx,
                                       int64_t alu_ops,
                                       bool gather_out,
                                       const Target &target,
                                       const HardwareProfile &hw,
                                       const GPUCandidateConfig &gpu_cfg,
                                       const GrammarTuningConfig &gtune,
                                       std::vector<std::pair<int, int>> &read_sites) {
    if (gather_out || num_func_stages(node) != 1 || is_extern_func(node) ||
        gtune.clone_in_max_consumers < 2 || state.lattice_level == DominanceLatticeLevel::AllRoot) {
        return false;
    }

    std::vector<int> unique_cons;
    for (const auto &[c_idx, _] : read_sites) {
        if (std::find(unique_cons.begin(), unique_cons.end(), c_idx) == unique_cons.end()) {
            unique_cons.push_back(c_idx);
        }
    }
    const size_t m = unique_cons.size();
    if (m < 2 || static_cast<int>(m) > gtune.clone_in_max_consumers) {
        return false;
    }

    const double ridge = (std::max)(1.0, hw.memory_system.ridge_point_flops_per_byte);
    const double lhs_flops = static_cast<double>(m - 1) * static_cast<double>((std::max)(int64_t{1}, alu_ops));
    const double rhs_dram_equiv = ridge * static_cast<double>(m + 1) *
                                  static_cast<double>((std::max)(1, node.bytes_per_point));
    if (lhs_flops >= rhs_dram_equiv) {
        return false;
    }

    const bool is_gpu = target.has_gpu_feature();
    const uint64_t root_bytes = static_cast<uint64_t>((std::max)(int64_t{1}, node.estimated_root_bytes));
    std::vector<VirtualStageSpec> clones;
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
        if (anchor_pos < 0 || cpath[anchor_pos].func_name != dag.nodes[c_idx].name) {
            return false;
        }
        const std::vector<int64_t> c_box =
            compute_exact_producer_box_extents(dag, node, dag.nodes[c_idx], state.outer_box_of[c_idx]);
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
        uint64_t tasks = 1ULL;
        const FuncNode &rnode = dag.nodes[rh];
        for (size_t d = 0; d < rnode.root_bounds.size() && d < state.base_strip_box_of[rh].size(); ++d) {
            const int64_t fd = (std::max)(int64_t{1}, rnode.root_bounds[d].extent_est);
            const int64_t td = (std::max)(int64_t{1}, state.base_strip_box_of[rh][d]);
            tasks *= static_cast<uint64_t>((fd + td - 1) / td);
        }
        if (static_cast<double>(tasks) * static_cast<double>(c_bytes) >
            gtune.clone_in_max_recompute_ratio * static_cast<double>(root_bytes)) {
            return false;
        }
        if (j >= 1) {
            // Find the direct AST caller of `node` whose `ComputeInline` chain reaches `c_idx`.
            std::string direct_caller;
            for (const std::string &dc : node.consumers) {
                const FuncNode *dcn = dag.find_node(dc);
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
                    for (const std::string &nx : dag.nodes[cur].consumers) {
                        if (const FuncNode *nxn = dag.find_node(nx)) {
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
            VirtualStageSpec ci;
            ci.kind = VirtualNodeKind::SplitCone;
            ci.consumer_funcs.push_back(std::move(direct_caller));
            ci.anchor_func = dag.nodes[c_idx].name;
            ci.compute_at_var = cpath[anchor_pos].var_name;
            ci.memory_type = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
            ci.hoist_storage = (!is_gpu && c_bytes > state.budgets.stack_budget);
            ci.vec_lanes = is_gpu ? 1 : natural_vector_lanes(node, target, hw);
            ci.bx = gpu_cfg.bx;
            ci.by = gpu_cfg.by;
            clones.push_back(std::move(ci));
        }
    }

    for (VirtualStageSpec &vn : clones) {
        tree.funcs[idx].virtual_nodes.push_back(std::move(vn));
    }
    read_sites = collect_effective_read_sites(dag, tree, idx);
    return !read_sites.empty();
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
    state.yi_box_of.resize(num_nodes);
    state.rvar_box_of.resize(num_nodes);
    state.rvar_scope_key_of.assign(num_nodes, "");
    state.active_l2_per_root.assign(num_nodes, 0);
    state.active_sliding_l1_per_root.assign(num_nodes, 0);
    state.active_shared_per_root.assign(num_nodes, 0);
    state.live_shared_steps_per_root.resize(num_nodes);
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

            // Module 1 (`ScheduleGraph::SelfWrapRoot`): Privatize per-row/per-slice scatter/histogram
            // accumulations (`hist_rows`, `histogram`) into L1 `Stack` (CPU) or `GPUShared` (GPU)
            // via `f.in()`, flushing coalesced vectors once to DRAM.
            const bool want_self_wrap =
                !node.is_output && !is_extern_func(node) && node.num_tuple_elements == 1 &&
                node.root_bounds.size() >= 2 &&
                (target.has_gpu_feature() ? gpu_cfg.self_wrap_scatter : cpu_cfg.self_wrap_scatter);
            if (want_self_wrap) {
                bool is_scatter_fn = false;
                for (const StageAnalysis &sa_chk : node.stages) {
                    if (sa_chk.has_scatter_store) {
                        is_scatter_fn = true;
                        break;
                    }
                }
                if (is_scatter_fn) {
                    int scatter_dim = 0;
                    bool dims01_pure = false;
                    if (node.func.get_contents().defined() && node.func.has_pure_definition() &&
                        !node.func.updates().empty()) {
                        const std::vector<std::string> &pargs = node.func.args();
                        const std::vector<Expr> &uargs = node.func.updates()[0].args();
                        if (pargs.size() >= 3 && uargs.size() >= pargs.size()) {
                            auto is_pure_var = [&](size_t d) {
                                const Variable *v = uargs[d].as<Variable>();
                                return v != nullptr && v->name == pargs[d] && !v->reduction_domain.defined();
                            };
                            dims01_pure = is_pure_var(0) && is_pure_var(1);
                            for (size_t d = 0; d < pargs.size(); ++d) {
                                if (!is_pure_var(d)) {
                                    scatter_dim = static_cast<int>(d);
                                    break;
                                }
                            }
                        }
                    }

                    const uint64_t cap_b = target.has_gpu_feature() ?
                                               state.budgets.gpu_shared_budget :
                                               state.budgets.stack_budget;
                    if (target.has_gpu_feature() && dims01_pure && scatter_dim >= 2 &&
                        node.root_bounds.size() >= 3) {
                        // Spatially-pure multi-D scatter (`histogram(x, y, zi, c)`): privatize an
                        // `x_tile x 1` tile of `(z, c)` cells in `GPUShared` via `SelfWrapRoot` so
                        // `atomic()` hits shared memory while keeping `(x, y, z, c)` DRAM coalesced.
                        const int64_t b0 = (std::max)(int64_t{1}, node.root_bounds[0].extent_est);
                        const int64_t b1 = (std::max)(int64_t{1}, node.root_bounds[1].extent_est);
                        const uint64_t cell_bytes = static_cast<uint64_t>(
                            (node.estimated_root_bytes + b0 * b1 - 1) / (b0 * b1));
                        const int x_tile = (b0 >= 16 && (b0 % 4) == 0 && cell_bytes * 4 <= cap_b / 2) ? 4 : 1;
                        const uint64_t tile_bytes = cell_bytes * static_cast<uint64_t>(x_tile);
                        if (cell_bytes > 0 && tile_bytes <= cap_b / 2 && b0 * b1 >= 64) {
                            VirtualStageSpec vn;
                            vn.kind = VirtualNodeKind::SelfWrapRoot;
                            vn.consumer_funcs = node.consumers;
                            vn.memory_type = MemoryType::GPUShared;
                            vn.bx = 16;
                            vn.by = 1;
                            vn.vec_lanes = 1;
                            vn.reg_unroll_x = scatter_dim;
                            vn.reg_unroll_y = x_tile;
                            vn.est_bytes = tile_bytes;

                            if (!spec.stages.empty()) {
                                StageScheduleSpec &p_st = spec.stages[0];
                                p_st.splits.clear();
                                p_st.reorder_vars.clear();
                                p_st.bindings.clear();
                                p_st.fuses.clear();
                                std::set<std::string> sw_used;
                                for (const DimBound &db : node.root_bounds) {
                                    sw_used.insert(db.var);
                                }
                                const std::string p_xo = make_unique_var("pg_sw_pxo", sw_used);
                                const std::string p_xi = make_unique_var("pg_sw_pxi", sw_used);
                                p_st.splits.push_back(SplitDirective{
                                    node.root_bounds[0].var, p_xo, p_xi, x_tile, TailStrategy::GuardWithIf, false});
                                const std::string p_zo = make_unique_var("pg_sw_pzo", sw_used);
                                const std::string p_zi = make_unique_var("pg_sw_pzi", sw_used);
                                p_st.splits.push_back(SplitDirective{
                                    node.root_bounds[scatter_dim].var, p_zo, p_zi, vn.bx, TailStrategy::GuardWithIf, false});
                                std::string p_co;
                                std::string p_ci;
                                if (node.root_bounds.size() >= 4 &&
                                    node.root_bounds.back().extent_est >= 2 &&
                                    node.root_bounds.back().extent_est <= 4 &&
                                    scatter_dim != static_cast<int>(node.root_bounds.size()) - 1) {
                                    const int c_ext = static_cast<int>(node.root_bounds.back().extent_est);
                                    p_co = make_unique_var("pg_sw_pco", sw_used);
                                    p_ci = make_unique_var("pg_sw_pci", sw_used);
                                    p_st.splits.push_back(SplitDirective{
                                        node.root_bounds.back().var, p_co, p_ci, c_ext, TailStrategy::GuardWithIf, false});
                                    p_st.bindings.push_back(LoopBinding{p_ci, LoopAnnotation::Unroll, false});
                                }
                                if (!p_ci.empty()) {
                                    p_st.reorder_vars.push_back(p_ci);
                                }
                                p_st.reorder_vars.push_back(p_xi);
                                p_st.reorder_vars.push_back(p_zi);
                                p_st.reorder_vars.push_back(p_zo);
                                if (!p_co.empty()) {
                                    p_st.reorder_vars.push_back(p_co);
                                }
                                p_st.reorder_vars.push_back(p_xo);
                                for (size_t d = 1; d < node.root_bounds.size(); ++d) {
                                    if (static_cast<int>(d) == scatter_dim ||
                                        (!p_ci.empty() && d + 1 == node.root_bounds.size())) {
                                        continue;
                                    }
                                    p_st.reorder_vars.push_back(node.root_bounds[d].var);
                                }
                                p_st.bindings.push_back(LoopBinding{p_xi, LoopAnnotation::GPUThread, false});
                                p_st.bindings.push_back(LoopBinding{p_zi, LoopAnnotation::GPUThread, false});
                            }
                            for (size_t si = 1; si < spec.stages.size(); ++si) {
                                StageScheduleSpec &u_st = spec.stages[si];
                                for (SplitDirective &sp : u_st.splits) {
                                    if (!sp.is_rvar && sp.old_var == node.root_bounds[0].var) {
                                        sp.factor = (std::min)(sp.factor, x_tile);
                                    }
                                }
                                for (LoopBinding &lb : u_st.bindings) {
                                    if (lb.annotation == LoopAnnotation::GPUBlock ||
                                        lb.annotation == LoopAnnotation::Parallel) {
                                        lb.annotation = LoopAnnotation::Serial;
                                    }
                                }
                            }
                            spec.virtual_nodes.push_back(std::move(vn));
                        }
                    } else {
                        const int64_t outer_slices = (std::max)(int64_t{1}, node.root_bounds.back().extent_est);
                        const uint64_t slice_bytes = static_cast<uint64_t>(
                            (node.estimated_root_bytes + outer_slices - 1) / outer_slices);
                        if (slice_bytes > 0 && slice_bytes <= cap_b && outer_slices >= 8) {
                            VirtualStageSpec vn;
                            vn.kind = VirtualNodeKind::SelfWrapRoot;
                            vn.consumer_funcs = node.consumers;
                            vn.memory_type = target.has_gpu_feature() ? MemoryType::GPUShared : MemoryType::Stack;
                            vn.bx = target.has_gpu_feature() ? 64 : 1;
                            vn.by = target.has_gpu_feature() ? 1 : 4;
                            vn.vec_lanes = target.has_gpu_feature() ?
                                               compute_gpu_vector_load_lanes(
                                                   node, target, hw, node.root_bounds[0].extent_est, 64) :
                                               natural_vector_lanes(node, target, hw);
                            vn.est_bytes = slice_bytes;
                            // Strip outer `.parallel()` / `GPUBlock` annotations from `spec.stages` because
                            // `SelfWrapRoot` nests `f` inside `wrap`'s outer parallel/threadblock loop.
                            // On GPU, align pure init and scatter update thread counts with `vn.bx` (`64`)
                            // so zero-init, shared atomics, and DRAM flush share one uniform CTA width.
                            if (target.has_gpu_feature()) {
                                if (!spec.stages.empty() && !node.root_bounds.empty()) {
                                    StageScheduleSpec &p_st = spec.stages[0];
                                    p_st.splits.clear();
                                    p_st.reorder_vars.clear();
                                    p_st.bindings.clear();
                                    p_st.fuses.clear();
                                    std::set<std::string> sw_used;
                                    for (const DimBound &db : node.root_bounds) {
                                        sw_used.insert(db.var);
                                    }
                                    const std::string p_xo = make_unique_var("pg_sw_pxo", sw_used);
                                    const std::string p_xi = make_unique_var("pg_sw_pxi", sw_used);
                                    p_st.splits.push_back(SplitDirective{
                                        node.root_bounds[0].var, p_xo, p_xi, vn.bx, TailStrategy::GuardWithIf, false});
                                    p_st.reorder_vars.push_back(p_xi);
                                    p_st.reorder_vars.push_back(p_xo);
                                    for (size_t d = 1; d < node.root_bounds.size(); ++d) {
                                        p_st.reorder_vars.push_back(node.root_bounds[d].var);
                                    }
                                    p_st.bindings.push_back(LoopBinding{p_xi, LoopAnnotation::GPUThread, false});
                                    if (node.root_bounds[0].extent_est <= vn.bx * 4) {
                                        p_st.bindings.push_back(LoopBinding{p_xo, LoopAnnotation::Unroll, false});
                                    }
                                }
                                for (size_t si = 1; si < spec.stages.size(); ++si) {
                                    StageScheduleSpec &u_st = spec.stages[si];
                                    for (LoopBinding &lb : u_st.bindings) {
                                        if (lb.annotation == LoopAnnotation::GPUBlock ||
                                            lb.annotation == LoopAnnotation::Parallel) {
                                            lb.annotation = LoopAnnotation::Serial;
                                        } else if (lb.annotation == LoopAnnotation::GPULane) {
                                            lb.annotation = LoopAnnotation::GPUThread;
                                            for (SplitDirective &sp : u_st.splits) {
                                                if (sp.inner_var == lb.var && sp.is_rvar) {
                                                    sp.factor = vn.bx;
                                                }
                                            }
                                        }
                                    }
                                }
                            } else {
                                for (StageScheduleSpec &inner_st : spec.stages) {
                                    for (SplitDirective &sp : inner_st.splits) {
                                        if (!sp.is_rvar && !node.root_bounds.empty() &&
                                            sp.old_var == node.root_bounds.back().var) {
                                            sp.factor = (std::max)(1, vn.by);
                                        }
                                    }
                                    for (LoopBinding &lb : inner_st.bindings) {
                                        if (lb.annotation == LoopAnnotation::Parallel ||
                                            lb.annotation == LoopAnnotation::GPUBlock) {
                                            lb.annotation = LoopAnnotation::Serial;
                                        }
                                    }
                                }
                            }
                            spec.virtual_nodes.push_back(std::move(vn));
                        }
                    }
                }
            }
            continue;
        }

        const int64_t alu_ops = total_node_alu_ops(node);
        const bool gather_out = any_outgoing_edge_has_gather(dag, node);
        std::vector<std::pair<int, int>> read_sites = collect_effective_read_sites(dag, tree, idx);

        int64_t added_ast_ops = 0;
        if (should_inline_producer(
                state, dag, node, read_sites, alu_ops, gather_out, target, cpu_cfg, gpu_cfg, gtune, &added_ast_ops)) {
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

        if (has_external_consumer &&
            try_split_disjoint_consumer_cones(
                state, tree, dag, node, idx, alu_ops, gather_out, target, hw, gpu_cfg, gtune, read_sites)) {
            has_external_consumer = false;
        }

        if (has_external_consumer || state.lattice_level == DominanceLatticeLevel::AllRoot || read_sites.empty()) {
            spec.placement = PlacementKind::ComputeRoot;
            populate_node_stage_schedules_and_scopes(
                state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, {});
            init_root_tile_box(state, dag, tree, target, cpu_cfg, idx);
            continue;
        }

        // Compute Lowest Common Ancestor loop path across all effective consumer read sites.
        auto compute_lca_for_sites = [&](std::vector<ScopeEntry> &out_lcp, int &out_root_host) {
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
        };

        std::vector<ScopeEntry> lcp;
        int common_root_host = -1;
        compute_lca_for_sites(lcp, common_root_host);
        if ((lcp.empty() || common_root_host < 0) &&
            try_split_disjoint_consumer_cones(
                state, tree, dag, node, idx, alu_ops, gather_out, target, hw, gpu_cfg, gtune, read_sites)) {
            compute_lca_for_sites(lcp, common_root_host);
        }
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

        // Module 2 (`Fusion` Roofline Trapezoid Checkpointing):
        // Compare extra halo ALU nanoseconds against saved DRAM round-trip + kernel/barrier launch
        // overhead rather than cutting on a fixed scalar apron ratio.
        uint64_t est_host_tasks = 1ULL;
        should_hoist_invariant_producer_to_root(
            state, dag, node, common_root_host, outer_box_bytes,
            &prop_outer_box, target.has_gpu_feature(), &est_host_tasks);
        const bool apron_saturated = should_checkpoint_trapezoid_by_roofline(
            dag, node, outer_box_bytes, base_box_bytes, est_host_tasks, target, hw, gtune);

        if (apron_saturated || gather_out) {
            spec.placement = PlacementKind::ComputeRoot;
            populate_node_stage_schedules_and_scopes(
                state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune, idx, {});
            init_root_tile_box(state, dag, tree, target, cpu_cfg, idx);
        } else if (target.has_gpu_feature()) {
            place_producer_on_gpu_lattice(
                state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune,
                idx, common_root_host, read_sites, lcp, prop_outer_box, prop_base_box, outer_box_bytes);
        } else {
            place_producer_on_cpu_lattice(
                state, tree, dag, trace, target, hw, cpu_cfg, gpu_cfg, gtune,
                idx, common_root_host, alu_ops, read_sites, lcp,
                prop_outer_box, prop_base_box, outer_box_bytes);
        }

        configure_internal_storage_layout(state, idx, spec, node, target, hw, cpu_cfg, gtune, gather_out);
    }

    // Extension 3 & 4: Post-pass cross-subgraph brick staging (`GPUShared` / `GPUSharedAsync` for
    // coarse sublinear external `ComputeRoot` producers like `line` in `bgu`) and CPU `.prefetch()`.
    if (target.has_gpu_feature() && gpu_cfg.stage_rvar_in_shared) {
        for (int ext_idx : sg.external_producer_indices) {
            if (ext_idx < 0 || static_cast<size_t>(ext_idx) >= dag.nodes.size()) {
                continue;
            }
            const FuncNode &enode = dag.nodes[ext_idx];
            FuncScheduleSpec &espec = tree.funcs[ext_idx];
            if (is_extern_func(enode) || espec.placement != PlacementKind::ComputeRoot ||
                !espec.virtual_nodes.empty()) {
                continue;
            }
            const bool has_ext_gather = any_outgoing_edge_has_gather(dag, enode);
            std::vector<std::pair<int, int>> sg_sites;
            for (const auto &rs : collect_effective_read_sites(dag, tree, ext_idx)) {
                if (state.sg_set.count(rs.first) > 0) {
                    sg_sites.push_back(rs);
                }
            }
            if (sg_sites.empty()) {
                continue;
            }
            // Allow multiple stage read sites when all belong to the same enclosing `ComputeRoot` host
            // (e.g., bounded bokeh disk gathers across `sample_weight` and `output` in `lens_blur`).
            int common_ext_rh = -1;
            std::set<std::string> unique_sg_consumers;
            for (const auto &[sc_idx, _] : sg_sites) {
                const int s_rh = state.root_host_of[sc_idx] >= 0 ? state.root_host_of[sc_idx] : sc_idx;
                if (common_ext_rh < 0) common_ext_rh = s_rh;
                else if (common_ext_rh != s_rh)
                    common_ext_rh = -2;
                unique_sg_consumers.insert(dag.nodes[sc_idx].name);
            }
            if (common_ext_rh < 0) {
                continue;
            }
            const auto [c_idx, c_st] = sg_sites[0];
            if (c_idx < 0 || c_idx >= static_cast<int>(state.stage_scopes.size()) ||
                c_st < 0 || c_st >= static_cast<int>(state.stage_scopes[c_idx].size())) {
                continue;
            }
            const auto &cpath = state.stage_scopes[c_idx][c_st];
            int blk_pos = -1;
            for (int k = 0; k < static_cast<int>(cpath.size()); ++k) {
                if (cpath[k].annotation == LoopAnnotation::GPUBlock) {
                    blk_pos = k;
                }
            }
            const int rh = common_ext_rh;
            const FuncNode *anchor_node = blk_pos >= 0 ? dag.find_node(cpath[blk_pos].func_name) : nullptr;
            if (blk_pos < 0 || anchor_node == nullptr || state.outer_box_of[c_idx].empty()) {
                continue;
            }
            const FuncNode &cnode = dag.nodes[c_idx];
            if (has_ext_gather) {
                // Module 1 + 2 (`ScheduleGraph::WrapEdge` + `Fusion` Bounded Gather Halo Staging):
                std::vector<int64_t> halo_box;
                uint64_t halo_bytes = 0;
                const uint64_t cur_peak_sh = state.peak_gpu_shared_in_span(rh, anchor_node->topo_index, rh);
                const uint64_t rem_sh = state.budgets.gpu_shared_budget > cur_peak_sh ?
                                            (state.budgets.gpu_shared_budget - cur_peak_sh) :
                                            0ULL;
                if (can_stage_bounded_gather_halo(
                        dag, enode, cnode, state.outer_box_of[c_idx], rem_sh,
                        gtune.gpu_shared_stage_min_reuse, &halo_box, &halo_bytes)) {
                    const auto [eff_bx, eff_by] = extract_effective_gpu_threads(tree.funcs[rh], gpu_cfg);
                    VirtualStageSpec vn;
                    vn.kind = VirtualNodeKind::WrapEdge;
                    vn.consumer_funcs.assign(unique_sg_consumers.begin(), unique_sg_consumers.end());
                    vn.anchor_func = anchor_node->name;
                    vn.compute_at_var = cpath[blk_pos].var_name;
                    vn.memory_type = MemoryType::GPUShared;
                    vn.bx = eff_bx;
                    vn.by = eff_by;
                    const int64_t p_e0 = !halo_box.empty() ? halo_box[0] : 1;
                    vn.vec_lanes = compute_gpu_vector_load_lanes(enode, target, hw, p_e0, eff_bx);
                    vn.align_modulus = compute_coprime_stride_modulus(
                        enode, halo_box, /*is_gpu_shared=*/true, vn.vec_lanes, hw, gtune);
                    vn.est_bytes = halo_bytes;
                    espec.virtual_nodes.push_back(std::move(vn));
                    state.reserve_gpu_shared(rh, anchor_node->topo_index, rh, halo_bytes);
                }
                continue;
            }
            if (sg_sites.size() != 1) {
                continue;
            }
            const std::vector<int64_t> brick_box =
                compute_exact_producer_box_extents(dag, enode, cnode, state.outer_box_of[c_idx]);
            const uint64_t brick_bytes = compute_box_bytes(enode, brick_box);
            if (brick_bytes == 0 ||
                !state.can_fit_gpu_shared(rh, anchor_node->topo_index, rh, brick_bytes)) {
                continue;
            }
            uint64_t tile_evals = 1;
            for (int64_t ce : state.outer_box_of[c_idx]) {
                tile_evals *= static_cast<uint64_t>((std::max)(int64_t{1}, ce));
            }
            const uint64_t brick_pts = (std::max)(uint64_t{1}, brick_bytes / (std::max)(1, enode.bytes_per_point));
            if (static_cast<double>(tile_evals) <
                gtune.gpu_shared_stage_min_reuse * static_cast<double>(brick_pts)) {
                continue;
            }
            const auto [eff_bx, eff_by] = extract_effective_gpu_threads(tree.funcs[rh], gpu_cfg);
            VirtualStageSpec vn;
            vn.kind = VirtualNodeKind::WrapEdge;
            vn.consumer_funcs.push_back(cnode.name);
            vn.anchor_func = anchor_node->name;
            vn.compute_at_var = cpath[blk_pos].var_name;
            vn.memory_type = MemoryType::GPUShared;
            vn.bx = eff_bx;
            vn.by = eff_by;
            const int64_t p_e0 = !brick_box.empty() ? brick_box[0] : 1;
            vn.vec_lanes = compute_gpu_vector_load_lanes(enode, target, hw, p_e0, eff_bx);
            vn.align_modulus = compute_coprime_stride_modulus(
                enode, brick_box, /*is_gpu_shared=*/true, vn.vec_lanes, hw, gtune);
            vn.est_bytes = brick_bytes;
            try_upgrade_to_gpu_shared_async(
                enode, *anchor_node, PlacementKind::ComputeRoot, brick_box,
                target, gpu_cfg, gtune, vn);
            espec.virtual_nodes.push_back(std::move(vn));
            state.reserve_gpu_shared(rh, anchor_node->topo_index, rh, brick_bytes);
        }

        // Law 4 (Storage Layout & Ring Overlap Law — Co-Staged `.in()` Wrapper Sibling Fusion):
        // Merge cooperative `GPUShared` / `GPUSharedAsync` copy loops (`B.in(cons).compute_with(A.in(cons), pxi)`)
        // when two staged 2D+ operands attach to the same `(consumer, anchor_func, compute_at_var, bx, by)`,
        // halving shared-memory / `cp.async.wait_group` synchronization barriers per reduction step.
        auto find_first_wrap_edge = [](FuncScheduleSpec &fs) -> VirtualStageSpec * {
            for (VirtualStageSpec &vn : fs.virtual_nodes) {
                if (vn.kind == VirtualNodeKind::WrapEdge) {
                    return &vn;
                }
            }
            return nullptr;
        };
        std::unordered_set<int> paired_in_wrappers;
        for (size_t i = 0; i < tree.funcs.size(); ++i) {
            VirtualStageSpec *sia = find_first_wrap_edge(tree.funcs[i]);
            if (!sia || !sia->compute_with_peer_func.empty() ||
                sia->consumer_funcs.size() != 1 ||
                paired_in_wrappers.count(static_cast<int>(i)) > 0 ||
                dag.nodes[i].root_bounds.size() < 2) {
                continue;
            }
            const std::string anc_a = sia->effective_anchor_func();
            for (size_t j = i + 1; j < tree.funcs.size(); ++j) {
                VirtualStageSpec *sib = find_first_wrap_edge(tree.funcs[j]);
                if (!sib || !sib->compute_with_peer_func.empty() ||
                    sib->consumer_funcs.size() != 1 ||
                    paired_in_wrappers.count(static_cast<int>(j)) > 0 ||
                    dag.nodes[j].root_bounds.size() != dag.nodes[i].root_bounds.size()) {
                    continue;
                }
                const std::string anc_b = sib->effective_anchor_func();
                if (sia->consumer_funcs[0] == sib->consumer_funcs[0] &&
                    anc_a == anc_b &&
                    sia->compute_at_var == sib->compute_at_var &&
                    sia->bx == sib->bx && sia->by == sib->by &&
                    ((sia->vec_lanes >= 2) == (sib->vec_lanes >= 2)) &&
                    !sia->stage_loads_in_registers && !sib->stage_loads_in_registers) {
                    sib->compute_with_peer_func = dag.nodes[i].name;
                    paired_in_wrappers.insert(static_cast<int>(i));
                    paired_in_wrappers.insert(static_cast<int>(j));
                    break;
                }
            }
        }
    } else {
        // Forward-topological pass for guarded CPU `.async()` double-buffering on leaf folded
        // `StoreAtComputeAt` stages after all upstream placements in `sg` are finalized.
        if (gtune.enable_cpu_async && cpu_cfg.enable_async_ring &&
            !(target.arch == Target::WebAssembly && !target.has_feature(Target::WasmThreads))) {
            for (int idx : sg.func_indices) {
                if (state.async_count >= gtune.max_async_producers_per_subgraph) {
                    break;
                }
                const FuncNode &node = dag.nodes[idx];
                FuncScheduleSpec &spec = tree.funcs[idx];
                if (spec.placement != PlacementKind::StoreAtComputeAt ||
                    !spec.fold_storage.has_value() ||
                    spec.fold_storage->factor < 2 ||
                    !spec.fold_storage->fold_forward ||
                    is_extern_func(node) ||
                    node.num_tuple_elements != 1 ||
                    num_func_stages(node) != 1 ||
                    total_node_work_ops(node) < static_cast<int64_t>(gtune.min_parallel_work_ops) * 4) {
                    continue;
                }
                bool all_upstreams_safe = true;
                std::vector<int> p_stack = {idx};
                std::unordered_set<int> visited_up;
                while (!p_stack.empty() && all_upstreams_safe) {
                    const int cur_u = p_stack.back();
                    p_stack.pop_back();
                    for (const std::string &up_name : dag.nodes[cur_u].producers) {
                        const FuncNode *up_n = dag.find_node(up_name);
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

        if (cpu_cfg.enable_prefetch && gtune.cpu_prefetch_offset > 0) {
            for (int idx : sg.func_indices) {
                const FuncNode &node = dag.nodes[idx];
                FuncScheduleSpec &spec = tree.funcs[idx];
                if (is_extern_func(node) || spec.placement != PlacementKind::ComputeRoot || spec.stages.empty()) {
                    continue;
                }
                StageScheduleSpec &st0 = spec.stages[0];
                SimulatedStage sim = simulate_stage_loops(node, trace, st0);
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
                    const FuncNode *pnode = dag.find_node(pname);
                    if (!pnode || is_extern_func(*pnode) ||
                        tree.funcs[pnode->topo_index].placement != PlacementKind::ComputeRoot ||
                        static_cast<uint64_t>(pnode->estimated_root_bytes) < state.budgets.l1_budget) {
                        continue;
                    }
                    st0.prefetches.push_back(PrefetchSpec{pnode->name, scan_var, scan_var, gtune.cpu_prefetch_offset});
                }
            }
        }

        // Vectorized L1 scanline `SplitCone` (`p.clone_in(scatter_cons)`) for pure conversions
        // (such as RGB->luma `Y` in `hist`) shared with or inlined into a scalar scatter RVar stage,
        // avoiding scalar per-bin recomputation while keeping downstream consumers fused/inlined.
        for (int idx : sg.func_indices) {
            const FuncNode &node = dag.nodes[idx];
            const FuncScheduleSpec &spec = tree.funcs[idx];
            if (is_extern_func(node) || spec.placement != PlacementKind::ComputeRoot) {
                continue;
            }
            std::string scan_var;
            int64_t outer_pure_ext = 1;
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
                SimulatedStage u_sim = simulate_stage_loops(node, trace, *u_st);
                if (!u_sim.valid) {
                    continue;
                }
                bool rvar_vectorized = false;
                for (const SimulatedLoop &sl : u_sim.inner_to_outer) {
                    if (sl.is_rvar && sl.annotation == LoopAnnotation::Vectorize) {
                        rvar_vectorized = true;
                        break;
                    }
                }
                if (rvar_vectorized) {
                    continue;
                }
                bool seen_scan = false;
                for (const SimulatedLoop &sl : u_sim.inner_to_outer) {
                    if (sl.is_rvar || sl.annotation == LoopAnnotation::Vectorize) {
                        continue;
                    }
                    if (!seen_scan) {
                        scan_var = sl.var;
                        seen_scan = true;
                    }
                    const int64_t ext = (std::max)(int64_t{1}, sl.total_extent_est);
                    outer_pure_ext = (outer_pure_ext <= std::numeric_limits<int64_t>::max() / ext) ?
                                         (outer_pure_ext * ext) :
                                         std::numeric_limits<int64_t>::max();
                }
                if (!scan_var.empty()) {
                    break;
                }
            }
            if (scan_var.empty()) {
                continue;
            }

            for (const std::string &pname : node.producers) {
                const FuncNode *pnode = dag.find_node(pname);
                if (!pnode || is_extern_func(*pnode) || !can_inline_func(*pnode) ||
                    pnode->stages.size() != 1 || pnode->is_wrapper ||
                    pnode->num_tuple_elements != 1 || pnode->producers.empty() ||
                    pnode->root_bounds.empty()) {
                    continue;
                }
                const int64_t p_ops = total_node_alu_ops(*pnode);
                if (p_ops < 3 || p_ops > gtune.max_inlined_ast_ops) {
                    continue;
                }
                FuncScheduleSpec &espec = tree.funcs[pnode->topo_index];
                if (espec.has_lock(ScheduleLock::Placement)) {
                    continue;
                }
                if (pnode->consumers.size() < 2 && espec.placement != PlacementKind::ComputeInline) {
                    continue;
                }
                const bool already_staged = std::any_of(
                    espec.virtual_nodes.begin(), espec.virtual_nodes.end(),
                    [&](const VirtualStageSpec &vn) {
                        return (vn.kind == VirtualNodeKind::SplitCone ||
                                vn.kind == VirtualNodeKind::WrapEdge) &&
                               (vn.effective_anchor_func() == node.name ||
                                std::find(vn.consumer_funcs.begin(), vn.consumer_funcs.end(),
                                          node.name) != vn.consumer_funcs.end());
                    });
                if (already_staged) {
                    continue;
                }
                const int nat_v = natural_vector_lanes(*pnode, target, hw);
                const int elem_bits = (std::max)(8, pnode->bytes_per_point * 8);
                const int wide_v = (std::max)(nat_v, (std::max)(128, hw.simd.vector_bits * 2) / elem_bits);
                if (pnode->root_bounds[0].extent_est < static_cast<int64_t>(nat_v) * 2) {
                    continue;
                }
                const uint64_t est_scan_bytes = static_cast<uint64_t>(
                    (std::max)(int64_t{1}, pnode->estimated_root_bytes) /
                    (std::max)(int64_t{1}, outer_pure_ext));
                if (est_scan_bytes == 0 || est_scan_bytes > state.budgets.l1_budget / 2) {
                    continue;
                }
                VirtualStageSpec vn;
                vn.kind = VirtualNodeKind::SplitCone;
                vn.consumer_funcs.push_back(node.name);
                vn.anchor_func = node.name;
                vn.compute_at_var = scan_var;
                vn.memory_type = MemoryType::Stack;
                vn.vec_lanes = wide_v;
                vn.est_bytes = est_scan_bytes;
                espec.virtual_nodes.push_back(std::move(vn));
            }
        }
    }

    // Propagate `never_partition_all` from heavy `mux` / high-ALU `ComputeAt` stages onto their
    // enclosing `ComputeRoot` host so `PartitionLoops` does not clone 100-branch loops 3x.
    for (int idx : sg.func_indices) {
        const FuncScheduleSpec &fs = tree.funcs[idx];
        if (!fs.never_partition_all || fs.placement == PlacementKind::ComputeRoot ||
            fs.compute_at_func.empty()) {
            continue;
        }
        if (const FuncNode *hn = dag.find_node(fs.compute_at_func)) {
            if (tree.funcs[hn->topo_index].placement == PlacementKind::ComputeRoot) {
                tree.funcs[hn->topo_index].never_partition_all = true;
            }
        }
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
