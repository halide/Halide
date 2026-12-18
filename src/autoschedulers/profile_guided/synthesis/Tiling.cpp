#include "synthesis/Tiling.h"
#include "synthesis/StorageGPU.h"

#include "analysis/Dataflow.h"
#include "hardware/Model.h"
#include "synthesis/Reduction.h"
#include "synthesis/Synthesis.h"
#include "synthesis/TensorTiler.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Invariant 5 (Semantics-Preserving `.specialize()` Fast Paths) — Symbolic Axis Specializer.
// Approach: Inspects an output `Func`'s `root_bounds` for small runtime-symbolic dimensions
//   (`!is_constant && extent_est <= specialize_max_const_extent`) observed in Phase 1 estimates/traces
//   and records chained single-equality `.specialize(min == M).specialize(extent == E)` specs.
// Key Points:
//   - Triggers Halide's `SimplifySpecializations` exact constant substitution on the hot path
//     (eliminating `GuardWithIf` scalar tail predicates and constant-folding channel `mux`es)
//     while keeping the un-specialized `else` branch intact for arbitrary runtime inputs.
//   - Skips functions using `compute_with` (which Halide forbids combining with `.specialize()`).
void populate_output_specializations(FuncScheduleSpec &spec,
                                     const FuncNode &node,
                                     const GrammarConfig &gtune) {
    spec.clear_baseline_guards();
    if (!node.is_output || is_extern_func(node) || node.has_user_specializations ||
        !spec.compute_with_func.empty() || gtune.specialize_max_const_extent <= 0) {
        return;
    }
    int added = 0;
    for (size_t d = 0; d < node.root_bounds.size(); ++d) {
        const DimBound &db = node.root_bounds[d];
        if (!db.is_constant && db.extent_est >= 1 &&
            db.extent_est <= gtune.specialize_max_const_extent) {
            spec.add_baseline_guard(
                GuardAtom::output_dim_eq(static_cast<int>(d), db.min_est, db.extent_est));
            if (++added >= 2) {
                break;
            }
        }
    }
}

// Applies Rule 2 to the pure Stage 0 of `node`. Mutates `spec`.
void apply_canonical_tiling(FuncScheduleSpec &spec,
                            const FuncNode &node,
                            const TraceReport *trace,
                            const Target &target,
                            const HardwareModel &hw_model,
                            const ScopeTilePlan &plan,
                            const GrammarConfig &gtune,
                            const std::vector<int64_t> *compute_box_extents) {
    spec.stages.clear();
    if (is_extern_func(node) || spec.placement == PlacementKind::ComputeInline) {
        return;
    }

    if (num_func_stages(node) <= 0) {
        return;
    }

    if (hw_model.hierarchy.has_simt_workgroups()) {
        // Prevent PartitionLoops from splitting any GPU stage (ComputeRoot, GPUShared, or Register)
        // around boundary-clamp conditions before FuseGPUThreadLoops injects `gpu_thread_barrier()`,
        // which otherwise creates thread-divergent barriers and exponential NVPTX loop duplication.
        spec.never_partition_all = true;
    }

    const bool has_pure_def = !node.stages.empty() && node.stages[0].is_pure;
    if (!has_pure_def || is_pure_undef_stage(node, 0)) {
        return;
    }

    const StageDimsInfo dims = extract_stage_dims(node, trace, 0);
    if (dims.pure_dims.empty()) {
        spec.tile_x = 1;
        spec.tile_y = 1;
        spec.unroll_factor = 1;
        return;
    }

    std::set<std::string> used_vars = collect_all_func_var_names(node, trace);
    StageScheduleSpec st;
    st.stage_index = 0;

    if (hw_model.hierarchy.has_simt_workgroups()) {
        apply_gpu_canonical_tiling(
            spec, st, node, dims, hw_model, plan, gtune, compute_box_extents, used_vars);
    } else {
        apply_cpu_canonical_tiling(
            spec, st, node, dims, trace, target, hw_model, plan, gtune, compute_box_extents, used_vars);
    }

    if (!st.splits.empty() || !st.reorder_vars.empty() || !st.fuses.empty() || !st.bindings.empty()) {
        spec.stages.push_back(std::move(st));
    }

    // Prevent 3x `PartitionLoops` IR explosion on stages with large AST / `mux` trees (>= 64 ops/pt).
    int64_t stage_ops_per_pt = 0;
    bool has_wide_mux = false;
    for (const StageAnalysis &sa : node.stages) {
        stage_ops_per_pt += sa.ops.total_alu_ops();
        if (sa.rvar_mux_branch_factor >= 4) {
            has_wide_mux = true;
        }
    }
    if (stage_ops_per_pt >= 64 || has_wide_mux) {
        spec.never_partition_all = true;
    }
    if (spec.never_partition_all) {
        for (StageScheduleSpec &s : spec.stages) {
            for (LoopBinding &lb : s.bindings) {
                if (lb.partition == Partition::Never) {
                    lb.partition = Partition::Auto;
                }
            }
            s.bindings.erase(
                std::remove_if(s.bindings.begin(), s.bindings.end(),
                               [](const LoopBinding &lb) {
                                   return lb.annotation == LoopAnnotation::Serial &&
                                          lb.partition == Partition::Auto;
                               }),
                s.bindings.end());
        }
    }

    if (spec.placement == PlacementKind::ComputeRoot && node.is_output) {
        populate_output_specializations(spec, node, gtune);
    }
}

}  // namespace

