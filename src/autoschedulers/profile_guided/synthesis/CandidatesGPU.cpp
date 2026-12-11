#include "synthesis/Candidates.h"

#include "analysis/Dataflow.h"
#include "hardware/Model.h"
#include "synthesis/CandidateConfig.h"
#include "synthesis/Legality.h"
#include "synthesis/Placement.h"
#include "synthesis/Reduction.h"
#include "synthesis/Tiling.h"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

struct BlockTile {
    int bx = 16;
    int by = 16;
};

// Synthesizes 2D GPU threadblock tile shapes `(bx, by)` from warp multiples and workgroup
// thread capacity. Guarantees at least one tile (`{16, 16}` fallback).
// Inputs: `hw`, `gtune`. Outputs: ordered `BlockTile` vector. Side effects: none.
std::vector<BlockTile> synthesize_gpu_block_tiles(const HardwareProfile &hw,
                                                  const GrammarConfig &gtune) {
    const int warp = (std::max)(16, hw.gpu.warp_or_simdgroup_width > 0 ?
                                        hw.gpu.warp_or_simdgroup_width :
                                        32);
    const int max_wg = (std::min)(gtune.portable_gpu_max_workgroup * 4,
                                  hw.gpu.max_threads_per_threadgroup > 0 ?
                                      hw.gpu.max_threads_per_threadgroup :
                                      256);
    const int prod_cap = (std::min)(max_wg, 256);

    std::vector<BlockTile> block_tiles;
    for (int bx : {warp, warp * 2, warp / 2, warp * 4}) {
        if (bx < 8 || bx > max_wg) {
            continue;
        }
        for (int by : {1, 2, 4, 8, 16}) {
            const int prod = bx * by;
            if (prod >= warp && prod <= prod_cap) {
                block_tiles.push_back({bx, by});
            }
        }
    }
    if (block_tiles.empty()) {
        block_tiles.push_back({16, 16});
    }
    return block_tiles;
}

constexpr std::array<DominanceLatticeLevel, 3> kGpuLevels = {{
    DominanceLatticeLevel::OuterTileComputeAt,
    DominanceLatticeLevel::InnerSubtileComputeAt,
    DominanceLatticeLevel::AllRoot,
}};

// Enumerates GPU schedule candidates across dominance lattice levels, threadblock tiles,
// reduction decomposition strategies, and live-SSA-bounded thread coarsening factors, appending
// deduplicated candidates into `buckets`. Each member function is one family of candidates;
// `enumerate_gpu_subgraph_candidates` runs them in priority order.
struct GpuCandidateEnumerator {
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
    const bool has_async_copy =
        gtune.enable_gpu_shared_async && !hw_model.caps.async_copy_units.empty();
    const bool has_gpu_lanes = hw_model.caps.supports_gpu_lanes;
    const int warp = (std::max)(16, hw_model.caps.warp_width);
    const std::vector<BlockTile> block_tiles = synthesize_gpu_block_tiles(hw, gtune);
    const int gpu_reg_cap = max_live_ssa_unroll(
        dag.nodes[ch.rep_func_idx], 0, hw, /*is_gpu=*/true, gtune.register_accum_utilization_cap);
    const int max_rdim = (std::max)(1, gtune.max_register_tile_dim);
    const int coarsen_cap = (ch.has_associative_rdom && !ch.has_scatter) ?
                                max_rdim :
                                (std::min)(max_rdim, gpu_reg_cap);

    void run_gpu_cfg(const GPUCandidateConfig &gcfg, bool priority) const {
        ScheduleTree cand = baseline;
        CPUCandidateConfig dummy_cpu;
        apply_placement_and_storage(cand, dag, trace_ptr, sg, target, hw, dummy_cpu, gcfg, gtune);
        if (gcfg.enable_compute_with) {
            try_apply_sibling_compute_with(cand, dag, trace_ptr, sg);
        }
        emit_unique_candidate(cand, priority, dag, trace_ptr, target, hw, gtune, buckets);
    }

