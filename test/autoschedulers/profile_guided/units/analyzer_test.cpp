// Unit tests for Analyzer, Fusion (subgraph cuts), FuncQueries, groups, and ProgramAlgebra.

#include "pgas_test_util.h"

#include "Config.h"
#include "analysis/Algebra.h"
#include "analysis/Dataflow.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Model.h"
#include "search/Diagnostics.h"
#include "search/FusionGroups.h"
#include "synthesis/Candidates.h"

namespace {

// Extension 1: Operand reuse-matrix axis discovery (`c` in 4D conv) + CPU/GPU candidate codegen.
PGAS_TEST(operand_reuse_axis_discovery_and_codegen) {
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

    ImageParam in_act(Float(32), 4, "in_act");
    ImageParam filt(Float(32), 4, "filt");
    in_act.dim(0).set_estimate(0, 64);
    in_act.dim(1).set_estimate(0, 50);
    in_act.dim(2).set_estimate(0, 40);
    in_act.dim(3).set_estimate(0, 2);
    filt.dim(0).set_estimate(0, 64);
    filt.dim(1).set_estimate(0, 3);
    filt.dim(2).set_estimate(0, 3);
    filt.dim(3).set_estimate(0, 64);

    Var x("x"), y("y"), c("c"), n("n");
    RDom r(0, 3, 0, 3, 0, 64, "r");
    Func conv("conv"), relu("relu");
    conv(x, y, c, n) = 0.0f;
    conv(x, y, c, n) += filt(c, r.x, r.y, r.z) * in_act(r.z, x + r.x, y + r.y, n);
    relu(x, y, c, n) = max(conv(x, y, c, n), 0.0f);
    relu.set_estimates({{0, 48}, {0, 38}, {0, 64}, {0, 2}});

    Pipeline p_conv(relu);
    FuncGraphInfo dag_cpu = analyze_func_graph(p_conv, host_t, cpu_hw);
    const FuncNode *conv_n = pgas_test::find_node_named(dag_cpu, "conv");
    const FuncNode *relu_n = pgas_test::find_node_named(dag_cpu, "relu");
    PGAS_CHECK(conv_n != nullptr && relu_n != nullptr);
    PGAS_CHECK(conv_n->stages.size() == 2 && conv_n->stages[1].reuse_lane_dim == 2);
    PGAS_CHECK(!conv_n->stages[1].broadcast_partner_dims.empty());
    PGAS_CHECK(conv_n->preferred_reuse_lane_dim == 2 && relu_n->preferred_reuse_lane_dim == 2);

    auto cpu_cands = enumerate_subgraph_candidates(dag_cpu, TraceReport{}, 0, host_t, cpu_hw, 24, 1);
    bool saw_cpu_reuse_axis = false;
    for (const ScheduleTree &cand : cpu_cands) {
        const FuncScheduleSpec *cs = pgas_test::find_func_named(cand, "conv");
        if (cs && !cs->storage_order.empty() && cs->storage_order[0] == "c") {
            saw_cpu_reuse_axis = true;
            break;
        }
    }
    PGAS_CHECK(saw_cpu_reuse_axis);

    if (host_t.arch == Target::X86) {
        Target gpu_t = host_t.with_feature(Target::CUDA).with_feature(Target::CUDACapability80);
        HardwareProfile gpu_hw = HardwareProfile::probe_for_target(gpu_t, /*allow_host_probe=*/false);
        gpu_hw.gpu.warp_or_simdgroup_width = 32;
        gpu_hw.gpu.max_threads_per_threadgroup = 1024;
        gpu_hw.gpu.threadgroup_memory_bytes = 49152;
        gpu_hw.gpu.max_registers_per_thread = 64;
        gpu_hw.gpu.compute_units = 48;

        FuncGraphInfo dag_gpu = analyze_func_graph(p_conv, gpu_t, gpu_hw);
        auto gpu_cands = enumerate_subgraph_candidates(dag_gpu, TraceReport{}, 0, gpu_t, gpu_hw, 20, 3);
        bool saw_gpu_reuse_and_async_shared = false;
        for (const ScheduleTree &cand : gpu_cands) {
            const FuncScheduleSpec *cs = pgas_test::find_func_named(cand, "conv");
            if (!cs || cs->placement != PlacementKind::ComputeAt ||
                cs->memory_type != MemoryType::Register) {
                continue;
            }
            bool has_async_in = false;
            for (const FuncScheduleSpec &fs : cand.funcs) {
                for (const StagingSpec &vn : fs.stagings) {
                    if (vn.kind == StagingKind::WrapEdge &&
                        vn.memory_type == MemoryType::GPUSharedAsync) {
                        has_async_in = true;
                        break;
                    }
                }
                if (has_async_in) {
                    break;
                }
            }
            if (has_async_in) {
                // Compile lowered PTX module to verify `cp.async` + per-lane Register legality!
                Func conv_c("conv"), relu_c("relu");
                conv_c(x, y, c, n) = 0.0f;
                conv_c(x, y, c, n) += filt(c, r.x, r.y, r.z) * in_act(r.z, x + r.x, y + r.y, n);
                relu_c(x, y, c, n) = max(conv_c(x, y, c, n), 0.0f);
                relu_c.set_estimates({{0, 48}, {0, 38}, {0, 64}, {0, 2}});
                ScheduleTree roundtrip = ScheduleTree::parse_json(cand.to_json());
                PGAS_CHECK(roundtrip.structural_hash() == cand.structural_hash());
                Pipeline p_mod(relu_c);
                roundtrip.apply_to_pipeline(p_mod, gpu_t);
                Module m = p_mod.compile_to_module(
                    p_mod.infer_arguments(), "pgas_conv_reuse_async", gpu_t.with_feature(Target::NoRuntime));
                PGAS_CHECK(!m.functions().empty());
                saw_gpu_reuse_and_async_shared = true;
                break;
            }
        }
        PGAS_CHECK(saw_gpu_reuse_and_async_shared);
    }
    return true;
}

// Extension 2: AST modular phase alignment (`y % 2`) & narrow-integer SIMD widening (`uint8 -> int16`).
PGAS_TEST(modular_phase_alignment_and_narrow_int_widening) {
    Target cpu_t = fixed_cpu_target();
    HardwareProfile cpu_hw = fixed_cpu_hw();
    cpu_hw.core_topology.performance_cores = 16;
    cpu_hw.core_topology.smt_threads_per_core = 2;
    cpu_hw.core_topology.thread_stack_bytes = 1048576ULL;
    cpu_hw.simd.vector_bits = 256;
    cpu_hw.simd.num_vector_registers = 16;
    cpu_hw.cache_hierarchy.l1d_bytes_per_core = 32768;
    cpu_hw.cache_hierarchy.l2_bytes_per_core = 524288;
    cpu_hw.cache_hierarchy.slc_or_l3_bytes = 33554432;

    ImageParam raw_u8(UInt(8), 2, "raw_u8");
    raw_u8.dim(0).set_estimate(0, 512);
    raw_u8.dim(1).set_estimate(0, 512);
    Var x("x"), y("y");
    Func demosaic("demosaic");
    demosaic(x, y) = select((y % 2) == 0,
                            cast<int16_t>(raw_u8(x, y)) + int16_t{3},
                            cast<int16_t>(raw_u8(x, y)) * int16_t{2});
    demosaic.set_estimates({{0, 512}, {0, 512}});

    Pipeline p_dem(demosaic);
    FuncGraphInfo dag_dem = analyze_func_graph(p_dem, cpu_t, cpu_hw);
    const FuncNode *dn = dag_dem.find_node(demosaic.name());
    PGAS_CHECK(dn != nullptr);
    PGAS_CHECK(dn->bytes_per_point == 2 && dn->min_ast_elem_bytes == 1);
    PGAS_CHECK(dn->phase_period_per_dim.size() >= 2 && dn->phase_period_per_dim[1] == 2);
    PGAS_CHECK((dn->align_quantum_y % 2) == 0);

    auto dem_cands = enumerate_subgraph_candidates(dag_dem, TraceReport{}, 0, cpu_t, cpu_hw, 12, 5);
    const int base_i16_lanes = cpu_hw.simd.natural_lanes(Int(16));
    bool saw_widened_vec_and_phase_unroll = false;
    for (const ScheduleTree &cand : dem_cands) {
        const FuncScheduleSpec *ds = cand.find_func(demosaic.name());
        if (!ds || ds->stages.empty()) {
            continue;
        }
        bool vec_widened = false;
        bool phase_unrolled = false;
        for (const SplitDirective &sp : ds->stages[0].splits) {
            for (const LoopBinding &lb : ds->stages[0].bindings) {
                if (lb.var == sp.inner_var && lb.annotation == LoopAnnotation::Vectorize &&
                    sp.factor >= base_i16_lanes * 2) {
                    vec_widened = true;
                }
                if (lb.var == sp.inner_var && lb.annotation == LoopAnnotation::Unroll &&
                    sp.factor == 2) {
                    phase_unrolled = true;
                }
            }
        }
        if (vec_widened && phase_unrolled) {
            saw_widened_vec_and_phase_unroll = true;
            break;
        }
    }
    PGAS_CHECK(saw_widened_vec_and_phase_unroll);
    return true;
}

// Extension 3: Symbolic finite-difference sublinear resampling detection (`cast<int>(floor(x / s))`).
PGAS_TEST(sublinear_resampling_detection) {
    Target cpu_t = fixed_cpu_target();
    HardwareProfile cpu_hw = fixed_cpu_hw();
    cpu_hw.core_topology.performance_cores = 16;
    cpu_hw.core_topology.smt_threads_per_core = 2;
    cpu_hw.core_topology.thread_stack_bytes = 1048576ULL;
    cpu_hw.simd.vector_bits = 256;
    cpu_hw.simd.num_vector_registers = 16;
    cpu_hw.cache_hierarchy.l1d_bytes_per_core = 32768;
    cpu_hw.cache_hierarchy.l2_bytes_per_core = 524288;
    cpu_hw.cache_hierarchy.slc_or_l3_bytes = 33554432;

    ImageParam low_in(Float(32), 3, "low_in");
    low_in.dim(0).set_estimate(0, 32);
    low_in.dim(1).set_estimate(0, 32);
    low_in.dim(2).set_estimate(0, 4);
    Var x("x"), y("y"), c("c");
    RDom rk(0, 3, "rk");
    Func coarse_grid("coarse_grid"), upsampled("upsampled");
    coarse_grid(x, y, c) = 0.0f;
    coarse_grid(x, y, c) += low_in(clamp(x + rk - 1, 0, 31), y, c) * 0.33f;

    Expr gx = clamp(cast<int>(floor(cast<float>(x) / 16.0f)), 0, 30);
    Expr gy = clamp(cast<int>(floor(cast<float>(y) / 16.0f)), 0, 30);
    upsampled(x, y, c) = 0.5f * (coarse_grid(gx, gy, c) + coarse_grid(gx + 1, gy + 1, c));
    upsampled.set_estimates({{0, 512}, {0, 512}, {0, 4}});

    Pipeline p_up(upsampled);
    FuncGraphInfo dag_up = analyze_func_graph(p_up, cpu_t, cpu_hw);
    const FuncNode *gn = dag_up.find_node(coarse_grid.name());
    const FuncNode *un = dag_up.find_node(upsampled.name());
    PGAS_CHECK(gn != nullptr && un != nullptr);
    PGAS_CHECK(gn->is_structural_cut && gn->cut_reason == CutReason::CoarseUpsampleSource);
    bool saw_upsample_edge = false;
    for (const EdgeFootprint &ef : un->incoming_edges) {
        if (ef.producer_name == "coarse_grid" && ef.is_upsample && ef.decimation_factor >= 8) {
            saw_upsample_edge = true;
        }
    }
    PGAS_CHECK(saw_upsample_edge);
    return true;
}

// Law 1 (Memory Placement & Staging Law):
// (a) Per-edge LUT pass-through: `LUT(g(x, y))` cuts `LUT` (`data_dependent_gather`),
// while keeping pointwise image chain `f0 -> g -> out` in the same subgraph!
// (b) Slice-independent `(z, c)` pyramid: `has_slice_independent_pyramid == true` and
// zero `multiscale_boundary` cut when per-slice octaves fit in L2!
PGAS_TEST(lut_passthrough_cut_and_slice_independent_pyramid) {
    Target cpu_t = fixed_cpu_target();
    HardwareProfile cpu_hw = fixed_cpu_hw();

    Var x("x"), y("y");
    Buffer<uint16_t, 2> raw_in(256, 256);
    raw_in.fill(128);
    Func lut("law1_lut"), f0("law1_f0"), g("law1_g"), out("law1_out");
    lut(x) = cast<uint8_t>(clamp(x / 4, 0, 255));
    f0(x, y) = raw_in(clamp(x, 0, 255), clamp(y, 0, 255)) + uint16_t(1);
    g(x, y) = f0(x, y) * uint16_t(2);
    out(x, y) = lut(clamp(cast<int>(g(x, y)), 0, 1023));
    out.set_estimates({{0, 256}, {0, 256}});
    Pipeline p_lut(out);
    FuncGraphInfo dag_lut = analyze_func_graph(p_lut, cpu_t, cpu_hw);
    const FuncNode *lut_n = dag_lut.find_node(lut.name());
    const FuncNode *f0_n = dag_lut.find_node(f0.name());
    const FuncNode *g_n = dag_lut.find_node(g.name());
    const FuncNode *out_n = dag_lut.find_node(out.name());
    PGAS_CHECK(lut_n && f0_n && g_n && out_n);
    PGAS_CHECK(lut_n->is_structural_cut && lut_n->cut_reason == CutReason::DataDependentGather);
    PGAS_CHECK(!f0_n->is_structural_cut && !g_n->is_structural_cut);
    PGAS_CHECK(f0_n->subgraph_id == out_n->subgraph_id && g_n->subgraph_id == out_n->subgraph_id);

    Var z("z"), c("c");
    Buffer<float, 4> vol_in(128, 128, 16, 2);
    vol_in.fill(1.0f);
    Func p0("law1_pyr0"), p1("law1_pyr1"), p2("law1_pyr2"), p3("law1_pyr3"), pout("law1_pout");
    p0(x, y, z, c) = vol_in(clamp(x, 0, 127), clamp(y, 0, 127), z, c);
    p1(x, y, z, c) = 0.5f * (p0(2 * x, 2 * y, z, c) + p0(2 * x + 1, 2 * y + 1, z, c));
    p2(x, y, z, c) = 0.5f * (p1(2 * x, 2 * y, z, c) + p1(2 * x + 1, 2 * y + 1, z, c));
    p3(x, y, z, c) = 0.5f * (p2(2 * x, 2 * y, z, c) + p2(2 * x + 1, 2 * y + 1, z, c));
    pout(x, y, z, c) = p1(x, y, z, c) + p2(x / 2, y / 2, z, c) + p3(x / 4, y / 4, z, c);
    pout.set_estimates({{0, 64}, {0, 64}, {0, 16}, {0, 2}});
    Pipeline p_pyr(pout);
    FuncGraphInfo dag_pyr = analyze_func_graph(p_pyr, cpu_t, cpu_hw);
    const FuncNode *p1_n = dag_pyr.find_node(p1.name());
    const FuncNode *p2_n = dag_pyr.find_node(p2.name());
    PGAS_CHECK(p1_n && p2_n);
    PGAS_CHECK(p1_n->has_slice_independent_pyramid && !p1_n->is_structural_cut);
    PGAS_CHECK(p2_n->has_slice_independent_pyramid && !p2_n->is_structural_cut);
    return true;
}

// Transitive diamond inline box propagation (`s1 -> s2 -> s3` + `s1 -> s3` must yield span_y == 3).
PGAS_TEST(diamond_inline_box_propagation) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();

