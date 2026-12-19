// Unit tests for Placement, Legality, and RecomputeOrStore.

#include "pgas_test_util.h"

#include "Config.h"
#include "analysis/Dataflow.h"
#include "analysis/ProxyTrace.h"
#include "analysis/Recompute.h"
#include "hardware/Model.h"
#include "schedule/Emitter.h"
#include "schedule/Explainer.h"
#include "synthesis/Candidates.h"
#include "synthesis/Legalize.h"
#include "synthesis/Synthesis.h"
#include "synthesis/Tiling.h"
#include "tactics/Tactics.h"

namespace {

// 4D patch reduction motif (4.1): verify `d_blur` attaches inside `accum`'s `RVar` loop
// and slices `(dx, dy)` box extents from 7x7 down to 1x1.
PGAS_TEST(patch_reduction_producer_attaches_inside_rvar_loop) {
    Target cpu_t = fixed_cpu_target();
    HardwareProfile hw = fixed_cpu_hw();

    Buffer<float, 3> patch_in(128, 128, 3);
    patch_in.fill(0.5f);
    Var x("x"), y("y"), c("c"), dx("dx"), dy("dy");
    Func clamped = BoundaryConditions::repeat_edge(patch_in);
    Func d_raw("d_raw"), d_blur("d_blur"), accum("accum"), out("out_nlm");
    d_raw(x, y, dx, dy) = (clamped(x, y, 0) - clamped(x + dx, y + dy, 0)) *
                          (clamped(x, y, 0) - clamped(x + dx, y + dy, 0));
    RDom rp(-1, 3, "rp");
    d_blur(x, y, dx, dy) = 0.0f;
    d_blur(x, y, dx, dy) += d_raw(x + rp, y, dx, dy);

    RDom rs(-3, 7, -3, 7, "rs");
    accum(x, y, c) = 0.0f;
    accum(x, y, c) += d_blur(x, y, rs.x, rs.y) * clamped(x + rs.x, y + rs.y, c);
    out(x, y, c) = accum(x, y, c);
    out.set_estimates({{0, 128}, {0, 128}, {0, 3}});

    Pipeline p_nlm(out);
    FuncGraphInfo dag_nlm = analyze_func_graph(p_nlm, cpu_t, hw);
    const FuncNode *accum_node = dag_nlm.find_node(accum.name());
    const FuncNode *dblur_node = dag_nlm.find_node(d_blur.name());
    PGAS_CHECK(accum_node != nullptr && dblur_node != nullptr);
    PGAS_CHECK(accum_node->stages.size() >= 2 && accum_node->stages[1].has_rvar_bound_producer);

    std::map<std::string, int64_t> fixed_rv = {{accum_node->stages[1].rvars[0].var, 1},
                                               {accum_node->stages[1].rvars[1].var, 1}};
    auto sliced_box = compute_exact_producer_box_extents(
        dag_nlm, *dblur_node, *accum_node, {32, 16, 3}, &fixed_rv);
    PGAS_CHECK(sliced_box.size() == 4 && sliced_box[2] == 1 && sliced_box[3] == 1);

    auto nlm_cands = enumerate_subgraph_candidates(dag_nlm, TraceReport{}, 0, cpu_t, hw, 16, 1337);
    bool found_rvar_compute_at = false;
    for (const ScheduleTree &cand : nlm_cands) {
        const FuncScheduleSpec *dbs = cand.find_func(d_blur.name());
        if (dbs && dbs->placement == PlacementKind::ComputeAt &&
            dbs->compute_at_func == "accum" &&
            dbs->compute_at_var.find("rs") != std::string::npos) {
            found_rvar_compute_at = true;
            break;
        }
    }
    PGAS_CHECK(found_rvar_compute_at);
    return true;
}

// Sparse-domain work-reducing inline motif (4.4): 4D table `sparse_vol(x, y, z, c)`
// sampled at 2 `z` indices by 3D `slice_out(x, y, c)` (`2/8 = 0.25x` work) must inline.
PGAS_TEST(sparse_table_work_reducing_inline) {
    Target cpu_t = fixed_cpu_target();
    HardwareProfile hw = fixed_cpu_hw();
    Buffer<float, 3> patch_in(128, 128, 3);
    patch_in.fill(0.5f);
    Var x("x"), y("y"), c("c"), dx("dx");
    Func clamped = BoundaryConditions::repeat_edge(patch_in);

    Func z_idx("z_idx"), sparse_vol("sparse_vol"), slice_out("slice_out");
    z_idx(x, y) = clamp(cast<int>(clamped(x, y, 0) * 7.0f), 0, 6);
    sparse_vol(x, y, dx, c) = clamped(x, y, c) * (cast<float>(dx) * 0.1f + 0.2f) +
                              clamped(x + 1, y, c) * 0.3f - clamped(x, y + 1, c) * 0.15f + 0.05f;
    slice_out(x, y, c) = 0.5f * (sparse_vol(x, y, z_idx(x, y), c) +
                                 sparse_vol(x, y, z_idx(x, y) + 1, c));
    slice_out.set_estimates({{0, 128}, {0, 128}, {0, 3}});

    Pipeline p_sparse(slice_out);
    FuncGraphInfo dag_sparse = analyze_func_graph(p_sparse, cpu_t, hw);
    auto sparse_cands = enumerate_subgraph_candidates(
        dag_sparse, TraceReport{}, static_cast<int>(dag_sparse.subgraphs.size() - 1), cpu_t, hw, 8, 1337);
    bool inlined_sparse = false;
    for (const ScheduleTree &cand : sparse_cands) {
        const FuncScheduleSpec *sv = cand.find_func(sparse_vol.name());
        if (sv && sv->placement == PlacementKind::ComputeInline) {
            inlined_sparse = true;
            break;
        }
    }
    PGAS_CHECK(inlined_sparse);
    return true;
}

// Coprime stride padding on GPUShared banks and CPU L1D cache sets.
PGAS_TEST(coprime_stride_padding_avoids_bank_and_set_aliasing) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();

    Var x("x"), y("y");
    Func f_dummy("f_dummy");
    f_dummy(x, y) = cast<float>(x + y);
    f_dummy.set_estimates({{0, 1024}, {0, 64}});
    FuncGraphInfo d_dummy = analyze_func_graph(Pipeline(f_dummy), cpu_t, cpu_hw);
    const FuncNode *fn = d_dummy.find_node(f_dummy.name());
    PGAS_CHECK(fn != nullptr);

