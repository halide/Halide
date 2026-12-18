// Unit tests for Tactics and PrimitiveRewrites.

#include "pgas_test_util.h"

#include "Config.h"
#include "analysis/ProxyTrace.h"
#include "analysis/Recompute.h"
#include "hardware/Model.h"
#include "proposals/Builders.h"
#include "runner/Runner.h"
#include "synthesis/Candidates.h"
#include "synthesis/Legalize.h"
#include "synthesis/Rewrites.h"
#include "synthesis/TensorTiler.h"
#include "tactics/BeamSearch.h"
#include "tactics/TacticSupport.h"
#include "tactics/Tactics.h"

namespace {

// Per-edge gather `SplitCone` (`local_laplacian` pattern) + 4D `(z, c)` slice-pyramid hoisting
// (`lens_blur` pattern) among the default tactic registry's candidates.
PGAS_TEST(group_tactics_split_cone_and_slice_pyramid_hoisting) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    const TuningConfig default_tuning;
    const HardwareModel cpu_hm = HardwareModel::from_profile(cpu_t, cpu_hw, default_tuning);
    auto propose_group_candidates = [&](const FuncGraphInfo &fg, const ScheduleTree &base) {
        std::vector<ScheduleTree> cands;
        for (ScheduleMove &mv : TacticRegistry::default_registry().propose_legal_moves(
                 TacticContext{fg, nullptr, cpu_t, cpu_hm, default_tuning}, base)) {
            cands.push_back(std::move(mv.candidate));
        }
        return cands;
    };

    Var x("x"), y("y"), k("k");
    ImageParam in_ll(Float(32), 2, "gs_ll_in");
    in_ll.set_estimates({{0, 512}, {0, 512}});
    Func g0("gs_g0"), down("gs_down"), out_ll("gs_ll_out");
    Expr base_v = in_ll(clamp(x, 0, 511), clamp(y, 0, 511)) + cast<float>(k) * 0.125f;
    for (int iter = 0; iter < 12; ++iter) {
        base_v = base_v * 0.99f + sqrt(abs(base_v) + 1.0f);
    }
    g0(x, y, k) = base_v;
    Expr dsum = 0.0f;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            dsum += g0(clamp(2 * x + dx, 0, 511), clamp(2 * y + dy, 0, 511), k);
        }
    }
    down(x, y, k) = dsum * (1.0f / 9.0f);
    Expr kidx = clamp(cast<int>(in_ll(clamp(x, 0, 511), clamp(y, 0, 511)) * 6.0f), 0, 6);
    out_ll(x, y) = g0(x, y, kidx) + g0(x, y, kidx + 1) +
                   down(clamp(x / 2, 0, 255), clamp(y / 2, 0, 255), 0) +
                   down(clamp(x / 2, 0, 255), clamp(y / 2, 0, 255), 7);
    out_ll.set_estimates({{0, 512}, {0, 512}});
    g0.set_estimate(k, 0, 8);

    Pipeline p_ll(out_ll);
    const FuncGraphInfo fg_ll = analyze_func_graph(p_ll, cpu_t, cpu_hw);
    ScheduleTree root_ll = generate_baseline_schedule(fg_ll, cpu_t, cpu_hw);
    const std::vector<ScheduleTree> moves_ll =
        propose_group_candidates(fg_ll, root_ll);
    bool saw_gather_split_cone = false;
    for (const ScheduleTree &mv : moves_ll) {
        const FuncScheduleSpec *gs = mv.find_func(g0.name());
        if (!gs) continue;
        for (const StagingSpec &vn : gs->stagings) {
            if (vn.kind == StagingKind::SplitCone &&
                !vn.consumer_funcs.empty() && vn.consumer_funcs[0] == out_ll.name()) {
                saw_gather_split_cone = true;
                break;
            }
        }
    }
    PGAS_CHECK(saw_gather_split_cone);

    // 4D `(x, y, z, c)` multi-octave pyramid hoisting (`lens_blur` pattern).
    Var z("z"), c("c");
    ImageParam in_4d(Float(32), 2, "gs_lb_in");
    in_4d.set_estimates({{0, 256}, {0, 256}});
    Func p0("gs_p0"), p1("gs_p1"), p2("gs_p2"), sink4("gs_sink4"), out4("gs_out4");
    p0(x, y, z, c) = in_4d(clamp(x, 0, 255), clamp(y, 0, 255)) * cast<float>(z + c + 1);
    p1(x, y, z, c) = 0.5f * (p0(clamp(2 * x, 0, 255), clamp(2 * y, 0, 255), z, c) +
                             p0(clamp(2 * x + 1, 0, 255), clamp(2 * y + 1, 0, 255), z, c));
    p2(x, y, z, c) = 0.5f * (p1(clamp(2 * x, 0, 127), clamp(2 * y, 0, 127), z, c) +
                             p1(clamp(2 * x + 1, 0, 127), clamp(2 * y + 1, 0, 127), z, c));
    sink4(x, y, z, c) = p1(x, y, z, c) + p2(clamp(x / 2, 0, 63), clamp(y / 2, 0, 63), z, c);
    RDom rz(0, 8, "gs_rz");
    out4(x, y, c) = 0.0f;
    out4(x, y, c) += sink4(x, y, rz, c);
    out4.set_estimates({{0, 128}, {0, 128}, {0, 3}});

    Pipeline p_lb(out4);
    const FuncGraphInfo fg_lb = analyze_func_graph(p_lb, cpu_t, cpu_hw);
    ScheduleTree all_root_lb;
    for (const FuncNode &fn : fg_lb.nodes) {
        all_root_lb.funcs.push_back(build_safe_root_func_spec(fn, nullptr, cpu_t, cpu_hw));
    }
    const std::vector<ScheduleTree> moves_lb =
        propose_group_candidates(fg_lb, all_root_lb);
    bool saw_zc_hoist = false;
    for (const ScheduleTree &mv : moves_lb) {
        const FuncScheduleSpec *p1s = mv.find_func(p1.name());
        if (p1s && p1s->placement == PlacementKind::ComputeAt &&
            p1s->compute_at_func == sink4.name() &&
            p1s->compute_at_var == "pg_zc_par" && p1s->hoist_storage) {
            saw_zc_hoist = true;
            break;
        }
    }
    PGAS_CHECK(saw_zc_hoist);
    return true;
}

// Level-A PrimitiveRewrites honor ScheduleLock bits and compose cleanly.
PGAS_TEST(primitive_rewrites_honor_locks) {
    Var x("x"), y("y");

    ImageParam in(Float(32), 2, "pr_in");
    in.set_estimates({{0, 128}, {0, 128}});
    Func p0("pr_p0"), out("pr_out");
    p0(x, y) = in(clamp(x, 0, 127), clamp(y, 0, 127)) * 2.0f;
    out(x, y) = p0(x, y - 1) + p0(x, y + 1);
    out.set_estimates({{0, 128}, {0, 128}});
    Pipeline pipe(out);
    const Target cpu_t("arm-64-macos");
    const HardwareProfile hw = HardwareProfile::probe_for_target(cpu_t, false);
    FuncGraphInfo dag = analyze_func_graph(pipe, cpu_t, hw);

    ScheduleTree base = generate_baseline_schedule(dag, cpu_t, hw);
    const int p0_idx = dag.find_node(p0.name())->topo_index;
    base.funcs[p0_idx].lock_mask = ScheduleLock::Placement;
    PGAS_CHECK(!place_inline(base, dag, p0_idx));  // Placement lock respected!

    base.funcs[p0_idx].lock_mask = ScheduleLock::None;
    PGAS_CHECK(place_inline(base, dag, p0_idx));
    PGAS_CHECK(base.funcs[p0_idx].placement == PlacementKind::ComputeInline);
    return true;
}

// End-to-end future-hardware proof point: TileReductionTactic synthesizes a
// `MemoryType::Tile` CUDA WMMA (`16x16x16` / `32x8x16` / `8x32x16`) schedule on an
// `fp16 -> fp32` GEMM, and `libHalide` `ExtractWMMAOperations` lowers it to `wmma_mma`!
PGAS_TEST(contraction_tactic_cuda_wmma) {
    Var x("x"), y("y");

    auto build_fp16_gemm = [&]() {
        Buffer<float16_t> A(64, 64, "wmma_A");
        Buffer<float16_t> B(64, 64, "wmma_B");
        RDom rk(0, 64, "rk");
        Func prod("wmma_prod"), out("wmma_out");
        prod(x, y) = 0.0f;
        prod(x, y) += cast<float>(A(rk, y)) * cast<float>(B(x, rk));
        out(x, y) = prod(x, y);
        out.bound(x, 0, 64).bound(y, 0, 64);
        out.set_estimates({{0, 64}, {0, 64}});
        return std::make_pair(Pipeline(out), prod.name());
    };

    const Target cuda_sm80("x86-64-linux-cuda-cuda_capability_80");
    const HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_sm80, false);
    const HardwareModel gpu_hm = HardwareModel::from_profile(cuda_sm80, gpu_hw);

    auto [pipe, prod_name] = build_fp16_gemm();
    FuncGraphInfo dag = analyze_func_graph(pipe, cuda_sm80, gpu_hw);
    ScheduleTree base = generate_baseline_schedule(dag, cuda_sm80, gpu_hw);

    TacticContext ctx{dag, nullptr, cuda_sm80, gpu_hm, TuningConfig{}};
    std::vector<ScheduleMove> moves = TacticRegistry::default_registry().propose_legal_moves(ctx, base);

    const ScheduleMove *wmma_move = nullptr;
    for (const ScheduleMove &mv : moves) {
        if (mv.tactic_name.find("TileReduction:cuda_wmma_16x16x16") == 0) {
            wmma_move = &mv;
            break;
        }
    }
    PGAS_CHECK(wmma_move != nullptr);
    const FuncScheduleSpec *pspec = wmma_move->candidate.find_func(prod_name);
    PGAS_CHECK(pspec != nullptr && pspec->memory_type == MemoryType::Tile);

    // Apply to a fresh Pipeline and lower to a Halide Module on `cuda_sm80`, confirming
    // `ExtractWMMAOperations` emits `Call::wmma_mma` in the conceptual Stmt AND `CodeGen_PTX_Dev`
    // emits `wmma.mma` Tensor Core PTX instructions in the offloaded device kernel buffer!
    auto [lower_pipe, _] = build_fp16_gemm();
    wmma_move->candidate.apply_to_pipeline(lower_pipe, cuda_sm80);
    Module mod = lower_pipe.compile_to_module(lower_pipe.infer_arguments(), "wmma_test_mod", cuda_sm80);
    bool saw_wmma_mma = false;
    if (mod.get_conceptual_stmt().defined()) {
        Internal::visit_with(mod.get_conceptual_stmt(), [&](auto *self, const Internal::Call *op) {
            if (op->is_intrinsic(Internal::Call::wmma_mma)) {
                saw_wmma_mma = true;
            }
            self->visit_base(op);
        });
    }
    bool saw_ptx_wmma = false;
    for (const Buffer<> &dev_buf : mod.buffers()) {
        if (dev_buf.type() != UInt(8) || dev_buf.data() == nullptr) {
            continue;
        }
        const std::string ptx(reinterpret_cast<const char *>(dev_buf.data()), dev_buf.size_in_bytes());
        if (ptx.find("wmma.mma") != std::string::npos) {
            saw_ptx_wmma = true;
        }
    }
    PGAS_CHECK(saw_wmma_mma && saw_ptx_wmma);

    // Verify Phase 2 `enumerate_subgraph_candidates` also injects WMMA `MemoryType::Tile` directly!
    const std::vector<ScheduleTree> p2_wmma_pool =
        enumerate_subgraph_candidates(dag, TraceReport{}, 0, cuda_sm80, gpu_hw, 12, 1337);
    bool p2_has_wmma_tile = false;
    for (const ScheduleTree &c : p2_wmma_pool) {
        if (const FuncScheduleSpec *ps = c.find_func(prod_name)) {
            if (ps->memory_type == MemoryType::Tile) {
                p2_has_wmma_tile = true;
                break;
            }
        }
    }
    PGAS_CHECK(p2_has_wmma_tile);
    return true;
}

