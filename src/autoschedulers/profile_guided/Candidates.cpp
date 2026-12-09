#include "Candidates.h"

#include "FuncQueries.h"
#include "GuardSynthesizer.h"
#include "HardwareModel.h"
#include "Legality.h"
#include "Placement.h"
#include "ScheduleState.h"
#include "Tactics.h"
#include "Tiling.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <optional>
#include <random>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

struct SubgraphCharacteristics {
    bool has_stencil_edges = false;
    bool has_reductions = false;
    bool has_associative_rdom = false;
    bool has_rvar_bound_producer = false;
    bool has_scatter = false;
    bool has_multi_pure_dims = false;
    bool has_transposed_access = false;
    bool has_reuse_axis = false;
    bool has_external_producers = false;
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

// Phase 2 tactic seeding: `default_registry` moves proposed on the first `kTacticSeedCount`
// tier-1 candidates are inserted into tier 1 right after its first `kTacticInsertPos` entries,
// at most `kMaxTacticInsertions` of them.
constexpr size_t kTacticSeedCount = 4;
constexpr size_t kTacticInsertPos = 2;
constexpr int kMaxTacticInsertions = 8;

struct BlockTile {
    int bx = 16;
    int by = 16;
};

struct CandidateBuckets {
    std::vector<ScheduleTree> tier1;
    std::vector<ScheduleTree> tier2;
    std::unordered_set<uint64_t> seen_hashes;
};

// Summarizes structural, dimensional, alignment, and reduction traits across all Funcs
// in `sg` to parameterize grammar enumeration.
// Inputs: `dag`, `sg`. Outputs: `SubgraphCharacteristics`. Side effects: none.
SubgraphCharacteristics inspect_subgraph(const FuncGraphInfo &dag, const Subgraph &sg) {
    SubgraphCharacteristics ch;
    if (!sg.func_indices.empty()) {
        ch.rep_func_idx = sg.func_indices.back();
    }
    ch.active_buffers = clamp_int(static_cast<int>(sg.func_indices.size()), 1, 8);

    ch.has_external_producers = !sg.external_producer_indices.empty();
    for (int idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[idx];
        if (node.preferred_reuse_lane_dim >= 0) {
            ch.has_reuse_axis = true;
        }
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
            if (sa.has_rvar_bound_producer) {
                ch.has_rvar_bound_producer = true;
            }
            if (sa.rvars.empty()) {
                continue;
            }
            ch.has_reductions = true;
            if (sa.has_scatter_store) {
                ch.has_scatter = true;
            }
            AssocCheckInfo assoc = check_update_associativity(node, sa.stage_index);
            if (!assoc.associative || !assoc.all_binary_self_update) {
                continue;
            }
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

// Returns true when `locked_seed` is non-null and every non-extern, non-raw-wrapper Func
// in `sg` has Placement, Stages, and SplitFactors locked in `baseline`.
// Inputs: `dag`, `sg`, `baseline`, `locked_seed`. Outputs: bool. Side effects: none.
bool is_subgraph_fully_locked(const FuncGraphInfo &dag,
                              const Subgraph &sg,
                              const ScheduleTree &baseline,
                              const ScheduleTree *locked_seed) {
    if (locked_seed == nullptr) {
        return false;
    }
    constexpr uint32_t kFullStageLock =
        ScheduleLock::Placement | ScheduleLock::Stages | ScheduleLock::SplitFactors;
    const int n_nodes = static_cast<int>(dag.nodes.size());
    for (int f_idx : sg.func_indices) {
        if (f_idx < 0 || f_idx >= n_nodes) {
            continue;
        }
        const FuncNode &node = dag.nodes[f_idx];
        if (is_extern_func(node) || (node.is_wrapper && node.producers.empty())) {
            continue;
        }
        if (!baseline.funcs[f_idx].has_lock(kFullStageLock)) {
            return false;
        }
    }
    return true;
}

// Legalizes `cand` (`apply_hardware_binding_and_legality`) and appends it to `buckets.tier1` (if `high_priority`) or
// `buckets.tier2` when its `structural_hash()` has not been seen yet.
// Inputs: `high_priority`, `dag`, `trace_ptr`, `target`, `hw`, `gtune`.
// Side effects: mutates/moves `cand` and inserts into `buckets`.
void emit_unique_candidate(ScheduleTree &cand,
                           bool high_priority,
                           const FuncGraphInfo &dag,
                           const TraceReport *trace_ptr,
                           const Target &target,
                           const HardwareProfile &hw,
                           const GrammarTuningConfig &gtune,
                           CandidateBuckets &buckets) {
    apply_hardware_binding_and_legality(cand, dag, trace_ptr, target, hw, gtune);
    const uint64_t h = cand.structural_hash();
    if (!buckets.seen_hashes.insert(h).second) {
        return;
    }
    if (high_priority) {
        buckets.tier1.push_back(std::move(cand));
    } else {
        buckets.tier2.push_back(std::move(cand));
    }
}

// Synthesizes 2D GPU threadblock tile shapes `(bx, by)` from warp multiples and workgroup
// thread capacity. Guarantees at least one tile (`{16, 16}` fallback).
// Inputs: `hw`, `gtune`. Outputs: ordered `BlockTile` vector. Side effects: none.
std::vector<BlockTile> synthesize_gpu_block_tiles(const HardwareProfile &hw,
                                                  const GrammarTuningConfig &gtune) {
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
    const GrammarTuningConfig &gtune;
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

void enumerate_gpu_subgraph_candidates(const FuncGraphInfo &dag,
                                       const TraceReport *trace_ptr,
                                       const Subgraph &sg,
                                       const SubgraphCharacteristics &ch,
                                       const ScheduleTree &baseline,
                                       const Target &target,
                                       const HardwareModel &hw_model,
                                       const GrammarTuningConfig &gtune,
                                       CandidateBuckets &buckets) {
    GpuCandidateEnumerator e{dag, trace_ptr, sg, ch, baseline, target, hw_model, gtune, buckets};
    e.reuse_matrix_contractions();
    e.coarsened_register_tiles();
    e.lattice_block_sweep();
    e.reduction_decompositions();
    e.coarsened_subtile_sweep();
    e.sibling_fusion();
}

// Distinct inner-vector width multipliers (1 or 2 natural vectors) of `synthesize_inner_vector_factors`.
std::vector<int> cpu_vec_mults(const SubgraphCharacteristics &ch, int elem_bytes, int natural_v, int cl_bytes,
                               const GrammarTuningConfig &gtune) {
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
    const GrammarTuningConfig &gtune;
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
        emit_unique_candidate(cand, priority, dag, trace_ptr, target, hw, gtune, buckets);
        // For compact <=2-subgraph CPU pipelines (<10 nodes), Phase 3a compiles `.specialize()`
        // fast paths directly; attach synthesized buffer/scalar guards onto priority candidates
        // so sub-ms CPU kernels do not depend on Phase 4 budget to discover them.
        if (priority && dag.subgraphs.size() <= 2 && dag.nodes.size() < 10) {
            ScheduleTree guarded = cand;
            synthesize_fast_path_guards(guarded, dag, gtune);
            if (guarded.structural_hash() != cand.structural_hash()) {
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

void enumerate_cpu_subgraph_candidates(const FuncGraphInfo &dag,
                                       const TraceReport *trace_ptr,
                                       const Subgraph &sg,
                                       const SubgraphCharacteristics &ch,
                                       const ScheduleTree &baseline,
                                       const Target &target,
                                       const HardwareModel &hw_model,
                                       const GrammarTuningConfig &gtune,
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

// Builds the final candidate pool up to `pool_cap` by taking Tier 1 candidates in order
// and deterministically sampling any remaining slots from Tier 2 via `(seed, subgraph_id)`.
// Inputs: `buckets`, `baseline`, `pool_cap`, `subgraph_id`, `seed`.
// Side effects: moves chosen trees out of `buckets` (or `baseline` if empty).
std::vector<ScheduleTree> select_prioritized_candidates(CandidateBuckets &buckets,
                                                        ScheduleTree &baseline,
                                                        int pool_cap,
                                                        int subgraph_id,
                                                        uint64_t seed) {
    std::vector<ScheduleTree> pool;
    pool.reserve((std::min)(static_cast<size_t>(pool_cap),
                            buckets.tier1.size() + buckets.tier2.size()));

    for (ScheduleTree &cand : buckets.tier1) {
        if (static_cast<int>(pool.size()) >= pool_cap) {
            break;
        }
        pool.push_back(std::move(cand));
    }

    const int remaining_slots = pool_cap - static_cast<int>(pool.size());
    if (remaining_slots > 0 && !buckets.tier2.empty()) {
        if (static_cast<int>(buckets.tier2.size()) <= remaining_slots) {
            for (ScheduleTree &cand : buckets.tier2) {
                pool.push_back(std::move(cand));
            }
        } else {
            std::vector<size_t> order(buckets.tier2.size());
            std::iota(order.begin(), order.end(), size_t{0});
            std::mt19937_64 rng(seed ^ (static_cast<uint64_t>(subgraph_id + 1) * 0x9E3779B97F4A7C15ULL));
            std::shuffle(order.begin(), order.end(), rng);
            order.resize(static_cast<size_t>(remaining_slots));
            std::sort(order.begin(), order.end());
            for (size_t idx : order) {
                pool.push_back(std::move(buckets.tier2[idx]));
            }
        }
    }

    if (pool.empty()) {
        pool.push_back(std::move(baseline));
    }
    return pool;
}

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

ScheduleTree generate_baseline_schedule(const FuncGraphInfo &dag,
                                        const Target &target,
                                        const HardwareProfile &hw,
                                        const TuningConfig &tuning,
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
                apply_stage_schedules(spec, node, nullptr, target, hw, cpu_base, gpu_base, tuning.grammar);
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

    apply_hardware_binding_and_legality(tree, dag, nullptr, target, hw, tuning.grammar);
    return tree;
}

std::vector<ScheduleTree> enumerate_subgraph_candidates(const FuncGraphInfo &dag,
                                                        const TraceReport &trace,
                                                        int subgraph_id,
                                                        const Target &target,
                                                        const HardwareProfile &hw,
                                                        int max_candidates,
                                                        uint64_t seed,
                                                        const TuningConfig &tuning,
                                                        const ScheduleTree *locked_seed,
                                                        const ScheduleTree *precomputed_baseline) {
    ScheduleTree baseline = precomputed_baseline != nullptr ?
                                *precomputed_baseline :
                                generate_baseline_schedule(dag, target, hw, tuning, locked_seed);
    Subgraph fallback_sg;
    const Subgraph *sg_ptr = resolve_subgraph(dag, subgraph_id, &fallback_sg);
    if (dag.nodes.empty() || sg_ptr == nullptr || sg_ptr->func_indices.empty()) {
        return {baseline};
    }
    const Subgraph &sg = *sg_ptr;
    if (is_subgraph_fully_locked(dag, sg, baseline, locked_seed)) {
        return {baseline};
    }

    const int pool_cap = (std::max)(8, (std::max)(1, max_candidates) * 4);
    const TraceReport *trace_ptr = trace.trace_succeeded ? &trace : nullptr;
    const SubgraphCharacteristics ch = inspect_subgraph(dag, sg);

    const HardwareModel hw_model = HardwareModel::from_profile(target, hw, tuning);
    CandidateBuckets buckets;
    {
        ScheduleTree base_copy = baseline;
        emit_unique_candidate(
            base_copy, /*high_priority=*/true, dag, trace_ptr, target, hw, tuning.grammar, buckets);
    }

    if (hw_model.caps.is_gpu) {
        enumerate_gpu_subgraph_candidates(
            dag, trace_ptr, sg, ch, baseline, target, hw_model, tuning.grammar, buckets);
    } else {
        enumerate_cpu_subgraph_candidates(
            dag, trace_ptr, sg, ch, baseline, target, hw_model, tuning.grammar, buckets);
    }

    // Apply declarative `TacticRegistry::default_registry()` macro-tactics (including `SME2`
    // streaming, `CUDA WMMA` & `x86 AMX` `MemoryType::Tile` contractions, `SlicePyramidHoist`,
    // `ScatterPrivatization`, and `GatherSplitCone`) across the leading subgraph seeds so
    // hardware-capability tactics enter Phase 2 pools directly without hardcoded target loops.
    if (!buckets.tier1.empty()) {
        std::unordered_set<std::string> sg_func_names;
        for (int f_idx : sg.func_indices) {
            if (f_idx >= 0 && f_idx < static_cast<int>(dag.nodes.size())) {
                sg_func_names.insert(dag.nodes[f_idx].name);
            }
        }
        const size_t seed_count = (std::min)(kTacticSeedCount, buckets.tier1.size());
        std::vector<ScheduleTree> tactic_seeds(
            buckets.tier1.begin(), buckets.tier1.begin() + static_cast<ptrdiff_t>(seed_count));
        const TacticalContext tctx =
            TacticalContext{dag, trace_ptr, target, hw_model, tuning}.with_baseline(&baseline);
        int tactic_inserted = 0;
        for (const ScheduleTree &seed_cand : tactic_seeds) {
            if (tactic_inserted >= kMaxTacticInsertions) {
                break;
            }
            std::vector<ScheduleMove> moves =
                TacticRegistry::default_registry().propose_moves(tctx, seed_cand);
            for (ScheduleMove &mv : moves) {
                if (tactic_inserted >= kMaxTacticInsertions) {
                    break;
                }
                const bool touches_sg =
                    sg_func_names.count(mv.target_func) > 0 ||
                    std::any_of(mv.mutated_funcs.begin(), mv.mutated_funcs.end(),
                                [&](const std::string &fn) { return sg_func_names.count(fn) > 0; });
                if (!touches_sg) {
                    continue;
                }
                const size_t before_t1 = buckets.tier1.size();
                emit_unique_candidate(
                    mv.candidate, /*high_priority=*/true, dag, trace_ptr, target, hw,
                    tuning.grammar, buckets);
                if (buckets.tier1.size() > before_t1) {
                    ScheduleTree inserted = std::move(buckets.tier1.back());
                    buckets.tier1.pop_back();
                    const size_t ins_pos = (std::min)(buckets.tier1.size(), kTacticInsertPos + static_cast<size_t>(tactic_inserted));
                    buckets.tier1.insert(buckets.tier1.begin() + static_cast<ptrdiff_t>(ins_pos),
                                         std::move(inserted));
                    ++tactic_inserted;
                }
            }
        }
    }

    return select_prioritized_candidates(buckets, baseline, pool_cap, subgraph_id, seed);
}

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
            for (const VirtualStageSpec &vn : ext_src->virtual_nodes) {
                if (vn.kind == VirtualNodeKind::WrapEdge || vn.kind == VirtualNodeKind::SplitCone) {
                    const std::string eff_anc = vn.effective_anchor_func();
                    if (!eff_anc.empty() && sg_names.count(eff_anc) > 0) {
                        auto &dst_vns = grafted.funcs[ext_idx].virtual_nodes;
                        auto dup_it = std::find_if(
                            dst_vns.begin(), dst_vns.end(), [&](const VirtualStageSpec &cur) {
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
        if (!spec.virtual_nodes.empty()) {
            std::vector<VirtualStageSpec> kept_vn;
            for (const VirtualStageSpec &vn : spec.virtual_nodes) {
                if (vn.kind == VirtualNodeKind::WrapEdge || vn.kind == VirtualNodeKind::SplitCone) {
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
            spec.virtual_nodes = std::move(kept_vn);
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

namespace {

int snap_to_quantum(int val, int q, int max_val) {
    q = (std::max)(1, q);
    if (q >= max_val) {
        return (std::max)(1, max_val);
    }
    int snapped = ((val + q / 2) / q) * q;
    if (snapped < q) {
        snapped = q;
    }
    if (snapped > max_val) {
        snapped = (max_val / q) * q;
        if (snapped < 1) {
            snapped = (std::max)(1, max_val);
        }
    }
    return snapped;
}

int nearest_aligned_divisor(int64_t extent, int target, int q) {
    if (extent <= 1 || target <= 0) {
        return 0;
    }
    q = (std::max)(1, q);
    const int lo = (std::max)(q, target / 2);
    const int hi = static_cast<int>((std::min)(extent, static_cast<int64_t>(target) * 2));
    int best = 0;
    int best_dist = std::numeric_limits<int>::max();
    // Search multiples of q in [lo, hi] that divide `extent` exactly.
    int start = ((lo + q - 1) / q) * q;
    if (hi >= start && (hi - start) / q <= 256) {
        for (int d = start; d <= hi; d += q) {
            if (d >= 1 && extent % d == 0) {
                int dist = std::abs(d - target);
                if (dist < best_dist) {
                    best_dist = dist;
                    best = d;
                }
            }
        }
    }
    return best;
}

}  // namespace

std::vector<int> synthesize_inner_vector_factors(int64_t extent,
                                                 int elem_bytes,
                                                 int natural_v,
                                                 int cache_line_bytes,
                                                 int max_vec_mult) {
    const int v = (std::max)(1, natural_v);
    const int64_t ext = (std::max)(int64_t{1}, extent);
    if (ext <= 1 || v <= 1) {
        return {1};
    }

    std::set<int> cands;
    cands.insert(effective_vector_lanes(v, ext));

    const int max_m = clamp_int(max_vec_mult, 1, 8);
    for (int m = 1; m <= max_m; m *= 2) {
        int kv = v * m;
        if (kv <= ext) {
            cands.insert(kv);
        }
    }

    const int cl_elems = (std::max)(v, cache_line_bytes / (std::max)(1, elem_bytes));
    if (cl_elems <= ext && cl_elems <= v * max_m && (cl_elems % v) == 0) {
        cands.insert(cl_elems);
    }

    // Exact divisor of `ext` that is a multiple of `v` up to `v * max_m`.
    for (int m = 1; m <= max_m; ++m) {
        int kv = v * m;
        if (kv <= ext && (ext % kv) == 0) {
            cands.insert(kv);
        }
    }

    return std::vector<int>(cands.begin(), cands.end());
}

std::vector<int> synthesize_outer_tile_factors(int64_t extent,
                                               int align_quantum,
                                               int64_t row_stride_bytes,
                                               int active_buffers,
                                               const HardwareProfile &hw,
                                               const GrammarTuningConfig &gtune) {
    const int max_ext = static_cast<int>((std::min)(int64_t{4096}, (std::max)(int64_t{1}, extent)));
    if (max_ext <= 1) {
        return {1};
    }
    const int q = clamp_int(align_quantum, 1, max_ext);
    const int64_t stride_b = (std::max)(int64_t{64}, row_stride_bytes);
    const int64_t n_buf = (std::max)(1, active_buffers);
    const int64_t l1_b = hw.cache_hierarchy.l1d_bytes_per_core > 0 ?
                             hw.cache_hierarchy.l1d_bytes_per_core :
                             32768;
    const int smt = (std::max)(1, hw.core_topology.smt_threads_per_core);
    const int cluster = hw.cache_hierarchy.l2_shared_across_cluster ?
                            (std::max)(1, hw.cache_hierarchy.cores_per_l2_cluster) :
                            1;
    const int64_t l2_per_thread = (hw.cache_hierarchy.l2_bytes_per_core > 0 ?
                                       hw.cache_hierarchy.l2_bytes_per_core :
                                       1048576) /
                                  (std::max)(1, cluster * smt);
    const int64_t page_b = hw.cache_hierarchy.page_size_bytes > 0 ?
                               hw.cache_hierarchy.page_size_bytes :
                               4096;
    const int eff_threads = (std::max)(1, hw.core_topology.effective_threads());

    // Collect principled hardware & partition boundary targets.
    std::vector<int> anchors;
    const double l1_frac = gtune.l1d_budget_fraction;
    const double l2_frac = gtune.l2_budget_fraction;
    const int b_l1 = clamp_int(
        static_cast<int>((static_cast<double>(l1_b) * l1_frac) / static_cast<double>(n_buf * stride_b)),
        1, max_ext);
    const int b_l2 = clamp_int(
        static_cast<int>((static_cast<double>(l2_per_thread) * l2_frac) / static_cast<double>(n_buf * stride_b)),
        1, max_ext);
    const int b_page = clamp_int(static_cast<int>(page_b / stride_b), 1, max_ext);
    anchors.push_back(b_page);
    anchors.push_back(b_l1);
    anchors.push_back(b_l2);

    const int p_cores = (std::max)(1, hw.core_topology.performance_cores);
    const int sqrt_cores = (std::max)(2, static_cast<int>(std::llround(std::sqrt(static_cast<double>(p_cores)))));
    const int sqrt_threads = (std::max)(2, static_cast<int>(std::llround(std::sqrt(static_cast<double>(eff_threads)))));
    for (int g_div : {sqrt_cores, sqrt_threads, sqrt_cores * 2}) {
        if (g_div >= 2) {
            anchors.push_back(clamp_int(static_cast<int>((extent + g_div - 1) / g_div), 1, max_ext));
        }
    }

    for (int wave : {1, 2, 4}) {
        int denom = eff_threads * wave;
        int b_wave = clamp_int(static_cast<int>((extent + denom - 1) / denom), 1, max_ext);
        anchors.push_back(b_wave);
    }

    std::set<int> raw;
    // Include minimal quantum strip (q or 1) for L1 single-strip fusion.
    raw.insert(q);

    for (int a : anchors) {
        int sq = snap_to_quantum(a, q, max_ext);
        raw.insert(sq);
        int div = nearest_aligned_divisor(extent, a, q);
        if (div >= q && div <= max_ext) {
            raw.insert(div);
        }
        int p2_hi = next_power_of_two_int(a);
        int p2_lo = (std::max)(1, p2_hi / 2);
        raw.insert(snap_to_quantum(p2_lo, q, max_ext));
        raw.insert(snap_to_quantum(p2_hi, q, max_ext));
    }

    std::vector<int> sorted(raw.begin(), raw.end());
    const int cap = (std::max)(2, gtune.max_splits_per_axis);
    if (static_cast<int>(sorted.size()) <= cap) {
        return sorted;
    }

    // Evenly stratify across the log-spaced spanning set so every hardware regime is represented.
    std::vector<int> stratified;
    stratified.reserve(static_cast<size_t>(cap));
    for (int i = 0; i < cap; ++i) {
        size_t pos = static_cast<size_t>(
            std::llround(static_cast<double>(i) * static_cast<double>(sorted.size() - 1) /
                         static_cast<double>(cap - 1)));
        if (stratified.empty() || stratified.back() != sorted[pos]) {
            stratified.push_back(sorted[pos]);
        }
    }
    return stratified;
}

std::vector<int> synthesize_rfactor_splits(int64_t rvar_extent,
                                           int64_t pure_parallelism,
                                           int64_t target_parallelism,
                                           int natural_v) {
    const int max_rf = static_cast<int>((std::min)(int64_t{64}, (std::max)(int64_t{2}, rvar_extent)));
    if (rvar_extent < 4) {
        return {};
    }
    const int64_t deficit = (target_parallelism + (std::max)(int64_t{1}, pure_parallelism) - 1) /
                            (std::max)(int64_t{1}, pure_parallelism);
    const int target_rf = clamp_int(static_cast<int>(deficit), 2, max_rf);

    std::set<int> cands;
    int div = nearest_aligned_divisor(rvar_extent, target_rf, 1);
    if (div >= 2 && div <= max_rf) {
        cands.insert(div);
    }
    cands.insert(clamp_int(next_power_of_two_int(target_rf), 2, max_rf));
    if (natural_v >= 2 && natural_v <= max_rf) {
        cands.insert(natural_v);
    }
    return std::vector<int>(cands.begin(), cands.end());
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
