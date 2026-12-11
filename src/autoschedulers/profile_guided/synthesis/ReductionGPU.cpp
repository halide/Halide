#include "synthesis/Reduction.h"

#include "analysis/Dataflow.h"
#include "hardware/Model.h"
#include "synthesis/CandidateConfig.h"
#include "synthesis/TensorTiler.h"

#include <algorithm>
#include <cstdint>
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

bool supports_gpu_atomic_type(const Target &target, Type t) {
    return HardwareCapabilities::from_target(target).supports_atomic(t);
}

// Computes the product of estimated reduction extents across `dims.rvars` (clamped at 2^30).
// Inputs: `dims`. Outputs: `int64_t`. Side effects: none.

struct GPUUpdateContext {
    const StageAnalysis *sa;
    const AssocCheckInfo &assoc;
    bool is_scatter;
    const Target &target;
    const HardwareProfile &hw;
    const GPUCandidateConfig &gpu_cfg;
    const GrammarConfig &gtune;
    int max_threads;
    int warp;
    bool gpu_atomic_ok;      // Single-tuple commutative update with hardware atomic support
    bool expose_outer_rvar;  // Split an outer `RVar` chunk for producer staging
    int rvar_chunk;
};

// Root update stage with no pure dims (scalar reduction): parallelize the last `RVar` across
// blocks and threads with hardware atomics, or split it with `.rfactor()`.
void schedule_gpu_scalar_root_update(StageScheduleSpec &st,
                                     const StageDimsInfo &dims,
                                     const GPUUpdateContext &u,
                                     std::set<std::string> &used_vars) {
    const DimBound &rv0 = dims.rvars.back();
    if (u.gpu_cfg.rdom_strategy == RDomStrategy::AtomicParallel && u.gpu_atomic_ok && rv0.extent_est >= 32) {
        st.use_atomic = true;
        const bool use_lanes = u.gpu_cfg.use_gpu_lanes && HardwareCapabilities::gpu_lanes_supported(u.target, u.hw);
        const int b1 = use_lanes ?
                           u.warp :
                           clamp_int(u.warp * 4, u.warp, (std::min)(u.max_threads, u.gtune.portable_gpu_max_workgroup));
        std::string ro = make_unique_var("pg_ro", used_vars);
        std::string ri = make_unique_var("pg_ri", used_vars);
        st.splits.push_back({rv0.var, ro, ri, b1, TailStrategy::GuardWithIf, true});
        for (size_t i = 0; i + 1 < dims.rvars.size(); ++i) {
            st.reorder_vars.push_back(dims.rvars[i].var);
        }
        st.reorder_vars.push_back(ri);
        st.reorder_vars.push_back(ro);
        st.bindings.push_back({ri, use_lanes ? LoopAnnotation::GPULane : LoopAnnotation::GPUThread, true});
        st.bindings.push_back({ro, LoopAnnotation::GPUBlock, true});
    } else if (u.gpu_cfg.rdom_strategy == RDomStrategy::RFactorParallel &&
               u.assoc.associative && u.assoc.all_binary_self_update && rv0.extent_est >= 32) {
        enable_rfactor(st, rv0.var, clamp_int(u.gpu_cfg.rfactor_split, 2, 32), /*vectorize_intermediate=*/false, used_vars);
    }
    return;
}

