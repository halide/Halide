#include "hardware/Model.h"

#include "analysis/Dataflow.h"
#include "schedule/Directives.h"

#include <algorithm>
#include <cmath>
#include <numeric>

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

bool TransferEngineSpec::can_transfer_vector(int elem_bytes,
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

bool TransferEngineSpec::can_transfer_scalar(int elem_bytes) const {
    return std::find(transaction_bytes.begin(), transaction_bytes.end(), elem_bytes) !=
           transaction_bytes.end();
}

bool HardwareCapabilities::supports_device_type(Type t) const {
    if (!is_gpu) {
        return true;
    }
    const Type elem = t.element_of();
    if (elem.is_float() && elem.bits() == 64) {
        return supports_fp64;
    }
    if ((elem.is_int() || elem.is_uint()) && elem.bits() == 64 && !elem.is_handle()) {
        return supports_int64;
    }
    return true;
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

const TransferEngineSpec *HardwareCapabilities::find_transfer_engine(MemoryTierId src,
                                                                     MemoryTierId dst,
                                                                     TransferKind kind) const {
    for (const TransferEngineSpec &e : transfer_engines) {
        if (e.src_tier == src && e.dst_tier == dst && e.kind == kind) {
            return &e;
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
        const bool is_contraction_streaming =
            (u.kind == ComputeUnitKind::StreamingSIMD && alg.contraction.has_value());
        if (!is_contraction_streaming && alu_ops < u.min_stage_alu_ops) {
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

HardwareCapabilities HardwareCapabilities::from_target(const Target &target) {
    HardwareCapabilities caps;
    caps.is_gpu = target.has_gpu_feature();
    caps.supports_cpu_threads =
        !(target.arch == Target::WebAssembly && !target.has_feature(Target::WasmThreads));
    caps.supports_cuda_max_registers = target.has_feature(Target::CUDA);
    caps.supports_gpu_tensor_cores =
        target.has_feature(Target::CUDA) && target.get_cuda_capability_lower_bound() >= 75;
    caps.portable_gpu_workgroup_cap = target.has_feature(Target::OpenCL) ||
                                      target.has_feature(Target::Vulkan) ||
                                      target.has_feature(Target::WebGPU);
    caps.sanitizer_active =
        target.features_any_of({Target::TSAN, Target::ASAN, Target::MSAN});
    const bool shader_vec4_cap = target.has_feature(Target::Metal) ||
                                 target.has_feature(Target::Vulkan) ||
                                 target.has_feature(Target::D3D12Compute) ||
                                 target.has_feature(Target::WebGPU);
    caps.max_shader_vector_lanes = shader_vec4_cap ? 4 : 16;

    if (!caps.is_gpu) {
        caps.supports_fp64 = true;
        caps.supports_int64 = true;
    } else if (target.has_feature(Target::CUDA)) {
        caps.supports_fp64 = true;
        caps.supports_int64 = true;
    } else if (target.has_feature(Target::Metal)) {
        caps.supports_fp64 = false;
        caps.supports_int64 = true;
    } else if (target.has_feature(Target::OpenCL)) {
        caps.supports_fp64 = target.has_feature(Target::CLDoubles);
        caps.supports_int64 = true;
    } else if (target.has_feature(Target::Vulkan)) {
        caps.supports_fp64 = target.has_feature(Target::VulkanFloat64);
        caps.supports_int64 = target.has_feature(Target::VulkanInt64);
    } else {
        caps.supports_fp64 = false;
        caps.supports_int64 = false;
    }

    // Atomic capabilities per backend (`CodeGen_*_Dev` alignment).
    if (!caps.is_gpu) {
        caps.supported_atomic_types = {Int(32), UInt(32), Int(64), UInt(64), Float(32), Float(64)};
    } else if (target.has_feature(Target::CUDA) || target.has_feature(Target::Metal)) {
        caps.supported_atomic_types = {Int(32), UInt(32), Float(32)};
    } else if (target.has_feature(Target::Vulkan) ||
               target.has_feature(Target::D3D12Compute) ||
               target.has_feature(Target::OpenCL)) {
        caps.supported_atomic_types = {Int(32), UInt(32)};
    }
    return caps;
}

std::vector<AsyncCopySpec> HardwareCapabilities::async_copy_units_for(const Target &target,
                                                                      bool enable_gpu_shared_async) {
    std::vector<AsyncCopySpec> units;
    if (target.has_gpu_feature() && target.has_feature(Target::CUDA) &&
        target.get_cuda_capability_lower_bound() >= 80 && enable_gpu_shared_async) {
        AsyncCopySpec cp_async;
        cp_async.id = "cuda_cp_async";
        cp_async.memory_type = MemoryType::GPUSharedAsync;
        cp_async.transaction_bytes = {4, 8, 16};
        cp_async.requires_unpredicated_bounds = true;
        cp_async.requires_constant_dim0_modulus = true;
        cp_async.kind = TransferKind::AsyncGlobalToShared;
        cp_async.src_tier = MemoryTierId::DRAM;
        cp_async.dst_tier = MemoryTierId::GPUSharedAsync;
        units.push_back(std::move(cp_async));
    }
    return units;
}

std::vector<TransferEngineSpec> HardwareCapabilities::transfer_engines_for(
    const Target &target,
    const HardwareProfile &hw,
    bool enable_gpu_shared_async) {
    auto pow2_tx_bytes = [](int max_bytes) {
        std::vector<int> tx;
        for (int b = 1; b <= (std::max)(4, max_bytes); b *= 2) {
            tx.push_back(b);
        }
        return tx;
    };

    std::vector<TransferEngineSpec> engines;
    if (target.has_gpu_feature()) {
        TransferEngineSpec coop_shared;
        coop_shared.id = "gpu_cooperative_vector_shared";
        coop_shared.memory_type = MemoryType::GPUShared;
        coop_shared.transaction_bytes = pow2_tx_bytes((std::max)(4, hw.gpu.max_vector_load_bytes));
        coop_shared.requires_unpredicated_bounds = false;
        coop_shared.requires_constant_dim0_modulus = false;
        coop_shared.kind = TransferKind::CooperativeVector;
        coop_shared.src_tier = MemoryTierId::DRAM;
        coop_shared.dst_tier = MemoryTierId::GPUShared;
        engines.push_back(std::move(coop_shared));

        for (TransferEngineSpec &async_eng : async_copy_units_for(target, enable_gpu_shared_async)) {
            engines.push_back(std::move(async_eng));
        }
    } else {
        const std::vector<int> cpu_tx = pow2_tx_bytes((std::max)(4, hw.simd.vector_bits / 8));

        TransferEngineSpec coop_l1d;
        coop_l1d.id = "cpu_cooperative_vector_l1d";
        coop_l1d.memory_type = MemoryType::Auto;
        coop_l1d.transaction_bytes = cpu_tx;
        coop_l1d.requires_unpredicated_bounds = false;
        coop_l1d.requires_constant_dim0_modulus = false;
        coop_l1d.kind = TransferKind::CooperativeVector;
        coop_l1d.src_tier = MemoryTierId::DRAM;
        coop_l1d.dst_tier = MemoryTierId::L1D;
        engines.push_back(std::move(coop_l1d));

        TransferEngineSpec coop_stack;
        coop_stack.id = "cpu_cooperative_vector_stack";
        coop_stack.memory_type = MemoryType::Stack;
        coop_stack.transaction_bytes = cpu_tx;
        coop_stack.requires_unpredicated_bounds = false;
        coop_stack.requires_constant_dim0_modulus = false;
        coop_stack.kind = TransferKind::CooperativeVector;
        coop_stack.src_tier = MemoryTierId::DRAM;
        coop_stack.dst_tier = MemoryTierId::CPUStack;
        engines.push_back(std::move(coop_stack));
    }
    return engines;
}

int ExecutionHierarchy::estimate_active_workgroups_per_unit(int workgroup_threads,
                                                            uint64_t shared_bytes,
                                                            int regs_per_thread,
                                                            uint64_t unit_shared_capacity) const {
    if (!requires_workgroup_barrier && grid_annotation != LoopAnnotation::GPUBlock) {
        return 1;
    }
    const int max_wg = (std::max)(1, max_workgroups_per_unit);
    const int wg_threads = (std::max)(1, workgroup_threads);
    const int by_threads = (std::max)(1, (std::max)(1, max_lanes_per_unit) / wg_threads);
    const int by_smem =
        (shared_bytes > 0 && unit_shared_capacity > 0) ?
            (std::max)(1, static_cast<int>((std::min<uint64_t>)(unit_shared_capacity / shared_bytes, static_cast<uint64_t>(max_wg)))) :
            max_wg;
    int by_regs = max_wg;
    if (regs_per_thread > 0 && registers_per_unit > 0) {
        const int64_t wg_regs = static_cast<int64_t>(wg_threads) * static_cast<int64_t>(regs_per_thread);
        by_regs = (std::max)(1, static_cast<int>((std::min<int64_t>)(static_cast<int64_t>(registers_per_unit) / wg_regs,
                                                                     static_cast<int64_t>(max_wg))));
    }
    return (std::min)({max_wg, by_threads, by_smem, by_regs});
}

bool HardwareCapabilities::gpu_lanes_supported(const Target &target, const HardwareProfile &hw) {
    return hw.gpu.warp_or_simdgroup_width >= 4 &&
           (target.has_feature(Target::CUDA) ||
            (target.has_feature(Target::Metal) && target.arch == Target::ARM));
}

namespace {

double peak_gops_of(const HardwareProfile &hw) {
    return std::max(16.0, hw.memory_system.peak_fp32_gflops);
}

int cache_line_bytes_of(const HardwareProfile &hw) {
    return std::max(32, hw.cache_hierarchy.cache_line_bytes);
}

// Target flags plus the profile-dependent GPU fields (warp width, workgroup cap, lanes, async copy).
HardwareCapabilities derive_capabilities(const Target &target,
                                         const HardwareProfile &hw,
                                         const TuningConfig &tuning) {
    HardwareCapabilities caps = HardwareCapabilities::from_target(target);
    if (caps.is_gpu) {
        caps.supports_fp64 = caps.supports_fp64 || hw.gpu.supports_fp64;
        caps.supports_int64 = caps.supports_int64 || hw.gpu.supports_int64;
    }
    caps.prefers_capacity_driven_gpu_fusion =
        target.has_feature(Target::Metal) || hw.gpu.dynamic_caching;
    caps.warp_width = std::max(4, hw.gpu.warp_or_simdgroup_width > 0 ?
                                      hw.gpu.warp_or_simdgroup_width :
                                      32);
    caps.max_gpu_workgroup_threads =
        std::max(32, hw.gpu.max_threads_per_threadgroup > 0 ?
                         hw.gpu.max_threads_per_threadgroup :
                         tuning.grammar.portable_gpu_max_workgroup);
    caps.supports_gpu_lanes = HardwareCapabilities::gpu_lanes_supported(target, hw);
    if (hw.gpu.present && hw.gpu.max_vector_lanes > 0) {
        caps.max_shader_vector_lanes = (std::min)(caps.max_shader_vector_lanes, hw.gpu.max_vector_lanes);
    }

    // Async DMA copy engines (`MemoryType::GPUSharedAsync` / `cp.async`) and generalized tier transfers.
    caps.async_copy_units =
        HardwareCapabilities::async_copy_units_for(target, tuning.grammar.enable_gpu_shared_async);
    caps.transfer_engines =
        HardwareCapabilities::transfer_engines_for(target, hw, tuning.grammar.enable_gpu_shared_async);
    return caps;
}

ExecutionHierarchy derive_execution_hierarchy(const HardwareProfile &hw,
                                              const HardwareCapabilities &caps) {
    ExecutionHierarchy h;
    h.outer_cache_tier = MemoryTierId::SLCOrLLC;
    if (caps.is_gpu) {
        h.grid_annotation = LoopAnnotation::GPUBlock;
        h.subgroup_annotation =
            caps.supports_gpu_lanes ? LoopAnnotation::GPULane : LoopAnnotation::GPUThread;
        h.lane_annotation = LoopAnnotation::GPUThread;
        h.fast_tile_tier = MemoryTierId::GPUShared;
        h.shared_tile_tier = MemoryTierId::GPUShared;
        h.parallel_units = (std::max)(1, hw.gpu.compute_units);
        h.subgroup_width = (std::max)(1, caps.warp_width);
        h.max_grid_dims = 3;
        h.max_workgroup_threads = (std::max)(1, caps.max_gpu_workgroup_threads);
        h.max_workgroup_dim_z = (std::max)(1, hw.gpu.max_threadgroup_dim_z);
        h.registers_per_lane = (std::max)(32, hw.gpu.max_registers_per_thread);
        h.registers_per_unit = (std::max)(0, hw.gpu.registers_per_sm);
        h.max_workgroups_per_unit = (std::max)(1, hw.gpu.max_blocks_per_sm);
        h.max_lanes_per_unit = (std::max)(caps.warp_width, hw.gpu.max_threads_per_sm);
        h.max_coalesced_load_bytes = (std::max)(4, hw.gpu.max_vector_load_bytes);
        h.supports_sliding_ring_folding = false;
        h.supports_hoist_storage_across_grid = false;
        h.requires_workgroup_barrier = true;
        h.heterogeneous_grid_units = false;
    } else {
        h.grid_annotation = LoopAnnotation::Parallel;
        h.subgroup_annotation = LoopAnnotation::Vectorize;
        h.lane_annotation = LoopAnnotation::Vectorize;
        h.fast_tile_tier = MemoryTierId::CPUStack;
        h.shared_tile_tier = MemoryTierId::L2;
        h.parallel_units = caps.supports_cpu_threads ?
                               (std::max)(1, hw.core_topology.effective_threads()) :
                               1;
        h.subgroup_width = (std::max)(1, hw.simd.vector_bits / 32);
        h.max_grid_dims = 8;
        h.max_workgroup_threads = 1;
        h.max_workgroup_dim_z = 65536;
        h.registers_per_lane = (std::max)(8, hw.simd.num_vector_registers);
        h.registers_per_unit = 0;
        h.max_workgroups_per_unit = 1;
        h.max_lanes_per_unit = (std::max)(1, hw.core_topology.smt_threads_per_core);
        h.max_coalesced_load_bytes = (std::max)(4, hw.simd.vector_bits / 8);
        h.supports_sliding_ring_folding = true;
        h.supports_hoist_storage_across_grid = true;
        h.requires_workgroup_barrier = false;
        h.heterogeneous_grid_units = hw.core_topology.heterogeneous_perf_cores;
    }
    return h;
}

// CPU compute units: native SIMD, narrow dot product, SME2 streaming, and AMX tiles.
void add_cpu_compute_units(const Target &target,
                           const HardwareProfile &hw,
                           const PrunerConfig &ptune,
                           double peak_gops,
                           std::vector<ComputeUnitSpec> *units) {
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
    simd.accumulator_tier = MemoryTierId::Register;
    simd.preferred_staging_tier = MemoryTierId::L1D;
    simd.supports_nd_spatial_contraction = true;
    units->push_back(std::move(simd));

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
        dp.throughput_ops_per_ns = peak_gops * ptune.dot_product_peak_mult;
        dp.accumulator_tier = MemoryTierId::Register;
        dp.preferred_staging_tier = MemoryTierId::L1D;
        dp.supports_nd_spatial_contraction = true;
        units->push_back(std::move(dp));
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
            sme_unit.throughput_ops_per_ns = peak_gops * ptune.sme_streaming_peak_mult;
            sme_unit.min_stage_alu_ops = 12;
            sme_unit.compatible_with_profiler = false;
            sme_unit.accumulator_tier = MemoryTierId::Register;
            sme_unit.preferred_staging_tier = MemoryTierId::L1D;
            sme_unit.supports_nd_spatial_contraction = true;
            sme_unit.transition_overhead_ns = 500.0;
            units->push_back(std::move(sme_unit));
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
        amx.throughput_ops_per_ns = peak_gops * ptune.amx_peak_mult;
        amx.enabled_in_halide_codegen = true;
        amx.accumulator_tier = MemoryTierId::TileRegister;
        amx.preferred_staging_tier = MemoryTierId::L1D;
        amx.supports_nd_spatial_contraction = true;
        units->push_back(std::move(amx));
    }
}

// GPU compute units: warp SIMD, CUDA tensor-core WMMA shapes, and Metal `simdgroup_matrix`.
void add_gpu_compute_units(const Target &target,
                           const HardwareProfile &hw,
                           const PrunerConfig &ptune,
                           int warp_width,
                           double peak_gops,
                           std::vector<ComputeUnitSpec> *units) {
    ComputeUnitSpec gpu_simd;
    gpu_simd.id = "gpu_warp_simd";
    gpu_simd.kind = ComputeUnitKind::NativeSIMD;
    gpu_simd.scope = ExecutionScope::WarpCooperative;
    gpu_simd.tile_m = warp_width;
    gpu_simd.vector_bits = warp_width * 32;
    gpu_simd.register_count = std::max(32, hw.gpu.max_registers_per_thread);
    gpu_simd.throughput_ops_per_ns = peak_gops;
    gpu_simd.accumulator_tier = MemoryTierId::Register;
    gpu_simd.preferred_staging_tier = MemoryTierId::GPUShared;
    gpu_simd.supports_nd_spatial_contraction = true;
    units->push_back(std::move(gpu_simd));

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
            wmma.vector_bits = warp_width * 32;
            wmma.register_count = std::max(64, hw.gpu.max_registers_per_thread);
            wmma.throughput_ops_per_ns = peak_gops * ptune.wmma_peak_mult;
            wmma.enabled_in_halide_codegen = true;
            wmma.accumulator_tier = MemoryTierId::TileRegister;
            wmma.preferred_staging_tier = MemoryTierId::GPUShared;
            wmma.supports_nd_spatial_contraction = true;
            units->push_back(std::move(wmma));
        }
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
        mtl_mma.vector_bits = warp_width * 32;
        mtl_mma.register_count = std::max(64, hw.gpu.max_registers_per_thread);
        mtl_mma.throughput_ops_per_ns = peak_gops * ptune.metal_simdgroup_matrix_peak_mult;
        mtl_mma.enabled_in_halide_codegen = true;
        mtl_mma.accumulator_tier = MemoryTierId::TileRegister;
        mtl_mma.preferred_staging_tier = MemoryTierId::GPUShared;
        mtl_mma.supports_nd_spatial_contraction = true;
        units->push_back(std::move(mtl_mma));
    }
}

// Scalar unit first, then the CPU or GPU units.
std::vector<ComputeUnitSpec> derive_compute_units(const Target &target,
                                                  const HardwareProfile &hw,
                                                  const HardwareCapabilities &caps,
                                                  const PrunerConfig &ptune) {
    const double peak_gops = peak_gops_of(hw);
    std::vector<ComputeUnitSpec> units;
    ComputeUnitSpec scalar;
    scalar.id = "scalar";
    scalar.kind = ComputeUnitKind::Scalar;
    scalar.scope = ExecutionScope::Thread;
    scalar.vector_bits = 32;
    scalar.register_count = 16;
    scalar.throughput_ops_per_ns = std::max(1.0, peak_gops * ptune.scalar_peak_fraction);
    scalar.accumulator_tier = MemoryTierId::Register;
    scalar.preferred_staging_tier = caps.is_gpu ? MemoryTierId::GPUShared : MemoryTierId::L1D;
    scalar.supports_nd_spatial_contraction = false;
    units.push_back(std::move(scalar));

    if (caps.is_gpu) {
        add_gpu_compute_units(target, hw, ptune, caps.warp_width, peak_gops, &units);
    } else {
        add_cpu_compute_units(target, hw, ptune, peak_gops, &units);
    }
    return units;
}

// CPU stack, per-thread OS fast heap, L1D, and per-thread share of L2.
void add_cpu_cache_tiers(const Target &target,
                         const HardwareProfile &hw,
                         const TuningConfig &tuning,
                         std::vector<MemoryTierSpec> *tiers) {
    const uint64_t thread_stack = hw.core_topology.thread_stack_bytes > 0 ?
                                      hw.core_topology.thread_stack_bytes :
                                      tuning.pruner.default_thread_stack_bytes;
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
    stk.line_or_bank_bytes = cache_line_bytes_of(hw);
    stk.requires_constant_extents = true;
    tiers->push_back(std::move(stk));

    MemoryTierSpec fast_heap;
    fast_heap.tier = MemoryTierId::ThreadFastHeap;
    fast_heap.name = "thread_fast_heap";
    fast_heap.halide_mem_type = MemoryType::Heap;
    fast_heap.scope = ExecutionScope::Thread;
    fast_heap.capacity_bytes =
        (target.os == Target::Windows || target.os == Target::MacOS || target.os == Target::IOS) ?
            16384ULL :
            32768ULL;
    fast_heap.utilization_cap = 1.0;
    fast_heap.line_or_bank_bytes = cache_line_bytes_of(hw);
    tiers->push_back(std::move(fast_heap));

    MemoryTierSpec l1;
    l1.tier = MemoryTierId::L1D;
    l1.name = "l1d";
    l1.halide_mem_type = MemoryType::Auto;
    l1.scope = ExecutionScope::BlockOrCore;
    l1.capacity_bytes = hw.cache_hierarchy.l1d_bytes_per_core > 0 ?
                            hw.cache_hierarchy.l1d_bytes_per_core :
                            tuning.pruner.default_l1d_bytes;
    l1.utilization_cap = tuning.grammar.l1d_budget_fraction;
    l1.line_or_bank_bytes = cache_line_bytes_of(hw);
    tiers->push_back(std::move(l1));

    const int smt = std::max(1, hw.core_topology.smt_threads_per_core);
    const int cluster_cores = hw.cache_hierarchy.l2_shared_across_cluster ?
                                  std::max(1, hw.cache_hierarchy.cores_per_l2_cluster) :
                                  1;
    const double eff_sharers =
        static_cast<double>(cluster_cores) * (smt > 1 ? tuning.grammar.l2_smt_sharer_factor : 1.0);
    const uint64_t raw_l2 = hw.cache_hierarchy.l2_bytes_per_core > 0 ?
                                hw.cache_hierarchy.l2_bytes_per_core :
                                tuning.pruner.default_l2_bytes;
    MemoryTierSpec l2;
    l2.tier = MemoryTierId::L2;
    l2.name = "l2";
    l2.halide_mem_type = MemoryType::Auto;
    l2.scope = hw.cache_hierarchy.l2_shared_across_cluster ?
                   ExecutionScope::Cluster :
                   ExecutionScope::BlockOrCore;
    l2.capacity_bytes = static_cast<uint64_t>(static_cast<double>(raw_l2) / eff_sharers);
    l2.utilization_cap = tuning.grammar.l2_budget_fraction;
    l2.line_or_bank_bytes = cache_line_bytes_of(hw);
    tiers->push_back(std::move(l2));
}

// GPU shared memory, plus an async-copy alias of it when `cp.async` is available.
void add_gpu_shared_tiers(const HardwareProfile &hw,
                          const HardwareCapabilities &caps,
                          const TuningConfig &tuning,
                          std::vector<MemoryTierSpec> *tiers) {
    MemoryTierSpec sh;
    sh.tier = MemoryTierId::GPUShared;
    sh.name = "gpu_shared";
    sh.halide_mem_type = MemoryType::GPUShared;
    sh.scope = ExecutionScope::BlockOrCore;
    sh.capacity_bytes = hw.gpu.threadgroup_memory_bytes > 0 ?
                            hw.gpu.threadgroup_memory_bytes :
                            tuning.pruner.default_gpu_shared_bytes;
    sh.utilization_cap = tuning.grammar.gpu_shared_utilization_cap;
    sh.line_or_bank_bytes = std::max(4, hw.gpu.shared_bank_width_bytes);
    sh.num_banks_or_sets = std::max(1, hw.gpu.shared_memory_banks);
    sh.liveness_interval_packed = true;
    tiers->push_back(sh);

    if (!caps.async_copy_units.empty()) {
        MemoryTierSpec sha = std::move(sh);
        sha.tier = MemoryTierId::GPUSharedAsync;
        sha.name = "gpu_shared_async";
        sha.halide_mem_type = MemoryType::GPUSharedAsync;
        tiers->push_back(std::move(sha));
    }
}

// Ordered tiers from registers out to DRAM.
MemoryHierarchy derive_memory_tiers(const Target &target,
                                    const HardwareProfile &hw,
                                    const HardwareCapabilities &caps,
                                    const TuningConfig &tuning) {
    MemoryHierarchy memory;
    auto &tiers = memory.tiers;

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
    reg.utilization_cap = tuning.grammar.register_accum_utilization_cap;
    reg.line_or_bank_bytes = 4;
    reg.requires_constant_extents = true;
    tiers.push_back(std::move(reg));

    const bool any_matrix_tile_unit =
        std::any_of(caps.compute_units.begin(), caps.compute_units.end(),
                    [](const ComputeUnitSpec &u) { return u.kind == ComputeUnitKind::MatrixTile; });
    if (any_matrix_tile_unit) {
        MemoryTierSpec tile_reg;
        tile_reg.tier = MemoryTierId::TileRegister;
        tile_reg.name = "tile_register";
        tile_reg.halide_mem_type = MemoryType::Tile;
        tile_reg.scope = caps.is_gpu ? ExecutionScope::WarpCooperative : ExecutionScope::Thread;
        tile_reg.capacity_bytes = tuning.pruner.tile_register_bytes;
        tile_reg.utilization_cap = 1.0;
        tile_reg.requires_constant_extents = true;
        tiers.push_back(std::move(tile_reg));
    }

    if (caps.is_gpu) {
        add_gpu_shared_tiers(hw, caps, tuning, &tiers);
    } else {
        add_cpu_cache_tiers(target, hw, tuning, &tiers);
    }

    if (hw.cache_hierarchy.slc_or_l3_bytes > 0 && (!caps.is_gpu || hw.gpu.unified_memory)) {
        MemoryTierSpec slc;
        slc.tier = MemoryTierId::SLCOrLLC;
        slc.name = "slc_or_llc";
        slc.halide_mem_type = MemoryType::Auto;
        slc.scope = ExecutionScope::Device;
        slc.capacity_bytes = hw.cache_hierarchy.slc_or_l3_bytes;
        slc.utilization_cap = tuning.pruner.slc_utilization_cap;
        slc.line_or_bank_bytes = cache_line_bytes_of(hw);
        tiers.push_back(std::move(slc));
    }

    MemoryTierSpec dram;
    dram.tier = MemoryTierId::DRAM;
    dram.name = "dram";
    dram.halide_mem_type = caps.is_gpu ? MemoryType::GPUTexture : MemoryType::Heap;
    dram.scope = ExecutionScope::Device;
    dram.capacity_bytes = 0;  // Unbounded device DRAM
    dram.utilization_cap = 1.0;
    dram.line_or_bank_bytes = cache_line_bytes_of(hw);
    tiers.push_back(std::move(dram));
    return memory;
}

// Probed rates (with fixed on-chip/DRAM ratios) and the TuningConfig overhead priors.
CostModelParams derive_costs(const HardwareProfile &hw, bool is_gpu, const TuningConfig &tuning) {
    CostModelParams c;
    c.dram_bw_bytes_per_ns =
        std::max(1.0, hw.memory_system.measured_dram_bw_gbps > 0.0 ?
                          hw.memory_system.measured_dram_bw_gbps :
                          hw.memory_system.sustained_dram_bw_gbps);
    c.slc_bw_bytes_per_ns = c.dram_bw_bytes_per_ns * tuning.pruner.slc_over_dram_bw;
    c.l2_bw_bytes_per_ns = c.dram_bw_bytes_per_ns * tuning.pruner.l2_over_dram_bw;
    c.l1_bw_bytes_per_ns = c.dram_bw_bytes_per_ns * tuning.pruner.l1_over_dram_bw;
    c.sustained_alu_ops_per_ns =
        std::max(1.0, hw.memory_system.sustained_gops > 0.0 ?
                          hw.memory_system.sustained_gops :
                          ((is_gpu ? tuning.pruner.gpu_sustained_peak_fraction :
                                     tuning.pruner.cpu_sustained_peak_fraction) *
                           peak_gops_of(hw)));
    c.peak_compute_ops_per_ns =
        hw.memory_system.peak_fp32_gflops > 0.0 ?
            hw.memory_system.peak_fp32_gflops :
            c.sustained_alu_ops_per_ns;
    c.structural_dram_bw_bytes_per_ns =
        hw.memory_system.sustained_dram_bw_gbps > 0.0 ?
            hw.memory_system.sustained_dram_bw_gbps :
            c.dram_bw_bytes_per_ns;
    c.ridge_point_ops_per_byte =
        hw.memory_system.ridge_point_flops_per_byte > 0.0 ?
            hw.memory_system.ridge_point_flops_per_byte :
            (c.peak_compute_ops_per_ns / (std::max)(1e-6, c.structural_dram_bw_bytes_per_ns));
    c.alloc_ns_per_byte = std::max(0.0, hw.memory_system.alloc_ns_per_byte);
    c.launch_or_barrier_ns =
        is_gpu ? (hw.memory_system.gpu_launch_ns > 0.0 ?
                      hw.memory_system.gpu_launch_ns :
                      tuning.pruner.gpu_kernel_launch_ns) :
                 tuning.pruner.cpu_parallel_barrier_ns;
    c.per_task_dispatch_ns = tuning.pruner.cpu_per_task_dispatch_ns;
    c.strided_simd_penalty = tuning.pruner.strided_load_simd_penalty;
    c.histogram_simd_penalty = tuning.pruner.histogram_simd_penalty;
    return c;
}

int max_live_ssa_unroll_for_regs(const FuncNode &node,
                                 int stage_index,
                                 int avail_regs,
                                 double reg_utilization_cap) {
    const StageAnalysis *sa = find_stage_analysis(node, stage_index);
    const int live_ssa = sa ? (std::max)(2, sa->live_ssa_values) :
                              (std::max)(2, node.num_tuple_elements + 2);
    const int cap = static_cast<int>(std::floor(
        reg_utilization_cap * static_cast<double>(avail_regs) / static_cast<double>(live_ssa)));
    return clamp_int(cap, 1, 8);
}

int compute_gpu_shared_coprime_modulus(int elem_bytes,
                                       const std::vector<int64_t> &box_extents,
                                       int base_q,
                                       int banks,
                                       int bank_bytes,
                                       const GrammarConfig &gtune) {
    if (box_extents.size() < 2 || box_extents[1] < 2 || gtune.coprime_pad_max_overhead_ratio <= 0.0) {
        return 0;
    }
    const int64_t raw_e0 = box_extents[0];
    if (raw_e0 <= 0 || raw_e0 > 16384) {
        return 0;
    }
    const int eff_banks = banks > 0 ? banks : 32;
    const int eff_bank_bytes = bank_bytes > 0 ? bank_bytes : 4;
    const int q = (std::max)(base_q, (std::max)(1, eff_bank_bytes / elem_bytes));
    const int64_t aligned_e0 = ((raw_e0 + q - 1) / q) * q;
    if (aligned_e0 < 8) {
        return 0;
    }
    const int64_t bank_stride = (aligned_e0 * elem_bytes) / eff_bank_bytes;
    const int64_t min_gcd =
        4 * (std::max)(int64_t{1}, static_cast<int64_t>(q * elem_bytes) / eff_bank_bytes);
    if (bank_stride > 0 && std::gcd(bank_stride, static_cast<int64_t>(eff_banks)) >= min_gcd &&
        static_cast<double>(q) <= gtune.coprime_pad_max_overhead_ratio * static_cast<double>(aligned_e0)) {
        return static_cast<int>(aligned_e0 + q);
    }
    return 0;
}

int compute_cpu_cache_coprime_modulus(int elem_bytes,
                                      const std::vector<int64_t> &box_extents,
                                      int base_q,
                                      int cl_bytes,
                                      uint64_t set_stride,
                                      const GrammarConfig &gtune) {
    if (box_extents.size() < 2 || box_extents[1] < 2 || gtune.coprime_pad_max_overhead_ratio <= 0.0) {
        return base_q;
    }
    const int64_t raw_e0 = box_extents[0];
    if (raw_e0 <= 0 || raw_e0 > 16384) {
        return base_q;
    }
    const int eff_cl_bytes = cl_bytes > 0 ? cl_bytes : 64;
    const uint64_t eff_set_stride = set_stride > 0 ? set_stride : 4096ULL;
    const int q_cl = (std::max)(base_q, eff_cl_bytes / elem_bytes);
    const int64_t aligned_e0 = ((raw_e0 + q_cl - 1) / q_cl) * q_cl;
    if (aligned_e0 < 32) {
        return base_q;
    }
    const uint64_t row_bytes = static_cast<uint64_t>(aligned_e0) * static_cast<uint64_t>(elem_bytes);
    if (eff_set_stride >= 512 && std::gcd(row_bytes, eff_set_stride) >= (eff_set_stride / 2ULL) &&
        static_cast<double>(q_cl) <= gtune.coprime_pad_max_overhead_ratio * static_cast<double>(aligned_e0)) {
        return static_cast<int>(aligned_e0 + q_cl);
    }
    return base_q;
}

}  // namespace

HardwareModel HardwareModel::from_profile(const Target &target,
                                          const HardwareProfile &hw,
                                          const TuningConfig &tuning) {
    HardwareModel model;
    model.raw_profile = hw;
    model.caps = derive_capabilities(target, hw, tuning);
    model.caps.compute_units = derive_compute_units(target, hw, model.caps, tuning.pruner);
    model.hierarchy = derive_execution_hierarchy(hw, model.caps);
    model.memory = derive_memory_tiers(target, hw, model.caps, tuning);
    model.costs = derive_costs(hw, model.caps.is_gpu, tuning);
    return model;
}

bool schedule_uses_profiler_incompatible_feature(const ScheduleTree &tree,
                                                 const HardwareCapabilities &caps) {
    const TargetDirectiveRegistry &reg = TargetDirectiveRegistry::instance();
    const TargetDirective sme_probe{TargetDirectiveKind::SMEStreaming, "", 0};
    for (const FuncScheduleSpec &fs : tree.funcs) {
        for (const TargetDirective &td : fs.target_directives) {
            if (reg.is_profiler_incompatible(td, caps)) {
                return true;
            }
        }
        for (const StageScheduleSpec &st : fs.stages) {
            if (!st.sme_streaming_var().empty() && reg.is_profiler_incompatible(sme_probe, caps)) {
                return true;
            }
            for (const TargetDirective &td : st.target_directives) {
                if (reg.is_profiler_incompatible(td, caps)) {
                    return true;
                }
            }
        }
    }
    return false;
}

int max_live_ssa_unroll(const FuncNode &node,
                        int stage_index,
                        const HardwareModel &hw_model,
                        double reg_utilization_cap) {
    const int avail_regs =
        hw_model.caps.is_gpu ?
            (std::max)(16, (std::min)(64, hw_model.hierarchy.registers_per_lane)) :
            (std::max)(8, hw_model.hierarchy.registers_per_lane);
    return max_live_ssa_unroll_for_regs(node, stage_index, avail_regs, reg_utilization_cap);
}

int compute_cpu_narrow_simd_mult(const FuncNode &node,
                                 const StageAnalysis *sa,
                                 int max_acc_regs,
                                 const GrammarConfig &gtune) {
    const int elem_bytes = (std::max)(1, widest_output_type(node).bytes());
    if (!gtune.enable_narrow_simd_widening || node.min_ast_elem_bytes < 1 ||
        node.min_ast_elem_bytes >= elem_bytes) {
        return 1;
    }
    int cap = (std::min)(gtune.max_vector_multiple, (std::max)(1, max_acc_regs));
    if (sa != nullptr) {
        int64_t const_rvar_prod = 1;
        for (const DimBound &rv : sa->rvars) {
            if (rv.is_constant && rv.extent_est >= 2 &&
                rv.extent_est <= gtune.small_rvar_unroll_product_cap) {
                const_rvar_prod = (std::min<int64_t>)(gtune.small_rvar_unroll_product_cap + 1,
                                                      const_rvar_prod * rv.extent_est);
            }
        }
        const bool heavy_unrolled_rvar =
            sa->has_pure_invariant_rvar_control || sa->rvar_mux_branch_factor >= 2 ||
            (const_rvar_prod > gtune.max_register_tile_dim &&
             const_rvar_prod <= gtune.small_rvar_unroll_product_cap);
        if (heavy_unrolled_rvar) {
            // Each widened vector promoted to 32-bit intermediate arithmetic consumes
            // `promo_regs = max(1, 4 / elem_bytes)` vector registers per live SSA value.
            // Keep at least `tuple_elems + 3` promoted SSA values (accumulator, inputs, and
            // blend/predicate) within `max_acc_regs` so 16-reg AVX2 avoids spilling while
            // 32-reg NEON/AVX-512 retains full widening.
            const int promo_regs = (std::max)(1, 4 / elem_bytes);
            const int min_live_values = (std::max)(4, node.num_tuple_elements + 3);
            const int reg_budget_mult = (std::max)(1, max_acc_regs / (min_live_values * promo_regs));
            cap = (std::min)(cap, reg_budget_mult);
        }
    }
    return clamp_int(elem_bytes / node.min_ast_elem_bytes, 1, cap);
}

int compute_coalesced_vector_load_lanes(const FuncNode &node,
                                        const HardwareModel &hw_model,
                                        int64_t dim0_extent,
                                        int threads_x) {
    const int elem_bytes = (std::max)(1, widest_output_type(node).bytes());
    int raw_lanes = 1;
    if (hw_model.caps.is_gpu) {
        if (hw_model.raw_profile.gpu.max_vector_load_bytes <= 0 &&
            hw_model.hierarchy.max_coalesced_load_bytes <= 0) {
            return 1;
        }
        const int load_bytes = hw_model.raw_profile.gpu.max_vector_load_bytes <= 0 ?
                                   0 :
                                   hw_model.hierarchy.max_coalesced_load_bytes;
        if (load_bytes <= 0) {
            return 1;
        }
        raw_lanes = load_bytes / elem_bytes;
        if (hw_model.raw_profile.gpu.max_vector_lanes > 0) {
            raw_lanes = (std::min)(raw_lanes, hw_model.raw_profile.gpu.max_vector_lanes);
        }
        raw_lanes = (std::min)(raw_lanes, hw_model.caps.max_shader_vector_lanes);
    } else {
        raw_lanes = (std::min)(64, hw_model.hierarchy.natural_lanes_for_bytes(elem_bytes));
    }
    int pow2_lanes = 1;
    while (pow2_lanes * 2 <= raw_lanes) {
        pow2_lanes *= 2;
    }
    const int eff_tx = (std::max)(1, threads_x);
    while (pow2_lanes > 1 && dim0_extent < static_cast<int64_t>(eff_tx) * pow2_lanes) {
        pow2_lanes /= 2;
    }
    return pow2_lanes;
}

int compute_gpu_vector_load_lanes(const FuncNode &node,
                                  const Target &target,
                                  const HardwareProfile &hw,
                                  int64_t dim0_extent,
                                  int threads_x) {
    return compute_coalesced_vector_load_lanes(
        node, HardwareModel::from_profile(target, hw), dim0_extent, threads_x);
}

// Invariant 7 (Coprime Stride Padding: `gcd(RowStride, N_banks_or_sets) = 1`) — Stride Synthesizer.
// Approach: Synthesizes an `.align_storage(dim_0, modulus)` element stride that preserves vector
//   and cache-line alignment while breaking power-of-two stride aliasing across GPU shared-memory
//   banks or CPU L1D cache sets.
// Key Points:
//   - On GPU `GPUShared` / `GPUSharedAsync` 2D+ panels: rounds `box_extents[0]` up to quantum
//     `Q = max(base_align_elems, bank_bytes / sizeof(T))`; if bank stride `S_b = (E0 * sizeof(T)) / bank_bytes`
//     has `gcd(S_b, N_banks) >= 4 * max(1, (Q * sizeof(T)) / bank_bytes)`, pads by `+Q` when
//     fractional overhead `Q / E0 <= gtune.coprime_pad_max_overhead_ratio`.
//   - On CPU 2D+ tiles/rings: rounds `box_extents[0]` up to cache-line quantum `Q_cl = max(base_align_elems,
//     cache_line_bytes / sizeof(T))`; if byte stride `E0 * sizeof(T)` aliases L1D set stride
//     (`gcd(stride_bytes, l1d_set_stride_bytes) >= l1d_set_stride_bytes / 2`), pads by `+Q_cl`
//     (making row stride an odd number of cache lines, coprime to $2^k$ cache sets).
//   - Returns the alignment modulus in elements (`base_align_elems` when no padding is needed, or
//     `0` when no shared-memory bank padding is needed).
int compute_coprime_stride_modulus(const FuncNode &node,
                                   const std::vector<int64_t> &box_extents,
                                   MemoryTierId tier_id,
                                   int base_align_elems,
                                   const HardwareModel &hw_model,
                                   const GrammarConfig &gtune) {
    const int base_q = (std::max)(1, base_align_elems);
    if (tier_id == MemoryTierId::Register || tier_id == MemoryTierId::TileRegister) {
        return base_q;
    }
    const int elem_bytes = (std::max)(1, widest_output_type(node).bytes());
    const HardwareProfile &hw = hw_model.raw_profile;
    const MemoryTierSpec *tier = hw_model.memory.find_tier(tier_id);
    if (tier == nullptr && tier_id == MemoryTierId::GPUSharedAsync) {
        tier = hw_model.memory.find_tier(MemoryTierId::GPUShared);
    }
    const bool is_gpu_shared =
        tier_id == MemoryTierId::GPUShared || tier_id == MemoryTierId::GPUSharedAsync ||
        (tier != nullptr && (tier->halide_mem_type == MemoryType::GPUShared ||
                             tier->halide_mem_type == MemoryType::GPUSharedAsync));
    if (is_gpu_shared) {
        const int banks =
            (tier != nullptr && tier->num_banks_or_sets > 1) ?
                tier->num_banks_or_sets :
                (hw.gpu.shared_memory_banks > 0 ? hw.gpu.shared_memory_banks : 32);
        const int bank_bytes =
            (tier != nullptr && tier->line_or_bank_bytes > 0) ?
                tier->line_or_bank_bytes :
                (hw.gpu.shared_bank_width_bytes > 0 ? hw.gpu.shared_bank_width_bytes : 4);
        return compute_gpu_shared_coprime_modulus(
            elem_bytes, box_extents, base_q, banks, bank_bytes, gtune);
    }

    const MemoryTierSpec *l1_tier =
        (tier != nullptr && tier->num_banks_or_sets > 1) ?
            tier :
            hw_model.memory.find_tier(MemoryTierId::L1D);
    const int cl_bytes =
        (tier != nullptr && tier->line_or_bank_bytes > 0) ?
            tier->line_or_bank_bytes :
            ((l1_tier != nullptr && l1_tier->line_or_bank_bytes > 0) ?
                 l1_tier->line_or_bank_bytes :
                 (hw.cache_hierarchy.cache_line_bytes > 0 ? hw.cache_hierarchy.cache_line_bytes : 64));
    uint64_t set_stride =
        hw.cache_hierarchy.l1d_set_stride_bytes > 0 ? hw.cache_hierarchy.l1d_set_stride_bytes : 4096ULL;
    if (tier != nullptr && tier->num_banks_or_sets > 1) {
        set_stride = static_cast<uint64_t>(tier->num_banks_or_sets) * static_cast<uint64_t>(cl_bytes);
    } else if (l1_tier != nullptr && l1_tier->num_banks_or_sets > 1) {
        const int l1_line = l1_tier->line_or_bank_bytes > 0 ? l1_tier->line_or_bank_bytes : cl_bytes;
        set_stride = static_cast<uint64_t>(l1_tier->num_banks_or_sets) * static_cast<uint64_t>(l1_line);
    }
    return compute_cpu_cache_coprime_modulus(
        elem_bytes, box_extents, base_q, cl_bytes, set_stride, gtune);
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
