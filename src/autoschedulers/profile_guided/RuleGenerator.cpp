#include "RuleGenerator.h"

#include "RuleHelpers.h"
#include "RuleLegality.h"
#include "RulePlacement.h"
#include "RuleReduction.h"
#include "RuleTiling.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <numeric>
#include <random>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

namespace {

struct SubgraphCharacteristics {
    bool has_stencil_edges = false;
    bool has_reductions = false;
    bool has_associative_rdom = false;
    bool has_scatter = false;
    bool has_multi_pure_dims = false;
    bool has_transposed_access = false;
    bool has_sibling_candidates = false;
    int rep_func_idx = 0;
    int64_t rep_ext_x = 256;
    int64_t rep_ext_y = 256;
    int lcm_qx = 1;
    int lcm_qy = 1;
    int active_buffers = 2;
    int64_t max_assoc_rvar_ext = 1;
    int64_t min_assoc_pure_par = 1;
};

SubgraphCharacteristics inspect_subgraph(const DAGInfo &dag, const Subgraph &sg) {
    SubgraphCharacteristics ch;
    if (!sg.func_indices.empty()) {
        ch.rep_func_idx = sg.func_indices.back();
    }
    ch.active_buffers = clamp_int(static_cast<int>(sg.func_indices.size()), 1, 8);

    for (int idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[idx];
        if (node.is_output || node.is_structural_cut) {
            ch.rep_func_idx = idx;
        }
        if (node.root_bounds.size() >= 3) {
            ch.has_multi_pure_dims = true;
        }
        ch.lcm_qx = (std::min)(64, std::lcm(ch.lcm_qx, (std::max)(1, node.align_quantum_x)));
        ch.lcm_qy = (std::min)(64, std::lcm(ch.lcm_qy, (std::max)(1, node.align_quantum_y)));

        for (const EdgeFootprint &edge : node.incoming_edges) {
            if (!edge.is_pointwise && !edge.has_data_dependent_gather) {
                ch.has_stencil_edges = true;
            }
        }
        for (const StageAnalysis &sa : node.stages) {
            if (sa.has_transposed_access) {
                ch.has_transposed_access = true;
            }
            if (!sa.rvars.empty()) {
                ch.has_reductions = true;
                if (sa.has_scatter_store || sa.motif == StageMotif::HistogramScatter) {
                    ch.has_scatter = true;
                }
                AssocCheckInfo assoc = check_update_associativity(node, sa.stage_index);
                if (assoc.associative && assoc.all_binary_self_update) {
                    for (const DimBound &rv : sa.rvars) {
                        if (rv.extent_est >= 8) {
                            ch.has_associative_rdom = true;
                            if (rv.extent_est > ch.max_assoc_rvar_ext) {
                                ch.max_assoc_rvar_ext = rv.extent_est;
                                ch.min_assoc_pure_par = sa.pure_parallelism_est;
                            }
                        }
                    }
                }
            }
        }
    }

    const FuncNode &rep = dag.nodes[ch.rep_func_idx];
    if (!rep.root_bounds.empty()) {
        ch.rep_ext_x = (std::max)(int64_t{1}, rep.root_bounds[0].extent_est);
    }
    if (rep.root_bounds.size() >= 2) {
        ch.rep_ext_y = (std::max)(int64_t{1}, rep.root_bounds[1].extent_est);
    }

    if (sg.func_indices.size() >= 3) {
        for (size_t i = 0; i < sg.func_indices.size() && !ch.has_sibling_candidates; ++i) {
            const FuncNode &na = dag.nodes[sg.func_indices[i]];
            if (na.producers.empty()) {
                continue;
            }
            for (size_t j = i + 1; j < sg.func_indices.size(); ++j) {
                const FuncNode &nb = dag.nodes[sg.func_indices[j]];
                for (const std::string &p : na.producers) {
                    if (std::find(nb.producers.begin(), nb.producers.end(), p) != nb.producers.end()) {
                        ch.has_sibling_candidates = true;
                        break;
                    }
                }
            }
        }
    }

    return ch;
}

}  // namespace

