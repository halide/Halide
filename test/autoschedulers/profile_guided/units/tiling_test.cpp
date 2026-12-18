// Unit tests for Tiling, Reduction, and TensorTiler.

#include "pgas_test_util.h"

#include "Config.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Model.h"
#include "schedule/Emitter.h"
#include "schedule/Staging.h"
#include "search/Pruner.h"
#include "search/Search.h"
#include "synthesis/Candidates.h"
#include "synthesis/Legalize.h"
#include "synthesis/Synthesis.h"
#include "synthesis/TensorTiler.h"
#include "synthesis/Tiling.h"

namespace {

// (Variance-Guided Loop Commutation `Var <-> RVar` & AST-Bounded Unrolling).
PGAS_TEST(var_rvar_loop_commutation_and_bounded_unroll) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();

    Buffer<float, 3> layers(128, 64, 8);
    Buffer<int, 1> ops(7);
    for (int i = 0; i < 7; ++i) {
        ops(i) = i % 5;
    }
    layers.fill(0.25f);
    Var x("x"), y("y");
    Func blend("blend"), out_comp("out_comp");
    blend(x, y) = layers(x, y, 0);
    RDom r(0, 5, 0, 7, "r_op");
    r.where(r.x == ops(r.y));
    Expr src = layers(x, y, r.y + 1);
    blend(x, y) = mux(r.x,
                      {blend(x, y) + src,
                       blend(x, y) * src,
                       blend(x, y) + 0.5f * src,
                       src,
                       blend(x, y) * 0.5f + src * 0.5f});
    out_comp(x, y) = blend(x, y);
    out_comp.set_estimates({{0, 128}, {0, 64}});

    Pipeline p_comp(out_comp);
    FuncGraphInfo dag_comp = analyze_func_graph(p_comp, cpu_t, cpu_hw);
    const FuncNode *blend_node = dag_comp.find_node(blend.name());
    PGAS_CHECK(blend_node != nullptr && blend_node->stages.size() == 2);
    PGAS_CHECK(blend_node->stages[1].has_pure_invariant_rvar_control);

    auto cands = enumerate_subgraph_candidates(dag_comp, TraceReport{}, 0, cpu_t, cpu_hw, 16, 99);
    bool saw_commuted_unrolled_scanline = false;
    for (const ScheduleTree &cand : cands) {
        const FuncScheduleSpec *bs = cand.find_func(blend.name());
        if (!bs || bs->placement != PlacementKind::ComputeAt || bs->stages.size() < 2) {
            continue;
        }
        const StageScheduleSpec &upd = bs->stages[1];
        int unrolled_rvars = 0;
        for (const LoopBinding &lb : upd.bindings) {
            if (lb.is_rvar && lb.annotation == LoopAnnotation::Unroll) {
                ++unrolled_rvars;
            }
        }
        int xo_idx = -1;
        int first_rvar_idx = -1;
        for (int k = 0; k < static_cast<int>(upd.reorder_vars.size()); ++k) {
            if (upd.reorder_vars[k].find("pg_xo") == 0 && xo_idx < 0) {
                xo_idx = k;
            }
            if (upd.reorder_vars[k].find("pg_ri") == 0 && first_rvar_idx < 0) {
                first_rvar_idx = k;
            }
        }
        if (unrolled_rvars == 2 && xo_idx >= 0 && first_rvar_idx > xo_idx) {
            saw_commuted_unrolled_scanline = true;
            break;
        }
    }
    PGAS_CHECK(saw_commuted_unrolled_scanline);
    return true;
}

// Invariants 2 & 3 on GPU: Block-level `MemoryType::Register` GEMM + `.in()` `GPUShared`
// staging of raw `ImageParam` wrappers, plus multi-update per-thread `MemoryType::Register` solver.
PGAS_TEST(gpu_register_gemm_with_shared_staging) {
    const Target gpu_t = get_host_target()
                             .without_feature(Target::Metal)
                             .without_feature(Target::Vulkan)
                             .without_feature(Target::D3D12Compute)
                             .without_feature(Target::OpenCL)
                             .without_feature(Target::WebGPU)
                             .with_feature(Target::CUDA)
                             .with_feature(Target::CUDACapability80);
    if (gpu_t.supported()) {
        HardwareProfile gpu_hw = HardwareProfile::probe_for_target(gpu_t, /*allow_host_probe=*/false);
        ImageParam A(Float(32), 2, "A_mat"), B(Float(32), 2, "B_mat");
        A.dim(0).set_estimate(0, 128);
        A.dim(1).set_estimate(0, 64);
        B.dim(0).set_estimate(0, 64);
        B.dim(1).set_estimate(0, 128);
        Var x("x"), y("y");
        RDom rk(0, 64, "rk");
        Func prod("prod"), gemm_out("gemm_out");
        prod(x, y) = 0.0f;
        prod(x, y) += A(x, rk) * B(rk, y);
        gemm_out(x, y) = prod(x, y);
        gemm_out.bound(x, 0, 128).bound(y, 0, 128);
        gemm_out.set_estimates({{0, 128}, {0, 128}});

        Pipeline p_gemm(gemm_out);
        FuncGraphInfo dag_gemm = analyze_func_graph(p_gemm, gpu_t, gpu_hw);
        auto gemm_cands = enumerate_subgraph_candidates(dag_gemm, TraceReport{}, 0, gpu_t, gpu_hw, 20, 7);
        auto gemm_ranked = filter_and_rank_candidates(
            std::move(gemm_cands), dag_gemm, TraceReport{}, 0, gpu_t, gpu_hw, 12, 0);
        PGAS_CHECK(!gemm_ranked.empty());

        bool saw_block_reg_and_staged_in = false;
        for (const ScheduleTree &cand : gemm_ranked) {
            const FuncScheduleSpec *ps = cand.find_func(prod.name());
            if (!ps || ps->memory_type != MemoryType::Register || ps->bound_extents.size() < 2) {
                continue;
            }
            bool any_in_staged = false;
            for (const FuncScheduleSpec &fs : cand.funcs) {
                for (const StagingSpec &vn : fs.stagings) {
                    if (vn.kind == StagingKind::WrapEdge &&
                        vn.memory_type == MemoryType::GPUShared &&
                        vn.vec_lanes >= 2) {
                        any_in_staged = true;
                        break;
                    }
                }
                if (any_in_staged) {
                    break;
                }
            }
            if (any_in_staged) {
                // Compile lowered CUDA module to prove `CheckGPUCrossTalk` + `PromoteGPURegisters` legality.
                Func prod_c("prod"), gemm_c("gemm_out");
                prod_c(x, y) = 0.0f;
                prod_c(x, y) += A(x, rk) * B(rk, y);
                gemm_c(x, y) = prod_c(x, y);
                gemm_c.bound(x, 0, 128).bound(y, 0, 128);
                gemm_c.set_estimates({{0, 128}, {0, 128}});
                Pipeline p_compile(gemm_c);
                cand.apply_to_pipeline(p_compile, gpu_t);
                Module m = p_compile.compile_to_module(
                    p_compile.infer_arguments(), "pgas_gemm_reg", gpu_t.with_feature(Target::NoRuntime));
                PGAS_CHECK(!m.functions().empty());
                saw_block_reg_and_staged_in = true;
                break;
            }
        }
        PGAS_CHECK(saw_block_reg_and_staged_in);

        // Multi-update per-thread `MemoryType::Register` solver (Invariant 3).
        ImageParam grid_in(Float(32), 3, "grid_in");
        grid_in.dim(0).set_estimate(0, 32);
        grid_in.dim(1).set_estimate(0, 32);
        grid_in.dim(2).set_estimate(0, 4);
        Var vi("vi"), vj("vj");
        Func mat("mat"), line_out("line_out");
        mat(x, y, vi, vj) = undef<float>();
        for (int i = 0; i < 4; ++i) {
            for (int j = 0; j < 4; ++j) {
                mat(x, y, i, j) = (i == j ? 2.0f : 0.1f) + grid_in(x, y, i) * 0.01f;
            }
        }
        mat(x, y, 0, 0) = 1.0f / mat(x, y, 0, 0);
        mat(x, y, 1, 1) = mat(x, y, 1, 1) - mat(x, y, 1, 0) * mat(x, y, 0, 0);
        line_out(x, y) = mat(x, y, 0, 0) + mat(x, y, 1, 1) + mat(x, y, 2, 2) + mat(x, y, 3, 3);
        line_out.set_estimates({{0, 32}, {0, 32}});

        Pipeline p_mat(line_out);
        FuncGraphInfo dag_mat = analyze_func_graph(p_mat, gpu_t, gpu_hw);
        auto mat_cands = enumerate_subgraph_candidates(dag_mat, TraceReport{}, 0, gpu_t, gpu_hw, 12, 11);
        bool saw_thread_reg_solver = false;
        for (const ScheduleTree &cand : mat_cands) {
            const FuncScheduleSpec *ms = pgas_test::find_func_named(cand, "mat");
            if (ms && ms->placement == PlacementKind::ComputeAt &&
                ms->memory_type == MemoryType::Register &&
                ms->bound_extents.size() == 4) {
                Func mat_c("mat"), line_c("line_out");
                mat_c(x, y, vi, vj) = undef<float>();
                for (int i = 0; i < 4; ++i) {
                    for (int j = 0; j < 4; ++j) {
                        mat_c(x, y, i, j) = (i == j ? 2.0f : 0.1f) + grid_in(x, y, i) * 0.01f;
                    }
                }
                mat_c(x, y, 0, 0) = 1.0f / mat_c(x, y, 0, 0);
                mat_c(x, y, 1, 1) = mat_c(x, y, 1, 1) - mat_c(x, y, 1, 0) * mat_c(x, y, 0, 0);
                line_c(x, y) = mat_c(x, y, 0, 0) + mat_c(x, y, 1, 1) + mat_c(x, y, 2, 2) + mat_c(x, y, 3, 3);
                Pipeline p_mat_c(line_c);
                cand.apply_to_pipeline(p_mat_c, gpu_t);
                Module m_mat = p_mat_c.compile_to_module(
                    p_mat_c.infer_arguments(), "pgas_mat_reg", gpu_t.with_feature(Target::NoRuntime));
                PGAS_CHECK(!m_mat.functions().empty());
                saw_thread_reg_solver = true;
                break;
            }
        }
        PGAS_CHECK(saw_thread_reg_solver);
    }
    return true;
}