    // `TensorTiler` multi-warp reuse-matrix contractions (+ `GPUShared` / `GPUSharedAsync`).
    void reuse_matrix_contractions() {
        if (ch.has_reuse_axis && gtune.enable_reuse_matrix_axis && !ch.has_scatter) {
            for (int cta_warps : {4, 8, 1}) {
                for (int cxy : {4, 2}) {
                    if (cxy > max_rdim) {
                        continue;
                    }
                    GPUCandidateConfig gcfg;
                    gcfg.bx = warp;
                    gcfg.by = cta_warps;
                    gcfg.coarsen_x = cxy;
                    gcfg.coarsen_y = cxy;
                    gcfg.lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
                    gcfg.prefer_reuse_axis = true;
                    gcfg.stage_rvar_in_shared = true;
                    gcfg.rvar_chunk = gtune.rvar_stage_chunk_size;
                    gcfg.use_gpu_lanes = has_gpu_lanes;
                    run_gpu_cfg(gcfg, /*priority=*/true);

                    if (has_async_copy) {
                        GPUCandidateConfig async_cfg = gcfg;
                        async_cfg.use_async_shared_copy = true;
                        run_gpu_cfg(async_cfg, /*priority=*/true);
                    }
                }
            }
        }
    }

    // High-arithmetic-intensity coarsened `(cx, cy)` register-tiled + `GPUShared` panel candidates
    // (including `4x8`, `8x4`, and `8x8` 32..64-register GEMM tiles) first so `max_candidates`
    // never truncates register-blocked contractions.
    void coarsened_register_tiles() {
        if ((ch.has_associative_rdom || ch.has_rvar_bound_producer) && !ch.has_scatter && coarsen_cap >= 2) {
            // Order 128-thread (`{16, 8}`, `{32, 4}`) and 256-thread CTAs ahead of 64-thread CTAs so
            // 4-warp (`64x64`) register-blocked GEMM/contraction tiles take top priority slots.
            std::vector<BlockTile> prio_tiles;
            for (int target_prod : {128, 256, 64}) {
                for (const BlockTile &bt : block_tiles) {
                    if (bt.bx <= warp && bt.bx * bt.by == target_prod) {
                        bool dup_prod = false;
                        for (const BlockTile &ebt : prio_tiles) {
                            if (ebt.bx == bt.bx && ebt.by == bt.by) {
                                dup_prod = true;
                                break;
                            }
                        }
                        if (!dup_prod && prio_tiles.size() < 4) {
                            prio_tiles.push_back(bt);
                        }
                    }
                }
            }
            if (prio_tiles.empty() && !block_tiles.empty()) {
                prio_tiles.push_back(block_tiles[0]);
            }
            int num_input_bufs = 0;
            for (const Argument &arg : dag.inferred_args) {
                if (arg.is_input() && arg.is_buffer()) {
                    ++num_input_bufs;
                }
            }
            const bool is_multi_operand_contraction =
                (num_input_bufs >= 2 && sg.func_indices.size() <= 8);
            const std::array<std::pair<int, int>, 6> kRegTiles = {{{4, 8}, {8, 4}, {8, 8}, {4, 4}, {4, 2}, {2, 2}}};
            for (size_t rt_idx = 0; rt_idx < kRegTiles.size(); ++rt_idx) {
                const auto [cx, cy] = kRegTiles[rt_idx];
                if (!is_multi_operand_contraction && cx * cy > 16) {
                    continue;
                }
                if (cx > coarsen_cap || cy > coarsen_cap ||
                    (!ch.has_associative_rdom && cx * cy > gpu_reg_cap)) {
                    continue;
                }
                for (size_t bt_idx = 0; bt_idx < prio_tiles.size(); ++bt_idx) {
                    const BlockTile &bt = prio_tiles[bt_idx];
                    for (int rchunk : {32, gtune.rvar_stage_chunk_size}) {
                        const bool reg_prio = (rt_idx < 3 && bt_idx < 2);
                        GPUCandidateConfig gcfg;
                        gcfg.bx = bt.bx;
                        gcfg.by = bt.by;
                        gcfg.coarsen_x = cx;
                        gcfg.coarsen_y = cy;
                        gcfg.lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
                        gcfg.stage_rvar_in_shared = true;
                        gcfg.rvar_chunk = rchunk;
                        run_gpu_cfg(gcfg, /*priority=*/reg_prio);

                        if (has_async_copy) {
                            GPUCandidateConfig async_cfg = gcfg;
                            async_cfg.use_async_shared_copy = true;
                            run_gpu_cfg(async_cfg, /*priority=*/reg_prio);
                        }

                        if (has_gpu_lanes && gcfg.bx == warp &&
                            rchunk == gtune.rvar_stage_chunk_size) {
                            GPUCandidateConfig lane_cfg = gcfg;
                            lane_cfg.use_gpu_lanes = true;
                            lane_cfg.use_async_shared_copy = has_async_copy;
                            run_gpu_cfg(lane_cfg, /*priority=*/reg_prio);
                        }
                    }
                }
            }
        }
    }