    Var x("x"), y("y"), c("c");
    Buffer<float, 3> in(64, 64, 3);
    in.fill(1.0f);
    Func s1("dia_s1"), s2("dia_s2"), s3("dia_s3");
    s1(x, y, c) = in(clamp(x, 0, 63), clamp(y, 0, 63), c);
    s2(x, y, c) = 0.25f * (s1(x, y - 1, c) + 2.0f * s1(x, y, c) + s1(x, y + 1, c));
    s3(x, y, c) = 1.5f * s1(x, y, c) - 0.5f * s2(x, y, c);
    s3.set_estimates({{0, 64}, {0, 64}, {0, 3}});

    Pipeline p(s3);
    FuncGraphInfo dag = analyze_func_graph(p, cpu_t, cpu_hw);
    const FuncNode *n1 = dag.find_node(s1.name());
    const FuncNode *n3 = dag.find_node(s3.name());
    PGAS_CHECK(n1 != nullptr && n3 != nullptr);
    std::vector<int64_t> box = compute_exact_producer_box_extents(dag, *n1, *n3, {64, 1, 3});
    PGAS_CHECK(box.size() >= 2 && box[1] == 3);
    return true;
}

// A 4-octave GPU upsampling chain (matching local_laplacian's upsample->pointwise pattern)
// must be cut rather than fused into one subgraph spanning > 2 octaves.
PGAS_TEST(gpu_upsample_chain_is_cut_after_two_octaves) {
    const Target host_t = get_host_target();
    const Target cuda_t = host_t.with_feature(Target::CUDA).with_feature(Target::CUDACapability80);
    const HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t);
    Var x("x"), y("y");

    ImageParam in(Float(32), 2, "up_in");
    in.set_estimates({{0, 512}, {0, 512}});
    Func clamped = BoundaryConditions::repeat_edge(in);
    std::vector<Func> g(4), outg(4);
    g[0](x, y) = clamped(x, y) * 2.0f;
    for (int j = 1; j < 4; ++j) {
        Func dy("dy_" + std::to_string(j)), dx("dx_" + std::to_string(j));
        dy(x, y) = (g[j - 1](x, 2 * y) + g[j - 1](x, 2 * y + 1)) * 0.5f;
        dx(x, y) = (dy(2 * x, y) + dy(2 * x + 1, y)) * 0.5f;
        g[j] = dx;
    }
    outg[3](x, y) = g[3](x, y) + 1.0f;
    for (int j = 2; j >= 0; --j) {
        Func ux("ux_" + std::to_string(j)), uy("uy_" + std::to_string(j));
        ux(x, y) = lerp(g[j](x, y), outg[j + 1](x / 2, y / 2), 0.5f);
        uy(x, y) = (ux(x, y) + ux(x, y + 1)) * 0.5f;
        outg[j](x, y) = uy(x, y) + g[j](x, y);
    }
    outg[0].set_estimates({{0, 512}, {0, 512}});
    FuncGraphInfo gpu_dag = analyze_func_graph(Pipeline(outg[0]), cuda_t, gpu_hw);
    PGAS_CHECK(gpu_dag.find_node(outg[2].name())->is_structural_cut);
    return true;
}