    Target cuda_t("x86-64-linux-cuda-cuda_capability_80");
    HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t, /*allow_host_probe=*/false);
    GrammarConfig gtune;
    const HardwareModel gpu_hm = HardwareModel::from_profile(cuda_t, gpu_hw);
    const int gpu_pad = compute_coprime_stride_modulus(*fn, {64, 16}, MemoryTierId::GPUShared, 4, gpu_hm, gtune);
    PGAS_CHECK(gpu_pad == 68);

    HardwareProfile set_hw = cpu_hw;
    set_hw.cache_hierarchy.cache_line_bytes = 64;
    set_hw.cache_hierarchy.l1d_set_stride_bytes = 4096;
    const HardwareModel set_hm = HardwareModel::from_profile(cpu_t, set_hw);
    const int cpu_pad = compute_coprime_stride_modulus(*fn, {1024, 8}, MemoryTierId::L1D, 8, set_hm, gtune);
    PGAS_CHECK(cpu_pad == 1040);

    // Invariant 8: Hardware-parametric `max_vector_load_bytes` & `HardwareCapabilities::gpu_lanes_supported`.
    Target vk_t("x86-64-linux-vulkan");
    Target metal_arm_t("arm-64-macos-metal");
    Target metal_x86_t("x86-64-macos-metal");
    PGAS_CHECK(HardwareCapabilities::gpu_lanes_supported(cuda_t, gpu_hw));
    PGAS_CHECK(HardwareCapabilities::gpu_lanes_supported(metal_arm_t, gpu_hw));
    PGAS_CHECK(!HardwareCapabilities::gpu_lanes_supported(metal_x86_t, gpu_hw));
    PGAS_CHECK(!HardwareCapabilities::gpu_lanes_supported(vk_t, gpu_hw));

    gpu_hw.gpu.max_vector_load_bytes = 8;
    PGAS_CHECK(compute_gpu_vector_load_lanes(*fn, cuda_t, gpu_hw, 64, 16) == 2);
    gpu_hw.gpu.max_vector_load_bytes = 16;
    PGAS_CHECK(compute_gpu_vector_load_lanes(*fn, cuda_t, gpu_hw, 64, 16) == 4);
    gpu_hw.gpu.max_vector_load_bytes = 32;
    PGAS_CHECK(compute_gpu_vector_load_lanes(*fn, cuda_t, gpu_hw, 128, 16) == 8);
    PGAS_CHECK(compute_gpu_vector_load_lanes(*fn, vk_t, gpu_hw, 128, 16) == 4);

    // Verify OS/ABI per-thread stack size defaults and JSON round-trip in `HardwareProfile`.
    HardwareProfile win_hw = HardwareProfile::probe_for_target(Target("x86-64-windows"), false);
    HardwareProfile mac_hw = HardwareProfile::probe_for_target(Target("arm-64-macos"), false);
    HardwareProfile lin_hw = HardwareProfile::probe_for_target(Target("x86-64-linux"), false);
    HardwareProfile wasm_hw = HardwareProfile::probe_for_target(Target("wasm-32-wasmrt"), false);
    PGAS_CHECK(win_hw.core_topology.thread_stack_bytes == 1048576ULL);
    PGAS_CHECK(mac_hw.core_topology.thread_stack_bytes == 524288ULL);
    PGAS_CHECK(lin_hw.core_topology.thread_stack_bytes == 8388608ULL);
    PGAS_CHECK(wasm_hw.core_topology.thread_stack_bytes == 262144ULL);
    mac_hw.core_topology.thread_stack_bytes = 786432ULL;
    HardwareProfile mac_rt = HardwareProfile::parse_json(mac_hw.to_json());
    PGAS_CHECK(mac_rt.core_topology.thread_stack_bytes == 786432ULL);

    // SME streaming vectors only apply to streaming tasks; ordinary loops use NEON.
    const Target sme_t("arm-64-macos-sme2-sme_svl512");
    HardwareProfile sme_hw = HardwareProfile::probe_for_target(sme_t, false);
    PGAS_CHECK(sme_hw.simd.vector_bits == 128);
    PGAS_CHECK(sme_hw.simd.natural_lanes(Float(32)) == sme_t.natural_vector_size<float>());
    return true;
}

// Invariant 1 (Footprint-Invariance Hoisting) & Invariant 9 (Boundary-Clamp Amortization)
// & Invariant 5 (Guarded `.specialize()` on symbolic channel extent + fallback execution).
PGAS_TEST(footprint_invariant_hoisting_and_boundary_clamp_amortization) {
    const Target cpu_target = get_jit_target_from_environment()
                                  .without_feature(Target::CUDA)
                                  .without_feature(Target::OpenCL)
                                  .without_feature(Target::Vulkan)
                                  .without_feature(Target::D3D12Compute)
                                  .without_feature(Target::Metal)
                                  .without_feature(Target::WebGPU);
    const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(cpu_target);

    Buffer<float, 2> raw_in(128, 128);
    for (int yy = 0; yy < 128; ++yy) {
        for (int xx = 0; xx < 128; ++xx) {
            raw_in(xx, yy) = static_cast<float>((xx + yy) % 64) / 64.0f;
        }
    }
    Var x("x"), y("y"), c("c");
    Func clamped = BoundaryConditions::repeat_edge(raw_in);
    Func inv_lut("inv_lut"), stencil5("stencil5"), out_isp("out_isp");
    inv_lut(x) = fast_exp(cast<float>(x) * -0.001f) + 0.25f;
    Expr acc = 0.0f;
    for (int dy = -2; dy <= 2; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
            acc += clamped(x + dx, y + dy) * 0.04f;
        }
    }
    stencil5(x, y) = acc;
    out_isp(x, y, c) = stencil5(x, y) * inv_lut(0) + inv_lut(512) + cast<float>(c) * 0.1f;
    out_isp.set_estimates({{0, 128}, {0, 128}, {0, 3}});

    Pipeline p_isp(out_isp);
    FuncGraphInfo dag_isp = analyze_func_graph(p_isp, cpu_target, cpu_hw);
    const FuncNode *clamp_node = dag_isp.find_node(clamped.name());
    PGAS_CHECK(clamp_node != nullptr && clamp_node->has_boundary_clamp_select);

    auto cands = enumerate_subgraph_candidates(
        dag_isp, TraceReport{}, static_cast<int>(dag_isp.subgraphs.size() - 1), cpu_target, cpu_hw, 16, 42);
    PGAS_CHECK(!cands.empty());

    bool saw_hoisted_lut = false;
    bool saw_staged_clamp = false;
    bool saw_specialized_out = false;
    size_t spec_cand_idx = 0;
    for (size_t ci = 0; ci < cands.size(); ++ci) {
        const ScheduleTree &cand = cands[ci];
        const FuncScheduleSpec *lut_s = pgas_test::find_func_named(cand, "inv_lut");
        if (lut_s && lut_s->placement == PlacementKind::ComputeRoot) {
            saw_hoisted_lut = true;
        }
        const FuncScheduleSpec *cl_s = cand.find_func(clamped.name());
        if (cl_s && cl_s->placement != PlacementKind::ComputeInline) {
            saw_staged_clamp = true;
        }
        const FuncScheduleSpec *out_s = pgas_test::find_func_named(cand, "out_isp");
        if (out_s != nullptr) {
            for (const StageSpecialization &ss : out_s->stage_specializations) {
                for (const GuardAtom &ga : ss.guards) {
                    if (ga.kind == GuardKind::DimEq && ga.param_name.empty() &&
                        ga.dim_index == 2 && ga.value == 3) {
                        saw_specialized_out = true;
                        spec_cand_idx = ci;
                    }
                }
            }
        }
    }
    PGAS_CHECK(saw_hoisted_lut);
    PGAS_CHECK(saw_staged_clamp);
    PGAS_CHECK(saw_specialized_out);

    // Verify JSON round-trip, C++ emission, and runtime equivalence on BOTH specialized (c=3)
    // and un-specialized fallback (c=2) shapes.
    const ScheduleTree &chosen = cands[spec_cand_idx];
    ScheduleTree rt = ScheduleTree::parse_json(chosen.to_json());
    PGAS_CHECK(rt.structural_hash() == chosen.structural_hash());
    std::string cpp_src = emit_schedule_source(chosen, dag_isp, cpu_target, "// test");
    PGAS_CHECK(cpp_src.find(".specialize(") != std::string::npos);

    Pipeline p_ref(out_isp);
    Buffer<float, 3> ref3(128, 128, 3), got3(128, 128, 3);
    Buffer<float, 3> ref2(128, 128, 2), got2(128, 128, 2);
    p_ref.realize(ref3, cpu_target);
    p_ref.realize(ref2, cpu_target);

    Func clamped_b = BoundaryConditions::repeat_edge(raw_in);
    Func inv_lut_b("inv_lut"), stencil5_b("stencil5"), out_isp_b("out_isp");
    inv_lut_b(x) = fast_exp(cast<float>(x) * -0.001f) + 0.25f;
    Expr acc_b = 0.0f;
    for (int dy = -2; dy <= 2; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
            acc_b += clamped_b(x + dx, y + dy) * 0.04f;
        }
    }
    stencil5_b(x, y) = acc_b;
    out_isp_b(x, y, c) = stencil5_b(x, y) * inv_lut_b(0) + inv_lut_b(512) + cast<float>(c) * 0.1f;
    out_isp_b.set_estimates({{0, 128}, {0, 128}, {0, 3}});
    Pipeline p_opt(out_isp_b);
    rt.apply_to_pipeline(p_opt, cpu_target);
    p_opt.realize(got3, cpu_target);
    p_opt.realize(got2, cpu_target);
    for (int cc = 0; cc < 3; ++cc) {
        for (int yy = 0; yy < 128; ++yy) {
            for (int xx = 0; xx < 128; ++xx) {
                PGAS_CHECK(std::abs(got3(xx, yy, cc) - ref3(xx, yy, cc)) < 1e-4f);
                if (cc < 2) {
                    PGAS_CHECK(std::abs(got2(xx, yy, cc) - ref2(xx, yy, cc)) < 1e-4f);
                }
            }
        }
    }
    return true;
}