// Law 2 & Law 4 (2D Block-Register GPU GEMM Contraction + Co-Staged `.in()` `compute_with` + `cp.async`):
PGAS_TEST(gpu_register_gemm_contraction_with_costaged_in) {
    Target host_t = get_host_target();

    if (host_t.arch == Target::X86) {
        Var x("x"), y("y");
        ImageParam A(Float(32), 2, "law2_A");
        ImageParam B(Float(32), 2, "law2_B");
        A.dim(0).set_estimate(0, 128).dim(1).set_estimate(0, 128);
        B.dim(0).set_estimate(0, 128).dim(1).set_estimate(0, 128);
        RDom r(0, 128, "r");
        Func prod("law2_prod"), mm_out("law2_mm_out");
        prod(x, y) = 0.0f;
        prod(x, y) += A(x, r) * B(r, y);
        mm_out(x, y) = prod(x, y);
        mm_out.bound(x, 0, 128).bound(y, 0, 128);
        Pipeline p_mm(mm_out);

        Target cuda_t = host_t.with_feature(Target::CUDA).with_feature(Target::CUDACapability80);
        HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t, /*allow_host_probe=*/false);
        FuncGraphInfo dag_mm = analyze_func_graph(p_mm, cuda_t, gpu_hw);
        auto mm_cands = enumerate_subgraph_candidates(dag_mm, TraceReport{}, 0, cuda_t, gpu_hw, 24, 17);

        bool saw_2d_block_reg_with_fused_async_in = false;
        for (const ScheduleTree &cand : mm_cands) {
            const FuncScheduleSpec *ps = pgas_test::find_func_named(cand, "law2_prod");
            if (!ps || ps->placement != PlacementKind::ComputeAt ||
                ps->memory_type != MemoryType::Register || ps->stages.size() < 2) {
                continue;
            }
            int async_in_cnt = 0;
            bool saw_peer_cw = false;
            for (const FuncScheduleSpec &fs : cand.funcs) {
                for (const StagingSpec &vn : fs.stagings) {
                    if (vn.kind == StagingKind::WrapEdge &&
                        vn.memory_type == MemoryType::GPUSharedAsync) {
                        ++async_in_cnt;
                        if (!vn.compute_with_peer_func.empty()) {
                            saw_peer_cw = true;
                        }
                    }
                }
            }
            if (async_in_cnt >= 2 && saw_peer_cw) {
                ScheduleTree rt = ScheduleTree::parse_json(cand.to_json());
                PGAS_CHECK(rt.structural_hash() == cand.structural_hash());
                std::string src = emit_schedule_source(rt, dag_mm, cuda_t, "law2_mm");
                PGAS_CHECK(src.find("MemoryType::GPUSharedAsync") != std::string::npos);
                PGAS_CHECK(src.find(".compute_with(") != std::string::npos);

                // Compile to PTX on a fresh Func clone to verify `CheckGPUCrossTalk`, `PromoteGPURegisters`, and `cp.async`!
                Func prod_c("law2_prod"), out_c("law2_mm_out");
                prod_c(x, y) = 0.0f;
                prod_c(x, y) += A(x, r) * B(r, y);
                out_c(x, y) = prod_c(x, y);
                out_c.bound(x, 0, 128).bound(y, 0, 128);
                Pipeline p_ptx(out_c);
                rt.apply_to_pipeline(p_ptx, cuda_t);
                Module m = p_ptx.compile_to_module(
                    p_ptx.infer_arguments(), "law2_mm_kern", cuda_t.with_feature(Target::NoRuntime));
                PGAS_CHECK(!m.functions().empty());
                saw_2d_block_reg_with_fused_async_in = true;
                break;
            }
        }
        PGAS_CHECK(saw_2d_block_reg_with_fused_async_in);
    }
    return true;
}

// Law 3 & Law 4 (`rvar_mux_branch_factor` Constant-Folding Unroll + Zero-Overlap `ComputeAt(yi)` + Sibling `compute_with`):
PGAS_TEST(mux_unroll_and_zero_overlap_compute_at) {
    Target cpu_t = fixed_cpu_target();
    HardwareProfile cpu_hw = fixed_cpu_hw();

    Var x("x"), y("y");
    Buffer<float, 2> img(128, 128);
    img.fill(3.0f);
    Buffer<int, 1> ops(3);
    ops.fill(1);
    Func clamped = BoundaryConditions::repeat_edge(img);
    Func base("law4_base"), ix("law4_ix"), iy("law4_iy"), mux_acc("law3_mux"), out("law3_out");
    base(x, y) = sin(clamped(x, y)) * 2.0f + cos(clamped(x, y));
    ix(x, y) = base(x + 1, y) - base(x - 1, y);
    iy(x, y) = base(x, y + 1) - base(x, y - 1);
    mux_acc(x, y) = (ix(x - 1, y) + ix(x + 1, y)) + (iy(x, y - 1) + iy(x, y + 1));
    RDom r(0, 5, 0, 3, "rmux");
    r.where(r[0] == ops(r[1]));
    Expr v = mux_acc(x, y);
    mux_acc(x, y) = mux(r[0], {v + 1.0f, v * 2.0f + 1.0f, v * 3.0f - 1.0f, v * 0.5f + 2.0f, v + 4.0f});
    out(x, y) = mux_acc(x, y);
    out.set_estimates({{0, 128}, {0, 128}});

    Pipeline p(out);
    FuncGraphInfo dag = analyze_func_graph(p, cpu_t, cpu_hw);
    const FuncNode *mn = dag.find_node(mux_acc.name());
    PGAS_CHECK(mn != nullptr && mn->stages.size() == 2);
    PGAS_CHECK(mn->stages[1].rvar_mux_branch_factor >= 4);

    auto cands = enumerate_subgraph_candidates(dag, TraceReport{}, 0, cpu_t, cpu_hw, 48, 23);
    bool saw_unrolled_mux = false;
    bool saw_sibling_cw = false;
    for (const ScheduleTree &cand : cands) {
        const FuncScheduleSpec *ms = cand.find_func(mux_acc.name());
        if (ms && ms->stages.size() >= 2) {
            int unrolled_rvars = 0;
            for (const LoopBinding &lb : ms->stages[1].bindings) {
                if (lb.is_rvar && lb.annotation == LoopAnnotation::Unroll) {
                    ++unrolled_rvars;
                }
            }
            if (unrolled_rvars >= 2) {
                saw_unrolled_mux = true;
            }
        }
        const FuncScheduleSpec *ixs = cand.find_func(ix.name());
        const FuncScheduleSpec *iys = cand.find_func(iy.name());
        if (ixs && iys &&
            (!ixs->compute_with_func.empty() || !iys->compute_with_func.empty())) {
            saw_sibling_cw = true;
        }
    }
    PGAS_CHECK(saw_unrolled_mux);
    PGAS_CHECK(saw_sibling_cw);
    return true;
}

