#include "HardwareModel.h"

#include <algorithm>
#include <cmath>
#include <sstream>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

bool type_in_list(Type t, const std::vector<Type> &allowed) {
    if (allowed.empty()) {
        return true;
    }
    const Type elem = t.element_of();
    return std::any_of(allowed.begin(), allowed.end(),
                       [&](const Type &a) { return a == elem; });
}

}  // namespace

bool ComputeUnitSpec::supports_contraction(const ContractionTrait &ct) const {
    if (!ct.associative) {
        return false;
    }
    if (requires_bilinear_mma && (!ct.is_bilinear_mma || ct.op != AssocOpKind::Sum)) {
        return false;
    }
    if (!type_in_list(ct.lhs_type, supported_lhs_types) ||
        !type_in_list(ct.rhs_type, supported_lhs_types) ||
        !type_in_list(ct.acc_type, supported_acc_types)) {
        return false;
    }
    return true;
}

bool AsyncCopySpec::can_transfer_vector(int elem_bytes,
                                        int vec_lanes,
                                        int64_t ext0,
                                        int bx,
                                        bool anchor_dim0_const) const {
    if (vec_lanes < 2 || elem_bytes <= 0 || bx <= 0) {
        return false;
    }
    const int tx_bytes = elem_bytes * vec_lanes;
    if (std::find(transaction_bytes.begin(), transaction_bytes.end(), tx_bytes) ==
        transaction_bytes.end()) {
        return false;
    }
    if (requires_constant_dim0_modulus && !anchor_dim0_const) {
        return false;
    }
    if (requires_unpredicated_bounds && (ext0 % (static_cast<int64_t>(bx) * vec_lanes)) != 0) {
        return false;
    }
    return true;
}

bool AsyncCopySpec::can_transfer_scalar(int elem_bytes) const {
    return std::find(transaction_bytes.begin(), transaction_bytes.end(), elem_bytes) !=
           transaction_bytes.end();
}

bool HardwareCapabilities::supports_atomic(Type t) const {
    if (supported_atomic_types.empty()) {
        return false;
    }
    return type_in_list(t, supported_atomic_types);
}

const ComputeUnitSpec *HardwareCapabilities::find_unit(const std::string &id) const {
    for (const ComputeUnitSpec &u : compute_units) {
        if (u.id == id) {
            return &u;
        }
    }
    return nullptr;
}

std::vector<const ComputeUnitSpec *> HardwareCapabilities::matching_units_for_stage(
    const StageAlgebra &alg,
    Type stage_out_type,
    bool require_codegen_enabled) const {
    std::vector<const ComputeUnitSpec *> out;
    const int64_t alu_ops = alg.ops.total_alu_ops();
    for (const ComputeUnitSpec &u : compute_units) {
        if (require_codegen_enabled && !u.enabled_in_halide_codegen) {
            continue;
        }
        if (alu_ops < u.min_stage_alu_ops) {
            continue;
        }
        if (u.requires_bilinear_mma) {
            if (!alg.contraction.has_value() || !u.supports_contraction(*alg.contraction)) {
                continue;
            }
        } else if (!u.supported_acc_types.empty() && !type_in_list(stage_out_type, u.supported_acc_types)) {
            continue;
        }
        out.push_back(&u);
    }
    return out;
}

const MemoryTierSpec *MemoryHierarchy::find_tier(MemoryTierId id) const {
    for (const MemoryTierSpec &t : tiers) {
        if (t.tier == id) {
            return &t;
        }
    }
    return nullptr;
}

uint64_t MemoryHierarchy::effective_budget(MemoryTierId id, uint64_t fallback) const {
    const MemoryTierSpec *t = find_tier(id);
    return (t != nullptr && t->capacity_bytes > 0) ? t->effective_budget_bytes() : fallback;
}

