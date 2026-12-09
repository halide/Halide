#include "TensorTiler.h"

#include "HardwareModel.h"
#include "Placement.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Returns true when `node` contains a narrow-type (`f16`, `bf16`, `i8`, `u8`) widening multiply-add
// contraction eligible for hardware matrix/dot-product units (`MemoryType::Tile` WMMA/MMA/AMX).
bool is_narrow_matrix_contraction(const FuncNode &node, const StageDimsInfo &dims) {
    if (dims.pure_dims.size() < 2 || dims.rvars.empty() || node.min_ast_elem_bytes > 2) {
        return false;
    }
    const Type out_t = widest_output_type(node);
    if (out_t.bytes() < 2) {
        return false;
    }
    bool has_bilinear_mma = false;
    for (const StageAnalysis &sa : node.stages) {
        if (sa.algebra.contraction.has_value() && sa.algebra.contraction->is_bilinear_mma) {
            has_bilinear_mma = true;
            break;
        }
    }
    if (!has_bilinear_mma) {
        return false;
    }
    return dims.pure_dims[0].extent_est >= 16 &&
           dims.pure_dims[1].extent_est >= 16 &&
           dims.rvars[0].extent_est >= 16;
}

}  // namespace

TensorTilePlan solve_gpu_nd_contraction_plan(const FuncNode &node,
                                             const StageDimsInfo &dims,
                                             const Target &target,
                                             const HardwareProfile &hw,
                                             const GPUCandidateConfig &gpu_cfg,
                                             const GrammarTuningConfig &gtune) {
    TensorTilePlan plan;
    if (dims.pure_dims.size() < 2) {
        return plan;
    }

    const int warp = (std::max)(16, hw.gpu.warp_or_simdgroup_width > 0 ?
                                        hw.gpu.warp_or_simdgroup_width :
                                        32);
    const int max_wg = (std::min)(gtune.portable_gpu_max_workgroup * 4,
                                  hw.gpu.max_threads_per_threadgroup > 0 ?
                                      hw.gpu.max_threads_per_threadgroup :
                                      256);
    const int avail_regs = hw.gpu.max_registers_per_thread > 0 ?
                               (std::min)(96, hw.gpu.max_registers_per_thread) :
                               64;
    const int acc_cap = clamp_int(
        static_cast<int>(std::floor(gtune.register_accum_utilization_cap * avail_regs)), 4, 64);
    const int max_rdim = (std::max)(2, gtune.max_register_tile_dim);

    // Select reuse lane axis (`c` in `(c, x, y, n)` or `d` in `(d, x, y, b)`, including `extent >= 16`
    // sub-warp channel axes that pair with spatial threads to form full 128/256-thread CTAs).
    int lane_idx = 0;
    if (gpu_cfg.prefer_reuse_axis && gtune.enable_reuse_matrix_axis &&
        node.preferred_reuse_lane_dim >= 0 &&
        static_cast<size_t>(node.preferred_reuse_lane_dim) < dims.pure_dims.size() &&
        dims.pure_dims[node.preferred_reuse_lane_dim].extent_est >= 8) {
        lane_idx = node.preferred_reuse_lane_dim;
    }
    plan.lane_dim = lane_idx;

    for (int d = 0; d < static_cast<int>(dims.pure_dims.size()); ++d) {
        if (d != lane_idx) {
            plan.spatial_dims.push_back(d);
        }
    }
    if (plan.spatial_dims.empty()) {
        return plan;
    }

    const int64_t lane_ext = dims.pure_dims[lane_idx].extent_est;
    int lane_thr = warp;
    while (lane_thr > 8 && lane_ext < lane_thr) {
        lane_thr /= 2;
    }
    plan.lane_width = lane_thr;

    const int target_warps = std::clamp((gpu_cfg.bx * gpu_cfg.by + warp - 1) / warp,
                                        1, (std::max)(1, (std::min)(256, max_wg) / warp));
    const int target_cta_threads = std::clamp(target_warps * warp, warp, (std::min)(256, max_wg));

    const int sp0 = plan.spatial_dims[0];
    const int sp1 = plan.spatial_dims.size() >= 2 ? plan.spatial_dims[1] : -1;

    const int req_cx = gpu_cfg.coarsen_x > 1 ? gpu_cfg.coarsen_x : 4;
    const int req_cy = gpu_cfg.coarsen_y > 1 ? gpu_cfg.coarsen_y : 4;

    plan.reg_lane = 1;
    plan.reg_s0 = (dims.pure_dims[sp0].extent_est >= req_cx * 2) ?
                      clamp_int(req_cx, 1, (std::min)(max_rdim, acc_cap)) :
                      1;
    plan.reg_s1 = (sp1 >= 0 && dims.pure_dims[sp1].extent_est >= req_cy * 2) ?
                      clamp_int(req_cy, 1, (std::min)(max_rdim, (std::max)(1, acc_cap / plan.reg_s0))) :
                      1;

    // Distribute remaining CTA warp threads across `sp0` and `sp1`, honoring `target_cta_threads`
    // so 1-warp `GPULane` (`32 x 5 x 5`), 4-warp (`128`-thread), and 8-warp (`256`-thread) CTAs
    // produce distinct tournament archetypes.
    const int64_t ext0 = dims.pure_dims[sp0].extent_est;
    const int64_t ext1 = sp1 >= 0 ? dims.pure_dims[sp1].extent_est : 1;

    int best_wy = 1, best_wz = 1, best_cx = plan.reg_s0, best_cy = plan.reg_s1;
    int best_score = -1;
    for (int cand_wy : {1, 2, 4, 8}) {
        for (int cand_wz : {1, 2, 4, 8}) {
            if (sp1 < 0 && cand_wz > 1) continue;
            const int thr_prod = lane_thr * cand_wy * cand_wz;
            if (thr_prod < warp || thr_prod > target_cta_threads) continue;
            for (int cand_cx : {plan.reg_s0, 5, 4, 2, 1}) {
                if (cand_cx == 5 && (ext0 % 5) != 0) continue;
                if (cand_cx > max_rdim || cand_cx > acc_cap) continue;
                for (int cand_cy : {plan.reg_s1, 5, 4, 2, 1}) {
                    if (sp1 < 0 && cand_cy > 1) continue;
                    if (cand_cy == 5 && (ext1 % 5) != 0) continue;
                    if (cand_cy > max_rdim || cand_cx * cand_cy > acc_cap) continue;
                    const int cta0 = cand_wy * cand_cx;
                    const int cta1 = cand_wz * cand_cy;
                    if (ext0 < cta0 || (sp1 >= 0 && ext1 < cta1)) continue;
                    const bool div0 = (ext0 % cta0) == 0;
                    const bool div1 = (sp1 < 0) || ((ext1 % cta1) == 0);
                    int score = (cand_cx * cand_cy) * 16 + (cand_wy * cand_wz) * 8;
                    if (thr_prod == target_cta_threads) score += 192;
                    if (div0 && div1) score += 512;
                    else if (div0 || div1)
                        score += 64;
                    // Honor the candidate config's requested `(coarsen_x, coarsen_y)` among divisible
                    // tiles so the tournament evaluates distinct `(2x2)`, `(4x4)`, and 1-warp `(5x5)`
                    // register tiles instead of collapsing every configuration onto `5x5`.
                    if (gpu_cfg.coarsen_x > 1 && cand_cx == gpu_cfg.coarsen_x) score += 128;
                    if (gpu_cfg.coarsen_y > 1 && cand_cy == gpu_cfg.coarsen_y) score += 128;
                    if (cand_cx == 5 && cand_cy == 5 && cand_wy * cand_wz > 1) score -= 256;
                    if (score > best_score) {
                        best_score = score;
                        best_wy = cand_wy;
                        best_wz = cand_wz;
                        best_cx = cand_cx;
                        best_cy = cand_cy;
                    }
                }
            }
        }
    }

    plan.warp_x = 1;
    plan.warp_y = best_wy;
    plan.warp_z = best_wz;
    plan.reg_s0 = best_cx;
    plan.reg_s1 = best_cy;
    plan.rvar_chunk = gpu_cfg.rvar_chunk > 0 ? gpu_cfg.rvar_chunk : gtune.rvar_stage_chunk_size;
    plan.rvar_inner_unroll = 4;
    const HardwareModel hm = HardwareModel::from_profile(target, hw);
    plan.use_tensor_core_tile =
        hm.caps.supports_gpu_tensor_cores && is_narrow_matrix_contraction(node, dims);
    plan.valid = (plan.lane_width * plan.warp_y * plan.warp_z >= warp);
    return plan;
}