// Second future-hardware proof point: TileReductionTactic synthesizes a CPU
// `MemoryType::Tile` + `VNNISplitStorage` Intel AMX (`16x16x64` int8 -> int32) schedule on
// `x86-64-linux-avx512_sapphirerapids`, and `libHalide` `ExtractTileOperations` lowers it to
// `tile_zero`, `tile_load`, `tile_matmul`, and `tile_store` intrinsics!
PGAS_TEST(contraction_tactic_cpu_amx) {
    Var x("x"), y("y");

    auto build_int8_amx_gemm = [&]() {
        Buffer<int8_t> A(64, 64, "amx_A");
        Buffer<int8_t> B(64, 64, "amx_B");
        RDom rk(0, 64, "rk");
        Func Bf("amx_Bf"), prod("amx_prod"), out("amx_out");
        Bf(x, y) = B(x, y);
        prod(x, y) = 0;
        prod(x, y) += cast<int32_t>(A(rk, y)) * cast<int32_t>(Bf(x, rk));
        out(x, y) = prod(x, y);
        out.bound(x, 0, 64).bound(y, 0, 64);
        return std::make_tuple(Pipeline(out), prod.name(), Bf.name());
    };

    const Target amx_t("x86-64-linux-avx512_sapphirerapids");
    const HardwareProfile amx_hw = HardwareProfile::probe_for_target(amx_t, false);
    auto [amx_pipe, amx_prod_name, amx_bf_name] = build_int8_amx_gemm();
    FuncGraphInfo amx_dag = analyze_func_graph(amx_pipe, amx_t, amx_hw);

    // Phase 2 `enumerate_subgraph_candidates` should inject the AMX `MemoryType::Tile` candidate!
    const std::vector<ScheduleTree> amx_pool =
        enumerate_subgraph_candidates(amx_dag, TraceReport{}, 0, amx_t, amx_hw, 12, 1337);
    const ScheduleTree *amx_cand = nullptr;
    for (const ScheduleTree &c : amx_pool) {
        if (const FuncScheduleSpec *ps = c.find_func(amx_prod_name)) {
            if (ps->memory_type == MemoryType::Tile) {
                amx_cand = &c;
                break;
            }
        }
    }
    PGAS_CHECK(amx_cand != nullptr);
    const FuncScheduleSpec *bf_spec = amx_cand->find_func(amx_bf_name);
    PGAS_CHECK(bf_spec != nullptr && !bf_spec->target_directives.empty() &&
               bf_spec->target_directives[0].kind == TargetDirectiveKind::VNNISplitStorage &&
               bf_spec->target_directives[0].int_value == 4);

    // JSON round-trip of `VNNISplitStorage` + `libHalide` `ExtractTileOperations` lowering!
    const ScheduleTree amx_rt = ScheduleTree::parse_json(amx_cand->to_json());
    auto [amx_lower_pipe, _1, _2] = build_int8_amx_gemm();
    amx_rt.apply_to_pipeline(amx_lower_pipe, amx_t);
    Module amx_mod =
        amx_lower_pipe.compile_to_module(amx_lower_pipe.infer_arguments(), "amx_test_mod", amx_t);
    bool saw_tile_matmul = false;
    bool saw_tile_store = false;
    for (const auto &fn : amx_mod.functions()) {
        Internal::visit_with(fn.body, [&](auto *self, const Internal::Call *op) {
            if (op->call_type == Internal::Call::Intrinsic && op->name == "tile_matmul") {
                saw_tile_matmul = true;
            } else if (op->call_type == Internal::Call::Intrinsic && op->name == "tile_store") {
                saw_tile_store = true;
            }
            self->visit_base(op);
        });
    }
    PGAS_CHECK(saw_tile_matmul && saw_tile_store);
    return true;
}

// Third future-hardware proof point: TileReductionTactic synthesizes a GPU
// `MemoryType::Tile` Apple Silicon `simdgroup_matrix` (`8x8x8` fp16 -> fp32) schedule on
// `arm-64-macos-metal`, lowers through `ExtractWMMAOperations` + `CodeGen_Metal_Dev`, and
// executes live on Apple Silicon Metal matching exact CPU reference GEMM!
PGAS_TEST(contraction_tactic_metal_simdgroup_matrix) {
    Var x("x"), y("y");

    Buffer<float16_t> mtl_A(32, 32, "mtl_mma_A");
    Buffer<float16_t> mtl_B(32, 32, "mtl_mma_B");
    for (int j = 0; j < 32; ++j) {
        for (int i = 0; i < 32; ++i) {
            mtl_A(i, j) = float16_t(static_cast<float>((i * 3 + j * 5) % 11 - 5) * 0.25f);
            mtl_B(i, j) = float16_t(static_cast<float>((i * 7 + j * 2) % 9 - 4) * 0.25f);
        }
    }
    auto build_mtl_gemm = [&]() {
        RDom rk(0, 32, "rk");
        Func prod("mtl_mma_prod"), out("mtl_mma_out");
        prod(x, y) = 0.0f;
        prod(x, y) += cast<float>(mtl_A(rk, y)) * cast<float>(mtl_B(x, rk));
        out(x, y) = prod(x, y);
        out.bound(x, 0, 32).bound(y, 0, 32);
        return std::make_pair(Pipeline(out), prod.name());
    };

    const Target mtl_t("arm-64-macos-metal");
    const HardwareProfile mtl_hw = HardwareProfile::probe_for_target(mtl_t, false);
    auto [mtl_pipe, mtl_prod_name] = build_mtl_gemm();
    FuncGraphInfo mtl_dag = analyze_func_graph(mtl_pipe, mtl_t, mtl_hw);
    const std::vector<ScheduleTree> mtl_pool =
        enumerate_subgraph_candidates(mtl_dag, TraceReport{}, 0, mtl_t, mtl_hw, 12, 1337);
    const ScheduleTree *mtl_tile_cand = nullptr;
    for (const ScheduleTree &c : mtl_pool) {
        if (const FuncScheduleSpec *ps = c.find_func(mtl_prod_name)) {
            if (ps->memory_type == MemoryType::Tile) {
                mtl_tile_cand = &c;
                break;
            }
        }
    }
    PGAS_CHECK(mtl_tile_cand != nullptr);

    auto [mtl_lower_pipe, _] = build_mtl_gemm();
    mtl_tile_cand->apply_to_pipeline(mtl_lower_pipe, mtl_t);
    Module mtl_mod = mtl_lower_pipe.compile_to_module(
        mtl_lower_pipe.infer_arguments(), "mtl_simdgroup_mod", mtl_t.with_feature(Target::NoRuntime));
    PGAS_CHECK(!mtl_mod.functions().empty());

    const Target host_mtl = get_host_target().with_feature(Target::Metal);
    if (host_mtl.arch == Target::ARM && can_host_jit_execute(host_mtl)) {
        auto [ref_pipe, _r] = build_mtl_gemm();
        Buffer<float> ref_out(32, 32);
        ref_pipe.realize(ref_out, get_host_target());

        auto [jit_pipe, _j] = build_mtl_gemm();
        mtl_tile_cand->apply_to_pipeline(jit_pipe, host_mtl);
        Buffer<float> gpu_out(32, 32);
        jit_pipe.realize(gpu_out, host_mtl);
        gpu_out.copy_to_host();
        for (int j = 0; j < 32; ++j) {
            for (int i = 0; i < 32; ++i) {
                PGAS_CHECK(std::abs(gpu_out(i, j) - ref_out(i, j)) < 1e-3f);
            }
        }
    }

    // Also verify 3D 1x1 conv with fused multi-hop epilogue maps onto `metal_simdgroup_8x8`
    // via a `SelfWrapRoot` `GPUShared` bridge + `MemoryType::Tile` accumulator.
    {
        const int CO = 128, CI = 64, W = 14, H = 14;
        Buffer<float> in_b(CI, W, H, "c1x1_in"), w_b(CO, 1, 1, CI, "c1x1_w");
        Buffer<float> g_b(CO, "c1x1_g"), b_b(CO, "c1x1_b");
        for (int k = 0; k < CI; ++k) {
            for (int jj = 0; jj < H; ++jj) {
                for (int ii = 0; ii < W; ++ii) {
                    in_b(k, ii, jj) = static_cast<float>((k + ii * 3 + jj * 5) % 7 - 3) * 0.125f;
                }
            }
        }
        for (int c = 0; c < CO; ++c) {
            g_b(c) = 0.75f;
            b_b(c) = 0.1f;
            for (int k = 0; k < CI; ++k) {
                w_b(c, 0, 0, k) = static_cast<float>((c * 3 + k * 5) % 9 - 4) * 0.0625f;
            }
        }
        auto build_conv1x1 = [&]() {
            Var c("c"), i("i"), j("j");
            RDom r(0, CI, 0, 1, 0, 1, "r");
            Func conv("c1x1_conv"), scale("c1x1_scale"), relu("c1x1_relu");
            conv(c, i, j) = 0.0f;
            conv(c, i, j) += w_b(c, r.y, r.z, r.x) * in_b(r.x, i, j);
            scale(c, i, j) = conv(c, i, j) * g_b(c) + b_b(c);
            relu(c, i, j) = max(0.0f, scale(c, i, j));
            relu.bound(c, 0, CO).bound(i, 0, W).bound(j, 0, H);
            return std::make_pair(Pipeline(relu), conv.name());
        };
        auto [cpipe, cname] = build_conv1x1();
        FuncGraphInfo cdag = analyze_func_graph(cpipe, mtl_t, mtl_hw);
        const std::vector<ScheduleTree> cpool =
            enumerate_subgraph_candidates(cdag, TraceReport{}, 0, mtl_t, mtl_hw, 16, 1337);
        const ScheduleTree *ctile = nullptr;
        for (const ScheduleTree &c : cpool) {
            if (const FuncScheduleSpec *ps = c.find_func(cname)) {
                for (const StagingSpec &vn : ps->stagings) {
                    if (vn.kind == StagingKind::SelfWrapRoot && vn.memory_type == MemoryType::Tile) {
                        ctile = &c;
                        break;
                    }
                }
            }
            if (ctile) break;
        }
        PGAS_CHECK(ctile != nullptr);
        if (host_mtl.arch == Target::ARM && can_host_jit_execute(host_mtl)) {
            auto [ref_p, _r2] = build_conv1x1();
            Buffer<float> ref_o(CO, W, H);
            ref_p.realize(ref_o, get_host_target());

            auto [jit_p, _j2] = build_conv1x1();
            ctile->apply_to_pipeline(jit_p, host_mtl);
            Buffer<float> gpu_o(CO, W, H);
            jit_p.realize(gpu_o, host_mtl);
            gpu_o.copy_to_host();
            for (int jj = 0; jj < H; ++jj) {
                for (int ii = 0; ii < W; ++ii) {
                    for (int cc = 0; cc < CO; ++cc) {
                        PGAS_CHECK(std::abs(gpu_o(cc, ii, jj) - ref_o(cc, ii, jj)) < 1e-3f);
                    }
                }
            }
        }
    }
    return true;
}

// A custom user/research TacticDef plugs into TacticRegistry without touching core passes.
PGAS_TEST(custom_tactic_plugs_into_registry) {
    Var x("x"), y("y");

    const TacticDef custom_tactic{
        "CustomTestTactic", TacticTrigger::All,
        [](const TacticContext &ctx, const ScheduleTree & /*base_tree*/, std::vector<Proposal> &out) {
            for (const FuncNode &fn : ctx.dag.nodes) {
                if (fn.is_output && !fn.root_bounds.empty()) {
                    StageScheduleSpec st;
                    st.stage_index = 0;
                    st.splits.push_back(
                        {fn.root_bounds[0].var, "ct_xo", "ct_xi", 8, TailStrategy::GuardWithIf, false});
                    st.reorder_vars = {"ct_xi", "ct_xo", fn.root_bounds[1].var};
                    st.bindings = {{"ct_xi", LoopAnnotation::Vectorize, false},
                                   {fn.root_bounds[1].var, LoopAnnotation::Parallel, false}};
                    propose_stage_loops_func(out, "CustomTestTactic", fn, std::move(st), -100.0,
                                             "custom stage loops");
                }
            }
        }};

    ImageParam in(Float(32), 2, "ct_in");
    in.set_estimates({{0, 64}, {0, 64}});
    Func mid("ct_mid"), f("ct_f");
    mid(x, y) = in(clamp(x, 0, 63), clamp(y, 0, 63)) * 2.0f;
    f(x, y) = mid(x, y) + 1.0f;
    f.set_estimates({{0, 64}, {0, 64}});
    Pipeline p(f);
    const Target cpu_t("arm-64-macos");
    const HardwareProfile hw = HardwareProfile::probe_for_target(cpu_t, false);
    const HardwareModel hm = HardwareModel::from_profile(cpu_t, hw);
    FuncGraphInfo dag = analyze_func_graph(p, cpu_t, hw);
    ScheduleTree base = generate_baseline_schedule(dag, cpu_t, hw);

    TacticRegistry custom_reg;
    custom_reg.register_tactic(custom_tactic);
    auto moves = custom_reg.propose_legal_moves(TacticContext{dag, nullptr, cpu_t, hm, TuningConfig{}}, base);
    PGAS_CHECK(moves.size() == 1 && moves[0].tactic_name == "CustomTestTactic");
    return true;
}

