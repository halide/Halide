#include "synthesis/Candidates.h"

#include "analysis/Dataflow.h"
#include "hardware/Model.h"
#include "schedule/Guards.h"
#include "synthesis/CandidateConfig.h"
#include "synthesis/Legality.h"
#include "synthesis/Placement.h"
#include "synthesis/Reduction.h"
#include "synthesis/Tiling.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Distinct inner-vector width multipliers (1 or 2 natural vectors) of `synthesize_inner_vector_factors`.
std::vector<int> cpu_vec_mults(const SubgraphCharacteristics &ch, int elem_bytes, int natural_v, int cl_bytes,
                               const GrammarConfig &gtune) {
    const std::vector<int> vec_factors = synthesize_inner_vector_factors(
        ch.rep_ext_x, elem_bytes, natural_v, cl_bytes, (std::min)(2, gtune.max_vector_multiple));
    std::vector<int> vec_mults;
    for (int vf : vec_factors) {
        const int vm = clamp_int(vf / (std::max)(1, natural_v), 1, 2);
        if (std::find(vec_mults.begin(), vec_mults.end(), vm) == vec_mults.end()) {
            vec_mults.push_back(vm);
        }
    }
    if (vec_mults.empty()) {
        vec_mults.push_back(1);
    }
    return vec_mults;
}

// Enumerates CPU schedule candidates across dominance lattice levels, cache-aware 1D/2D tiles,
// transpose tiles, >=3D axis permutations, live-SSA micro-tiles, reductions, and `compute_with`,
// appending deduplicated candidates into `buckets`. Each member function is one family of
// candidates; `enumerate_cpu_subgraph_candidates` runs them in priority order.
struct CpuCandidateEnumerator {
    const FuncGraphInfo &dag;
    const TraceReport *trace_ptr;
    const Subgraph &sg;
    const SubgraphCharacteristics &ch;
    const ScheduleTree &baseline;
    const Target &target;
    const HardwareModel &hw_model;
    const GrammarConfig &gtune;
    CandidateBuckets &buckets;

    const HardwareProfile &hw = hw_model.raw_profile;
    const FuncNode &rep_node = dag.nodes[ch.rep_func_idx];
    const int natural_v = natural_vector_lanes(rep_node, hw);
    const int elem_bytes = (std::max)(1, widest_output_type(rep_node).bytes());
    const int cl_bytes = hw.cache_hierarchy.cache_line_bytes > 0 ? hw.cache_hierarchy.cache_line_bytes : 64;
    const int64_t row_stride_bytes = ch.rep_ext_x * (std::max)(1, rep_node.bytes_per_point);
    const int reg_unroll_cap = max_live_ssa_unroll(rep_node, 0, hw, /*is_gpu=*/false);
    const int eff_threads = (std::max)(1, hw.core_topology.effective_threads());
    const std::vector<int> vec_mults = cpu_vec_mults(ch, elem_bytes, natural_v, cl_bytes, gtune);
    const std::vector<int> ty_factors = synthesize_outer_tile_factors(
        ch.rep_ext_y, ch.lcm_qy, row_stride_bytes, ch.active_buffers, hw, gtune);
    const std::vector<int> tx_factors = synthesize_outer_tile_factors(
        ch.rep_ext_x, std::lcm(natural_v, ch.lcm_qx),
        static_cast<int64_t>((std::max)(1, rep_node.bytes_per_point)) * 32,
        ch.active_buffers, hw, gtune);

    void run_cpu_cfg(const CPUCandidateConfig &ccfg, bool priority) const {
        ScheduleTree cand = baseline;
        GPUCandidateConfig dummy_gpu;
        apply_placement_and_storage(cand, dag, trace_ptr, sg, target, hw, ccfg, dummy_gpu, gtune);
        if (ccfg.enable_compute_with) {
            try_apply_sibling_compute_with(cand, dag, trace_ptr, sg);
        }
        const bool try_guarded = (priority && dag.subgraphs.size() <= 2 && dag.nodes.size() < 10);
        ScheduleTree guarded;
        if (try_guarded) {
            guarded = cand;
        }
        const uint64_t orig_hash = cand.structural_hash();
        emit_unique_candidate(cand, priority, dag, trace_ptr, target, hw, gtune, buckets);
        // For compact <=2-subgraph CPU pipelines (<10 nodes), Phase 3a compiles `.specialize()`
        // fast paths directly; attach synthesized buffer/scalar guards onto priority candidates
        // so sub-ms CPU kernels do not depend on Phase 4 budget to discover them.
        if (try_guarded) {
            synthesize_fast_path_guards(guarded, dag, gtune);
            if (guarded.structural_hash() != orig_hash) {
                emit_unique_candidate(guarded, /*priority=*/true, dag, trace_ptr, target, hw, gtune, buckets);
            }
        }
    }