// (Multi-Consumer Disjoint Cone Splitting via `Func::clone_in`).
PGAS_TEST(multi_consumer_cone_splitting_with_clone_in) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();

    Buffer<float, 2> in2d(128, 128);
    in2d.fill(1.5f);
    Var x("x"), y("y");
    Func shared_pre("shared_pre"), out_a("out_a"), out_b("out_b");
    shared_pre(x, y) = in2d(clamp(x, 0, 127), clamp(y, 0, 127)) * 2.0f + 1.0f;
    out_a(x, y) = shared_pre(x, y) + shared_pre(Halide::min(x + 1, 127), y);
    out_b(x, y) = shared_pre(x, y) * 0.5f - shared_pre(x, Halide::min(y + 1, 127));
    out_a.set_estimates({{0, 128}, {0, 128}});
    out_b.set_estimates({{0, 128}, {0, 128}});

    Pipeline p_multi({out_a, out_b});
    FuncGraphInfo dag_m = analyze_func_graph(p_multi, cpu_t, cpu_hw);
    ScheduleTree baseline_m = generate_baseline_schedule(dag_m, cpu_t, cpu_hw);
    ScopeTilePlan plan;
    plan.lattice_level = FusionDepth::AllRoot;
    plan.tile_y = 16;
    for (const FuncNode &n : dag_m.nodes) {
        if (n.is_output) {
            if (FuncScheduleSpec *fs = baseline_m.find_func(n.name)) {
                apply_stage_schedules(*fs, n, nullptr, cpu_t, cpu_hw, plan, GrammarConfig{});
            }
        }
    }
    if (FuncScheduleSpec *sp_init = baseline_m.find_func(shared_pre.name())) {
        sp_init->placement = PlacementKind::ComputeRoot;
    }
    const TuningConfig tuning_m;
    const HardwareModel hw_model_m = HardwareModel::from_profile(cpu_t, cpu_hw, tuning_m);
    const FuncNode *sp_node = dag_m.find_node(shared_pre.name());
    PGAS_CHECK(sp_node != nullptr);
    const std::vector<int> bns = {sp_node->topo_index};
    const TacticContext tctx_m = TacticContext{dag_m, nullptr, cpu_t, hw_model_m, tuning_m}
                                     .with_baseline(&baseline_m)
                                     .with_bottlenecks(&bns);
    const std::vector<ScheduleMove> moves_m =
        TacticRegistry::default_registry().propose_legal_moves(tctx_m, baseline_m, TacticTrigger::All);
    ScheduleTree cand_m;
    bool has_split_cone = false;
    for (const ScheduleMove &mv : moves_m) {
        const ScheduleTree &c = mv.candidate;
        const FuncScheduleSpec *sp_spec = c.find_func(shared_pre.name());
        if (sp_spec != nullptr && sp_spec->placement != PlacementKind::ComputeRoot &&
            std::any_of(sp_spec->stagings.begin(), sp_spec->stagings.end(),
                        [](const StagingSpec &vn) { return vn.kind == StagingKind::SplitCone; })) {
            cand_m = c;
            has_split_cone = true;
            break;
        }
    }
    PGAS_CHECK(has_split_cone);

    ScheduleTree parsed_m = ScheduleTree::parse_json(cand_m.to_json());
    PGAS_CHECK(parsed_m.structural_hash() == cand_m.structural_hash());
    std::string cpp_m = emit_schedule_source(cand_m, dag_m, cpu_t, "// clone_in");
    PGAS_CHECK(cpp_m.find(".clone_in(") != std::string::npos);
    return true;
}