// `compute_direct_producer_box_extents` must resolve direct edge boxes without pulling in
// ComputeRoot pyramid shortcuts (fixing false 766x510 TLB blowups on local_laplacian).
PGAS_TEST(direct_producer_box_skips_root_pyramid_shortcuts) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    Var x("x"), y("y");

    ImageParam in(Float(32), 2, "dp_in");
    in.set_estimates({{0, 512}, {0, 512}});
    Func gray("dp_gray"), down("dp_down"), out("dp_out");
    gray(x, y) = in(clamp(x, 0, 511), clamp(y, 0, 511)) * 0.5f;
    down(x, y) = (gray(2 * x, 2 * y) + gray(2 * x + 1, 2 * y + 1)) * 0.5f;
    out(x, y) = gray(x, y) + down(clamp(x / 2, 0, 255), clamp(y / 2, 0, 255));
    out.set_estimates({{0, 512}, {0, 512}});

    Pipeline p(out);
    FuncGraphInfo dag = analyze_func_graph(p, cpu_t, cpu_hw);
    const FuncNode *gn = dag.find_node(gray.name());
    const FuncNode *on = dag.find_node(out.name());
    PGAS_CHECK(gn && on);
    bool matched = false;
    std::vector<int64_t> direct = compute_direct_producer_box_extents(
        dag, *gn, *on, {16, 1}, nullptr, &matched);
    PGAS_CHECK(matched && direct.size() >= 2);
    PGAS_CHECK(direct[0] == 16 && direct[1] == 1);
    return true;
}

// Direct `Analyzer` stage/edge classification (`has_scatter_store`, `has_sequential_self_dep`,
// `has_data_dependent_gather`, and `shared_across_subgraphs` vs. small shared helper).
PGAS_TEST(analyzer_classifies_scatter_recurrence_gather_and_sharing) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    Var x("x"), y("y");

    ImageParam in(Int(32), 2, "da_in");
    in.set_estimates({{0, 128}, {0, 128}});
    Func small_h("da_small_h"), heavy_h("da_heavy_h"), hist("da_hist"), seq("da_seq"), out("da_out");
    small_h(x, y) = in(clamp(x, 0, 127), clamp(y, 0, 127)) + 1;
    // >20 ops so `heavy_h` exceeds `shared_helper_inline_max_ops` and triggers `shared_across_subgraphs`.
    Expr hv = small_h(x, y);
    for (int k = 0; k < 12; ++k) {
        hv = hv * 3 + k;
    }
    heavy_h(x, y) = hv;

    RDom rh(0, 128, 0, 16, "rh");
    hist(x) = 0;
    hist(clamp(heavy_h(rh.x, rh.y), 0, 127)) += 1;

    RDom rx(1, 127, "rx");
    seq(x, y) = heavy_h(x, y);
    seq(rx, y) = seq(rx - 1, y) + 1;

    out(x, y) = seq(x, y) + hist(clamp(small_h(x, y), 0, 127));
    out.set_estimates({{0, 128}, {0, 128}});

    FuncGraphInfo dag = analyze_func_graph(Pipeline(out), cpu_t, cpu_hw);
    const FuncNode *hn = dag.find_node(hist.name());
    const FuncNode *sn = dag.find_node(seq.name());
    const FuncNode *on = dag.find_node(out.name());
    const FuncNode *sm = dag.find_node(small_h.name());
    const FuncNode *hv_n = dag.find_node(heavy_h.name());
    PGAS_CHECK(hn && sn && on && sm && hv_n);
    PGAS_CHECK(hn->stages.size() >= 2 && hn->stages[1].has_scatter_store);
    PGAS_CHECK(sn->stages.size() >= 2 && sn->stages[1].has_sequential_self_dep);
    bool saw_gather = false;
    for (const EdgeFootprint &ef : on->incoming_edges) {
        if (ef.producer_name == hist.name() && ef.has_data_dependent_gather) {
            saw_gather = true;
        }
    }
    PGAS_CHECK(saw_gather);
    PGAS_CHECK(!sm->is_structural_cut);
    PGAS_CHECK(hv_n->is_structural_cut && hv_n->cut_reason == CutReason::SharedAcrossSubgraphs);
    return true;
}

// `is_pure_input_boundary_wrapper` accepts a pure clamped wrapper over `ImageParam`,
// but rejects derived arithmetic functions (`gray`).
PGAS_TEST(pure_input_boundary_wrapper_detection) {
    const Target cpu_t = fixed_cpu_target();
    Var x("x"), y("y");

    ImageParam in(Float(32), 3, "ibw_in");
    in.set_estimates({{0, 256}, {0, 256}, {0, 3}});
    Func clamped = BoundaryConditions::repeat_edge(in);
    Func gray("ibw_gray"), out("ibw_out");
    gray(x, y) = 0.299f * clamped(x, y, 0) + 0.587f * clamped(x, y, 1) + 0.114f * clamped(x, y, 2);
    out(x, y) = gray(x, y) * 2.0f;
    out.set_estimates({{0, 256}, {0, 256}});

    FuncGraphInfo dag = analyze_func_graph(Pipeline(out), cpu_t, fixed_cpu_hw());
    const FuncNode *gn = dag.find_node(gray.name());
    PGAS_CHECK(gn != nullptr);
    PGAS_CHECK(!is_pure_input_boundary_wrapper(dag, *gn, total_node_alu_ops(*gn), 32));
    bool found_pure_wrap = false;
    for (const FuncNode &n : dag.nodes) {
        if (n.is_wrapper && is_pure_input_boundary_wrapper(dag, n, total_node_alu_ops(n), 32)) {
            found_pure_wrap = true;
        }
    }
    PGAS_CHECK(found_pure_wrap);
    return true;
}

// `Fusion`: GPU `spatially_pure_scatter` cuts the pointwise `(x, y)` consumer (`blurz`)
// via `scatter_consumer_root` and skips `upx` half-steps for `multiscale_boundary`.
PGAS_TEST(gpu_spatially_pure_scatter_cuts_pointwise_consumer) {
    const Target host_t = get_host_target();
    const Target cuda_t = host_t.with_feature(Target::CUDA).with_feature(Target::CUDACapability80);
    const HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t);
    Var x("x"), y("y"), c("c"), k("k");

    ImageParam in_bg(Float(32), 2, "bg_in");
    in_bg.set_estimates({{0, 1536}, {0, 2560}});
    Func hist("bg_hist"), blurz("bg_blurz"), blury("bg_blury"), out_bg("bg_out");
    hist(x, y, k, c) = 0.0f;
    RDom rbg(0, 8, 0, 8, "rbg");
    Expr gx = x * 8 + rbg.x;
    Expr gy = y * 8 + rbg.y;
    Expr zi = clamp(cast<int>(in_bg(clamp(gx, 0, 1535), clamp(gy, 0, 2559)) * 7.0f), 0, 7);
    hist(x, y, zi, 0) += in_bg(clamp(gx, 0, 1535), clamp(gy, 0, 2559));
    hist(x, y, zi, 1) += 1.0f;
    blurz(x, y, k, c) = hist(x, y, clamp(k - 1, 0, 7), c) + 2.0f * hist(x, y, k, c) +
                        hist(x, y, clamp(k + 1, 0, 7), c);
    blury(x, y, k, c) = blurz(x, clamp(y - 1, 0, 319), k, c) + 2.0f * blurz(x, y, k, c) +
                        blurz(x, clamp(y + 1, 0, 319), k, c);
    out_bg(x, y) = blury(clamp(x / 8, 0, 191), clamp(y / 8, 0, 319), 0, 0);
    out_bg.set_estimates({{0, 1536}, {0, 2560}});

    FuncGraphInfo bg_dag = analyze_func_graph(Pipeline(out_bg), cuda_t, gpu_hw);
    const FuncNode *bn = bg_dag.find_node(blurz.name());
    const FuncNode *hn = bg_dag.find_node(hist.name());
    PGAS_CHECK(bn && hn);
    PGAS_CHECK(bn->is_structural_cut && bn->cut_reason == CutReason::ScatterConsumerRoot);
    PGAS_CHECK(!hn->is_structural_cut);

    // Single-producer `upx` upsample half-step must not produce a separate `multiscale_boundary` cut.
    Func small("up_small"), upx("up_upx"), upy("up_upy");
    small(x, y) = cast<float>(x + y);
    upx(x, y) = 0.5f * (small(clamp(x / 2, 0, 127), y) + small(clamp((x + 1) / 2, 0, 127), y));
    upy(x, y) = 0.5f * (upx(x, clamp(y / 2, 0, 127)) + upx(x, clamp((y + 1) / 2, 0, 127)));
    upy.set_estimates({{0, 256}, {0, 256}});
    FuncGraphInfo up_dag = analyze_func_graph(Pipeline(upy), cuda_t, gpu_hw);
    const FuncNode *uxn = up_dag.find_node(upx.name());
    PGAS_CHECK(uxn != nullptr && !uxn->is_structural_cut);
    return true;
}