ScheduleTree generate_baseline_schedule(const DAGInfo &dag,
                                        const Target &target,
                                        const HardwareProfile &hw,
                                        const PGASTuningConfig &tuning,
                                        const ScheduleTree *locked_seed) {
    ScheduleTree tree;
    const int n_funcs = static_cast<int>(dag.nodes.size());
    tree.funcs.resize(n_funcs);

    for (int i = 0; i < n_funcs; ++i) {
        const FuncNode &node = dag.nodes[i];
        FuncScheduleSpec &spec = tree.funcs[i];
        spec.func_index = i;
        spec.func_name = node.name;

        if (is_extern_func(node)) {
            spec.placement = PlacementKind::ComputeRoot;
            spec.lock_mask = ScheduleLock::All;
            continue;
        }

        if (locked_seed != nullptr && i < static_cast<int>(locked_seed->funcs.size()) &&
            locked_seed->funcs[i].lock_mask != ScheduleLock::None) {
            spec = locked_seed->funcs[i];
            spec.func_index = i;
            spec.func_name = node.name;
            if (!spec.has_lock(ScheduleLock::Stages) && spec.placement != PlacementKind::ComputeInline) {
                CPUCandidateConfig cpu_base;
                cpu_base.lattice_level = DominanceLatticeLevel::AllRoot;
                cpu_base.allow_inline = false;
                cpu_base.tile_y = 32;
                cpu_base.fuse_outer_parallel = false;
                GPUCandidateConfig gpu_base;
                gpu_base.lattice_level = DominanceLatticeLevel::AllRoot;
                gpu_base.allow_inline = false;
                apply_rule2_canonical_tiling(spec, node, nullptr, target, hw, cpu_base, gpu_base, tuning.grammar);
                apply_rule3_rdom_decomposition(spec, node, nullptr, target, hw, cpu_base, gpu_base);
            }
            continue;
        }

        const int64_t ops = total_node_alu_ops(node);
        const int inline_wrap_cap = (std::max)(16, tuning.grammar.max_inlined_ast_ops / 3);
        const bool inline_raw_buf_wrapper = can_inline_func(node) && node.is_wrapper && node.producers.empty();
        const bool inline_input_wrap = !any_outgoing_edge_has_gather(dag, node) &&
                                       is_pure_input_boundary_wrapper(dag, node, ops, inline_wrap_cap);
        const bool inline_trivial = inline_raw_buf_wrapper || inline_input_wrap ||
                                    (can_inline_func(node) &&
                                     ops <= inline_wrap_cap / 2 &&
                                     node.consumers.size() <= 1 &&
                                     all_outgoing_edges_pointwise(dag, node) &&
                                     !any_outgoing_edge_has_gather(dag, node));

        if (inline_trivial) {
            spec.placement = PlacementKind::ComputeInline;
        } else {
            spec = build_safe_root_func_spec(node, nullptr, target, hw, tuning.grammar);
        }
    }

    apply_rule4_hardware_binding_and_legality(tree, dag, nullptr, target, hw, tuning.grammar);
    return tree;
}

