#ifndef HALIDE_PROFILE_GUIDED_SYNTHESIS_CANDIDATE_CONFIG_H
#define HALIDE_PROFILE_GUIDED_SYNTHESIS_CANDIDATE_CONFIG_H

// Per-stage candidate configuration knobs and shared split/bind/fuse loop-builder helpers
// used across Placement, Storage, Tiling, Reduction, and TensorTiler.

#include "Config.h"
#include "analysis/Dataflow.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

enum class DominanceLatticeLevel {
    AllRoot = 0,                // Top of lattice: materialize non-inline producers at ComputeRoot
    OuterTileComputeAt = 1,     // ComputeAt(l_outer): per-task tile/block buffer within L2 / GPUShared
    SlidingRing = 2,            // StoreAt(l_outer) + ComputeAt(l_inner): folded ring buffer within L2
    InnerSubtileComputeAt = 3,  // ComputeAt(l_inner): L1D / register sub-tile buffer
};

enum class RDomStrategy {
    RegisterAccum = 0,
    RFactorParallel = 1,
    AtomicParallel = 2,
};

struct CPUCandidateConfig {
    DominanceLatticeLevel lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
    bool allow_inline = true;
    int vec_width_mult = 1;  // Multiplier k in k * natural_vector_size(T_stage)
    int tile_x = 0;          // 0 = 1D scanline; >0 = outer X-tile synthesized from F_outer(x)
    int tile_y = 32;         // Outer Y-strip/tile synthesized from F_outer(y)
    int unroll_x = 1;        // Bounded by Live-SSA / accumulator register cap
    int unroll_y = 1;        // Bounded by Live-SSA / accumulator register cap
    int unroll_c = 1;        // Third-axis register accumulator tile factor
    int phase_y = 1;         // Subgraph modular Y phase period (e.g. Bayer/interleave `y % 2`)
    int rvar_chunk = 0;      // >0 splits dominant RVar into (ro, ri, rvar_chunk) for tile staging
    bool inner_permute_non_stride1 = false;
    bool transpose_tile_l1 = false;
    bool fuse_outer_parallel = true;
    bool enable_explicit_fold = false;
    bool enable_async_ring = false;
    bool enable_prefetch = false;
    bool prefer_reuse_axis = false;
    bool enable_compute_with = false;
    bool self_wrap_scatter = false;
    RDomStrategy rdom_strategy = RDomStrategy::RegisterAccum;
    int rfactor_split = 4;
};

struct GPUCandidateConfig {
    int bx = 16;
    int by = 16;
    int coarsen_x = 1;
    int coarsen_y = 1;
    int rvar_chunk = 0;
    bool stage_rvar_in_shared = false;
    bool use_async_shared_copy = false;
    bool prefer_reuse_axis = false;
    bool use_gpu_lanes = false;
    bool enable_compute_with = false;
    bool self_wrap_scatter = false;
    bool allow_round_up_outer = false;
    DominanceLatticeLevel lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
    bool allow_inline = true;
    RDomStrategy rdom_strategy = RDomStrategy::RegisterAccum;
    int rfactor_split = 8;
};

// Prefixes of loop names that placement matches in consumer scope paths: the outer loop of a
// stage's SIMD x split, and the outer loop of a channel-first micro-kernel's vector split
// (`TensorTiler` builds it as `pg_` + `do` on root stages).
constexpr char kVecTileOuterPrefix[] = "pg_xo";
constexpr char kChannelTileOuterPrefix[] = "pg_do";

// GPU warp / SIMD-group width used for tiling: the profiled width (32 when unknown), at least 16.
inline int gpu_warp(const HardwareProfile &hw) {
    return (std::max)(16, hw.gpu.warp_or_simdgroup_width > 0 ? hw.gpu.warp_or_simdgroup_width : 32);
}

// Threads per workgroup available for tiling: the profiled limit (`portable_gpu_max_workgroup`
// when unknown), at least 32.
inline int gpu_max_threads(const HardwareProfile &hw, const GrammarConfig &gtune) {
    return (std::max)(32, hw.gpu.max_threads_per_threadgroup > 0 ?
                              hw.gpu.max_threads_per_threadgroup :
                              gtune.portable_gpu_max_workgroup);
}