// Verifies TacticTrigger filtering, TacticAttribution provenance superseding, ScheduleLock::Storage
// enforcement in decomposed CEGAR tactics, and the dedicated reduction/placement/tiling tactics.
PGAS_TEST(tactic_triggers_provenance_and_strategy_tactics) {
    Var x("x"), y("y");
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    const TuningConfig tuning;
    const HardwareModel cpu_hm = HardwareModel::from_profile(cpu_t, cpu_hw, tuning);

    // 1. Reduction tactics: associative 1D reduction triggers RFactorReduction; histogram scatter
    //    triggers AtomicReduction.
    {
        ImageParam in(Float(32), 2, "red_in");
        in.set_estimates({{0, 256}, {0, 4}});
        RDom rx(0, 256, "rx");
        Func red("red_sum");
        red(y) = 0.0f;
        red(y) += in(rx, y);
        red.set_estimates({{0, 4}});
        Pipeline pipe(red);
        FuncGraphInfo dag = analyze_func_graph(pipe, cpu_t, cpu_hw);
        ScheduleTree base = generate_baseline_schedule(dag, cpu_t, cpu_hw);

        const TacticContext ctx{dag, nullptr, cpu_t, cpu_hm, tuning};
        const auto moves = TacticRegistry::default_registry().propose_legal_moves(
            ctx, base, TacticTrigger::LowParallelism);
        bool saw_rfactor = false;
        for (const ScheduleMove &mv : moves) {
            if (mv.tactic_name == "ParallelizeReduction:RFactor") {
                saw_rfactor = true;
                PGAS_CHECK(!mv.rationale.empty());
                const FuncScheduleSpec *rs = mv.candidate.find_func(red.name());
                PGAS_CHECK(rs != nullptr && !rs->tactic_attributions.empty());
            }
        }
        PGAS_CHECK(saw_rfactor);

        ImageParam img(Int(32), 2, "hist_in");
        img.set_estimates({{0, 128}, {0, 128}});
        RDom rxy(0, 128, 0, 128, "rxy");
        Func hist("hist_out");
        hist(x) = 0;
        hist(clamp(img(rxy.x, rxy.y), 0, 15)) += 1;
        hist.set_estimates({{0, 16}});
        Pipeline hpipe(hist);
        FuncGraphInfo hdag = analyze_func_graph(hpipe, cpu_t, cpu_hw);
        ScheduleTree hbase = generate_baseline_schedule(hdag, cpu_t, cpu_hw);
        const TacticContext hctx{hdag, nullptr, cpu_t, cpu_hm, tuning};
        const auto hmoves = TacticRegistry::default_registry().propose_legal_moves(
            hctx, hbase, TacticTrigger::GatherScatter);
        bool saw_atomic = false;
        for (const ScheduleMove &mv : hmoves) {
            if (mv.tactic_name == "ParallelizeReduction:Atomic") {
                saw_atomic = true;
                PGAS_CHECK(!mv.rationale.empty());
            }
        }
        PGAS_CHECK(saw_atomic);
    }

    // 2. CacheBlockTiling tactic + TacticAttribution superseding + non-hashed provenance.
    {
        ImageParam in(Float(32), 2, "cb_in");
        in.set_estimates({{0, 512}, {0, 256}});
        Func out("cb_out");
        out(x, y) = in(clamp(x, 0, 511), clamp(y, 0, 255)) * 2.0f + 1.0f;
        out.set_estimates({{0, 512}, {0, 256}});
        Pipeline pipe(out);
        FuncGraphInfo dag = analyze_func_graph(pipe, cpu_t, cpu_hw);
        ScheduleTree base = generate_baseline_schedule(dag, cpu_t, cpu_hw);

        const TacticContext ctx{dag, nullptr, cpu_t, cpu_hm, tuning};
        const auto moves = TacticRegistry::default_registry().propose_legal_moves(
            ctx, base, TacticTrigger::MemoryBound);
        bool saw_cache_block = false;
        for (const ScheduleMove &mv : moves) {
            if (mv.tactic_name == "TuneLoops:CacheBlockTiling") {
                saw_cache_block = true;
                break;
            }
        }
        PGAS_CHECK(saw_cache_block);

        // Recording a newer attribution touching overlapping `ScheduleLock::Placement` supersedes
        // the earlier one while preserving non-overlapping `ScheduleLock::Storage`, and never
        // changes `structural_hash()`.
        ScheduleTree prov = base;
        const uint64_t hash_before = prov.structural_hash();
        FuncScheduleSpec *fs = prov.find_func(out.name());
        PGAS_CHECK(fs != nullptr);
        record_tactic_attribution(*fs, {"OldPlacement", "old placement", ScheduleLock::Placement, -1.0, -1.0});
        record_tactic_attribution(*fs, {"KeepStorage", "aligned storage", ScheduleLock::Storage, -1.0, -1.0});
        record_tactic_attribution(*fs, {"NewPlacement", "new placement", ScheduleLock::Placement, 4.0, 2.0});
        PGAS_CHECK(prov.structural_hash() == hash_before);
        PGAS_CHECK(fs->tactic_attributions.size() == 2);
        PGAS_CHECK(fs->tactic_attributions[0].tactic_name == "KeepStorage");
        PGAS_CHECK(fs->tactic_attributions[1].tactic_name == "NewPlacement");

        // Provenance round-trips through JSON cleanly.
        const ScheduleTree rt = ScheduleTree::parse_json(prov.to_json());
        const FuncScheduleSpec *rt_fs = rt.find_func(out.name());
        PGAS_CHECK(rt_fs != nullptr && rt_fs->tactic_attributions.size() == 2 &&
                   rt_fs->tactic_attributions[1].measured_after_ms == 2.0);
    }

    // 3. Decomposed CEGAR ReorderStorage honors `ScheduleLock::Storage`.
    {
        ImageParam in(Float(32), 2, "gs_lock_in");
        in.set_estimates({{0, 128}, {0, 128}});
        Func mid("gs_lock_mid"), out("gs_lock_out");
        mid(x, y) = in(clamp(x, 0, 127), clamp(y, 0, 127)) + 1.0f;
        out(x, y) = mid(x, y) * 2.0f;
        out.set_estimates({{0, 128}, {0, 128}});
        Pipeline pipe(out);
        FuncGraphInfo dag = analyze_func_graph(pipe, cpu_t, cpu_hw);
        ScheduleTree base = generate_baseline_schedule(dag, cpu_t, cpu_hw);
        FuncScheduleSpec *ms = base.find_func(mid.name());
        PGAS_CHECK(ms != nullptr);
        ms->lock_mask = ScheduleLock::Storage | ScheduleLock::Stages;

        std::map<std::string, FuncProfileMetrics> telem;
        FuncProfileMetrics m;
        m.func_name = mid.name();
        m.time_ns = 1e6;
        m.gathers = 1000;
        telem[mid.name()] = m;
        const std::vector<int> bidx = {dag.find_node(mid.name())->topo_index};

        const uint32_t trig = classify_bottleneck_triggers(
            *dag.find_node(mid.name()), m, cpu_hm, tuning.search);
        PGAS_CHECK((trig & TacticTrigger::GatherScatter) != 0u);

        const TacticContext cctx = TacticContext{dag, nullptr, cpu_t, cpu_hm, tuning}
                                       .with_telemetry(&telem)
                                       .with_bottlenecks(&bidx);
        const auto cegar_moves = TacticRegistry::default_registry().propose_raw_moves(
            cctx, base, TacticTrigger::CegarPhase | TacticTrigger::GatherScatter);
        for (const ScheduleMove &mv : cegar_moves) {
            PGAS_CHECK(mv.target_func != mid.name());
        }
    }
    return true;
}

// Closed-form register/tile blocking solvers scale parametrically with HardwareModel register
// count, and `expand_tactical_beam` chains orthogonal tactics analytically (zero compiles).
PGAS_TEST(parametric_blocking_solver_and_tactical_beam_chaining) {
    const Target x86_t = fixed_cpu_target();
    HardwareProfile hw16 = fixed_cpu_hw();
    hw16.simd.num_vector_registers = 16;
    HardwareProfile hw32 = fixed_cpu_hw();
    hw32.simd.num_vector_registers = 32;
    const TuningConfig tuning;
    const HardwareModel hm16 = HardwareModel::from_profile(x86_t, hw16, tuning);
    const HardwareModel hm32 = HardwareModel::from_profile(x86_t, hw32, tuning);

    const auto tiles16 = synthesize_cpu_register_micro_tiles(hm16, tuning.grammar, 5);
    const auto tiles32 = synthesize_cpu_register_micro_tiles(hm32, tuning.grammar, 5);
    PGAS_CHECK(!tiles16.empty() && !tiles32.empty());
    // 16-register files never exceed 12 accumulators; 32-register files unlock larger micro-tiles.
    for (const CpuMicroTileShape &mt : tiles16) {
        PGAS_CHECK(mt.uc * mt.ux * mt.uy + mt.uc + 2 <= 16);
    }
    PGAS_CHECK(tiles32[0].uc * tiles32[0].ux * tiles32[0].uy >
               tiles16[0].uc * tiles16[0].ux * tiles16[0].uy);

    const auto gpu_tiles = synthesize_gpu_register_tiles(/*max_dim=*/8, /*max_accumulators=*/64, 6);
    PGAS_CHECK(!gpu_tiles.empty() && gpu_tiles[0].cx * gpu_tiles[0].cy == 64);

    // Multi-step beam chaining on a 2-stage stencil: depth-2 beam produces composite chains
    // (`GroupMerge+SlidingRingFold` or `CacheBlockTiling+...`) scored analytically via ScheduleState.
    Var x("x"), y("y");
    ImageParam in(Float(32), 2, "bm_in");
    in.set_estimates({{0, 256}, {0, 256}});
    Func blur_x("bm_bx"), out("bm_out");
    blur_x(x, y) = 0.25f * (in(clamp(x - 1, 0, 255), y) + 2.0f * in(clamp(x, 0, 255), y) +
                            in(clamp(x + 1, 0, 255), y));
    out(x, y) = 0.25f * (blur_x(x, clamp(y - 1, 0, 255)) + 2.0f * blur_x(x, y) +
                         blur_x(x, clamp(y + 1, 0, 255)));
    out.set_estimates({{0, 256}, {0, 256}});
    Pipeline pipe(out);
    FuncGraphInfo dag = analyze_func_graph(pipe, x86_t, hw32);
    ScheduleTree seed = safe_root_schedule(dag, x86_t, hw32);

    const TacticContext tctx = TacticContext{dag, nullptr, x86_t, hm32, tuning}.with_baseline(&seed);
    TacticalBeamConfig bcfg;
    bcfg.max_depth = 2;
    bcfg.beam_width = 4;
    bcfg.max_expansions = 24;
    bcfg.subgraph_id = 0;
    const auto chained = expand_tactical_beam(tctx, {seed}, TacticRegistry::default_registry(), bcfg);
    PGAS_CHECK(!chained.empty());
    bool saw_multi_step = false;
    for (const ScheduleMove &mv : chained) {
        if (mv.tactic_name.find('+') != std::string::npos) {
            saw_multi_step = true;
            break;
        }
    }
    PGAS_CHECK(saw_multi_step);
    return true;
}