// Extension 4: Strict `.async()`, `.prefetch()`, `.gpu_max_registers()`, and `.in().in()` legality guards.
PGAS_TEST(async_prefetch_register_and_in_in_legality) {
    Target host_t = get_host_target();
    HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t, /*allow_host_probe=*/true);
    cpu_hw.core_topology.performance_cores = 16;
    cpu_hw.core_topology.smt_threads_per_core = 2;
    cpu_hw.core_topology.thread_stack_bytes = 1048576ULL;
    cpu_hw.simd.vector_bits = 256;
    cpu_hw.simd.num_vector_registers = 16;
    cpu_hw.cache_hierarchy.l1d_bytes_per_core = 32768;
    cpu_hw.cache_hierarchy.l2_bytes_per_core = 524288;
    cpu_hw.cache_hierarchy.slc_or_l3_bytes = 33554432;

    Buffer<float, 2> src_buf(256, 256);
    for (int yy = 0; yy < 256; ++yy) {
        for (int xx = 0; xx < 256; ++xx) {
            src_buf(xx, yy) = static_cast<float>((xx * 5 + yy * 11) % 97) * 0.01f;
        }
    }
    auto build_chain = [&]() {
        Var x("x"), y("y");
        Func clamped = BoundaryConditions::repeat_edge(src_buf);
        Func blur_x("async_blur_x"), blur_y("async_blur_y"), out("async_out");
        blur_x(x, y) = (clamped(x - 1, y) + clamped(x, y) + clamped(x + 1, y)) * (1.0f / 3.0f);
        blur_y(x, y) = (blur_x(x, y - 1) + blur_x(x, y) + blur_x(x, y + 1)) * (1.0f / 3.0f);
        out(x, y) = blur_y(x, y) * 2.0f;
        out.set_estimates({{0, 256}, {0, 256}});
        return Pipeline(out);
    };

    Pipeline ref_p = build_chain();
    Buffer<float, 2> ref_out(256, 256);
    ref_p.realize(ref_out, host_t);

    FuncGraphInfo dag_a = analyze_func_graph(ref_p, host_t, cpu_hw);
    auto a_cands = enumerate_subgraph_candidates(dag_a, TraceReport{}, 0, host_t, cpu_hw, 24, 9);
    const ScheduleTree *valid_async_cand = nullptr;
    for (const ScheduleTree &cand : a_cands) {
        const FuncScheduleSpec *bx = pgas_test::find_func_named(cand, "async_blur_x");
        if (bx && bx->async_producer) {
            PGAS_CHECK(!bx->hoist_storage);
            PGAS_CHECK(bx->placement == PlacementKind::StoreAtComputeAt);
            PGAS_CHECK(bx->fold_storage.has_value() && bx->fold_storage->factor >= 2);
            valid_async_cand = &cand;
            break;
        }
    }
    PGAS_CHECK(valid_async_cand != nullptr);

    // Execute valid CPU `.async()` candidate and verify exact numerical match + C++ emitter source!
    {
        ScheduleTree rt = ScheduleTree::parse_json(valid_async_cand->to_json());
        PGAS_CHECK(rt.structural_hash() == valid_async_cand->structural_hash());
        std::string cpp_src = emit_schedule_source(rt, dag_a, host_t, "async_test");
        PGAS_CHECK(cpp_src.find(".async()") != std::string::npos);

        Pipeline p_run = build_chain();
        rt.apply_to_pipeline(p_run, host_t);
        Buffer<float, 2> got_out(256, 256);
        p_run.realize(got_out, host_t);
        for (int yy = 0; yy < 256; ++yy) {
            for (int xx = 0; xx < 256; ++xx) {
                PGAS_CHECK(std::abs(got_out(xx, yy) - ref_out(xx, yy)) < 1e-5f);
            }
        }
    }

    // Verify `Legality` rejects illegal `.async()` combinations:
    // (a) `hoist_storage == true` + `async_producer == true` -> cleared!
    {
        ScheduleTree bad_hoist = *valid_async_cand;
        FuncScheduleSpec *bx = pgas_test::find_func_named(bad_hoist, "async_blur_x");
        PGAS_CHECK(bx != nullptr);
        bx->hoist_storage = true;
        bx->async_producer = true;
        legalize_schedule(
            bad_hoist, dag_a, nullptr, host_t, cpu_hw, TuningConfig{});
        PGAS_CHECK(!pgas_test::find_func_named(bad_hoist, "async_blur_x")->async_producer);
    }
    // (b) Downstream `async_blur_y` marked `async_producer` while upstream `async_blur_x` is non-async
    //     `ComputeAt` inside `store_at` (`bad_producer_nesting_error` hazard) -> cleared!
    {
        ScheduleTree bad_nest = *valid_async_cand;
        FuncScheduleSpec *bx = pgas_test::find_func_named(bad_nest, "async_blur_x");
        FuncScheduleSpec *by = pgas_test::find_func_named(bad_nest, "async_blur_y");
        PGAS_CHECK(bx != nullptr && by != nullptr);
        bx->async_producer = false;
        bx->placement = PlacementKind::ComputeAt;
        bx->store_at_func.clear();
        bx->store_at_var.clear();
        bx->fold_storage.reset();
        by->placement = PlacementKind::StoreAtComputeAt;
        by->store_at_func = pgas_test::find_func_named(bad_nest, "async_out")->func_name;
        by->store_at_var = bx->compute_at_var;
        by->hoist_storage = false;
        by->fold_storage = StorageFoldSpec{"y", 4, true};
        by->async_producer = true;
        legalize_schedule(
            bad_nest, dag_a, nullptr, host_t, cpu_hw, TuningConfig{});
        PGAS_CHECK(!pgas_test::find_func_named(bad_nest, "async_blur_y")->async_producer);
    }
    // (c) `.async()` and `.prefetch()` on GPU target -> cleared; `.gpu_max_registers` preserved on CUDA!
    if (host_t.arch == Target::X86) {
        Target cuda_t = host_t.with_feature(Target::CUDA).with_feature(Target::CUDACapability80);
        HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t, /*allow_host_probe=*/false);
        ScheduleTree gpu_check = generate_baseline_schedule(dag_a, cuda_t, gpu_hw);
        FuncScheduleSpec *bx = pgas_test::find_func_named(gpu_check, "async_blur_x");
        FuncScheduleSpec *out_s = pgas_test::find_func_named(gpu_check, "async_out");
        PGAS_CHECK(bx != nullptr && out_s != nullptr);
        bx->async_producer = true;
        if (!out_s->stages.empty()) {
            out_s->stages[0].prefetches.push_back(PrefetchSpec{"async_blur_x", "y", "y", 2});
        }
        add_target_directive(out_s->target_directives, TargetDirective{TargetDirectiveKind::CUDAMaxRegisters, "", 64});
        legalize_schedule(
            gpu_check, dag_a, nullptr, cuda_t, gpu_hw, TuningConfig{});
        PGAS_CHECK(!pgas_test::find_func_named(gpu_check, "async_blur_x")->async_producer);
        PGAS_CHECK(pgas_test::find_func_named(gpu_check, "async_out")->stages[0].prefetches.empty());
        PGAS_CHECK(pgas_test::find_func_named(gpu_check, "async_out")->max_registers() == 64);

        ScheduleTree rt_gpu = ScheduleTree::parse_json(gpu_check.to_json());
        PGAS_CHECK(pgas_test::find_func_named(rt_gpu, "async_out")->max_registers() == 64);
        std::string gpu_cpp = emit_schedule_source(rt_gpu, dag_a, cuda_t, "maxreg_test");
        PGAS_CHECK(gpu_cpp.find(".gpu_max_registers(::Halide::DeviceAPI::CUDA, 64)") != std::string::npos);

        // (d) A register cap on a Func that is inlined is dropped with its other storage directives.
        ScheduleTree inl = generate_baseline_schedule(dag_a, cuda_t, gpu_hw);
        FuncScheduleSpec *ibx = pgas_test::find_func_named(inl, "async_blur_x");
        PGAS_CHECK(ibx != nullptr);
        ibx->placement = PlacementKind::ComputeInline;
        ibx->clear_anchors();
        add_target_directive(ibx->target_directives, TargetDirective{TargetDirectiveKind::CUDAMaxRegisters, "", 64});
        legalize_schedule(inl, dag_a, nullptr, cuda_t, gpu_hw, TuningConfig{});
        const FuncScheduleSpec *ibx_after = pgas_test::find_func_named(inl, "async_blur_x");
        PGAS_CHECK(ibx_after->placement == PlacementKind::ComputeInline);
        PGAS_CHECK(ibx_after->max_registers() == 0);
        PGAS_CHECK(emit_schedule_source(inl, dag_a, cuda_t, "inl_test").find(".gpu_max_registers") == std::string::npos);
    }
    return true;
}