PGAS_TEST(group_partition_and_gather_work) {
    const Target host_t = get_host_target();
    const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t);
    Var x("x"), y("y"), k("k");
    Func g("gw_g"), h("gw_h"), table("gw_table"), out("gw_out");
    g(x, y) = cast<float>(x + y) * 0.01f;
    h(x, y) = g(x, y) + g(x + 1, y);
    table(x, y, k) = g(x, y) * cast<float>(k);
    Expr idx = clamp(cast<int>(g(x, y)), 0, 6);
    out(x, y) = table(x, y, idx) + table(x, y, idx + 1) + h(x, y);
    out.set_estimates({{0, 256}, {0, 128}});
    table.set_estimate(k, 0, 8);
    Pipeline p(out);
    FuncGraphInfo dag = analyze_func_graph(p, host_t, cpu_hw);

    // The gather reads 2 of table's 8 levels per output point.
    const FuncNode *out_node = dag.find_node(out.name());
    PGAS_CHECK(out_node != nullptr);
    const EdgeFootprint *table_edge = nullptr;
    for (const EdgeFootprint &e : out_node->incoming_edges) {
        if (e.producer_name == table.name()) {
            table_edge = &e;
        }
    }
    PGAS_CHECK(table_edge != nullptr && table_edge->data_dependent_dims.size() == 3);
    PGAS_CHECK(!table_edge->data_dependent_dims[0] && !table_edge->data_dependent_dims[1]);
    PGAS_CHECK(table_edge->data_dependent_dims[2] && table_edge->distinct_index_exprs_per_dim[2] == 2);
    const PipelineWork work = compute_pipeline_work(dag);
    bool found_gather = false;
    for (const GatherWork &gw : work.gathers) {
        if (gw.producer == table.name()) {
            found_gather = true;
            PGAS_CHECK(gw.points_if_recomputed * 4 == gw.points_at_root);
        }
    }
    PGAS_CHECK(found_gather);

    // g at root, h computed inside out, table inlined into out: two groups, and out's group
    // reads g both directly and through the inlined table.
    ScheduleTree tree;
    for (const FuncNode &node : dag.nodes) {
        FuncScheduleSpec spec;
        spec.func_index = node.topo_index;
        spec.func_name = node.name;
        if (node.name == table.name()) {
            spec.placement = PlacementKind::ComputeInline;
        } else if (node.name == h.name()) {
            spec.placement = PlacementKind::ComputeAt;
            spec.compute_at_func = out.name();
            spec.compute_at_var = "y";
        }
        tree.funcs.push_back(spec);
    }
    const std::vector<Subgraph> groups = partition_into_groups(dag, tree);
    PGAS_CHECK(groups.size() == 2);
    const int g_idx = dag.find_node(g.name())->topo_index;
    const Subgraph *out_group = nullptr;
    for (const Subgraph &sg : groups) {
        if (dag.nodes[sg.root_cut_func_indices.at(0)].name == out.name()) {
            out_group = &sg;
        }
    }
    PGAS_CHECK(out_group != nullptr && out_group->func_indices.size() == 3);
    PGAS_CHECK(out_group->external_producer_indices == std::vector<int>{g_idx});

    Options opts;
    const GroupingMeasurement m = measure_grouping(p, dag, tree, host_t, cpu_hw, opts, "unit");
    PGAS_CHECK(m.whole_succeeded && m.groups.size() == 2 && m.all_groups_succeeded());
    PGAS_CHECK(m.sum_group_ms() > 0.0);
    return true;
}

// Standalone <1ms StageAlgebra: widening u8 * i8 -> i32 bilinear MMA vs narrow Max reduction.
PGAS_TEST(stage_algebra_classifies_mma_and_reductions) {
    Var x("x"), y("y"), c("c");
    RDom r(0, 16, "r");

    ImageParam a_u8(UInt(8), 2, "alg_a_u8");
    ImageParam b_i8(Int(8), 2, "alg_b_i8");
    StageAlgebra dot_alg = analyze_reduction_expr(
        {x, c}, cast<int32_t>(a_u8(r, x)) * cast<int32_t>(b_i8(c, r)), AssocOpKind::Sum);
    PGAS_CHECK(dot_alg.contraction.has_value());
    PGAS_CHECK(dot_alg.contraction->op == AssocOpKind::Sum);
    PGAS_CHECK(dot_alg.contraction->is_bilinear_mma);
    PGAS_CHECK(dot_alg.contraction->acc_type == Int(32));
    PGAS_CHECK(dot_alg.ops.widening_macc_ops >= 1 || dot_alg.ops.min_elem_bytes == 1);

    StageAlgebra max_alg = analyze_reduction_expr(
        {x, y}, a_u8(x + r, y), AssocOpKind::Max);
    PGAS_CHECK(max_alg.contraction.has_value());
    PGAS_CHECK(max_alg.contraction->op == AssocOpKind::Max);
    PGAS_CHECK(!max_alg.contraction->is_bilinear_mma);

    Buffer<uint8_t> raw_buf(64, 64, "alg_raw_buf");
    StageAlgebra id_wrap = analyze_pure_expr({x, y}, raw_buf(x, y));
    PGAS_CHECK(id_wrap.branch_folding.is_identity_image_wrapper);
    return true;
}

// AccessRelation algebraic laws: identity, nested affine solving, unify, and compose.
PGAS_TEST(access_relation_algebraic_laws) {
    Var x("x"), y("y"), k("k");

    AccessRelation id2 = AccessRelation::identity(2);
    PGAS_CHECK(id2.is_pointwise_identity());

    // Nested affine expression `2 * (x + 3) - 1` == `2 * x + 5` solved via `solve_expression`.
    AccessRelation nested = analyze_call_access({"x", "y"}, {}, {2 * (x + 3) - 1, (y + 4) / 2});
    PGAS_CHECK(nested.dims.size() == 2);
    PGAS_CHECK(nested.dims[0].kind == CoordKind::Affine);
    PGAS_CHECK(nested.dims[0].scale_num == 2 && nested.dims[0].scale_den == 1);
    PGAS_CHECK(nested.dims[0].min_offset == 5 && nested.dims[0].max_offset == 5);
    PGAS_CHECK(nested.dims[1].kind == CoordKind::Affine);
    PGAS_CHECK(nested.dims[1].scale_num == 1 && nested.dims[1].scale_den == 2);

    // Identity law: `compose(I, R) == R` and `compose(R, I) == R`.
    AccessRelation left_id = AccessRelation::compose(id2, nested);
    AccessRelation right_id = AccessRelation::compose(nested, id2);
    PGAS_CHECK(left_id.dims[0].scale_num == 2 && left_id.dims[0].min_offset == 5);
    PGAS_CHECK(right_id.dims[1].scale_den == 2);

    // Metamorphic composition check: `u(x) -> v(x) = u(2*x)` composed with `w(x) = v(x-1) + v(x+1)`
    // equals direct inlined relation `w_inl(x) = u(2*(x-1)) + u(2*(x+1))` (`scale=2/1`, `[-2..2]`, `span=5`).
    AccessRelation u_to_v = analyze_call_access({"x"}, {}, {2 * x});
    AccessRelation v_to_w = analyze_multi_site_access({"x"}, {}, {{x - 1}, {x + 1}});
    AccessRelation composed = AccessRelation::compose(u_to_v, v_to_w);
    AccessRelation direct_inlined =
        analyze_multi_site_access({"x"}, {}, {{2 * (x - 1)}, {2 * (x + 1)}});
    PGAS_CHECK(composed.dims[0].kind == CoordKind::Affine);
    PGAS_CHECK(composed.dims[0].scale_num == direct_inlined.dims[0].scale_num);
    PGAS_CHECK(composed.dims[0].min_offset == direct_inlined.dims[0].min_offset);
    PGAS_CHECK(composed.dims[0].max_offset == direct_inlined.dims[0].max_offset);
    PGAS_CHECK(composed.dims[0].stencil_span() == 5);

    // Gather selectivity composition (`local_laplacian` pattern):
    // `g0(x, y, k) -> l0(x, y, k)` (Identity) composed with `out(x, y) = l0(x, y, idx) + l0(x, y, idx+1)`.
    ImageParam idx_im(Int(32), 2, "alg_idx_im");
    Expr idx = clamp(idx_im(x, y), 0, 6);
    AccessRelation g0_to_l0 = AccessRelation::identity(3);
    AccessRelation l0_to_out =
        analyze_multi_site_access({"x", "y"}, {}, {{x, y, idx}, {x, y, clamp(idx + 1, 0, 7)}}, {1024, 1024, 8});
    AccessRelation g0_to_out = AccessRelation::compose(g0_to_l0, l0_to_out);
    PGAS_CHECK(g0_to_out.is_pure_spatial_affine(2));
    PGAS_CHECK(g0_to_out.dims[2].is_data_dependent());
    PGAS_CHECK(g0_to_out.dims[2].distinct_exprs == 2);
    PGAS_CHECK(g0_to_out.evaluated_points_per_consumer_point({1024, 1024, 8}) == 2);
    return true;
}

// Target-free `analyze_program_graph` reused across distinct CPU and GPU `partition_for_hardware` runs.
PGAS_TEST(program_graph_reused_across_hardware_partitions) {
    Var x("x"), y("y");
    RDom r(0, 16, "r");

    ImageParam in(Float(32), 2, "alg_reuse_in");
    in.set_estimates({{0, 512}, {0, 512}});
    Func f0("alg_f0"), f1("alg_f1"), out("alg_out");
    f0(x, y) = in(clamp(x, 0, 511), clamp(y, 0, 511)) * 2.0f;
    f1(x, y) = f0(x - 1, y) + f0(x + 1, y);
    out(x, y) = f1(x, y - 1) + f1(x, y + 1);
    out.set_estimates({{0, 512}, {0, 512}});
    Pipeline p(out);

    FuncGraphInfo base_prog = analyze_program_graph(p);
    PGAS_CHECK(base_prog.subgraphs.empty());  // No hardware partitioning applied yet!
    const int f0_i = base_prog.find_node(f0.name())->topo_index;
    const int out_i = base_prog.find_node(out.name())->topo_index;
    AccessRelation eff_rel = compose_effective_edge_relation(base_prog, f0_i, out_i);
    PGAS_CHECK(eff_rel.dims.size() == 2);
    PGAS_CHECK(eff_rel.dims[0].stencil_span() == 3 && eff_rel.dims[1].stencil_span() == 3);

    // A chain of 30 diamonds has 2^30 producer->consumer paths; composition must stay linear.
    {
        ImageParam din(Float(32), 2, "alg_diamond_in");
        din.set_estimates({{0, 512}, {0, 512}});
        Func head("alg_diamond_head");
        head(x, y) = din(clamp(x, 0, 511), clamp(y, 0, 511));
        Func cur = head;
        for (int i = 0; i < 30; ++i) {
            Func l("alg_diamond_l" + std::to_string(i)), r("alg_diamond_r" + std::to_string(i));
            Func j("alg_diamond_j" + std::to_string(i));
            l(x, y) = cur(x, y) * 2.0f;
            r(x, y) = cur(x + 1, y) + 1.0f;
            j(x, y) = l(x, y) + r(x, y);
            cur = j;
        }
        cur.set_estimates({{0, 512}, {0, 512}});
        FuncGraphInfo diamond = analyze_program_graph(Pipeline(cur));
        AccessRelation chain_rel = compose_effective_edge_relation(
            diamond, diamond.find_node(head.name())->topo_index, diamond.find_node(cur.name())->topo_index);
        PGAS_CHECK(chain_rel.dims.size() == 2);
    }

    const Target cpu_t("x86-64-linux-avx2");
    const Target gpu_t("x86-64-linux-cuda-cuda_capability_80");
    FuncGraphInfo cpu_dag = base_prog;
    FuncGraphInfo gpu_dag = base_prog;
    partition_for_hardware(cpu_t, HardwareProfile::probe_for_target(cpu_t, false), TuningConfig{}, cpu_dag);
    partition_for_hardware(gpu_t, HardwareProfile::probe_for_target(gpu_t, false), TuningConfig{}, gpu_dag);
    PGAS_CHECK(!cpu_dag.subgraphs.empty() && !gpu_dag.subgraphs.empty());
    return true;
}