HardwareModel HardwareModel::from_profile(const Target &target,
                                          const HardwareProfile &hw,
                                          const TuningConfig &tuning) {
    HardwareModel model;
    model.raw_profile = hw;

    HardwareCapabilities &caps = model.caps;
    caps.is_gpu = target.has_gpu_feature();
    caps.supports_cpu_threads =
        !(target.arch == Target::WebAssembly && !target.has_feature(Target::WasmThreads));
    caps.supports_cuda_max_registers = target.has_feature(Target::CUDA);
    caps.supports_gpu_tensor_cores =
        target.has_feature(Target::CUDA) && target.get_cuda_capability_lower_bound() >= 75;
    caps.prefers_capacity_driven_gpu_fusion =
        target.has_feature(Target::Metal) || hw.gpu.dynamic_caching;
    caps.portable_gpu_workgroup_cap = target.has_feature(Target::OpenCL) ||
                                      target.has_feature(Target::Vulkan) ||
                                      target.has_feature(Target::WebGPU);
    caps.sanitizer_active =
        target.features_any_of({Target::TSAN, Target::ASAN, Target::MSAN});
    caps.warp_width = std::max(4, hw.gpu.warp_or_simdgroup_width > 0 ?
                                      hw.gpu.warp_or_simdgroup_width :
                                      32);
    caps.max_gpu_workgroup_threads =
        std::max(32, hw.gpu.max_threads_per_threadgroup > 0 ?
                         hw.gpu.max_threads_per_threadgroup :
                         tuning.grammar.portable_gpu_max_workgroup);
    caps.supports_gpu_lanes =
        hw.gpu.warp_or_simdgroup_width >= 4 &&
        (target.has_feature(Target::CUDA) ||
         (target.has_feature(Target::Metal) && target.arch == Target::ARM));
    const bool shader_vec4_cap = target.has_feature(Target::Vulkan) ||
                                 target.has_feature(Target::D3D12Compute) ||
                                 target.has_feature(Target::WebGPU);
    caps.max_shader_vector_lanes = shader_vec4_cap ? 4 : 16;

    // 1. Atomic capabilities per backend (`CodeGen_*_Dev` alignment).
    if (!caps.is_gpu) {
        caps.supported_atomic_types = {Int(32), UInt(32), Int(64), UInt(64), Float(32), Float(64)};
    } else if (target.has_feature(Target::CUDA) || target.has_feature(Target::Metal)) {
        caps.supported_atomic_types = {Int(32), UInt(32), Float(32)};
    } else if (target.has_feature(Target::Vulkan) ||
               target.has_feature(Target::D3D12Compute) ||
               target.has_feature(Target::OpenCL)) {
        caps.supported_atomic_types = {Int(32), UInt(32)};
    }

    // 2. Async DMA copy engines (`MemoryType::GPUSharedAsync` / `cp.async`).
    if (caps.is_gpu && target.has_feature(Target::CUDA) &&
        target.get_cuda_capability_lower_bound() >= 80 &&
        tuning.grammar.enable_gpu_shared_async) {
        AsyncCopySpec cp_async;
        cp_async.id = "cuda_cp_async";
        cp_async.memory_type = MemoryType::GPUSharedAsync;
        cp_async.transaction_bytes = {4, 8, 16};
        cp_async.requires_unpredicated_bounds = true;
        cp_async.requires_constant_dim0_modulus = true;
        caps.async_copy_units.push_back(std::move(cp_async));
    }

    // 3. Compute units (Scalar, Native SIMD, Narrow Dot-Product, SME2 Streaming, Matrix Tiles).
    const double peak_gops = std::max(16.0, hw.memory_system.peak_fp32_gflops);
    {
        ComputeUnitSpec scalar;
        scalar.id = "scalar";
        scalar.kind = ComputeUnitKind::Scalar;
        scalar.scope = ExecutionScope::Thread;
        scalar.vector_bits = 32;
        scalar.register_count = 16;
        scalar.throughput_ops_per_ns = std::max(1.0, peak_gops * 0.05);
        caps.compute_units.push_back(std::move(scalar));
    }

    bool any_matrix_tile_unit = false;
    if (!caps.is_gpu) {
        const int vbits = std::max(64, hw.simd.vector_bits);
        const int vregs = std::max(8, hw.simd.num_vector_registers);
        ComputeUnitSpec simd;
        simd.id = (target.arch == Target::ARM)   ? "neon_" + std::to_string(vbits) :
                  (target.arch == Target::X86)   ? "x86_simd_" + std::to_string(vbits) :
                  (target.arch == Target::RISCV) ? "rvv_" + std::to_string(vbits) :
                                                   "cpu_simd_" + std::to_string(vbits);
        simd.kind = ComputeUnitKind::NativeSIMD;
        simd.scope = ExecutionScope::ThreadSIMD;
        simd.tile_m = std::max(1, vbits / 32);
        simd.vector_bits = vbits;
        simd.register_count = vregs;
        simd.throughput_ops_per_ns = peak_gops;
        caps.compute_units.push_back(std::move(simd));

        if (hw.simd.dot_product_i8 || target.has_feature(Target::ARMDotProd) ||
            target.has_feature(Target::AVXVNNI) || target.has_feature(Target::AVX512_SapphireRapids)) {
            ComputeUnitSpec dp;
            dp.id = (target.arch == Target::ARM) ? "arm_dotprod_i8" : "x86_vnni_i8";
            dp.kind = ComputeUnitKind::NarrowDotProduct;
            dp.scope = ExecutionScope::ThreadSIMD;
            dp.requires_bilinear_mma = true;
            dp.supported_lhs_types = {Int(8), UInt(8)};
            dp.supported_acc_types = {Int(32), UInt(32)};
            dp.tile_m = std::max(1, vbits / 32);
            dp.tile_n = 1;
            dp.tile_k = 4;
            dp.vector_bits = vbits;
            dp.register_count = vregs;
            dp.throughput_ops_per_ns = peak_gops * 4.0;
            caps.compute_units.push_back(std::move(dp));
        }

        if (target.has_feature(Target::SME2)) {
            const int svl = target.sme_streaming_vector_bits() > 0 ?
                                target.sme_streaming_vector_bits() :
                                512;
            if (svl >= 256) {
                ComputeUnitSpec sme_unit;
                sme_unit.id = "arm_sme2_streaming";
                sme_unit.kind = ComputeUnitKind::StreamingSIMD;
                sme_unit.scope = ExecutionScope::ClusterStreaming;
                sme_unit.tile_m = svl / 32;
                sme_unit.vector_bits = svl;
                sme_unit.register_count = 32;
                sme_unit.throughput_ops_per_ns = peak_gops * 1.5;
                sme_unit.min_stage_alu_ops = 12;
                sme_unit.compatible_with_profiler = false;
                caps.compute_units.push_back(std::move(sme_unit));
            }
        }

        if (target.arch == Target::X86 && target.has_feature(Target::AVX512_SapphireRapids)) {
            ComputeUnitSpec amx;
            amx.id = "x86_amx_tile";
            amx.kind = ComputeUnitKind::MatrixTile;
            amx.scope = ExecutionScope::Thread;
            amx.requires_bilinear_mma = true;
            amx.supported_lhs_types = {BFloat(16), Int(8), UInt(8)};
            amx.supported_acc_types = {Float(32), Int(32)};
            amx.tile_m = 16;
            amx.tile_n = 16;
            amx.tile_k = 32;
            amx.vector_bits = 512;
            amx.register_count = 8;
            amx.throughput_ops_per_ns = peak_gops * 8.0;
            amx.enabled_in_halide_codegen = true;
            caps.compute_units.push_back(std::move(amx));
            any_matrix_tile_unit = true;
        }
    } else {
        ComputeUnitSpec gpu_simd;
        gpu_simd.id = "gpu_warp_simd";
        gpu_simd.kind = ComputeUnitKind::NativeSIMD;
        gpu_simd.scope = ExecutionScope::WarpCooperative;
        gpu_simd.tile_m = caps.warp_width;
        gpu_simd.vector_bits = caps.warp_width * 32;
        gpu_simd.register_count = std::max(32, hw.gpu.max_registers_per_thread);
        gpu_simd.throughput_ops_per_ns = peak_gops;
        caps.compute_units.push_back(std::move(gpu_simd));

        // NVIDIA Tensor Core WMMA shapes supported by `src/ExtractWMMAOperations.cpp`.
        if (target.has_feature(Target::CUDA) && target.get_cuda_capability_lower_bound() >= 75) {
            struct WmmaShape {
                const char *id;
                int m;
                int n;
                int k;
            };
            constexpr WmmaShape kShapes[] = {
                {"cuda_wmma_16x16x16", 16, 16, 16},
                {"cuda_wmma_32x8x16", 32, 8, 16},
                {"cuda_wmma_8x32x16", 8, 32, 16},
            };
            for (const WmmaShape &sh : kShapes) {
                ComputeUnitSpec wmma;
                wmma.id = sh.id;
                wmma.kind = ComputeUnitKind::MatrixTile;
                wmma.scope = ExecutionScope::WarpCooperative;
                wmma.requires_bilinear_mma = true;
                wmma.supported_lhs_types = {Float(16), BFloat(16), Int(8), UInt(8)};
                wmma.supported_acc_types = {Float(32), Float(16), Int(32)};
                wmma.tile_m = sh.m;
                wmma.tile_n = sh.n;
                wmma.tile_k = sh.k;
                wmma.vector_bits = caps.warp_width * 32;
                wmma.register_count = std::max(64, hw.gpu.max_registers_per_thread);
                wmma.throughput_ops_per_ns = peak_gops * 4.0;
                wmma.enabled_in_halide_codegen = true;
                caps.compute_units.push_back(std::move(wmma));
            }
            any_matrix_tile_unit = true;
        }

        // Apple Silicon `simdgroup_matrix` (`8x8x8` `MemoryType::Tile` lowering in `CodeGen_Metal_Dev`).
        if (target.has_feature(Target::Metal) && target.arch == Target::ARM) {
            ComputeUnitSpec mtl_mma;
            mtl_mma.id = "metal_simdgroup_8x8";
            mtl_mma.kind = ComputeUnitKind::MatrixTile;
            mtl_mma.scope = ExecutionScope::WarpCooperative;
            mtl_mma.requires_bilinear_mma = true;
            mtl_mma.supported_lhs_types = {Float(16), Float(32)};
            mtl_mma.supported_acc_types = {Float(32), Float(16)};
            mtl_mma.tile_m = 8;
            mtl_mma.tile_n = 8;
            mtl_mma.tile_k = 8;
            mtl_mma.vector_bits = caps.warp_width * 32;
            mtl_mma.register_count = std::max(64, hw.gpu.max_registers_per_thread);
            mtl_mma.throughput_ops_per_ns = peak_gops * 2.0;
            mtl_mma.enabled_in_halide_codegen = true;
            caps.compute_units.push_back(std::move(mtl_mma));
            any_matrix_tile_unit = true;
        }
    }

    // 4. Ordered N-tier MemoryHierarchy.
    auto &tiers = model.memory.tiers;
    {
        MemoryTierSpec reg;
        reg.tier = MemoryTierId::Register;
        reg.name = "register";
        reg.halide_mem_type = MemoryType::Register;
        reg.scope = ExecutionScope::Thread;
        reg.capacity_bytes = caps.is_gpu ?
                                 static_cast<uint64_t>(std::max(64, tuning.grammar.gpu_thread_local_max_bytes)) :
                                 static_cast<uint64_t>((std::max(8, hw.simd.num_vector_registers) *
                                                        std::max(64, hw.simd.vector_bits)) /
                                                       8);
        reg.utilization_cap = tuning.pruner.register_unroll_utilization_cap;
        reg.line_or_bank_bytes = 4;
        reg.requires_constant_extents = true;
        tiers.push_back(std::move(reg));
    }
    if (any_matrix_tile_unit) {
        MemoryTierSpec tile_reg;
        tile_reg.tier = MemoryTierId::TileRegister;
        tile_reg.name = "tile_register";
        tile_reg.halide_mem_type = MemoryType::Tile;
        tile_reg.scope = caps.is_gpu ? ExecutionScope::WarpCooperative : ExecutionScope::Thread;
        tile_reg.capacity_bytes = 8192;
        tile_reg.utilization_cap = 1.0;
        tile_reg.requires_constant_extents = true;
        tiers.push_back(std::move(tile_reg));
    }
    if (!caps.is_gpu) {
        const uint64_t thread_stack = hw.core_topology.thread_stack_bytes > 0 ?
                                          hw.core_topology.thread_stack_bytes :
                                          1048576ULL;
        const uint64_t os_stack = static_cast<uint64_t>(
            tuning.grammar.stack_thread_fraction * static_cast<double>(thread_stack));
        MemoryTierSpec stk;
        stk.tier = MemoryTierId::CPUStack;
        stk.name = "stack";
        stk.halide_mem_type = MemoryType::Stack;
        stk.scope = ExecutionScope::Thread;
        stk.capacity_bytes = std::min<uint64_t>(
            os_stack, static_cast<uint64_t>(std::max(0, tuning.grammar.stack_alloc_max_bytes)));
        stk.utilization_cap = 1.0;
        stk.line_or_bank_bytes = std::max(32, hw.cache_hierarchy.cache_line_bytes);
        stk.requires_constant_extents = true;
        tiers.push_back(std::move(stk));

        MemoryTierSpec l1;
        l1.tier = MemoryTierId::L1D;
        l1.name = "l1d";
        l1.halide_mem_type = MemoryType::Auto;
        l1.scope = ExecutionScope::BlockOrCore;
        l1.capacity_bytes = hw.cache_hierarchy.l1d_bytes_per_core > 0 ?
                                hw.cache_hierarchy.l1d_bytes_per_core :
                                32768ULL;
        l1.utilization_cap = tuning.grammar.l1d_budget_fraction;
        l1.line_or_bank_bytes = std::max(32, hw.cache_hierarchy.cache_line_bytes);
        tiers.push_back(std::move(l1));

        const int smt = std::max(1, hw.core_topology.smt_threads_per_core);
        const int cluster_cores = hw.cache_hierarchy.l2_shared_across_cluster ?
                                      std::max(1, hw.cache_hierarchy.cores_per_l2_cluster) :
                                      1;
        const double eff_sharers =
            static_cast<double>(cluster_cores) * (smt > 1 ? tuning.grammar.l2_smt_sharer_factor : 1.0);
        const uint64_t raw_l2 = hw.cache_hierarchy.l2_bytes_per_core > 0 ?
                                    hw.cache_hierarchy.l2_bytes_per_core :
                                    1048576ULL;
        MemoryTierSpec l2;
        l2.tier = MemoryTierId::L2;
        l2.name = "l2";
        l2.halide_mem_type = MemoryType::Auto;
        l2.scope = hw.cache_hierarchy.l2_shared_across_cluster ?
                       ExecutionScope::Cluster :
                       ExecutionScope::BlockOrCore;
        l2.capacity_bytes = static_cast<uint64_t>(static_cast<double>(raw_l2) / eff_sharers);
        l2.utilization_cap = tuning.grammar.l2_budget_fraction;
        l2.line_or_bank_bytes = std::max(32, hw.cache_hierarchy.cache_line_bytes);
        tiers.push_back(std::move(l2));
    } else {
        const uint64_t sh_bytes = hw.gpu.threadgroup_memory_bytes > 0 ?
                                      hw.gpu.threadgroup_memory_bytes :
                                      32768ULL;
        MemoryTierSpec sh;
        sh.tier = MemoryTierId::GPUShared;
        sh.name = "gpu_shared";
        sh.halide_mem_type = MemoryType::GPUShared;
        sh.scope = ExecutionScope::BlockOrCore;
        sh.capacity_bytes = sh_bytes;
        sh.utilization_cap = tuning.grammar.gpu_shared_utilization_cap;
        sh.line_or_bank_bytes = std::max(4, hw.gpu.shared_bank_width_bytes);
        sh.num_banks_or_sets = std::max(1, hw.gpu.shared_memory_banks);
        sh.liveness_interval_packed = true;
        tiers.push_back(std::move(sh));

        if (!caps.async_copy_units.empty()) {
            MemoryTierSpec sha = tiers.back();
            sha.tier = MemoryTierId::GPUSharedAsync;
            sha.name = "gpu_shared_async";
            sha.halide_mem_type = MemoryType::GPUSharedAsync;
            tiers.push_back(std::move(sha));
        }
    }
    if (hw.cache_hierarchy.slc_or_l3_bytes > 0 && (!caps.is_gpu || hw.gpu.unified_memory)) {
        MemoryTierSpec slc;
        slc.tier = MemoryTierId::SLCOrLLC;
        slc.name = "slc_or_llc";
        slc.halide_mem_type = MemoryType::Auto;
        slc.scope = ExecutionScope::Device;
        slc.capacity_bytes = hw.cache_hierarchy.slc_or_l3_bytes;
        slc.utilization_cap = 0.85;
        slc.line_or_bank_bytes = std::max(32, hw.cache_hierarchy.cache_line_bytes);
        tiers.push_back(std::move(slc));
    }
    {
        MemoryTierSpec dram;
        dram.tier = MemoryTierId::DRAM;
        dram.name = "dram";
        dram.halide_mem_type = caps.is_gpu ? MemoryType::GPUTexture : MemoryType::Heap;
        dram.scope = ExecutionScope::Device;
        dram.capacity_bytes = 0;  // Unbounded device DRAM
        dram.utilization_cap = 1.0;
        dram.line_or_bank_bytes = std::max(32, hw.cache_hierarchy.cache_line_bytes);
        tiers.push_back(std::move(dram));
    }

    // 5. Calibrated CostModelParams.
    CostModelParams &c = model.costs;
    c.dram_bw_bytes_per_ns =
        std::max(1.0, hw.memory_system.measured_dram_bw_gbps > 0.0 ?
                          hw.memory_system.measured_dram_bw_gbps :
                          hw.memory_system.sustained_dram_bw_gbps);
    c.slc_bw_bytes_per_ns = c.dram_bw_bytes_per_ns * 2.5;
    c.l2_bw_bytes_per_ns = c.dram_bw_bytes_per_ns * 6.0;
    c.l1_bw_bytes_per_ns = c.dram_bw_bytes_per_ns * 14.0;
    c.sustained_alu_ops_per_ns =
        std::max(1.0, hw.memory_system.sustained_gops > 0.0 ?
                          hw.memory_system.sustained_gops :
                          ((caps.is_gpu ? 0.35 : 0.40) * peak_gops));
    c.alloc_ns_per_byte = std::max(0.0, hw.memory_system.alloc_ns_per_byte);
    c.launch_or_barrier_ns =
        caps.is_gpu ? (hw.memory_system.gpu_launch_ns > 0.0 ?
                           hw.memory_system.gpu_launch_ns :
                           tuning.pruner.gpu_kernel_launch_ns) :
                      tuning.pruner.cpu_parallel_barrier_ns;
    c.per_task_dispatch_ns = tuning.pruner.cpu_per_task_dispatch_ns;
    c.strided_simd_penalty = tuning.pruner.strided_load_simd_penalty;
    c.histogram_simd_penalty = tuning.pruner.histogram_simd_penalty;

    return model;
}

