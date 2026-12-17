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

PGAS_TEST(execution_hierarchy_and_unit_residency_traits) {
    const std::string tdir = std::string(PGAS_SOURCE_DIR) + "/targets/";

    // 1. ARM64 macOS + SME2 (heterogeneous performance cores, 128-bit base NEON + 512-bit SME2).
    const Target arm_sme("arm-64-macos-arm_dot_prod-arm_fp16-sme2-sme_svl512");
    const HardwareProfile m5_cpu = HardwareProfile::load_from_json_file(tdir + "apple_m5_max.json");
    const HardwareModel hm_sme = HardwareModel::from_profile(arm_sme, m5_cpu);
    PGAS_CHECK(hm_sme.hierarchy.grid_annotation == LoopAnnotation::Parallel);
    PGAS_CHECK(hm_sme.hierarchy.subgroup_annotation == LoopAnnotation::Vectorize);
    PGAS_CHECK(hm_sme.hierarchy.lane_annotation == LoopAnnotation::Vectorize);
    PGAS_CHECK(hm_sme.hierarchy.fast_tile_tier == MemoryTierId::CPUStack);
    PGAS_CHECK(hm_sme.hierarchy.shared_tile_tier == MemoryTierId::L2);
    PGAS_CHECK(hm_sme.hierarchy.outer_cache_tier == MemoryTierId::SLCOrLLC);
    PGAS_CHECK(hm_sme.hierarchy.parallel_units == 18);
    PGAS_CHECK(hm_sme.hierarchy.subgroup_width == 4);
    PGAS_CHECK(hm_sme.hierarchy.max_grid_dims == 8);
    PGAS_CHECK(hm_sme.hierarchy.max_workgroup_threads == 1);
    PGAS_CHECK(hm_sme.hierarchy.max_workgroup_dim_z == 65536);
    PGAS_CHECK(hm_sme.hierarchy.registers_per_lane == 32);
    PGAS_CHECK(hm_sme.hierarchy.registers_per_unit == 0);
    PGAS_CHECK(hm_sme.hierarchy.max_workgroups_per_unit == 1);
    PGAS_CHECK(hm_sme.hierarchy.max_lanes_per_unit == 1);
    PGAS_CHECK(hm_sme.hierarchy.max_coalesced_load_bytes == 16);
    PGAS_CHECK(hm_sme.hierarchy.supports_sliding_ring_folding);
    PGAS_CHECK(hm_sme.hierarchy.supports_hoist_storage_across_grid);
    PGAS_CHECK(!hm_sme.hierarchy.requires_workgroup_barrier);
    PGAS_CHECK(hm_sme.hierarchy.heterogeneous_grid_units);
    PGAS_CHECK(hm_sme.hierarchy.natural_lanes_for_bytes(4) == 4);
    PGAS_CHECK(hm_sme.hierarchy.natural_lanes_for_bytes(1) == 16);

    const ComputeUnitSpec *scalar_u = hm_sme.caps.find_unit("scalar");
    const ComputeUnitSpec *neon_u = hm_sme.caps.find_unit("neon_128");
    const ComputeUnitSpec *dp_u = hm_sme.caps.find_unit("arm_dotprod_i8");
    const ComputeUnitSpec *sme_u = hm_sme.caps.find_unit("arm_sme2_streaming");
    PGAS_CHECK(scalar_u != nullptr && scalar_u->accumulator_tier == MemoryTierId::Register &&
               scalar_u->preferred_staging_tier == MemoryTierId::L1D &&
               !scalar_u->supports_nd_spatial_contraction &&
               scalar_u->transition_overhead_ns == 0.0);
    PGAS_CHECK(neon_u != nullptr && neon_u->accumulator_tier == MemoryTierId::Register &&
               neon_u->preferred_staging_tier == MemoryTierId::L1D &&
               neon_u->supports_nd_spatial_contraction &&
               neon_u->transition_overhead_ns == 0.0);
    PGAS_CHECK(dp_u != nullptr && dp_u->accumulator_tier == MemoryTierId::Register &&
               dp_u->preferred_staging_tier == MemoryTierId::L1D &&
               dp_u->supports_nd_spatial_contraction);
    PGAS_CHECK(sme_u != nullptr && sme_u->accumulator_tier == MemoryTierId::Register &&
               sme_u->preferred_staging_tier == MemoryTierId::L1D &&
               sme_u->supports_nd_spatial_contraction &&
               sme_u->transition_overhead_ns >= 500.0);
    PGAS_CHECK(hm_sme.caps.async_copy_units.empty());
    PGAS_CHECK(hm_sme.caps.find_transfer_engine(
                   MemoryTierId::DRAM, MemoryTierId::L1D, TransferKind::CooperativeVector) != nullptr);
    PGAS_CHECK(hm_sme.caps.find_transfer_engine(
                   MemoryTierId::DRAM, MemoryTierId::CPUStack, TransferKind::CooperativeVector) != nullptr);

    // 2. x86-64 AVX2 and SapphireRapids AMX.
    const Target avx2_t("x86-64-linux-avx2");
    const HardwareProfile avx2_hw = HardwareProfile::probe_for_target(avx2_t, false);
    const HardwareModel hm_avx2 = HardwareModel::from_profile(avx2_t, avx2_hw);
    PGAS_CHECK(hm_avx2.hierarchy.grid_annotation == LoopAnnotation::Parallel);
    PGAS_CHECK(hm_avx2.hierarchy.subgroup_width == 8);
    PGAS_CHECK(hm_avx2.hierarchy.registers_per_lane == 16);
    PGAS_CHECK(hm_avx2.hierarchy.max_lanes_per_unit == 2);
    PGAS_CHECK(hm_avx2.hierarchy.max_coalesced_load_bytes == 32);
    PGAS_CHECK(!hm_avx2.hierarchy.heterogeneous_grid_units);
    PGAS_CHECK(hm_avx2.hierarchy.natural_lanes_for_bytes(4) == 8);
    PGAS_CHECK(hm_avx2.hierarchy.natural_lanes_for_bytes(2) == 16);

    const Target spr_t("x86-64-linux-avx512_sapphirerapids");
    const HardwareModel hm_spr =
        HardwareModel::from_profile(spr_t, HardwareProfile::probe_for_target(spr_t, false));
    const ComputeUnitSpec *amx_u = hm_spr.caps.find_unit("x86_amx_tile");
    PGAS_CHECK(amx_u != nullptr && amx_u->accumulator_tier == MemoryTierId::TileRegister &&
               amx_u->preferred_staging_tier == MemoryTierId::L1D &&
               amx_u->supports_nd_spatial_contraction);

    // 3. Apple Silicon Metal GPU and CUDA sm_80 GPU.
    const Target metal_t("arm-64-macos-metal");
    const HardwareProfile m5_mtl = HardwareProfile::load_from_json_file(tdir + "apple_m5_max_metal.json");
    const HardwareModel hm_mtl = HardwareModel::from_profile(metal_t, m5_mtl);
    PGAS_CHECK(hm_mtl.hierarchy.grid_annotation == LoopAnnotation::GPUBlock);
    PGAS_CHECK(hm_mtl.hierarchy.subgroup_annotation == LoopAnnotation::GPULane);
    PGAS_CHECK(hm_mtl.hierarchy.lane_annotation == LoopAnnotation::GPUThread);
    PGAS_CHECK(hm_mtl.hierarchy.fast_tile_tier == MemoryTierId::GPUShared);
    PGAS_CHECK(hm_mtl.hierarchy.shared_tile_tier == MemoryTierId::GPUShared);
    PGAS_CHECK(hm_mtl.hierarchy.outer_cache_tier == MemoryTierId::SLCOrLLC);
    PGAS_CHECK(hm_mtl.hierarchy.parallel_units == 40);
    PGAS_CHECK(hm_mtl.hierarchy.subgroup_width == 32);
    PGAS_CHECK(hm_mtl.hierarchy.max_grid_dims == 3);
    PGAS_CHECK(hm_mtl.hierarchy.max_workgroup_threads == 1024);
    PGAS_CHECK(hm_mtl.hierarchy.max_workgroup_dim_z == 64);
    PGAS_CHECK(hm_mtl.hierarchy.registers_per_lane == 128);
    PGAS_CHECK(hm_mtl.hierarchy.registers_per_unit == 65536);
    PGAS_CHECK(hm_mtl.hierarchy.max_workgroups_per_unit == 32);
    PGAS_CHECK(hm_mtl.hierarchy.max_lanes_per_unit == 1024);
    PGAS_CHECK(hm_mtl.hierarchy.max_coalesced_load_bytes == 16);
    PGAS_CHECK(!hm_mtl.hierarchy.supports_sliding_ring_folding);
    PGAS_CHECK(!hm_mtl.hierarchy.supports_hoist_storage_across_grid);
    PGAS_CHECK(hm_mtl.hierarchy.requires_workgroup_barrier);
    PGAS_CHECK(!hm_mtl.hierarchy.heterogeneous_grid_units);
    const ComputeUnitSpec *mtl_mma = hm_mtl.caps.find_unit("metal_simdgroup_8x8");
    PGAS_CHECK(mtl_mma != nullptr && mtl_mma->accumulator_tier == MemoryTierId::TileRegister &&
               mtl_mma->preferred_staging_tier == MemoryTierId::GPUShared &&
               mtl_mma->supports_nd_spatial_contraction);
    PGAS_CHECK(hm_mtl.caps.async_copy_units.empty());
    PGAS_CHECK(hm_mtl.caps.find_transfer_engine(
                   MemoryTierId::DRAM, MemoryTierId::GPUShared, TransferKind::CooperativeVector) != nullptr);

    const Target cuda_t("x86-64-linux-cuda-cuda_capability_80");
    const HardwareProfile rtx_hw = HardwareProfile::load_from_json_file(tdir + "nvidia_rtx3070ti_cuda.json");
    const HardwareModel hm_cuda = HardwareModel::from_profile(cuda_t, rtx_hw);
    PGAS_CHECK(hm_cuda.hierarchy.grid_annotation == LoopAnnotation::GPUBlock);
    PGAS_CHECK(hm_cuda.hierarchy.subgroup_annotation == LoopAnnotation::GPULane);
    PGAS_CHECK(hm_cuda.hierarchy.lane_annotation == LoopAnnotation::GPUThread);
    PGAS_CHECK(hm_cuda.hierarchy.parallel_units == 48);
    PGAS_CHECK(hm_cuda.hierarchy.subgroup_width == 32);
    PGAS_CHECK(hm_cuda.hierarchy.max_workgroups_per_unit == 16);
    PGAS_CHECK(hm_cuda.hierarchy.max_lanes_per_unit == 1536);
    PGAS_CHECK(hm_cuda.hierarchy.registers_per_unit == 65536);
    const ComputeUnitSpec *wmma_u = hm_cuda.caps.find_unit("cuda_wmma_16x16x16");
    PGAS_CHECK(wmma_u != nullptr && wmma_u->accumulator_tier == MemoryTierId::TileRegister &&
               wmma_u->preferred_staging_tier == MemoryTierId::GPUShared &&
               wmma_u->supports_nd_spatial_contraction);
    PGAS_CHECK(hm_cuda.caps.async_copy_units.size() == 1);
    PGAS_CHECK(hm_cuda.caps.async_copy_units[0].kind == TransferKind::AsyncGlobalToShared);
    PGAS_CHECK(hm_cuda.caps.find_transfer_engine(
                   MemoryTierId::DRAM, MemoryTierId::GPUSharedAsync, TransferKind::AsyncGlobalToShared) != nullptr);
    PGAS_CHECK(hm_cuda.caps.find_transfer_engine(
                   MemoryTierId::DRAM, MemoryTierId::GPUShared, TransferKind::CooperativeVector) != nullptr);

    // Shader backends without `GPULane` map `subgroup_annotation` to `GPUThread`.
    const Target vk_t("x86-64-linux-vulkan");
    const HardwareModel hm_vk =
        HardwareModel::from_profile(vk_t, HardwareProfile::probe_for_target(vk_t, false));
    PGAS_CHECK(!hm_vk.caps.supports_gpu_lanes);
    PGAS_CHECK(hm_vk.hierarchy.subgroup_annotation == LoopAnnotation::GPUThread);
    return true;
}

