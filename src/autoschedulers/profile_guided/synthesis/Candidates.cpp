#include "synthesis/Candidates.h"

#include "analysis/Dataflow.h"
#include "analysis/Recompute.h"
#include "hardware/Model.h"
#include "schedule/Guards.h"
#include "schedule/State.h"
#include "synthesis/Legality.h"
#include "synthesis/Reduction.h"
#include "synthesis/Tiling.h"
#include "tactics/BeamSearch.h"
#include "tactics/Tactics.h"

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
                           const GrammarConfig &gtune,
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
                cpu_base.fuse_outer_parallel = true;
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

namespace {

// Builds a small set of canonical hardware-parametric root seeds for subgraph `sg` (using only
// Level-A `apply_stage_schedules` on root cuts — no monolithic Placement/Candidate waterfalls),
// which `expand_tactical_beam` then expands using `TacticRegistry::default_registry()`.
std::vector<ScheduleTree> build_canonical_tactical_seeds(const FuncGraphInfo &dag,
                                                         const TraceReport *trace_ptr,
                                                         const Subgraph &sg,
                                                         const SubgraphCharacteristics &ch,
                                                         const ScheduleTree &baseline,
                                                         const Target &target,
                                                         const HardwareModel &hw_model,
                                                         const TuningConfig &tuning,
                                                         CandidateBuckets &buckets) {
    const GrammarConfig &gtune = tuning.grammar;
    std::vector<ScheduleTree> seeds;
    auto push_seed = [&](ScheduleTree cand) {
        const size_t before = buckets.tier1.size();
        emit_unique_candidate(cand, /*high_priority=*/true, dag, trace_ptr, target,
                              hw_model.raw_profile, gtune, buckets);
        if (buckets.tier1.size() > before) {
            seeds.push_back(buckets.tier1.back());
        }
    };

    push_seed(baseline);
    ScheduleTree recomp = baseline;
    inline_cheaper_to_recompute(recomp, dag);
    push_seed(recomp);

    std::vector<int> root_indices = sg.root_cut_func_indices;
    if (root_indices.empty() && !sg.func_indices.empty()) {
        root_indices.push_back(sg.func_indices.back());
    }

    const HardwareProfile &hw = hw_model.raw_profile;
    const FuncNode &rep_node = dag.nodes[static_cast<size_t>(ch.rep_func_idx)];

    if (!hw_model.caps.is_gpu) {
        const int natural_v = (std::max)(2, natural_vector_lanes(rep_node, hw));
        const int64_t row_stride_bytes = ch.rep_ext_x * (std::max)(1, rep_node.bytes_per_point);
        std::vector<int> all_ty = synthesize_outer_tile_factors(
            ch.rep_ext_y, ch.lcm_qy, row_stride_bytes, ch.active_buffers, hw, gtune);
        const int max_samples = (std::max)(1, tuning.tactics.cpu_seed_strip_samples);
        std::vector<int> ty_factors;
        if (static_cast<int>(all_ty.size()) <= max_samples) {
            ty_factors = std::move(all_ty);
        } else {
            for (int k = 0; k < max_samples; ++k) {
                const size_t idx =
                    (static_cast<size_t>(k) * (all_ty.size() - 1)) /
                    static_cast<size_t>((std::max)(1, max_samples - 1));
                if (ty_factors.empty() || ty_factors.back() != all_ty[idx]) {
                    ty_factors.push_back(all_ty[idx]);
                }
            }
        }
        int sg_phase_x = 1;
        int sg_phase_y = 1;
        for (int idx : sg.func_indices) {
            if (idx >= 0 && static_cast<size_t>(idx) < dag.nodes.size()) {
                const FuncNode &fn = dag.nodes[static_cast<size_t>(idx)];
                // Multi-tap bilinear upsamplers (`is_upsample && span_y >= 2`, e.g. `interpolate`)
                // do not benefit from unrolled `pg_yio`/`pg_yii` phase splitting and conflict with
                // Halide's `StorageFolding`; keep phase splitting for 1-tap interleaves (e.g. Bayer).
                bool is_multitap_upsample = false;
                for (const EdgeFootprint &ef : fn.incoming_edges) {
                    if (ef.is_upsample &&
                        (ef.call_site_count >= 2 ||
                         (ef.stencil_span_per_dim.size() >= 2 && ef.stencil_span_per_dim[1] >= 2))) {
                        is_multitap_upsample = true;
                        break;
                    }
                }
                if (is_multitap_upsample) {
                    continue;
                }
                if (!fn.phase_period_per_dim.empty() &&
                    fn.phase_period_per_dim[0] >= 2 &&
                    fn.phase_period_per_dim[0] <= gtune.max_register_tile_dim) {
                    sg_phase_x = (std::max)(sg_phase_x, fn.phase_period_per_dim[0]);
                }
                if (fn.phase_period_per_dim.size() >= 2 &&
                    fn.phase_period_per_dim[1] >= 2 &&
                    fn.phase_period_per_dim[1] <= gtune.max_register_tile_dim) {
                    sg_phase_y = (std::max)(sg_phase_y, fn.phase_period_per_dim[1]);
                }
            }
        }
        auto make_cpu_root = [&](int tx, int ty, bool perm, int phase_y = 1) {
            ScheduleTree cand = baseline;
            CPUCandidateConfig ccfg;
            ccfg.lattice_level = DominanceLatticeLevel::AllRoot;
            ccfg.tile_x = tx;
            ccfg.tile_y = ty;
            ccfg.phase_y = phase_y;
            ccfg.inner_permute_non_stride1 = perm;
            ccfg.fuse_outer_parallel = true;
            for (int ri : root_indices) {
                if (ri < 0 || static_cast<size_t>(ri) >= dag.nodes.size()) {
                    continue;
                }
                FuncScheduleSpec &fs = cand.funcs[static_cast<size_t>(ri)];
                if (is_extern_func(dag.nodes[static_cast<size_t>(ri)]) ||
                    fs.has_lock(ScheduleLock::Stages)) {
                    continue;
                }
                apply_stage_schedules(fs, dag.nodes[static_cast<size_t>(ri)], trace_ptr, target, hw,
                                      ccfg, GPUCandidateConfig{}, gtune);
            }
            push_seed(std::move(cand));
        };

        if (ch.has_multi_pure_dims && !ty_factors.empty()) {
            const int64_t outer_c =
                rep_node.root_bounds.size() >= 3 ? (std::max<int64_t>)(1, rep_node.root_bounds[2].extent_est) : 1;
            int perm_ty = ty_factors.front();
            if (outer_c <= gtune.small_rvar_unroll_product_cap) {
                const int eff_thr = (std::max)(1, hw.core_topology.effective_threads());
                const int waves = (std::max)(1, tuning.tactics.cpu_wave_tasks_per_thread);
                perm_ty = static_cast<int>(
                    std::clamp<int64_t>((ch.rep_ext_y + eff_thr * waves - 1) / (eff_thr * waves), 8,
                                        (std::max)(8, tuning.tactics.max_tile_y_factor / 2)));
            }
            make_cpu_root(0, perm_ty, true);
            if (sg_phase_x >= 2 && sg_phase_y >= 2 &&
                ch.rep_ext_y >= static_cast<int64_t>(tuning.tactics.max_tile_y_factor) * 2) {
                make_cpu_root(0, perm_ty, true, sg_phase_y);
            }
        }
        for (int ty : ty_factors) {
            make_cpu_root(0, ty, false);
        }
        // Include a wave-balanced strip height for tall 3D+ outputs based on `cpu_wave_tasks_per_thread`.
        if (ch.rep_ext_y >= 256 && rep_node.root_bounds.size() >= 3) {
            const int eff_thr = (std::max)(1, hw.core_topology.effective_threads());
            const int waves = (std::max)(1, tuning.tactics.cpu_wave_tasks_per_thread);
            const int64_t outer_c = (std::max<int64_t>)(1, rep_node.root_bounds[2].extent_est);
            const int64_t y_tasks = (std::max<int64_t>)(1, (eff_thr * waves + outer_c - 1) / outer_c);
            const int wave_ty = static_cast<int>(
                std::clamp<int64_t>((ch.rep_ext_y + y_tasks - 1) / y_tasks, 8,
                                    (std::max)(8, tuning.tactics.max_tile_y_factor / 2)));
            if (std::find(ty_factors.begin(), ty_factors.end(), wave_ty) == ty_factors.end()) {
                make_cpu_root(0, wave_ty, false);
            }
        }
        const int l1_tx = natural_v * 8;
        if (ch.rep_ext_x >= l1_tx * 2 && ch.rep_ext_y >= 16) {
            make_cpu_root(l1_tx, 8, ch.has_multi_pure_dims);
            make_cpu_root(l1_tx, 16, ch.has_multi_pure_dims);
            if (ch.rep_ext_x >= l1_tx * 16) {
                make_cpu_root(l1_tx * 2, 16, ch.has_multi_pure_dims);
            }
        }
    } else {
        const int warp = (std::max)(16, hw_model.caps.warp_width);
        const int max_wg = (std::max)(32, hw_model.caps.max_gpu_workgroup_threads);
        struct GpuSeedShape {
            int bx = 32;
            int by = 4;
            int cy = 1;
            bool lanes = false;
        };
        const bool lanes_ok = hw_model.caps.supports_gpu_lanes;
        const std::vector<GpuSeedShape> shapes = {
            {warp, 8, 1, false},
            {warp, 4, 1, lanes_ok},
            {warp, 2, 2, lanes_ok},
            {warp, 2, 8, lanes_ok},
            {warp / 2, 16, 1, false},
            {warp / 2, 8, 1, false},
            {warp / 2, 4, 1, false},
            {warp, 1, 1, lanes_ok},
        };
        for (const GpuSeedShape &sh : shapes) {
            if (sh.bx < 8 || sh.bx * sh.by > max_wg) {
                continue;
            }
            ScheduleTree cand = baseline;
            GPUCandidateConfig gcfg;
            gcfg.bx = sh.bx;
            gcfg.by = sh.by;
            gcfg.coarsen_y = sh.cy;
            gcfg.use_gpu_lanes = sh.lanes;
            gcfg.lattice_level = DominanceLatticeLevel::AllRoot;
            for (int ri : root_indices) {
                if (ri < 0 || static_cast<size_t>(ri) >= dag.nodes.size()) {
                    continue;
                }
                FuncScheduleSpec &fs = cand.funcs[static_cast<size_t>(ri)];
                if (is_extern_func(dag.nodes[static_cast<size_t>(ri)]) ||
                    fs.has_lock(ScheduleLock::Stages)) {
                    continue;
                }
                apply_stage_schedules(fs, dag.nodes[static_cast<size_t>(ri)], trace_ptr, target, hw,
                                      CPUCandidateConfig{}, gcfg, gtune);
            }
            push_seed(std::move(cand));
        }
        // Seed a phase-coarsened GPU block when the subgraph exhibits a modular phase period
        // along dim 0 (e.g. Bayer `x % 2` demosaicing in `camera_pipe`), so `coarsen_x = px`
        // constant-folds phase branches across the entire fused GPU kernel.
        int phase_x = 1;
        for (int fi : sg.func_indices) {
            if (fi >= 0 && static_cast<size_t>(fi) < dag.nodes.size()) {
                const FuncNode &fn = dag.nodes[static_cast<size_t>(fi)];
                if (!fn.phase_period_per_dim.empty() && fn.phase_period_per_dim[0] >= 2 &&
                    fn.phase_period_per_dim[0] <= gtune.max_register_tile_dim) {
                    phase_x = (std::max)(phase_x, fn.phase_period_per_dim[0]);
                }
            }
        }
        if (phase_x >= 2) {
            // Shrink the phase-coarsened CTA width by the subgraph's stencil X-halo (in
            // coarsened thread units) so halo-expanded `GPUShared` tiles stay within one warp
            // instead of spilling a few threads into a mostly-idle second warp.
            int64_t cum_halo_x = 0;
            for (int fi : sg.func_indices) {
                if (fi >= 0 && static_cast<size_t>(fi) < dag.nodes.size()) {
                    const int64_t sp_x = max_outgoing_stencil_span(dag, dag.nodes[static_cast<size_t>(fi)], 0);
                    if (sp_x > 1) {
                        cum_halo_x += (sp_x - 1);
                    }
                }
            }
            const int halo_threads_x = static_cast<int>(
                (std::min<int64_t>)((std::max)(1, warp / 8), (cum_halo_x + phase_x - 1) / phase_x));
            const int pbx = (std::min)(warp - halo_threads_x, max_wg);
            const int target_by =
                tuning.tactics.shared_merge_block_y + tuning.tactics.shared_merge_block_y / 2;
            const int pby = (std::min)(target_by, (std::max)(2, max_wg / pbx));
            if (pbx >= 8 && pbx * pby <= max_wg) {
                ScheduleTree cand = baseline;
                GPUCandidateConfig gcfg;
                gcfg.bx = pbx;
                gcfg.by = pby;
                gcfg.coarsen_x = phase_x;
                gcfg.lattice_level = DominanceLatticeLevel::AllRoot;
                for (int ri : root_indices) {
                    if (ri < 0 || static_cast<size_t>(ri) >= dag.nodes.size()) {
                        continue;
                    }
                    FuncScheduleSpec &fs = cand.funcs[static_cast<size_t>(ri)];
                    if (is_extern_func(dag.nodes[static_cast<size_t>(ri)]) ||
                        fs.has_lock(ScheduleLock::Stages)) {
                        continue;
                    }
                    apply_stage_schedules(fs, dag.nodes[static_cast<size_t>(ri)], trace_ptr, target, hw,
                                          CPUCandidateConfig{}, gcfg, gtune);
                }
                push_seed(std::move(cand));
            }
        }
        // Seed a warp-lane reuse-axis root when the subgraph has a 3D+ contraction with a
        // discovered operand reuse lane dimension (e.g. channel `c` in `conv -> relu`), so
        // thread-register accumulators + `GPUSharedAsync` operand staging fire on symbolic bounds.
        bool has_reuse_axis_root = false;
        if (gtune.enable_reuse_matrix_axis) {
            for (int ri : root_indices) {
                if (ri >= 0 && static_cast<size_t>(ri) < dag.nodes.size() &&
                    dag.nodes[static_cast<size_t>(ri)].root_bounds.size() >= 3 &&
                    dag.nodes[static_cast<size_t>(ri)].preferred_reuse_lane_dim >= 0) {
                    has_reuse_axis_root = true;
                    break;
                }
            }
        }
        if (has_reuse_axis_root) {
            for (const auto &[rbx, rby] : std::vector<std::pair<int, int>>{{warp, 4}, {warp, 8}}) {
                if (rbx * rby > max_wg) {
                    continue;
                }
                ScheduleTree cand = baseline;
                GPUCandidateConfig gcfg;
                gcfg.bx = rbx;
                gcfg.by = rby;
                gcfg.coarsen_x = 2;
                gcfg.coarsen_y = 2;
                gcfg.use_gpu_lanes = lanes_ok;
                gcfg.prefer_reuse_axis = true;
                gcfg.lattice_level = DominanceLatticeLevel::AllRoot;
                for (int ri : root_indices) {
                    if (ri < 0 || static_cast<size_t>(ri) >= dag.nodes.size()) {
                        continue;
                    }
                    FuncScheduleSpec &fs = cand.funcs[static_cast<size_t>(ri)];
                    if (is_extern_func(dag.nodes[static_cast<size_t>(ri)]) ||
                        fs.has_lock(ScheduleLock::Stages)) {
                        continue;
                    }
                    apply_stage_schedules(fs, dag.nodes[static_cast<size_t>(ri)], trace_ptr, target, hw,
                                          CPUCandidateConfig{}, gcfg, gtune);
                }
                push_seed(std::move(cand));
            }
        }
    }
    return seeds;
}

}  // namespace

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
    const std::vector<ScheduleTree> seeds = build_canonical_tactical_seeds(
        dag, trace_ptr, sg, ch, baseline, target, hw_model, tuning, buckets);

    std::unordered_set<std::string> sg_func_names;
    for (int f_idx : sg.func_indices) {
        if (f_idx >= 0 && f_idx < static_cast<int>(dag.nodes.size())) {
            sg_func_names.insert(dag.nodes[static_cast<size_t>(f_idx)].name);
        }
    }

    const TacticalContext tctx =
        TacticalContext{dag, trace_ptr, target, hw_model, tuning}
            .with_baseline(&baseline)
            .with_subgraph(subgraph_id);
    const TacticsConfig &ttune = tuning.tactics;
    const bool large_dag = static_cast<int>(dag.nodes.size()) >= ttune.beam_large_dag_nodes;
    TacticalBeamConfig beam_cfg;
    beam_cfg.max_depth = large_dag ? 1 : ttune.beam_max_depth;
    beam_cfg.beam_width = (std::max)(ttune.beam_min_width, std::min(ttune.beam_max_width, pool_cap / 3));
    beam_cfg.max_expansions =
        (std::min)(ttune.beam_max_expansions, (std::max)(ttune.beam_min_expansions, pool_cap * 2));
    if (large_dag && dag.subgraphs.size() >= 6) {
        const int sg_div = (std::max)(1, static_cast<int>(dag.subgraphs.size()) / 3);
        beam_cfg.max_expansions = (std::max)(ttune.beam_min_expansions, beam_cfg.max_expansions / sg_div);
    }
    beam_cfg.depth0_share = ttune.beam_depth0_share;
    beam_cfg.depth1_rounds_per_tactic = ttune.beam_depth1_rounds_per_tactic;
    beam_cfg.depth2_rounds_per_tactic = ttune.beam_depth2_rounds_per_tactic;
    beam_cfg.subgraph_id = subgraph_id;
    beam_cfg.trigger_mask = TacticTrigger::Seed | TacticTrigger::GroupMerge |
                            TacticTrigger::MemoryBound | TacticTrigger::ComputeBound |
                            TacticTrigger::GatherScatter | TacticTrigger::LowParallelism;
    std::vector<ScheduleMove> moves = expand_tactical_beam(
        tctx, seeds, TacticRegistry::default_registry(), beam_cfg);

    const bool try_guards =
        (!hw_model.caps.is_gpu &&
         static_cast<int>(dag.subgraphs.size()) <= ttune.cpu_guard_max_subgraphs &&
         static_cast<int>(dag.nodes.size()) < ttune.cpu_guard_max_nodes);
    for (ScheduleMove &mv : moves) {
        const bool touches_sg =
            sg_func_names.count(mv.target_func) > 0 ||
            std::any_of(mv.mutated_funcs.begin(), mv.mutated_funcs.end(),
                        [&](const std::string &fn) { return sg_func_names.count(fn) > 0; });
        if (!touches_sg) {
            continue;
        }
        ScheduleTree guarded;
        if (try_guards) {
            guarded = mv.candidate;
        }
        const uint64_t orig_h = mv.candidate.structural_hash();
        emit_unique_candidate(
            mv.candidate, /*high_priority=*/true, dag, trace_ptr, target, hw,
            tuning.grammar, buckets);
        if (try_guards) {
            synthesize_fast_path_guards(guarded, dag, tuning.grammar);
            if (guarded.structural_hash() != orig_h) {
                emit_unique_candidate(
                    guarded, /*high_priority=*/false, dag, trace_ptr, target, hw,
                    tuning.grammar, buckets);
            }
        }
    }

    return select_prioritized_candidates(buckets, baseline, pool_cap, subgraph_id, seed);
}

namespace {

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

    // Preserve cross-subgraph `.in(consumer)` / `.clone_in(consumer)` staging specs attached by
    // downstream consumer subgraphs.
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