bool apply_gpu_multiwarp_tensor_tiling(FuncScheduleSpec &spec,
                                       StageScheduleSpec &st,
                                       const FuncNode &node,
                                       const StageDimsInfo &dims,
                                       bool is_root_stage,
                                       bool is_update_stage,
                                       const std::vector<int64_t> *compute_box_extents,
                                       const Target &target,
                                       const HardwareProfile &hw,
                                       const GPUCandidateConfig &gpu_cfg,
                                       const GrammarTuningConfig &gtune,
                                       std::set<std::string> &used_vars) {
    if (!gpu_cfg.prefer_reuse_axis || !gtune.enable_reuse_matrix_axis ||
        node.preferred_reuse_lane_dim < 0 || dims.pure_dims.size() < 3 ||
        static_cast<size_t>(node.preferred_reuse_lane_dim) >= dims.pure_dims.size()) {
        return false;
    }

    TensorTilePlan plan = solve_gpu_nd_contraction_plan(node, dims, target, hw, gpu_cfg, gtune);
    if (!plan.valid || plan.spatial_dims.size() < 2) {
        return false;
    }

    const int warp = (std::max)(16, hw.gpu.warp_or_simdgroup_width > 0 ?
                                        hw.gpu.warp_or_simdgroup_width :
                                        32);
    const int lane_idx = plan.lane_dim;
    const int sp0 = plan.spatial_dims[0];
    const int sp1 = plan.spatial_dims[1];

    // Match consumer CTA box extents exactly when scheduling a block-scoped `MemoryType::Register` stage.
    int lane_thr = plan.lane_width;
    int wy = plan.warp_y;
    int wz = plan.warp_z;
    int cx = plan.reg_s0;
    int cy = plan.reg_s1;

    if (!is_root_stage && compute_box_extents != nullptr &&
        compute_box_extents->size() == dims.pure_dims.size()) {
        const int64_t b_lane = (std::max)(int64_t{1}, (*compute_box_extents)[lane_idx]);
        const int64_t b_s0 = (std::max)(int64_t{1}, (*compute_box_extents)[sp0]);
        const int64_t b_s1 = (std::max)(int64_t{1}, (*compute_box_extents)[sp1]);
        lane_thr = static_cast<int>((std::min)(int64_t{warp}, b_lane));
        if (wy > 1 && b_s0 >= wy) {
            cx = static_cast<int>((std::max)(int64_t{1}, b_s0 / wy));
        } else {
            wy = 1;
            cx = static_cast<int>(b_s0);
        }
        if (wz > 1 && b_s1 >= wz) {
            cy = static_cast<int>((std::max)(int64_t{1}, b_s1 / wz));
        } else {
            wz = 1;
            cy = static_cast<int>(b_s1);
        }
    }

    const char *pfx = is_update_stage ? "pg_u" : (is_root_stage ? "pg_" : "pg_p");
    const TailStrategy inner_stage_tail =
        (is_root_stage || is_update_stage) ? TailStrategy::GuardWithIf : TailStrategy::RoundUp;

    // 1. Split `lane_idx` into `(co_var, tx_var)` of width `lane_thr`.
    std::string co_var = make_unique_var(std::string(pfx) + "co", used_vars);
    std::string tx_var = make_unique_var(std::string(pfx) + "tx", used_vars);
    st.splits.push_back({dims.pure_dims[lane_idx].var, co_var, tx_var, lane_thr, inner_stage_tail, false});

    // 2. Split `sp0` into `(bx_var [GPUBlock if root], ty_var [GPUThread if wy>1], txi_var [Unroll])`.
    std::string bx_var = dims.pure_dims[sp0].var;
    std::string ty_var;
    std::string txi_var;
    if (is_root_stage) {
        const int cta_s0 = wy * cx;
        if (cta_s0 > 1) {
            bx_var = make_unique_var("pg_bx", used_vars);
            std::string s0_in = make_unique_var("pg_s0f", used_vars);
            st.splits.push_back({dims.pure_dims[sp0].var, bx_var, s0_in, cta_s0, TailStrategy::GuardWithIf, false});
            if (wy > 1 && cx > 1) {
                ty_var = make_unique_var("pg_ty", used_vars);
                txi_var = make_unique_var("pg_txi", used_vars);
                st.splits.push_back({s0_in, ty_var, txi_var, cx, TailStrategy::GuardWithIf, false});
                st.bindings.push_back({txi_var, LoopAnnotation::Unroll, false});
            } else if (wy > 1) {
                ty_var = s0_in;
            } else {
                txi_var = s0_in;
                st.bindings.push_back({txi_var, LoopAnnotation::Unroll, false});
            }
        }
    } else {
        if (cx > 1) {
            std::string outer_s0 = make_unique_var(std::string(pfx) + "x", used_vars);
            txi_var = make_unique_var(std::string(pfx) + "xi", used_vars);
            st.splits.push_back({dims.pure_dims[sp0].var, outer_s0, txi_var, cx, inner_stage_tail, false});
            st.bindings.push_back({txi_var, LoopAnnotation::Unroll, false});
            if (wy > 1) {
                bx_var = make_unique_var(std::string(pfx) + "xo", used_vars);
                ty_var = make_unique_var(std::string(pfx) + "ty", used_vars);
                st.splits.push_back({outer_s0, bx_var, ty_var, wy, inner_stage_tail, false});
            } else {
                bx_var = outer_s0;
            }
        } else if (wy > 1) {
            bx_var = make_unique_var(std::string(pfx) + "xo", used_vars);
            ty_var = make_unique_var(std::string(pfx) + "ty", used_vars);
            st.splits.push_back({dims.pure_dims[sp0].var, bx_var, ty_var, wy, inner_stage_tail, false});
        }
    }

    // 3. Split `sp1` into `(by_var [GPUBlock if root], tz_var [GPUThread if wz>1], tyi_var [Unroll])`.
    std::string by_var = dims.pure_dims[sp1].var;
    std::string tz_var;
    std::string tyi_var;
    if (is_root_stage) {
        const int cta_s1 = wz * cy;
        if (cta_s1 > 1) {
            by_var = make_unique_var("pg_by", used_vars);
            std::string s1_in = make_unique_var("pg_s1f", used_vars);
            st.splits.push_back({dims.pure_dims[sp1].var, by_var, s1_in, cta_s1, TailStrategy::GuardWithIf, false});
            if (wz > 1 && cy > 1) {
                tz_var = make_unique_var("pg_tz", used_vars);
                tyi_var = make_unique_var("pg_tyi", used_vars);
                st.splits.push_back({s1_in, tz_var, tyi_var, cy, TailStrategy::GuardWithIf, false});
                st.bindings.push_back({tyi_var, LoopAnnotation::Unroll, false});
            } else if (wz > 1) {
                tz_var = s1_in;
            } else {
                tyi_var = s1_in;
                st.bindings.push_back({tyi_var, LoopAnnotation::Unroll, false});
            }
        }
    } else {
        if (cy > 1) {
            std::string outer_s1 = make_unique_var(std::string(pfx) + "y", used_vars);
            tyi_var = make_unique_var(std::string(pfx) + "yi", used_vars);
            st.splits.push_back({dims.pure_dims[sp1].var, outer_s1, tyi_var, cy, inner_stage_tail, false});
            st.bindings.push_back({tyi_var, LoopAnnotation::Unroll, false});
            if (wz > 1) {
                by_var = make_unique_var(std::string(pfx) + "yo", used_vars);
                tz_var = make_unique_var(std::string(pfx) + "tz", used_vars);
                st.splits.push_back({outer_s1, by_var, tz_var, wz, inner_stage_tail, false});
            } else {
                by_var = outer_s1;
            }
        } else if (wz > 1) {
            by_var = make_unique_var(std::string(pfx) + "yo", used_vars);
            tz_var = make_unique_var(std::string(pfx) + "tz", used_vars);
            st.splits.push_back({dims.pure_dims[sp1].var, by_var, tz_var, wz, inner_stage_tail, false});
        }
    }

    // 4. Partition RVars (when `is_update_stage`) into `unrolled_rv`, `serial_in_rv`, and `out_rv`
    //    so unrolled filter/k-step loops ALWAYS sit innermost inside any serial `pg_rio` loop
    //    (preventing exponential loop-body cloning and register spills).
    std::vector<std::string> unrolled_rv;
    std::vector<std::string> serial_in_rv;
    std::vector<std::string> out_rv;
    if (is_update_stage && !dims.rvars.empty()) {
        int split_cand = -1;
        const int eff_chunk = (std::max)(4, plan.rvar_chunk);
        for (int i = 0; i < static_cast<int>(dims.rvars.size()); ++i) {
            if (dims.rvars[i].extent_est >= 2 * static_cast<int64_t>(eff_chunk) &&
                (split_cand < 0 || dims.rvars[i].extent_est > dims.rvars[split_cand].extent_est)) {
                split_cand = i;
            }
        }
        const int sub_unroll = (dims.rvars.size() >= 2) ? 2 : 4;
        for (int i = 0; i < static_cast<int>(dims.rvars.size()); ++i) {
            const DimBound &rv = dims.rvars[i];
            if (i == split_cand) {
                std::string ro = make_unique_var("pg_ro", used_vars);
                std::string ri = make_unique_var("pg_ri", used_vars);
                st.splits.push_back({rv.var, ro, ri, eff_chunk, TailStrategy::GuardWithIf, true});
                if (dims.rvars.size() == 1 && eff_chunk <= 32) {
                    st.bindings.push_back({ri, LoopAnnotation::Unroll, true});
                    unrolled_rv.push_back(ri);
                } else if (eff_chunk >= sub_unroll * 2 && (eff_chunk % sub_unroll) == 0) {
                    std::string rio = make_unique_var("pg_rio", used_vars);
                    std::string rii = make_unique_var("pg_rii", used_vars);
                    st.splits.push_back({ri, rio, rii, sub_unroll, TailStrategy::GuardWithIf, true});
                    st.bindings.push_back({rii, LoopAnnotation::Unroll, true});
                    unrolled_rv.push_back(rii);
                    serial_in_rv.push_back(rio);
                } else {
                    serial_in_rv.push_back(ri);
                }
                out_rv.push_back(ro);
            } else if (rv.is_constant && rv.extent_est >= 2 &&
                       rv.extent_est <= gtune.small_rvar_unroll_max_extent) {
                const int rf = static_cast<int>(rv.extent_est);
                std::string ro = make_unique_var("pg_ro", used_vars);
                std::string ri = make_unique_var("pg_ri", used_vars);
                st.splits.push_back({rv.var, ro, ri, rf, TailStrategy::GuardWithIf, true});
                st.bindings.push_back({ri, LoopAnnotation::Unroll, true});
                unrolled_rv.push_back(ri);
                serial_in_rv.push_back(ro);
            } else {
                serial_in_rv.push_back(rv.var);
            }
        }
    }

    // 5. Assemble inner-to-outer loop order:
    //    `[txi, tyi, unrolled_rv..., serial_in_rv..., tx, ty, tz, ...]`
    if (!txi_var.empty()) st.reorder_vars.push_back(txi_var);
    if (!tyi_var.empty()) st.reorder_vars.push_back(tyi_var);
    for (const std::string &rv : unrolled_rv) {
        st.reorder_vars.push_back(rv);
    }
    for (const std::string &rv : serial_in_rv) {
        st.reorder_vars.push_back(rv);
    }

    const bool use_lanes =
        (gpu_cfg.use_gpu_lanes && lane_thr == warp &&
         ty_var.empty() && tz_var.empty() &&
         target_supports_gpu_lanes(target, hw));
    const LoopAnnotation tx_ann = use_lanes ? LoopAnnotation::GPULane : LoopAnnotation::GPUThread;

    st.reorder_vars.push_back(tx_var);
    st.bindings.push_back({tx_var, tx_ann, false});
    if (!ty_var.empty()) {
        st.reorder_vars.push_back(ty_var);
        st.bindings.push_back({ty_var, LoopAnnotation::GPUThread, false});
    }
    if (!tz_var.empty()) {
        st.reorder_vars.push_back(tz_var);
        st.bindings.push_back({tz_var, LoopAnnotation::GPUThread, false});
    }

    if (is_root_stage) {
        for (const std::string &rv : out_rv) {
            st.reorder_vars.push_back(rv);
        }
        st.reorder_vars.push_back(bx_var);
        st.reorder_vars.push_back(by_var);
        std::vector<std::string> extra_outer = {co_var};
        st.reorder_vars.push_back(co_var);
        for (int d = 0; d < static_cast<int>(dims.pure_dims.size()); ++d) {
            if (d == lane_idx || d == sp0 || d == sp1) continue;
            extra_outer.push_back(dims.pure_dims[d].var);
            st.reorder_vars.push_back(dims.pure_dims[d].var);
        }
        st.bindings.push_back({bx_var, LoopAnnotation::GPUBlock, false});
        st.bindings.push_back({by_var, LoopAnnotation::GPUBlock, false});
        if (extra_outer.size() == 1) {
            st.bindings.push_back({extra_outer[0], LoopAnnotation::GPUBlock, false});
        } else {
            std::string cur = extra_outer[0];
            for (size_t i = 1; i < extra_outer.size(); ++i) {
                std::string fz = make_unique_var("pg_bz", used_vars);
                st.fuses.push_back({cur, extra_outer[i], fz});
                cur = fz;
            }
            st.bindings.push_back({cur, LoopAnnotation::GPUBlock, false});
        }
        spec.never_partition_all = true;
    } else {
        st.reorder_vars.push_back(bx_var);
        st.reorder_vars.push_back(by_var);
        st.reorder_vars.push_back(co_var);
        for (int d = 0; d < static_cast<int>(dims.pure_dims.size()); ++d) {
            if (d == lane_idx || d == sp0 || d == sp1) continue;
            st.reorder_vars.push_back(dims.pure_dims[d].var);
        }
        for (const std::string &rv : out_rv) {
            st.reorder_vars.push_back(rv);
        }
    }

    spec.tile_extents.assign(dims.pure_dims.size(), 1);
    spec.tile_extents[lane_idx] = lane_thr;
    spec.tile_extents[sp0] = wy * cx;
    spec.tile_extents[sp1] = wz * cy;
    spec.tile_x = spec.tile_extents[0];
    spec.tile_y = spec.tile_extents.size() >= 2 ? spec.tile_extents[1] : 1;
    spec.unroll_factor = cx * cy;
    return true;
}