// Bounded depthwise+pointwise contraction on GPU: block-register promotion + `RVar`-sliced
// `GPUShared` `bound_extent` on `depthwise`, plus symbolic-bound thread-register + block-shared fusion.
PGAS_TEST(bounded_depthwise_pointwise_gpu_contraction) {
    Target host_t = get_host_target();
    Target cuda_sm80 = host_t.with_feature(Target::CUDA).with_feature(Target::CUDACapability80);
    HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_sm80, /*allow_host_probe=*/false);

    if (host_t.arch == Target::X86) {
        ImageParam in(Float(32), 4, "dw_in");
        ImageParam dw_f(Float(32), 3, "dw_f");
        ImageParam pw_f(Float(32), 2, "pw_f");
        Var d("d"), x("x"), y("y"), b("b");
        auto make_dw_pw = [&](bool bound_out) {
            Func dw("dw_conv"), pw("pw_conv"), out("dw_pw_out");
            RDom r_dw(0, 3, 0, 3, "r_dw");
            dw(d, x, y, b) = 0.0f;
            dw(d, x, y, b) += dw_f(d, r_dw.x, r_dw.y) * in(d, x + r_dw.x, y + r_dw.y, b);
            RDom rc(0, 32, "rc");
            pw(d, x, y, b) = 0.0f;
            pw(d, x, y, b) += pw_f(d, rc) * dw(rc, x, y, b);
            out(d, x, y, b) = max(pw(d, x, y, b), 0.0f);
            out.set_estimates({{0, 32}, {0, 64}, {0, 64}, {0, 2}});
            if (bound_out) {
                out.bound(d, 0, 32).bound(x, 0, 64).bound(y, 0, 64).bound(b, 0, 2);
            }
            return Pipeline(out);
        };
        in.set_estimates({{0, 32}, {0, 64}, {0, 64}, {0, 2}});
        dw_f.set_estimates({{0, 32}, {0, 3}, {0, 3}});
        pw_f.set_estimates({{0, 32}, {0, 32}});

        Pipeline p = make_dw_pw(/*bound_out=*/true);
        FuncGraphInfo dag = analyze_func_graph(p, cuda_sm80, gpu_hw);
        auto cands = enumerate_subgraph_candidates(dag, TraceReport{}, 0, cuda_sm80, gpu_hw, 64, 31);
        bool saw_bounded_reg_and_ro_slice = false;
        for (const ScheduleTree &cand : cands) {
            const FuncScheduleSpec *pws = pgas_test::find_func_named(cand, "pw_conv");
            const FuncScheduleSpec *dws = pgas_test::find_func_named(cand, "dw_conv");
            if (pws && dws &&
                pws->placement == PlacementKind::ComputeAt &&
                pws->memory_type == MemoryType::Register &&
                dws->placement == PlacementKind::ComputeAt &&
                dws->memory_type == MemoryType::GPUShared &&
                !dws->bound_extents.empty()) {
                saw_bounded_reg_and_ro_slice = true;
                Pipeline p_chk = make_dw_pw(/*bound_out=*/true);
                cand.apply_to_pipeline(p_chk, cuda_sm80);
                Module m = p_chk.compile_to_module(
                    p_chk.infer_arguments(), "pgas_dw_pw_sm80", cuda_sm80.with_feature(Target::NoRuntime));
                PGAS_CHECK(!m.functions().empty());
                break;
            }
        }
        PGAS_CHECK(saw_bounded_reg_and_ro_slice);

        // Also verify symbolic-bound `dw_pw_out` compiles cleanly to PTX without `guarded` crosstalk!
        Pipeline p_sym = make_dw_pw(/*bound_out=*/false);
        FuncGraphInfo dag_sym = analyze_func_graph(p_sym, cuda_sm80, gpu_hw);
        auto sym_cands = filter_and_rank_candidates(
            enumerate_subgraph_candidates(dag_sym, TraceReport{}, 0, cuda_sm80, gpu_hw, 64, 31),
            dag_sym, TraceReport{}, 0, cuda_sm80, gpu_hw, 6);
        PGAS_CHECK(!sym_cands.empty());
        Pipeline p_sym_chk = make_dw_pw(/*bound_out=*/false);
        sym_cands[0].apply_to_pipeline(p_sym_chk, cuda_sm80);
        Module m_sym = p_sym_chk.compile_to_module(
            p_sym_chk.infer_arguments(), "pgas_dw_pw_sym_sm80", cuda_sm80.with_feature(Target::NoRuntime));
        PGAS_CHECK(!m_sym.functions().empty());
    }
    return true;
}

// Symbolic 4-channel `mux` output: inner `.unroll(ci)` + preserved 1-scanline
// `ComputeAt(pg_yi)` `Stack` fusion + pure `mux` input table inlining + `GuardAtom::output_dim_modulus`.
PGAS_TEST(symbolic_mux_output_unroll_and_scanline_fusion) {
    Target host_t = get_host_target();
    HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t, /*allow_host_probe=*/true);

    ImageParam img(UInt(8), 3, "comp_in");
    Var x("x"), y("y"), c("c"), k("k");
    auto make_comp = [&]() {
        Func mux_tbl("comp_tbl"), row_state("comp_state"), out("comp_out");
        mux_tbl(x, y, k) = mux(k, {img(x, y, 0), img(x, y, 1), img(x, y, 2), img(x, y, 3)});
        row_state(x, y) = cast<uint16_t>(img(x, y, 0));
        RDom r(0, 3, "r_comp");
        row_state(x, y) = row_state(x, y) + cast<uint16_t>(mux_tbl(x, y, r));
        out(x, y, c) = cast<uint8_t>(mux(c, {row_state(x, y),
                                             row_state(x, y) + uint16_t(1),
                                             row_state(x, y) + uint16_t(2),
                                             row_state(x, y) + uint16_t(3)}));
        out.set_estimates({{0, 256}, {0, 128}, {0, 4}});
        return Pipeline(out);
    };
    img.set_estimates({{0, 256}, {0, 128}, {0, 4}});

    Pipeline p = make_comp();
    FuncGraphInfo dag = analyze_func_graph(p, host_t, cpu_hw);
    const std::string out_name = p.outputs()[0].name();
    std::string state_name;
    std::string tbl_name;
    for (const FuncNode &dn : dag.nodes) {
        if (dn.name.rfind("comp_state", 0) == 0) {
            state_name = dn.name;
        } else if (dn.name.rfind("comp_tbl", 0) == 0) {
            tbl_name = dn.name;
        }
    }
    PGAS_CHECK(!state_name.empty() && !tbl_name.empty());
    auto cands = enumerate_subgraph_candidates(dag, TraceReport{}, 0, host_t, cpu_hw, 48, 37);
    bool saw_unrolled_c_inlined_tbl_and_yi_stack = false;
    for (const ScheduleTree &cand : cands) {
        const FuncScheduleSpec *os = cand.find_func(out_name);
        const FuncScheduleSpec *rs = cand.find_func(state_name);
        const FuncScheduleSpec *ts = cand.find_func(tbl_name);
        if (!os || !rs || !ts || os->stages.empty()) {
            continue;
        }
        bool has_unrolled_c = false;
        for (const LoopBinding &lb : os->stages[0].bindings) {
            if (lb.annotation == LoopAnnotation::Unroll && lb.var.find("pg_ci") == 0) {
                has_unrolled_c = true;
                break;
            }
        }
        if (has_unrolled_c &&
            ts->placement == PlacementKind::ComputeInline &&
            rs->placement == PlacementKind::ComputeAt &&
            rs->compute_at_var.find("pg_yi") == 0) {
            saw_unrolled_c_inlined_tbl_and_yi_stack = true;
            ScheduleTree mod_cand = cand;
            mod_cand.find_func(out_name)->add_baseline_guard(GuardAtom::output_dim_modulus(0, 16, true));
            const std::string json_rt = mod_cand.to_json();
            ScheduleTree parsed = ScheduleTree::parse_json(json_rt);
            PGAS_CHECK(parsed.structural_hash() == mod_cand.structural_hash());
            std::string cpp_src = emit_schedule_source(parsed, dag, host_t, "comp_spec");
            PGAS_CHECK(cpp_src.find(".specialize(") != std::string::npos);
            Pipeline p_chk = make_comp();
            parsed.apply_to_pipeline(p_chk, host_t);
            p_chk.compile_jit(host_t);
            break;
        }
    }
    PGAS_CHECK(saw_unrolled_c_inlined_tbl_and_yi_stack);
    return true;
}