PGAS_TEST(producer_box_queries_and_algebra_firewall) {
    Var x("x"), y("y"), k("k");
    ImageParam a(Float(32), 2, "bo_a"), b(Float(32), 2, "bo_b");
    a.set_estimates({{0, 64}, {0, 64}});
    b.set_estimates({{0, 64}, {0, 64}});

    Func mux_tbl("bo_mux"), blur("bo_blur"), out("bo_out");
    mux_tbl(x, y, k) = mux(k, {a(x, y), b(x, y)});
    blur(x, y) = mux_tbl(x - 1, y, 0) + mux_tbl(x, y, 1) + mux_tbl(x + 1, y, 0);
    out(x, y) = blur(x, y) * 0.5f;
    out.set_estimates({{0, 64}, {0, 64}});

    Pipeline p(out);
    const Target host_t = get_host_target();
    HardwareProfile hw = HardwareProfile::probe_for_target(host_t, /*allow_host_probe=*/false);
    FuncGraphInfo dag = analyze_func_graph(p, host_t, hw);

    const FuncNode *mux_n = dag.find_node(mux_tbl.name());
    const FuncNode *blur_n = dag.find_node(blur.name());
    const FuncNode *out_n = dag.find_node(out.name());
    PGAS_CHECK(mux_n != nullptr && blur_n != nullptr && out_n != nullptr);
    PGAS_CHECK(!mux_n->stages.empty() &&
               mux_n->stages[0].algebra.branch_folding.has_select_or_mux &&
               mux_n->stages[0].algebra.branch_folding.is_pure_select_mux_only);
    PGAS_CHECK(!blur_n->stages.empty() &&
               !blur_n->stages[0].algebra.branch_folding.is_pure_select_mux_only);

    bool matched = false;
    const std::vector<int64_t> direct_box =
        compute_direct_producer_box_extents(dag, *mux_n, *blur_n, {16, 8}, nullptr, &matched);
    PGAS_CHECK(matched && direct_box.size() == 3 && direct_box[0] == 18 && direct_box[1] == 8);
    const std::vector<int64_t> exact_box =
        compute_exact_producer_box_extents(dag, *mux_n, *out_n, {16, 8});
    PGAS_CHECK(exact_box.size() == 3 && exact_box[0] == 18 && exact_box[1] == 8);
    return true;
}

PGAS_TEST(algebra_reuse_decoupling_injective_scatter_and_host_only_fp64) {
    Var x("x"), y("y"), c("c");

    // 1. `AccessRelation::reuse_ratio` and `AccessRelation::has_crossed_stride1()`.
    {
        const AccessRelation rel_1d = analyze_call_access({"x", "y"}, {}, {x});
        PGAS_CHECK(std::abs(rel_1d.reuse_ratio({32, 8}, {32}) - 8.0) < 1e-9);
        PGAS_CHECK(!rel_1d.has_crossed_stride1());

        const AccessRelation rel_tr = analyze_call_access({"x", "y"}, {}, {y, x});
        PGAS_CHECK(rel_tr.has_crossed_stride1());

        const AccessRelation rel_id = analyze_call_access({"x", "y"}, {}, {x, y});
        PGAS_CHECK(!rel_id.has_crossed_stride1());

        Func coord("alg_coord"), read2d("alg_read2d");
        coord(x) = cast<float>(x) * 0.5f;
        read2d(x, y) = coord(x) + cast<float>(y);
        read2d.set_estimates({{0, 32}, {0, 8}});
        FuncGraphInfo dag_rel = analyze_program_graph(Pipeline(read2d));
        const FuncNode *r2d_n = dag_rel.find_node(read2d.name());
        PGAS_CHECK(r2d_n != nullptr && r2d_n->incoming_edges.size() == 1);
        PGAS_CHECK(std::abs(r2d_n->incoming_edges[0].relation.reuse_ratio({32, 8}, {32}) - 8.0) < 1e-9);
    }

    // 2. `is_pure_dim_decoupled`: channel-independent pointwise vs. cross-channel + coordinate use.
    {
        ImageParam in(Float(32), 3, "alg_dec_in");
        in.set_estimates({{0, 64}, {0, 64}, {0, 3}});
        Func f("alg_dec_f"), g("alg_dec_g"), sink("alg_dec_sink");
        f(x, y, c) = in(x, y, c) * 2.0f;
        g(x, y, c) = in(x, y, 0) + in(x, y, 1) + cast<float>(c);
        sink(x, y, c) = f(x, y, c) + g(x, y, c);
        sink.set_estimates({{0, 64}, {0, 64}, {0, 3}});

        FuncGraphInfo dag_dec = analyze_program_graph(Pipeline(sink));
        const FuncNode *fn = dag_dec.find_node(f.name());
        const FuncNode *gn = dag_dec.find_node(g.name());
        PGAS_CHECK(fn != nullptr && gn != nullptr);
        PGAS_CHECK(is_pure_dim_decoupled(*fn, 2));
        PGAS_CHECK(!is_pure_dim_decoupled(*gn, 2));
    }

    // 3. `ScatterTrait::injective_rvar_mask`: bounding-box scatter vs. colliding histogram.
    {
        ImageParam x0(Int(32), 1, "alg_bb_x0"), y0(Int(32), 1, "alg_bb_y0");
        ImageParam val(Float(32), 1, "alg_bb_val");
        x0.set_estimates({{0, 4}});
        y0.set_estimates({{0, 4}});
        val.set_estimates({{0, 4}});
        Func canvas("alg_bb_canvas");
        canvas(x, y) = 0.0f;
        RDom r(0, 8, 0, 8, 0, 4, "alg_bb_r");
        canvas(x0(r.z) + r.x, y0(r.z) + r.y) = val(r.z);
        canvas.set_estimates({{0, 64}, {0, 64}});

        FuncGraphInfo dag_bb = analyze_program_graph(Pipeline(canvas));
        const FuncNode *cn = dag_bb.find_node(canvas.name());
        PGAS_CHECK(cn != nullptr && cn->stages.size() == 2 &&
                   cn->stages[1].algebra.scatter.has_value());
        const uint32_t bb_mask = cn->stages[1].algebra.scatter->injective_rvar_mask;
        PGAS_CHECK((bb_mask & (uint32_t{1} << 0)) != 0u);
        PGAS_CHECK((bb_mask & (uint32_t{1} << 1)) != 0u);
        PGAS_CHECK((bb_mask & (uint32_t{1} << 2)) == 0u);

        ImageParam img(Int(32), 2, "alg_hist_img");
        img.set_estimates({{0, 32}, {0, 32}});
        Var b("b");
        Func hist("alg_hist");
        hist(b) = 0;
        RDom rh(0, 32, 0, 32, "alg_hist_r");
        hist(clamp(img(rh.x, rh.y), 0, 15)) += 1;
        hist.set_estimates({{0, 16}});

        FuncGraphInfo dag_hist = analyze_program_graph(Pipeline(hist));
        const FuncNode *hn = dag_hist.find_node(hist.name());
        PGAS_CHECK(hn != nullptr && hn->stages.size() == 2 &&
                   hn->stages[1].algebra.scatter.has_value());
        PGAS_CHECK(hn->stages[1].algebra.scatter->injective_rvar_mask == 0u);
    }

    // 4. `CutReason::HostOnlyType` & `Legalize` host-CPU retention on Metal (`supports_fp64 == false`).
    {
        const Target metal_t("arm-64-macos-metal");
        PGAS_CHECK(!HardwareCapabilities::from_target(metal_t).supports_fp64);
        const HardwareProfile metal_hw = load_hw_profile("apple_m5_max_metal.json");

        ImageParam in(Float(32), 2, "alg_mtl_in");
        in.set_estimates({{0, 64}, {0, 64}});
        Func tbl("alg_mtl_tbl"), out("alg_mtl_out");
        tbl(x) = sin(cast<double>(x) * Expr(0.1));
        out(x, y) = cast<float>(tbl(clamp(x, 0, 15))) * in(x, y);
        out.set_estimates({{0, 64}, {0, 64}});

        Pipeline pipe(out);
        FuncGraphInfo dag = analyze_func_graph(pipe, metal_t, metal_hw);
        const FuncNode *tn = dag.find_node(tbl.name());
        const FuncNode *on = dag.find_node(out.name());
        PGAS_CHECK(tn != nullptr && on != nullptr);
        PGAS_CHECK(tn->is_structural_cut && tn->cut_reason == CutReason::HostOnlyType);

        auto has_gpu_bindings = [](const FuncScheduleSpec &fs) {
            for (const StageScheduleSpec &st : fs.stages) {
                for (const LoopBinding &lb : st.bindings) {
                    if (lb.annotation == LoopAnnotation::GPUBlock ||
                        lb.annotation == LoopAnnotation::GPUThread ||
                        lb.annotation == LoopAnnotation::GPULane) {
                        return true;
                    }
                }
            }
            return false;
        };

        ScheduleTree tree = generate_baseline_schedule(dag, metal_t, metal_hw);
        FuncScheduleSpec *ts = tree.find_func(tbl.name());
        const FuncScheduleSpec *os = tree.find_func(out.name());
        PGAS_CHECK(ts != nullptr && os != nullptr);
        PGAS_CHECK(ts->placement == PlacementKind::ComputeRoot && !has_gpu_bindings(*ts));
        PGAS_CHECK(has_gpu_bindings(*os));

        ts->stages[0].bindings.push_back(LoopBinding{"x", LoopAnnotation::GPUThread, false});
        legalize_schedule(tree, dag, nullptr, metal_t, metal_hw);
        PGAS_CHECK(ts->placement == PlacementKind::ComputeRoot && !has_gpu_bindings(*ts));
        PGAS_CHECK(has_gpu_bindings(*tree.find_func(out.name())));

        tree.apply_to_pipeline(pipe, metal_t);
        Module mod = pipe.compile_to_module(
            pipe.infer_arguments(), "metal_fp64_host_mod", metal_t.with_feature(Target::NoRuntime));
        PGAS_CHECK(!mod.functions().empty());
    }
    return true;
}

