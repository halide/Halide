#include "RulePlacement.h"

#include "RuleReduction.h"
#include "RuleTiling.h"

#include <algorithm>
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

// -----------------------------------------------------------------------------
// Rule 1: Producer-Consumer Dominance Lattice & Exact Box-Capacity Placement
// -----------------------------------------------------------------------------
void apply_rule1_placement_and_storage(ScheduleTree &tree,
                                       const DAGInfo &dag,
                                       const TraceReport *trace,
                                       const Subgraph &sg,
                                       const Target &target,
                                       const HardwareProfile &hw,
                                       const CPUCandidateConfig &cpu_cfg,
                                       const GPUCandidateConfig &gpu_cfg,
                                       const GrammarTuningConfig &gtune) {
    std::unordered_set<int> sg_set(sg.func_indices.begin(), sg.func_indices.end());
    std::unordered_set<int> root_cut_set(sg.root_cut_func_indices.begin(), sg.root_cut_func_indices.end());

    const DominanceLatticeLevel lattice_level =
        target.has_gpu_feature() ? gpu_cfg.lattice_level : cpu_cfg.lattice_level;
    const bool allow_inline =
        target.has_gpu_feature() ? gpu_cfg.allow_inline : cpu_cfg.allow_inline;

    // Hardware cache budgets per thread/workgroup for exact capacity feasibility.
    const uint64_t l1_bytes = hw.cache_hierarchy.l1d_bytes_per_core > 0 ?
                                  hw.cache_hierarchy.l1d_bytes_per_core :
                                  32768ULL;
    const uint64_t l1_budget = (l1_bytes * 3ULL) / 4ULL;

    const int smt = (std::max)(1, hw.core_topology.smt_threads_per_core);
    const int cluster_cores = hw.cache_hierarchy.l2_shared_across_cluster ?
                                  (std::max)(1, hw.cache_hierarchy.cores_per_l2_cluster) :
                                  1;
    const uint64_t l2_bytes = hw.cache_hierarchy.l2_bytes_per_core > 0 ?
                                  hw.cache_hierarchy.l2_bytes_per_core :
                                  1048576ULL;
    const double eff_sharers = static_cast<double>(cluster_cores) * (smt > 1 ? 1.25 : 1.0);
    const uint64_t l2_budget = static_cast<uint64_t>(0.85 * static_cast<double>(l2_bytes) / eff_sharers);

    const uint64_t gpu_shared_budget = hw.gpu.threadgroup_memory_bytes > 0 ?
                                           static_cast<uint64_t>(gtune.gpu_shared_utilization_cap *
                                                                 static_cast<double>(hw.gpu.threadgroup_memory_bytes)) :
                                           24576ULL;

    // Track enclosing root host index, outer tile box extents, base strip box extents,
    // and accumulated L2/Shared working-set bytes per root loop nest.
    std::vector<int> root_host_of(dag.nodes.size(), -1);
    std::vector<std::vector<int64_t>> outer_box_of(dag.nodes.size());
    std::vector<std::vector<int64_t>> base_strip_box_of(dag.nodes.size());
    std::vector<uint64_t> active_l2_per_root(dag.nodes.size(), 0);
    std::vector<uint64_t> active_shared_per_root(dag.nodes.size(), 0);

    // Maintain live outer-to-inner scope paths per (func_idx, stage_idx) for reverse-topo LCA lookup.
    std::vector<std::vector<std::vector<ScopeEntry>>> stage_scopes(dag.nodes.size());

    auto init_root_tile_box = [&](int idx) {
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
        // Any outer dimension bound to Parallel/GPUBlock or sitting outside tile loops has extent 1 per task.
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
        root_host_of[idx] = idx;
        outer_box_of[idx] = box;
        base_strip_box_of[idx] = box;
    };

    auto populate_node_stage_schedules_and_scopes =
        [&](int idx,
            const std::vector<ScopeEntry> &enclosing_prefix,
            const std::vector<int64_t> *compute_box_extents = nullptr) {
            const FuncNode &node = dag.nodes[idx];
            FuncScheduleSpec &spec = tree.funcs[idx];
            apply_rule2_canonical_tiling(spec, node, trace, target, hw, cpu_cfg, gpu_cfg, gtune, compute_box_extents);
            apply_rule3_rdom_decomposition(spec, node, trace, target, hw, cpu_cfg, gpu_cfg);

            int n_st = num_func_stages(node);
            stage_scopes[idx].assign((std::max)(1, n_st), enclosing_prefix);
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
                stage_scopes[idx][s] = std::move(path);
            }
        };

    // Initialize scope paths & boxes for functions OUTSIDE `sg` (already carrying baseline schedules).
    for (int i = static_cast<int>(dag.nodes.size()) - 1; i >= 0; --i) {
        if (sg_set.count(i)) {
            continue;
        }
        const FuncNode &node = dag.nodes[i];
        const FuncScheduleSpec &spec = tree.funcs[i];
        int n_st = num_func_stages(node);
        stage_scopes[i].assign((std::max)(1, n_st), {});
        if (spec.placement == PlacementKind::ComputeRoot) {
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
                std::vector<ScopeEntry> path;
                if (sim.valid) {
                    for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
                        path.push_back({node.name, sim.inner_to_outer[k].var, sim.inner_to_outer[k].annotation});
                    }
                }
                stage_scopes[i][s] = std::move(path);
            }
            init_root_tile_box(i);
        }
    }

    std::vector<int64_t> realized_ast_ops(dag.nodes.size(), 0);
    for (size_t i = 0; i < dag.nodes.size(); ++i) {
        realized_ast_ops[i] = total_node_alu_ops(dag.nodes[i]);
    }

    // Walk subgraph functions in reverse topological order (sinks to sources).
    for (int pos = static_cast<int>(sg.func_indices.size()) - 1; pos >= 0; --pos) {
        const int idx = sg.func_indices[pos];
        const FuncNode &node = dag.nodes[idx];
        FuncScheduleSpec &spec = tree.funcs[idx];
        const FuncScheduleSpec locked_orig = spec;

        // Honor partial / recursive schedule locks (`ScheduleLock::Placement`, `Stages`, `Storage`).
        if (locked_orig.has_lock(ScheduleLock::Placement)) {
            spec = locked_orig;
            spec.func_index = idx;
            spec.func_name = node.name;

            if (is_extern_func(node)) {
                spec.placement = PlacementKind::ComputeRoot;
                init_root_tile_box(idx);
                continue;
            }
            if (spec.placement == PlacementKind::ComputeInline) {
                auto read_sites = collect_effective_read_sites(dag, tree, idx);
                const int64_t alu_ops = total_node_alu_ops(node);
                for (const auto &[c_idx, _] : read_sites) {
                    if (c_idx >= 0 && static_cast<size_t>(c_idx) < realized_ast_ops.size()) {
                        realized_ast_ops[c_idx] += alu_ops;
                    }
                }
                continue;
            }

            std::vector<ScopeEntry> enc_prefix;
            int host_root = idx;
            if (spec.placement == PlacementKind::ComputeAt ||
                spec.placement == PlacementKind::StoreAtComputeAt) {
                const FuncNode *cnode = dag.find_node(spec.compute_at_func);
                if (cnode && cnode->topo_index >= 0 &&
                    cnode->topo_index < static_cast<int>(stage_scopes.size()) &&
                    !stage_scopes[cnode->topo_index].empty()) {
                    const auto &cpath = stage_scopes[cnode->topo_index][0];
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
                        host_root = root_host_of[cnode->topo_index] >= 0 ?
                                        root_host_of[cnode->topo_index] :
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

            if (!locked_orig.has_lock(ScheduleLock::Stages)) {
                populate_node_stage_schedules_and_scopes(idx, enc_prefix);
            } else {
                int n_st = num_func_stages(node);
                stage_scopes[idx].assign((std::max)(1, n_st), enc_prefix);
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
                    std::vector<ScopeEntry> path = enc_prefix;
                    if (sim.valid) {
                        for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
                            path.push_back({node.name, sim.inner_to_outer[k].var, sim.inner_to_outer[k].annotation});
                        }
                    }
                    stage_scopes[idx][s] = std::move(path);
                }
            }

            if (spec.placement == PlacementKind::ComputeRoot) {
                init_root_tile_box(idx);
            } else {
                root_host_of[idx] = host_root;
                const FuncNode *cnode = dag.find_node(spec.compute_at_func);
                if (cnode && !outer_box_of[cnode->topo_index].empty()) {
                    outer_box_of[idx] = compute_exact_producer_box_extents(
                        dag, node, *cnode, outer_box_of[cnode->topo_index]);
                    base_strip_box_of[idx] = compute_exact_producer_box_extents(
                        dag, node, *cnode, base_strip_box_of[cnode->topo_index]);
                    const uint64_t b_bytes = compute_box_bytes(node, outer_box_of[idx]);
                    if (target.has_gpu_feature() && spec.memory_type == MemoryType::GPUShared) {
                        active_shared_per_root[host_root] += b_bytes;
                    } else {
                        active_l2_per_root[host_root] += b_bytes;
                    }
                } else {
                    init_root_tile_box(idx);
                }
            }
            continue;
        }

        spec = FuncScheduleSpec{};
        spec.func_index = idx;
        spec.func_name = node.name;

        bool has_external_consumer = false;
        for (const std::string &cname : node.consumers) {
            const FuncNode *cnode = dag.find_node(cname);
            if (cnode && !sg_set.count(cnode->topo_index)) {
                has_external_consumer = true;
                break;
            }
        }

        if (is_extern_func(node)) {
            spec.placement = PlacementKind::ComputeRoot;
            init_root_tile_box(idx);
            continue;
        }

        const bool inlinable = can_inline_func(node);
        const int64_t alu_ops = total_node_alu_ops(node);
        const bool gather_out = any_outgoing_edge_has_gather(dag, node);

        const bool must_be_root = node.is_output || node.is_structural_cut ||
                                  root_cut_set.count(idx) > 0;

        if (must_be_root) {
            spec.placement = PlacementKind::ComputeRoot;
            populate_node_stage_schedules_and_scopes(idx, {});
            init_root_tile_box(idx);
            continue;
        }

        // Bottom Lattice Element (`ComputeInline`):
        // Inline pure stages when substituted AST size remains within the compiler tractability bound
        // (`gtune.max_inlined_ast_ops`; Halide's CSE deduplicates repeated calls within the same stage).
        std::vector<std::pair<int, int>> read_sites = collect_effective_read_sites(dag, tree, idx);
        const size_t eff_fanout = (std::max)(size_t{1}, read_sites.size());

        int64_t max_host_ast_ops = 0;
        for (const auto &[c_idx, _] : read_sites) {
            if (c_idx >= 0 && static_cast<size_t>(c_idx) < dag.nodes.size()) {
                max_host_ast_ops = (std::max)(max_host_ast_ops, realized_ast_ops[c_idx]);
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

        bool has_incoming_gather = false;
        for (const EdgeFootprint &ef : node.incoming_edges) {
            if (ef.has_data_dependent_gather) {
                has_incoming_gather = true;
                break;
            }
        }
        const bool duplicates_gather = has_incoming_gather && (eff_fanout > 1 || !pointwise_out);

        bool choose_inline = false;
        if (inlinable && node.is_wrapper && node.producers.empty()) {
            choose_inline = true;
        } else if (inlinable && !gather_out && !duplicates_gather &&
                   is_pure_input_boundary_wrapper(dag, node, alu_ops, (std::max)(16, gtune.max_inlined_ast_ops / 4))) {
            choose_inline = true;
        } else if (inlinable && !gather_out && !duplicates_gather && !(has_scale_change_out && eff_fanout >= 2)) {
            if (eff_fanout == 1 && pointwise_out &&
                max_host_ast_ops + added_ast_ops <= gtune.max_inlined_ast_ops * 2) {
                // Zero-amplification 1:1 substitution (single consumer, pointwise): never duplicates work.
                choose_inline = true;
            } else if (max_host_ast_ops + added_ast_ops <= gtune.max_inlined_ast_ops) {
                if (node.is_wrapper && distinct_taps <= 2 && eff_fanout <= 2) {
                    choose_inline = true;
                } else if (allow_inline &&
                           ((alu_ops <= 8 && eff_fanout <= 2) ||
                            (alu_ops * static_cast<int64_t>(eff_fanout) * distinct_taps <= gtune.max_inlined_ast_ops / 3))) {
                    choose_inline = true;
                }
            }
        }

        if (choose_inline) {
            spec.placement = PlacementKind::ComputeInline;
            for (const auto &[c_idx, _] : read_sites) {
                if (c_idx >= 0 && static_cast<size_t>(c_idx) < realized_ast_ops.size()) {
                    realized_ast_ops[c_idx] += added_ast_ops;
                }
            }
            continue;
        }

        if (has_external_consumer || lattice_level == DominanceLatticeLevel::AllRoot || read_sites.empty()) {
            spec.placement = PlacementKind::ComputeRoot;
            populate_node_stage_schedules_and_scopes(idx, {});
            init_root_tile_box(idx);
            continue;
        }

        // Compute Lowest Common Ancestor loop path LCA(C_1, ..., C_n) across all read sites.
        std::vector<std::vector<ScopeEntry>> site_paths;
        site_paths.reserve(read_sites.size());
        bool all_paths_known = true;
        int common_root_host = -1;
        for (const auto &[c_idx, c_stage] : read_sites) {
            if (c_idx < 0 || c_idx >= static_cast<int>(stage_scopes.size()) ||
                is_extern_func(dag.nodes[c_idx]) ||
                c_stage < 0 || c_stage >= static_cast<int>(stage_scopes[c_idx].size())) {
                all_paths_known = false;
                break;
            }
            site_paths.push_back(stage_scopes[c_idx][c_stage]);
            int rh = root_host_of[c_idx] >= 0 ? root_host_of[c_idx] : c_idx;
            if (common_root_host < 0) {
                common_root_host = rh;
            } else if (common_root_host != rh) {
                common_root_host = -2;
            }
        }

        std::vector<ScopeEntry> lcp = all_paths_known ? longest_common_scope_prefix(site_paths) : std::vector<ScopeEntry>{};
        if (lcp.empty() || common_root_host < 0) {
            spec.placement = PlacementKind::ComputeRoot;
            populate_node_stage_schedules_and_scopes(idx, {});
            init_root_tile_box(idx);
            continue;
        }

        // Propagate exact `Internal::box_required` extents from consumers to `node`.
        std::vector<int64_t> prop_outer_box(node.root_bounds.size(), 1);
        std::vector<int64_t> prop_base_box(node.root_bounds.size(), 1);
        for (const auto &[c_idx, _] : read_sites) {
            const FuncNode &cnode = dag.nodes[c_idx];
            const std::vector<int64_t> &c_outer = outer_box_of[c_idx];
            const std::vector<int64_t> &c_base = base_strip_box_of[c_idx];
            std::vector<int64_t> p_outer = compute_exact_producer_box_extents(dag, node, cnode, c_outer);
            std::vector<int64_t> p_base = compute_exact_producer_box_extents(dag, node, cnode, c_base);
            for (size_t d = 0; d < node.root_bounds.size() && d < p_outer.size(); ++d) {
                prop_outer_box[d] = (std::max)(prop_outer_box[d], p_outer[d]);
                prop_base_box[d] = (std::max)(prop_base_box[d], p_base[d]);
            }
        }
        const uint64_t outer_box_bytes = compute_box_bytes(node, prop_outer_box);
        const uint64_t base_box_bytes = (std::max)(uint64_t{1}, compute_box_bytes(node, prop_base_box));

        // Exact apron-growth bound: if cumulative stencil halo expansion more than doubles the
        // tile/strip evaluation volume (`outer_box_bytes > 2 * base_box_bytes`), checkpoint at
        // `ComputeRoot` so multi-stage halos never grow quadratically.
        const bool apron_saturated = (node.estimated_root_points >= 4096 &&
                                      outer_box_bytes > 2ULL * base_box_bytes);

        if (apron_saturated || gather_out) {
            spec.placement = PlacementKind::ComputeRoot;
            populate_node_stage_schedules_and_scopes(idx, {});
            init_root_tile_box(idx);
        } else if (target.has_gpu_feature()) {
            // GPU Dominance Lattice: InnerSubtileComputeAt (GPUThread) -> OuterTileComputeAt (GPUShared) -> ComputeRoot.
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
            if (lattice_level == DominanceLatticeLevel::InnerSubtileComputeAt &&
                innermost_thread_pos >= 0 &&
                pointwise_out &&
                gpu_shared_stages_ok &&
                node.bytes_per_point * gpu_cfg.coarsen_x * gpu_cfg.coarsen_y <= 64) {
                spec.placement = PlacementKind::ComputeAt;
                spec.compute_at_func = lcp[innermost_thread_pos].func_name;
                spec.compute_at_var = lcp[innermost_thread_pos].var_name;
                spec.memory_type = MemoryType::Auto;
                root_host_of[idx] = common_root_host;
                outer_box_of[idx] = prop_outer_box;
                base_strip_box_of[idx] = prop_base_box;
                std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + innermost_thread_pos + 1);
                populate_node_stage_schedules_and_scopes(idx, prefix);
            } else if (innermost_block_pos >= 0 &&
                       gpu_shared_stages_ok &&
                       active_shared_per_root[common_root_host] + outer_box_bytes <= gpu_shared_budget) {
                spec.placement = PlacementKind::ComputeAt;
                spec.compute_at_func = lcp[innermost_block_pos].func_name;
                spec.compute_at_var = lcp[innermost_block_pos].var_name;
                spec.memory_type = MemoryType::GPUShared;
                active_shared_per_root[common_root_host] += outer_box_bytes;
                root_host_of[idx] = common_root_host;
                outer_box_of[idx] = prop_outer_box;
                base_strip_box_of[idx] = prop_base_box;
                std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + innermost_block_pos + 1);
                populate_node_stage_schedules_and_scopes(idx, prefix);
            } else {
                spec.placement = PlacementKind::ComputeRoot;
                populate_node_stage_schedules_and_scopes(idx, {});
                init_root_tile_box(idx);
            }
        } else {
            // CPU Dominance Lattice: locate outermost per-task loop (`par_pos`), inner scanline/row
            // loop (`yi_pos`), and inner subtile/vector-chunk loop (`xo_pos`) along LCA(C_1, ..., C_n).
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
            // (never nested inside an un-fused `pg_xo` tile loop, which would re-warm the ring buffer
            // `N_xo` times per strip).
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

            // Halide's `SlidingWindow` pass can only slide `Func`s whose update definitions are
            // pure along the slid axis (`num_func_stages(node) == 1`). Multi-stage update `Func`s
            // (`blur` IIR scans, `f2` Cholesky updates) re-execute all update stages on every
            // `compute_at` entry, so their legal nested placement is `ComputeAt(par_pos)`, not `SlidingRing`.
            const bool can_slide_func = (num_func_stages(node) <= 1);

            // Compute exact total work amplification across all outer tasks of `common_root_host`:
            // `N_tasks * outer_box_bytes` vs `root_bytes`.
            const FuncNode &root_host_node = dag.nodes[common_root_host];
            uint64_t n_host_tasks = 1ULL;
            for (size_t d = 0; d < root_host_node.root_bounds.size() && d < base_strip_box_of[common_root_host].size(); ++d) {
                int64_t full_d = (std::max)(int64_t{1}, root_host_node.root_bounds[d].extent_est);
                int64_t tile_d = (std::max)(int64_t{1}, base_strip_box_of[common_root_host][d]);
                n_host_tasks *= static_cast<uint64_t>((full_d + tile_d - 1) / tile_d);
            }
            const uint64_t root_bytes_u64 = static_cast<uint64_t>((std::max)(int64_t{1}, node.estimated_root_bytes));
            const uint64_t total_tiled_bytes = (n_host_tasks > std::numeric_limits<uint64_t>::max() / (std::max)(uint64_t{1}, outer_box_bytes)) ?
                                                   std::numeric_limits<uint64_t>::max() :
                                                   (n_host_tasks * outer_box_bytes);
            // Multi-stage or compute-heavy coarse-grid producers (`total_tiled_bytes > 3/2 * root_bytes`)
            // suffer redundant cross-tile evaluation when fused into fine upsampled tiles; materialize at `ComputeRoot`.
            const bool coarse_recompute_excess = (node.estimated_root_points >= 1024 &&
                                                  ((num_func_stages(node) > 1 && total_tiled_bytes * 2ULL > root_bytes_u64 * 3ULL) ||
                                                   (alu_ops >= 16 && total_tiled_bytes > root_bytes_u64 * 2ULL) ||
                                                   total_tiled_bytes > root_bytes_u64 * 4ULL));

            // Compute exact folded ring-buffer bytes for `SlidingRing` (`StoreAt(par) + ComputeAt(yi)`).
            const FuncTraceSummary *ts = find_trace_summary(trace, node.name);
            const bool non_monotonic = ts && ts->has_non_monotonic_access;
            const int64_t max_span_y = max_outgoing_stencil_span(dag, node, 1);
            std::vector<int64_t> ring_box = prop_outer_box;
            if (!non_monotonic && can_slide_func && ring_box.size() >= 2) {
                int64_t fold_rows = next_power_of_two_int((std::max)(int64_t{2}, max_span_y + 1));
                ring_box[1] = (std::min)(ring_box[1], fold_rows);
            }
            const uint64_t ring_bytes = compute_box_bytes(node, ring_box);

            // Compute exact inner-subtile bytes at `xo_pos` (`InnerSubtileComputeAt`).
            uint64_t inner_xo_bytes = std::numeric_limits<uint64_t>::max();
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
                                       lattice_level == DominanceLatticeLevel::InnerSubtileComputeAt &&
                                       xo_pos > par_pos &&
                                       can_slide_func &&
                                       max_span_y == 1 &&
                                       inner_xo_bytes <= l1_budget);

            const bool want_sliding = (!coarse_recompute_excess &&
                                       can_slide_func &&
                                       (lattice_level == DominanceLatticeLevel::SlidingRing ||
                                        (lattice_level == DominanceLatticeLevel::InnerSubtileComputeAt && !can_inner_xo)));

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
                root_host_of[idx] = common_root_host;
                outer_box_of[idx] = prop_outer_box;
                base_strip_box_of[idx] = prop_base_box;
                std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + xo_pos + 1);
                populate_node_stage_schedules_and_scopes(idx, prefix, &xo_prod_box);
            } else if (want_sliding && yi_pos > par_pos && !non_monotonic &&
                       active_l2_per_root[common_root_host] + ring_bytes <= l2_budget) {
                spec.placement = PlacementKind::StoreAtComputeAt;
                spec.store_at_func = anchor_func;
                spec.store_at_var = lcp[par_pos].var_name;
                spec.compute_at_func = anchor_func;
                spec.compute_at_var = lcp[yi_pos].var_name;
                spec.hoist_storage = true;

                // Compute exact per-`yi` producer box so transposed 1-column slices stay `GuardWithIf`
                // while full-width scanlines use unpredicated `ShiftInwards`.
                std::vector<int64_t> yi_prod_box(node.root_bounds.size(), 1);
                for (const auto &[c_idx, _] : read_sites) {
                    std::vector<int64_t> yi_cbox = outer_box_of[c_idx];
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

                active_l2_per_root[common_root_host] += ring_bytes;
                root_host_of[idx] = common_root_host;
                outer_box_of[idx] = prop_outer_box;
                base_strip_box_of[idx] = prop_base_box;
                std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + yi_pos + 1);
                populate_node_stage_schedules_and_scopes(idx, prefix, &yi_prod_box);
            } else if (!coarse_recompute_excess &&
                       active_l2_per_root[common_root_host] + outer_box_bytes <= l2_budget &&
                       outer_box_bytes <= root_bytes_u64) {
                spec.placement = PlacementKind::ComputeAt;
                spec.compute_at_func = anchor_func;
                spec.compute_at_var = lcp[par_pos].var_name;
                spec.memory_type = MemoryType::Auto;
                if (outer_box_bytes > static_cast<uint64_t>(gtune.stack_alloc_max_bytes)) {
                    spec.hoist_storage = true;
                }
                active_l2_per_root[common_root_host] += outer_box_bytes;
                root_host_of[idx] = common_root_host;
                outer_box_of[idx] = prop_outer_box;
                base_strip_box_of[idx] = prop_base_box;
                std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + par_pos + 1);
                populate_node_stage_schedules_and_scopes(idx, prefix, &prop_outer_box);
            } else {
                // Exact L2 working-set capacity saturated: checkpoint at `ComputeRoot` and start
                // a fresh L2-feasible segment upstream.
                spec.placement = PlacementKind::ComputeRoot;
                populate_node_stage_schedules_and_scopes(idx, {});
                init_root_tile_box(idx);
            }
        }

        // Storage layout & alignment for internal materialized buffers.
        if (!node.is_output && !is_extern_func(node) && spec.placement != PlacementKind::ComputeInline) {
            std::vector<std::string> p_args = get_pure_storage_args(node);
            if (p_args.size() >= 2) {
                // Reorder storage ONLY for data-dependent trilinear/LUT gathers (`grid.reorder_storage(c, z, x, y)`)
                // so neighboring lookup taps share cache lines. Never `reorder_storage(c, x, y)` on planar
                // stages vectorized along `x`, which would turn dense unit-stride SIMD into stride-3 gathers/scatters!
                if (gather_out && p_args.size() >= 3 && node.root_bounds.size() == p_args.size()) {
                    // Put small channel / gather dimensions innermost so neighboring taps share cache lines.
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

                if (!target.has_gpu_feature()) {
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
            }
        }
    }
}

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