// `.prefetch()` targeting a ComputeAt producer must be dropped by Legality (only ComputeRoot
// targets are legal so enclosing ComputeAt bounds don't expand into giant inner prefetch loops).
PGAS_TEST(prefetch_into_compute_at_producer_is_dropped) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    Var x("x"), y("y");

    Func prod("pf_prod"), cons("pf_cons"), out("pf_out");
    prod(x, y) = x + y;
    cons(x, y) = prod(x, y) + prod(x + 1, y);
    out(x, y) = cons(x, y) * 2;
    out.set_estimates({{0, 128}, {0, 64}});

    Pipeline p(out);
    FuncGraphInfo dag = analyze_func_graph(p, cpu_t, cpu_hw);
    ScheduleTree tree = safe_root_schedule(dag, cpu_t, cpu_hw);
    FuncScheduleSpec *ps = tree.find_func(prod.name());
    FuncScheduleSpec *cs = tree.find_func(cons.name());
    FuncScheduleSpec *os = tree.find_func(out.name());
    PGAS_CHECK(ps && cs && os && !os->stages.empty() && !cs->stages.empty() && !ps->stages.empty());
    ps->placement = PlacementKind::ComputeAt;
    ps->compute_at_func = cons.name();
    ps->compute_at_var = cs->stages[0].reorder_vars.back();

    PrefetchSpec bad_pf;
    bad_pf.target_func = prod.name();
    bad_pf.at_var = cs->stages[0].reorder_vars.back();
    bad_pf.from_var = cs->stages[0].reorder_vars.front();
    bad_pf.offset = 2;
    cs->stages[0].prefetches.push_back(bad_pf);

    legalize_schedule(tree, dag, nullptr, cpu_t, cpu_hw);
    PGAS_CHECK(cs->stages[0].prefetches.empty());
    PGAS_CHECK(ps->placement == PlacementKind::ComputeAt);
    return true;
}

// CPU coarse pyramid single-consumer same-octave helpers (< 16 KB) stay fused with their
// consumer instead of becoming standalone 1-node subgraphs.
PGAS_TEST(small_same_octave_pyramid_helpers_stay_fused) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    Var x("x"), y("y");

    ImageParam in(Float(32), 2, "pyr_in");
    in.set_estimates({{0, 1024}, {0, 1024}});
    Func clamped = BoundaryConditions::repeat_edge(in);
    std::vector<Func> g(7);
    g[0](x, y) = clamped(x, y) * 2.0f;
    for (int j = 1; j < 7; ++j) {
        Func dy("pdy_" + std::to_string(j)), dx("pdx_" + std::to_string(j));
        dy(x, y) = (g[j - 1](x, 2 * y) + g[j - 1](x, 2 * y + 1)) * 0.5f;
        dx(x, y) = (dy(2 * x, y) + dy(2 * x + 1, y)) * 0.5f;
        g[j] = dx;
    }
    Func helper("pyr_helper_6"), upy("pyr_upy_6"), out("pyr_out");
    helper(x, y) = g[6](x, y) + 1.0f;
    upy(x, y) = helper(x, y) + 2.0f;
    out(x, y) = upy(x / 32, y / 32) + g[0](x, y);
    out.set_estimates({{0, 1024}, {0, 1024}});
    FuncGraphInfo dag = analyze_func_graph(Pipeline(out), cpu_t, cpu_hw);
    PGAS_CHECK(!dag.find_node(helper.name())->is_structural_cut);
    PGAS_CHECK(dag.find_node(upy.name())->is_structural_cut);
    return true;
}

// Zero-halo multi-stage solver fuses inside trailing-channel `perm_in` consumer on CPU.
PGAS_TEST(zero_halo_solver_fuses_inside_perm_in_consumer) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    Var x("x"), y("y"), c("c");

    Func solver("z_solver"), line("z_line");
    Var z("z"), vi("vi"), vj("vj");
    solver(x, y, z, vi, vj) = cast<float>(x + y + z + vi + vj);
    for (int s = 0; s < 6; ++s) {
        solver(x, y, z, s % 4, (s + 1) % 4) += 0.5f;
    }
    line(x, y, z, c) = solver(x, y, z, clamp(c / 4, 0, 3), clamp(c % 4, 0, 3)) * 2.0f;
    line.set_estimates({{0, 20}, {0, 17}, {0, 8}, {0, 12}});

    Pipeline p(line);
    FuncGraphInfo dag = analyze_func_graph(p, cpu_t, cpu_hw);
    std::vector<ScheduleTree> cands =
        enumerate_subgraph_candidates(dag, TraceReport{}, 0, cpu_t, cpu_hw, 16, 42ULL);
    bool solver_fused = false;
    for (const ScheduleTree &cand : cands) {
        const FuncScheduleSpec *ss = cand.find_func(solver.name());
        if (ss && ss->placement != PlacementKind::ComputeRoot) {
            solver_fused = true;
            break;
        }
    }
    PGAS_CHECK(solver_fused);
    return true;
}