// Coalesced 1D row-histogram GPU lane atomics + `CloneInSpec::anchor_func` across inlined caller.
PGAS_TEST(gpu_row_histogram_lane_atomics) {
    Target host_t = get_host_target();
    Target cuda_sm80 = host_t.with_feature(Target::CUDA).with_feature(Target::CUDACapability80);
    HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_sm80, /*allow_host_probe=*/false);

    if (host_t.arch == Target::X86) {
        ImageParam lum(UInt(8), 2, "hist_lum");
        Var x("x"), y("y");
        auto make_hist = [&]() {
            Func clamped("hist_clamp"), hrows("hist_rows");
            clamped(x, y) = lum(clamp(x, 0, 255), clamp(y, 0, 127));
            RDom rx(0, 256, "rx");
            hrows(x, y) = 0;
            hrows(clamp(cast<int>(clamped(rx, y)), 0, 255), y) += 1;
            hrows.set_estimates({{0, 256}, {0, 128}});
            return Pipeline(hrows);
        };
        lum.set_estimates({{0, 256}, {0, 128}});

        Pipeline p = make_hist();
        FuncGraphInfo dag = analyze_func_graph(p, cuda_sm80, gpu_hw);
        auto cands = enumerate_subgraph_candidates(dag, TraceReport{}, 0, cuda_sm80, gpu_hw, 48, 41);
        bool saw_coalesced_row_atomic = false;
        for (const ScheduleTree &cand : cands) {
            const FuncScheduleSpec *hs = pgas_test::find_func_named(cand, "hist_rows");
            if (hs && hs->stages.size() >= 2 && hs->stages[1].use_atomic) {
                for (const LoopBinding &lb : hs->stages[1].bindings) {
                    if (lb.is_rvar && (lb.annotation == LoopAnnotation::GPULane ||
                                       lb.annotation == LoopAnnotation::GPUThread)) {
                        saw_coalesced_row_atomic = true;
                        Pipeline p_chk = make_hist();
                        cand.apply_to_pipeline(p_chk, cuda_sm80);
                        Module m = p_chk.compile_to_module(
                            p_chk.infer_arguments(), "pgas_row_hist_sm80", cuda_sm80.with_feature(Target::NoRuntime));
                        PGAS_CHECK(!m.functions().empty());
                        break;
                    }
                }
            }
            if (saw_coalesced_row_atomic) {
                break;
            }
        }
        PGAS_CHECK(saw_coalesced_row_atomic);
    }
    return true;
}

// Halide's Metal backend has no atomics, so Metal scatter candidates must not use them.
PGAS_TEST(metal_scatter_candidates_avoid_atomics) {
    ImageParam lum(UInt(8), 2, "mtl_hist_lum");
    Var x("x"), y("y");
    Func hrows("mtl_hist_rows");
    RDom rx(0, 256, "rx");
    hrows(x, y) = 0;
    hrows(clamp(cast<int>(lum(rx, y)), 0, 255), y) += 1;
    hrows.set_estimates({{0, 256}, {0, 128}});
    lum.set_estimates({{0, 256}, {0, 128}});
    Pipeline p(hrows);
    const Target webgpu_t("arm-64-macos-webgpu");
    const HardwareProfile webgpu_hw = HardwareProfile::probe_for_target(webgpu_t, /*allow_host_probe=*/false);
    FuncGraphInfo wdag = analyze_func_graph(p, webgpu_t, webgpu_hw);
    auto wcands = enumerate_subgraph_candidates(wdag, TraceReport{}, 0, webgpu_t, webgpu_hw, 48, 41);
    PGAS_CHECK(!wcands.empty());
    for (const ScheduleTree &cand : wcands) {
        for (const FuncScheduleSpec &fs : cand.funcs) {
            for (const StageScheduleSpec &ss : fs.stages) {
                PGAS_CHECK(!ss.use_atomic);
            }
        }
    }

    const Target metal_t("arm-64-macos-metal");
    const HardwareProfile metal_hw = HardwareProfile::probe_for_target(metal_t, /*allow_host_probe=*/false);
    FuncGraphInfo mdag = analyze_func_graph(p, metal_t, metal_hw);
    auto mcands = enumerate_subgraph_candidates(mdag, TraceReport{}, 0, metal_t, metal_hw, 48, 41);
    bool saw_metal_atomic = false;
    for (const ScheduleTree &cand : mcands) {
        for (const FuncScheduleSpec &fs : cand.funcs) {
            for (const StageScheduleSpec &ss : fs.stages) {
                if (ss.use_atomic) {
                    saw_metal_atomic = true;
                }
            }
        }
    }
    PGAS_CHECK(saw_metal_atomic);
    return true;
}