PGAS_TEST(func_bitset_inline_overflow_algebra_and_scans) {
    FuncBitSet empty_bs;
    PGAS_CHECK(empty_bs.empty() && !empty_bs.any() && empty_bs.count() == 0);
    empty_bs.set(-1);
    empty_bs.reset(-7);
    PGAS_CHECK(!empty_bs.test(-1) && !empty_bs.test(0) && !empty_bs.test(700) && empty_bs.empty());

    // Inline storage boundary bits (`<= 576` bits: 0, 63, 64, 534, 575).
    FuncBitSet inline_bs;
    const std::vector<FuncId> inline_ids = {0, 63, 64, 534, 575};
    for (FuncId id : inline_ids) {
        inline_bs.set(id);
    }
    PGAS_CHECK(inline_bs.any() && !inline_bs.empty() && inline_bs.count() == inline_ids.size());
    for (FuncId id : inline_ids) {
        PGAS_CHECK(inline_bs.test(id));
    }
    PGAS_CHECK(!inline_bs.test(1) && !inline_bs.test(62) && !inline_bs.test(574) && !inline_bs.test(576));

    std::vector<FuncId> asc;
    inline_bs.for_each([&](FuncId id) { asc.push_back(id); });
    PGAS_CHECK(asc == inline_ids);

    std::vector<FuncId> desc;
    inline_bs.for_each_reverse([&](FuncId id) { desc.push_back(id); });
    const std::vector<FuncId> expected_desc(inline_ids.rbegin(), inline_ids.rend());
    PGAS_CHECK(desc == expected_desc);

    // Dynamic overflow (`> 576` bits), set algebra (`|=`, `&=`, `-=`), and trailing-zero equality.
    FuncBitSet over_bs(600);
    over_bs.set(64);
    over_bs.set(576);
    over_bs.set(700);
    PGAS_CHECK(over_bs.count() == 3 && over_bs.test(576) && over_bs.test(700));

    FuncBitSet union_bs = inline_bs;
    union_bs |= over_bs;
    PGAS_CHECK(union_bs.count() == 7 && union_bs.test(0) && union_bs.test(575) &&
               union_bs.test(576) && union_bs.test(700));

    FuncBitSet inter_bs = inline_bs;
    inter_bs &= over_bs;
    PGAS_CHECK(inter_bs.count() == 1 && inter_bs.test(64) && !inter_bs.test(700));

    FuncBitSet diff_bs = union_bs;
    diff_bs -= over_bs;
    PGAS_CHECK(diff_bs.count() == 4 && !diff_bs.test(64) && !diff_bs.test(576) && !diff_bs.test(700));

    // Resetting dynamic overflow bits preserves logical equality with inline-only bitsets.
    FuncBitSet trimmed = union_bs;
    trimmed.reset(576);
    trimmed.reset(700);
    PGAS_CHECK(trimmed == inline_bs);

    FuncBitSet all_576 = FuncBitSet::all(576);
    FuncBitSet all_600 = FuncBitSet::all(600);
    PGAS_CHECK(all_576.count() == 576 && all_576.test(0) && all_576.test(575) && !all_576.test(576));
    PGAS_CHECK(all_600.count() == 600 && all_600.test(599) && !all_600.test(600));

    // Early-stop `bool` return on forward and reverse bit-scans.
    std::vector<FuncId> stopped_fwd;
    union_bs.for_each([&](FuncId id) -> bool {
        stopped_fwd.push_back(id);
        return id < 534;
    });
    PGAS_CHECK((stopped_fwd == std::vector<FuncId>{0, 63, 64, 534}));

    std::vector<FuncId> stopped_rev;
    union_bs.for_each_reverse([&](FuncId id) -> bool {
        stopped_rev.push_back(id);
        return id > 534;
    });
    PGAS_CHECK((stopped_rev == std::vector<FuncId>{700, 576, 575, 534}));
    return true;
}

PGAS_TEST(resolved_graph_indices_and_cone_combinators) {
    Var x("x"), y("y");
    ImageParam ext_in(Float(32), 2, "cone_ext_in");
    ext_in.set_estimates({{0, 64}, {0, 64}});

    Func f0("cone_f0"), f1("cone_f1"), f2("cone_f2"), f3("cone_f3"), out("cone_out");
    f0(x, y) = ext_in(clamp(x, 0, 63), clamp(y, 0, 63)) + 1.0f;
    f1(x, y) = f0(x, y) * 2.0f;
    f2(x, y) = f0(x + 1, y) * 3.0f;
    f3(x, y) = f2(x, y) + f1(x, y);  // Intentionally calls `f2` before `f1`
    out(x, y) = f3(x, y) * 0.5f;
    out.set_estimates({{0, 64}, {0, 64}});

    Pipeline p(out);
    FuncGraphInfo dag = analyze_program_graph(p);
    const FuncId i0 = dag.find_node_index(f0.name());
    const FuncId i1 = dag.find_node_index(f1.name());
    const FuncId i2 = dag.find_node_index(f2.name());
    const FuncId i3 = dag.find_node_index(f3.name());
    const FuncId io = dag.find_node_index(out.name());
    PGAS_CHECK(i0 >= 0 && i1 >= 0 && i2 >= 0 && i3 >= 0 && io >= 0);
    PGAS_CHECK(dag.find_node_index(ext_in.name()) == kInvalidFuncId);
    PGAS_CHECK(dag.node_at(kInvalidFuncId) == nullptr &&
               dag.node_at(static_cast<FuncId>(dag.nodes.size())) == nullptr);

    const FuncNode *n0 = dag.node_at(i0);
    const FuncNode *n3 = dag.node_at(i3);
    PGAS_CHECK(n0 != nullptr && n3 != nullptr);
    // `ImageParam` calls lower through Halide's `_im` wrapper `FuncNode`, which itself has no producers.
    PGAS_CHECK(n0->producer_indices.size() == 1);
    const FuncNode *in_wrap = dag.node_at(n0->producer_indices[0]);
    PGAS_CHECK(in_wrap != nullptr && in_wrap->is_wrapper && in_wrap->producer_indices.empty());
    PGAS_CHECK(n0->consumer_indices.size() == 2 && n0->consumer_indices[0] < n0->consumer_indices[1]);
    PGAS_CHECK(n3->producer_indices.size() == 2 && n3->producer_indices[0] < n3->producer_indices[1]);
    for (const EdgeFootprint &ef : n3->incoming_edges) {
        PGAS_CHECK(ef.consumer_idx == i3);
        PGAS_CHECK(ef.producer_idx == i1 || ef.producer_idx == i2);
    }

    // Producer cone from `out` stopping at `{f1, f2}` visits `{out, f3}` and never crosses to `f0`.
    FuncBitSet prod_seeds, prod_stop, prod_visited;
    prod_seeds.set(io);
    prod_stop.set(i1);
    prod_stop.set(i2);
    for_each_in_producer_cone(dag, prod_seeds, prod_stop, [&](FuncId id, const FuncNode &) {
        prod_visited.set(id);
    });
    PGAS_CHECK(prod_visited.count() == 2 && prod_visited.test(io) && prod_visited.test(i3) &&
               !prod_visited.test(i0));

    // Consumer cone from `f0` stopping at `{f3}` visits `{f0, f1, f2}` and stops before `f3` / `out`.
    FuncBitSet cons_seeds, cons_stop, cons_visited;
    cons_seeds.set(i0);
    cons_stop.set(i3);
    for_each_in_consumer_cone(dag, cons_seeds, cons_stop, [&](const FuncNode &n) {
        cons_visited.set(n.topo_index);
    });
    PGAS_CHECK(cons_visited.count() == 3 && cons_visited.test(i0) && cons_visited.test(i1) &&
               cons_visited.test(i2) && !cons_visited.test(i3) && !cons_visited.test(io));

    // Topological & reverse-topological folds + `Subgraph::member_mask()`.
    partition_for_hardware(fixed_cpu_target(), fixed_cpu_hw(), TuningConfig{}, dag);
    PGAS_CHECK(!dag.subgraphs.empty());
    const FuncBitSet sg_mask = dag.subgraphs[0].member_mask();
    PGAS_CHECK(sg_mask.count() == dag.subgraphs[0].func_indices.size());

    const FuncBitSet all_nodes = FuncBitSet::all(dag.nodes.size());
    const auto fwd_ids = fold_topological(
        dag, all_nodes, std::vector<FuncId>{}, [](std::vector<FuncId> acc, FuncId id) {
            acc.push_back(id);
            return acc;
        });
    const auto rev_ids = fold_reverse_topological(
        dag, all_nodes, std::vector<FuncId>{}, [](std::vector<FuncId> acc, const FuncNode &n) {
            acc.push_back(static_cast<FuncId>(n.topo_index));
            return acc;
        });
    PGAS_CHECK(fwd_ids.size() == dag.nodes.size() && rev_ids.size() == dag.nodes.size());
    PGAS_CHECK(std::is_sorted(fwd_ids.begin(), fwd_ids.end()));
    PGAS_CHECK(std::equal(fwd_ids.begin(), fwd_ids.end(), rev_ids.rbegin()));

    // Synthetic hand-built `FuncGraphInfo` fallback before & after `rebuild_index_links()`.
    FuncGraphInfo synth;
    synth.nodes.resize(2);
    synth.nodes[0].name = "syn_a";
    synth.nodes[0].consumers = {"syn_b"};
    synth.nodes[1].name = "syn_b";
    synth.nodes[1].producers = {"ext_buf", "syn_a"};
    EdgeFootprint ext_ef, fn_ef;
    ext_ef.producer_name = "ext_buf";
    fn_ef.producer_name = "syn_a";
    synth.nodes[1].incoming_edges = {ext_ef, fn_ef};

    FuncBitSet s_seeds, s_seen;
    s_seeds.set(1);
    for_each_in_producer_cone(synth, s_seeds, FuncBitSet{}, [&](FuncId id) { s_seen.set(id); });
    PGAS_CHECK(s_seen.count() == 2 && s_seen.test(0) && s_seen.test(1));

    synth.rebuild_index_links();
    PGAS_CHECK(synth.nodes[1].producer_indices == std::vector<FuncId>{0});
    PGAS_CHECK(synth.nodes[0].consumer_indices == std::vector<FuncId>{1});
    PGAS_CHECK(synth.nodes[1].incoming_edges[0].producer_idx == kInvalidFuncId);
    PGAS_CHECK(synth.nodes[1].incoming_edges[1].producer_idx == 0);
    PGAS_CHECK(synth.nodes[1].incoming_edges[1].consumer_idx == 1);
    return true;
}