    // `TensorTiler` CPU 2D/3D channel-first contraction micro-kernels: multi-vector `(uc, ux, uy)`
    // register-blocked accumulators (`4x5x1` = 20 accumulators needs 32 vector registers), at the
    // inner subtile and at the outer tile so upstream producers fuse at the spatial L1 tile.
    void channel_first_micro_kernels() {
        if (ch.has_associative_rdom && !ch.has_scatter && ch.has_reuse_axis && gtune.enable_reuse_matrix_axis) {
            struct CpuMicroTile {
                int uc;
                int ux;
                int uy;
            };
            std::vector<CpuMicroTile> micro_tiles;
            if (hw.simd.num_vector_registers >= 32) {
                micro_tiles.push_back({4, 5, 1});
                micro_tiles.push_back({4, 4, 1});
            }
            micro_tiles.push_back({3, 4, 1});
            micro_tiles.push_back({4, 3, 1});
            micro_tiles.push_back({2, 3, 2});
            micro_tiles.push_back({2, 4, 2});
            micro_tiles.push_back({1, 4, 3});
            const int base_ty = ty_factors.empty() ? 8 : ty_factors.front();
            for (const auto &mt : micro_tiles) {
                for (DominanceLatticeLevel lvl : {DominanceLatticeLevel::InnerSubtileComputeAt,
                                                  DominanceLatticeLevel::OuterTileComputeAt}) {
                    CPUCandidateConfig ccfg;
                    ccfg.lattice_level = lvl;
                    ccfg.unroll_c = mt.uc;
                    ccfg.unroll_x = mt.ux;
                    ccfg.unroll_y = mt.uy;
                    ccfg.tile_x = (lvl == DominanceLatticeLevel::OuterTileComputeAt) ? (mt.ux * 4) : 0;
                    ccfg.tile_y = (lvl == DominanceLatticeLevel::OuterTileComputeAt) ? (std::max)(base_ty, mt.uy * 4) : mt.uy;
                    ccfg.prefer_reuse_axis = true;
                    ccfg.fuse_outer_parallel = true;
                    if (mt.uc == 4 && mt.ux == 5 && lvl == DominanceLatticeLevel::InnerSubtileComputeAt) {
                        ccfg.rvar_chunk = 0;
                        run_cpu_cfg(ccfg, /*priority=*/true);
                    }
                    ccfg.rvar_chunk = (std::max)(natural_v * mt.uc, gtune.rvar_stage_chunk_size);
                    run_cpu_cfg(ccfg, /*priority=*/true);
                }
            }
        }
    }

