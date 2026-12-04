#include "RulePlacement.h"

#include "RuleReduction.h"
#include "RuleTiling.h"

#include <algorithm>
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
// Rule 1: Placement & Storage Lattice (Reverse Topological Subgraph Walk)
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

    // Track stencil chain distance from nearest ComputeRoot sink/checkpoint.
    std::vector<int> dist_from_root(dag.nodes.size(), 0);

    // Maintain live outer-to-inner scope paths per (func_idx, stage_idx) for reverse-topo LCP lookup.
    std::vector<std::vector<std::vector<ScopeEntry>>> stage_scopes(dag.nodes.size());

    auto populate_node_stage_schedules_and_scopes = [&](int idx, const std::vector<ScopeEntry> &enclosing_prefix) {
        const FuncNode &node = dag.nodes[idx];
        FuncScheduleSpec &spec = tree.funcs[idx];
        apply_rule2_canonical_tiling(spec, node, trace, target, hw, cpu_cfg, gpu_cfg, gtune);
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

    // Initialize scope paths for all functions OUTSIDE subgraph_id (which already carry baseline schedules).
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
        }
    }

    const SubgraphPlacementMode mode = target.has_gpu_feature() ? gpu_cfg.placement_mode : cpu_cfg.placement_mode;
    std::vector<int> stencil_hops_from_root(dag.nodes.size(), 0);
    std::vector<int64_t> realized_ast_ops(dag.nodes.size(), 0);
    for (size_t i = 0; i < dag.nodes.size(); ++i) {
        realized_ast_ops[i] = total_node_alu_ops(dag.nodes[i]);
    }

    // Walk subgraph functions in reverse topological order (sinks to sources).
    for (int pos = static_cast<int>(sg.func_indices.size()) - 1; pos >= 0; --pos) {
        const int idx = sg.func_indices[pos];
        const FuncNode &node = dag.nodes[idx];
        FuncScheduleSpec &spec = tree.funcs[idx];

        spec = FuncScheduleSpec{};
        spec.func_index = idx;
        spec.func_name = node.name;

        // Check if consumed outside this subgraph.
        bool has_external_consumer = false;
        for (const std::string &cname : node.consumers) {
            const FuncNode *cnode = dag.find_node(cname);
            if (cnode && !sg_set.count(cnode->topo_index)) {
                has_external_consumer = true;
                break;
            }
        }

        // Forced ComputeRoot cases: extern, output, or structural cut.
        if (is_extern_func(node)) {
            spec.placement = PlacementKind::ComputeRoot;
            continue;
        }

        // Evaluate inlining decision BEFORE cross-subgraph root promotion so cheap pure helpers
        // (such as Bayer deinterleave/interleave muxes or clamp wrappers) inline cleanly.
        const bool inlinable = can_inline_func(node);
        const int64_t alu_ops = total_node_alu_ops(node);
        const bool pointwise_out = all_outgoing_edges_pointwise(dag, node);
        const bool gather_out = any_outgoing_edge_has_gather(dag, node);
        const int64_t max_span_x = max_outgoing_stencil_span(dag, node, 0);
        const int64_t max_span_y = max_outgoing_stencil_span(dag, node, 1);
        const bool tiny_stencil = (max_span_x <= 2 && max_span_y <= 2);
        const bool is_stencil_edge = (max_span_x > 1 || max_span_y > 1);

        const bool must_be_root = node.is_output || node.is_structural_cut ||
                                  root_cut_set.count(idx) > 0;

        if (must_be_root) {
            spec.placement = PlacementKind::ComputeRoot;
            dist_from_root[idx] = 0;
            stencil_hops_from_root[idx] = 0;
            populate_node_stage_schedules_and_scopes(idx, {});
            continue;
        }

        // Collect transitive non-inlined read sites up front so CSE-deduplicated calls
        // into the same non-inlined consumer stage count as 1 effective consumer, and
        // enforce a cumulative AST op cap on each enclosing realized consumer so chained
        // algebraic stages (e.g., 4x4 Cholesky elimination) never inline exponentially.
        std::vector<std::pair<int, int>> read_sites = collect_effective_read_sites(dag, tree, idx);
        const size_t eff_fanout = std::max<size_t>(1, read_sites.size());
        const int64_t stencil_area = std::min<int64_t>(64, max_span_x * max_span_y);
        int64_t max_host_ast_ops = 0;
        for (const auto &[c_idx, _] : read_sites) {
            if (c_idx >= 0 && static_cast<size_t>(c_idx) < realized_ast_ops.size()) {
                max_host_ast_ops = (std::max)(max_host_ast_ops, realized_ast_ops[c_idx]);
            }
        }
        const int64_t added_host_ops = alu_ops * stencil_area;
        const bool is_high_dim_stage = (node.func.dimensions() >= 4 && node.estimated_root_points <= 262144);
        const int64_t host_ast_cap = target.has_gpu_feature() ?
                                         gtune.gpu_host_ast_op_cap :
                                         (is_high_dim_stage ? gtune.high_dim_host_ast_op_cap : gtune.cpu_host_ast_op_cap);

        bool choose_inline = false;
        if (!target.has_gpu_feature() && !gather_out &&
            is_pure_input_boundary_wrapper(dag, node, alu_ops, gtune.input_wrapper_inline_max_ops)) {
            // Pure input-boundary wrappers (`input_im`, `BoundaryConditions::repeat_edge`): always inline
            // on CPU without charging steady-state AST ops (`PartitionLoops` simplifies interior clamps).
            choose_inline = true;
        } else if (inlinable && !gather_out && (max_host_ast_ops + added_host_ops <= host_ast_cap || alu_ops <= 4)) {
            if (node.estimated_root_points <= 1 && alu_ops <= gtune.input_wrapper_inline_max_ops) {
                choose_inline = true;
            } else if (has_external_consumer && alu_ops <= gtune.input_wrapper_inline_max_ops && eff_fanout <= 2) {
                choose_inline = true;
            } else if (node.is_wrapper && pointwise_out && eff_fanout <= 2) {
                choose_inline = true;
            } else {
                const int64_t effective_work = alu_ops * static_cast<int64_t>(eff_fanout) * stencil_area;
                switch (mode) {
                case SubgraphPlacementMode::BaselineRoot:
                    choose_inline = (alu_ops <= gtune.baseline_inline_max_ops && effective_work <= 16);
                    break;
                case SubgraphPlacementMode::ConservativeRoot:
                    // Eliminate double-caching on trivial single-consumer pointwise glue stages.
                    choose_inline = (alu_ops <= gtune.conservative_inline_max_ops && eff_fanout <= 1 && pointwise_out);
                    break;
                case SubgraphPlacementMode::AggressiveFusion:
                    choose_inline = (alu_ops <= gtune.aggressive_inline_max_ops &&
                                     ((eff_fanout <= 1 && pointwise_out) ||
                                      (alu_ops <= 6 && stencil_area <= 9) ||
                                      effective_work <= 36));
                    break;
                case SubgraphPlacementMode::BalancedStrip:
                case SubgraphPlacementMode::SlidingWindow:
                case SubgraphPlacementMode::CheckpointedChain:
                    choose_inline = ((pointwise_out && eff_fanout <= 1 && alu_ops <= gtune.balanced_inline_max_ops) ||
                                     (alu_ops <= 6 && stencil_area <= 9 && eff_fanout <= 2) ||
                                     (alu_ops <= 14 && tiny_stencil && effective_work <= 28));
                    break;
                }
            }
        }

        if (choose_inline) {
            spec.placement = PlacementKind::ComputeInline;
            for (const auto &[c_idx, _] : read_sites) {
                if (c_idx >= 0 && static_cast<size_t>(c_idx) < realized_ast_ops.size()) {
                    realized_ast_ops[c_idx] += added_host_ops;
                }
            }
            continue;
        }

        if (has_external_consumer) {
            spec.placement = PlacementKind::ComputeRoot;
            dist_from_root[idx] = 0;
            stencil_hops_from_root[idx] = 0;
            populate_node_stage_schedules_and_scopes(idx, {});
            continue;
        }

        int max_consumer_dist = 0;
        int max_consumer_stencil_hops = 0;
        for (const auto &[c_idx, _] : read_sites) {
            max_consumer_dist = (std::max)(max_consumer_dist, dist_from_root[c_idx]);
            max_consumer_stencil_hops = (std::max)(max_consumer_stencil_hops, stencil_hops_from_root[c_idx]);
        }
        const int next_stencil_hops = max_consumer_stencil_hops + (is_stencil_edge ? 1 : 0);

        // Periodic checkpointing along deep stencil chains across ALL fusion modes so multi-hop
        // stencil halos never grow quadratically or exceed L1/L2 cache capacity.
        int stencil_hop_cap = gtune.sliding_stencil_hop_cap;
        int total_hop_cap = gtune.sliding_light_total_hop_cap;
        switch (mode) {
        case SubgraphPlacementMode::BaselineRoot:
        case SubgraphPlacementMode::ConservativeRoot:
            stencil_hop_cap = 0;
            total_hop_cap = 0;
            break;
        case SubgraphPlacementMode::AggressiveFusion:
            stencil_hop_cap = is_high_dim_stage ? gtune.high_dim_stencil_hop_cap : gtune.aggressive_stencil_hop_cap;
            total_hop_cap = is_high_dim_stage ? gtune.high_dim_total_hop_cap : gtune.aggressive_total_hop_cap;
            break;
        case SubgraphPlacementMode::BalancedStrip:
            stencil_hop_cap = is_high_dim_stage ? gtune.high_dim_stencil_hop_cap : gtune.balanced_stencil_hop_cap;
            total_hop_cap = is_high_dim_stage ?
                                gtune.high_dim_total_hop_cap :
                                ((alu_ops <= 16) ? gtune.balanced_light_total_hop_cap : gtune.balanced_heavy_total_hop_cap);
            break;
        case SubgraphPlacementMode::SlidingWindow:
            stencil_hop_cap = is_high_dim_stage ? (gtune.high_dim_stencil_hop_cap + 1) : gtune.sliding_stencil_hop_cap;
            total_hop_cap = is_high_dim_stage ?
                                (gtune.high_dim_total_hop_cap + 1) :
                                ((alu_ops <= 16) ? gtune.sliding_light_total_hop_cap : gtune.sliding_heavy_total_hop_cap);
            break;
        case SubgraphPlacementMode::CheckpointedChain:
            stencil_hop_cap = cpu_cfg.checkpoint_span;
            total_hop_cap = cpu_cfg.checkpoint_span + 3;
            break;
        }
        const bool checkpoint_cut = (node.estimated_root_points >= 4096 &&
                                     (next_stencil_hops >= stencil_hop_cap ||
                                      max_consumer_dist + 1 >= total_hop_cap));

        if (mode == SubgraphPlacementMode::BaselineRoot ||
            mode == SubgraphPlacementMode::ConservativeRoot ||
            checkpoint_cut ||
            read_sites.empty()) {
            spec.placement = PlacementKind::ComputeRoot;
            dist_from_root[idx] = 0;
            stencil_hops_from_root[idx] = 0;
        } else {
            std::vector<std::vector<ScopeEntry>> site_paths;
            site_paths.reserve(read_sites.size());
            bool all_paths_known = true;
            for (const auto &[c_idx, c_stage] : read_sites) {
                if (c_idx < 0 || c_idx >= static_cast<int>(stage_scopes.size()) ||
                    is_extern_func(dag.nodes[c_idx]) ||
                    c_stage < 0 || c_stage >= static_cast<int>(stage_scopes[c_idx].size())) {
                    all_paths_known = false;
                    break;
                }
                site_paths.push_back(stage_scopes[c_idx][c_stage]);
            }

            std::vector<ScopeEntry> lcp = all_paths_known ? longest_common_scope_prefix(site_paths) : std::vector<ScopeEntry>{};

            if (lcp.empty()) {
                spec.placement = PlacementKind::ComputeRoot;
                dist_from_root[idx] = 0;
            } else if (target.has_gpu_feature()) {
                // GPU placement: stage at innermost GPUBlock in GPUShared, or GPUThread in registers, else ComputeRoot.
                int innermost_block_pos = -1;
                int innermost_thread_pos = -1;
                for (int k = 0; k < static_cast<int>(lcp.size()); ++k) {
                    if (lcp[k].annotation == LoopAnnotation::GPUBlock) {
                        innermost_block_pos = k;
                    } else if (lcp[k].annotation == LoopAnnotation::GPUThread) {
                        innermost_thread_pos = k;
                    }
                }

                // Estimate shared-memory tile bytes for block-level fusion.
                int64_t tile_w = gpu_cfg.bx * (std::max)(1, gpu_cfg.coarsen_x) + 8;
                int64_t tile_h = gpu_cfg.by * (std::max)(1, gpu_cfg.coarsen_y) + 8;
                uint64_t est_shared_bytes = static_cast<uint64_t>(tile_w * tile_h * (std::max)(1, node.bytes_per_point));
                const uint64_t shared_cap = hw.gpu.threadgroup_memory_bytes > 0 ?
                                                static_cast<uint64_t>(gtune.gpu_shared_utilization_cap *
                                                                      static_cast<double>(hw.gpu.threadgroup_memory_bytes)) :
                                                24576;

                // Ensure multi-stage producer has pure dims on all stages before staging in GPUShared.
                bool gpu_shared_stages_ok = true;
                for (int s = 0; s < num_func_stages(node); ++s) {
                    StageDimsInfo sd = extract_stage_dims(node, trace, s);
                    const StageAnalysis *sa = find_stage_analysis(node, s);
                    if (sd.pure_dims.empty() || (sa && sa->has_sequential_self_dep)) {
                        gpu_shared_stages_ok = false;
                        break;
                    }
                }

                if (mode == SubgraphPlacementMode::AggressiveFusion &&
                    innermost_thread_pos >= 0 &&
                    pointwise_out && !gather_out &&
                    gpu_shared_stages_ok &&
                    node.bytes_per_point * gpu_cfg.coarsen_x * gpu_cfg.coarsen_y <= 64) {
                    spec.placement = PlacementKind::ComputeAt;
                    spec.compute_at_func = lcp[innermost_thread_pos].func_name;
                    spec.compute_at_var = lcp[innermost_thread_pos].var_name;
                    spec.memory_type = MemoryType::Auto;
                    dist_from_root[idx] = max_consumer_dist + 1;
                    std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + innermost_thread_pos + 1);
                    populate_node_stage_schedules_and_scopes(idx, prefix);
                } else if (innermost_block_pos >= 0 &&
                           gpu_shared_stages_ok &&
                           est_shared_bytes <= shared_cap &&
                           !gather_out) {
                    spec.placement = PlacementKind::ComputeAt;
                    spec.compute_at_func = lcp[innermost_block_pos].func_name;
                    spec.compute_at_var = lcp[innermost_block_pos].var_name;
                    spec.memory_type = MemoryType::GPUShared;
                    dist_from_root[idx] = max_consumer_dist + 1;
                    std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + innermost_block_pos + 1);
                    populate_node_stage_schedules_and_scopes(idx, prefix);
                } else {
                    spec.placement = PlacementKind::ComputeRoot;
                    dist_from_root[idx] = 0;
                }
            } else {
                // CPU placement: locate parallel strip loop and inner serial scanline/tile loops in LCP.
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
                for (int k = par_pos + 1; k < static_cast<int>(lcp.size()); ++k) {
                    if (lcp[k].func_name != anchor_func) {
                        break;
                    }
                    if (is_parallel_like_annotation(lcp[k].annotation)) {
                        break;
                    }
                    if (lcp[k].annotation == LoopAnnotation::Serial) {
                        if (lcp[k].var_name.find("pg_yi") == 0 && yi_pos < 0) {
                            yi_pos = k;
                        } else if (lcp[k].var_name.find("pg_xo") == 0) {
                            xo_pos = k;
                        } else if (yi_pos < 0) {
                            yi_pos = k;
                        }
                    }
                }

                // Only stage at `xo` (inner vector chunk) when there is ZERO upstream stencil
                // expansion (`max_consumer_stencil_hops == 0`) and no update reductions (which
                // would scalarize inside `xo`); otherwise use SlidingWindow at `yi`!
                const bool safe_inner_xo = (mode == SubgraphPlacementMode::AggressiveFusion &&
                                            xo_pos > par_pos &&
                                            max_consumer_stencil_hops == 0 &&
                                            num_func_stages(node) <= 1 &&
                                            max_span_y <= 3);
                const bool want_sliding = (mode == SubgraphPlacementMode::SlidingWindow ||
                                           mode == SubgraphPlacementMode::CheckpointedChain ||
                                           (mode == SubgraphPlacementMode::AggressiveFusion && !safe_inner_xo));
                if (want_sliding && yi_pos > par_pos) {
                    spec.placement = PlacementKind::StoreAtComputeAt;
                    spec.store_at_func = anchor_func;
                    spec.store_at_var = lcp[par_pos].var_name;
                    spec.compute_at_func = anchor_func;
                    spec.compute_at_var = lcp[yi_pos].var_name;
                    spec.hoist_storage = true;

                    // Safe explicit fold_storage on direct single-consumer 2D+ pure stencil producers.
                    if (cpu_cfg.enable_explicit_fold &&
                        !node.is_wrapper &&
                        num_func_stages(node) == 1 &&
                        read_sites.size() == 1 &&
                        !gather_out) {
                        std::vector<std::string> p_args = get_pure_storage_args(node);
                        const FuncTraceSummary *ts = find_trace_summary(trace, node.name);
                        const bool non_monotonic = ts && ts->has_non_monotonic_access;
                        if (p_args.size() >= 2 && !non_monotonic && cpu_cfg.ty >= 4) {
                            int64_t span_y = max_outgoing_stencil_span(dag, node, 1);
                            int64_t y_ext = node.root_bounds.size() > 1 ? node.root_bounds[1].extent_est : 0;
                            int64_t y_safe = node.root_bounds.size() > 1 ?
                                                 min_safe_extent_for_dim(node, trace, node.root_bounds[1]) :
                                                 0;
                            const bool direct_to_anchor = (dag.nodes[read_sites[0].first].name == anchor_func);
                            if (direct_to_anchor && span_y >= 2 && span_y <= 16 &&
                                y_ext > cpu_cfg.ty * 2 && y_safe > cpu_cfg.ty) {
                                StorageFoldSpec fold;
                                fold.dim_var = p_args[1];
                                fold.factor = next_power_of_two_int(span_y + 2);
                                fold.fold_forward = true;
                                spec.fold_storage = fold;
                            }
                        }
                    }

                    dist_from_root[idx] = max_consumer_dist + 1;
                    stencil_hops_from_root[idx] = next_stencil_hops;
                    std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + yi_pos + 1);
                    populate_node_stage_schedules_and_scopes(idx, prefix);
                } else if (safe_inner_xo) {
                    const int natural_v = natural_vector_lanes(node, target, hw);
                    int64_t est_tile_pts = static_cast<int64_t>((std::max)(8, natural_v * cpu_cfg.tx_mult + 4)) *
                                           static_cast<int64_t>((std::max)(4, cpu_cfg.ty + 4));
                    int64_t est_tile_bytes = est_tile_pts * (std::max)(1, node.bytes_per_point);
                    if (est_tile_bytes <= gtune.stack_alloc_max_bytes) {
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
                    dist_from_root[idx] = max_consumer_dist + 1;
                    stencil_hops_from_root[idx] = next_stencil_hops;
                    std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + xo_pos + 1);
                    populate_node_stage_schedules_and_scopes(idx, prefix);
                } else {
                    // BalancedStrip: fuse at consumer's parallel strip loop.
                    spec.placement = PlacementKind::ComputeAt;
                    spec.compute_at_func = anchor_func;
                    spec.compute_at_var = lcp[par_pos].var_name;
                    int64_t row_w = !node.root_bounds.empty() ? (std::max)(int64_t{64}, node.root_bounds[0].extent_est) : 256;
                    int64_t est_strip_bytes = row_w * (std::max)(1, cpu_cfg.ty + 4) * (std::max)(1, node.bytes_per_point);
                    if (est_strip_bytes <= gtune.stack_alloc_max_bytes) {
                        spec.memory_type = MemoryType::Stack;
                    } else {
                        spec.hoist_storage = true;
                    }
                    dist_from_root[idx] = max_consumer_dist + 1;
                    stencil_hops_from_root[idx] = next_stencil_hops;
                    std::vector<ScopeEntry> prefix(lcp.begin(), lcp.begin() + par_pos + 1);
                    populate_node_stage_schedules_and_scopes(idx, prefix);
                }
            }
        }

        if (spec.placement == PlacementKind::ComputeRoot) {
            populate_node_stage_schedules_and_scopes(idx, {});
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