void apply_stage_schedules(FuncScheduleSpec &spec,
                           const FuncNode &node,
                           const TraceReport *trace,
                           const Target &target,
                           const HardwareModel &hw_model,
                           const ScopeTilePlan &plan,
                           const GrammarConfig &gtune,
                           const std::vector<int64_t> *compute_box_extents) {
    apply_canonical_tiling(spec, node, trace, target, hw_model, plan, gtune, compute_box_extents);
    apply_rdom_decomposition(spec, node, trace, target, hw_model, plan, gtune, compute_box_extents);
}

void apply_stage_schedules(FuncScheduleSpec &spec,
                           const FuncNode &node,
                           const TraceReport *trace,
                           const Target &target,
                           const HardwareProfile &hw,
                           const ScopeTilePlan &plan,
                           const GrammarConfig &gtune,
                           const std::vector<int64_t> *compute_box_extents) {
    TuningConfig model_tuning;
    model_tuning.grammar = gtune;
    const HardwareModel hw_model = HardwareModel::from_profile(target, hw, model_tuning);
    apply_stage_schedules(spec, node, trace, target, hw_model, plan, gtune, compute_box_extents);
}

int align_up_quantum(int val, int quantum) {
    if (quantum <= 1 || val <= 0) {
        return val;
    }
    return ((val + quantum - 1) / quantum) * quantum;
}

int absorb_halo_sliver_tile(int tile, int64_t extent, bool is_output, bool require_two_tiles) {
    if (is_output || tile < 128 || (require_two_tiles && extent <= static_cast<int64_t>(tile) * 2)) {
        return tile;
    }
    const int64_t n_fit = extent / tile;
    const int64_t rem = extent - n_fit * tile;
    if (n_fit >= 2 && rem > 0 && rem * 4 <= n_fit * tile) {
        return static_cast<int>((extent + n_fit - 1) / n_fit);
    }
    return tile;
}

int64_t resolve_tiled_dim_extent(const StageDimsInfo &dims,
                                 size_t dim_idx,
                                 const std::vector<int64_t> *compute_box_extents) {
    if (compute_box_extents != nullptr && dim_idx < compute_box_extents->size() &&
        (*compute_box_extents)[dim_idx] > 0) {
        return (*compute_box_extents)[dim_idx];
    }
    return dim_idx < dims.pure_dims.size() ? dims.pure_dims[dim_idx].extent_est : int64_t{1};
}

bool has_all_static_bounds(const FuncNode &node) {
    if (node.root_bounds.empty() ||
        !std::all_of(node.root_bounds.begin(), node.root_bounds.end(),
                     [](const DimBound &db) { return db.is_constant; })) {
        return false;
    }
    for (const StageAnalysis &sa : node.stages) {
        for (const DimBound &rv : sa.rvars) {
            if (!rv.is_constant) {
                return false;
            }
        }
    }
    return true;
}

