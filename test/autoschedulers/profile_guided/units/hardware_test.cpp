// Unit tests for HardwareProfile, HardwareModel capabilities, and host calibration.

#include "pgas_test_util.h"

#include "analysis/Algebra.h"
#include "hardware/Calibration.h"
#include "hardware/Model.h"
#include "schedule/Emitter.h"

namespace {

PGAS_TEST(hardware_profile_json_parse_roundtrip_and_probe) {
    const std::string spec_json = arm64_spec_profile_json();

    HardwareProfile hp = HardwareProfile::parse_json(spec_json);
    PGAS_CHECK(hp.arch_family == "arm64");
    PGAS_CHECK(hp.core_topology.performance_cores == 8);
    PGAS_CHECK(hp.core_topology.effective_threads() == 8);
    PGAS_CHECK(hp.simd.natural_lanes(Float(32)) == 4);
    PGAS_CHECK(hp.simd.natural_lanes(UInt(8)) == 16);
    PGAS_CHECK(std::abs(hp.memory_system.ridge_point_flops_per_byte - 16.0) < 1e-6);

    HardwareProfile roundtrip = HardwareProfile::parse_json(hp.to_json());
    PGAS_CHECK(roundtrip.arch_family == hp.arch_family);
    PGAS_CHECK(roundtrip.cache_hierarchy.l1d_bytes_per_core == 131072);
    PGAS_CHECK(roundtrip.gpu.present && roundtrip.gpu.compute_units == 16);

    HardwareProfile host_hp = HardwareProfile::probe_for_target(get_jit_target_from_environment());
    PGAS_CHECK(host_hp.core_topology.performance_cores >= 1);
    PGAS_CHECK(host_hp.simd.vector_bits >= 64);
    PGAS_CHECK(host_hp.cache_hierarchy.l1d_bytes_per_core >= 8192);

    HardwareProfile cuda_hp = HardwareProfile::probe_for_target(
        Target("x86-64-linux-avx2-cuda-cuda_capability_80"));
    PGAS_CHECK(cuda_hp.gpu.present);
    PGAS_CHECK(cuda_hp.gpu.warp_or_simdgroup_width == 32);
    return true;
}

PGAS_TEST(hardware_profile_gpu_fields_roundtrip) {
    HardwareProfile hp;
    hp.arch_family = "arm64";
    hp.core_topology.performance_cores = 18;
    hp.core_topology.heterogeneous_perf_cores = true;
    hp.memory_system.sustained_dram_bw_gbps = 440.0;
    hp.memory_system.peak_fp32_gflops = 13824.0;
    hp.memory_system.gpu_launch_ns = 12000.0;
    hp.gpu.present = true;
    hp.gpu.compute_units = 40;
    hp.gpu.threadgroup_memory_bytes = 32768;
    hp.gpu.max_registers_per_thread = 128;
    hp.gpu.unified_memory = true;
    hp.gpu.dynamic_caching = true;

    const HardwareProfile rt = HardwareProfile::parse_json(hp.to_json());
    PGAS_CHECK(rt.core_topology.heterogeneous_perf_cores);
    PGAS_CHECK(std::abs(rt.memory_system.gpu_launch_ns - 12000.0) < 1e-6);
    PGAS_CHECK(rt.gpu.unified_memory);
    PGAS_CHECK(rt.gpu.dynamic_caching);
    return true;
}

PGAS_TEST(metal_hardware_profile_probe) {
    const HardwareProfile metal_cross =
        HardwareProfile::probe_for_target(Target("arm-64-macos-metal"), /*allow_host_probe=*/false);
    PGAS_CHECK(metal_cross.gpu.present);
    PGAS_CHECK(metal_cross.gpu.unified_memory);
    PGAS_CHECK(metal_cross.gpu.threadgroup_memory_bytes == 32768);
#ifdef __APPLE__
    const Target host_metal = get_host_target().with_feature(Target::Metal);
    if (host_metal.arch == Target::ARM) {
        const HardwareProfile host_mtl_hp = HardwareProfile::probe_for_target(host_metal);
        PGAS_CHECK(host_mtl_hp.gpu.present);
        PGAS_CHECK(host_mtl_hp.gpu.unified_memory);
        PGAS_CHECK(host_mtl_hp.gpu.threadgroup_memory_bytes >= 32768);
        PGAS_CHECK(host_mtl_hp.cache_hierarchy.slc_or_l3_bytes >= 16777216ULL);
    }
#endif
    return true;
}

// CUDA sm_80 exposes WMMA MatrixTile units, cp.async DMA, GPULane, and fp32/i32 atomics.
PGAS_TEST(cuda_sm80_capabilities) {
    Var x("x"), y("y");
    RDom r(0, 16, "r");

    const Target cuda_sm80("x86-64-linux-cuda-cuda_capability_80");
    const HardwareProfile hw = HardwareProfile::probe_for_target(cuda_sm80, false);
    const HardwareModel hm = HardwareModel::from_profile(cuda_sm80, hw);
    PGAS_CHECK(hm.caps.is_gpu && hm.caps.supports_gpu_lanes);
    PGAS_CHECK(hm.caps.supports_atomic(Float(32)) && hm.caps.supports_atomic(Int(32)));
    PGAS_CHECK(!hm.caps.async_copy_units.empty());
    PGAS_CHECK(hm.caps.find_unit("cuda_wmma_16x16x16") != nullptr);
    PGAS_CHECK(hm.memory.find_tier(MemoryTierId::TileRegister) != nullptr);
    PGAS_CHECK(hm.memory.find_tier(MemoryTierId::GPUSharedAsync) != nullptr);

    // Bilinear fp16 -> fp32 contraction matches WMMA units; narrow Max filter does NOT!
    ImageParam af16(Float(16), 2, "hm_af16"), bf16(Float(16), 2, "hm_bf16");
    StageAlgebra mma_alg = analyze_reduction_expr(
        {x, y}, cast<float>(af16(r, y)) * cast<float>(bf16(x, r)), AssocOpKind::Sum);
    auto mma_units = hm.caps.matching_units_for_stage(mma_alg, Float(32));
    bool found_wmma = false;
    for (const ComputeUnitSpec *u : mma_units) {
        if (u->kind == ComputeUnitKind::MatrixTile) {
            found_wmma = true;
        }
    }
    PGAS_CHECK(found_wmma);

    StageAlgebra max_alg = analyze_reduction_expr({x, y}, af16(x + r, y), AssocOpKind::Max);
    auto max_units = hm.caps.matching_units_for_stage(max_alg, Float(16));
    for (const ComputeUnitSpec *u : max_units) {
        PGAS_CHECK(u->kind != ComputeUnitKind::MatrixTile);
    }
    return true;
}

// Metal on Apple Silicon supports 32-bit atomics, GPULane, and `MemoryType::Tile`
// `simdgroup_matrix` (`8x8x8` `metal_simdgroup_8x8`).
PGAS_TEST(metal_apple_silicon_capabilities) {
    const Target metal_m5("arm-64-macos-metal");
    const HardwareProfile hw = HardwareProfile::probe_for_target(metal_m5, false);
    const HardwareModel hm = HardwareModel::from_profile(metal_m5, hw);
    PGAS_CHECK(hm.caps.supports_atomic(Int(32)) && hm.caps.supports_atomic(Float(32)) &&
               !hm.caps.supports_atomic(Int(64)));
    PGAS_CHECK(hm.caps.supports_gpu_lanes);
    const ComputeUnitSpec *mtl_mma = hm.caps.find_unit("metal_simdgroup_8x8");
    PGAS_CHECK(mtl_mma != nullptr && mtl_mma->enabled_in_halide_codegen);
    return true;
}

// ARM64 SME2 + DotProd + X86 SapphireRapids AMX capabilities & TargetDirective round-trip.
PGAS_TEST(sme2_amx_capabilities_and_target_directive_roundtrip) {
    Var x("x"), y("y");

    const Target sme_t("arm-64-macos-arm_dot_prod-sme2-sme_svl512");
    const HardwareProfile hw = HardwareProfile::probe_for_target(sme_t, false);
    const HardwareModel hm = HardwareModel::from_profile(sme_t, hw);
    PGAS_CHECK(hm.caps.find_unit("arm_dotprod_i8") != nullptr);
    const ComputeUnitSpec *sme_u = hm.caps.find_unit("arm_sme2_streaming");
    PGAS_CHECK(sme_u != nullptr && !sme_u->compatible_with_profiler && sme_u->vector_bits == 512);

    const Target spr_t("x86-64-linux-avx512_sapphirerapids");
    const HardwareModel spr_hm =
        HardwareModel::from_profile(spr_t, HardwareProfile::probe_for_target(spr_t, false));
    PGAS_CHECK(spr_hm.caps.find_unit("x86_amx_tile") != nullptr);
    PGAS_CHECK(spr_hm.caps.find_unit("x86_vnni_i8") != nullptr);

    // Verify TargetDirective JSON round-trip, C++ emission, and profiler-incompatibility query.
    Func prod("td_prod"), out("td_out");
    prod(x, y) = cast<float>(x + y);
    out(x, y) = prod(x, y) * 2.0f;
    out.set_estimates({{0, 64}, {0, 64}});
    Pipeline p(out);
    FuncGraphInfo dag = analyze_func_graph(p, sme_t, hw);

    ScheduleTree tree;
    for (const FuncNode &n : dag.nodes) {
        FuncScheduleSpec fs;
        fs.func_index = n.topo_index;
        fs.func_name = n.name;
        if (n.name == prod.name()) {
            fs.target_directives.push_back(TargetDirective{TargetDirectiveKind::StoreInTile, "", 0});
            fs.target_directives.push_back(TargetDirective{TargetDirectiveKind::CUDAMaxRegisters, "", 64});
        } else if (n.name == out.name()) {
            StageScheduleSpec st;
            st.splits.push_back({"x", "xo", "xi", 16, TailStrategy::GuardWithIf, false});
            st.reorder_vars = {"xi", "xo", "y"};
            st.bindings = {{"xi", LoopAnnotation::Vectorize, false},
                           {"y", LoopAnnotation::Parallel, false}};
            st.target_directives.push_back(
                TargetDirective{TargetDirectiveKind::SMEStreaming, "xo", 512});
            fs.stages.push_back(std::move(st));
        }
        tree.funcs.push_back(std::move(fs));
    }

    PGAS_CHECK(schedule_uses_profiler_incompatible_feature(tree, hm.caps));
    const ScheduleTree rt = ScheduleTree::parse_json(tree.to_json());
    PGAS_CHECK(rt.structural_hash() == tree.structural_hash());
    const std::string cpp_sme = emit_schedule_source(rt, dag, sme_t);
    PGAS_CHECK(contains(cpp_sme, ".sme_streaming("));
    PGAS_CHECK(contains(cpp_sme, ".store_in(MemoryType::Tile)"));
    const Target cuda_t("x86-64-linux-cuda-cuda_capability_80");
    const std::string cpp_cuda = emit_schedule_source(rt, dag, cuda_t);
    PGAS_CHECK(contains(cpp_cuda, ".gpu_max_registers(::Halide::DeviceAPI::CUDA, 64)"));
    return true;
}

// Measured DRAM bandwidth round-trips through HardwareProfile JSON and overrides the sustained
// figure in the cost model.
PGAS_TEST(hardware_profile_dram_fields_drive_cost_model) {
    const Target host_t = get_host_target();
    const HardwareProfile hw = HardwareProfile::probe_for_target(host_t);

    HardwareProfile hw_with_dram = hw;
    hw_with_dram.memory_system.sustained_dram_bw_gbps = 128.0;
    hw_with_dram.memory_system.measured_dram_bw_gbps = 340.0;
    const HardwareProfile parsed_hw = HardwareProfile::parse_json(hw_with_dram.to_json());
    PGAS_CHECK(std::abs(parsed_hw.memory_system.measured_dram_bw_gbps - 340.0) < 1e-3);
    PGAS_CHECK(std::abs(parsed_hw.memory_system.sustained_dram_bw_gbps - 128.0) < 1e-3);
    const HardwareModel hm_dram = HardwareModel::from_profile(host_t, parsed_hw);
    PGAS_CHECK(std::abs(hm_dram.costs.dram_bw_bytes_per_ns - 340.0) < 1e-3);
    return true;
}

PGAS_TEST(checked_in_target_profiles_and_narrow_simd_reg_budget) {
    const std::string tdir = std::string(PGAS_SOURCE_DIR) + "/targets/";
    const HardwareProfile ryzen = HardwareProfile::load_from_json_file(tdir + "amd_ryzen9_5950x.json");
    const HardwareProfile rtx = HardwareProfile::load_from_json_file(tdir + "nvidia_rtx3070ti_cuda.json");
    PGAS_CHECK(ryzen.arch_family == "x86_64" && ryzen.core_topology.effective_threads() == 32);
    PGAS_CHECK(ryzen.simd.vector_bits == 256 && ryzen.simd.num_vector_registers == 16);
    PGAS_CHECK(rtx.gpu.present && rtx.gpu.compute_units == 48 && rtx.gpu.max_threadgroup_dim_z == 64);

    // Custom `max_threadgroup_dim_z` round-trips through JSON.
    HardwareProfile rtx_custom = rtx;
    rtx_custom.gpu.max_threadgroup_dim_z = 32;
    PGAS_CHECK(HardwareProfile::parse_json(rtx_custom.to_json()).gpu.max_threadgroup_dim_z == 32);

    // Physical register-budget narrow-SIMD widening: 32-reg NEON widens uint16 mux-RVar
    // reductions 2x (`max_acc_regs = 24`), whereas 16-reg AVX2 stays 1x (`max_acc_regs = 12`).
    // Non-unrolled narrow contractions still widen on 16-reg AVX2.
    FuncNode fn;
    fn.output_types = {UInt(16)};
    fn.min_ast_elem_bytes = 1;
    fn.num_tuple_elements = 1;
    StageAnalysis mux_sa;
    mux_sa.has_pure_invariant_rvar_control = true;
    mux_sa.rvar_mux_branch_factor = 4;
    StageAnalysis plain_sa;
    const GrammarConfig gtune;
    PGAS_CHECK(compute_cpu_narrow_simd_mult(fn, &mux_sa, /*max_acc_regs=*/24, gtune) == 2);
    PGAS_CHECK(compute_cpu_narrow_simd_mult(fn, &mux_sa, /*max_acc_regs=*/12, gtune) == 1);
    PGAS_CHECK(compute_cpu_narrow_simd_mult(fn, &plain_sa, /*max_acc_regs=*/12, gtune) == 2);
    return true;
}

// Measures the host, so it runs separately from the other tests (see main.cpp).
PGAS_HOST_PERF_TEST(host_dram_bandwidth_probe) {
    const Target host_t = get_host_target();

    const double measured_dram = sustained_dram_bandwidth_gbps(host_t, 8ULL << 20);
    PGAS_CHECK(measured_dram > 5.0 && std::isfinite(measured_dram));
    return true;
}

}  // namespace
