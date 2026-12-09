#ifndef HALIDE_PROFILE_GUIDED_LOOP_BUILDERS_H
#define HALIDE_PROFILE_GUIDED_LOOP_BUILDERS_H

// Small builders for the split/bind/fuse idioms shared by the Stage 0 tiling (Tiling.cpp),
// update-stage (Reduction.cpp), and tensor-contraction (TensorTiler.cpp) grammars. Fresh loop
// names come from `make_unique_var`, so callers must keep the same prefixes and call order to
// keep generated schedules stable.

#include "FuncQueries.h"
#include "HardwareProfile.h"
#include "ScheduleTree.h"
#include "TuningConfig.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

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
inline int gpu_max_threads(const HardwareProfile &hw, const GrammarTuningConfig &gtune) {
    return (std::max)(32, hw.gpu.max_threads_per_threadgroup > 0 ?
                              hw.gpu.max_threads_per_threadgroup :
                              gtune.portable_gpu_max_workgroup);
}

// Number of SIMD accumulator registers a CPU register tile may occupy:
// `register_accum_utilization_cap` of the vector register file (at least 8), clamped to [2, 24].
inline int cpu_acc_reg_cap(const HardwareProfile &hw, const GrammarTuningConfig &gtune) {
    return clamp_int(
        static_cast<int>(std::floor(gtune.register_accum_utilization_cap *
                                    (std::max)(8, hw.simd.num_vector_registers))),
        2, 24);
}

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
                                               LoopAnnotation inner_ann = LoopAnnotation::Unroll) {
    if (coarsen <= 1) {
        st.splits.push_back({var, block_var, thread_var, threads, TailStrategy::GuardWithIf, false});
        return std::string();
    }
    std::string full = make_unique_var(full_prefix, used_vars);
    std::string inner = make_unique_var(inner_prefix, used_vars);
    st.splits.push_back({var, block_var, full, threads * coarsen, TailStrategy::GuardWithIf, false});
    st.splits.push_back({full, thread_var, inner, coarsen, TailStrategy::GuardWithIf, false});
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
    st.rfactor.enabled = true;
    st.rfactor.rvar_name = rvar;
    st.rfactor.outer_rvar_name = make_unique_var("pg_rfo", used_vars);
    st.rfactor.inner_rvar_name = make_unique_var("pg_rfi", used_vars);
    st.rfactor.helper_var_name = make_unique_var("pg_rf_u", used_vars);
    st.rfactor.factor = factor;
    st.rfactor.vectorize_intermediate = vectorize_intermediate;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_LOOP_BUILDERS_H