int stage_register_accumulator_cap(const HardwareModel &hw_model,
                                   const GrammarConfig &gtune,
                                   double reg_utilization_cap,
                                   int max_gpu_regs,
                                   int min_acc,
                                   int max_acc) {
    const double util = reg_utilization_cap > 0.0 ? reg_utilization_cap : gtune.register_accum_utilization_cap;
    int avail_regs = 16;
    if (hw_model.hierarchy.has_simt_workgroups()) {
        const int raw_regs = hw_model.raw_profile.gpu.max_registers_per_thread > 0 ?
                                 hw_model.hierarchy.registers_per_lane :
                                 (max_gpu_regs >= 96 ? 64 : 32);
        avail_regs = (std::min)(max_gpu_regs, raw_regs);
    } else {
        avail_regs = (std::max)(8, hw_model.hierarchy.registers_per_lane);
    }
    return clamp_int(static_cast<int>(std::floor(util * static_cast<double>(avail_regs))),
                     min_acc, max_acc);
}

int effective_workgroup_thread_cap(const HardwareModel &hw_model, const GrammarConfig &gtune) {
    int max_threads = (std::max)(32, hw_model.hierarchy.max_workgroup_threads);
    if (hw_model.caps.portable_gpu_workgroup_cap) {
        max_threads = (std::min)(max_threads, gtune.portable_gpu_max_workgroup);
    }
    return max_threads;
}

std::pair<int, int> clamp_2d_workgroup_shape(int req_bx,
                                             int req_by,
                                             int max_threads,
                                             int min_by) {
    const int bx = clamp_int(req_bx, 2, max_threads);
    int by = clamp_int(req_by, min_by, (std::max)(min_by, max_threads / bx));
    while (bx * by > max_threads && by > 2) {
        by /= 2;
    }
    return {bx, by};
}

TailStrategy select_tail_strategy(int stage_index,
                                  bool is_rvar,
                                  int64_t safe_extent,
                                  int factor,
                                  const Target &target,
                                  bool outer_is_parallel) {
    const HardwareCapabilities caps = HardwareCapabilities::from_target(target);
    if (stage_index >= 1 || is_rvar || caps.is_gpu) {
        return TailStrategy::GuardWithIf;
    }
    if (outer_is_parallel && caps.sanitizer_active) {
        return TailStrategy::GuardWithIf;
    }
    if (safe_extent >= 2 * static_cast<int64_t>(factor)) {
        return TailStrategy::ShiftInwards;
    }
    return TailStrategy::GuardWithIf;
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

}  // namespace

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
                                               const GrammarConfig &gtune) {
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

void retile_attached_func(FuncScheduleSpec &spec,
                          const FuncNode &node,
                          const TraceReport *trace,
                          const Target &target,
                          const HardwareProfile &hw,
                          const GrammarConfig &gtune,
                          FusionDepth level,
                          const std::vector<int64_t> *compute_box) {
    TuningConfig model_tuning;
    model_tuning.grammar = gtune;
    const HardwareModel hw_model = HardwareModel::from_profile(target, hw, model_tuning);
    ScopeTilePlan plan = ScopeTilePlan::for_hierarchy(hw_model.hierarchy);
    plan.lattice_level = level;
    apply_stage_schedules(spec, node, trace, target, hw_model, plan, gtune, compute_box);
}

void retile_attached_gpu_shared_func(FuncScheduleSpec &spec,
                                     const FuncNode &node,
                                     const TraceReport *trace,
                                     const Target &target,
                                     const HardwareProfile &hw,
                                     const TacticsConfig &ttune,
                                     const GrammarConfig &gtune,
                                     const std::vector<int64_t> &compute_box,
                                     const FuncScheduleSpec *host_spec) {
    TuningConfig model_tuning;
    model_tuning.tactics = ttune;
    model_tuning.grammar = gtune;
    const HardwareModel hw_model = HardwareModel::from_profile(target, hw, model_tuning);
    ScopeTilePlan plan = ScopeTilePlan::for_hierarchy(hw_model.hierarchy);
    plan.workgroup_x = ttune.shared_merge_block_x;
    plan.workgroup_y = ttune.shared_merge_block_y;
    if (host_spec != nullptr) {
        const auto [hbx, hby] = extract_effective_gpu_threads(*host_spec, plan);
        plan.workgroup_x = hbx;
        plan.workgroup_y = hby;
        for (const StageScheduleSpec &hst : host_spec->stages) {
            for (const LoopBinding &lb : hst.bindings) {
                if (lb.annotation == LoopAnnotation::GPULane) {
                    plan.use_subgroup_lanes = true;
                    break;
                }
            }
            if (plan.use_subgroup_lanes) {
                break;
            }
        }
    }
    apply_stage_schedules(spec, node, trace, target, hw_model, plan, gtune, &compute_box);
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