// Root update stage with one pure dim: coalesced atomic row scatter, atomic `RVar` block
// parallelism for small 1D grids, or 1D thread blocks with `RVar` staging.
void schedule_gpu_1d_root_update(StageScheduleSpec &st,
                                 const StageDimsInfo &dims,
                                 const GPUUpdateContext &u,
                                 std::set<std::string> &used_vars) {
    if (u.is_scatter && !dims.rvars.empty() && u.gpu_atomic_ok &&
        u.gpu_cfg.rdom_strategy == RDomStrategy::AtomicParallel &&
        dims.rvars.back().extent_est >= u.warp) {
        // Law 4: Coalesce 1D row-histogram scatters (`hist_rows(bin(rx, y), y) += 1`) across
        // `GPULane`/`GPUThread` along `rx` with hardware atomics and bind `y` to `GPUBlock`.
        st.use_atomic = true;
        const DimBound &rv0 = dims.rvars.back();
        const bool use_lanes = u.gpu_cfg.use_gpu_lanes && HardwareCapabilities::gpu_lanes_supported(u.target, u.hw);
        const int b1 = use_lanes ?
                           u.warp :
                           clamp_int(u.warp * 2, u.warp, (std::min)(u.max_threads, u.gtune.portable_gpu_max_workgroup));
        std::string ro = make_unique_var("pg_ro", used_vars);
        std::string ri = make_unique_var("pg_ri", used_vars);
        st.splits.push_back({rv0.var, ro, ri, b1, TailStrategy::GuardWithIf, true});
        for (size_t i = 0; i + 1 < dims.rvars.size(); ++i) {
            st.reorder_vars.push_back(dims.rvars[i].var);
        }
        st.reorder_vars.push_back(ri);
        st.reorder_vars.push_back(ro);
        st.reorder_vars.push_back(dims.pure_dims[0].var);
        st.bindings.push_back({ri, use_lanes ? LoopAnnotation::GPULane : LoopAnnotation::GPUThread, true});
        st.bindings.push_back({dims.pure_dims[0].var, LoopAnnotation::GPUBlock, false});
        return;
    }
    const int b1 = clamp_int(u.gpu_cfg.bx * u.gpu_cfg.by, u.warp, (std::min)(u.max_threads, u.gtune.portable_gpu_max_workgroup));
    std::string bx_var = make_unique_var("pg_bx", used_vars);
    std::string tx_var = make_unique_var("pg_tx", used_vars);
    st.splits.push_back({dims.pure_dims[0].var, bx_var, tx_var, b1, TailStrategy::GuardWithIf, false});
    const int64_t est_blocks_1d = (dims.pure_dims[0].extent_est + b1 - 1) / (std::max)(1, b1);
    const int64_t min_sm_blocks = static_cast<int64_t>(
        std::ceil(u.gtune.gpu_min_blocks_per_sm * (std::max)(1, u.hw.gpu.compute_units)));
    const bool severe_sm_underfill =
        (est_blocks_1d * 2 < min_sm_blocks && u.assoc.associative &&
         dims.rvars.size() == 1 && dims.rvars[0].extent_est >= 256);
    if (!u.is_scatter &&
        (u.gpu_cfg.rdom_strategy == RDomStrategy::AtomicParallel || severe_sm_underfill) &&
        u.gpu_atomic_ok && dims.rvars.size() == 1 &&
        dims.rvars[0].extent_est >= 32 && est_blocks_1d < min_sm_blocks) {
        // Parallelize outer `RVar` across `GPUBlock`s via hardware atomics when the 1D
        // pure output grid has fewer blocks than GPU SMs (e.g. `hist(x) += hist_rows(x, ry)`).
        st.use_atomic = true;
        const int r_blk = clamp_int(u.rvar_chunk, 16, 64);
        std::string ro = make_unique_var("pg_ro", used_vars);
        std::string ri = make_unique_var("pg_ri", used_vars);
        st.splits.push_back({dims.rvars[0].var, ro, ri, r_blk, TailStrategy::GuardWithIf, true});
        st.reorder_vars.push_back(ri);
        st.reorder_vars.push_back(tx_var);
        st.reorder_vars.push_back(ro);
        st.reorder_vars.push_back(bx_var);
        st.bindings.push_back({tx_var, LoopAnnotation::GPUThread, false});
        st.bindings.push_back({ro, LoopAnnotation::GPUBlock, true});
        st.bindings.push_back({bx_var, LoopAnnotation::GPUBlock, false});
        return;
    }
    std::vector<std::string> in_rv;
    std::vector<std::string> out_rv;
    partition_stage_rvars_for_staging(st, dims, u.expose_outer_rvar, u.rvar_chunk, false, u.gtune, used_vars, in_rv, out_rv);
    for (const std::string &rv : in_rv) {
        st.reorder_vars.push_back(rv);
    }
    st.reorder_vars.push_back(tx_var);
    for (const std::string &rv : out_rv) {
        st.reorder_vars.push_back(rv);
    }
    st.reorder_vars.push_back(bx_var);
    st.bindings.push_back({tx_var, LoopAnnotation::GPUThread, false});
    st.bindings.push_back({bx_var, LoopAnnotation::GPUBlock, false});
    return;
}