std::vector<ScheduleTree> enumerate_subgraph_candidates(const DAGInfo &dag,
                                                        const TraceReport &trace,
                                                        int subgraph_id,
                                                        const Target &target,
                                                        const HardwareProfile &hw,
                                                        int max_candidates,
                                                        uint64_t seed,
                                                        const PGASTuningConfig &tuning,
                                                        const ScheduleTree *locked_seed) {
    ScheduleTree baseline = generate_baseline_schedule(dag, target, hw, tuning, locked_seed);
    Subgraph fallback_sg;
    const Subgraph *sg_ptr = resolve_subgraph(dag, subgraph_id, &fallback_sg);
    if (dag.nodes.empty() || sg_ptr == nullptr || sg_ptr->func_indices.empty()) {
        return {baseline};
    }
    const Subgraph &sg = *sg_ptr;

    // Fast path for completely locked subgraphs (e.g., frozen cold subgraphs in `mode=refine`
    // or user-anchored subgraphs in `mode=partial`).
    if (locked_seed != nullptr) {
        bool all_locked = true;
        for (int f_idx : sg.func_indices) {
            if (f_idx >= 0 && f_idx < static_cast<int>(dag.nodes.size()) &&
                !is_extern_func(dag.nodes[f_idx]) &&
                !(dag.nodes[f_idx].is_wrapper && dag.nodes[f_idx].producers.empty())) {
                if (!baseline.funcs[f_idx].has_lock(ScheduleLock::Placement | ScheduleLock::Stages | ScheduleLock::SplitFactors)) {
                    all_locked = false;
                    break;
                }
            }
        }
        if (all_locked) {
            return {baseline};
        }
    }

    const int pool_cap = (std::max)(8, (std::max)(1, max_candidates) * 4);
    const TraceReport *trace_ptr = trace.trace_succeeded ? &trace : nullptr;
    const SubgraphCharacteristics ch = inspect_subgraph(dag, sg);

    std::vector<ScheduleTree> tier1_candidates;
    std::vector<ScheduleTree> tier2_candidates;
    std::unordered_set<uint64_t> seen_hashes;

    auto emit_candidate = [&](ScheduleTree &cand, bool high_priority) {
        apply_rule4_hardware_binding_and_legality(cand, dag, trace_ptr, target, hw, tuning.grammar);
        uint64_t h = cand.structural_hash();
        if (seen_hashes.insert(h).second) {
            if (high_priority) {
                tier1_candidates.push_back(std::move(cand));
            } else {
                tier2_candidates.push_back(std::move(cand));
            }
        }
    };

    // Always seed candidate 0 with the pipeline baseline.
    {
        ScheduleTree base_copy = baseline;
        emit_candidate(base_copy, true);
    }

    if (target.has_gpu_feature()) {
        const int warp = (std::max)(16, hw.gpu.warp_or_simdgroup_width > 0 ?
                                            hw.gpu.warp_or_simdgroup_width :
                                            32);
        const int max_wg = (std::min)(tuning.grammar.portable_gpu_max_workgroup * 4,
                                      hw.gpu.max_threads_per_threadgroup > 0 ? hw.gpu.max_threads_per_threadgroup : 256);

        // Synthesize GPU block shapes algebraically from warp multiples & workgroup capacity.
        struct BlockTile {
            int bx;
            int by;
        };
        std::vector<BlockTile> block_tiles;
        for (int bx : {warp / 2, warp, warp * 2, warp * 4}) {
            if (bx < 8 || bx > max_wg) {
                continue;
            }
            for (int by : {1, 2, 4, 8, 16}) {
                int prod = bx * by;
                if (prod >= warp && prod <= (std::min)(max_wg, 256)) {
                    block_tiles.push_back({bx, by});
                }
            }
        }
        if (block_tiles.empty()) {
            block_tiles.push_back({16, 16});
        }

        const int gpu_reg_cap = max_live_ssa_unroll(dag.nodes[ch.rep_func_idx], 0, hw, /*is_gpu=*/true);
        constexpr std::array<DominanceLatticeLevel, 3> kGpuLevels = {{
            DominanceLatticeLevel::OuterTileComputeAt,
            DominanceLatticeLevel::InnerSubtileComputeAt,
            DominanceLatticeLevel::AllRoot,
        }};

        auto run_gpu_cfg = [&](const GPUCandidateConfig &gcfg, bool priority) {
            ScheduleTree cand = baseline;
            CPUCandidateConfig dummy_cpu;
            apply_rule1_placement_and_storage(cand, dag, trace_ptr, sg, target, hw, dummy_cpu, gcfg, tuning.grammar);
            emit_candidate(cand, priority);
        };

        for (DominanceLatticeLevel lvl : kGpuLevels) {
            for (size_t t = 0; t < block_tiles.size(); ++t) {
                GPUCandidateConfig gcfg;
                gcfg.bx = block_tiles[t].bx;
                gcfg.by = block_tiles[t].by;
                gcfg.lattice_level = lvl;
                run_gpu_cfg(gcfg, t < 3);
            }
        }

        if (ch.has_reductions) {
            int64_t gpu_par_target = static_cast<int64_t>((std::max)(1, hw.gpu.compute_units)) * warp;
            std::vector<int> rf_splits = synthesize_rfactor_splits(
                ch.max_assoc_rvar_ext, ch.min_assoc_pure_par, gpu_par_target, warp);
            for (int rf : rf_splits) {
                GPUCandidateConfig gcfg;
                gcfg.bx = warp;
                gcfg.by = 4;
                gcfg.lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
                gcfg.rdom_strategy = RDomStrategy::AtomicParallel;
                gcfg.rfactor_split = rf;
                run_gpu_cfg(gcfg, true);

                if (ch.has_associative_rdom) {
                    gcfg.rdom_strategy = RDomStrategy::RFactorParallel;
                    run_gpu_cfg(gcfg, true);
                }
            }
        }

        // Live-SSA-bounded thread coarsening variants.
        for (int cx = 1; cx <= (std::min)(4, gpu_reg_cap); cx *= 2) {
            for (int cy = 1; cy <= (std::max)(1, gpu_reg_cap / cx); cy *= 2) {
                if (cx == 1 && cy == 1) {
                    continue;
                }
                for (DominanceLatticeLevel lvl : kGpuLevels) {
                    for (size_t t = 0; t < (std::min)(size_t{3}, block_tiles.size()); ++t) {
                        GPUCandidateConfig gcfg;
                        gcfg.bx = block_tiles[t].bx;
                        gcfg.by = block_tiles[t].by;
                        gcfg.coarsen_x = cx;
                        gcfg.coarsen_y = cy;
                        gcfg.lattice_level = lvl;
                        run_gpu_cfg(gcfg, cx * cy <= 2 && lvl != DominanceLatticeLevel::AllRoot);
                    }
                }
            }
        }
    } else {
        // CPU Algebraic Spanning Grammar Enumeration.
        auto run_cpu_cfg = [&](const CPUCandidateConfig &ccfg, bool priority) {
            ScheduleTree cand = baseline;
            GPUCandidateConfig dummy_gpu;
            apply_rule1_placement_and_storage(cand, dag, trace_ptr, sg, target, hw, ccfg, dummy_gpu, tuning.grammar);
            if (ccfg.enable_compute_with) {
                try_apply_sibling_compute_with(cand, dag, trace_ptr, sg);
            }
            emit_candidate(cand, priority);
        };

        const FuncNode &rep_node = dag.nodes[ch.rep_func_idx];
        const int natural_v = natural_vector_lanes(rep_node, target, hw);
        const int elem_bytes = (std::max)(1, widest_output_type(rep_node).bytes());
        const int cl_bytes = hw.cache_hierarchy.cache_line_bytes > 0 ? hw.cache_hierarchy.cache_line_bytes : 64;
        const int64_t row_stride_bytes = ch.rep_ext_x * (std::max)(1, rep_node.bytes_per_point);
        const int reg_unroll_cap = max_live_ssa_unroll(rep_node, 0, hw, /*is_gpu=*/false);
        const int eff_threads = (std::max)(1, hw.core_topology.effective_threads());

        // Synthesize axis split sets strictly from IR extents/divisors, hardware boundaries, and rational q!
        const std::vector<int> vec_factors = synthesize_inner_vector_factors(
            ch.rep_ext_x, elem_bytes, natural_v, cl_bytes, (std::min)(2, tuning.grammar.max_vector_multiple));
        std::vector<int> vec_mults;
        for (int vf : vec_factors) {
            int vm = clamp_int(vf / (std::max)(1, natural_v), 1, 2);
            if (std::find(vec_mults.begin(), vec_mults.end(), vm) == vec_mults.end()) {
                vec_mults.push_back(vm);
            }
        }
        if (vec_mults.empty()) {
            vec_mults.push_back(1);
        }
        const std::vector<int> ty_factors = synthesize_outer_tile_factors(
            ch.rep_ext_y, ch.lcm_qy, row_stride_bytes, ch.active_buffers, hw, tuning.grammar);
        const std::vector<int> tx_factors = synthesize_outer_tile_factors(
            ch.rep_ext_x, std::lcm(natural_v, ch.lcm_qx),
            static_cast<int64_t>((std::max)(1, rep_node.bytes_per_point)) * 32,
            ch.active_buffers, hw, tuning.grammar);

        // 1. Span Producer-Consumer Dominance Lattice x Synthesized Y-Tile Factors x Inner SIMD Multipliers.
        for (DominanceLatticeLevel lvl : {DominanceLatticeLevel::SlidingRing,
                                          DominanceLatticeLevel::OuterTileComputeAt,
                                          DominanceLatticeLevel::AllRoot}) {
            for (int ty : ty_factors) {
                if (lvl == DominanceLatticeLevel::SlidingRing && ty <= 2) {
                    continue;
                }
                for (int vm : vec_mults) {
                    CPUCandidateConfig ccfg;
                    ccfg.lattice_level = lvl;
                    ccfg.allow_inline = true;
                    ccfg.vec_width_mult = vm;
                    ccfg.tile_y = ty;
                    ccfg.fuse_outer_parallel = true;
                    run_cpu_cfg(ccfg, lvl != DominanceLatticeLevel::AllRoot);

                    if (ch.has_stencil_edges && vm == 1 && lvl != DominanceLatticeLevel::AllRoot) {
                        // Also span materialized (non-inlined) stencil producers so 3-tap separable
                        // stencils compare `SlidingRing` / `OuterTileComputeAt` directly against `ComputeInline`.
                        CPUCandidateConfig mat_cfg = ccfg;
                        mat_cfg.allow_inline = false;
                        run_cpu_cfg(mat_cfg, true);
                    }

                    if (lvl == DominanceLatticeLevel::SlidingRing && ch.has_stencil_edges && vm == 1) {
                        CPUCandidateConfig fold_cfg = ccfg;
                        fold_cfg.allow_inline = false;
                        fold_cfg.enable_explicit_fold = true;
                        run_cpu_cfg(fold_cfg, true);
                    }
                }
            }
        }

        // 2. Span 2D Outer Tile & Column-Strip Lattice (synthesized T_x x {T_y U full_H}).
        std::vector<int> y_2d_span = ty_factors;
        if (ch.rep_ext_y > 1) {
            y_2d_span.push_back(static_cast<int>((std::min)(int64_t{4096}, ch.rep_ext_y)));
        }
        for (int tx : tx_factors) {
            if (tx <= natural_v * 2 || static_cast<int64_t>(tx) * 2 > ch.rep_ext_x) {
                continue;
            }
            for (int ty : y_2d_span) {
                if (ty < 8) {
                    continue;
                }
                for (DominanceLatticeLevel lvl : {DominanceLatticeLevel::SlidingRing,
                                                  DominanceLatticeLevel::OuterTileComputeAt}) {
                    CPUCandidateConfig ccfg;
                    ccfg.lattice_level = lvl;
                    ccfg.tile_x = tx;
                    ccfg.tile_y = ty;
                    ccfg.inner_permute_non_stride1 = ch.has_multi_pure_dims;
                    ccfg.fuse_outer_parallel = true;
                    run_cpu_cfg(ccfg, true);
                }
            }
        }

        // 3. Span L1 Cache-Line Transpose Tiling when IR partial derivatives show crossed stride-1 axes.
        if (ch.has_transposed_access) {
            for (DominanceLatticeLevel lvl : {DominanceLatticeLevel::OuterTileComputeAt,
                                              DominanceLatticeLevel::AllRoot}) {
                for (int ty : ty_factors) {
                    CPUCandidateConfig ccfg;
                    ccfg.lattice_level = lvl;
                    ccfg.tile_y = ty;
                    ccfg.transpose_tile_l1 = true;
                    ccfg.fuse_outer_parallel = true;
                    run_cpu_cfg(ccfg, true);
                }
            }
        }

        // 4. Span Secondary Pure-Axis Permutations (inner-to-tile vs outer-to-tile) for >= 3D stages.
        if (ch.has_multi_pure_dims) {
            for (DominanceLatticeLevel lvl : {DominanceLatticeLevel::SlidingRing,
                                              DominanceLatticeLevel::OuterTileComputeAt}) {
                for (int vm : vec_mults) {
                    for (int ty : ty_factors) {
                        CPUCandidateConfig ccfg;
                        ccfg.lattice_level = lvl;
                        ccfg.vec_width_mult = vm;
                        ccfg.tile_y = ty;
                        ccfg.inner_permute_non_stride1 = true;
                        ccfg.fuse_outer_parallel = false;
                        run_cpu_cfg(ccfg, true);
                    }
                }
            }
        }

        // 5. Span Inner-Subtile & Live-SSA Register-Blocked Micro-Tiles (`InnerSubtileComputeAt`).
        for (int ux = 1; ux <= (std::min)(4, reg_unroll_cap); ux *= 2) {
            const int max_uy = (std::min)(4, (std::max)(1, reg_unroll_cap / ux));
            for (int uy : {1, max_uy}) {
                for (int ty : ty_factors) {
                    CPUCandidateConfig ccfg;
                    ccfg.lattice_level = DominanceLatticeLevel::InnerSubtileComputeAt;
                    ccfg.unroll_x = ux;
                    ccfg.unroll_y = uy;
                    ccfg.tile_y = (uy > 1) ? uy : ty;
                    ccfg.fuse_outer_parallel = true;
                    run_cpu_cfg(ccfg, ux >= 2 && uy >= 2);
                }
            }
        }

        // 6. Span Parallelism-Deficit `.rfactor()` & `.atomic()` Reductions.
        if (ch.has_reductions) {
            if (ch.has_associative_rdom) {
                const int64_t target_par = static_cast<int64_t>(
                    std::ceil(tuning.grammar.parallel_deficit_core_mult * eff_threads));
                std::vector<int> rf_splits = synthesize_rfactor_splits(
                    ch.max_assoc_rvar_ext, ch.min_assoc_pure_par, target_par, natural_v);
                for (int rf : rf_splits) {
                    for (DominanceLatticeLevel lvl : {DominanceLatticeLevel::OuterTileComputeAt,
                                                      DominanceLatticeLevel::AllRoot}) {
                        CPUCandidateConfig ccfg;
                        ccfg.lattice_level = lvl;
                        ccfg.tile_y = ty_factors[ty_factors.size() / 2];
                        ccfg.rdom_strategy = RDomStrategy::RFactorParallel;
                        ccfg.rfactor_split = rf;
                        run_cpu_cfg(ccfg, true);
                    }
                }
            }

            if (ch.has_scatter) {
                for (DominanceLatticeLevel lvl : {DominanceLatticeLevel::OuterTileComputeAt,
                                                  DominanceLatticeLevel::AllRoot}) {
                    for (bool perm : {false, true}) {
                        CPUCandidateConfig ccfg;
                        ccfg.lattice_level = lvl;
                        ccfg.tile_y = ty_factors[ty_factors.size() / 2];
                        ccfg.inner_permute_non_stride1 = perm;
                        ccfg.rdom_strategy = RDomStrategy::AtomicParallel;
                        run_cpu_cfg(ccfg, true);

                        if (perm) {
                            ccfg.rdom_strategy = RDomStrategy::RegisterAccum;
                            run_cpu_cfg(ccfg, true);
                        }
                    }
                }
            }
        }

        // 7. Span Sibling `compute_with` Fusion when independent stages share producers.
        if (ch.has_sibling_candidates) {
            for (DominanceLatticeLevel lvl : {DominanceLatticeLevel::OuterTileComputeAt,
                                              DominanceLatticeLevel::AllRoot}) {
                for (int ty : ty_factors) {
                    CPUCandidateConfig ccfg;
                    ccfg.lattice_level = lvl;
                    ccfg.tile_y = ty;
                    ccfg.enable_compute_with = true;
                    run_cpu_cfg(ccfg, false);
                }
            }
        }
    }

    // Assemble final candidate pool up to `pool_cap`, prioritizing Tier 1 archetypes
    // and deterministically sampling remaining diversity from Tier 2 via `seed`.
    std::vector<ScheduleTree> pool;
    pool.reserve((std::min)(static_cast<size_t>(pool_cap),
                            tier1_candidates.size() + tier2_candidates.size()));

    for (size_t i = 0; i < tier1_candidates.size() && static_cast<int>(pool.size()) < pool_cap; ++i) {
        pool.push_back(std::move(tier1_candidates[i]));
    }

    const int remaining_slots = pool_cap - static_cast<int>(pool.size());
    if (remaining_slots > 0 && !tier2_candidates.empty()) {
        if (static_cast<int>(tier2_candidates.size()) <= remaining_slots) {
            for (ScheduleTree &c : tier2_candidates) {
                pool.push_back(std::move(c));
            }
        } else {
            std::vector<size_t> order(tier2_candidates.size());
            for (size_t i = 0; i < order.size(); ++i) {
                order[i] = i;
            }
            std::mt19937_64 rng(seed ^ (static_cast<uint64_t>(subgraph_id + 1) * 0x9E3779B97F4A7C15ULL));
            std::shuffle(order.begin(), order.end(), rng);
            order.resize(static_cast<size_t>(remaining_slots));
            std::sort(order.begin(), order.end());
            for (size_t idx : order) {
                pool.push_back(std::move(tier2_candidates[idx]));
            }
        }
    }

    if (pool.empty()) {
        pool.push_back(std::move(baseline));
    }
    return pool;
}