std::string HardwareModel::to_json() const {
    std::ostringstream oss;
    oss << "{\n  \"is_gpu\": " << (caps.is_gpu ? "true" : "false")
        << ",\n  \"supports_gpu_lanes\": " << (caps.supports_gpu_lanes ? "true" : "false")
        << ",\n  \"max_shader_vector_lanes\": " << caps.max_shader_vector_lanes
        << ",\n  \"compute_units\": [";
    for (size_t i = 0; i < caps.compute_units.size(); ++i) {
        const ComputeUnitSpec &u = caps.compute_units[i];
        oss << (i == 0 ? "\n" : ",\n")
            << "    { \"id\": \"" << u.id
            << "\", \"tile\": [" << u.tile_m << ", " << u.tile_n << ", " << u.tile_k << "]"
            << ", \"vector_bits\": " << u.vector_bits
            << ", \"profiler_safe\": " << (u.compatible_with_profiler ? "true" : "false")
            << ", \"codegen_enabled\": " << (u.enabled_in_halide_codegen ? "true" : "false") << " }";
    }
    oss << (caps.compute_units.empty() ? "],\n" : "\n  ],\n");
    oss << "  \"memory_tiers\": [";
    for (size_t i = 0; i < memory.tiers.size(); ++i) {
        const MemoryTierSpec &t = memory.tiers[i];
        oss << (i == 0 ? "\n" : ",\n")
            << "    { \"name\": \"" << t.name
            << "\", \"capacity_bytes\": " << t.capacity_bytes
            << ", \"budget_bytes\": " << t.effective_budget_bytes() << " }";
    }
    oss << (memory.tiers.empty() ? "],\n" : "\n  ],\n");
    oss << "  \"costs\": {\n"
        << "    \"dram_bw_bytes_per_ns\": " << costs.dram_bw_bytes_per_ns << ",\n"
        << "    \"sustained_alu_ops_per_ns\": " << costs.sustained_alu_ops_per_ns << ",\n"
        << "    \"alloc_ns_per_byte\": " << costs.alloc_ns_per_byte << ",\n"
        << "    \"launch_or_barrier_ns\": " << costs.launch_or_barrier_ns << ",\n"
        << "    \"ast_inline_compile_penalty_ns_per_op\": " << costs.ast_inline_compile_penalty_ns_per_op << "\n"
        << "  }\n}";
    return oss.str();
}

bool schedule_uses_profiler_incompatible_feature(const ScheduleTree &tree,
                                                 const HardwareCapabilities &caps) {
    bool sme_incompatible = false;
    for (const ComputeUnitSpec &u : caps.compute_units) {
        if (u.kind == ComputeUnitKind::StreamingSIMD && !u.compatible_with_profiler) {
            sme_incompatible = true;
            break;
        }
    }
    for (const FuncScheduleSpec &fs : tree.funcs) {
        for (const TargetDirective &td : fs.target_directives) {
            if (td.kind == TargetDirectiveKind::SMEStreaming) {
                return true;
            }
        }
        for (const StageScheduleSpec &st : fs.stages) {
            if (!st.sme_streaming_var.empty() && (sme_incompatible || !caps.is_gpu)) {
                return true;
            }
            for (const TargetDirective &td : st.target_directives) {
                if (td.kind == TargetDirectiveKind::SMEStreaming) {
                    return true;
                }
            }
        }
    }
    return false;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