// Small-grid scatter update OR 2D+ multi-RVar spatial scatter (e.g. bilateral histogram splat):
// coalesce `r0` (`r8_x`) and `x_inner` across `GPUThread` with `atomic()` and unroll bounded
// channel dim `c <= 4` so input loads are stride-1 coalesced per warp and `c` evaluates once.
bool try_schedule_gpu_atomic_scatter_update(StageScheduleSpec &st,
                                            const StageDimsInfo &dims,
                                            const GPUUpdateContext &u,
                                            std::set<std::string> &used_vars) {
    const int64_t est_blocks_xy =
        ((dims.pure_dims[0].extent_est + u.gpu_cfg.bx - 1) / (std::max)(1, u.gpu_cfg.bx)) *
        ((dims.pure_dims[1].extent_est + u.gpu_cfg.by - 1) / (std::max)(1, u.gpu_cfg.by));
    const int64_t min_sm_blocks = static_cast<int64_t>(
        std::ceil(u.gtune.gpu_min_blocks_per_sm * (std::max)(1, u.hw.gpu.compute_units)));
    if (dims.rvars.size() >= 2 && dims.pure_dims.size() >= 2 &&
        dims.rvars[0].extent_est >= 4 && dims.pure_dims[0].extent_est >= 8 &&
        u.gpu_cfg.rdom_strategy == RDomStrategy::AtomicParallel) {
        st.use_atomic = true;
        const int r0_thr = (dims.rvars[0].extent_est <= 16) ?
                               static_cast<int>(dims.rvars[0].extent_est) :
                               8;
        const int x_cell = clamp_int(u.warp / r0_thr, 1, (std::min)(8, static_cast<int>(dims.pure_dims[0].extent_est / 4)));
        const int r1_thr = (dims.rvars[1].extent_est >= 4) ?
                               clamp_int(u.max_threads / (r0_thr * x_cell), 1, (std::min)(8, static_cast<int>(dims.rvars[1].extent_est))) :
                               static_cast<int>((std::max)(int64_t{1}, dims.rvars[1].extent_est));
        std::string bx_var = make_unique_var("pg_bx", used_vars);
        std::string tx_var = make_unique_var("pg_tx", used_vars);
        st.splits.push_back({dims.pure_dims[0].var, bx_var, tx_var, x_cell, TailStrategy::GuardWithIf, false});

        std::string co_var;
        std::string ci_var;
        if (dims.pure_dims.size() >= 3 &&
            dims.pure_dims.back().extent_est >= 2 &&
            dims.pure_dims.back().extent_est <= u.gtune.small_rvar_unroll_product_cap * 2) {
            const int c_ext = static_cast<int>(dims.pure_dims.back().extent_est);
            std::tie(co_var, ci_var) = split_and_unroll(st, dims.pure_dims.back().var, c_ext, "pg_co", "pg_ci", used_vars);
        }

        std::string r0_t = dims.rvars[0].var;
        std::string r0_o;
        if (dims.rvars[0].extent_est > r0_thr) {
            r0_o = make_unique_var("pg_r0o", used_vars);
            r0_t = make_unique_var("pg_r0t", used_vars);
            st.splits.push_back({dims.rvars[0].var, r0_o, r0_t, r0_thr, TailStrategy::GuardWithIf, true});
        }
        std::string r1_t = dims.rvars[1].var;
        std::string r1_o;
        if (dims.rvars[1].extent_est > r1_thr) {
            r1_o = make_unique_var("pg_r1o", used_vars);
            r1_t = make_unique_var("pg_r1t", used_vars);
            st.splits.push_back({dims.rvars[1].var, r1_o, r1_t, r1_thr, TailStrategy::GuardWithIf, true});
        }

        if (!ci_var.empty()) {
            st.reorder_vars.push_back(ci_var);
        }
        for (size_t ri = 2; ri < dims.rvars.size(); ++ri) {
            st.reorder_vars.push_back(dims.rvars[ri].var);
        }
        if (!r0_o.empty()) {
            st.reorder_vars.push_back(r0_o);
        }
        if (!r1_o.empty()) {
            st.reorder_vars.push_back(r1_o);
        }
        st.reorder_vars.push_back(r0_t);
        st.reorder_vars.push_back(tx_var);
        if (r1_thr > 1) {
            st.reorder_vars.push_back(r1_t);
        }
        st.reorder_vars.push_back(bx_var);
        std::vector<std::string> extra_blk;
        for (size_t pi = 1; pi + (ci_var.empty() ? 0 : 1) < dims.pure_dims.size(); ++pi) {
            extra_blk.push_back(dims.pure_dims[pi].var);
            st.reorder_vars.push_back(dims.pure_dims[pi].var);
        }
        if (!co_var.empty()) {
            extra_blk.push_back(co_var);
            st.reorder_vars.push_back(co_var);
        }

        st.bindings.push_back({r0_t, LoopAnnotation::GPUThread, true});
        st.bindings.push_back({tx_var, LoopAnnotation::GPUThread, false});
        if (r1_thr > 1) {
            st.bindings.push_back({r1_t, LoopAnnotation::GPUThread, true});
        }
        st.bindings.push_back({bx_var, LoopAnnotation::GPUBlock, false});
        bind_extra_block_dims(st, extra_blk, used_vars);
        return true;
    }
    if (est_blocks_xy < min_sm_blocks &&
        (u.gpu_cfg.rdom_strategy == RDomStrategy::AtomicParallel || dims.pure_dims.size() >= 3)) {
        st.use_atomic = true;
        const int b1 = clamp_int(u.warp, 8, u.max_threads);
        std::string bx_var = make_unique_var("pg_bx", used_vars);
        std::string tx_var = make_unique_var("pg_tx", used_vars);
        st.splits.push_back({dims.pure_dims[0].var, bx_var, tx_var, b1, TailStrategy::GuardWithIf, false});

        std::string co_var;
        std::string ci_var;
        if (dims.pure_dims.size() >= 3 &&
            dims.pure_dims.back().extent_est >= 2 &&
            dims.pure_dims.back().extent_est <= u.gtune.small_rvar_unroll_product_cap * 2) {
            const int c_ext = static_cast<int>(dims.pure_dims.back().extent_est);
            std::tie(co_var, ci_var) = split_and_unroll(st, dims.pure_dims.back().var, c_ext, "pg_co", "pg_ci", used_vars);
        }

        if (!ci_var.empty()) {
            st.reorder_vars.push_back(ci_var);
        }
        for (size_t ri = 0; ri + 1 < dims.rvars.size(); ++ri) {
            st.reorder_vars.push_back(dims.rvars[ri].var);
        }
        if (!co_var.empty()) {
            st.reorder_vars.push_back(co_var);
        }
        for (size_t pi = 2; pi + (ci_var.empty() ? 0 : 1) < dims.pure_dims.size(); ++pi) {
            st.reorder_vars.push_back(dims.pure_dims[pi].var);
        }
        const std::string &par_rv = dims.rvars.back().var;
        st.reorder_vars.push_back(tx_var);
        st.reorder_vars.push_back(par_rv);
        st.reorder_vars.push_back(bx_var);
        st.reorder_vars.push_back(dims.pure_dims[1].var);

        st.bindings.push_back({tx_var, LoopAnnotation::GPUThread, false});
        st.bindings.push_back({par_rv, LoopAnnotation::GPUBlock, true});
        st.bindings.push_back({bx_var, LoopAnnotation::GPUBlock, false});
        st.bindings.push_back({dims.pure_dims[1].var, LoopAnnotation::GPUBlock, false});
        return true;
    }
    return false;
}