// GPU `allow_large_table_inline` inlines `>= 64 MB` gather tables (`max_filter` `vert` and
// `local_laplacian` `gPyramid0` with `3.0x` eval ratio into `downy` + `lPyramid0`).
PGAS_TEST(gpu_large_gather_tables_inline) {
    const Target host_t = get_host_target();
    const Target cuda_t = host_t.with_feature(Target::CUDA).with_feature(Target::CUDACapability80);
    const HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t);
    Var x("x"), y("y"), c("c"), t("t"), k("k");

    {
        ImageParam in_mf(Float(32), 3, "mf_in");
        in_mf.set_estimates({{0, 1536}, {0, 2560}, {0, 3}});
        Func vert_log("mf_vert_log"), slice_lut("mf_slice_lut"), vert("mf_vert"),
            fh("mf_fh"), out_mf("mf_out");
        vert_log(x, y, c, t) = in_mf(clamp(x, 0, 1535), clamp(y, 0, 2559), c);
        RDom r_vl(0, 1536, 1, 5, "r_vl");
        vert_log(x, r_vl.x, c, r_vl.y) =
            max(vert_log(x, r_vl.x, c, r_vl.y - 1),
                vert_log(x, clamp(r_vl.x + (1 << (r_vl.y - 1)), 0, 1535), c, r_vl.y - 1));
        slice_lut(t) = clamp(t / 4, 0, 5);
        Expr sl = slice_lut(t);
        vert(x, y, c, t) = max(
            vert_log(x, clamp(y - t, 0, 2559), c, sl),
            vert_log(x, clamp(y + t, 0, 2559), c, sl));
        RDom r_fh(0, 26, "r_fh");
        fh(x) = sum(select(x * x + r_fh * r_fh < 676, 1, 0));
        RDom dx(-26, 53, "dx");
        out_mf(x, y, c) = maximum(vert(x + dx, y, c, clamp(fh(dx), 0, 26)));
        out_mf.set_estimates({{0, 1536}, {0, 2560}, {0, 3}});

        FuncGraphInfo mf_dag = analyze_func_graph(Pipeline(out_mf), cuda_t, gpu_hw);
        const FuncNode *vn = mf_dag.find_node(vert.name());
        PGAS_CHECK(vn != nullptr);
        std::vector<ScheduleTree> mf_cands =
            enumerate_subgraph_candidates(mf_dag, TraceReport{}, vn->subgraph_id, cuda_t, gpu_hw, 12, 42ULL);
        bool vert_inlined = false;
        for (const ScheduleTree &cand : mf_cands) {
            const FuncScheduleSpec *vs = cand.find_func(vert.name());
            if (vs != nullptr && vs->placement == PlacementKind::ComputeInline) {
                vert_inlined = true;
                break;
            }
        }
        PGAS_CHECK(vert_inlined);
    }
    {
        ImageParam in_ll(Float(32), 2, "ll_in");
        in_ll.set_estimates({{0, 1536}, {0, 2560}});
        Func remap("ll_remap"), g0("ll_g0"), downy("ll_downy"), downx("ll_downx"), l0("ll_l0"), out_ll("ll_out");
        remap(x) = cast<float>(x) * 0.01f;
        Expr idx = clamp(cast<int>(in_ll(x, y) * 255.0f), 0, 255);
        g0(x, y, k) = in_ll(x, y) + remap(clamp(idx - 32 * k, 0, 255));
        downy(x, y, k) = (g0(x, clamp(2 * y - 1, 0, 2559), k) +
                          3.0f * (g0(x, clamp(2 * y, 0, 2559), k) + g0(x, clamp(2 * y + 1, 0, 2559), k)) +
                          g0(x, clamp(2 * y + 2, 0, 2559), k)) /
                         8.0f;
        downx(x, y, k) = (downy(clamp(2 * x - 1, 0, 1535), y, k) +
                          downy(clamp(2 * x, 0, 1535), y, k)) /
                         2.0f;
        l0(x, y, k) = g0(x, y, k) - downx(clamp(x / 2, 0, 767), clamp(y / 2, 0, 1279), k);
        out_ll(x, y) = l0(x, y, clamp(cast<int>(in_ll(x, y) * 7.0f), 0, 7));
        out_ll.set_estimates({{0, 1536}, {0, 2560}});

        FuncGraphInfo ll_dag = analyze_func_graph(Pipeline(out_ll), cuda_t, gpu_hw);
        const FuncNode *g0n = ll_dag.find_node(g0.name());
        PGAS_CHECK(g0n != nullptr);
        std::vector<ScheduleTree> ll_cands =
            enumerate_subgraph_candidates(ll_dag, TraceReport{}, g0n->subgraph_id, cuda_t, gpu_hw, 12, 42ULL);
        bool g0_inlined = false;
        for (const ScheduleTree &cand : ll_cands) {
            const FuncScheduleSpec *g0s = cand.find_func(g0.name());
            if (g0s != nullptr && g0s->placement == PlacementKind::ComputeInline) {
                g0_inlined = true;
                break;
            }
        }
        PGAS_CHECK(g0_inlined);
    }
    return true;
}

// CPU cheap single-tap input conversion (`Y` -> `hist_rows`/`output`) inlines across subgraphs,
// while 4D multi-stage reduction (`sum_2`) Stage 0 avoids serializing its trailing spatial axis.
PGAS_TEST(cheap_single_tap_conversion_inlines_across_subgraphs) {
    const Target cpu_t = fixed_cpu_target();
    const Target cuda_t = cpu_t.with_feature(Target::CUDA).with_feature(Target::CUDACapability80);
    const HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t);
    Var x("x"), y("y"), c("c"), k("k"), b("b");

    ImageParam in_y(UInt(8), 3, "hy_in");
    in_y.set_estimates({{0, 512}, {0, 512}, {0, 3}});
    Func wrap("hy_wrap"), ylum("hy_y"), hrows("hy_rows"), out_y("hy_out");
    wrap(x, y, c) = in_y(clamp(x, 0, 511), clamp(y, 0, 511), c);
    ylum(x, y) = cast<int>(0.299f * wrap(x, y, 0) + 0.587f * wrap(x, y, 1) + 0.114f * wrap(x, y, 2));
    RDom rx(0, 512, "hy_rx");
    hrows(x, y) = 0;
    hrows(clamp(ylum(rx, y), 0, 255), y) += 1;
    out_y(x, y) = ylum(x, y) + hrows(clamp(ylum(x, y), 0, 255), y);
    out_y.set_estimates({{0, 512}, {0, 512}});

    const HardwareProfile cpu_hw = fixed_cpu_hw();
    FuncGraphInfo dy = analyze_func_graph(Pipeline(out_y), cpu_t, cpu_hw);
    const FuncNode *on = dy.find_node(out_y.name());
    PGAS_CHECK(on != nullptr);
    std::vector<ScheduleTree> cands =
        enumerate_subgraph_candidates(dy, TraceReport{}, on->subgraph_id, cpu_t, cpu_hw, 12, 42ULL);
    bool y_inlined = false;
    for (const ScheduleTree &cand : cands) {
        const FuncScheduleSpec *ys = cand.find_func(ylum.name());
        if (ys != nullptr && ys->placement == PlacementKind::ComputeInline) {
            y_inlined = true;
            break;
        }
    }
    PGAS_CHECK(y_inlined);

    ImageParam in_4r(Float(32), 2, "r4_in");
    in_4r.set_estimates({{0, 256}, {0, 256}});
    Func red4("r4_sum");
    RDom r4(0, 8, "r4_dom");
    red4(x, y, k, b) = in_4r(clamp(x, 0, 255), clamp(y, 0, 255));
    red4(x, y, k, b) += cast<float>(r4) * 0.1f;
    red4.set_estimates({{0, 256}, {0, 256}, {0, 7}, {0, 7}});
    FuncGraphInfo dr4 = analyze_func_graph(Pipeline(red4), cuda_t, gpu_hw);
    FuncScheduleSpec sr4 = build_safe_root_func_spec(*dr4.find_node(red4.name()), nullptr, cuda_t, gpu_hw);
    const HardwareModel gpu_hm = HardwareModel::from_profile(cuda_t, gpu_hw);
    ScopeTilePlan gplan = ScopeTilePlan::for_hierarchy(gpu_hm.hierarchy);
    apply_stage_schedules(
        sr4, *dr4.find_node(red4.name()), nullptr, cuda_t, gpu_hm, gplan, GrammarConfig{});
    bool b_is_block = false;
    for (const LoopBinding &lb : sr4.stages[0].bindings) {
        if (lb.annotation == LoopAnnotation::GPUBlock && lb.var.find("pg_bz") == 0) {
            b_is_block = true;
        }
    }
    PGAS_CHECK(b_is_block);
    return true;
}