    // Producer-consumer dominance lattice x Y-strip factors x inner SIMD width multipliers.
    void lattice_strips() {
        bool emitted_prio_async = false;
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

                    if (ch.has_multi_pure_dims && vm == 1 && lvl != DominanceLatticeLevel::AllRoot) {
                        CPUCandidateConfig perm_cfg = ccfg;
                        perm_cfg.inner_permute_non_stride1 = true;
                        run_cpu_cfg(perm_cfg, true);
                    }

                    if (ch.has_stencil_edges && vm == 1 && lvl != DominanceLatticeLevel::AllRoot &&
                        sg.func_indices.size() <= 8) {
                        // Compare materialized ring/tile buffers directly against inlined small stencils
                        // on compact subgraphs (never forcing 25+ pointwise helper allocations on deep DAGs).
                        CPUCandidateConfig mat_cfg = ccfg;
                        mat_cfg.allow_inline = false;
                        run_cpu_cfg(mat_cfg, true);
                    }

                    if (lvl == DominanceLatticeLevel::SlidingRing && ch.has_stencil_edges && vm == 1) {
                        CPUCandidateConfig fold_cfg = ccfg;
                        fold_cfg.allow_inline = false;
                        fold_cfg.enable_explicit_fold = true;
                        run_cpu_cfg(fold_cfg, true);

                        if (gtune.enable_cpu_async && ty >= 8) {
                            CPUCandidateConfig async_cfg = fold_cfg;
                            async_cfg.enable_async_ring = true;
                            run_cpu_cfg(async_cfg, !emitted_prio_async);
                            emitted_prio_async = true;
                        }
                    }
                    if (ch.has_external_producers && gtune.cpu_prefetch_offset > 0 && vm == 1 &&
                        lvl != DominanceLatticeLevel::AllRoot) {
                        CPUCandidateConfig pf_cfg = ccfg;
                        pf_cfg.enable_prefetch = true;
                        run_cpu_cfg(pf_cfg, false);
                    }
                }
            }
        }
    }

    // 2D outer tile & column-strip lattice (T_x x {T_y U full_H}), including L1-compact
    // `8*natural_v x 8` (`64x8` on AVX2 = 2 KB/buffer) tiles for multi-offset `RVar` stencils.
    void outer_2d_tiles() {
        std::vector<int> tx_2d_span = tx_factors;
        const int l1_tx = natural_v * 8;
        if (l1_tx >= 32 && static_cast<int64_t>(l1_tx) * 2 <= ch.rep_ext_x &&
            std::find(tx_2d_span.begin(), tx_2d_span.end(), l1_tx) == tx_2d_span.end()) {
            tx_2d_span.insert(tx_2d_span.begin(), l1_tx);
        }
        std::vector<int> y_2d_span = ty_factors;
        if (ch.rep_ext_y >= 16 && std::find(y_2d_span.begin(), y_2d_span.end(), 8) == y_2d_span.end()) {
            y_2d_span.insert(y_2d_span.begin(), 8);
        }
        if (ch.rep_ext_y > 1) {
            y_2d_span.push_back(static_cast<int>((std::min)(int64_t{4096}, ch.rep_ext_y)));
        }
        // Synthesize a core-balanced 1-task-per-core 2D grid (`w/4 x h/(cores/4)`) on large 2D spatial
        // pipelines so multi-stage stencils minimize horizontal apron recomputation and task overhead.
        if (ch.rep_ext_x >= 512 && ch.rep_ext_y >= 512 && eff_threads >= 8) {
            const int nx = 4;
            const int ny = (std::max)(2, eff_threads / nx);
            const int tx_core = ((static_cast<int>(ch.rep_ext_x) / nx + natural_v - 1) / natural_v) * natural_v;
            const int ty_core = (std::max)(16, static_cast<int>(ch.rep_ext_y) / ny);
            if (tx_core >= natural_v * 4 && static_cast<int64_t>(tx_core) * 2 <= ch.rep_ext_x) {
                CPUCandidateConfig core_cfg;
                core_cfg.lattice_level = DominanceLatticeLevel::SlidingRing;
                core_cfg.tile_x = tx_core;
                core_cfg.tile_y = ty_core;
                core_cfg.vec_width_mult = 1;
                core_cfg.inner_permute_non_stride1 = ch.has_multi_pure_dims;
                core_cfg.fuse_outer_parallel = true;
                run_cpu_cfg(core_cfg, /*priority=*/true);
            }
        }
        for (int tx : tx_2d_span) {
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

                    if (lvl == DominanceLatticeLevel::SlidingRing && ch.has_stencil_edges) {
                        CPUCandidateConfig fold_2d_cfg = ccfg;
                        fold_2d_cfg.allow_inline = false;
                        fold_2d_cfg.enable_explicit_fold = true;
                        run_cpu_cfg(fold_2d_cfg, true);
                    }
                }
            }
        }
    }

    // L1 cache-line transpose tiling when stages exhibit crossed stride-1 accesses.
    void transpose_tiles() {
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
    }

    // Secondary pure-axis permutations (inner-to-tile vs outer-to-tile) for >= 3D stages.
    void axis_permutations() {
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
    }

    // Inner-subtile & 2D/3D register-blocked micro-tiles (`ux * uy * uc <= acc_reg_cap`).
    void register_micro_tiles() {
        const int acc_reg_cap = clamp_int(
            static_cast<int>(std::floor(gtune.register_accum_utilization_cap *
                                        (std::max)(8, hw.simd.num_vector_registers))),
            2, 24);
        const int max_rdim = (std::max)(1, gtune.max_register_tile_dim);
        const bool is_contraction_sg = ch.has_associative_rdom && !ch.has_scatter;
        const int ux_cap = is_contraction_sg ? max_rdim : (std::min)(max_rdim, reg_unroll_cap);

        std::vector<int> ux_cands;
        for (int ux = 1; ux <= ux_cap; ++ux) {
            if (ux <= 2 || ux == 3 || (ux & (ux - 1)) == 0) {
                ux_cands.push_back(ux);
            }
        }
        for (int ux : ux_cands) {
            const int eff_cap = is_contraction_sg ? acc_reg_cap : reg_unroll_cap;
            const int max_uy = (std::min)(max_rdim, (std::max)(1, eff_cap / ux));
            std::vector<int> uy_cands = {1};
            if (max_uy >= 2) {
                uy_cands.push_back(2);
            }
            if (max_uy >= 4 && max_uy != 2) {
                uy_cands.push_back(4);
            }
            if (max_uy > 4) {
                uy_cands.push_back(max_uy);
            }
            for (int uy : uy_cands) {
                const int max_uc = (is_contraction_sg && ch.has_multi_pure_dims) ?
                                       ((acc_reg_cap >= 20 && natural_v <= 4 && uy == 1) ?
                                            (std::min)(4, (std::max)(1, eff_cap / ux)) :
                                            (std::min)(2, (std::max)(1, eff_cap / (ux * uy)))) :
                                       1;
                for (int uc = 1; uc <= max_uc; ++uc) {
                    for (int ty : ty_factors) {
                        if (uy > 1 && ty != ty_factors.front()) {
                            continue;
                        }
                        CPUCandidateConfig ccfg;
                        ccfg.lattice_level = DominanceLatticeLevel::InnerSubtileComputeAt;
                        ccfg.unroll_x = ux;
                        ccfg.unroll_y = uy;
                        ccfg.unroll_c = uc;
                        ccfg.tile_y = (uy > 1) ? uy : ty;
                        ccfg.fuse_outer_parallel = true;
                        run_cpu_cfg(ccfg, ux >= 2 && (uy >= 2 || uc >= 2));

                        if (is_contraction_sg && ux >= 2 && (uy >= 2 || uc >= 2)) {
                            if (ch.has_reuse_axis && gtune.enable_reuse_matrix_axis) {
                                CPUCandidateConfig reuse_no_chunk = ccfg;
                                reuse_no_chunk.prefer_reuse_axis = true;
                                run_cpu_cfg(reuse_no_chunk, true);
                            }
                            ccfg.rvar_chunk = (std::max)(natural_v * ux, gtune.rvar_stage_chunk_size);
                            run_cpu_cfg(ccfg, true);

                            if (ch.has_reuse_axis && gtune.enable_reuse_matrix_axis) {
                                CPUCandidateConfig reuse_cfg = ccfg;
                                reuse_cfg.prefer_reuse_axis = true;
                                run_cpu_cfg(reuse_cfg, true);
                            }
                        }
                    }
                }
            }
        }
    }

    // Parallelism-deficit `.rfactor()` & `.atomic()` reductions.
    void reductions() {
        if (ch.has_reductions) {
            if (ch.has_associative_rdom) {
                const int64_t target_par = static_cast<int64_t>(
                    std::ceil(gtune.parallel_deficit_core_mult * eff_threads));
                const std::vector<int> rf_splits = synthesize_rfactor_splits(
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

                            // Privatize the row/slice histogram in an L1 `Stack` `SelfWrapRoot` virtual node.
                            CPUCandidateConfig sw_cfg = ccfg;
                            sw_cfg.self_wrap_scatter = true;
                            run_cpu_cfg(sw_cfg, /*priority=*/true);
                        }
                    }
                }
            }
        }
    }

    // Sibling `compute_with` fusion when independent stages share producers.
    void sibling_fusion() {
        if (ch.has_sibling_candidates) {
            for (DominanceLatticeLevel lvl : {DominanceLatticeLevel::SlidingRing,
                                              DominanceLatticeLevel::OuterTileComputeAt,
                                              DominanceLatticeLevel::AllRoot}) {
                for (int ty : ty_factors) {
                    CPUCandidateConfig ccfg;
                    ccfg.lattice_level = lvl;
                    ccfg.allow_inline = false;
                    ccfg.tile_y = ty;
                    ccfg.enable_compute_with = true;
                    run_cpu_cfg(ccfg, lvl == DominanceLatticeLevel::SlidingRing && ty == ty_factors.front());
                }
            }
        }
    }
};

}  // namespace

void enumerate_cpu_subgraph_candidates(const FuncGraphInfo &dag,
                                       const TraceReport *trace_ptr,
                                       const Subgraph &sg,
                                       const SubgraphCharacteristics &ch,
                                       const ScheduleTree &baseline,
                                       const Target &target,
                                       const HardwareModel &hw_model,
                                       const GrammarConfig &gtune,
                                       CandidateBuckets &buckets) {
    CpuCandidateEnumerator e{dag, trace_ptr, sg, ch, baseline, target, hw_model, gtune, buckets};
    e.channel_first_micro_kernels();
    e.lattice_strips();
    e.outer_2d_tiles();
    e.transpose_tiles();
    e.axis_permutations();
    e.register_micro_tiles();
    e.reductions();
    e.sibling_fusion();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