// Sequential recurrence on GPU (e.g., causal/anti-causal IIR scan): bind stride-1 `dx` to
// `GPULane`/`GPUThread`, keep small trailing channel axes (`extent <= 8`) on `GPUBlock`
// (never `GPUThread` where `< warp` extents mask lanes idle), unroll `cx` independent chains
// per thread for MLP/ILP, and unroll sequential `RVar` steps by 8 to pipeline global loads.
void schedule_gpu_sequential_recurrence_update(StageScheduleSpec &st,
                                               const StageDimsInfo &dims,
                                               const GPUUpdateContext &u,
                                               std::set<std::string> &used_vars) {
    const bool use_lanes = u.gpu_cfg.use_gpu_lanes && HardwareCapabilities::gpu_lanes_supported(u.target, u.hw);
    const int b1 = use_lanes ? u.warp : clamp_int(u.gpu_cfg.bx, u.warp, (std::min)(u.max_threads, 128));
    const int cx = (u.gpu_cfg.coarsen_x > 1 && dims.pure_dims[0].extent_est >= b1 * u.gpu_cfg.coarsen_x * 2) ?
                       (std::min)(u.gpu_cfg.coarsen_x, 4) :
                       1;
    std::string bx_var = make_unique_var("pg_bx", used_vars);
    std::string tx_var = make_unique_var("pg_tx", used_vars);
    const std::string txi_var = split_coarsened_thread_axis(
        st, dims.pure_dims[0].var, bx_var, tx_var, b1, cx, "pg_txf", "pg_txi", used_vars);

    std::vector<std::string> rv_order;
    for (size_t ri = 0; ri < dims.rvars.size(); ++ri) {
        const DimBound &rv = dims.rvars[ri];
        if (ri == 0 && rv.extent_est >= 32) {
            const auto [ro, rii] = split_and_unroll(st, rv.var, 8, "pg_ro", "pg_ri", used_vars, /*is_rvar=*/true);
            rv_order.push_back(rii);
            rv_order.push_back(ro);
        } else {
            rv_order.push_back(rv.var);
        }
    }

    if (!txi_var.empty()) {
        st.reorder_vars.push_back(txi_var);
    }
    for (const std::string &rvn : rv_order) {
        st.reorder_vars.push_back(rvn);
    }
    st.reorder_vars.push_back(tx_var);
    st.reorder_vars.push_back(bx_var);
    std::vector<std::string> extra_blk;
    for (size_t pi = 1; pi < dims.pure_dims.size(); ++pi) {
        extra_blk.push_back(dims.pure_dims[pi].var);
        st.reorder_vars.push_back(dims.pure_dims[pi].var);
    }
    st.bindings.push_back({tx_var, use_lanes ? LoopAnnotation::GPULane : LoopAnnotation::GPUThread, false});
    st.bindings.push_back({bx_var, LoopAnnotation::GPUBlock, false});
    bind_extra_block_dims(st, extra_blk, used_vars);
    return;
}

