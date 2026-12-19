#include "synthesis/TensorTiler.h"

#include "analysis/Dataflow.h"
#include "hardware/Model.h"
#include "synthesis/Reduction.h"
#include "synthesis/Rewrites.h"
#include "synthesis/Synthesis.h"
#include "synthesis/Tiling.h"

#include <algorithm>
#include <cmath>
#include <tuple>
#include <utility>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

TensorTilePlan solve_gpu_nd_contraction_plan(const FuncNode &node,
                                             const StageDimsInfo &dims,
                                             const HardwareModel &hw_model,
                                             const ScopeTilePlan &plan,
                                             const GrammarConfig &gtune) {
    TensorTilePlan res;
    if (dims.pure_dims.size() < 2) {
        return res;
    }

    const int warp = (std::max)(16, hw_model.hierarchy.subgroup_width);
    const int max_wg = (std::min)(gtune.portable_gpu_max_workgroup * 4,
                                  hw_model.raw_profile.gpu.max_threads_per_threadgroup > 0 ?
                                      hw_model.hierarchy.max_workgroup_threads :
                                      256);
    const int acc_cap = stage_register_accumulator_cap(
        hw_model, gtune, /*reg_utilization_cap=*/-1.0, /*max_gpu_regs=*/96, /*min_acc=*/4, /*max_acc=*/64);
    const int max_rdim = (std::max)(2, gtune.max_register_tile_dim);

    // Select reuse lane axis (`c` in `(c, x, y, n)` or `d` in `(d, x, y, b)`, including `extent >= 16`
    // sub-warp channel axes that pair with spatial threads to form full 128/256-thread CTAs).
    int lane_idx = 0;
    if (plan.prefer_reuse_axis && gtune.enable_reuse_matrix_axis &&
        node.preferred_reuse_lane_dim >= 0 &&
        static_cast<size_t>(node.preferred_reuse_lane_dim) < dims.pure_dims.size() &&
        dims.pure_dims[node.preferred_reuse_lane_dim].extent_est >= 8) {
        lane_idx = node.preferred_reuse_lane_dim;
    }
    res.lane_dim = lane_idx;

    for (int d = 0; d < static_cast<int>(dims.pure_dims.size()); ++d) {
        if (d != lane_idx) {
            res.spatial_dims.push_back(d);
        }
    }
    if (res.spatial_dims.empty()) {
        return res;
    }

    const int64_t lane_ext = dims.pure_dims[lane_idx].extent_est;
    int lane_thr = warp;
    while (lane_thr > 8 && lane_ext < lane_thr) {
        lane_thr /= 2;
    }
    res.lane_width = lane_thr;

    const int target_warps = std::clamp((plan.workgroup_x * plan.workgroup_y + warp - 1) / warp,
                                        1, (std::max)(1, (std::min)(256, max_wg) / warp));
    const int target_cta_threads = std::clamp(target_warps * warp, warp, (std::min)(256, max_wg));

    const int sp0 = res.spatial_dims[0];
    const int sp1 = res.spatial_dims.size() >= 2 ? res.spatial_dims[1] : -1;

    const int req_cx = plan.micro_x > 1 ? plan.micro_x : 4;
    const int req_cy = plan.micro_y > 1 ? plan.micro_y : 4;

    res.reg_s0 = (dims.pure_dims[sp0].extent_est >= req_cx * 2) ?
                     clamp_int(req_cx, 1, (std::min)(max_rdim, acc_cap)) :
                     1;
    res.reg_s1 = (sp1 >= 0 && dims.pure_dims[sp1].extent_est >= req_cy * 2) ?
                     clamp_int(req_cy, 1, (std::min)(max_rdim, (std::max)(1, acc_cap / res.reg_s0))) :
                     1;

    // Distribute remaining CTA warp threads across `sp0` and `sp1`, honoring `target_cta_threads`
    // so 1-warp `GPULane` (`32 x 5 x 5`), 4-warp (`128`-thread), and 8-warp (`256`-thread) CTAs
    // produce distinct tournament archetypes.
    const int64_t ext0 = dims.pure_dims[sp0].extent_est;
    const int64_t ext1 = sp1 >= 0 ? dims.pure_dims[sp1].extent_est : 1;

    int best_wy = 1, best_wz = 1, best_cx = res.reg_s0, best_cy = res.reg_s1;
    int best_score = -1;
    auto build_reg_cands = [&](int req, int64_t ext) {
        std::vector<int> cands = {req, 5, 4, 2, 1};
        for (int d = max_rdim; d >= 2; --d) {
            if (d <= acc_cap && (ext % d) == 0 &&
                std::find(cands.begin(), cands.end(), d) == cands.end()) {
                cands.push_back(d);
            }
        }
        return cands;
    };
    const std::vector<int> cx_cands = build_reg_cands(res.reg_s0, ext0);
    const std::vector<int> cy_cands =
        sp1 >= 0 ? build_reg_cands(res.reg_s1, ext1) : std::vector<int>{1};
    auto build_warp_cands = [&](int64_t ext) {
        std::vector<int> cands = {1, 2, 4, 8};
        if ((ext % 2) != 0) {
            const int max_w = (std::max)(1, target_cta_threads / (std::max)(1, lane_thr));
            for (int d = 3; d <= max_w; ++d) {
                if ((ext % d) == 0 && std::find(cands.begin(), cands.end(), d) == cands.end()) {
                    cands.push_back(d);
                }
            }
        }
        return cands;
    };
    const std::vector<int> wy_cands = build_warp_cands(ext0);
    const std::vector<int> wz_cands = sp1 >= 0 ? build_warp_cands(ext1) : std::vector<int>{1};
    const int req_area_cap = (std::min)(acc_cap, (std::max)(16, req_cx * req_cy * 2));
    for (int cand_wy : wy_cands) {
        for (int cand_wz : wz_cands) {
            if (sp1 < 0 && cand_wz > 1) continue;
            const int thr_prod = lane_thr * cand_wy * cand_wz;
            if (thr_prod < warp || thr_prod > target_cta_threads) continue;
            for (int cand_cx : cx_cands) {
                if (cand_cx == 5 && (ext0 % 5) != 0) continue;
                if (cand_cx > max_rdim || cand_cx > req_area_cap) continue;
                for (int cand_cy : cy_cands) {
                    if (sp1 < 0 && cand_cy > 1) continue;
                    if (cand_cy == 5 && (ext1 % 5) != 0) continue;
                    if (cand_cy > max_rdim || cand_cx * cand_cy > req_area_cap) continue;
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
                    // Honor the candidate plan's requested `(micro_x, micro_y)` among divisible
                    // tiles so the tournament evaluates distinct `(2x2)`, `(4x4)`, and 1-warp `(5x5)`
                    // register tiles instead of collapsing every configuration onto `5x5`.
                    if (plan.micro_x > 1 && cand_cx == plan.micro_x) score += 128;
                    if (plan.micro_y > 1 && cand_cy == plan.micro_y) score += 128;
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

    res.warp_y = best_wy;
    res.warp_z = best_wz;
    res.reg_s0 = best_cx;
    res.reg_s1 = best_cy;
    res.rvar_chunk = plan.rvar_chunk > 0 ? plan.rvar_chunk : gtune.rvar_stage_chunk_size;
    res.valid = (res.lane_width * res.warp_y * res.warp_z >= warp);
    return res;
}

namespace {

// Loops produced by `split_spatial_axis` for one spatial axis of a multi-warp contraction tile.
struct SpatialAxisLoops {
    std::string outer;   // `GPUBlock` loop on root stages; per-block outer loop otherwise
    std::string thread;  // `GPUThread` loop over the axis' warps (empty when there is one warp)
    std::string inner;   // Unrolled per-thread register loop (empty when not unrolled)
};

// `make_unique_var` prefixes for one spatial axis. Root stages use the `root_*` names; nested
// and update stages prepend the stage prefix (`pg_p` / `pg_u`) to the `nested_*` suffixes.
struct SpatialAxisNames {
    const char *root_block;
    const char *root_full;
    const char *root_thread;
    const char *root_inner;
    const char *nested_reg_outer;
    const char *nested_inner;
    const char *nested_block;
    const char *nested_thread;
};

constexpr SpatialAxisNames kSpatialAxis0Names = {"pg_bx", "pg_s0f", "pg_ty", "pg_txi", "x", "xi", "xo", "ty"};
constexpr SpatialAxisNames kSpatialAxis1Names = {"pg_by", "pg_s1f", "pg_tz", "pg_tyi", "y", "yi", "yo", "tz"};

// Splits spatial pure `var` into `warps` `GPUThread` warps times `regs` unrolled register points
// per thread. Root stages first split off a `warps * regs` CTA tile under a `GPUBlock` loop;
// nested/update stages split the register tile innermost with tail strategy `tail`.
SpatialAxisLoops split_spatial_axis(StageScheduleSpec &st,
                                    const std::string &var,
                                    int warps,
                                    int regs,
                                    bool is_root_stage,
                                    const std::string &pfx,
                                    TailStrategy tail,
                                    const SpatialAxisNames &names,
                                    std::set<std::string> &used_vars) {
    SpatialAxisLoops loops;
    loops.outer = var;
    if (is_root_stage) {
        const int cta = warps * regs;
        if (cta > 1) {
            loops.outer = make_unique_var(names.root_block, used_vars);
            std::string full = make_unique_var(names.root_full, used_vars);
            st.splits.push_back({var, loops.outer, full, cta, TailStrategy::GuardWithIf, false});
            if (warps > 1 && regs > 1) {
                std::tie(loops.thread, loops.inner) =
                    split_and_unroll(st, full, regs, names.root_thread, names.root_inner, used_vars);
            } else if (warps > 1) {
                loops.thread = full;
            } else {
                loops.inner = full;
                st.bindings.push_back({loops.inner, LoopAnnotation::Unroll, false});
            }
        }
        return loops;
    }
    std::string warp_src = var;
    if (regs > 1) {
        warp_src = make_unique_var(pfx + names.nested_reg_outer, used_vars);
        loops.inner = make_unique_var(pfx + names.nested_inner, used_vars);
        st.splits.push_back({var, warp_src, loops.inner, regs, tail, false});
        st.bindings.push_back({loops.inner, LoopAnnotation::Unroll, false});
        loops.outer = warp_src;
    }
    if (warps > 1) {
        loops.outer = make_unique_var(pfx + names.nested_block, used_vars);
        loops.thread = make_unique_var(pfx + names.nested_thread, used_vars);
        st.splits.push_back({warp_src, loops.outer, loops.thread, warps, tail, false});
    }
    return loops;
}

// `RVar` loops of a multi-warp contraction update stage, inner to outer within each group.
struct ContractionRVarLoops {
    std::vector<std::string> unrolled;      // Unrolled filter / k-step loops (innermost)
    std::vector<std::string> serial_inner;  // Serial loops inside the thread loops
    std::vector<std::string> outer;         // `pg_ro` panel loops outside the thread loops
};

// Splits the largest `RVar` into `rvar_chunk` panels and unrolls small constant `RVar`s so
// unrolled filter/k-step loops always sit innermost inside any serial `pg_rio` loop (preventing
// exponential loop-body cloning and register spills).
ContractionRVarLoops partition_contraction_rvars(StageScheduleSpec &st,
                                                 const StageDimsInfo &dims,
                                                 int rvar_chunk,
                                                 const GrammarConfig &gtune,
                                                 std::set<std::string> &used_vars) {
    ContractionRVarLoops loops;
    int split_cand = -1;
    const int eff_chunk = (std::max)(4, rvar_chunk);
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
                loops.unrolled.push_back(ri);
            } else if (eff_chunk >= sub_unroll * 2 && (eff_chunk % sub_unroll) == 0) {
                const auto [rio, rii] = split_and_unroll(st, ri, sub_unroll, "pg_rio", "pg_rii", used_vars, /*is_rvar=*/true);
                loops.unrolled.push_back(rii);
                loops.serial_inner.push_back(rio);
            } else {
                loops.serial_inner.push_back(ri);
            }
            loops.outer.push_back(ro);
        } else if (rv.is_constant && rv.extent_est >= 2 &&
                   rv.extent_est <= gtune.small_rvar_unroll_max_extent) {
            const int rf = static_cast<int>(rv.extent_est);
            const auto [ro, ri] = split_and_unroll(st, rv.var, rf, "pg_ro", "pg_ri", used_vars, /*is_rvar=*/true);
            loops.unrolled.push_back(ri);
            loops.serial_inner.push_back(ro);
        } else {
            loops.serial_inner.push_back(rv.var);
        }
    }
    return loops;
}

}  // namespace

bool apply_gpu_multiwarp_tensor_tiling(FuncScheduleSpec &spec,
                                       StageScheduleSpec &st,
                                       const FuncNode &node,
                                       const StageDimsInfo &dims,
                                       bool is_root_stage,
                                       bool is_update_stage,
                                       const std::vector<int64_t> *compute_box_extents,
                                       const HardwareModel &hw_model,
                                       const ScopeTilePlan &plan,
                                       const GrammarConfig &gtune,
                                       std::set<std::string> &used_vars) {
    if (!plan.prefer_reuse_axis || !gtune.enable_reuse_matrix_axis ||
        node.preferred_reuse_lane_dim < 0 || dims.pure_dims.size() < 3 ||
        static_cast<size_t>(node.preferred_reuse_lane_dim) >= dims.pure_dims.size()) {
        return false;
    }

    TensorTilePlan tplan = solve_gpu_nd_contraction_plan(node, dims, hw_model, plan, gtune);
    if (!tplan.valid || tplan.spatial_dims.size() < 2) {
        return false;
    }

    const int warp = (std::max)(16, hw_model.hierarchy.subgroup_width);
    const int lane_idx = tplan.lane_dim;
    const int sp0 = tplan.spatial_dims[0];
    const int sp1 = tplan.spatial_dims[1];

    // Match consumer CTA box extents exactly when scheduling a block-scoped `MemoryType::Register` stage.
    int lane_thr = tplan.lane_width;
    int wy = tplan.warp_y;
    int wz = tplan.warp_z;
    int cx = tplan.reg_s0;
    int cy = tplan.reg_s1;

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

    const std::string pfx = is_update_stage ? "pg_u" : (is_root_stage ? "pg_" : "pg_p");
    const TailStrategy inner_stage_tail =
        (is_root_stage || is_update_stage || !node.round_up_safe) ? TailStrategy::GuardWithIf :
                                                                    TailStrategy::RoundUp;

    // 1. Split `lane_idx` into `(co_var, tx_var)` of width `lane_thr`.
    std::string co_var = make_unique_var(pfx + "co", used_vars);
    std::string tx_var = make_unique_var(pfx + "tx", used_vars);
    st.splits.push_back({dims.pure_dims[lane_idx].var, co_var, tx_var, lane_thr, inner_stage_tail, false});

    // 2. Split `sp0` into `(bx_var [GPUBlock if root], ty_var [GPUThread if wy>1], txi_var [Unroll])`
    //    and 3. `sp1` into `(by_var [GPUBlock if root], tz_var [GPUThread if wz>1], tyi_var [Unroll])`.
    const SpatialAxisLoops s0_loops = split_spatial_axis(
        st, dims.pure_dims[sp0].var, wy, cx, is_root_stage, pfx, inner_stage_tail, kSpatialAxis0Names, used_vars);
    const SpatialAxisLoops s1_loops = split_spatial_axis(
        st, dims.pure_dims[sp1].var, wz, cy, is_root_stage, pfx, inner_stage_tail, kSpatialAxis1Names, used_vars);
    const std::string &bx_var = s0_loops.outer;
    const std::string &ty_var = s0_loops.thread;
    const std::string &txi_var = s0_loops.inner;
    const std::string &by_var = s1_loops.outer;
    const std::string &tz_var = s1_loops.thread;
    const std::string &tyi_var = s1_loops.inner;

    // 4. Partition RVars (when `is_update_stage`) into unrolled, serial inner, and outer panel loops.
    ContractionRVarLoops rv_loops;
    if (is_update_stage && !dims.rvars.empty()) {
        rv_loops = partition_contraction_rvars(st, dims, tplan.rvar_chunk, gtune, used_vars);
    }
    const std::vector<std::string> &unrolled_rv = rv_loops.unrolled;
    const std::vector<std::string> &serial_in_rv = rv_loops.serial_inner;
    const std::vector<std::string> &out_rv = rv_loops.outer;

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
        (plan.use_subgroup_lanes && lane_thr == warp &&
         ty_var.empty() && tz_var.empty() &&
         hw_model.caps.supports_gpu_lanes);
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

bool synthesize_gpu_channel_inner_reg_tile(FuncScheduleSpec &spec,
                                           const FuncNode &node,
                                           const TraceReport *trace,
                                           const HardwareModel &hw_model,
                                           const GrammarConfig &gtune) {
    if (!hw_model.hierarchy.has_simt_workgroups() || is_extern_func(node) || node.stages.empty() ||
        node.stages.size() > 2 || !node.stages[0].is_pure || is_pure_undef_stage(node, 0)) {
        return false;
    }
    const bool has_contraction_update = (node.stages.size() == 2);
    AssocCheckInfo assoc;
    if (has_contraction_update) {
        if (node.stages[1].is_pure || node.stages[1].has_scatter_store ||
            node.stages[1].has_sequential_self_dep) {
            return false;
        }
        assoc = check_update_associativity(node, 1);
        if (!assoc.associative) {
            return false;
        }
    }

    const StageDimsInfo d0 = extract_stage_dims(node, trace, 0);
    if (d0.pure_dims.size() < 3) {
        return false;
    }
    StageDimsInfo d1;
    if (has_contraction_update) {
        d1 = extract_stage_dims(node, trace, 1);
        if (d1.pure_dims.size() != d0.pure_dims.size() || d1.rvars.empty()) {
            return false;
        }
        for (size_t k = 0; k < d0.pure_dims.size(); ++k) {
            if (d0.pure_dims[k].var != d1.pure_dims[k].var) {
                return false;
            }
        }
    }

    const int64_t ext_d = d0.pure_dims[0].extent_est;
    const int64_t ext_x = d0.pure_dims[1].extent_est;
    const int64_t ext_y = d0.pure_dims[2].extent_est;
    if (ext_d < 8 || ext_d > 128 || ext_x < 16 || ext_y < 16) {
        return false;
    }

    const int warp_width = (std::max)(4, hw_model.hierarchy.subgroup_width);
    const int wg_cap = (std::min)(256, effective_workgroup_thread_cap(hw_model, gtune));
    const int max_dim_z = (std::max)(1, hw_model.hierarchy.max_workgroup_dim_z);
    int dt = static_cast<int>((std::min<int64_t>)(ext_d, (std::max)(4, (std::min)(16, warp_width / 2))));
    dt = (std::min)(dt, wg_cap);
    const int rem_wg = (std::max)(1, wg_cap / (std::max)(1, dt));
    const int ty = (std::min)({2, max_dim_z, static_cast<int>(ext_y / 2), rem_wg});
    const int tx = (std::min)({(dt <= 8 ? 8 : 4),
                               static_cast<int>(ext_x / 2),
                               (std::max)(1, rem_wg / (std::max)(1, ty))});
    if (dt < 4 || tx < 1 || ty < 1 || dt * tx * ty > wg_cap || ty > max_dim_z) {
        return false;
    }

    std::set<std::string> used_vars = collect_all_func_var_names(node, trace);
    auto emit_pure_tile = [&](StageScheduleSpec &st,
                              const char *pfx,
                              std::string &db_out,
                              std::string &dt_out,
                              std::string &xb_out,
                              std::string &xt_out,
                              std::string &xi_out,
                              std::string &yb_out,
                              std::string &yt_out,
                              std::string &yi_out) {
        const std::string p(pfx);
        db_out = make_unique_var(p + "db", used_vars);
        dt_out = make_unique_var(p + "dt", used_vars);
        st.splits.push_back({d0.pure_dims[0].var, db_out, dt_out, dt, TailStrategy::GuardWithIf, false});

        if (tx >= 2) {
            xb_out = make_unique_var(p + "xb", used_vars);
            const std::string xf = make_unique_var(p + "xf", used_vars);
            xt_out = make_unique_var(p + "xt", used_vars);
            xi_out = make_unique_var(p + "xi", used_vars);
            st.splits.push_back({d0.pure_dims[1].var, xb_out, xf, tx * 2, TailStrategy::GuardWithIf, false});
            st.splits.push_back({xf, xt_out, xi_out, 2, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({xi_out, LoopAnnotation::Unroll, false});
        } else {
            std::tie(xb_out, xi_out) =
                split_and_unroll(st, d0.pure_dims[1].var, 2, (p + "xb").c_str(), (p + "xi").c_str(), used_vars);
        }

        if (ty >= 2) {
            yb_out = make_unique_var(p + "yb", used_vars);
            const std::string yf = make_unique_var(p + "yf", used_vars);
            yt_out = make_unique_var(p + "yt", used_vars);
            yi_out = make_unique_var(p + "yi", used_vars);
            st.splits.push_back({d0.pure_dims[2].var, yb_out, yf, ty * 2, TailStrategy::GuardWithIf, false});
            st.splits.push_back({yf, yt_out, yi_out, 2, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({yi_out, LoopAnnotation::Unroll, false});
        } else {
            std::tie(yb_out, yi_out) =
                split_and_unroll(st, d0.pure_dims[2].var, 2, (p + "yb").c_str(), (p + "yi").c_str(), used_vars);
        }
    };

    // Stage 0 (pure initialization).
    StageScheduleSpec st0;
    st0.stage_index = 0;
    std::string db0, dt0, xb0, xt0, xi0, yb0, yt0, yi0;
    emit_pure_tile(st0, "pg_", db0, dt0, xb0, xt0, xi0, yb0, yt0, yi0);
    st0.reorder_vars = {xi0, yi0, dt0};
    if (!xt0.empty()) {
        st0.reorder_vars.push_back(xt0);
    }
    if (!yt0.empty()) {
        st0.reorder_vars.push_back(yt0);
    }
    st0.reorder_vars.push_back(db0);
    st0.reorder_vars.push_back(xb0);
    std::vector<std::string> extra0 = {yb0};
    st0.reorder_vars.push_back(yb0);
    for (size_t k = 3; k < d0.pure_dims.size(); ++k) {
        extra0.push_back(d0.pure_dims[k].var);
        st0.reorder_vars.push_back(d0.pure_dims[k].var);
    }
    st0.bindings.push_back({dt0, LoopAnnotation::GPUThread, false});
    if (!xt0.empty()) {
        st0.bindings.push_back({xt0, LoopAnnotation::GPUThread, false});
    }
    if (!yt0.empty()) {
        st0.bindings.push_back({yt0, LoopAnnotation::GPUThread, false});
    }
    st0.bindings.push_back({db0, LoopAnnotation::GPUBlock, false});
    st0.bindings.push_back({xb0, LoopAnnotation::GPUBlock, false});
    bind_extra_block_dims(st0, extra0, used_vars);

    if (!has_contraction_update) {
        spec.never_partition_all = true;
        spec.stages = {std::move(st0)};
        spec.tile_extents.assign(d0.pure_dims.size(), 1);
        spec.tile_extents[0] = dt;
        spec.tile_extents[1] = tx * 2;
        spec.tile_extents[2] = ty * 2;
        spec.tile_x = dt;
        spec.tile_y = tx * 2;
        spec.unroll_factor = 4;
        return true;
    }

    // Stage 1 (associative contraction update).
    StageScheduleSpec st1;
    st1.stage_index = 1;
    std::string db1, dt1, xb1, xt1, xi1, yb1, yt1, yi1;
    emit_pure_tile(st1, "pg_u", db1, dt1, xb1, xt1, xi1, yb1, yt1, yi1);

    const size_t dom_ri = select_dominant_rvar_index(d1, assoc.commutative);
    const bool split_dom_rv = (d1.rvars[dom_ri].extent_est >= 8);
    std::string ro_var;
    std::vector<std::string> inner_rvars;
    for (size_t ri_idx = 0; ri_idx < d1.rvars.size(); ++ri_idx) {
        const DimBound &rv = d1.rvars[ri_idx];
        if (split_dom_rv && ri_idx == dom_ri) {
            const int r_chunk = (std::min)(static_cast<int>(rv.extent_est),
                                           (node.has_nonwrapper_rvar_producer && rv.extent_est >= 16) ? 8 : 4);
            ro_var = make_unique_var("pg_ro", used_vars);
            const std::string ri_var = make_unique_var("pg_ri", used_vars);
            st1.splits.push_back({rv.var, ro_var, ri_var, r_chunk, TailStrategy::GuardWithIf, true});
            if (r_chunk <= gtune.max_register_tile_dim &&
                (d1.rvars.size() == 1 || r_chunk <= 4)) {
                st1.bindings.push_back({ri_var, LoopAnnotation::Unroll, true});
            }
            inner_rvars.push_back(ri_var);
        } else if (rv.is_constant && rv.extent_est >= 2 && rv.extent_est <= 3 &&
                   d1.rvars.size() <= 3) {
            const auto [sub_o, sub_i] =
                split_and_unroll(st1, rv.var, static_cast<int>(rv.extent_est), "pg_ro", "pg_ri",
                                 used_vars, /*is_rvar=*/true);
            inner_rvars.push_back(sub_i);
            inner_rvars.push_back(sub_o);
        } else {
            inner_rvars.push_back(rv.var);
        }
    }

    st1.reorder_vars.push_back(xi1);
    st1.reorder_vars.push_back(yi1);
    for (const std::string &rv_v : inner_rvars) {
        st1.reorder_vars.push_back(rv_v);
    }
    if (!ro_var.empty() && !node.has_nonwrapper_rvar_producer) {
        st1.reorder_vars.push_back(ro_var);
    }
    st1.reorder_vars.push_back(dt1);
    if (!xt1.empty()) {
        st1.reorder_vars.push_back(xt1);
    }
    if (!yt1.empty()) {
        st1.reorder_vars.push_back(yt1);
    }
    if (!ro_var.empty() && node.has_nonwrapper_rvar_producer) {
        st1.reorder_vars.push_back(ro_var);
    }
    st1.reorder_vars.push_back(db1);
    st1.reorder_vars.push_back(xb1);
    std::vector<std::string> extra1 = {yb1};
    st1.reorder_vars.push_back(yb1);
    for (size_t k = 3; k < d1.pure_dims.size(); ++k) {
        extra1.push_back(d1.pure_dims[k].var);
        st1.reorder_vars.push_back(d1.pure_dims[k].var);
    }
    st1.bindings.push_back({dt1, LoopAnnotation::GPUThread, false});
    if (!xt1.empty()) {
        st1.bindings.push_back({xt1, LoopAnnotation::GPUThread, false});
    }
    if (!yt1.empty()) {
        st1.bindings.push_back({yt1, LoopAnnotation::GPUThread, false});
    }
    st1.bindings.push_back({db1, LoopAnnotation::GPUBlock, false});
    st1.bindings.push_back({xb1, LoopAnnotation::GPUBlock, false});
    bind_extra_block_dims(st1, extra1, used_vars);

    spec.never_partition_all = true;
    spec.stages = {std::move(st0), std::move(st1)};
    spec.tile_extents.assign(d0.pure_dims.size(), 1);
    spec.tile_extents[0] = dt;
    spec.tile_extents[1] = tx * 2;
    spec.tile_extents[2] = ty * 2;
    spec.tile_x = dt;
    spec.tile_y = tx * 2;
    spec.unroll_factor = 4;
    return true;
}

namespace {

// Register tile of a channel-first CPU micro-kernel: `ud` SIMD vectors along the channel dim times
// `ux x uy` spatial accumulators.
struct ChannelFirstRegisterTile {
    int ud = 1;
    int ux = 1;
    int uy = 1;
};

// Choose `ud` vector registers along `d` (`1..4`, e.g., `2 * 8 = 16` or `3 * 8 = 24` channels on AVX2)
// and `(ux, uy)` spatial register accumulators along `(x, y)` so `ud * ux * uy <= acc_reg_cap`.
ChannelFirstRegisterTile choose_channel_first_register_tile(bool is_root,
                                                            const std::vector<int64_t> &nested_box,
                                                            int64_t d0_ext,
                                                            int64_t d1_ext,
                                                            int64_t d2_ext,
                                                            int natural_v,
                                                            int acc_reg_cap,
                                                            const ScopeTilePlan &plan,
                                                            const GrammarConfig &gtune) {
    int ud = 1;
    if (!is_root && !nested_box.empty() && d0_ext >= natural_v * 2 && (d0_ext % natural_v) == 0 &&
        d0_ext / natural_v <= 4) {
        ud = static_cast<int>(d0_ext / natural_v);
    } else if (plan.micro_c >= 2 && d0_ext >= static_cast<int64_t>(natural_v) * plan.micro_c) {
        ud = clamp_int(plan.micro_c, 1, 4);
    } else if (d0_ext >= static_cast<int64_t>(natural_v) * 2 &&
               (plan.vec_width_mult >= 2 || (d0_ext == static_cast<int64_t>(natural_v) * 2 && acc_reg_cap >= 12))) {
        ud = 2;
    }
    ud = (std::min)(ud, (std::max)(1, acc_reg_cap / 2));
    const int rem_regs = (std::max)(1, acc_reg_cap / ud);
    const int eff_max_x_dim = (acc_reg_cap >= 20 && plan.micro_y <= 1) ?
                                  (std::max)(gtune.max_register_tile_dim, 6) :
                                  gtune.max_register_tile_dim;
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
        const int x_min_mult =
            (is_root && (plan.micro_x <= 0 || (d1_ext % plan.micro_x) != 0)) ? 2 : 1;
        const int y_min_mult =
            (is_root && (plan.micro_y <= 0 || (d2_ext % plan.micro_y) != 0)) ? 2 : 1;
        ux = (d1_ext >= static_cast<int64_t>(plan.micro_x) * x_min_mult) ?
                 clamp_int(plan.micro_x, 1, (std::min)(eff_max_x_dim, rem_regs)) :
                 1;
        uy = (d2_ext >= static_cast<int64_t>(plan.micro_y) * y_min_mult) ?
                 clamp_int(plan.micro_y, 1, (std::min)(gtune.max_register_tile_dim, (std::max)(1, rem_regs / ux))) :
                 1;
    }
    return {ud, ux, uy};
}

}  // namespace

bool apply_cpu_nd_channel_first_tiling(FuncScheduleSpec &spec,
                                       StageScheduleSpec &st,
                                       const FuncNode &node,
                                       const StageDimsInfo &dims,
                                       bool is_update_stage,
                                       const Target &target,
                                       const HardwareModel &hw_model,
                                       const ScopeTilePlan &plan,
                                       const GrammarConfig &gtune,
                                       std::set<std::string> &used_vars,
                                       const std::vector<int64_t> *compute_box_extents) {
    const HardwareProfile &hw = hw_model.raw_profile;
    // Fires only on associative contraction stages (`stages >= 2` with `RVar`s) and their direct
    // output/epilogue consumers (never on pure input padding wrappers like `input_bounded`).
    const bool is_contraction_or_epilogue = [&]() {
        if (node.stages.size() >= 2 && !node.stages.back().rvars.empty() &&
            !node.stages.back().has_scatter_store) {
            return true;
        }
        return (node.is_output || node.is_structural_cut) && !node.producers.empty();
    }();
    if (!is_contraction_or_epilogue ||
        dims.pure_dims.size() < 3 || (plan.micro_x <= 1 && plan.micro_y <= 1)) {
        return false;
    }
    const int base_natural_v = natural_vector_lanes(node, hw);
    const int natural_v =
        (plan.vec_width_mult > 1 && base_natural_v >= 2) ?
            base_natural_v * clamp_int(plan.vec_width_mult, 1, gtune.max_vector_multiple) :
            base_natural_v;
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

    const int num_vec_regs = (std::max)(8, hw_model.hierarchy.registers_per_lane);
    const int acc_reg_cap = stage_register_accumulator_cap(
        hw_model, gtune, /*reg_utilization_cap=*/0.75, /*max_gpu_regs=*/64, /*min_acc=*/4, /*max_acc=*/24);

    const auto [ud, ux, uy] = choose_channel_first_register_tile(is_root, nested_box, d0_ext, d1_ext, d2_ext,
                                                                 natural_v, acc_reg_cap, plan, gtune);
    if (ux <= 1 && uy <= 1 && ud <= 1) {
        return false;
    }

    const std::string pfx = is_update_stage ? "pg_u" : "pg_";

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

    std::string do_var = make_unique_var(pfx + "do", used_vars);
    std::string di_var = make_unique_var(pfx + "di", used_vars);
    std::string dui_var;
    const TailStrategy d_tail = is_update_stage ?
                                    TailStrategy::GuardWithIf :
                                    (!is_root ? TailStrategy::RoundUp :
                                                select_tail_strategy(0, false, d0_ext, natural_v * ud, target, false));
    if (ud > 1) {
        std::string dvec = make_unique_var(pfx + "dvec", used_vars);
        dui_var = make_unique_var(pfx + "dui", used_vars);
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
        xo_var = make_unique_var(pfx + "xo", used_vars);
        xi_var = make_unique_var(pfx + "xi", used_vars);
        const TailStrategy x_tail = is_update_stage ?
                                        TailStrategy::GuardWithIf :
                                        (!is_root ? TailStrategy::RoundUp :
                                                    select_tail_strategy(0, false, d1_ext, ux, target, false));
        st.splits.push_back({dims.pure_dims[1].var, xo_var, xi_var, ux, x_tail, false});
        st.bindings.push_back({xi_var, LoopAnnotation::Unroll, false});
    }

    std::string yo_var = dims.pure_dims[2].var;
    std::string yi_var;
    if (uy > 1 && (is_root || d2_ext >= uy)) {
        yo_var = make_unique_var(pfx + "yo", used_vars);
        yi_var = make_unique_var(pfx + "yi", used_vars);
        const TailStrategy y_tail = is_update_stage ?
                                        TailStrategy::GuardWithIf :
                                        (!is_root ? TailStrategy::RoundUp :
                                                    select_tail_strategy(0, false, d2_ext, uy, target, false));
        st.splits.push_back({dims.pure_dims[2].var, yo_var, yi_var, uy, y_tail, false});
        st.bindings.push_back({yi_var, LoopAnnotation::Unroll, false});
    }

    // Determine whether `node` (or the contraction feeding this output epilogue) has a real
    // non-wrapper `RVar`-bound `Func` producer (e.g. a depthwise convolution feeding a pointwise
    // one, which is invariant to output channel `c` and requires `do_var` inside `xo_var`). When all
    // `RVar` operands are raw `Input<Buffer>` wrappers, placing `do_var` (`co`)
    // OUTSIDE `xo_var` keeps each task's 16-channel filter slice resident across all `xo_var` tiles
    // and exposes `xo_var` as the innermost `InnerSubtileComputeAt` register-accumulator scope!
    const bool has_nonwrapper_rvar_prod = node.has_nonwrapper_rvar_producer;

    // 3. Partition `RVars` (when `is_update_stage`) so outer `pg_ro` sits OUTSIDE the micro-tile
    //    when `rvar_chunk > 0` (so an `RVar`-bound producer can be computed at `pg_ro` in L1 `Stack`).
    std::vector<std::string> in_rv;
    std::vector<std::string> out_rv;
    std::string unrolled_rxi;
    if (is_update_stage && !dims.rvars.empty()) {
        const StageAnalysis *sa = find_stage_analysis(node, st.stage_index);
        const bool expose_ro = (plan.rvar_chunk > 0) || (sa && sa->has_rvar_bound_producer);
        const int chunk = plan.rvar_chunk > 0 ? plan.rvar_chunk : (natural_v * ud);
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
            if (i == split_cand && !has_nonwrapper_rvar_prod &&
                num_vec_regs >= 32 &&
                ud * ux * uy >= 12 && ud * ux * uy + ud + 2 <= num_vec_regs &&
                rv.extent_est >= 4) {
                // No intermediate `Func` is staged at `pg_ro`: keep the reduction contiguous
                // inside outer spatial filter `RVar`s and unroll by 2 for FMA pipeline ILP.
                std::string rio;
                std::tie(rio, unrolled_rxi) = split_and_unroll(st, rv.var, 2, "pg_rio", "pg_rii", used_vars, /*is_rvar=*/true);
                in_rv.push_back(rio);
            } else if (i == split_cand && rv.extent_est >= static_cast<int64_t>(chunk) * 2) {
                std::string ro = make_unique_var("pg_ro", used_vars);
                std::string ri = make_unique_var("pg_ri", used_vars);
                st.splits.push_back({rv.var, ro, ri, chunk, TailStrategy::GuardWithIf, true});
                in_rv.push_back(ri);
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
            const int64_t do_tasks =
                (d0_ext + static_cast<int64_t>(natural_v * ud) - 1) /
                (std::max<int64_t>)(1, static_cast<int64_t>(natural_v * ud));
            const int64_t par_target = static_cast<int64_t>(
                std::ceil(gtune.parallel_deficit_core_mult * static_cast<double>(eff_threads)));
            const bool wave_imbalanced =
                (do_tasks < par_target) ||
                ((do_tasks % eff_threads) != 0 && do_tasks < static_cast<int64_t>(eff_threads) * 4);
            if (!has_nonwrapper_rvar_prod && dims.pure_dims.size() >= 4 && st.reorder_vars.size() >= 3) {
                const std::string v0 = st.reorder_vars[st.reorder_vars.size() - 3];
                const std::string v1 = st.reorder_vars[st.reorder_vars.size() - 2];
                const std::string v2 = st.reorder_vars.back();
                std::string par01 = make_unique_var("pg_par0", used_vars);
                std::string par_v = make_unique_var("pg_par", used_vars);
                st.fuses.push_back({v0, v1, par01});
                st.fuses.push_back({par01, v2, par_v});
                st.bindings.push_back({par_v, LoopAnnotation::Parallel, false});
            } else if ((dims.pure_dims.size() >= 4 ||
                        (dims.pure_dims.size() == 3 && wave_imbalanced)) &&
                       st.reorder_vars.size() >= 2) {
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

std::vector<CpuMicroTileShape> synthesize_cpu_register_micro_tiles(const HardwareModel &hw_model,
                                                                   const GrammarConfig &gtune,
                                                                   int max_results,
                                                                   int64_t ext_x,
                                                                   int64_t ext_y,
                                                                   int64_t ext_c,
                                                                   int vec_lanes) {
    int num_regs = (std::max)(8, hw_model.hierarchy.registers_per_lane);
    for (const ComputeUnitSpec &u : hw_model.caps.compute_units) {
        if (u.kind == ComputeUnitKind::NativeSIMD && u.register_count > 0) {
            num_regs = (std::max)(num_regs, u.register_count);
        }
    }
    const int acc_cap = clamp_int(
        static_cast<int>(std::floor(gtune.register_accum_utilization_cap * static_cast<double>(num_regs))),
        4, 24);

    struct Scored {
        CpuMicroTileShape shape;
        double score = 0.0;
    };
    const int max_ux = clamp_int(gtune.max_register_tile_dim, 2, 8);
    std::vector<Scored> all;
    for (int uc = 1; uc <= 4; ++uc) {
        if (ext_c > 0 && vec_lanes > 0 && static_cast<int64_t>(uc) * vec_lanes > ext_c) {
            continue;
        }
        const int64_t c_tile = (vec_lanes > 0) ? (static_cast<int64_t>(uc) * vec_lanes) : 0;
        double eff_c =
            (ext_c > 0 && c_tile > 0) ?
                static_cast<double>(ext_c) /
                    static_cast<double>(((ext_c + c_tile - 1) / c_tile) * c_tile) :
                1.0;
        // Non-dividing channel tiles force `GuardWithIf` predicates inside the innermost FMA loop;
        // penalize them so power-of-two channel widths prefer exact SIMD tile multiples.
        if (ext_c > 0 && c_tile > 0 && (ext_c % c_tile) != 0) {
            eff_c *= gtune.non_divisible_channel_penalty;
        }
        for (int ux = 2; ux <= max_ux; ++ux) {
            if (ux > 6 && (ext_x <= 0 || (ext_x % ux) != 0)) {
                continue;
            }
            for (int uy = 1; uy <= 3; ++uy) {
                const int acc = uc * ux * uy;
                // Reserve `uc` registers for broadcast/filter vectors plus 2 scratch registers.
                if (acc < 6 || acc > acc_cap || acc + uc + 2 > num_regs) {
                    continue;
                }
                if (uy > 1 && ux < uy) {
                    continue;
                }
                // Outer-product register arithmetic intensity: FMA updates per operand load,
                // weighted by exact channel and spatial tile-overlap efficiency.
                const double ai = static_cast<double>(acc) / static_cast<double>(uc + ux * uy);
                const double util = static_cast<double>(acc) / static_cast<double>(acc_cap);
                const double eff_x =
                    (ext_x > 0) ?
                        static_cast<double>(ext_x) /
                            static_cast<double>(((ext_x + ux - 1) / ux) * ux) :
                        1.0;
                const double eff_y =
                    (ext_y > 0 && uy > 1) ?
                        static_cast<double>(ext_y) /
                            static_cast<double>(((ext_y + uy - 1) / uy) * uy) :
                        1.0;
                const double score =
                    (ai + 0.18 * util + 0.02 * static_cast<double>(uc)) * eff_c * eff_x * eff_y;
                all.push_back(Scored{{uc, ux, uy}, score});
            }
        }
    }
    std::stable_sort(all.begin(), all.end(), [](const Scored &a, const Scored &b) {
        return a.score > b.score;
    });

    std::vector<CpuMicroTileShape> out;
    const size_t limit = static_cast<size_t>((std::max)(1, max_results));
    for (const Scored &s : all) {
        if (out.size() >= limit) {
            break;
        }
        out.push_back(s.shape);
    }
    if (out.empty()) {
        out.push_back({2, 3, 1});
    }
    return out;
}

std::vector<GpuRegisterTileShape> synthesize_gpu_register_tiles(int max_dim,
                                                                int max_accumulators,
                                                                int max_results) {
    const int dim_cap = clamp_int(max_dim, 2, 16);
    const int acc_cap = (std::max)(4, max_accumulators);
    struct Scored {
        GpuRegisterTileShape shape;
        double score = 0.0;
    };
    std::vector<Scored> all;
    for (int cx = 2; cx <= dim_cap; cx *= 2) {
        for (int cy = 2; cy <= dim_cap; cy *= 2) {
            const int acc = cx * cy;
            if (acc > acc_cap) {
                continue;
            }
            const double ai = static_cast<double>(acc) / static_cast<double>(cx + cy);
            const double balance = 1.0 - 0.05 * std::abs(std::log2(static_cast<double>(cx) / cy));
            all.push_back(Scored{{cx, cy}, ai * balance});
        }
    }
    std::stable_sort(all.begin(), all.end(), [](const Scored &a, const Scored &b) {
        return a.score > b.score;
    });
    std::vector<GpuRegisterTileShape> out;
    const size_t limit = static_cast<size_t>((std::max)(1, max_results));
    for (const Scored &s : all) {
        if (out.size() >= limit) {
            break;
        }
        out.push_back(s.shape);
    }
    return out;
}

std::pair<StageScheduleSpec, StageScheduleSpec> synthesize_mma_stages(
    const std::string &px,
    const std::string &py,
    const std::string &rk,
    int tile_n,
    int tile_m,
    int tile_k,
    const std::vector<std::string> &extra_pure_dims,
    const std::vector<std::string> &extra_rvars,
    bool unroll_subtiles,
    int tiles_n,
    int tiles_m) {
    const int eff_n = (std::max)(1, tile_n);
    const int eff_m = (std::max)(1, tile_m);
    const int eff_k = (std::max)(1, tile_k);
    const int eff_tn = (std::max)(1, tiles_n);
    const int eff_tm = (std::max)(1, tiles_m);

    StageScheduleSpec pst0;
    pst0.stage_index = 0;
    if (unroll_subtiles) {
        pst0.splits.push_back({px, "pg_rx_blk", "pg_rx_sub", eff_tn * eff_n, TailStrategy::GuardWithIf, false});
        pst0.splits.push_back({"pg_rx_sub", "pg_rxo", "pg_rxi", eff_n, TailStrategy::GuardWithIf, false});
        pst0.splits.push_back({py, "pg_ry_blk", "pg_ry_sub", eff_tm * eff_m, TailStrategy::GuardWithIf, false});
        pst0.splits.push_back({"pg_ry_sub", "pg_ryo", "pg_ryi", eff_m, TailStrategy::GuardWithIf, false});
        pst0.reorder_vars = {"pg_rxi", "pg_ryi", "pg_rxo", "pg_ryo", "pg_rx_blk", "pg_ry_blk"};
    } else {
        pst0.splits.push_back({px, "pg_rxo", "pg_rxi", eff_n, TailStrategy::GuardWithIf, false});
        pst0.splits.push_back({py, "pg_ryo", "pg_ryi", eff_m, TailStrategy::GuardWithIf, false});
        pst0.reorder_vars = {"pg_rxi", "pg_ryi", "pg_rxo", "pg_ryo"};
    }
    for (const std::string &ed : extra_pure_dims) {
        pst0.reorder_vars.push_back(ed);
    }
    pst0.bindings = {{"pg_rxi", LoopAnnotation::Vectorize, false},
                     {"pg_ryi", LoopAnnotation::Vectorize, false}};
    if (unroll_subtiles) {
        pst0.bindings.push_back({"pg_rxo", LoopAnnotation::Unroll, false});
        pst0.bindings.push_back({"pg_ryo", LoopAnnotation::Unroll, false});
    }

    StageScheduleSpec pst1;
    pst1.stage_index = 1;
    if (unroll_subtiles) {
        pst1.splits.push_back({px, "pg_ux_blk", "pg_ux_sub", eff_tn * eff_n, TailStrategy::GuardWithIf, false});
        pst1.splits.push_back({"pg_ux_sub", "pg_uxo", "pg_urxi", eff_n, TailStrategy::GuardWithIf, false});
        pst1.splits.push_back({py, "pg_uy_blk", "pg_uy_sub", eff_tm * eff_m, TailStrategy::GuardWithIf, false});
        pst1.splits.push_back({"pg_uy_sub", "pg_uyo", "pg_uryi", eff_m, TailStrategy::GuardWithIf, false});
        pst1.splits.push_back({rk, "pg_rro", "pg_rri", eff_k, TailStrategy::GuardWithIf, true});
        pst1.reorder_vars = {"pg_rri", "pg_urxi", "pg_uryi", "pg_uxo", "pg_uyo", "pg_rro",
                             "pg_ux_blk", "pg_uy_blk"};
    } else {
        pst1.splits.push_back({px, "pg_uxo", "pg_urxi", eff_n, TailStrategy::GuardWithIf, false});
        pst1.splits.push_back({py, "pg_uyo", "pg_uryi", eff_m, TailStrategy::GuardWithIf, false});
        pst1.splits.push_back({rk, "pg_rro", "pg_rri", eff_k, TailStrategy::GuardWithIf, true});
        pst1.reorder_vars = {"pg_rri", "pg_urxi", "pg_uryi", "pg_uxo", "pg_uyo", "pg_rro"};
    }
    for (const std::string &er : extra_rvars) {
        pst1.reorder_vars.push_back(er);
    }
    for (const std::string &ed : extra_pure_dims) {
        pst1.reorder_vars.push_back(ed);
    }
    pst1.use_atomic = true;
    pst1.bindings = {{"pg_rri", LoopAnnotation::Vectorize, true},
                     {"pg_urxi", LoopAnnotation::Vectorize, false},
                     {"pg_uryi", LoopAnnotation::Vectorize, false}};
    if (unroll_subtiles) {
        pst1.bindings.push_back({"pg_uxo", LoopAnnotation::Unroll, false});
        pst1.bindings.push_back({"pg_uyo", LoopAnnotation::Unroll, false});
    }
    return {std::move(pst0), std::move(pst1)};
}

bool attach_mma_accumulator(ScheduleTree &cand,
                            const FuncGraphInfo &dag,
                            const FuncNode &prod_node,
                            const StageAnalysis &upd_sa,
                            const FuncNode &epilogue,
                            const std::string &anchor_var,
                            const ComputeUnitSpec &unit,
                            int tile_k,
                            int tiles_n,
                            int tiles_m) {
    if (prod_node.root_bounds.size() < 2 || upd_sa.rvars.empty()) {
        return false;
    }
    if (!place_compute_at(cand, dag, prod_node.topo_index, epilogue.name, anchor_var,
                          MemoryType::Tile, /*hoist=*/false)) {
        return false;
    }
    std::vector<std::string> extra_pure_dims;
    for (size_t d = 2; d < prod_node.root_bounds.size(); ++d) {
        extra_pure_dims.push_back(prod_node.root_bounds[d].var);
    }
    std::vector<std::string> extra_rvars;
    for (size_t r = 1; r < upd_sa.rvars.size(); ++r) {
        extra_rvars.push_back(upd_sa.rvars[r].var);
    }
    const bool unroll_subtiles = (tiles_n > 1 || tiles_m > 1);
    auto [pst0, pst1] = synthesize_mma_stages(
        prod_node.root_bounds[0].var, prod_node.root_bounds[1].var,
        upd_sa.rvars[0].var, unit.tile_n, unit.tile_m, tile_k,
        extra_pure_dims, extra_rvars, unroll_subtiles, tiles_n, tiles_m);
    if (!set_stage_loops(cand, dag, prod_node.topo_index, std::move(pst0)) ||
        !set_stage_loops(cand, dag, prod_node.topo_index, std::move(pst1))) {
        return false;
    }
    if (unroll_subtiles) {
        if (FuncScheduleSpec *ps = cand.spec_at(prod_node.topo_index)) {
            const int eff_tiles_n = (std::max)(1, tiles_n);
            const int eff_tiles_m = (std::max)(1, tiles_m);
            ps->tile_x = (std::max)(1, unit.tile_n) * eff_tiles_n;
            ps->tile_y = (std::max)(1, unit.tile_m) * eff_tiles_m;
            ps->unroll_factor = eff_tiles_n * eff_tiles_m;
        }
    }
    return true;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