PGAS_TEST(occupancy_clamping_and_cost_model_structural_rates) {
    const std::string tdir = std::string(PGAS_SOURCE_DIR) + "/targets/";

    // CPU always returns 1 active workgroup per unit.
    const Target avx2_t("x86-64-linux-avx2");
    const HardwareModel hm_cpu =
        HardwareModel::from_profile(avx2_t, HardwareProfile::probe_for_target(avx2_t, false));
    PGAS_CHECK(hm_cpu.hierarchy.estimate_active_workgroups_per_unit(256, 16384, 64, 49152) == 1);

    // CUDA RTX 3070 Ti (`max_workgroups_per_unit=16`, `max_lanes_per_unit=1536`,
    // `registers_per_unit=65536`, `smem=49152`).
    const Target cuda_t("x86-64-linux-cuda-cuda_capability_80");
    const HardwareProfile rtx_hw = HardwareProfile::load_from_json_file(tdir + "nvidia_rtx3070ti_cuda.json");
    const HardwareModel hm_cuda = HardwareModel::from_profile(cuda_t, rtx_hw);
    const uint64_t smem_cap = 49152;
    // Clamp by max_workgroups_per_unit (64 threads * 32 regs = 2048 -> 1536/64 = 24 -> capped at 16).
    PGAS_CHECK(hm_cuda.hierarchy.estimate_active_workgroups_per_unit(64, 0, 16, smem_cap) == 16);
    // Clamp by thread capacity: 1536 / 512 = 3.
    PGAS_CHECK(hm_cuda.hierarchy.estimate_active_workgroups_per_unit(512, 4096, 32, smem_cap) == 3);
    // Clamp by shared memory: 49152 / 24576 = 2 (threads allow 1536/128 = 12, regs allow 65536/4096 = 16).
    PGAS_CHECK(hm_cuda.hierarchy.estimate_active_workgroups_per_unit(128, 24576, 32, smem_cap) == 2);
    // Clamp by registers: 65536 / (256 * 128) = 2 (threads allow 1536/256 = 6, smem allows 49152/4096 = 12).
    PGAS_CHECK(hm_cuda.hierarchy.estimate_active_workgroups_per_unit(256, 4096, 128, smem_cap) == 2);

    // Structural DRAM bandwidth and ridge point stay decoupled from startup-calibrated `measured_dram_bw_gbps`.
    HardwareProfile cal_hw = HardwareProfile::probe_for_target(avx2_t, false);
    cal_hw.memory_system.sustained_dram_bw_gbps = 100.0;
    cal_hw.memory_system.measured_dram_bw_gbps = 250.0;
    cal_hw.memory_system.peak_fp32_gflops = 1000.0;
    cal_hw.memory_system.ridge_point_flops_per_byte = 0.0;
    const HardwareModel hm_cal = HardwareModel::from_profile(avx2_t, cal_hw);
    PGAS_CHECK(std::abs(hm_cal.costs.dram_bw_bytes_per_ns - 250.0) < 1e-6);
    PGAS_CHECK(std::abs(hm_cal.costs.structural_dram_bw_bytes_per_ns - 100.0) < 1e-6);
    PGAS_CHECK(std::abs(hm_cal.costs.peak_compute_ops_per_ns - 1000.0) < 1e-6);
    PGAS_CHECK(std::abs(hm_cal.costs.ridge_point_ops_per_byte - 10.0) < 1e-6);

    PGAS_CHECK(std::abs(hm_cal.costs.tier_bandwidth_bytes_per_ns(MemoryTierId::Register) - 16000.0) < 1e-6);
    PGAS_CHECK(std::abs(hm_cal.costs.tier_bandwidth_bytes_per_ns(MemoryTierId::TileRegister) - 16000.0) < 1e-6);
    PGAS_CHECK(std::abs(hm_cal.costs.tier_bandwidth_bytes_per_ns(MemoryTierId::CPUStack) - hm_cal.costs.l1_bw_bytes_per_ns) < 1e-6);
    PGAS_CHECK(std::abs(hm_cal.costs.tier_bandwidth_bytes_per_ns(MemoryTierId::L1D) - hm_cal.costs.l1_bw_bytes_per_ns) < 1e-6);
    PGAS_CHECK(std::abs(hm_cal.costs.tier_bandwidth_bytes_per_ns(MemoryTierId::GPUShared) - hm_cal.costs.l1_bw_bytes_per_ns) < 1e-6);
    PGAS_CHECK(std::abs(hm_cal.costs.tier_bandwidth_bytes_per_ns(MemoryTierId::GPUSharedAsync) - hm_cal.costs.l1_bw_bytes_per_ns) < 1e-6);
    PGAS_CHECK(std::abs(hm_cal.costs.tier_bandwidth_bytes_per_ns(MemoryTierId::ThreadFastHeap) - hm_cal.costs.l1_bw_bytes_per_ns) < 1e-6);
    PGAS_CHECK(std::abs(hm_cal.costs.tier_bandwidth_bytes_per_ns(MemoryTierId::L2) - hm_cal.costs.l2_bw_bytes_per_ns) < 1e-6);
    PGAS_CHECK(std::abs(hm_cal.costs.tier_bandwidth_bytes_per_ns(MemoryTierId::SLCOrLLC) - hm_cal.costs.slc_bw_bytes_per_ns) < 1e-6);
    PGAS_CHECK(std::abs(hm_cal.costs.tier_bandwidth_bytes_per_ns(MemoryTierId::DRAM) - 250.0) < 1e-6);
    return true;
}