// Root associative update stage: 2D `(bx, by)` thread blocks with optional `(cx, cy)` register
// coarsening, small channel unrolling, `RVar` staging, and extra pure dims fused onto `GPUBlock`.
void schedule_gpu_root_update_tiles(StageScheduleSpec &st,
                                    const StageDimsInfo &dims,
                                    const GPUUpdateContext &u,
                                    std::set<std::string> &used_vars) {
    const int s0 = (dims.pure_dims.size() >= 3 && dims.pure_dims[0].extent_est <= 4) ? 1 : 0;
    std::string ci_var;
    std::string co_var;
    if (s0 == 1) {
        const int c_ext = static_cast<int>((std::max)(int64_t{2}, dims.pure_dims[0].extent_est));
        std::tie(co_var, ci_var) = split_and_unroll(st, dims.pure_dims[0].var, c_ext, "pg_co", "pg_ci", used_vars);
    } else if (dims.pure_dims.size() >= 3 &&
               dims.pure_dims.back().extent_est >= 2 && dims.pure_dims.back().extent_est <= 4) {
        const int c_ext = static_cast<int>(dims.pure_dims.back().extent_est);
        std::tie(co_var, ci_var) = split_and_unroll(st, dims.pure_dims.back().var, c_ext, "pg_co", "pg_ci", used_vars);
    }

    int bx = clamp_int(u.gpu_cfg.bx, 2, u.max_threads);
    int by = clamp_int(u.gpu_cfg.by, 2, (std::max)(2, u.max_threads / bx));
    while (bx * by > u.max_threads && by > 2) {
        by /= 2;
    }

    const int avail_gpu_regs = u.hw.gpu.max_registers_per_thread > 0 ?
                                   (std::min)(64, u.hw.gpu.max_registers_per_thread) :
                                   32;
    const int gpu_acc_cap = clamp_int(
        static_cast<int>(std::floor(u.gtune.register_accum_utilization_cap * avail_gpu_regs)), 1, 16);
    const bool allow_coarsen = !u.is_scatter && u.assoc.associative;
    const int cx = (allow_coarsen && u.gpu_cfg.coarsen_x > 1 &&
                    dims.pure_dims[s0].extent_est >= bx * u.gpu_cfg.coarsen_x * 2) ?
                       (std::min)(u.gpu_cfg.coarsen_x, (std::min)(u.gtune.max_register_tile_dim, gpu_acc_cap)) :
                       1;
    const int cy = (allow_coarsen && u.gpu_cfg.coarsen_y > 1 &&
                    dims.pure_dims[s0 + 1].extent_est >= by * u.gpu_cfg.coarsen_y * 2) ?
                       (std::min)(u.gpu_cfg.coarsen_y, (std::min)(u.gtune.max_register_tile_dim, (std::max)(1, gpu_acc_cap / cx))) :
                       1;

    std::string bx_var = make_unique_var("pg_bx", used_vars);
    std::string tx_var = make_unique_var("pg_tx", used_vars);
    std::string by_var = make_unique_var("pg_by", used_vars);
    std::string ty_var = make_unique_var("pg_ty", used_vars);
    const std::string txi_var = split_coarsened_thread_axis(
        st, dims.pure_dims[s0].var, bx_var, tx_var, bx, cx, "pg_txf", "pg_txi", used_vars);
    const std::string tyi_var = split_coarsened_thread_axis(
        st, dims.pure_dims[s0 + 1].var, by_var, ty_var, by, cy, "pg_tyf", "pg_tyi", used_vars);

    std::vector<std::string> in_rv;
    std::vector<std::string> out_rv;
    partition_stage_rvars_for_staging(
        st, dims, u.expose_outer_rvar, u.rvar_chunk, cx * cy > 1, u.gtune, used_vars, in_rv, out_rv, /*is_gpu=*/true);

    if (!ci_var.empty()) {
        st.reorder_vars.push_back(ci_var);
    }
    if (!txi_var.empty()) {
        st.reorder_vars.push_back(txi_var);
    }
    if (!tyi_var.empty()) {
        st.reorder_vars.push_back(tyi_var);
    }
    for (const std::string &rv : in_rv) {
        st.reorder_vars.push_back(rv);
    }
    if (!co_var.empty() && s0 == 1) {
        st.reorder_vars.push_back(co_var);
    }
    st.reorder_vars.push_back(tx_var);
    st.reorder_vars.push_back(ty_var);
    for (const std::string &rv : out_rv) {
        st.reorder_vars.push_back(rv);
    }
    st.reorder_vars.push_back(bx_var);
    st.reorder_vars.push_back(by_var);

    const bool unrolled_back_c = (!ci_var.empty() && s0 == 0);
    std::vector<std::string> extra;
    if (unrolled_back_c && !co_var.empty()) {
        extra.push_back(co_var);
        st.reorder_vars.push_back(co_var);
    }
    const size_t pure_end = dims.pure_dims.size() - (unrolled_back_c ? 1 : 0);
    for (size_t i = static_cast<size_t>(s0 + 2); i < pure_end; ++i) {
        extra.push_back(dims.pure_dims[i].var);
        st.reorder_vars.push_back(dims.pure_dims[i].var);
    }

    const LoopAnnotation tx_ann =
        (u.gpu_cfg.use_gpu_lanes && bx == u.warp && HardwareCapabilities::gpu_lanes_supported(u.target, u.hw)) ?
            LoopAnnotation::GPULane :
            LoopAnnotation::GPUThread;
    st.bindings.push_back({tx_var, tx_ann, false});
    st.bindings.push_back({ty_var, LoopAnnotation::GPUThread, false});
    st.bindings.push_back({bx_var, LoopAnnotation::GPUBlock, false});
    st.bindings.push_back({by_var, LoopAnnotation::GPUBlock, false});
    bind_extra_block_dims(st, extra, used_vars);
}