PGAS_TEST(phase2_pyramid_octave_rvar_cone_and_cascaded_chain) {
    const Target x86_t = fixed_cpu_target();
    const Target cuda_t("x86-64-linux-cuda-cuda_capability_80");
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    const HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t, false);
    const TuningConfig tuning;
    const HardwareModel cpu_hm = HardwareModel::from_profile(x86_t, cpu_hw, tuning);
    const HardwareModel gpu_hm = HardwareModel::from_profile(cuda_t, gpu_hw, tuning);
    const TacticRegistry &reg = TacticRegistry::default_registry();

    // 1. Multi-octave 3D pyramid exercises CpuOctaveLayout and GpuOctaveSchedule.
    {
        Var x("x"), y("y"), c("c");
        ImageParam in(Float(32), 3, "p2_in");
        in.set_estimates({{0, 512}, {0, 512}, {0, 4}});
        Func d1("p2_d1"), d2("p2_d2"), out("p2_out");
        d1(x, y, c) = 0.25f * (in(clamp(2 * x, 0, 511), clamp(2 * y, 0, 511), c) +
                               in(clamp(2 * x + 1, 0, 511), clamp(2 * y, 0, 511), c) +
                               in(clamp(2 * x, 0, 511), clamp(2 * y + 1, 0, 511), c) +
                               in(clamp(2 * x + 1, 0, 511), clamp(2 * y + 1, 0, 511), c));
        d2(x, y, c) = 0.25f * (d1(clamp(2 * x, 0, 255), clamp(2 * y, 0, 255), c) +
                               d1(clamp(2 * x + 1, 0, 255), clamp(2 * y, 0, 255), c) +
                               d1(clamp(2 * x, 0, 255), clamp(2 * y + 1, 0, 255), c) +
                               d1(clamp(2 * x + 1, 0, 255), clamp(2 * y + 1, 0, 255), c));
        out(x, y, c) = d2(x / 4, y / 4, c) + d1(x / 2, y / 2, c);
        out.set_estimates({{0, 512}, {0, 512}, {0, 4}});
        Pipeline pipe(out);

        {
            FuncGraphInfo dag = analyze_func_graph(pipe, x86_t, cpu_hw);
            ScheduleTree seed = safe_root_schedule(dag, x86_t, cpu_hw);
            const std::vector<ScheduleMove> moves = reg.propose_legal_moves(
                TacticContext{dag, nullptr, x86_t, cpu_hm, tuning}.with_baseline(&seed), seed);
            bool saw_cpu_octave = false;
            for (const ScheduleMove &mv : moves) {
                if (mv.tactic_name == "SchedulePyramid:CpuOctaveLayout") {
                    const FuncScheduleSpec *d1s = mv.candidate.find_func(d1.name());
                    const FuncScheduleSpec *d2s = mv.candidate.find_func(d2.name());
                    if ((d1s && d1s->never_partition_all && d1s->storage_order.size() == 3 &&
                         d1s->storage_order[0] == "x" && d1s->storage_order[1] == "c") ||
                        (d2s && d2s->never_partition_all && d2s->storage_order.size() == 3 &&
                         d2s->storage_order[0] == "x" && d2s->storage_order[1] == "c")) {
                        saw_cpu_octave = true;
                    }
                }
            }
            PGAS_CHECK(saw_cpu_octave);
        }
        {
            FuncGraphInfo dag = analyze_func_graph(pipe, cuda_t, gpu_hw);
            ScheduleTree seed = safe_root_schedule(dag, cuda_t, gpu_hw);
            const std::vector<ScheduleMove> moves = reg.propose_legal_moves(
                TacticContext{dag, nullptr, cuda_t, gpu_hm, tuning}.with_baseline(&seed), seed);
            bool saw_gpu_octave = false;
            for (const ScheduleMove &mv : moves) {
                if (mv.tactic_name == "SchedulePyramid:GpuOctaveSchedule") {
                    const FuncScheduleSpec *d1s = mv.candidate.find_func(d1.name());
                    const FuncScheduleSpec *d2s = mv.candidate.find_func(d2.name());
                    if ((d1s && d1s->never_partition_all) || (d2s && d2s->never_partition_all)) {
                        saw_gpu_octave = true;
                    }
                }
            }
            PGAS_CHECK(saw_gpu_octave);
        }
    }

    // 2. Coupled RVar producer cone: prep -> filt -> red (RDom over 64).
    {
        Var x("x"), y("y"), c("c");
        ImageParam in(Float(32), 3, "rc_in");
        in.set_estimates({{0, 128}, {0, 128}, {0, 64}});
        Func prep("rc_prep"), filt("rc_filt"), red("rc_red");
        prep(x, y, c) = in(x, y, c) * 2.0f + 1.0f;
        filt(x, y, c) = 0.5f * (prep(clamp(x - 1, 0, 127), y, c) + prep(clamp(x + 1, 0, 127), y, c));
        RDom r(0, 64, "rk");
        red(x, y) = 0.0f;
        red(x, y) += filt(x, y, r) * 0.125f;
        red.set_estimates({{0, 128}, {0, 128}});
        Pipeline pipe(red);

        FuncGraphInfo dag = analyze_func_graph(pipe, x86_t, cpu_hw);
        ScheduleTree seed = safe_root_schedule(dag, x86_t, cpu_hw);
        const std::vector<ScheduleMove> moves = reg.propose_legal_moves(
            TacticContext{dag, nullptr, x86_t, cpu_hm, tuning}.with_baseline(&seed), seed);
        bool saw_coupled_cone = false;
        for (const ScheduleMove &mv : moves) {
            if (mv.tactic_name == "StageOperand:CoupledRVarCone") {
                const FuncScheduleSpec *fs = mv.candidate.find_func(filt.name());
                const FuncScheduleSpec *ps = mv.candidate.find_func(prep.name());
                if (fs && ps && fs->placement == PlacementKind::ComputeAt &&
                    ps->placement == PlacementKind::ComputeAt &&
                    fs->compute_at_func == red.name() && ps->compute_at_func == red.name() &&
                    fs->compute_at_var == ps->compute_at_var) {
                    saw_coupled_cone = true;
                }
            }
        }
        PGAS_CHECK(saw_coupled_cone);
    }

    // 3. Cascaded chain anchor: small single-consumer producer attached inside realized intermediate.
    {
        Var x("x"), y("y");
        ImageParam in(Float(32), 2, "cc_in");
        in.set_estimates({{0, 256}, {0, 256}});
        Func s0("cc_s0"), s1("cc_s1"), out("cc_out");
        s0(x, y) = 0.25f * (in(clamp(x - 1, 0, 255), y) + 2.0f * in(clamp(x, 0, 255), y) +
                            in(clamp(x + 1, 0, 255), y));
        s1(x, y) = 0.25f * (s0(x, clamp(y - 1, 0, 255)) + 2.0f * s0(x, clamp(y, 0, 255)) +
                            s0(x, clamp(y + 1, 0, 255)));
        out(x, y) = 0.5f * (s1(clamp(x - 1, 0, 255), y) + s1(clamp(x + 1, 0, 255), y));
        out.set_estimates({{0, 256}, {0, 256}});
        Pipeline pipe(out);

        FuncGraphInfo dag = analyze_func_graph(pipe, x86_t, cpu_hw);
        ScheduleTree seed = safe_root_schedule(dag, x86_t, cpu_hw);
        const std::vector<ScheduleMove> moves = reg.propose_legal_moves(
            TacticContext{dag, nullptr, x86_t, cpu_hm, tuning}.with_baseline(&seed), seed);
        bool saw_cascaded_chain = false;
        for (const ScheduleMove &mv : moves) {
            if (mv.tactic_name == "FuseSubgraph:CascadedChain") {
                const FuncScheduleSpec *s0s = mv.candidate.find_func(s0.name());
                if (s0s && s0s->placement == PlacementKind::ComputeAt &&
                    s0s->compute_at_func == s1.name() && s0s->memory_type == MemoryType::Stack) {
                    saw_cascaded_chain = true;
                }
            }
        }
        PGAS_CHECK(saw_cascaded_chain);
    }
    return true;
}

PGAS_TEST(phase3_transpose_scan_sibling_staging_and_warp_scatter) {
    const Target x86_t = fixed_cpu_target();
    const Target cuda_t("x86-64-linux-cuda-cuda_capability_80");
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    const HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t, false);
    const TuningConfig tuning;
    const HardwareModel cpu_hm = HardwareModel::from_profile(x86_t, cpu_hw, tuning);
    const HardwareModel gpu_hm = HardwareModel::from_profile(cuda_t, gpu_hw, tuning);
    const TacticRegistry &reg = TacticRegistry::default_registry();

    // 1. Sequential recurrence -> transpose: CPU double-vectorized strip co-tiling and GPU warp-lane Heap + shared transpose.
    {
        Var x("x"), y("y"), c("c");
        ImageParam in(Float(32), 3, "ts_in");
        in.set_estimates({{0, 256}, {0, 256}, {0, 3}});
        Func blur("ts_blur"), tr("ts_tr");
        blur(x, y, c) = undef<float>();
        blur(x, 0, c) = in(x, 0, c);
        RDom ry(1, 255, "ts_ry");
        blur(x, ry, c) = 0.9f * blur(x, ry - 1, c) + 0.1f * in(x, ry, c);
        tr(x, y, c) = blur(y, x, c);
        tr.set_estimates({{0, 256}, {0, 256}, {0, 3}});
        Pipeline pipe(tr);

        {
            FuncGraphInfo dag = analyze_func_graph(pipe, x86_t, cpu_hw);
            ScheduleTree seed = safe_root_schedule(dag, x86_t, cpu_hw);
            const std::vector<ScheduleMove> moves = reg.propose_legal_moves(
                TacticContext{dag, nullptr, x86_t, cpu_hm, tuning}.with_baseline(&seed), seed);
            bool saw_cpu_ts = false;
            for (const ScheduleMove &mv : moves) {
                if (mv.tactic_name == "TuneLoops:TransposeScanTiling") {
                    const FuncScheduleSpec *bs = mv.candidate.find_func(blur.name());
                    const FuncScheduleSpec *ts = mv.candidate.find_func(tr.name());
                    if (bs && ts && bs->placement == PlacementKind::ComputeAt &&
                        bs->compute_at_func == tr.name() && !ts->stages.empty()) {
                        int vec_count = 0;
                        for (const LoopBinding &lb : ts->stages[0].bindings) {
                            if (lb.annotation == LoopAnnotation::Vectorize) {
                                ++vec_count;
                            }
                        }
                        if (vec_count >= 2) {
                            saw_cpu_ts = true;
                        }
                    }
                }
            }
            PGAS_CHECK(saw_cpu_ts);
        }
        {
            FuncGraphInfo dag = analyze_func_graph(pipe, cuda_t, gpu_hw);
            ScheduleTree seed = safe_root_schedule(dag, cuda_t, gpu_hw);
            const std::vector<ScheduleMove> moves = reg.propose_legal_moves(
                TacticContext{dag, nullptr, cuda_t, gpu_hm, tuning}.with_baseline(&seed), seed);
            bool saw_gpu_ts = false;
            for (const ScheduleMove &mv : moves) {
                if (mv.tactic_name == "TuneLoops:TransposeScanTiling") {
                    const FuncScheduleSpec *bs = mv.candidate.find_func(blur.name());
                    if (bs && bs->placement == PlacementKind::ComputeAt &&
                        bs->compute_at_func == tr.name() && bs->memory_type == MemoryType::Heap &&
                        has_staging(*bs, StagingKind::WrapEdge)) {
                        saw_gpu_ts = true;
                    }
                }
            }
            PGAS_CHECK(saw_gpu_ts);
        }
    }

    // 2. Compact GPU scatter histogram triggers ParallelizeReduction:WarpLaneScatter.
    {
        Var x("x"), b("b");
        ImageParam img(Int(32), 2, "wl_img");
        img.set_estimates({{0, 256}, {0, 256}});
        RDom r(0, 256, 0, 256, "wl_r");
        Func hist("wl_hist");
        hist(b) = 0;
        hist(clamp(img(r.x, r.y), 0, 255)) += 1;
        hist.set_estimates({{0, 256}});
        Pipeline pipe(hist);

        FuncGraphInfo dag = analyze_func_graph(pipe, cuda_t, gpu_hw);
        ScheduleTree seed = safe_root_schedule(dag, cuda_t, gpu_hw);
        const std::vector<ScheduleMove> moves = reg.propose_legal_moves(
            TacticContext{dag, nullptr, cuda_t, gpu_hm, tuning}.with_baseline(&seed), seed);
        bool saw_warp_scatter = false;
        for (const ScheduleMove &mv : moves) {
            if (mv.tactic_name == "ParallelizeReduction:WarpLaneScatter") {
                const FuncScheduleSpec *hs = mv.candidate.find_func(hist.name());
                if (hs && hs->stages.size() >= 2 && hs->stages[1].use_atomic) {
                    saw_warp_scatter = true;
                }
            }
        }
        PGAS_CHECK(saw_warp_scatter);
    }

    // 3. Seed-mode MaxRegisters fires on high-register-pressure CUDA root kernels.
    {
        Var x("x"), y("y");
        ImageParam a(Float(32), 2, "mr_a"), b(Float(32), 2, "mr_b");
        a.set_estimates({{0, 128}, {0, 128}});
        b.set_estimates({{0, 128}, {0, 128}});
        RDom k(0, 128, "mr_k");
        Func c("mr_c");
        c(x, y) = 0.0f;
        c(x, y) += a(k, y) * b(x, k);
        c.set_estimates({{0, 128}, {0, 128}});
        Pipeline pipe(c);

        FuncGraphInfo dag = analyze_func_graph(pipe, cuda_t, gpu_hw);
        ScheduleTree seed = safe_root_schedule(dag, cuda_t, gpu_hw);
        const std::vector<ScheduleMove> moves = reg.propose_legal_moves(
            TacticContext{dag, nullptr, cuda_t, gpu_hm, tuning}.with_baseline(&seed), seed);
        bool saw_max_regs = false;
        for (const ScheduleMove &mv : moves) {
            if (mv.tactic_name == "TuneExecution:MaxRegisters") {
                const FuncScheduleSpec *cs = mv.candidate.find_func(c.name());
                if (cs && cs->max_registers() > 0) {
                    saw_max_regs = true;
                }
            }
        }
        PGAS_CHECK(saw_max_regs);
    }
    return true;
}