PGAS_TEST(hardware_model_overloads_parity_and_tier_queries) {
    FuncNode f32_node;
    f32_node.output_types = {Float(32)};
    f32_node.num_tuple_elements = 1;
    StageAnalysis sa;
    sa.stage_index = 0;
    sa.live_ssa_values = 6;
    f32_node.stages.push_back(sa);

    FuncNode u8_node;
    u8_node.output_types = {UInt(8)};
    u8_node.num_tuple_elements = 1;

    const GrammarConfig gtune;
    const Target avx2_t("x86-64-linux-avx2");
    const HardwareProfile avx2_hw = HardwareProfile::probe_for_target(avx2_t, false);
    const HardwareModel hm_avx2 = HardwareModel::from_profile(avx2_t, avx2_hw);

    const Target arm_t("arm-64-macos");
    const HardwareProfile arm_hw = HardwareProfile::probe_for_target(arm_t, false);
    const HardwareModel hm_arm = HardwareModel::from_profile(arm_t, arm_hw);

    const Target metal_t("arm-64-macos-metal");
    const HardwareProfile metal_hw = HardwareProfile::probe_for_target(metal_t, false);
    const HardwareModel hm_metal = HardwareModel::from_profile(metal_t, metal_hw);

    const Target cuda_t("x86-64-linux-cuda-cuda_capability_80");
    const HardwareProfile cuda_hw = HardwareProfile::probe_for_target(cuda_t, false);
    const HardwareModel hm_cuda = HardwareModel::from_profile(cuda_t, cuda_hw);

    // 1. `max_live_ssa_unroll`: 16-reg AVX2 -> floor(0.75 * 16 / 6) = 2; 32-reg NEON -> 4; GPU -> 8.
    PGAS_CHECK(max_live_ssa_unroll(f32_node, 0, hm_avx2) == 2);
    PGAS_CHECK(max_live_ssa_unroll(f32_node, 0, hm_arm) == 4);
    PGAS_CHECK(max_live_ssa_unroll(f32_node, 0, hm_cuda) == 8);

    // 2. `compute_coalesced_vector_load_lanes` across CPU SIMD and GPU shader/CUDA caps.
    PGAS_CHECK(compute_coalesced_vector_load_lanes(f32_node, hm_avx2, 64) == 8);
    PGAS_CHECK(compute_coalesced_vector_load_lanes(f32_node, hm_avx2, 4) == 4);
    PGAS_CHECK(compute_coalesced_vector_load_lanes(f32_node, hm_arm, 64) == 4);
    PGAS_CHECK(compute_coalesced_vector_load_lanes(u8_node, hm_metal, 128, /*threads_x=*/16) ==
               compute_gpu_vector_load_lanes(u8_node, metal_t, metal_hw, 128, 16));
    PGAS_CHECK(compute_coalesced_vector_load_lanes(u8_node, hm_metal, 128, /*threads_x=*/16) == 4);
    PGAS_CHECK(compute_coalesced_vector_load_lanes(u8_node, hm_cuda, 256, /*threads_x=*/16) ==
               compute_gpu_vector_load_lanes(u8_node, cuda_t, cuda_hw, 256, 16));
    PGAS_CHECK(compute_coalesced_vector_load_lanes(u8_node, hm_cuda, 256, /*threads_x=*/16) == 16);
    PGAS_CHECK(compute_coalesced_vector_load_lanes(f32_node, hm_cuda, 32, /*threads_x=*/16) == 2);

    // 3. `compute_coprime_stride_modulus` via `MemoryTierId` honors tier specs across GPU and CPU.
    const std::vector<int64_t> gpu_panel = {32, 16};
    PGAS_CHECK(compute_coprime_stride_modulus(f32_node, gpu_panel, MemoryTierId::GPUShared, 4, hm_cuda, gtune) == 36);
    PGAS_CHECK(compute_coprime_stride_modulus(f32_node, gpu_panel, MemoryTierId::GPUSharedAsync, 4, hm_cuda, gtune) == 36);

    const std::vector<int64_t> cpu_panel = {1024, 16};
    PGAS_CHECK(compute_coprime_stride_modulus(f32_node, cpu_panel, MemoryTierId::L1D, 8, hm_avx2, gtune) == 1040);
    PGAS_CHECK(compute_coprime_stride_modulus(f32_node, cpu_panel, MemoryTierId::CPUStack, 8, hm_avx2, gtune) == 1040);
    PGAS_CHECK(compute_coprime_stride_modulus(f32_node, cpu_panel, MemoryTierId::Register, 8, hm_avx2, gtune) == 8);
    PGAS_CHECK(compute_coprime_stride_modulus(f32_node, cpu_panel, MemoryTierId::TileRegister, 8, hm_cuda, gtune) == 8);

    // Customizing tier bank/set metadata and `registers_per_lane` directly drives the `HardwareModel` overloads.
    HardwareModel hm_custom = hm_avx2;
    hm_custom.hierarchy.registers_per_lane = 32;
    PGAS_CHECK(max_live_ssa_unroll(f32_node, 0, hm_custom) == 4);
    for (MemoryTierSpec &t : hm_custom.memory.tiers) {
        if (t.tier == MemoryTierId::L1D) {
            t.num_banks_or_sets = 32;  // 32 sets * 64B = 2048B set stride -> 256 f32 elems = 1024B (>= half-stride) aliases!
        }
    }
    PGAS_CHECK(compute_coprime_stride_modulus(f32_node, {256, 16}, MemoryTierId::L1D, 8, hm_avx2, gtune) == 8);
    PGAS_CHECK(compute_coprime_stride_modulus(f32_node, {256, 16}, MemoryTierId::L1D, 8, hm_custom, gtune) == 272);
    return true;
}

}  // namespace