// Block-level `MemoryType::Register` update stage: each thread owns a `(cx, cy)` unrolled register
// subtile of the block box with `RVar` staging between the register tile and thread loops.
bool try_schedule_gpu_block_register_update(StageScheduleSpec &st,
                                            const StageDimsInfo &dims,
                                            const GPUUpdateContext &u,
                                            const FuncScheduleSpec &spec,
                                            const std::vector<int64_t> *compute_box_extents,
                                            std::set<std::string> &used_vars) {
    const int64_t blk_box_x = (compute_box_extents && !compute_box_extents->empty()) ?
                                  (*compute_box_extents)[0] :
                                  dims.pure_dims[0].extent_est;
    const int64_t blk_box_y = (compute_box_extents && compute_box_extents->size() >= 2) ?
                                  (*compute_box_extents)[1] :
                                  (dims.pure_dims.size() >= 2 ? dims.pure_dims[1].extent_est : int64_t{1});
    const bool is_block_register =
        (spec.memory_type == MemoryType::Register &&
         u.gpu_cfg.bx >= 2 && u.gpu_cfg.by >= 2 &&
         dims.pure_dims.size() >= 2 &&
         blk_box_x >= u.gpu_cfg.bx &&
         blk_box_y >= u.gpu_cfg.by);
    if (is_block_register) {
        const int bx = (std::max)(2, u.gpu_cfg.bx);
        const int by = (std::max)(2, u.gpu_cfg.by);
        const int cx = static_cast<int>((std::max)(int64_t{1}, blk_box_x / bx));
        const int cy = static_cast<int>((std::max)(int64_t{1}, blk_box_y / by));

        std::string px_var = dims.pure_dims[0].var;
        std::string py_var = dims.pure_dims[1].var;
        std::string pxi_var;
        std::string pyi_var;
        if (cx > 1) {
            std::tie(px_var, pxi_var) = split_and_unroll(st, dims.pure_dims[0].var, cx, "pg_ux", "pg_uxi", used_vars);
        }
        if (cy > 1) {
            std::tie(py_var, pyi_var) = split_and_unroll(st, dims.pure_dims[1].var, cy, "pg_uy", "pg_uyi", used_vars);
        }

        std::vector<std::string> in_rv;
        std::vector<std::string> out_rv;
        partition_stage_rvars_for_staging(
            st, dims, u.expose_outer_rvar, u.rvar_chunk, cx * cy > 1, u.gtune, used_vars, in_rv, out_rv, /*is_gpu=*/true);

        if (!pxi_var.empty()) {
            st.reorder_vars.push_back(pxi_var);
        }
        if (!pyi_var.empty()) {
            st.reorder_vars.push_back(pyi_var);
        }
        for (size_t d = 2; d < dims.pure_dims.size(); ++d) {
            const int64_t ext = dims.pure_dims[d].extent_est;
            if (ext >= 2 && ext <= 8) {
                const auto [uo, ui] = split_and_unroll(st, dims.pure_dims[d].var, static_cast<int>(ext), "pg_uo", "pg_ui", used_vars);
                st.reorder_vars.push_back(ui);
                st.reorder_vars.push_back(uo);
            } else {
                st.reorder_vars.push_back(dims.pure_dims[d].var);
            }
        }
        for (const std::string &rv : in_rv) {
            st.reorder_vars.push_back(rv);
        }
        st.reorder_vars.push_back(px_var);
        st.reorder_vars.push_back(py_var);
        for (const std::string &rv : out_rv) {
            st.reorder_vars.push_back(rv);
        }

        const LoopAnnotation px_ann =
            (u.gpu_cfg.use_gpu_lanes && bx == u.warp && HardwareCapabilities::gpu_lanes_supported(u.target, u.hw)) ?
                LoopAnnotation::GPULane :
                LoopAnnotation::GPUThread;
        st.bindings.push_back({px_var, px_ann, false});
        st.bindings.push_back({py_var, LoopAnnotation::GPUThread, false});
        return true;
    }
    return false;
}

// Invariant 3 (Thread-Local Register Residency): when nested inside `GPUThread`, unroll
// bounded per-thread pure dimensions and small constant RVars so all updates hit constant registers.
void schedule_gpu_thread_local_update(StageScheduleSpec &st,
                                      const StageDimsInfo &dims,
                                      const GPUUpdateContext &u,
                                      std::set<std::string> &used_vars) {
    if (u.is_scatter) {
        return;
    }
    int prod = 1;
    const int cap = (std::max)(4, u.gtune.small_rvar_unroll_product_cap);
    std::vector<std::string> inner_pures;
    std::vector<std::string> outer_pures;
    for (const DimBound &pd : dims.pure_dims) {
        if (pd.extent_est >= 2 && pd.extent_est <= cap && prod * pd.extent_est <= cap) {
            const int f = static_cast<int>(pd.extent_est);
            const auto [uo, ui] = split_and_unroll(st, pd.var, f, "pg_uo", "pg_ui", used_vars);
            inner_pures.push_back(ui);
            outer_pures.push_back(uo);
            prod *= f;
        } else {
            outer_pures.push_back(pd.var);
        }
    }
    std::vector<std::string> rv_loops;
    const int mux_fold_div = (std::max)(1, u.sa ? u.sa->rvar_mux_branch_factor : 1);
    const int64_t st_alu = (std::max)(int64_t{1},
                                      ((u.sa ? u.sa->ops.total_alu_ops() : int64_t{4}) + mux_fold_div - 1) / mux_fold_div);
    int rv_prod = 1;
    bool split_rvar_for_vec_in = false;
    for (size_t rvi = 0; rvi < dims.rvars.size(); ++rvi) {
        const DimBound &rv = dims.rvars[rvi];
        if (rv.is_constant && rv.extent_est >= 2 &&
            rv.extent_est <= u.gtune.small_rvar_unroll_max_extent &&
            rv_prod * rv.extent_est <= u.gtune.small_rvar_unroll_product_cap &&
            static_cast<int64_t>(rv_prod) * rv.extent_est * st_alu <= u.gtune.max_unrolled_rvar_ast_ops) {
            const int rf = static_cast<int>(rv.extent_est);
            const auto [ro, ri] = split_and_unroll(st, rv.var, rf, "pg_ro", "pg_ri", used_vars, /*is_rvar=*/true);
            rv_loops.push_back(ri);
            rv_loops.push_back(ro);
            rv_prod *= rf;
        } else if (!split_rvar_for_vec_in && dims.rvars.size() == 1 &&
                   u.sa && u.sa->has_rvar_bound_producer && rv.extent_est >= 8) {
            // Split single large RDom inside a thread-local Register reduction by 4 (`ro, ri`)
            // with `ri` unrolled inside the thread tile so upstream `GPUShared` producers
            // (e.g. a depthwise convolution feeding a pointwise one) can stage 4-wide vectorized
            // `GPUShared -> Register` chunks at `ro`.
            const int rf = (rv.extent_est % 4 == 0 || rv.extent_est >= 16) ? 4 : 2;
            const auto [ro, ri] = split_and_unroll(st, rv.var, rf, "pg_ro", "pg_ri", used_vars, /*is_rvar=*/true);
            rv_loops.push_back(ri);
            rv_loops.push_back(ro);
            split_rvar_for_vec_in = true;
        } else {
            rv_loops.push_back(rv.var);
        }
    }
    if (!inner_pures.empty() || rv_prod > 1 || split_rvar_for_vec_in) {
        if (split_rvar_for_vec_in && rv_loops.size() == 2) {
            st.reorder_vars.push_back(rv_loops[0]);
            for (const std::string &ip : inner_pures) {
                st.reorder_vars.push_back(ip);
            }
            for (const std::string &op : outer_pures) {
                st.reorder_vars.push_back(op);
            }
            st.reorder_vars.push_back(rv_loops[1]);
        } else {
            for (const std::string &ip : inner_pures) {
                st.reorder_vars.push_back(ip);
            }
            for (const std::string &rv_n : rv_loops) {
                st.reorder_vars.push_back(rv_n);
            }
            for (const std::string &op : outer_pures) {
                st.reorder_vars.push_back(op);
            }
        }
    }
}