PGAS_TEST(effective_read_edges_compose_inline_and_split_cone) {
    Var x("x"), y("y");
    ImageParam raw_in(Float(32), 2, "eff_raw_in");
    raw_in.set_estimates({{0, 128}, {0, 128}});

    Func stage_in("eff_in"), mid("eff_mid"), out("eff_out");
    stage_in(x, y) = raw_in(clamp(x, 0, 127), clamp(y, 0, 127)) * 2.0f;
    mid(x, y) = stage_in(x - 1, y) + stage_in(x + 1, y);
    out(x, y) = mid(x, y - 2) + mid(x, y + 2);
    out.set_estimates({{0, 128}, {0, 128}});

    FuncGraphInfo dag = analyze_program_graph(Pipeline(out));
    const FuncId in_idx = dag.find_node_index(stage_in.name());
    const FuncId mid_idx = dag.find_node_index(mid.name());
    const FuncId out_idx = dag.find_node_index(out.name());
    PGAS_CHECK(in_idx >= 0 && mid_idx >= 0 && out_idx >= 0);

    ScheduleTree tree;
    for (const FuncNode &n : dag.nodes) {
        FuncScheduleSpec fs;
        fs.func_index = n.topo_index;
        fs.func_name = n.name;
        fs.placement = (n.topo_index == mid_idx) ? PlacementKind::ComputeInline : PlacementKind::ComputeRoot;
        tree.funcs.push_back(std::move(fs));
    }
    PGAS_CHECK(tree.spec_at(mid_idx) == &tree.funcs[static_cast<size_t>(mid_idx)]);
    PGAS_CHECK(tree.spec_for(*dag.node_at(mid_idx)) == &tree.funcs[static_cast<size_t>(mid_idx)]);
    PGAS_CHECK(tree.spec_at(kInvalidFuncId) == nullptr);

    // 1. `mid` is `ComputeInline`: effective read of `out` composes `in -> mid -> out` (`3 x 5` stencil).
    const std::vector<EffectiveReadEdge> inl_edges = collect_effective_read_edges(dag, tree, out_idx);
    PGAS_CHECK(inl_edges.size() == 1);
    PGAS_CHECK(inl_edges[0].producer_idx == in_idx && inl_edges[0].consumer_idx == out_idx);
    PGAS_CHECK(inl_edges[0].consumer_stage == 0 && !inl_edges[0].via_split_cone);
    PGAS_CHECK(inl_edges[0].call_site_count == 4);
    PGAS_CHECK(inl_edges[0].relation.dims.size() == 2);
    PGAS_CHECK(inl_edges[0].relation.dims[0].min_offset == -1 &&
               inl_edges[0].relation.dims[0].max_offset == 1 &&
               inl_edges[0].relation.dims[0].stencil_span() == 3);
    PGAS_CHECK(inl_edges[0].relation.dims[1].min_offset == -2 &&
               inl_edges[0].relation.dims[1].max_offset == 2 &&
               inl_edges[0].relation.dims[1].stencil_span() == 5);

    // 2. `mid` is `ComputeRoot`: effective read stops at `mid` (`1 x 5` stencil, `!via_split_cone`).
    tree.spec_at(mid_idx)->placement = PlacementKind::ComputeRoot;
    const std::vector<EffectiveReadEdge> root_edges = collect_effective_read_edges(dag, tree, out_idx);
    PGAS_CHECK(root_edges.size() == 1);
    PGAS_CHECK(root_edges[0].producer_idx == mid_idx && !root_edges[0].via_split_cone);
    PGAS_CHECK(root_edges[0].call_site_count == 2);
    PGAS_CHECK(root_edges[0].relation.dims.size() == 2 &&
               root_edges[0].relation.dims[0].stencil_span() == 1 &&
               root_edges[0].relation.dims[1].stencil_span() == 5);

    // 3. `mid` is `ComputeInline` with a `SplitCone` targeting `out`: stops at `mid` (`via_split_cone`).
    FuncScheduleSpec *mid_spec = tree.spec_at(mid_idx);
    mid_spec->placement = PlacementKind::ComputeInline;
    StagingSpec sc;
    sc.kind = StagingKind::SplitCone;
    sc.consumer_funcs = {out.name()};
    sc.anchor_func = out.name();
    sc.compute_at_var = "y";
    mid_spec->stagings.push_back(std::move(sc));

    const std::vector<EffectiveReadEdge> clone_edges = collect_effective_read_edges(dag, tree, out_idx);
    PGAS_CHECK(clone_edges.size() == 1);
    PGAS_CHECK(clone_edges[0].producer_idx == mid_idx && clone_edges[0].via_split_cone);
    PGAS_CHECK(clone_edges[0].relation.dims.size() == 2 &&
               clone_edges[0].relation.dims[0].stencil_span() == 1 &&
               clone_edges[0].relation.dims[1].stencil_span() == 5);

    // Reordered `ScheduleTree::funcs` exercises `spec_at` / `spec_for` fallback paths.
    std::reverse(tree.funcs.begin(), tree.funcs.end());
    PGAS_CHECK(tree.spec_at(mid_idx)->func_name == mid.name());
    PGAS_CHECK(tree.spec_for(*dag.node_at(mid_idx))->func_name == mid.name());
    int visited_count = 0;
    for_each_effective_read_edge(dag, tree, out_idx, [&](const EffectiveReadEdge &e) -> bool {
        ++visited_count;
        PGAS_CHECK(e.producer_idx == mid_idx && e.via_split_cone);
        return false;
    });
    PGAS_CHECK(visited_count == 1);
    return true;
}