ScheduleTree graft_subgraph_schedules(const DAGInfo &dag,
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
            const std::string &fname = dag.nodes[f_idx].name;
            if (f_idx < static_cast<int>(src_tree.funcs.size()) &&
                src_tree.funcs[f_idx].func_name == fname) {
                grafted.funcs[f_idx] = src_tree.funcs[f_idx];
                grafted.funcs[f_idx].func_index = f_idx;
                assigned[f_idx] = 1;
            } else if (const FuncScheduleSpec *found = src_tree.find_func(fname)) {
                grafted.funcs[f_idx] = *found;
                grafted.funcs[f_idx].func_index = f_idx;
                assigned[f_idx] = 1;
            }
        }
    }

    // Fallback for any function not explicitly listed in `dag.subgraphs[s].func_indices`.
    for (int i = 0; i < n_funcs; ++i) {
        if (assigned[i]) {
            continue;
        }
        const FuncNode &node = dag.nodes[i];
        const int sg_id = node.subgraph_id;
        if (sg_id >= 0 && sg_id < static_cast<int>(per_subgraph_trees.size())) {
            const ScheduleTree &src = per_subgraph_trees[sg_id];
            if (i < static_cast<int>(src.funcs.size()) && src.funcs[i].func_name == node.name) {
                grafted.funcs[i] = src.funcs[i];
                grafted.funcs[i].func_index = i;
                assigned[i] = 1;
            } else if (const FuncScheduleSpec *found = src.find_func(node.name)) {
                grafted.funcs[i] = *found;
                grafted.funcs[i].func_index = i;
                assigned[i] = 1;
            }
        }
        if (!assigned[i] && !per_subgraph_trees.empty()) {
            if (const FuncScheduleSpec *found = per_subgraph_trees[0].find_func(node.name)) {
                grafted.funcs[i] = *found;
                grafted.funcs[i].func_index = i;
                assigned[i] = 1;
            }
        }
        if (!assigned[i]) {
            grafted.funcs[i].func_index = i;
            grafted.funcs[i].func_name = node.name;
            grafted.funcs[i].placement = PlacementKind::ComputeRoot;
            grafted.funcs[i].tile_x = 1;
            grafted.funcs[i].tile_y = 1;
            grafted.funcs[i].unroll_factor = 1;
        }
    }

    // Verify cross-subgraph loop targets remain present on grafted consumers.
    for (int i = 0; i < n_funcs; ++i) {
        FuncScheduleSpec &spec = grafted.funcs[i];
        spec.func_index = i;
        spec.func_name = dag.nodes[i].name;
        if (spec.placement != PlacementKind::ComputeAt &&
            spec.placement != PlacementKind::StoreAtComputeAt) {
            continue;
        }

        const FuncNode *target_node = dag.find_node(spec.compute_at_func);
        bool target_ok = target_node != nullptr && !is_extern_func(*target_node);
        if (target_ok) {
            const FuncScheduleSpec &tspec = grafted.funcs[target_node->topo_index];
            if (tspec.placement == PlacementKind::ComputeInline) {
                target_ok = false;
            } else {
                bool found_comp = false;
                bool found_store = (spec.placement != PlacementKind::StoreAtComputeAt);
                int n_st = num_func_stages(*target_node);
                for (int s = 0; s < n_st; ++s) {
                    StageScheduleSpec empty_s;
                    empty_s.stage_index = s;
                    const StageScheduleSpec *s_ptr = &empty_s;
                    for (const StageScheduleSpec &cs : tspec.stages) {
                        if (cs.stage_index == s) {
                            s_ptr = &cs;
                            break;
                        }
                    }
                    SimulatedStage sim = simulate_stage_loops(*target_node, nullptr, *s_ptr);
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
                target_ok = found_comp && found_store;
            }
        }

        if (!target_ok) {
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
    }

    return grafted;
}

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