// Cooperative `GPUShared` update stage: thread loops over the shared tile with `RVar` staging.
void schedule_gpu_shared_update(StageScheduleSpec &st,
                                const StageDimsInfo &dims,
                                const GPUUpdateContext &u,
                                std::set<std::string> &used_vars) {
    int bx = clamp_int(u.gpu_cfg.bx, 2, u.max_threads);
    int by = clamp_int(u.gpu_cfg.by, 2, (std::max)(2, u.max_threads / bx));
    while (bx * by > u.max_threads && by > 2) {
        by /= 2;
    }

    std::vector<std::string> in_rv;
    std::vector<std::string> out_rv;
    partition_stage_rvars_for_staging(
        st, dims, u.expose_outer_rvar, u.rvar_chunk, false, u.gtune, used_vars, in_rv, out_rv);

    if (dims.pure_dims.size() == 1) {
        const int b1 = clamp_int(bx * by, u.warp, (std::min)(u.max_threads, u.gtune.portable_gpu_max_workgroup));
        std::string pxo = make_unique_var("pg_uxo", used_vars);
        std::string pxi = make_unique_var("pg_uxi", used_vars);
        st.splits.push_back({dims.pure_dims[0].var, pxo, pxi, b1, TailStrategy::GuardWithIf, false});
        for (const std::string &rv : in_rv) {
            st.reorder_vars.push_back(rv);
        }
        st.reorder_vars.push_back(pxo);
        st.reorder_vars.push_back(pxi);
        for (const std::string &rv : out_rv) {
            st.reorder_vars.push_back(rv);
        }
        st.bindings.push_back({pxi, LoopAnnotation::GPUThread, false});
        return;
    }

    const int s0 = (dims.pure_dims.size() >= 3 && dims.pure_dims[0].extent_est <= 4) ? 1 : 0;
    std::string co_var;
    std::string ci_var;
    const bool unroll_back_c = (s0 == 0 && dims.pure_dims.size() >= 3 &&
                                dims.pure_dims.back().extent_est >= 2 &&
                                dims.pure_dims.back().extent_est <= 4);
    if (unroll_back_c) {
        const int c_ext = static_cast<int>(dims.pure_dims.back().extent_est);
        std::tie(co_var, ci_var) = split_and_unroll(st, dims.pure_dims.back().var, c_ext, "pg_co", "pg_ci", used_vars);
    }

    std::string pxo = make_unique_var("pg_uxo", used_vars);
    std::string pxi = make_unique_var("pg_uxi", used_vars);
    std::string pyo = make_unique_var("pg_uyo", used_vars);
    std::string pyi = make_unique_var("pg_uyi", used_vars);
    st.splits.push_back({dims.pure_dims[s0].var, pxo, pxi, bx, TailStrategy::GuardWithIf, false});
    st.splits.push_back({dims.pure_dims[s0 + 1].var, pyo, pyi, by, TailStrategy::GuardWithIf, false});
    if (s0 == 1) {
        st.reorder_vars.push_back(dims.pure_dims[0].var);
    } else if (!ci_var.empty()) {
        st.reorder_vars.push_back(ci_var);
    }
    for (const std::string &rv : in_rv) {
        st.reorder_vars.push_back(rv);
    }
    st.reorder_vars.push_back(pxo);
    st.reorder_vars.push_back(pyo);
    if (!co_var.empty()) {
        st.reorder_vars.push_back(co_var);
    }
    const size_t pure_end = dims.pure_dims.size() - (unroll_back_c ? 1 : 0);
    for (size_t i = static_cast<size_t>(s0 + 2); i < pure_end; ++i) {
        st.reorder_vars.push_back(dims.pure_dims[i].var);
    }
    st.reorder_vars.push_back(pxi);
    st.reorder_vars.push_back(pyi);
    for (const std::string &rv : out_rv) {
        st.reorder_vars.push_back(rv);
    }
    st.bindings.push_back({pxi, LoopAnnotation::GPUThread, false});
    st.bindings.push_back({pyi, LoopAnnotation::GPUThread, false});
}