bool apply_cpu_nd_channel_first_tiling(FuncScheduleSpec &spec,
                                       StageScheduleSpec &st,
                                       const FuncNode &node,
                                       const StageDimsInfo &dims,
                                       bool is_update_stage,
                                       const Target &target,
                                       const HardwareProfile &hw,
                                       const CPUCandidateConfig &cpu_cfg,
                                       const GrammarTuningConfig &gtune,
                                       std::set<std::string> &used_vars,
                                       const std::vector<int64_t> *compute_box_extents) {
    // Fires only on associative contraction stages (`stages >= 2` with `RVar`s) and their direct
    // output/epilogue consumers (never on pure input padding wrappers like `input_bounded`).
    const bool is_contraction_or_epilogue = [&]() {
        if (node.stages.size() >= 2 && !node.stages.back().rvars.empty() &&
            !node.stages.back().has_scatter_store) {
            return true;
        }
        return node.is_output && !node.producers.empty();
    }();
    if (!is_contraction_or_epilogue ||
        dims.pure_dims.size() < 3 || (cpu_cfg.unroll_x <= 1 && cpu_cfg.unroll_y <= 1)) {
        return false;
    }
    const int natural_v = natural_vector_lanes(node, target, hw);
    if (natural_v < 2) {
        return false;
    }
    const bool is_root = (spec.placement == PlacementKind::ComputeRoot);

    // Resolve effective per-tile extents on nested (`!is_root`) producers from `compute_box_extents`
    // (Stage 0) or `spec.tile_extents` (Stage `s >= 1`), avoiding guarded splits over tiny bounded boxes.
    std::vector<int64_t> nested_box;
    if (!is_root) {
        if (compute_box_extents != nullptr && compute_box_extents->size() >= 3) {
            nested_box = *compute_box_extents;
        } else if (is_update_stage && spec.tile_extents.size() >= 3) {
            nested_box.assign(spec.tile_extents.begin(), spec.tile_extents.end());
        }
    }

    const int64_t d0_ext = (!nested_box.empty()) ? nested_box[0] : dims.pure_dims[0].extent_est;
    const int64_t d1_ext = (nested_box.size() >= 2) ? nested_box[1] : dims.pure_dims[1].extent_est;
    const int64_t d2_ext = (nested_box.size() >= 3) ? nested_box[2] : dims.pure_dims[2].extent_est;
    const int64_t root_d0 = !node.root_bounds.empty() ? node.root_bounds[0].extent_est : d0_ext;
    const int64_t root_d1 = node.root_bounds.size() >= 2 ? node.root_bounds[1].extent_est : d1_ext;
    const int64_t root_d2 = node.root_bounds.size() >= 3 ? node.root_bounds[2].extent_est : d2_ext;
    const bool channel_first_3d =
        (node.preferred_reuse_lane_dim == 0 ||
         (node.preferred_reuse_lane_dim < 0 &&
          root_d0 >= natural_v && root_d0 <= 128 && root_d1 >= 16 && root_d2 >= 16));
    if (!channel_first_3d || d0_ext < natural_v) {
        return false;
    }

    const int num_vec_regs = (std::max)(8, hw.simd.num_vector_registers);
    const int acc_reg_cap = clamp_int(
        static_cast<int>(std::floor(0.75 * static_cast<double>(num_vec_regs))), 4, 24);

    // Choose `ud` vector registers along `d` (`1..4`, e.g., `2 * 8 = 16` or `3 * 8 = 24` channels on AVX2)
    // and `(ux, uy)` spatial register accumulators along `(x, y)` so `ud * ux * uy <= acc_reg_cap`.
    int ud = 1;
    if (!is_root && !nested_box.empty() && d0_ext >= natural_v * 2 && (d0_ext % natural_v) == 0 &&
        d0_ext / natural_v <= 4) {
        ud = static_cast<int>(d0_ext / natural_v);
    } else if (cpu_cfg.unroll_c >= 2 && d0_ext >= static_cast<int64_t>(natural_v) * cpu_cfg.unroll_c) {
        ud = clamp_int(cpu_cfg.unroll_c, 1, 4);
    } else if (d0_ext >= static_cast<int64_t>(natural_v) * 2 &&
               (cpu_cfg.vec_width_mult >= 2 || (d0_ext == static_cast<int64_t>(natural_v) * 2 && acc_reg_cap >= 12))) {
        ud = 2;
    }
    ud = (std::min)(ud, (std::max)(1, acc_reg_cap / 2));
    const int rem_regs = (std::max)(1, acc_reg_cap / ud);
    const int eff_max_x_dim = (acc_reg_cap >= 20 && cpu_cfg.unroll_y <= 1) ?
                                  (std::max)(gtune.max_register_tile_dim, 6) :
                                  gtune.max_register_tile_dim;
    const int min_mult = is_root ? 2 : 1;
    int ux = 1;
    int uy = 1;
    if (!is_root && nested_box.size() >= 3) {
        const int nested_max_x = (d2_ext <= 1 && acc_reg_cap >= 20) ?
                                     (std::max)(gtune.max_register_tile_dim, 6) :
                                     gtune.max_register_tile_dim;
        ux = (d1_ext >= 2 && d1_ext <= nested_max_x && d1_ext <= rem_regs) ? static_cast<int>(d1_ext) : 1;
        uy = (d2_ext >= 2 && d2_ext <= gtune.max_register_tile_dim && ux * d2_ext <= rem_regs) ?
                 static_cast<int>(d2_ext) :
                 1;
    } else {
        ux = (d1_ext >= static_cast<int64_t>(cpu_cfg.unroll_x) * min_mult) ?
                 clamp_int(cpu_cfg.unroll_x, 1, (std::min)(eff_max_x_dim, rem_regs)) :
                 1;
        uy = (d2_ext >= static_cast<int64_t>(cpu_cfg.unroll_y) * min_mult) ?
                 clamp_int(cpu_cfg.unroll_y, 1, (std::min)(gtune.max_register_tile_dim, (std::max)(1, rem_regs / ux))) :
                 1;
    }
    if (ux <= 1 && uy <= 1 && ud <= 1) {
        return false;
    }

    const char *pfx = is_update_stage ? "pg_u" : "pg_";

    // 1. Split `d` (`pure_dims[0]`) into `(do_var, dui_var [Unroll], di_var [Vectorize])`.
    //    Note: Halide requires `GuardWithIf`/`Auto` on update stages (`is_update_stage == true`);
    //    `bound_extent` on Stage 0 combined with `ShiftInwards` on `is_root` lets Halide's simplifier
    //    fold away all `GuardWithIf` checks at compile time!
    if (!is_root && !is_update_stage && nested_box.size() >= 3) {
        auto ensure_bound = [&](const std::string &v, int ext) {
            if (ext < 1) return;
            for (BoundExtentSpec &be : spec.bound_extents) {
                if (be.dim_var == v) {
                    be.extent = ext;
                    return;
                }
            }
            spec.bound_extents.push_back(BoundExtentSpec{v, ext});
        };
        ensure_bound(dims.pure_dims[0].var, natural_v * ud);
        ensure_bound(dims.pure_dims[1].var, ux);
        ensure_bound(dims.pure_dims[2].var, uy);
    }

    std::string do_var = make_unique_var(std::string(pfx) + "do", used_vars);
    std::string di_var = make_unique_var(std::string(pfx) + "di", used_vars);
    std::string dui_var;
    const TailStrategy d_tail = is_update_stage ?
                                    TailStrategy::GuardWithIf :
                                    (!is_root ? TailStrategy::RoundUp :
                                                select_tail_strategy(0, false, d0_ext, natural_v * ud, target, false, !node.is_output));
    if (ud > 1) {
        std::string dvec = make_unique_var(std::string(pfx) + "dvec", used_vars);
        dui_var = make_unique_var(std::string(pfx) + "dui", used_vars);
        const TailStrategy dvec_tail =
            is_update_stage ? TailStrategy::GuardWithIf :
                              (node.is_output ? TailStrategy::ShiftInwards : TailStrategy::RoundUp);
        st.splits.push_back({dims.pure_dims[0].var, do_var, dvec, natural_v * ud, d_tail, false});
        st.splits.push_back({dvec, dui_var, di_var, natural_v, dvec_tail, false});
        st.bindings.push_back({di_var, LoopAnnotation::Vectorize, false});
        st.bindings.push_back({dui_var, LoopAnnotation::Unroll, false});
    } else {
        st.splits.push_back({dims.pure_dims[0].var, do_var, di_var, natural_v, d_tail, false});
        st.bindings.push_back({di_var, LoopAnnotation::Vectorize, false});
    }

    // 2. Spatial `(x, y)` register blocking:
    //    On `is_root`, `select_tail_strategy` emits `ShiftInwards` so every tile has constant `(ux, uy)`
    //    extent; on `!is_root`, `RoundUp` (Stage 0) + `bound_extent` + `GuardWithIf` (Stage 1) fold
    //    to constant-trip `0..0` outer loops with zero runtime branches while satisfying `Legality`.
    std::string xo_var = dims.pure_dims[1].var;
    std::string xi_var;
    if (ux > 1 && (is_root || d1_ext >= ux)) {
        xo_var = make_unique_var(std::string(pfx) + "xo", used_vars);
        xi_var = make_unique_var(std::string(pfx) + "xi", used_vars);
        const TailStrategy x_tail = is_update_stage ?
                                        TailStrategy::GuardWithIf :
                                        (!is_root ? TailStrategy::RoundUp :
                                                    select_tail_strategy(1, false, d1_ext, ux, target, false, !node.is_output));
        st.splits.push_back({dims.pure_dims[1].var, xo_var, xi_var, ux, x_tail, false});
        st.bindings.push_back({xi_var, LoopAnnotation::Unroll, false});
    }

    std::string yo_var = dims.pure_dims[2].var;
    std::string yi_var;
    if (uy > 1 && (is_root || d2_ext >= uy)) {
        yo_var = make_unique_var(std::string(pfx) + "yo", used_vars);
        yi_var = make_unique_var(std::string(pfx) + "yi", used_vars);
        const TailStrategy y_tail = is_update_stage ?
                                        TailStrategy::GuardWithIf :
                                        (!is_root ? TailStrategy::RoundUp :
                                                    select_tail_strategy(2, false, d2_ext, uy, target, false, !node.is_output));
        st.splits.push_back({dims.pure_dims[2].var, yo_var, yi_var, uy, y_tail, false});
        st.bindings.push_back({yi_var, LoopAnnotation::Unroll, false});
    }

    // Determine whether `node` (or the contraction feeding this output epilogue) has a real
    // non-wrapper `RVar`-bound `Func` producer (e.g. `depthwise_convolved -> pointwise_convolved`,
    // which is invariant to output channel `c` and requires `do_var` inside `xo_var`). When all
    // `RVar` operands are raw `Input<Buffer>` wrappers (`conv_layer`), placing `do_var` (`co`)
    // OUTSIDE `xo_var` keeps each task's 16-channel filter slice resident across all `xo_var` tiles
    // and exposes `xo_var` as the innermost `InnerSubtileComputeAt` register-accumulator scope!
    const bool has_nonwrapper_rvar_prod = node.has_nonwrapper_rvar_producer;

    // 3. Partition `RVars` (when `is_update_stage`) so outer `pg_ro` sits OUTSIDE the micro-tile
    //    when `rvar_chunk > 0` (`depthwise_convolved` computed at `pg_ro` in L1 `Stack`!).
    std::vector<std::string> in_rv;
    std::vector<std::string> out_rv;
    std::string unrolled_rxi;
    if (is_update_stage && !dims.rvars.empty()) {
        const StageAnalysis *sa = find_stage_analysis(node, st.stage_index);
        const bool expose_ro = (cpu_cfg.rvar_chunk > 0) || (sa && sa->has_rvar_bound_producer);
        const int chunk = cpu_cfg.rvar_chunk > 0 ? cpu_cfg.rvar_chunk : (natural_v * ud);
        int split_cand = -1;
        if (expose_ro) {
            for (int i = 0; i < static_cast<int>(dims.rvars.size()); ++i) {
                if (dims.rvars[i].extent_est >= static_cast<int64_t>(chunk) &&
                    (split_cand < 0 || dims.rvars[i].extent_est > dims.rvars[split_cand].extent_est)) {
                    split_cand = i;
                }
            }
        }
        for (int i = 0; i < static_cast<int>(dims.rvars.size()); ++i) {
            const DimBound &rv = dims.rvars[i];
            if (i == split_cand && rv.extent_est >= static_cast<int64_t>(chunk) * 2) {
                std::string ro = make_unique_var("pg_ro", used_vars);
                std::string ri = make_unique_var("pg_ri", used_vars);
                st.splits.push_back({rv.var, ro, ri, chunk, TailStrategy::GuardWithIf, true});
                if (!has_nonwrapper_rvar_prod && num_vec_regs >= 32 &&
                    ud * ux * uy >= 12 && ud * ux * uy <= 20 && chunk >= 4 && (chunk % 2) == 0) {
                    std::string rio = make_unique_var("pg_rio", used_vars);
                    unrolled_rxi = make_unique_var("pg_rii", used_vars);
                    st.splits.push_back({ri, rio, unrolled_rxi, 2, TailStrategy::GuardWithIf, true});
                    st.bindings.push_back({unrolled_rxi, LoopAnnotation::Unroll, true});
                    in_rv.push_back(rio);
                } else {
                    in_rv.push_back(ri);
                }
                out_rv.push_back(ro);
            } else {
                in_rv.push_back(rv.var);
            }
        }
    }

    st.reorder_vars.push_back(di_var);
    if (!dui_var.empty()) st.reorder_vars.push_back(dui_var);
    if (!xi_var.empty()) st.reorder_vars.push_back(xi_var);
    if (!yi_var.empty()) st.reorder_vars.push_back(yi_var);
    if (!unrolled_rxi.empty()) st.reorder_vars.push_back(unrolled_rxi);
    for (const std::string &rv : in_rv) {
        st.reorder_vars.push_back(rv);
    }
    if (is_root) {
        for (const std::string &rv : out_rv) {
            st.reorder_vars.push_back(rv);
        }
    }
    if (has_nonwrapper_rvar_prod || !is_root) {
        st.reorder_vars.push_back(do_var);
        if (!xo_var.empty()) st.reorder_vars.push_back(xo_var);
        if (!yo_var.empty()) st.reorder_vars.push_back(yo_var);
        for (size_t d = 3; d < dims.pure_dims.size(); ++d) {
            st.reorder_vars.push_back(dims.pure_dims[d].var);
        }
    } else {
        // Channel-outer (`co` outside `xo`, `y`, `n`): keeps each parallel task's `ud * natural_v`
        // filter block cache-resident across the full `xo` row sweep while exposing `xo_var`
        // directly outside the `(ud, ux, uy)` register tile for `InnerSubtileComputeAt`!
        if (!xo_var.empty()) st.reorder_vars.push_back(xo_var);
        if (!yo_var.empty()) st.reorder_vars.push_back(yo_var);
        for (size_t d = 3; d < dims.pure_dims.size(); ++d) {
            st.reorder_vars.push_back(dims.pure_dims[d].var);
        }
        st.reorder_vars.push_back(do_var);
    }
    if (!is_root) {
        for (const std::string &rv : out_rv) {
            st.reorder_vars.push_back(rv);
        }
    }

    if (is_root) {
        const int eff_threads = (std::max)(1, hw.core_topology.effective_threads());
        if (eff_threads > 1 && total_node_work_ops(node) >= gtune.min_parallel_work_ops) {
            if (!has_nonwrapper_rvar_prod && dims.pure_dims.size() >= 4 && st.reorder_vars.size() >= 3) {
                const std::string v0 = st.reorder_vars[st.reorder_vars.size() - 3];
                const std::string v1 = st.reorder_vars[st.reorder_vars.size() - 2];
                const std::string v2 = st.reorder_vars.back();
                std::string par01 = make_unique_var("pg_par0", used_vars);
                std::string par_v = make_unique_var("pg_par", used_vars);
                st.fuses.push_back({v0, v1, par01});
                st.fuses.push_back({par01, v2, par_v});
                st.bindings.push_back({par_v, LoopAnnotation::Parallel, false});
            } else if (dims.pure_dims.size() >= 4) {
                const std::string &v_in = st.reorder_vars[st.reorder_vars.size() - 2];
                const std::string &v_out = st.reorder_vars.back();
                std::string par_v = make_unique_var("pg_par", used_vars);
                st.fuses.push_back({v_in, v_out, par_v});
                st.bindings.push_back({par_v, LoopAnnotation::Parallel, false});
            } else {
                st.bindings.push_back({st.reorder_vars.back(), LoopAnnotation::Parallel, false});
            }
        }
    }

    spec.tile_extents = {natural_v * ud, ux, uy};
    spec.tile_x = natural_v * ud;
    spec.tile_y = ux;
    spec.unroll_factor = ud * ux * uy;
    return true;
}