PGAS_TEST(scalar_float_and_int_param_estimates_bound_rdom_and_repeat_edge_boxes) {
    Var x("x"), y("y");
    const int w = 192;
    const int h = 320;

    Param<int> slices("lb_slices");
    Param<int> focus_depth("lb_focus_depth");
    Param<float> blur_radius_scale("lb_blur_radius_scale");
    Param<bool> enable_blur("lb_enable_blur");
    slices.set_estimate(32);
    focus_depth.set_estimate(13);
    blur_radius_scale.set_estimate(0.5f);
    enable_blur.set_estimate(true);

    ImageParam im(Float(32), 2, "lb_im");
    ImageParam idx(Int(32), 2, "lb_idx");
    im.set_estimates({{0, w}, {0, h}});
    idx.set_estimates({{0, w}, {0, h}});

    // `cast<int>(max(32 - 13, 13) * 0.5f)` == `cast<int>(9.5f)` == `9`.
    Expr rad = cast<int>(max(slices - focus_depth, focus_depth) * blur_radius_scale);

    Func clamped_in = BoundaryConditions::repeat_edge(im);

    Func pyr("lb_pyr");
    pyr(x, y) = 0.25f * (clamped_in(2 * x, 2 * y) + clamped_in(2 * x + 1, 2 * y) +
                         clamped_in(2 * x, 2 * y + 1) + clamped_in(2 * x + 1, 2 * y + 1));
    Func pyr_clamped =
        BoundaryConditions::repeat_edge(pyr, {{0, im.dim(0).extent() / 2}, {0, im.dim(1).extent() / 2}});

    RDom r(-rad, 2 * rad + 1, -rad, 2 * rad + 1, "lb_r");
    Func bokeh_max("lb_bokeh_max");
    bokeh_max(x, y) = 0.0f;
    bokeh_max(x, y) = max(bokeh_max(x, y), clamped_in(x + r.x, y + r.y));

    Func clamped_gather("lb_clamped_gather");
    clamped_gather(x, y) = select(enable_blur, bokeh_max(x, y), clamped_in(x, y));

    Func sample_loc("lb_sample_loc");
    sample_loc(x, y) = clamp(idx(x, y), -rad, rad);

    Func direct_gather_cons("lb_direct_gather_cons");
    direct_gather_cons(x, y) = clamped_gather(x + clamp(idx(x, y), -rad, rad), y);

    Func indirect_gather_cons("lb_indirect_gather_cons");
    indirect_gather_cons(x, y) = clamped_gather(x + sample_loc(x, y), y);

    Func decimated_gather_cons("lb_decimated_gather_cons");
    decimated_gather_cons(x, y) = pyr_clamped(idx(x, y), idx(y, x));

    Func upsample_cons("lb_upsample_cons");
    upsample_cons(x, y) = pyr_clamped(x / 2, y / 2);

    Func out("lb_out");
    out(x, y) = direct_gather_cons(x, y) + indirect_gather_cons(x, y) +
                decimated_gather_cons(x, y) + upsample_cons(x, y);
    out.set_estimates({{0, w}, {0, h}});

    Pipeline p(out);
    FuncGraphInfo dag = analyze_func_graph(p, fixed_cpu_target(), fixed_cpu_hw());

    // 1. Estimate-substitution map & integer scalar bound table.
    PGAS_CHECK(dag.estimate_substitutions.count("lb_slices") == 1);
    PGAS_CHECK(dag.estimate_substitutions.count("lb_focus_depth") == 1);
    PGAS_CHECK(dag.estimate_substitutions.count("lb_blur_radius_scale") == 1);
    PGAS_CHECK(dag.estimate_substitutions.count("lb_enable_blur") == 1);
    PGAS_CHECK(dag.estimate_substitutions.count("lb_im.extent.0") == 1);
    PGAS_CHECK(dag.estimate_substitutions.count("lb_im.extent.1") == 1);
    PGAS_CHECK(dag.estimated_int_scalar_bounds.count("lb_slices") == 1 &&
               dag.estimated_int_scalar_bounds.at("lb_slices") == 32);
    PGAS_CHECK(dag.estimated_int_scalar_bounds.count("lb_focus_depth") == 1 &&
               dag.estimated_int_scalar_bounds.at("lb_focus_depth") == 13);
    PGAS_CHECK(dag.estimated_int_scalar_bounds.count("lb_blur_radius_scale") == 0);
    PGAS_CHECK(dag.structural_scalar_params.count("lb_slices") == 1 &&
               dag.structural_scalar_params.count("lb_focus_depth") == 1);

    // 2. RDom `r(-rad, 2 * rad + 1)` gets `min_est == -9`, `extent_est == 19`, `is_constant == false`.
    const FuncNode *bokeh_n = dag.find_node(bokeh_max.name());
    PGAS_CHECK(bokeh_n != nullptr && bokeh_n->stages.size() == 2);
    PGAS_CHECK(bokeh_n->stages[1].rvars.size() == 2);
    for (const DimBound &rv : bokeh_n->stages[1].rvars) {
        PGAS_CHECK(rv.is_rvar && !rv.is_constant);
        PGAS_CHECK(rv.min_est == -9 && rv.extent_est == 19);
    }

    // 3. `BoundedGather` AccessRelation & exact `16 + 18 == 34` tile footprint (not full image `w == 192`).
    const FuncNode *cg_n = dag.find_node(clamped_gather.name());
    const FuncNode *dgc_n = dag.find_node(direct_gather_cons.name());
    const FuncNode *igc_n = dag.find_node(indirect_gather_cons.name());
    PGAS_CHECK(cg_n != nullptr && dgc_n != nullptr && igc_n != nullptr);
    for (const FuncNode *cons_n : {dgc_n, igc_n}) {
        bool found_edge = false;
        for (const EdgeFootprint &ef : cons_n->incoming_edges) {
            if (ef.producer_name == clamped_gather.name()) {
                found_edge = true;
                PGAS_CHECK(ef.relation.dims.size() == 2);
                PGAS_CHECK(ef.relation.dims[0].kind == CoordKind::BoundedGather);
                PGAS_CHECK(ef.relation.dims[0].min_offset == -9 && ef.relation.dims[0].max_offset == 9);
                PGAS_CHECK(ef.relation.dims[0].stencil_span() == 19);
            }
        }
        PGAS_CHECK(found_edge);
        const std::vector<int64_t> g_box =
            compute_exact_producer_box_extents(dag, *cg_n, *cons_n, {16, 16});
        PGAS_CHECK(g_box.size() == 2 && g_box[0] == 34 && g_box[1] == 16);
    }

    // 4. Decimated `repeat_edge(pyr, {{0, w/2}, {0, h/2}})` root_bounds, octave, and exact boxes.
    const FuncNode *pyr_n = dag.find_node(pyr.name());
    const FuncNode *pyr_rep_n = dag.find_node(pyr_clamped.name());
    const FuncNode *dec_g_n = dag.find_node(decimated_gather_cons.name());
    const FuncNode *up_n = dag.find_node(upsample_cons.name());
    PGAS_CHECK(pyr_n != nullptr && pyr_rep_n != nullptr && dec_g_n != nullptr && up_n != nullptr);
    PGAS_CHECK(pyr_n->root_bounds.size() == 2);
    PGAS_CHECK(pyr_n->root_bounds[0].extent_est == w / 2 && !pyr_n->root_bounds[0].is_constant);
    PGAS_CHECK(pyr_n->root_bounds[1].extent_est == h / 2 && !pyr_n->root_bounds[1].is_constant);
    PGAS_CHECK(pyr_n->pyramid_octave >= 1 && pyr_rep_n->pyramid_octave >= 1);

    const std::vector<int64_t> dec_gather_box =
        compute_exact_producer_box_extents(dag, *pyr_n, *dec_g_n, {16, 16});
    PGAS_CHECK(dec_gather_box.size() == 2 && dec_gather_box[0] == w / 2 && dec_gather_box[1] == h / 2);

    const std::vector<int64_t> up_tile_box =
        compute_exact_producer_box_extents(dag, *pyr_n, *up_n, {16, 16});
    PGAS_CHECK(up_tile_box.size() == 2 && up_tile_box[0] == 8 && up_tile_box[1] == 8);

    const std::vector<int64_t> up_full_box =
        compute_exact_producer_box_extents(dag, *pyr_n, *up_n, {w, h});
    PGAS_CHECK(up_full_box.size() == 2 && up_full_box[0] == w / 2 && up_full_box[1] == h / 2);

    // 5. Deserialized-style reused `Let` variable names (`t1` float32 + `t1` uint8) mixed with
    //    scalar/buffer `ArgumentEstimates` must never trigger `Simplify_Exprs` type assertions.
    {
        Param<int> k_rad("lb_let_rad");
        k_rad.set_estimate(4);
        ImageParam src(UInt(8), 2, "lb_let_src");
        src.set_estimates({{0, 64}, {0, 64}});
        Func f_src("lb_let_prod"), f_out("lb_let_out");
        f_src(x, y) = src(clamp(x, 0, 63), clamp(y, 0, 63));
        Expr inner_u8 = Internal::Let::make(
            "t1", f_src(clamp(x + k_rad, 0, 63), y),
            Internal::Variable::make(UInt(8), "t1"));
        Expr outer_mix = Internal::Let::make(
            "t1", cast<float>(x) * 0.5f,
            cast<uint8_t>(Internal::Variable::make(Float(32), "t1")) + inner_u8);
        f_out(x, y) = outer_mix;
        f_out.set_estimates({{0, 64}, {0, 64}});

        FuncGraphInfo let_dag = analyze_func_graph(Pipeline(f_out), fixed_cpu_target(), fixed_cpu_hw());
        const FuncNode *prod_ln = let_dag.find_node(f_src.name());
        const FuncNode *out_ln = let_dag.find_node(f_out.name());
        PGAS_CHECK(prod_ln != nullptr && out_ln != nullptr);
        const std::vector<int64_t> lbox =
            compute_exact_producer_box_extents(let_dag, *prod_ln, *out_ln, {16, 16});
        PGAS_CHECK(lbox.size() == 2 && lbox[0] == 16 && lbox[1] == 16);
    }

    // 6. `unfold_small_lets` must erase shadowed bindings when an inner non-unfolded `Let` reuses
    //    the same variable name with a different type (avoiding `Simplify_Exprs` type assertions).
    {
        Expr big_f32 = cast<float>(x) + 1.0f;
        for (int k = 0; k < 20; ++k) {
            big_f32 = big_f32 * 1.01f + cast<float>(y + k);
        }
        Expr inner_f32 = Internal::Let::make(
            "t6", big_f32, Internal::Variable::make(Float(32), "t6") * 2.0f);
        Expr outer_i32 = Internal::Let::make(
            "t6", x + 1, cast<float>(Internal::Variable::make(Int(32), "t6")) + inner_f32);
        Expr unfolded = unfold_small_lets(outer_i32, /*max_let_nodes=*/8);
        Expr simp = simplify(unfolded);
        PGAS_CHECK(simp.defined() && simp.type() == Float(32));
    }
    return true;
}

}  // namespace