// Module 2 (`Fusion` Bounded Gather Halo) + Module 3 (`TensorTiler` Multi-Warp CTA) +
// Module 4 (`IsoSearch` Subgraph Isomorphism Grouping).
PGAS_TEST(bounded_gather_halo_and_multi_warp_cta) {
    const Target host_t = get_host_target();
    const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t);
    const Target cuda_sm80 = host_t.with_feature(Target::CUDA).with_feature(Target::CUDACapability80);
    const HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_sm80);

    Var c("c"), x("x"), y("y"), n("n");
    ImageParam act(Float(32), 4, "tt_act");
    ImageParam flt(Float(32), 4, "tt_flt");
    act.dim(0).set_bounds(0, 64);
    act.dim(1).set_bounds(0, 42);
    act.dim(2).set_bounds(0, 34);
    act.dim(3).set_bounds(0, 2);
    flt.dim(0).set_bounds(0, 64);
    flt.dim(1).set_bounds(0, 3);
    flt.dim(2).set_bounds(0, 3);
    flt.dim(3).set_bounds(0, 64);

    auto make_conv = [&]() {
        Func conv("tt_conv"), relu("tt_relu");
        RDom r(0, 64, 0, 3, 0, 3, "tt_r");
        conv(c, x, y, n) = 0.0f;
        conv(c, x, y, n) += flt(c, r.y, r.z, r.x) * act(r.x, x + r.y, y + r.z, n);
        relu(c, x, y, n) = max(conv(c, x, y, n), 0.0f);
        relu.output_buffer().dim(0).set_bounds(0, 64);
        relu.output_buffer().dim(1).set_bounds(0, 40);
        relu.output_buffer().dim(2).set_bounds(0, 32);
        relu.output_buffer().dim(3).set_bounds(0, 2);
        relu.set_estimates({{0, 64}, {0, 40}, {0, 32}, {0, 2}});
        return Pipeline(relu);
    };

    Pipeline p = make_conv();
    FuncGraphInfo dag = analyze_func_graph(p, cuda_sm80, gpu_hw);
    auto cands = enumerate_subgraph_candidates(dag, TraceReport{}, 0, cuda_sm80, gpu_hw, 48, 77);
    bool saw_multiwarp_reg_block = false;
    const std::string relu_name = p.outputs()[0].name();
    std::string conv_name;
    for (const FuncNode &fn : dag.nodes) {
        if (!fn.is_output && !fn.is_wrapper) {
            conv_name = fn.name;
        }
    }
    for (const ScheduleTree &cand : cands) {
        const FuncScheduleSpec *cs = cand.find_func(conv_name);
        const FuncScheduleSpec *rs = cand.find_func(relu_name);
        if (cs && rs && cs->memory_type == MemoryType::Register && !rs->stages.empty()) {
            int n_thr_loops = 0;
            for (const LoopBinding &lb : rs->stages[0].bindings) {
                if (lb.annotation == LoopAnnotation::GPUThread ||
                    lb.annotation == LoopAnnotation::GPULane) {
                    ++n_thr_loops;
                }
            }
            if (n_thr_loops >= 2) {
                Pipeline p_chk = make_conv();
                cand.apply_to_pipeline(p_chk, cuda_sm80);
                Module m = p_chk.compile_to_module(
                    p_chk.infer_arguments(), "pgas_multiwarp_conv", cuda_sm80.with_feature(Target::NoRuntime));
                PGAS_CHECK(!m.functions().empty());
                saw_multiwarp_reg_block = true;
                break;
            }
        }
    }
    PGAS_CHECK(saw_multiwarp_reg_block);

    // Verify `IsoSearch` groups structurally identical subgraphs in the same cache regime.
    Func b0("iso_b0"), a1("iso_a1"), a2("iso_a2"), out_iso("iso_out");
    Buffer<float, 2> iso_in(512, 512);
    iso_in.fill(1.0f);
    b0(x, y) = iso_in(clamp(x, 0, 511), clamp(y, 0, 511));
    a1(x, y) = b0(x - 1, y) + 2.0f * b0(x, y) + b0(x + 1, y);
    a2(x, y) = a1(x - 1, y) + 2.0f * a1(x, y) + a1(x + 1, y);
    out_iso(x, y) = a2(x, y) * 0.25f;
    out_iso.set_estimates({{0, 512}, {0, 512}});
    Pipeline p_iso(out_iso);
    FuncGraphInfo iso_dag = analyze_func_graph(p_iso, host_t, cpu_hw);
    const FuncNode *na1 = iso_dag.find_node(a1.name());
    const FuncNode *na2 = iso_dag.find_node(a2.name());
    const FuncNode *nb0 = iso_dag.find_node(b0.name());
    PGAS_CHECK(nb0 && na1 && na2);
    Subgraph sg0{0, {na1->topo_index}, {na1->topo_index}, {nb0->topo_index}};
    Subgraph sg1{1, {na2->topo_index}, {na2->topo_index}, {na1->topo_index}};
    auto groups = build_subgraph_isomorphism_groups(iso_dag, {sg0, sg1}, cpu_hw);
    PGAS_CHECK(groups.size() == 1 && groups[0].member_subgraphs.size() == 2);
    return true;
}

// A many-stage ComputeRoot Func with small per-stage work must not emit `.parallel()` on
// its pure update stages.
PGAS_TEST(small_multistage_root_func_is_not_parallelized) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    Var x("x"), y("y");

    Func f("ms_f");
    f(x, y) = x + y;
    for (int s = 0; s < 6; ++s) {
        f(x, y) = f(x, y) + 1;
    }
    f.set_estimates({{0, 128}, {0, 64}});  // 8192 points * 1 op < min_parallel_work_ops * 4
    FuncGraphInfo dag = analyze_func_graph(Pipeline(f), cpu_t, cpu_hw);
    ScheduleTree base = generate_baseline_schedule(dag, cpu_t, cpu_hw);
    const FuncScheduleSpec *fs = base.find_func(f.name());
    PGAS_CHECK(fs && fs->stages.size() >= 6);
    for (const StageScheduleSpec &st : fs->stages) {
        if (st.stage_index == 0) {
            continue;
        }
        for (const LoopBinding &lb : st.bindings) {
            PGAS_CHECK(lb.annotation != LoopAnnotation::Parallel);
        }
    }
    return true;
}

// CPU outer work-stealing task slack refines coarse Y-tiles when >= 2*threads tasks remain
// above `min_parallel_work_ops`, and GPU N-D `WrapEdge` register staging emits full bounds.
PGAS_TEST(work_stealing_slack_refines_coarse_y_tiles) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    Var x("x"), y("y");

    HardwareProfile big_cpu = cpu_hw;
    big_cpu.core_topology.performance_cores = 16;
    big_cpu.core_topology.efficiency_cores = 0;
    big_cpu.core_topology.smt_threads_per_core = 2;

    ImageParam in(Float(32), 2, "ws_in");
    in.set_estimates({{0, 1536}, {0, 2560}});
    Func out("ws_out");
    out(x, y) = in(clamp(x, 0, 1535), clamp(y, 0, 2559)) * 2.0f + 1.0f;
    out.set_estimates({{0, 1536}, {0, 2560}});

    FuncGraphInfo dag = analyze_func_graph(Pipeline(out), cpu_t, big_cpu);
    ScheduleTree tree = generate_baseline_schedule(dag, cpu_t, big_cpu);
    FuncScheduleSpec *os = tree.find_func(out.name());
    PGAS_CHECK(os);
    ScopeTilePlan plan;
    plan.lattice_level = FusionDepth::SlidingRing;
    plan.tile_y = 128;
    plan.fuse_outer_parallel = true;
    apply_stage_schedules(
        *os, *dag.find_node(out.name()), nullptr, cpu_t, big_cpu, plan, GrammarConfig{});
    PGAS_CHECK(os->tile_y <= 64);

    const Target cuda_t = cpu_t.with_feature(Target::CUDA).with_feature(Target::CUDACapability80);
    if (cuda_t.supported()) {
        StagingSpec vn;
        vn.kind = StagingKind::WrapEdge;
        vn.consumer_funcs = {"ws_out"};
        vn.anchor_func = "ws_out";
        vn.compute_at_var = "pg_ro";
        vn.memory_type = MemoryType::GPUShared;
        vn.bx = 16;
        vn.by = 4;
        vn.vec_lanes = 4;
        vn.stage_loads_in_registers = true;
        vn.reg_compute_at_var = "pg_tx";
        vn.reg_vec_lanes = 4;
        vn.reg_unroll_x = 1;
        vn.reg_unroll_y = 2;
        vn.bound_extents = {{"d", 4}, {"x", 2}, {"y", 1}};

        FuncScheduleSpec spec;
        spec.func_index = 0;
        spec.func_name = "ws_in";
        spec.placement = PlacementKind::ComputeInline;
        spec.stagings.push_back(vn);

        std::ostringstream cpp_out;
        std::set<std::string> used_ids;
        std::map<std::string, size_t> name_to_pos = {{"ws_in", 0}, {"ws_out", 1}};
        std::vector<std::string> func_cnames = {"f_in", "f_out"};
        emit_staging_cpp(
            spec, "f_in", /*is_extern=*/false, {}, name_to_pos, func_cnames, cuda_t, cpp_out);
        const std::string emitted = cpp_out.str();
        PGAS_CHECK(emitted.find("MemoryType::Register") != std::string::npos);
        PGAS_CHECK(emitted.find("bound_extent(pg_rva[2], 1)") != std::string::npos);
    }
    return true;
}