// Recompute-or-store compares inlining a Func into every consumer against computing it once at
// root plus allocating it and, when the pipeline's intermediates overflow the last-level cache,
// writing it to and reading it back from DRAM. Fixed hardware numbers keep the decisions exact.
PGAS_TEST(recompute_or_store_cost_model) {
    const Target cpu_t("x86-64-linux-avx-avx2-fma");
    HardwareProfile hw = HardwareProfile::probe_for_target(cpu_t, /*allow_host_probe=*/false);
    hw.cache_hierarchy.slc_or_l3_bytes = 4 * 1024 * 1024;
    hw.memory_system.sustained_gops = 256.0;
    hw.memory_system.sustained_dram_bw_gbps = 25.0;
    hw.memory_system.alloc_ns_per_byte = 0.15;

    Var x("x"), y("y"), k("k");
    Func gray("rs_gray"), levels("rs_levels"), table("rs_table"), lut("rs_heavy"), hist("rs_hist"),
        small("rs_small"), out("rs_out");
    gray(x, y) = cast<float>(x + y) * 0.01f;
    // A level stack read at levels 1 and 6: materializing computes levels 1..6, inlining only the
    // 2 that are read.
    levels(x, y, k) = gray(x, y) * cast<float>(k) + 0.5f;
    // Read at one data-dependent level of 8 per point: inlining evaluates 1 point instead of 8.
    table(x, y, k) = gray(x, y) * cast<float>(k);
    // Expensive per point and read at 3x3 taps: materializing once is cheaper than 9 recomputes.
    Expr v = cast<float>(x + y);
    for (int i = 0; i < 16; i++) {
        v = v * 0.99f + sqrt(v + 1.0f);
    }
    lut(x, y) = v;
    // Funcs with update stages are never inlined.
    hist(x) = 0.0f;
    hist(x) += 1.0f;
    // Read at 3 taps by out: cheaper to recompute only while storing it costs allocation and DRAM.
    small(x, y) = gray(x, y) + 1.0f;
    Expr idx = clamp(cast<int>(gray(x, y)), 0, 7);
    Expr heavy_taps = 0.0f;
    for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
            heavy_taps += lut(x + dx, y + dy);
        }
    }
    out(x, y) = levels(x, y, 1) + levels(x, y, 6) + table(x, y, idx) + heavy_taps + hist(clamp(x, 0, 15)) +
                small(x, y - 1) + small(x, y) + small(x, y + 1);
    out.set_estimates({{0, 2048}, {0, 2048}});
    Pipeline p(out);

    FuncGraphInfo dag = analyze_func_graph(p, cpu_t, hw);
    auto node = [&](const Func &f) { return dag.find_node(f.name()); };
    PGAS_CHECK(node(levels)->prefer_inline);
    PGAS_CHECK(node(levels)->recompute_ns * 3.0 < node(levels)->materialize_ns);
    PGAS_CHECK(!node(lut)->prefer_inline && node(lut)->recompute_ns > node(lut)->materialize_ns);
    PGAS_CHECK(!node(hist)->prefer_inline && node(hist)->recompute_ns == 0.0);
    PGAS_CHECK(node(table)->prefer_inline);
    PGAS_CHECK(!node(out)->prefer_inline);
    PGAS_CHECK(node(small)->prefer_inline);

    // With free allocation and intermediates that fit in cache, the 3-tap Func is cheaper to store.
    HardwareProfile roomy = hw;
    roomy.memory_system.alloc_ns_per_byte = 0.0;
    roomy.cache_hierarchy.slc_or_l3_bytes = uint64_t{1} << 40;
    FuncGraphInfo roomy_dag = analyze_func_graph(p, cpu_t, roomy);
    PGAS_CHECK(!roomy_dag.find_node(small.name())->prefer_inline);
    PGAS_CHECK(roomy_dag.find_node(levels.name())->prefer_inline);

    // Root placements of prefer_inline Funcs become inline unless something is anchored to them or
    // the placement is locked.
    auto all_root = [&]() {
        ScheduleTree tree;
        for (const FuncNode &n : dag.nodes) {
            FuncScheduleSpec spec;
            spec.func_index = n.topo_index;
            spec.func_name = n.name;
            tree.funcs.push_back(spec);
        }
        return tree;
    };
    auto spec_of = [](ScheduleTree &tree, const Func &f) { return tree.find_func(f.name()); };
    ScheduleTree tree = all_root();
    PGAS_CHECK(node(gray)->prefer_inline);
    PGAS_CHECK(inline_cheaper_to_recompute(tree, dag) == 4);
    PGAS_CHECK(spec_of(tree, gray)->placement == PlacementKind::ComputeInline);
    PGAS_CHECK(spec_of(tree, levels)->placement == PlacementKind::ComputeInline);
    PGAS_CHECK(spec_of(tree, small)->placement == PlacementKind::ComputeInline);
    PGAS_CHECK(spec_of(tree, lut)->placement == PlacementKind::ComputeRoot);

    tree = all_root();
    spec_of(tree, gray)->placement = PlacementKind::ComputeAt;
    spec_of(tree, gray)->compute_at_func = levels.name();
    spec_of(tree, gray)->compute_at_var = "y";
    spec_of(tree, small)->lock_mask = ScheduleLock::Placement;
    PGAS_CHECK(!nothing_anchored_to(tree, levels.name()));
    PGAS_CHECK(inline_cheaper_to_recompute(tree, dag) == 1);
    PGAS_CHECK(spec_of(tree, table)->placement == PlacementKind::ComputeInline);
    PGAS_CHECK(spec_of(tree, levels)->placement == PlacementKind::ComputeRoot);
    PGAS_CHECK(spec_of(tree, small)->placement == PlacementKind::ComputeRoot);

    // Legalize must preserve deliberate `ComputeRoot` proposals rather than silently re-inlining.
    tree = all_root();
    legalize_schedule(tree, dag, nullptr, cpu_t, hw, TuningConfig{});
    PGAS_CHECK(spec_of(tree, levels)->placement == PlacementKind::ComputeRoot);

    // Explicit `inline_cheaper_to_recompute` followed by legalize inlines `levels` and strips its
    // storage and loop directives.
    tree = all_root();
    PGAS_CHECK(inline_cheaper_to_recompute(tree, dag) == 4);
    legalize_schedule(tree, dag, nullptr, cpu_t, hw, TuningConfig{});
    PGAS_CHECK(spec_of(tree, levels)->placement == PlacementKind::ComputeInline);
    PGAS_CHECK(spec_of(tree, levels)->stages.empty());
    PGAS_CHECK(spec_of(tree, lut)->placement == PlacementKind::ComputeRoot);
    explain_schedule(tree, dag, cpu_t, hw);
    PGAS_CHECK(contains(spec_of(tree, levels)->reason, "is cheaper than storing it at root (96.0 MB, ~"));
    return true;
}