    // Uncoarsened lattice x threadblock sweep.
    void lattice_block_sweep() {
        for (DominanceLatticeLevel lvl : kGpuLevels) {
            for (size_t t = 0; t < block_tiles.size(); ++t) {
                GPUCandidateConfig gcfg;
                gcfg.bx = block_tiles[t].bx;
                gcfg.by = block_tiles[t].by;
                gcfg.lattice_level = lvl;
                const bool base_prio =
                    (lvl == DominanceLatticeLevel::OuterTileComputeAt && t < 2) ||
                    (lvl != DominanceLatticeLevel::OuterTileComputeAt && t == 0);
                run_gpu_cfg(gcfg, base_prio);

                if ((ch.has_stencil_edges || ch.has_associative_rdom ||
                     ch.has_rvar_bound_producer || ch.has_external_producers) &&
                    t < 2 && lvl != DominanceLatticeLevel::InnerSubtileComputeAt) {
                    GPUCandidateConfig sh_cfg = gcfg;
                    sh_cfg.stage_rvar_in_shared = true;
                    sh_cfg.rvar_chunk = gtune.rvar_stage_chunk_size;
                    run_gpu_cfg(sh_cfg, lvl == DominanceLatticeLevel::OuterTileComputeAt);

                    if (ch.has_stencil_edges && lvl == DominanceLatticeLevel::OuterTileComputeAt && t == 0) {
                        GPUCandidateConfig cwith_sh = sh_cfg;
                        cwith_sh.enable_compute_with = true;
                        run_gpu_cfg(cwith_sh, /*priority=*/true);
                    }

                    if (has_async_copy &&
                        lvl == DominanceLatticeLevel::OuterTileComputeAt && t == 0) {
                        GPUCandidateConfig async_sh = sh_cfg;
                        async_sh.use_async_shared_copy = true;
                        run_gpu_cfg(async_sh, /*priority=*/true);
                    }
                }

                if (has_gpu_lanes && gcfg.bx == warp && t < 2) {
                    GPUCandidateConfig lane_cfg = gcfg;
                    lane_cfg.use_gpu_lanes = true;
                    run_gpu_cfg(lane_cfg, lvl == DominanceLatticeLevel::OuterTileComputeAt && t == 0);
                }
            }
        }
    }