void stage_contraction_operands_in_shared(ScheduleTree &tree,
                                          const FuncGraphInfo &dag,
                                          const FuncNode &cnode,
                                          const FuncNode &root_host_node,
                                          const std::string &shared_anchor_func,
                                          const std::string &shared_anchor_var,
                                          const std::vector<int64_t> &cta_box,
                                          const std::map<std::string, int64_t> *fixed_rvar_step,
                                          const Target &target,
                                          const HardwareProfile &hw,
                                          const GPUCandidateConfig &gpu_cfg,
                                          const GrammarTuningConfig &gtune,
                                          uint64_t shared_budget,
                                          uint64_t &active_shared_bytes_inout) {
    const HardwareModel hw_model = HardwareModel::from_profile(target, hw);
    if (!hw_model.caps.is_gpu || !gpu_cfg.stage_rvar_in_shared || shared_anchor_var.empty()) {
        return;
    }

    std::string first_staged_peer;
    int staged_bx = 0;
    int staged_by = 0;
    int staged_vec = 0;

    for (const std::string &pname : cnode.producers) {
        const FuncNode *pnode = dag.find_node(pname);
        if (!pnode || is_extern_func(*pnode) || pnode->num_tuple_elements != 1) {
            continue;
        }
        FuncScheduleSpec &pspec = tree.funcs[pnode->topo_index];
        if (!pspec.virtual_nodes.empty()) {
            continue;
        }
        const bool is_raw_wrap = (pnode->is_wrapper && pnode->producers.empty());
        if (!is_raw_wrap && pspec.placement != PlacementKind::ComputeRoot) {
            continue;
        }

        // Only stage operands that actually depend on an RVar (contraction panels `A`, `B`, `filter`, `input`).
        bool uses_rvar = false;
        for (const EdgeFootprint &ef : cnode.incoming_edges) {
            if (ef.producer_name == pnode->name && ef.consumer_stage >= 1 && !ef.has_data_dependent_gather) {
                uses_rvar = true;
                break;
            }
        }
        if (!uses_rvar) {
            continue;
        }

        const std::vector<int64_t> p_box =
            compute_exact_producer_box_extents(dag, *pnode, cnode, cta_box, fixed_rvar_step);
        const uint64_t p_bytes = compute_box_bytes(*pnode, p_box);
        if (p_bytes == 0 || active_shared_bytes_inout + p_bytes > shared_budget) {
            continue;
        }

        // Compute reuse across the CTA tile.
        uint64_t cta_pts = 1;
        for (int64_t e : cta_box) {
            cta_pts *= static_cast<uint64_t>((std::max)(int64_t{1}, e));
        }
        uint64_t r_step_pts = 1;
        if (fixed_rvar_step != nullptr) {
            for (const auto &kv : *fixed_rvar_step) {
                r_step_pts *= static_cast<uint64_t>((std::max)(int64_t{1}, kv.second));
            }
        }
        const uint64_t panel_pts = (std::max)(uint64_t{1}, p_bytes / (std::max)(1, pnode->bytes_per_point));
        if (static_cast<double>(cta_pts * r_step_pts) <
            gtune.gpu_shared_stage_min_reuse * static_cast<double>(panel_pts)) {
            continue;
        }

        VirtualStageSpec ss;
        ss.kind = VirtualNodeKind::WrapEdge;
        ss.consumer_funcs.push_back(cnode.name);
        ss.anchor_func = shared_anchor_func;
        ss.compute_at_var = shared_anchor_var;
        ss.memory_type = MemoryType::GPUShared;
        ss.bx = (std::max)(2, gpu_cfg.bx);
        ss.by = (std::max)(2, gpu_cfg.by);
        const int64_t p_e0 = !p_box.empty() ? p_box[0] : 1;
        ss.vec_lanes = compute_gpu_vector_load_lanes(*pnode, target, hw, p_e0, ss.bx);
        ss.align_modulus = compute_coprime_stride_modulus(
            *pnode, p_box, /*is_gpu_shared=*/true, ss.vec_lanes, hw, gtune);
        ss.est_bytes = p_bytes;

        if (gtune.enable_gpu_shared_async && gpu_cfg.use_async_shared_copy &&
            !hw_model.caps.async_copy_units.empty() &&
            !pnode->has_boundary_clamp_select && p_e0 >= 4) {
            const int elem_b = (std::max)(1, widest_output_type(*pnode).bytes());
            const bool root_aligned_vec =
                (pspec.placement == PlacementKind::ComputeRoot &&
                 !root_host_node.root_bounds.empty() && root_host_node.root_bounds[0].is_constant &&
                 ss.vec_lanes >= 2 && (elem_b * ss.vec_lanes == 8 || elem_b * ss.vec_lanes == 16) &&
                 (p_e0 % (ss.bx * ss.vec_lanes)) == 0);
            if (root_aligned_vec) {
                if (ss.align_modulus > 0 && (ss.align_modulus % ss.vec_lanes) != 0) {
                    ss.align_modulus = ((ss.align_modulus + ss.vec_lanes - 1) / ss.vec_lanes) * ss.vec_lanes;
                }
                ss.memory_type = MemoryType::GPUSharedAsync;
            } else if (elem_b == 4 || elem_b == 8) {
                ss.vec_lanes = 1;
                ss.memory_type = MemoryType::GPUSharedAsync;
            }
        }

        // Fuse co-staged operand copy loops (`B.in().compute_with(A.in(), pxi)`) to halve CTA barriers.
        if (first_staged_peer.empty() && pnode->root_bounds.size() >= 2) {
            first_staged_peer = pnode->name;
            staged_bx = ss.bx;
            staged_by = ss.by;
            staged_vec = ss.vec_lanes;
        } else if (!first_staged_peer.empty() &&
                   pnode->root_bounds.size() >= 2 &&
                   ss.bx == staged_bx && ss.by == staged_by && ss.vec_lanes == staged_vec) {
            const FuncNode *peer_n = dag.find_node(first_staged_peer);
            if (peer_n && peer_n->root_bounds.size() == pnode->root_bounds.size() &&
                peer_n->topo_index < pnode->topo_index) {
                ss.compute_with_peer_func = first_staged_peer;
            }
        }

        pspec.virtual_nodes.push_back(std::move(ss));
        active_shared_bytes_inout += p_bytes;
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