PGAS_TEST(gpu_edge_operand_skips_zero_spatial_reuse_and_split_cone_legality) {
    const Target cuda_t("x86-64-linux-cuda-cuda_capability_80");
    const HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t, false);
    const TuningConfig tuning;
    const HardwareModel gpu_hm = HardwareModel::from_profile(cuda_t, gpu_hw, tuning);
    const TacticRegistry &reg = TacticRegistry::default_registry();

    // 1. RGB->luma `in(x, y, 0..2) -> gray` has 1x1 spatial span (zero cross-thread reuse):
    //    `StageOperand:EdgeOperand` must not stage `in` into `GPUShared`/`GPUSharedAsync`.
    {
        Var x("x"), y("y");
        ImageParam in(Float(32), 3, "rgb_in");
        in.set_estimates({{0, 256}, {0, 256}, {0, 3}});
        Func gray("rgb_gray"), out("rgb_out");
        gray(x, y) = 0.299f * in(x, y, 0) + 0.587f * in(x, y, 1) + 0.114f * in(x, y, 2);
        out(x, y) = gray(clamp(x - 1, 0, 255), y) + gray(clamp(x + 1, 0, 255), y);
        out.set_estimates({{0, 256}, {0, 256}});
        Pipeline pipe(out);

        FuncGraphInfo dag = analyze_func_graph(pipe, cuda_t, gpu_hw);
        ScheduleTree seed = safe_root_schedule(dag, cuda_t, gpu_hw);
        const std::vector<ScheduleMove> moves = reg.propose_legal_moves(
            TacticContext{dag, nullptr, cuda_t, gpu_hm, tuning}.with_baseline(&seed), seed);
        for (const ScheduleMove &mv : moves) {
            if (mv.tactic_name == "StageOperand:EdgeOperand") {
                PGAS_CHECK(mv.target_func != "rgb_in_im" && mv.target_func != in.name());
            }
        }
    }

    // 2. A `SplitCone` whose consumer is computed outside the clone's `compute_at_var` loop
    //    must be dropped by `legalize_schedule`.
    {
        const Target cpu_t = fixed_cpu_target();
        const HardwareProfile cpu_hw = fixed_cpu_hw();
        Var x("x"), y("y");
        ImageParam in(Float(32), 2, "sc_leg_in");
        in.set_estimates({{0, 128}, {0, 128}});
        Func g("sc_leg_g"), by("sc_leg_by"), out("sc_leg_out");
        g(x, y) = in(clamp(x, 0, 127), clamp(y, 0, 127)) * 2.0f;
        by(x, y) = g(x, clamp(y - 1, 0, 127)) + g(x, clamp(y + 1, 0, 127));
        out(x, y) = g(x, y) - by(x, y);
        out.set_estimates({{0, 128}, {0, 128}});
        Pipeline pipe(out);

        FuncGraphInfo dag = analyze_func_graph(pipe, cpu_t, cpu_hw);
        ScheduleTree tree = safe_root_schedule(dag, cpu_t, cpu_hw);
        FuncScheduleSpec *gs = tree.find_func(g.name());
        FuncScheduleSpec *bys = tree.find_func(by.name());
        FuncScheduleSpec *os = tree.find_func(out.name());
        PGAS_CHECK(gs && bys && os && !os->stages.empty());
        // `by` stays at ComputeRoot (outside `out`'s inner loop), while `SplitCone` anchors at `out`.
        bys->placement = PlacementKind::ComputeRoot;
        gs->placement = PlacementKind::ComputeInline;
        gs->stages.clear();
        StagingSpec bad_clone;
        bad_clone.kind = StagingKind::SplitCone;
        bad_clone.consumer_funcs = {by.name()};
        bad_clone.anchor_func = out.name();
        bad_clone.compute_at_var = os->stages[0].reorder_vars.back();
        gs->stagings.push_back(std::move(bad_clone));

        legalize_schedule(tree, dag, nullptr, cpu_t, cpu_hw);
        PGAS_CHECK(!has_staging(*gs, StagingKind::SplitCone));
    }
    return true;
}