// Number of SIMD accumulator registers a CPU register tile may occupy:
// `register_accum_utilization_cap` of the vector register file (at least 8), clamped to [2, 24].
inline int cpu_acc_reg_cap(const HardwareProfile &hw, const GrammarConfig &gtune) {
    return clamp_int(
        static_cast<int>(std::floor(gtune.register_accum_utilization_cap *
                                    (std::max)(8, hw.simd.num_vector_registers))),
        2, 24);
}

// The multiple of `q` in `[max(q, target / 2), min(extent, 2 * target)]` that divides `extent` and is
// closest to `target` (the smallest on ties), or 0 if none exists or the range spans over 256 steps.
int nearest_aligned_divisor(int64_t extent, int target, int q);

// Splits `var` by `factor` (`GuardWithIf`) into fresh `outer_prefix` / `inner_prefix` loops and
// unrolls the inner one. Returns `{outer, inner}`.
inline std::pair<std::string, std::string> split_and_unroll(StageScheduleSpec &st,
                                                            const std::string &var,
                                                            int factor,
                                                            const char *outer_prefix,
                                                            const char *inner_prefix,
                                                            std::set<std::string> &used_vars,
                                                            bool is_rvar = false) {
    std::string outer = make_unique_var(outer_prefix, used_vars);
    std::string inner = make_unique_var(inner_prefix, used_vars);
    st.splits.push_back({var, outer, inner, factor, TailStrategy::GuardWithIf, is_rvar});
    st.bindings.push_back({inner, LoopAnnotation::Unroll, is_rvar});
    return {std::move(outer), std::move(inner)};
}

// Splits pure `var` into `block_var` and `threads`-wide `thread_var`. When `coarsen > 1`, each
// thread also covers `coarsen` contiguous points in a fresh innermost loop (from `full_prefix` /
// `inner_prefix`) bound to `inner_ann`; that loop's name is returned (empty when not coarsened).
inline std::string split_coarsened_thread_axis(StageScheduleSpec &st,
                                               const std::string &var,
                                               const std::string &block_var,
                                               const std::string &thread_var,
                                               int threads,
                                               int coarsen,
                                               const char *full_prefix,
                                               const char *inner_prefix,
                                               std::set<std::string> &used_vars,
                                               LoopAnnotation inner_ann = LoopAnnotation::Unroll,
                                               TailStrategy outer_tail = TailStrategy::GuardWithIf) {
    if (coarsen <= 1) {
        st.splits.push_back({var, block_var, thread_var, threads, outer_tail, false});
        return std::string();
    }
    std::string full = make_unique_var(full_prefix, used_vars);
    std::string inner = make_unique_var(inner_prefix, used_vars);
    st.splits.push_back({var, block_var, full, threads * coarsen, outer_tail, false});
    const TailStrategy inner_tail =
        (st.stage_index == 0) ? TailStrategy::ShiftInwards : TailStrategy::GuardWithIf;
    st.splits.push_back({full, thread_var, inner, coarsen, inner_tail, false});
    st.bindings.push_back({inner, inner_ann, false});
    return inner;
}

// Binds `extra` outer pure loops to `GPUBlock`. GPU backends support at most three block
// dimensions, so two or more extra loops are first fused (inner to outer) into one `pg_bz` loop.
inline void bind_extra_block_dims(StageScheduleSpec &st,
                                  const std::vector<std::string> &extra,
                                  std::set<std::string> &used_vars) {
    if (extra.empty()) {
        return;
    }
    std::string cur = extra[0];
    for (size_t i = 1; i < extra.size(); ++i) {
        std::string fused = make_unique_var("pg_bz", used_vars);
        st.fuses.push_back({cur, extra[i], fused});
        cur = std::move(fused);
    }
    st.bindings.push_back({cur, LoopAnnotation::GPUBlock, false});
}

// Requests `.rfactor()` of `rvar` into `factor`-sized slices with fresh `pg_rfo` / `pg_rfi` /
// `pg_rf_u` names.
inline void enable_rfactor(StageScheduleSpec &st,
                           const std::string &rvar,
                           int factor,
                           bool vectorize_intermediate,
                           std::set<std::string> &used_vars) {
    st.rfactor = RFactorSpec{true,
                             rvar,
                             make_unique_var("pg_rfo", used_vars),
                             make_unique_var("pg_rfi", used_vars),
                             make_unique_var("pg_rf_u", used_vars),
                             factor,
                             vectorize_intermediate};
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SYNTHESIS_CANDIDATE_CONFIG_H