    // Associative / atomic reduction decomposition splits.
    void reduction_decompositions() {
        if (ch.has_reductions) {
            const int64_t gpu_par_target = static_cast<int64_t>((std::max)(1, hw.gpu.compute_units)) * warp;
            const std::vector<int> rf_splits = synthesize_rfactor_splits(
                ch.max_assoc_rvar_ext, ch.min_assoc_pure_par, gpu_par_target, warp);
            for (size_t ri = 0; ri < rf_splits.size(); ++ri) {
                const int rf = rf_splits[ri];
                GPUCandidateConfig gcfg;
                gcfg.bx = warp;
                gcfg.by = 4;
                gcfg.lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
                gcfg.rdom_strategy = RDomStrategy::AtomicParallel;
                gcfg.rfactor_split = rf;
                run_gpu_cfg(gcfg, ri == 0);

                if (HardwareCapabilities::gpu_lanes_supported(target, hw)) {
                    GPUCandidateConfig lane_rf = gcfg;
                    lane_rf.use_gpu_lanes = true;
                    run_gpu_cfg(lane_rf, ri == 0);

                    if (ch.has_scatter && ri == 0) {
                        // Privatize the row/slice scatter in a `GPUShared` `SelfWrapRoot` virtual node.
                        GPUCandidateConfig sh_hist = lane_rf;
                        sh_hist.self_wrap_scatter = true;
                        run_gpu_cfg(sh_hist, /*priority=*/true);
                    }
                }

                if (ch.has_associative_rdom) {
                    gcfg.rdom_strategy = RDomStrategy::RFactorParallel;
                    run_gpu_cfg(gcfg, ri < 2);
                }
            }
        }
    }

    // Remaining coarsened `(cx, cy)` thread-subtile sweep across all lattice levels.
    void coarsened_subtile_sweep() {
        for (int cx = 1; cx <= coarsen_cap; cx *= 2) {
            for (int cy = 1; cy <= coarsen_cap; cy *= 2) {
                if (cx == 1 && cy == 1) {
                    continue;
                }
                if (!ch.has_associative_rdom && cx * cy > gpu_reg_cap) {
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
                        run_gpu_cfg(gcfg, cx * cy <= 4 && lvl == DominanceLatticeLevel::OuterTileComputeAt && t == 0);

                        if ((ch.has_stencil_edges || ch.has_associative_rdom || ch.has_rvar_bound_producer) &&
                            !ch.has_scatter && t < 2 && lvl != DominanceLatticeLevel::AllRoot) {
                            gcfg.stage_rvar_in_shared = true;
                            gcfg.rvar_chunk = gtune.rvar_stage_chunk_size;
                            run_gpu_cfg(gcfg, ch.has_stencil_edges && cx == 2 && cy == 2 && t == 0 &&
                                                  lvl == DominanceLatticeLevel::OuterTileComputeAt);

                            if (has_async_copy &&
                                ch.has_stencil_edges && cx == 2 && cy == 2 && t == 0 &&
                                lvl == DominanceLatticeLevel::OuterTileComputeAt) {
                                GPUCandidateConfig async_st = gcfg;
                                async_st.use_async_shared_copy = true;
                                run_gpu_cfg(async_st, /*priority=*/true);
                            }

                            if (has_gpu_lanes && gcfg.bx == warp) {
                                gcfg.use_gpu_lanes = true;
                                run_gpu_cfg(gcfg, false);
                            }
                        }
                    }
                }
            }
        }
    }

    // Sibling `compute_with` fusion (keeping `allow_inline = true`).
    void sibling_fusion() {
        if (ch.has_sibling_candidates && !block_tiles.empty()) {
            GPUCandidateConfig gcfg;
            gcfg.bx = block_tiles[0].bx;
            gcfg.by = (std::max)(4, block_tiles[0].by);
            gcfg.lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
            gcfg.allow_inline = true;
            gcfg.enable_compute_with = true;
            run_gpu_cfg(gcfg, /*priority=*/false);
        }
    }
};

}  // namespace

void enumerate_gpu_subgraph_candidates(const FuncGraphInfo &dag,
                                       const TraceReport *trace_ptr,
                                       const Subgraph &sg,
                                       const SubgraphCharacteristics &ch,
                                       const ScheduleTree &baseline,
                                       const Target &target,
                                       const HardwareModel &hw_model,
                                       const GrammarConfig &gtune,
                                       CandidateBuckets &buckets) {
    GpuCandidateEnumerator e{dag, trace_ptr, sg, ch, baseline, target, hw_model, gtune, buckets};
    e.reuse_matrix_contractions();
    e.coarsened_register_tiles();
    e.lattice_block_sweep();
    e.reduction_decompositions();
    e.coarsened_subtile_sweep();
    e.sibling_fusion();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