// `hist`-shaped RGB->luma `Y` shared between scalar scatter `hist_rows.update(0)` and `output`:
// `graft_subgraph_schedules` keeps `Y` `ComputeInline` into `output` while attaching a
// vectorized L1 `SplitCone` (`Y.clone_in(hist_rows)`) on `MemoryType::Stack`.
PGAS_TEST(m5_histogram_shared_luma_scatter) {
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

    Var x("x"), y("y"), c("c");
    ImageParam rgb(UInt(8), 3, "hs_rgb");
    rgb.set_estimates({{0, 512}, {0, 512}, {0, 3}});
    Func ylum("hs_y"), hrows("hs_rows"), hsum("hs_sum"), out("hs_out");
    ylum(x, y) = 0.299f * rgb(clamp(x, 0, 511), clamp(y, 0, 511), 0) +
                 0.587f * rgb(clamp(x, 0, 511), clamp(y, 0, 511), 1) +
                 0.114f * rgb(clamp(x, 0, 511), clamp(y, 0, 511), 2);
    RDom rx(0, 512, "hs_rx");
    hrows(x, y) = 0;
    hrows(clamp(cast<int>(ylum(rx, y)), 0, 255), y) += 1;
    RDom ry(0, 512, "hs_ry");
    hsum(x) = 0;
    hsum(x) += hrows(x, ry);
    out(x, y) = ylum(x, y) + cast<float>(hsum(clamp(cast<int>(ylum(x, y)), 0, 255)));
    out.set_estimates({{0, 512}, {0, 512}});

    Pipeline p(out);
    const FuncGraphInfo fg = analyze_func_graph(p, arm_neon, m5_hw);
    PGAS_CHECK(fg.subgraphs.size() >= 2);
    std::vector<ScheduleTree> per_sg;
    for (size_t s = 0; s < fg.subgraphs.size(); ++s) {
        std::vector<ScheduleTree> sc =
            enumerate_subgraph_candidates(fg, TraceReport{}, static_cast<int>(s), arm_neon, m5_hw, 8, 42);
        PGAS_CHECK(!sc.empty());
        ScheduleTree pick = sc.front();
        for (const ScheduleTree &cand : sc) {
            const FuncScheduleSpec *ys = cand.find_func(ylum.name());
            if (ys && (ys->placement == PlacementKind::ComputeInline || !ys->stagings.empty())) {
                pick = cand;
                break;
            }
        }
        per_sg.push_back(std::move(pick));
    }
    ScheduleTree grafted = graft_subgraph_schedules(fg, per_sg);
    const FuncScheduleSpec *ys = grafted.find_func(ylum.name());
    PGAS_CHECK(ys != nullptr && ys->placement == PlacementKind::ComputeInline);
    bool saw_split_cone = false;
    for (const StagingSpec &vn : ys->stagings) {
        if (vn.kind == StagingKind::SplitCone &&
            vn.effective_anchor_func() == hrows.name() &&
            vn.memory_type == MemoryType::Stack &&
            vn.vec_lanes >= 8) {
            saw_split_cone = true;
            break;
        }
    }
    PGAS_CHECK(saw_split_cone);
    return true;
}

// Explicit `fold_storage` must be cleared by `legalize_schedule` when the realized tile extent
// inside `store_at` is already `<= factor` (Halide skips folding and rejects explicit requests).
PGAS_TEST(legalize_drops_fold_storage_when_store_tile_fits_factor) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    Var x("x"), y("y");

    ImageParam in(Float(32), 2, "fs_in");
    in.set_estimates({{0, 512}, {0, 512}});
    Func blur_y("fs_blur_y"), out("fs_out");
    blur_y(x, y) = (in(clamp(x, 0, 511), clamp(y - 1, 0, 511)) +
                    in(clamp(x, 0, 511), clamp(y, 0, 511)) +
                    in(clamp(x, 0, 511), clamp(y + 1, 0, 511))) /
                   3.0f;
    out(x, y) = blur_y(x, y) * 2.0f;
    out.set_estimates({{0, 512}, {0, 512}});

    Pipeline p(out);
    const FuncGraphInfo dag = analyze_func_graph(p, cpu_t, cpu_hw);
    ScheduleTree tree = generate_baseline_schedule(dag, cpu_t, cpu_hw, TuningConfig{});

    FuncScheduleSpec *out_s = tree.find_func(out.name());
    FuncScheduleSpec *by_s = tree.find_func(blur_y.name());
    PGAS_CHECK(out_s != nullptr && by_s != nullptr);
    out_s->placement = PlacementKind::ComputeRoot;
    out_s->stages.resize(1);
    out_s->stages[0] = StageScheduleSpec{};
    out_s->stages[0].stage_index = 0;
    out_s->stages[0].splits = {
        {"x", "pg_xo", "pg_xi", 8, TailStrategy::GuardWithIf, false},
        {"y", "pg_yo", "pg_yi", 16, TailStrategy::GuardWithIf, false},
    };
    out_s->stages[0].reorder_vars = {"pg_xi", "pg_xo", "pg_yi", "pg_yo"};
    out_s->stages[0].bindings = {
        {"pg_xi", LoopAnnotation::Vectorize, false},
        {"pg_yo", LoopAnnotation::Parallel, false},
    };

    by_s->placement = PlacementKind::StoreAtComputeAt;
    by_s->store_at_func = out.name();
    by_s->store_at_var = "pg_yo";
    by_s->compute_at_func = out.name();
    by_s->compute_at_var = "pg_yi";
    by_s->fold_storage = StorageFoldSpec{"y", 32, true};

    legalize_schedule(tree, dag, nullptr, cpu_t, cpu_hw, TuningConfig{});
    by_s = tree.find_func(blur_y.name());
    PGAS_CHECK(by_s != nullptr && !by_s->fold_storage.has_value());

    // Lowering the legalized schedule must succeed without explicit-folding errors.
    tree.apply_to_pipeline(p, cpu_t);
    Module m = p.compile_to_module(
        p.infer_arguments(), "fs_legalized", cpu_t.with_feature(Target::NoRuntime));
    PGAS_CHECK(!m.functions().empty());
    return true;
}

}  // namespace