// Schedules a GPU update stage (`ComputeRoot` block/thread tiling with optional register
// coarsening, `ro` panel staging, and small-grid atomic scatter, or `GPUShared` cooperative tiling).
// Mutates `st` and `used_vars`, and `spec`'s tile fields when a TensorTiler contraction plan applies.

}  // namespace

void apply_gpu_update_stage(StageScheduleSpec &st,
                            FuncScheduleSpec &spec,
                            const FuncNode &node,
                            const StageDimsInfo &dims,
                            const std::vector<int64_t> *compute_box_extents,
                            const StageAnalysis *sa,
                            const AssocCheckInfo &assoc,
                            bool is_seq_recurrence,
                            bool is_scatter,
                            const Target &target,
                            const HardwareProfile &hw,
                            const GPUCandidateConfig &gpu_cfg,
                            const GrammarConfig &gtune,
                            std::set<std::string> &used_vars) {
    int max_threads = gpu_max_threads(hw, gtune);
    if (HardwareCapabilities::from_target(target).portable_gpu_workgroup_cap) {
        max_threads = (std::min)(max_threads, gtune.portable_gpu_max_workgroup);
    }
    const int warp = gpu_warp(hw);
    const Type out_t = widest_output_type(node);
    const bool gpu_atomic_ok = assoc.associative && assoc.commutative && !assoc.lhs_self_referential &&
                               node.num_tuple_elements == 1 &&
                               supports_gpu_atomic_type(target, out_t);
    const int64_t rdom_total = compute_rdom_total_extent(dims);
    const bool expose_outer_rvar =
        !is_seq_recurrence && !is_scatter &&
        ((sa && sa->has_rvar_bound_producer && rdom_total >= 8) ||
         gpu_cfg.stage_rvar_in_shared || gpu_cfg.rvar_chunk > 0);
    const int rvar_chunk = gpu_cfg.rvar_chunk > 0 ? gpu_cfg.rvar_chunk : gtune.rvar_stage_chunk_size;

    const GPUUpdateContext u{sa, assoc, is_scatter, target, hw, gpu_cfg, gtune,
                             max_threads, warp, gpu_atomic_ok, expose_outer_rvar, rvar_chunk};

    if (spec.placement == PlacementKind::ComputeRoot) {
        if (dims.pure_dims.empty()) {
            if (!dims.rvars.empty() && !is_seq_recurrence) {
                schedule_gpu_scalar_root_update(st, dims, u, used_vars);
            }
            return;
        }
        if (dims.pure_dims.size() == 1) {
            schedule_gpu_1d_root_update(st, dims, u, used_vars);
            return;
        }
        if (is_scatter && !dims.rvars.empty() && gpu_atomic_ok &&
            try_schedule_gpu_atomic_scatter_update(st, dims, u, used_vars)) {
            return;
        }
        if (is_seq_recurrence) {
            schedule_gpu_sequential_recurrence_update(st, dims, u, used_vars);
            return;
        }

        // Module 3 (`TensorTiler` 4-Tier Multi-Warp Reuse-Matrix Tiling on GPU Update Stage):
        if (!is_scatter && assoc.associative &&
            apply_gpu_multiwarp_tensor_tiling(
                spec, st, node, dims,
                /*is_root_stage=*/true, /*is_update_stage=*/true,
                nullptr, target, hw, gpu_cfg, gtune, used_vars)) {
            return;
        }
        schedule_gpu_root_update_tiles(st, dims, u, used_vars);
        return;
    }

    if (dims.pure_dims.empty() || is_seq_recurrence) {
        return;
    }

    // Module 3 (`TensorTiler` Block-Level `MemoryType::Register` Multi-Warp Contraction):
    if (spec.memory_type == MemoryType::Register && compute_box_extents != nullptr &&
        apply_gpu_multiwarp_tensor_tiling(
            spec, st, node, dims,
            /*is_root_stage=*/false, /*is_update_stage=*/true,
            compute_box_extents, target, hw, gpu_cfg, gtune, used_vars)) {
        return;
    }

    if (try_schedule_gpu_block_register_update(st, dims, u, spec, compute_box_extents, used_vars)) {
        return;
    }
    if (spec.memory_type != MemoryType::GPUShared) {
        schedule_gpu_thread_local_update(st, dims, u, used_vars);
        return;
    }
    schedule_gpu_shared_update(st, dims, u, used_vars);
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