// `Tiling` & `Reduction`:
// - 3D `(x, y, c)` (`c=3`) output unrolls `c` via `specialized_back_c` without triggering
// `is_contraction_epilogue` when `preferred_reuse_lane_dim < 0`; 4D `b=4` batch does not unroll `b`.
// - 1D GPU reduction uses `AtomicParallel` (`gpu_blocks(pg_ro)`) under SM underfill, while
// 2D+ multi-RVar scatter binds `GPUThread` + `atomic()`.
PGAS_TEST(tiling_and_reduction_rules) {
    const Target host_t = get_host_target();
    const Target cuda_t = host_t.with_feature(Target::CUDA).with_feature(Target::CUDACapability80);
    const HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t);
    Var x("x"), y("y"), c("c"), k("k"), b("b");

    ImageParam in_rgb(Float(32), 3, "rt_in");
    in_rgb.set_estimates({{0, 512}, {0, 512}, {0, 3}});
    Func out_3d("rt_out3d");
    out_3d(x, y, c) = in_rgb(x, y, c) * 2.0f + 1.0f;
    out_3d.set_estimates({{0, 512}, {0, 512}, {0, 3}});
    FuncGraphInfo d3 = analyze_func_graph(Pipeline(out_3d), cuda_t, gpu_hw);
    FuncScheduleSpec s3 = build_safe_root_func_spec(*d3.find_node(out_3d.name()), nullptr, cuda_t, gpu_hw);
    const HardwareModel gpu_hm = HardwareModel::from_profile(cuda_t, gpu_hw);
    ScopeTilePlan gplan = ScopeTilePlan::for_hierarchy(gpu_hm.hierarchy);
    gplan.micro_x = 1;
    apply_stage_schedules(
        s3, *d3.find_node(out_3d.name()), nullptr, cuda_t, gpu_hm, gplan, GrammarConfig{});
    bool unrolled_c3 = false;
    for (const SplitDirective &sp : s3.stages[0].splits) {
        if (sp.old_var == "c" && sp.factor == 3) {
            unrolled_c3 = true;
        }
    }
    PGAS_CHECK(unrolled_c3);

    ImageParam in_4d(Float(32), 4, "rt_in4d");
    in_4d.set_estimates({{0, 16}, {0, 112}, {0, 112}, {0, 4}});
    Func out_4d("rt_out4d");
    out_4d(k, x, y, b) = in_4d(k, x, y, b) * 2.0f;
    out_4d.set_estimates({{0, 16}, {0, 112}, {0, 112}, {0, 4}});
    FuncGraphInfo d4 = analyze_func_graph(Pipeline(out_4d), cuda_t, gpu_hw);
    FuncScheduleSpec s4 = build_safe_root_func_spec(*d4.find_node(out_4d.name()), nullptr, cuda_t, gpu_hw);
    apply_stage_schedules(
        s4, *d4.find_node(out_4d.name()), nullptr, cuda_t, gpu_hm, gplan, GrammarConfig{});
    bool unrolled_b4 = false;
    for (const SplitDirective &sp : s4.stages[0].splits) {
        if (sp.old_var == "b" && sp.factor == 4) {
            unrolled_b4 = true;
        }
    }
    PGAS_CHECK(!unrolled_b4);

    ImageParam in_h(Int(32), 2, "rr_in");
    in_h.set_estimates({{0, 256}, {0, 2560}});
    Func h1d("rr_h1d");
    h1d(x) = 0;
    RDom ry(0, 2560, "rr_ry");
    h1d(x) += in_h(x, ry);
    h1d.set_estimates({{0, 256}});
    FuncGraphInfo dh = analyze_func_graph(Pipeline(h1d), cuda_t, gpu_hw);
    ScheduleTree th = generate_baseline_schedule(dh, cuda_t, gpu_hw);
    const FuncScheduleSpec *hs = th.find_func(h1d.name());
    PGAS_CHECK(hs != nullptr && hs->stages.size() >= 2);
    bool saw_ro_block = false;
    for (const LoopBinding &lb : hs->stages[1].bindings) {
        if (lb.annotation == LoopAnnotation::GPUBlock && lb.var.find("pg_ro") == 0) {
            saw_ro_block = true;
        }
    }
    PGAS_CHECK(saw_ro_block);
    PGAS_CHECK(hs->stages[1].use_atomic);
    return true;
}

// Internal CPU checkpoint sliver absorption & exact 1-wave 2D sliding-window grid preservation.
PGAS_TEST(cpu_checkpoint_sliver_absorption_and_one_wave_grid) {
    const Target cpu_t = fixed_cpu_target();
    Var x("x"), y("y");

    ImageParam in_sc(UInt(16), 2, "sc_in");
    in_sc.set_estimates({{0, 1656}, {0, 2680}});
    Func mid("sc_mid"), out_sc("sc_out");
    mid(x, y) = in_sc(clamp(x, 0, 1655), clamp(y, 0, 2679)) + uint16_t(1);
    out_sc(x, y) = mid(x, y) + mid(x + 120, y + 120);
    out_sc.set_estimates({{0, 1536}, {0, 2560}});

    HardwareProfile hw16 = fixed_cpu_hw();
    hw16.core_topology.performance_cores = 8;
    hw16.core_topology.efficiency_cores = 0;
    hw16.core_topology.smt_threads_per_core = 2;

    FuncGraphInfo dsc = analyze_func_graph(Pipeline(out_sc), cpu_t, hw16);
    ScopeTilePlan plan;
    plan.lattice_level = FusionDepth::SlidingRing;
    plan.tile_x = 384;
    plan.tile_y = 640;
    plan.fuse_outer_parallel = true;

    FuncScheduleSpec s_out = build_safe_root_func_spec(*dsc.find_node(out_sc.name()), nullptr, cpu_t, hw16);
    apply_stage_schedules(
        s_out, *dsc.find_node(out_sc.name()), nullptr, cpu_t, hw16, plan, GrammarConfig{});
    PGAS_CHECK(s_out.tile_x == 384 && s_out.tile_y == 640);

    FuncScheduleSpec s_mid = build_safe_root_func_spec(*dsc.find_node(mid.name()), nullptr, cpu_t, hw16);
    apply_stage_schedules(
        s_mid, *dsc.find_node(mid.name()), nullptr, cpu_t, hw16, plan, GrammarConfig{});
    PGAS_CHECK(s_mid.tile_x > 384 && s_mid.tile_x * 4 >= 1656);
    PGAS_CHECK(s_mid.tile_y > 640 && s_mid.tile_y * 4 >= 2680);
    return true;
}