PGAS_TEST(universal_hierarchical_tactics_multi_output_transpose_reduction_and_scatter) {
    const Target host_t = get_host_target();
    HardwareProfile host_hw = HardwareProfile::probe_for_target(host_t, /*allow_host_probe=*/true);
    host_hw.core_topology.performance_cores = (std::max)(4, host_hw.core_topology.performance_cores);
    const Target cuda_t("x86-64-linux-cuda-cuda_capability_80");
    const HardwareProfile cuda_hw = load_hw_profile("cuda_sm80.json");
    const Target metal_t("arm-64-macos-metal");
    const HardwareProfile metal_hw = load_hw_profile("apple_m5_max_metal.json");
    const TuningConfig tuning;
    const HardwareModel host_hm = HardwareModel::from_profile(host_t, host_hw, tuning);
    const HardwareModel cuda_hm = HardwareModel::from_profile(cuda_t, cuda_hw, tuning);
    const HardwareModel metal_hm = HardwareModel::from_profile(metal_t, metal_hw, tuning);
    const TacticRegistry &reg = TacticRegistry::default_registry();

    // 1. Multi-output root `compute_with` (`FuseSubgraph:MultiOutputComputeWith`).
    {
        Var x("x"), y("y");
        ImageParam in(Float(32), 2, "uht_mo_in");
        in.set_estimates({{0, 128}, {0, 128}});
        auto make_multi_out = [&]() {
            Func src("uht_mo_src"), gx("uht_mo_gx"), gy("uht_mo_gy");
            src(x, y) = in(clamp(x, 0, 127), clamp(y, 0, 127)) * 1.5f + 0.25f;
            gx(x, y) = src(x + 1, y) - src(x - 1, y);
            gy(x, y) = src(x, y + 1) - src(x, y - 1);
            gx.set_estimates({{0, 128}, {0, 128}});
            gy.set_estimates({{0, 128}, {0, 128}});
            return std::make_tuple(Pipeline({gx, gy}), gx.name(), gy.name());
        };

        auto [pipe, gx_name, gy_name] = make_multi_out();
        FuncGraphInfo dag = analyze_func_graph(pipe, host_t, host_hw, tuning);
        ScheduleTree seed = safe_root_schedule(dag, host_t, host_hw);
        const std::vector<ScheduleMove> moves = reg.propose_legal_moves(
            TacticContext{dag, nullptr, host_t, host_hm, tuning}.with_baseline(&seed), seed);

        const ScheduleTree *cw_cand = nullptr;
        for (const ScheduleMove &mv : moves) {
            if (mv.tactic_name == "FuseSubgraph:MultiOutputComputeWith") {
                const FuncScheduleSpec *gxs = mv.candidate.find_func(gx_name);
                const FuncScheduleSpec *gys = mv.candidate.find_func(gy_name);
                if ((gxs && !gxs->compute_with_func.empty()) ||
                    (gys && !gys->compute_with_func.empty())) {
                    cw_cand = &mv.candidate;
                    break;
                }
            }
        }
        PGAS_CHECK(cw_cand != nullptr);

        Buffer<float> in_buf(128, 128);
        for (int j = 0; j < 128; ++j) {
            for (int i = 0; i < 128; ++i) {
                in_buf(i, j) = 0.05f * static_cast<float>((i * 3 + j * 7) % 53);
            }
        }
        in.set(in_buf);

        auto [ref_pipe, _rx, _ry] = make_multi_out();
        Buffer<float> ref_gx(128, 128), ref_gy(128, 128);
        ref_pipe.realize(Realization({ref_gx, ref_gy}), host_t);

        cw_cand->apply_to_pipeline(pipe, host_t);
        Buffer<float> out_gx(128, 128), out_gy(128, 128);
        pipe.realize(Realization({out_gx, out_gy}), host_t);
        for (int j = 0; j < 128; ++j) {
            for (int i = 0; i < 128; ++i) {
                PGAS_CHECK(std::abs(out_gx(i, j) - ref_gx(i, j)) <= 1e-5f);
                PGAS_CHECK(std::abs(out_gy(i, j) - ref_gy(i, j)) <= 1e-5f);
            }
        }
    }

    // 2. 1D axis-table hoisting (`StageOperand:EdgeOperand` via `reuse_ratio >= 2`) on `cuda_sm80`.
    {
        Var x("x"), y("y");
        ImageParam in(Float(32), 2, "uht_ax_in");
        in.set_estimates({{0, 256}, {0, 256}});
        Func coord_x("uht_ax_coord_x"), warp("uht_ax_warp");
        coord_x(x) = sin(cast<float>(x) * 0.05f);
        warp(x, y) = in(clamp(x, 0, 255), clamp(y, 0, 255)) + coord_x(x);
        warp.set_estimates({{0, 256}, {0, 256}});
        Pipeline pipe(warp);

        FuncGraphInfo dag = analyze_func_graph(pipe, cuda_t, cuda_hw, tuning);
        ScheduleTree seed = generate_baseline_schedule(dag, cuda_t, cuda_hw);
        if (FuncScheduleSpec *ws = seed.find_func(warp.name())) {
            ScopeTilePlan plan = ScopeTilePlan::for_hierarchy(cuda_hm.hierarchy);
            plan.workgroup_x = 16;
            plan.workgroup_y = 8;
            apply_stage_schedules(*ws, *dag.find_node(warp.name()), nullptr, cuda_t, cuda_hw, plan,
                                  tuning.grammar);
        }
        const std::vector<ScheduleMove> moves = reg.propose_legal_moves(
            TacticContext{dag, nullptr, cuda_t, cuda_hm, tuning}.with_baseline(&seed), seed);

        bool saw_axis_shared = false;
        for (const ScheduleMove &mv : moves) {
            if (mv.tactic_name == "StageOperand:EdgeOperand") {
                const FuncScheduleSpec *cs = mv.candidate.find_func(coord_x.name());
                if (!cs) continue;
                for (const StagingSpec &vn : cs->stagings) {
                    if (vn.kind == StagingKind::WrapEdge &&
                        (vn.memory_type == MemoryType::GPUShared ||
                         vn.memory_type == MemoryType::GPUSharedAsync)) {
                        saw_axis_shared = true;
                        break;
                    }
                }
            }
        }
        PGAS_CHECK(saw_axis_shared);
    }

    // 3. `T x T` Transpose Tile (`StageOperand:TransposeTile`) on CPU (`Stack`) and GPU (`GPUShared`).
    {
        Var x("x"), y("y");
        ImageParam in(Float(32), 2, "uht_tr_in");
        in.set_estimates({{0, 256}, {0, 256}});
        auto make_transpose = [&]() {
            Func src("uht_tr_src"), out("uht_tr_out");
            src(x, y) = in(clamp(x, 0, 255), clamp(y, 0, 255)) * 1.25f + 0.5f;
            out(x, y) = src(y, x);
            out.set_estimates({{0, 256}, {0, 256}});
            return std::make_pair(Pipeline(out), src.name());
        };

        // CPU `Stack` `WrapEdge` + live execution check.
        {
            auto [pipe, src_name] = make_transpose();
            FuncGraphInfo dag = analyze_func_graph(pipe, host_t, host_hw, tuning);
            ScheduleTree seed = safe_root_schedule(dag, host_t, host_hw);
            const std::vector<ScheduleMove> moves = reg.propose_legal_moves(
                TacticContext{dag, nullptr, host_t, host_hm, tuning}.with_baseline(&seed), seed);

            const ScheduleTree *tr_cpu_cand = nullptr;
            for (const ScheduleMove &mv : moves) {
                if (mv.tactic_name == "StageOperand:TransposeTile") {
                    const FuncScheduleSpec *ss = mv.candidate.find_func(src_name);
                    if (!ss) continue;
                    for (const StagingSpec &vn : ss->stagings) {
                        if (vn.kind == StagingKind::WrapEdge &&
                            vn.memory_type == MemoryType::Stack) {
                            tr_cpu_cand = &mv.candidate;
                            break;
                        }
                    }
                    if (tr_cpu_cand != nullptr) break;
                }
            }
            PGAS_CHECK(tr_cpu_cand != nullptr);

            Buffer<float> in_buf(256, 256);
            for (int j = 0; j < 256; ++j) {
                for (int i = 0; i < 256; ++i) {
                    in_buf(i, j) = static_cast<float>(i) * 0.25f - static_cast<float>(j) * 0.125f;
                }
            }
            in.set(in_buf);

            tr_cpu_cand->apply_to_pipeline(pipe, host_t);
            Buffer<float> out_buf(256, 256);
            pipe.realize(out_buf, host_t);
            for (int j = 0; j < 256; ++j) {
                for (int i = 0; i < 256; ++i) {
                    const float expected = in_buf(j, i) * 1.25f + 0.5f;
                    PGAS_CHECK(std::abs(out_buf(i, j) - expected) <= 1e-5f);
                }
            }
        }

        // GPU `GPUShared` `WrapEdge` check.
        {
            auto [pipe, src_name] = make_transpose();
            FuncGraphInfo dag = analyze_func_graph(pipe, cuda_t, cuda_hw, tuning);
            ScheduleTree seed = safe_root_schedule(dag, cuda_t, cuda_hw);
            const std::vector<ScheduleMove> moves = reg.propose_legal_moves(
                TacticContext{dag, nullptr, cuda_t, cuda_hm, tuning}.with_baseline(&seed), seed);

            bool saw_gpu_tr_tile = false;
            for (const ScheduleMove &mv : moves) {
                if (mv.tactic_name == "StageOperand:TransposeTile") {
                    const FuncScheduleSpec *ss = mv.candidate.find_func(src_name);
                    if (!ss) continue;
                    for (const StagingSpec &vn : ss->stagings) {
                        if (vn.kind == StagingKind::WrapEdge &&
                            vn.memory_type == MemoryType::GPUShared) {
                            saw_gpu_tr_tile = true;
                            break;
                        }
                    }
                }
            }
            PGAS_CHECK(saw_gpu_tr_tile);
        }
    }

    // 4a. Two-level register-chunked column reduction (`TileReduction:RegChunkedCol`) on CPU.
    {
        Var x("x");
        ImageParam img(Float(32), 2, "uht_rc_img");
        img.set_estimates({{0, 256}, {0, 128}});
        RDom ry(0, 128, "uht_ry");
        Func col_sum("uht_col_sum");
        col_sum(x) = 0.0f;
        col_sum(x) += img(x, ry);
        col_sum.set_estimates({{0, 256}});
        Pipeline pipe(col_sum);

        FuncGraphInfo dag = analyze_func_graph(pipe, host_t, host_hw, tuning);
        ScheduleTree seed = safe_root_schedule(dag, host_t, host_hw);
        const std::vector<ScheduleMove> moves = reg.propose_legal_moves(
            TacticContext{dag, nullptr, host_t, host_hm, tuning}.with_baseline(&seed), seed);

        const ScheduleTree *rc_cand = nullptr;
        for (const ScheduleMove &mv : moves) {
            if (mv.tactic_name == "TileReduction:RegChunkedCol") {
                rc_cand = &mv.candidate;
                break;
            }
        }
        PGAS_CHECK(rc_cand != nullptr);

        Buffer<float> img_buf(256, 128);
        for (int j = 0; j < 128; ++j) {
            for (int i = 0; i < 256; ++i) {
                img_buf(i, j) = 0.0625f * static_cast<float>((i + 2 * j) % 17);
            }
        }
        img.set(img_buf);

        rc_cand->apply_to_pipeline(pipe, host_t);
        Buffer<float> out_buf(256);
        pipe.realize(out_buf, host_t);
        for (int i = 0; i < 256; ++i) {
            float expected = 0.0f;
            for (int j = 0; j < 128; ++j) {
                expected += img_buf(i, j);
            }
            PGAS_CHECK(std::abs(out_buf(i) - expected) <= 1e-4f);
        }
    }

    // 4b. Unified-GPU split `rfactor` (`ParallelizeReduction:SplitRFactorHost`) on Metal.
    {
        Var y("y");
        ImageParam img(Float(32), 2, "uht_srf_img");
        img.set_estimates({{0, 512}, {0, 4}});
        RDom rx(0, 512, "uht_rx");
        Func row_sum("uht_row_sum");
        row_sum(y) = 0.0f;
        row_sum(y) += img(rx, y);
        row_sum.set_estimates({{0, 4}});
        Pipeline pipe(row_sum);

        FuncGraphInfo dag = analyze_func_graph(pipe, metal_t, metal_hw, tuning);
        ScheduleTree seed = safe_root_schedule(dag, metal_t, metal_hw);
        const std::vector<ScheduleMove> moves = reg.propose_legal_moves(
            TacticContext{dag, nullptr, metal_t, metal_hm, tuning}.with_baseline(&seed), seed);

        const ScheduleTree *srf_cand = nullptr;
        for (const ScheduleMove &mv : moves) {
            if (mv.tactic_name == "ParallelizeReduction:SplitRFactorHost") {
                srf_cand = &mv.candidate;
                break;
            }
        }
        PGAS_CHECK(srf_cand != nullptr);

        srf_cand->apply_to_pipeline(pipe, metal_t);
        Module mod = pipe.compile_to_module(
            pipe.infer_arguments(), "uht_split_rfactor_metal", metal_t.with_feature(Target::NoRuntime));
        PGAS_CHECK(!mod.functions().empty());
    }

    // 4c. Injective bounding-box scatter (`ParallelizeReduction:InjectiveScatter`) on CPU.
    {
        Var x("x"), y("y");
        ImageParam x0(Int(32), 1, "uht_is_x0"), y0(Int(32), 1, "uht_is_y0");
        ImageParam val(Float(32), 1, "uht_is_val");
        x0.set_estimates({{0, 3}});
        y0.set_estimates({{0, 3}});
        val.set_estimates({{0, 3}});
        auto make_scatter = [&]() {
            Func canvas("uht_is_canvas");
            canvas(x, y) = 0.0f;
            RDom r(0, 16, 0, 16, 0, 3, "uht_is_r");
            canvas(clamp(x0(r.z), 0, 47) + r.x, clamp(y0(r.z), 0, 47) + r.y) = val(r.z);
            canvas.set_estimates({{0, 64}, {0, 64}});
            return std::make_tuple(Pipeline(canvas), canvas.name(), r.z.name());
        };

        auto [pipe, canvas_name, rz_name] = make_scatter();
        FuncGraphInfo dag = analyze_func_graph(pipe, host_t, host_hw, tuning);
        ScheduleTree seed = safe_root_schedule(dag, host_t, host_hw);
        const std::vector<ScheduleMove> moves = reg.propose_legal_moves(
            TacticContext{dag, nullptr, host_t, host_hm, tuning}.with_baseline(&seed), seed);

        const ScheduleTree *inj_cand = nullptr;
        for (const ScheduleMove &mv : moves) {
            if (mv.tactic_name == "ParallelizeReduction:InjectiveScatter") {
                const FuncScheduleSpec *cs = mv.candidate.find_func(canvas_name);
                if (!cs || cs->stages.size() < 2) continue;
                const StageScheduleSpec &ust = cs->stages[1];
                if (!ust.allow_race_conditions || ust.reorder_vars.empty() ||
                    !dim_name_matches(ust.reorder_vars.back(), rz_name)) {
                    continue;
                }
                bool rz_kept_serial = true;
                for (const LoopBinding &lb : ust.bindings) {
                    if (dim_name_matches(lb.var, rz_name) &&
                        lb.annotation != LoopAnnotation::Serial) {
                        rz_kept_serial = false;
                        break;
                    }
                }
                if (rz_kept_serial) {
                    inj_cand = &mv.candidate;
                    break;
                }
            }
        }
        PGAS_CHECK(inj_cand != nullptr);

        // Overlapping boxes across `r.z = 0, 1, 2` verify deterministic outer-serial order.
        Buffer<int32_t> x0_buf(3), y0_buf(3);
        Buffer<float> val_buf(3);
        x0_buf(0) = 4;
        y0_buf(0) = 6;
        val_buf(0) = 1.25f;
        x0_buf(1) = 12;
        y0_buf(1) = 14;
        val_buf(1) = 3.75f;
        x0_buf(2) = 10;
        y0_buf(2) = 10;
        val_buf(2) = -2.5f;
        x0.set(x0_buf);
        y0.set(y0_buf);
        val.set(val_buf);

        auto [ref_pipe, _rc, _rrz] = make_scatter();
        Buffer<float> ref_out(64, 64);
        ref_pipe.realize(ref_out, host_t);

        inj_cand->apply_to_pipeline(pipe, host_t);
        Buffer<float> sched_out(64, 64);
        pipe.realize(sched_out, host_t);
        for (int j = 0; j < 64; ++j) {
            for (int i = 0; i < 64; ++i) {
                PGAS_CHECK(sched_out(i, j) == ref_out(i, j));
            }
        }
    }
    return true;
}