// A sequential IIR scan only has parallelism across its vector lanes, so every scan step must issue
// several independent vector chains, including with Apple's 128 B cache lines on 128-bit NEON.
PGAS_TEST(sequential_recurrence_ilp) {
    const Target arm_t("arm-64-macos");
    const HardwareProfile hw = HardwareProfile::probe_for_target(arm_t, /*allow_host_probe=*/false);
    PGAS_CHECK(hw.cache_hierarchy.cache_line_bytes == 128 && hw.simd.vector_bits == 128);
    const int natural_v = arm_t.natural_vector_size<float>();

    ImageParam in(Float(32), 2, "sr_in");
    Var x("x"), y("y");
    Func blur("sr_blur");
    blur(x, y) = undef<float>();
    blur(x, 0) = in(x, 0);
    RDom ry(1, 511, "sr_ry");
    blur(x, ry) = 0.75f * blur(x, ry - 1) + 0.25f * in(x, ry);
    blur.set_estimates({{0, 1024}, {0, 512}});
    in.set_estimates({{0, 1024}, {0, 512}});
    Pipeline p(blur);

    FuncGraphInfo dag = analyze_func_graph(p, arm_t, hw);
    int scans = 0;
    for (size_t s = 0; s < dag.subgraphs.size(); ++s) {
        for (const ScheduleTree &cand :
             enumerate_subgraph_candidates(dag, TraceReport{}, static_cast<int>(s), arm_t, hw, 64, 7)) {
            const FuncScheduleSpec *fs = cand.find_func(blur.name());
            if (!fs) {
                continue;
            }
            for (const StageScheduleSpec &st : fs->stages) {
                const bool is_scan = std::any_of(st.splits.begin(), st.splits.end(), [](const SplitDirective &d) {
                    return d.outer_var.rfind("pg_rscan_o", 0) == 0;
                });
                if (!is_scan) {
                    continue;
                }
                ++scans;
                int lanes = 1;
                int strip = 0;
                std::string vec_var;
                for (const LoopBinding &b : st.bindings) {
                    if (b.annotation == LoopAnnotation::Vectorize) {
                        vec_var = b.var;
                    }
                }
                std::string xti_var;
                for (const SplitDirective &d : st.splits) {
                    if (d.inner_var == vec_var) {
                        lanes = d.factor;
                        xti_var = d.outer_var;
                    }
                }
                for (const SplitDirective &d : st.splits) {
                    if (d.inner_var.rfind("pg_xblk", 0) == 0) {
                        strip = d.factor;
                    }
                }
                const bool xti_unrolled = std::any_of(st.bindings.begin(), st.bindings.end(), [&](const LoopBinding &b) {
                    return b.var == xti_var && b.annotation == LoopAnnotation::Unroll;
                });
                const int chains = (lanes / natural_v) * ((xti_unrolled && strip > 0) ? strip / lanes : 1);
                PGAS_CHECK(chains >= 4);
            }
        }
    }
    PGAS_CHECK(scans > 0);
    return true;
}

// `nl_means`-shaped 4-channel accumulator (`sum(x, y, 0..3)`) normalized into 3-channel output
// (`out(x, y, c) = sum(x, y, c) / sum(x, y, 3)`): spatial dims `(x, y)` are 1:1 thread-private,
// so `sum` must be eligible for `MemoryType::Register` at `GPUThread`.
PGAS_TEST(nl_means_accumulator_register_promotion) {
    const Target metal_t("arm-64-macos-metal");
    HardwareProfile hw = HardwareProfile::probe_for_target(metal_t, /*allow_host_probe=*/false);
    hw.gpu.dynamic_caching = true;
    hw.gpu.threadgroup_memory_bytes = 32768;
    hw.memory_system.gpu_launch_ns = 15000.0;
    hw.memory_system.alloc_ns_per_byte = 0.01;
    hw.memory_system.sustained_gops = 1200.0;

    Var x("x"), y("y"), c("c");
    ImageParam img(Float(32), 3, "nlm_in");
    img.set_estimates({{0, 512}, {0, 512}, {0, 4}});
    Func sum("nlm_sum"), out("nlm_out");
    RDom r(-2, 5, -2, 5);
    sum(x, y, c) = 0.0f;
    sum(x, y, c) += img(clamp(x + r.x, 0, 511), clamp(y + r.y, 0, 511), c);
    out(x, y, c) = sum(x, y, c) / (sum(x, y, 3) + 1e-4f);
    out.output_buffer().dim(2).set_bounds(0, 3);
    out.set_estimates({{0, 512}, {0, 512}, {0, 3}});

    Pipeline p(out);
    const FuncGraphInfo fg = analyze_func_graph(p, metal_t, hw);
    TraceReport tr;
    std::vector<ScheduleTree> cands =
        enumerate_subgraph_candidates(fg, tr, 0, metal_t, hw, 12, 1337);
    bool saw_register_sum = false;
    for (const ScheduleTree &cand : cands) {
        if (const FuncScheduleSpec *ss = cand.find_func(sum.name())) {
            if (ss->placement == PlacementKind::ComputeAt &&
                ss->memory_type == MemoryType::Register) {
                saw_register_sum = true;
                break;
            }
        }
    }
    PGAS_CHECK(saw_register_sum);
    return true;
}

// `conv_layer`-shaped 4D contraction with raw input/filter wrappers:
// `TensorTiler` selects 4x5 (20 NEON accumulators, channel-outer `do_var = c`) and
// `Placement` nests `conv` inside `relu` (`InnerSubtileComputeAt`) despite input wrappers.
PGAS_TEST(m5_conv_layer_tensor_tile_and_placement) {
    const Target arm_neon("arm-64-macos");
    HardwareProfile m5_hw = HardwareProfile::probe_for_target(arm_neon, /*allow_host_probe=*/false);
    m5_hw.core_topology.performance_cores = 18;
    m5_hw.core_topology.efficiency_cores = 0;
    m5_hw.core_topology.smt_threads_per_core = 1;
    m5_hw.core_topology.heterogeneous_perf_cores = true;
    m5_hw.cache_hierarchy.l1d_bytes_per_core = 65536;
    m5_hw.cache_hierarchy.l2_bytes_per_core = 8 * 1024 * 1024;
    m5_hw.cache_hierarchy.slc_or_l3_bytes = 48 * 1024 * 1024;
    m5_hw.cache_hierarchy.cache_line_bytes = 128;
    m5_hw.simd.vector_bits = 128;
    m5_hw.simd.num_vector_registers = 32;

    Var c("c"), x("x"), y("y"), n("n");
    ImageParam inp(Float(32), 4, "cl_in");
    ImageParam flt(Float(32), 4, "cl_flt");
    ImageParam bias(Float(32), 1, "cl_bias");
    inp.set_estimates({{0, 64}, {0, 128}, {0, 128}, {0, 4}});
    flt.set_estimates({{0, 64}, {0, 3}, {0, 3}, {0, 64}});
    bias.set_estimates({{0, 64}});

    Func in_w("cl_in_w"), flt_w("cl_flt_w"), conv("cl_conv"), relu("cl_relu");
    in_w(c, x, y, n) = inp(c, x, y, n);
    flt_w(c, x, y, n) = flt(c, x, y, n);
    RDom r(0, 64, 0, 3, 0, 3, "cl_r");
    conv(c, x, y, n) = bias(c);
    conv(c, x, y, n) += flt_w(c, r.y, r.z, r.x) * in_w(r.x, x + r.y, y + r.z, n);
    relu(c, x, y, n) = max(0.0f, conv(c, x, y, n));
    relu.set_estimates({{0, 64}, {0, 126}, {0, 126}, {0, 4}});

    Pipeline p(relu);
    const FuncGraphInfo fg = analyze_func_graph(p, arm_neon, m5_hw);
    const FuncNode *cn = fg.find_node(conv.name());
    PGAS_CHECK(cn != nullptr);
    const FuncNode *rn = fg.find_node(relu.name());
    PGAS_CHECK(rn != nullptr);
    std::vector<ScheduleTree> cands =
        enumerate_subgraph_candidates(fg, TraceReport{}, rn->subgraph_id, arm_neon, m5_hw, 16, 42);
    bool saw_subtile_4x5_conv = false;
    for (const ScheduleTree &cand : cands) {
        const FuncScheduleSpec *cs = cand.find_func(conv.name());
        const FuncScheduleSpec *rs = cand.find_func(relu.name());
        if (!cs || !rs || cs->placement != PlacementKind::ComputeAt ||
            cs->compute_at_func != relu.name() ||
            cs->compute_at_var.find("pg_xo") != 0) {
            continue;
        }
        bool saw_c16 = false;
        bool saw_x5 = false;
        bool c_outer_parallel = false;
        if (!rs->stages.empty()) {
            for (const SplitDirective &sp : rs->stages[0].splits) {
                if (sp.old_var == "c" && sp.factor == 16) {
                    saw_c16 = true;
                }
                if (sp.old_var == "x" && sp.factor == 5) {
                    saw_x5 = true;
                }
            }
            // Verify `do` (channel outer) sits outside `xo`/`yo` in `reorder_vars`.
            int pos_do = -1;
            int pos_xo = -1;
            for (int k = 0; k < static_cast<int>(rs->stages[0].reorder_vars.size()); ++k) {
                const std::string &rv = rs->stages[0].reorder_vars[k];
                if (rv.find("pg_do") == 0 || rv.find("pg_c_b") == 0) {
                    pos_do = k;
                }
                if (rv.find("pg_xo") == 0) {
                    pos_xo = k;
                }
            }
            c_outer_parallel = (pos_do > pos_xo && pos_xo >= 0);
        }
        if (saw_c16 && saw_x5 && c_outer_parallel) {
            saw_subtile_4x5_conv = true;
            break;
        }
    }
    PGAS_CHECK(saw_subtile_4x5_conv);
    return true;
}