// O(1) `compute_anchored_func_mask` and `compute_attached_host_mask` parity with
// `nothing_anchored_to` and `has_upstream_attached_producers` across `compute_at`,
// `store_at`, `compute_with`, `StagingSpec`, and `PrefetchSpec` anchors.
PGAS_TEST(anchored_func_mask_parity) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();

    Var x("x"), y("y");
    ImageParam in(Float(32), 2, "afm_in");
    in.set_estimates({{0, 128}, {0, 128}});
    Func f0("afm_f0"), f1("afm_f1"), f2("afm_f2"), f3("afm_f3"), f4("afm_f4"), out("afm_out");
    f0(x, y) = in(clamp(x, 0, 127), clamp(y, 0, 127)) + 1.0f;
    f1(x, y) = 0.5f * (f0(x, clamp(y - 1, 0, 127)) + f0(x, clamp(y + 1, 0, 127)));
    f2(x, y) = f0(x, y) * 2.0f;
    f3(x, y) = f1(x, y) + f2(x, y);
    f4(x, y) = f3(x, y) + 0.25f;
    out(x, y) = f3(x, y) * f4(x, y);
    out.set_estimates({{0, 128}, {0, 128}});

    Pipeline pipe(out);
    const FuncGraphInfo dag = analyze_func_graph(pipe, cpu_t, cpu_hw);
    ScheduleTree tree = safe_root_schedule(dag, cpu_t, cpu_hw);

    auto check_mask_parity = [&]() {
        const FuncBitSet anchored = compute_anchored_func_mask(dag, tree);
        const FuncBitSet attached_hosts = compute_attached_host_mask(dag, tree);
        for (const FuncNode &fn : dag.nodes) {
            const bool exp_anchored = !nothing_anchored_to(tree, fn.name);
            const bool exp_attached = has_upstream_attached_producers(tree, fn.name);
            if (anchored.test(fn.topo_index) != exp_anchored ||
                attached_hosts.test(fn.topo_index) != exp_attached) {
                return false;
            }
        }
        return true;
    };

    PGAS_CHECK(check_mask_parity());

    // 1. `compute_at` anchor.
    const FuncNode *out_n = dag.find_node(out.name());
    const FuncNode *f3_n = dag.find_node(f3.name());
    const FuncNode *f1_n = dag.find_node(f1.name());
    const FuncNode *f2_n = dag.find_node(f2.name());
    const FuncNode *f0_n = dag.find_node(f0.name());
    const FuncNode *f4_n = dag.find_node(f4.name());
    PGAS_CHECK(out_n && f3_n && f1_n && f2_n && f0_n && f4_n);
    const FuncScheduleSpec *out_s = tree.spec_for(*out_n);
    PGAS_CHECK(out_s && !out_s->stages.empty() && !out_s->stages[0].reorder_vars.empty());
    const std::string outer_v = out_s->stages[0].reorder_vars.back();
    const std::string inner_v =
        out_s->stages[0].reorder_vars.size() >= 2 ?
            out_s->stages[0].reorder_vars[out_s->stages[0].reorder_vars.size() - 2] :
            outer_v;

    PGAS_CHECK(place_compute_at(tree, dag, f4_n->topo_index, out.name(), outer_v,
                                MemoryType::Stack, false));
    PGAS_CHECK(check_mask_parity());

    // 2. `store_at` / `compute_at` sliding-window anchor.
    if (inner_v != outer_v) {
        PGAS_CHECK(place_sliding_window(tree, dag, f3_n->topo_index, out.name(), outer_v, inner_v,
                                        "y", 4));
        PGAS_CHECK(check_mask_parity());
    }

    // 3. `compute_with` sibling anchor.
    tree.funcs[static_cast<size_t>(f1_n->topo_index)].compute_with_func = f2.name();
    tree.funcs[static_cast<size_t>(f1_n->topo_index)].compute_with_var =
        tree.funcs[static_cast<size_t>(f2_n->topo_index)].stages[0].reorder_vars.back();
    PGAS_CHECK(check_mask_parity());

    // 4. `StagingSpec` (`WrapEdge` + `compute_with_peer_func`, `SplitCone`, `SelfWrapRoot` with and
    //    without `MemoryType::Tile` `anchor_func`) and `PrefetchSpec::target_func`.
    StagingSpec wrap;
    wrap.kind = StagingKind::WrapEdge;
    wrap.consumer_funcs = {f1.name()};
    wrap.anchor_func = f1.name();
    wrap.compute_at_var = "y";
    wrap.compute_with_peer_func = f2.name();
    tree.funcs[static_cast<size_t>(f0_n->topo_index)].stagings.push_back(wrap);
    PGAS_CHECK(check_mask_parity());

    StagingSpec scone;
    scone.kind = StagingKind::SplitCone;
    scone.consumer_funcs = {f2.name()};
    scone.anchor_func = f2.name();
    scone.compute_at_var = "y";
    tree.funcs[static_cast<size_t>(f0_n->topo_index)].stagings.push_back(scone);
    PGAS_CHECK(check_mask_parity());

    StagingSpec sw_non_tile;
    sw_non_tile.kind = StagingKind::SelfWrapRoot;
    sw_non_tile.consumer_funcs = {out.name()};
    sw_non_tile.compute_at_var = outer_v;
    sw_non_tile.memory_type = MemoryType::Stack;
    tree.funcs[static_cast<size_t>(f2_n->topo_index)].stagings.push_back(sw_non_tile);
    PGAS_CHECK(check_mask_parity());

    StagingSpec sw_tile = sw_non_tile;
    sw_tile.anchor_func = out.name();
    sw_tile.memory_type = MemoryType::Tile;
    tree.funcs[static_cast<size_t>(f2_n->topo_index)].stagings.push_back(sw_tile);
    PGAS_CHECK(check_mask_parity());

    tree.funcs[static_cast<size_t>(out_n->topo_index)].stages[0].prefetches.push_back(
        PrefetchSpec{f0.name(), outer_v, outer_v, 2});
    PGAS_CHECK(check_mask_parity());
    return true;
}

// 4D `(d=16, x=112, y=112, n=4)` depthwise-pointwise GPU contraction exercises
// `TileReduction:ChannelInnerRegTile`, keeping threadgroup size `<= max_workgroup_threads`
// and lowering cleanly to a Metal GPU module.
PGAS_TEST(gpu_channel_inner_reg_tile_depthwise_pointwise) {
    const Target metal_t("arm-64-macos-metal");
    const HardwareProfile metal_hw = HardwareProfile::probe_for_target(metal_t, false);
    const TuningConfig tuning;
    const HardwareModel metal_hm = HardwareModel::from_profile(metal_t, metal_hw, tuning);
    const TacticRegistry &reg = TacticRegistry::default_registry();

    Var d("d"), x("x"), y("y"), n("n"), c("c");
    ImageParam input(Float(32), 4, "cir_in");
    ImageParam dw_filt(Float(32), 3, "cir_dw_filt");
    ImageParam pw_filt(Float(32), 2, "cir_pw_filt");
    input.set_estimates({{0, 16}, {0, 114}, {0, 114}, {0, 4}});
    dw_filt.set_estimates({{0, 16}, {0, 3}, {0, 3}});
    pw_filt.set_estimates({{0, 16}, {0, 16}});

    RDom r_dw(0, 3, 0, 3, "cir_rdw");
    Func depthwise("cir_depthwise");
    depthwise(d, x, y, n) = 0.0f;
    depthwise(d, x, y, n) += dw_filt(d, r_dw.x, r_dw.y) * input(d, x + r_dw.x, y + r_dw.y, n);
    depthwise.set_estimates({{0, 16}, {0, 112}, {0, 112}, {0, 4}});

    RDom r_pw(0, 16, "cir_rpw");
    Func pointwise("cir_pointwise");
    pointwise(c, x, y, n) = 0.0f;
    pointwise(c, x, y, n) += pw_filt(r_pw, c) * depthwise(r_pw, x, y, n);
    pointwise.set_estimates({{0, 16}, {0, 112}, {0, 112}, {0, 4}});

    Pipeline pipe(pointwise);
    const FuncGraphInfo dag = analyze_func_graph(pipe, metal_t, metal_hw, tuning);
    ScheduleTree seed = safe_root_schedule(dag, metal_t, metal_hw);
    const std::vector<ScheduleMove> moves = reg.propose_legal_moves(
        TacticContext{dag, nullptr, metal_t, metal_hm, tuning}.with_baseline(&seed), seed);

    const ScheduleTree *pw_cand = nullptr;
    const ScheduleTree *dw_cand = nullptr;
    for (const ScheduleMove &mv : moves) {
        if (mv.tactic_name != "TileReduction:ChannelInnerRegTile") {
            continue;
        }
        if (mv.target_func == pointwise.name() && pw_cand == nullptr) {
            pw_cand = &mv.candidate;
        } else if (mv.target_func == depthwise.name() && dw_cand == nullptr) {
            dw_cand = &mv.candidate;
        }
    }
    PGAS_CHECK(pw_cand != nullptr);
    PGAS_CHECK(dw_cand != nullptr);

    const FuncNode *pw_node = dag.find_node(pointwise.name());
    const FuncScheduleSpec *pw_spec = pw_node ? pw_cand->spec_for(*pw_node) : nullptr;
    PGAS_CHECK(pw_node && pw_spec && pw_spec->stages.size() == 2);
    for (const StageScheduleSpec &st : pw_spec->stages) {
        const SimulatedStage sim = simulate_stage_loops(*pw_node, nullptr, st);
        PGAS_CHECK(sim.valid);
        int64_t wg_threads = 1;
        int gpu_blocks = 0;
        for (const SimulatedLoop &sl : sim.inner_to_outer) {
            if (sl.annotation == LoopAnnotation::GPUThread ||
                sl.annotation == LoopAnnotation::GPULane) {
                wg_threads *= (std::max<int64_t>)(1, sl.total_extent_est);
            } else if (sl.annotation == LoopAnnotation::GPUBlock) {
                ++gpu_blocks;
            }
        }
        PGAS_CHECK(wg_threads >= 16);
        PGAS_CHECK(wg_threads <= metal_hm.hierarchy.max_workgroup_threads);
        PGAS_CHECK(gpu_blocks <= 3);
    }

    pw_cand->apply_to_pipeline(pipe, metal_t);
    Module mod = pipe.compile_to_module(
        pipe.infer_arguments(), "cir_depthwise_pointwise_metal",
        metal_t.with_feature(Target::NoRuntime));
    PGAS_CHECK(!mod.functions().empty());
    PGAS_CHECK(mod.functions().front().body.defined());
    return true;
}

// Wide multi-buffer 3D CPU stage under a tight `tlb_entries` profile triggers
// `TuneLoops:TlbStripSplit` with an X-strip split inside `y`.
PGAS_TEST(cpu_tlb_strip_split_wide_multibuffer) {
    const Target cpu_t = fixed_cpu_target();
    HardwareProfile tight_tlb_hw = fixed_cpu_hw();
    tight_tlb_hw.cache_hierarchy.page_size_bytes = 4096;
    tight_tlb_hw.cache_hierarchy.tlb_entries = 16;
    const TuningConfig tuning;
    const HardwareModel cpu_hm = HardwareModel::from_profile(cpu_t, tight_tlb_hw, tuning);
    const TacticRegistry &reg = TacticRegistry::default_registry();

    Var x("x"), y("y"), c("c");
    ImageParam in0(Float(32), 3, "tlb_in0");
    ImageParam in1(Float(32), 3, "tlb_in1");
    ImageParam in2(Float(32), 3, "tlb_in2");
    ImageParam in3(Float(32), 3, "tlb_in3");
    in0.set_estimates({{0, 4096}, {0, 128}, {0, 4}});
    in1.set_estimates({{0, 4096}, {0, 128}, {0, 4}});
    in2.set_estimates({{0, 4096}, {0, 128}, {0, 4}});
    in3.set_estimates({{0, 4096}, {0, 128}, {0, 4}});

    Func out("tlb_out");
    out(x, y, c) = (in0(x, y, c) + in1(x, y, c)) * 0.5f +
                   (in2(x, y, c) - in3(x, y, c)) * 0.25f;
    out.set_estimates({{0, 4096}, {0, 128}, {0, 4}});

    Pipeline pipe(out);
    const FuncGraphInfo dag = analyze_func_graph(pipe, cpu_t, tight_tlb_hw, tuning);
    ScheduleTree seed = safe_root_schedule(dag, cpu_t, tight_tlb_hw);
    const std::vector<ScheduleMove> moves = reg.propose_legal_moves(
        TacticContext{dag, nullptr, cpu_t, cpu_hm, tuning}.with_baseline(&seed), seed);

    const ScheduleTree *tlb_cand = nullptr;
    for (const ScheduleMove &mv : moves) {
        if (mv.tactic_name == "TuneLoops:TlbStripSplit" && mv.target_func == out.name()) {
            tlb_cand = &mv.candidate;
            break;
        }
    }
    PGAS_CHECK(tlb_cand != nullptr);

    const FuncNode *out_node = dag.find_node(out.name());
    const FuncScheduleSpec *out_spec = out_node ? tlb_cand->spec_for(*out_node) : nullptr;
    PGAS_CHECK(out_node && out_spec && !out_spec->stages.empty());
    PGAS_CHECK(out_spec->tile_x > 0 && out_spec->tile_x <= 512);

    const SimulatedStage sim = simulate_stage_loops(*out_node, nullptr, out_spec->stages[0]);
    PGAS_CHECK(sim.valid);
    int strip_outer_pos = -1;
    int outer_y_pos = -1;
    for (int k = 0; k < static_cast<int>(sim.inner_to_outer.size()); ++k) {
        const SimulatedLoop &sl = sim.inner_to_outer[static_cast<size_t>(k)];
        if (sl.var.find("pg_tlb_xo") == 0) {
            strip_outer_pos = k;
        }
        if (!sl.is_rvar && (sl.origin_dim_mask & (uint32_t{1} << 1)) != 0u) {
            outer_y_pos = k;
        }
    }
    PGAS_CHECK(strip_outer_pos >= 0 && outer_y_pos > strip_outer_pos);

    tlb_cand->apply_to_pipeline(pipe, cpu_t);
    Module mod = pipe.compile_to_module(
        pipe.infer_arguments(), "cpu_tlb_strip_split_test", cpu_t.with_feature(Target::NoRuntime));
    PGAS_CHECK(!mod.functions().empty());
    PGAS_CHECK(mod.functions().front().body.defined());
    return true;
}

// Verifies:
// 1. Multi-tile (`2x2` / `4x2`) 2D `MemoryType::Tile` GEMM blocking in `MappingTree` on both
//    Metal (`simdgroup_matrix`) and x86 AMX (`bfloat16_t` + `int8_t`), passing `Legalize` +
//    `apply_to_pipeline` + module lowering cleanly alongside the `1x1` baseline.
// 2. Whole-cone 2D fast-tile fusion (`FuseSubgraph:WholeConeFastTile`) in `TopologyTree` on a
//    wide (`2048 x 1024`) 5-stage 2D stencil DAG cone whose full-width strip overflows `CPUStack`.
PGAS_TEST(multi_tile_matrix_tile_2d_and_whole_cone_fast_tile_fusion) {
    const TuningConfig tuning;
    const TacticRegistry &reg = TacticRegistry::default_registry();

    // 1a. Metal 256x256 (K=64) 2D GEMM -> multi-tile `SelfWrapRoot` `MemoryType::Tile` + `GPUShared` panels.
    {
        const Target mtl_t("arm-64-macos-metal");
        const HardwareProfile mtl_hw = load_hw_profile("apple_m5_max_metal.json");
        const HardwareModel mtl_hm = HardwareModel::from_profile(mtl_t, mtl_hw, tuning);

        auto build_mtl_256_gemm = [&]() {
            Var x("x"), y("y");
            ImageParam A(Float(16), 2, "mt2d_mtl_A");
            ImageParam B(Float(16), 2, "mt2d_mtl_B");
            A.set_estimates({{0, 64}, {0, 256}});
            B.set_estimates({{0, 256}, {0, 64}});
            RDom rk(0, 64, "mt2d_mtl_rk");
            Func prod("mt2d_mtl_prod"), out("mt2d_mtl_out");
            prod(x, y) = 0.0f;
            prod(x, y) += cast<float>(A(rk, y)) * cast<float>(B(x, rk));
            out(x, y) = prod(x, y);
            out.bound(x, 0, 256).bound(y, 0, 256);
            out.set_estimates({{0, 256}, {0, 256}});
            return std::make_pair(Pipeline(out), prod.name());
        };

        auto [mtl_pipe, mtl_prod_name] = build_mtl_256_gemm();
        const FuncGraphInfo mtl_dag = analyze_func_graph(mtl_pipe, mtl_t, mtl_hw, tuning);
        const ScheduleTree mtl_seed = safe_root_schedule(mtl_dag, mtl_t, mtl_hw);
        const std::vector<ScheduleMove> mtl_moves = reg.propose_legal_moves(
            TacticContext{mtl_dag, nullptr, mtl_t, mtl_hm, tuning}.with_baseline(&mtl_seed),
            mtl_seed, TacticTrigger::All, DecisionStage::Mapping);

        const ScheduleTree *mtl_multi_cand = nullptr;
        bool saw_mtl_1x1 = false;
        for (const ScheduleMove &mv : mtl_moves) {
            if (mv.tactic_name.find("TileReduction:metal_simdgroup_8x8") != 0) {
                continue;
            }
            const FuncScheduleSpec *ps = mv.candidate.find_func(mtl_prod_name);
            if (!ps) {
                continue;
            }
            if (ps->memory_type == MemoryType::Tile) {
                saw_mtl_1x1 = true;
            }
            for (const StagingSpec &vn : ps->stagings) {
                if (vn.kind == StagingKind::SelfWrapRoot && vn.memory_type == MemoryType::Tile &&
                    vn.reg_unroll_x >= 2 && vn.reg_unroll_y >= 2) {
                    mtl_multi_cand = &mv.candidate;
                    break;
                }
            }
        }
        PGAS_CHECK(saw_mtl_1x1);
        PGAS_CHECK(mtl_multi_cand != nullptr);

        auto [mtl_lower_pipe, _mp] = build_mtl_256_gemm();
        mtl_multi_cand->apply_to_pipeline(mtl_lower_pipe, mtl_t);
        Module mtl_mod = mtl_lower_pipe.compile_to_module(
            mtl_lower_pipe.infer_arguments(), "mt2d_metal_gemm",
            mtl_t.with_feature(Target::NoRuntime));
        PGAS_CHECK(!mtl_mod.functions().empty());
    }

    // 1b. x86 AMX 256x256 (K=64) 2D GEMM (`bf16` and `int8`) -> `2x2` multi-tile `MemoryType::Tile`.
    {
        const Target amx_t("x86-64-linux-avx512_sapphirerapids");
        const HardwareProfile amx_hw = HardwareProfile::probe_for_target(amx_t, false);
        const HardwareModel amx_hm = HardwareModel::from_profile(amx_t, amx_hw, tuning);

        auto check_amx_2x2 = [&](Type elem_t, Type acc_t, const std::string &tag) {
            Var x("x"), y("y");
            Buffer<> A(elem_t, {64, 256}, tag + "_A");
            Buffer<> B(elem_t, {256, 64}, tag + "_B");
            RDom rk(0, 64, tag + "_rk");
            Func Bf(tag + "_Bf"), prod(tag + "_prod"), out(tag + "_out");
            Bf(x, y) = B(x, y);
            prod(x, y) = Internal::make_zero(acc_t);
            prod(x, y) += cast(acc_t, A(rk, y)) * cast(acc_t, Bf(x, rk));
            out(x, y) = prod(x, y);
            out.bound(x, 0, 256).bound(y, 0, 256);
            out.set_estimates({{0, 256}, {0, 256}});
            Pipeline amx_pipe(out);
            const std::string prod_name = prod.name();
            const std::string out_name = out.name();

            const FuncGraphInfo amx_dag = analyze_func_graph(amx_pipe, amx_t, amx_hw, tuning);
            const ScheduleTree amx_seed = generate_baseline_schedule(amx_dag, amx_t, amx_hw);
            TacticContext amx_ctx{amx_dag, nullptr, amx_t, amx_hm, tuning};
            const std::vector<ScheduleMove> amx_moves = reg.propose_legal_moves(
                amx_ctx.with_baseline(&amx_seed), amx_seed, TacticTrigger::All,
                DecisionStage::Mapping);

            const ScheduleTree *amx_2x2_cand = nullptr;
            bool saw_amx_1x1 = false;
            for (const ScheduleMove &mv : amx_moves) {
                if (mv.tactic_name.find("TileReduction:x86_amx_tile") != 0) {
                    continue;
                }
                const FuncScheduleSpec *ps = mv.candidate.find_func(prod_name);
                const FuncScheduleSpec *os = mv.candidate.find_func(out_name);
                if (!ps || !os || ps->memory_type != MemoryType::Tile || ps->stages.empty()) {
                    continue;
                }
                const bool unrolled_subtiles = std::any_of(
                    ps->stages[0].bindings.begin(), ps->stages[0].bindings.end(),
                    [](const LoopBinding &lb) {
                        return lb.var == "pg_rxo" && lb.annotation == LoopAnnotation::Unroll;
                    });
                if (unrolled_subtiles) {
                    amx_2x2_cand = &mv.candidate;
                } else {
                    saw_amx_1x1 = true;
                }
            }
            if (!saw_amx_1x1 || amx_2x2_cand == nullptr) {
                return false;
            }

            amx_2x2_cand->apply_to_pipeline(amx_pipe, amx_t);
            Module amx_mod = amx_pipe.compile_to_module(
                amx_pipe.infer_arguments(), tag + "_mod", amx_t.with_feature(Target::NoRuntime));
            bool saw_tile_matmul = false;
            for (const auto &fn : amx_mod.functions()) {
                Internal::visit_with(fn.body, [&](auto *self, const Internal::Call *op) {
                    if (op->call_type == Internal::Call::Intrinsic && op->name == "tile_matmul") {
                        saw_tile_matmul = true;
                    }
                    self->visit_base(op);
                });
            }
            return saw_tile_matmul;
        };

        PGAS_CHECK(check_amx_2x2(BFloat(16), Float(32), "mt2d_amx_bf16"));
        PGAS_CHECK(check_amx_2x2(Int(8), Int(32), "mt2d_amx_i8"));
    }

    // 2. Wide (2048 x 1024) 5-stage 2D stencil DAG cone -> `FuseSubgraph:WholeConeFastTile`.
    {
        const Target cpu_t = fixed_cpu_target();
        const HardwareProfile cpu_hw = fixed_cpu_hw();
        const HardwareModel cpu_hm = HardwareModel::from_profile(cpu_t, cpu_hw, tuning);

        auto build_wide_cone = [&]() {
            Var x("x"), y("y");
            ImageParam in(Float(32), 2, "wc_in");
            in.set_estimates({{0, 2048}, {0, 1024}});
            Func s0("wc_s0"), s1("wc_s1"), s2("wc_s2"), s3("wc_s3"), out("wc_out");
            auto clamp_in = [&](Expr ix, Expr iy) {
                return in(clamp(ix, 0, 2047), clamp(iy, 0, 1023));
            };
            s0(x, y) = (clamp_in(x - 1, y) + clamp_in(x + 1, y) + clamp_in(x, y - 1) +
                        clamp_in(x, y + 1) + 4.0f * clamp_in(x, y)) *
                       0.125f;
            s1(x, y) =
                (s0(x - 1, y) + s0(x + 1, y) + s0(x, y - 1) + s0(x, y + 1) + 4.0f * s0(x, y)) *
                0.125f;
            s2(x, y) =
                (s1(x - 1, y) + s1(x + 1, y) + s1(x, y - 1) + s1(x, y + 1) + 4.0f * s1(x, y)) *
                    0.125f +
                0.0625f * s0(x, y);
            s3(x, y) =
                (s2(x - 1, y) + s2(x + 1, y) + s2(x, y - 1) + s2(x, y + 1) + 4.0f * s2(x, y)) *
                0.125f;
            out(x, y) =
                (s3(x - 1, y) + s3(x + 1, y) + s3(x, y - 1) + s3(x, y + 1) + 4.0f * s3(x, y)) *
                0.125f;
            out.set_estimates({{0, 2048}, {0, 1024}});
            return std::make_tuple(Pipeline(out),
                                   std::vector<std::string>{s0.name(), s1.name(), s2.name(),
                                                            s3.name()},
                                   out.name());
        };

        auto [cone_pipe, internal_names, out_name] = build_wide_cone();
        const FuncGraphInfo cone_dag = analyze_func_graph(cone_pipe, cpu_t, cpu_hw, tuning);
        const ScheduleTree cone_seed = generate_baseline_schedule(cone_dag, cpu_t, cpu_hw, tuning);
        const std::vector<ScheduleMove> topo_moves = reg.propose_legal_moves(
            TacticContext{cone_dag, nullptr, cpu_t, cpu_hm, tuning}.with_baseline(&cone_seed),
            cone_seed, TacticTrigger::All, DecisionStage::Topology);

        const ScheduleTree *wc_cand = nullptr;
        for (const ScheduleMove &mv : topo_moves) {
            if (mv.tactic_name == "FuseSubgraph:WholeConeFastTile") {
                wc_cand = &mv.candidate;
                break;
            }
        }
        PGAS_CHECK(wc_cand != nullptr);

        const FuncScheduleSpec *out_spec = wc_cand->find_func(out_name);
        PGAS_CHECK(out_spec != nullptr && out_spec->tile_x > 0 && out_spec->tile_x <= 512 &&
                   out_spec->tile_y >= 8);
        for (const std::string &iname : internal_names) {
            const FuncScheduleSpec *is = wc_cand->find_func(iname);
            PGAS_CHECK(is != nullptr && is->placement != PlacementKind::ComputeRoot);
        }

        auto [lower_cone, _in, _on] = build_wide_cone();
        wc_cand->apply_to_pipeline(lower_cone, cpu_t);
        Module cone_mod = lower_cone.compile_to_module(
            lower_cone.infer_arguments(), "wc_fast_tile_mod",
            cpu_t.with_feature(Target::NoRuntime));
        PGAS_CHECK(!cone_mod.functions().empty());
    }

    return true;
}

}  // namespace