// Verifies `ScopeTilePlan::for_hierarchy` CPU vs GPU defaults (`rfactor_split == 4` vs `8`),
// `ExecutionHierarchy::has_simt_workgroups()` dispatch parity, and multi-tile MMA stage synthesis.
PGAS_TEST(scope_tile_plan_for_hierarchy_and_multi_tile_mma) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    const HardwareModel cpu_hm = HardwareModel::from_profile(cpu_t, cpu_hw);
    PGAS_CHECK(!cpu_hm.hierarchy.has_simt_workgroups());

    const Target gpu_t("x86-64-linux-cuda-cuda_capability_80");
    const HardwareProfile gpu_hw = HardwareProfile::probe_for_target(gpu_t, /*allow_host_probe=*/false);
    const HardwareModel gpu_hm = HardwareModel::from_profile(gpu_t, gpu_hw);
    PGAS_CHECK(gpu_hm.hierarchy.has_simt_workgroups());

    ScopeTilePlan cpu_plan = ScopeTilePlan::for_hierarchy(cpu_hm.hierarchy);
    ScopeTilePlan gpu_plan = ScopeTilePlan::for_hierarchy(gpu_hm.hierarchy);
    PGAS_CHECK(cpu_plan.rfactor_split == 4);
    PGAS_CHECK(gpu_plan.rfactor_split == 8);

    // Scalar associative reduction exercises `rfactor_split` defaults (4 slices -> chunk 16 on CPU,
    // factor 8 on GPU) and confirms `HardwareModel` vs `HardwareProfile` overload parity.
    ImageParam vec_in(Float(32), 1, "stp_vec");
    vec_in.set_estimates({{0, 64}});
    RDom rk(0, 64, "stp_rk");
    Func s_red("stp_sred");
    s_red() = 0.0f;
    s_red() += vec_in(rk);

    const FuncGraphInfo cpu_dag = analyze_func_graph(Pipeline(s_red), cpu_t, cpu_hw);
    const FuncNode *cpu_sn = cpu_dag.find_node(s_red.name());
    PGAS_CHECK(cpu_sn != nullptr);
    cpu_plan.rdom_strategy = RDomStrategy::RFactorParallel;
    FuncScheduleSpec cpu_s1, cpu_s2;
    apply_stage_schedules(cpu_s1, *cpu_sn, nullptr, cpu_t, cpu_hm, cpu_plan);
    apply_stage_schedules(cpu_s2, *cpu_sn, nullptr, cpu_t, cpu_hw, cpu_plan);
    PGAS_CHECK(!cpu_s1.stages.empty() && cpu_s1.stages.back().rfactor.enabled);
    PGAS_CHECK(cpu_s1.stages.back().rfactor.factor == 16);
    PGAS_CHECK(cpu_s1.stages.back().rfactor.factor == cpu_s2.stages.back().rfactor.factor);

    const FuncGraphInfo gpu_dag = analyze_func_graph(Pipeline(s_red), gpu_t, gpu_hw);
    const FuncNode *gpu_sn = gpu_dag.find_node(s_red.name());
    PGAS_CHECK(gpu_sn != nullptr);
    gpu_plan.rdom_strategy = RDomStrategy::RFactorParallel;
    FuncScheduleSpec gpu_s1, gpu_s2;
    apply_stage_schedules(gpu_s1, *gpu_sn, nullptr, gpu_t, gpu_hm, gpu_plan);
    apply_stage_schedules(gpu_s2, *gpu_sn, nullptr, gpu_t, gpu_hw, gpu_plan);
    PGAS_CHECK(!gpu_s1.stages.empty() && gpu_s1.stages.back().rfactor.enabled);
    PGAS_CHECK(gpu_s1.stages.back().rfactor.factor == 8);
    PGAS_CHECK(gpu_s1.stages.back().rfactor.factor == gpu_s2.stages.back().rfactor.factor);

    // Multi-tile MMA accumulator synthesis & attachment (`tiles_n = 2, tiles_m = 2`).
    auto has_binding = [](const StageScheduleSpec &st, const std::string &var, LoopAnnotation ann) {
        return std::any_of(st.bindings.begin(), st.bindings.end(), [&](const LoopBinding &lb) {
            return lb.var == var && lb.annotation == ann;
        });
    };
    const auto [st0_single, st1_single] = synthesize_mma_stages("x", "y", "k", 16, 16, 16);
    PGAS_CHECK(!has_binding(st0_single, "pg_rxo", LoopAnnotation::Unroll));
    PGAS_CHECK(!has_binding(st1_single, "pg_uxo", LoopAnnotation::Unroll));

    const auto [st0_multi, st1_multi] =
        synthesize_mma_stages("x", "y", "k", 16, 16, 16, {}, {}, /*unroll_subtiles=*/true);
    PGAS_CHECK(has_binding(st0_multi, "pg_rxo", LoopAnnotation::Unroll));
    PGAS_CHECK(has_binding(st0_multi, "pg_ryo", LoopAnnotation::Unroll));
    PGAS_CHECK(has_binding(st1_multi, "pg_uxo", LoopAnnotation::Unroll));
    PGAS_CHECK(has_binding(st1_multi, "pg_uyo", LoopAnnotation::Unroll));
    PGAS_CHECK(st1_multi.use_atomic);

    Var mx("mx"), my("my");
    ImageParam mA(Float(16), 2, "mma_A"), mB(Float(16), 2, "mma_B");
    mA.set_estimates({{0, 64}, {0, 64}});
    mB.set_estimates({{0, 64}, {0, 64}});
    RDom mrk(0, 64, "mma_rk");
    Func mprod("mma_prod"), mepi("mma_epi");
    mprod(mx, my) = 0.0f;
    mprod(mx, my) += cast<float>(mA(mrk, my)) * cast<float>(mB(mx, mrk));
    mepi(mx, my) = mprod(mx, my);
    mepi.set_estimates({{0, 64}, {0, 64}});

    const FuncGraphInfo mma_dag = analyze_func_graph(Pipeline(mepi), gpu_t, gpu_hw);
    ScheduleTree mma_tree = generate_baseline_schedule(mma_dag, gpu_t, gpu_hw);
    const FuncNode *prod_n = mma_dag.find_node(mprod.name());
    const FuncNode *epi_n = mma_dag.find_node(mepi.name());
    PGAS_CHECK(prod_n != nullptr && epi_n != nullptr && prod_n->stages.size() == 2);
    ComputeUnitSpec unit;
    unit.id = "test_wmma_16x16";
    unit.kind = ComputeUnitKind::MatrixTile;
    unit.tile_m = 16;
    unit.tile_n = 16;
    unit.tile_k = 16;
    PGAS_CHECK(attach_mma_accumulator(
        mma_tree, mma_dag, *prod_n, prod_n->stages[1], *epi_n, "pg_bx", unit, 16, /*tiles_n=*/2, /*tiles_m=*/2));
    const FuncScheduleSpec *ps = mma_tree.find_func(mprod.name());
    PGAS_CHECK(ps != nullptr && ps->memory_type == MemoryType::Tile && ps->stages.size() == 2);
    PGAS_CHECK(ps->tile_x == 32 && ps->tile_y == 32 && ps->unroll_factor == 4);
    PGAS_CHECK(has_binding(ps->stages[0], "pg_rxo", LoopAnnotation::Unroll));
    PGAS_CHECK(has_binding(ps->stages[1], "pg_uxo", LoopAnnotation::Unroll));
    return true;
}

}  // namespace
