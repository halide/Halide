#ifndef HALIDE_PROFILE_GUIDED_ESTIMATES_ESTIMATES_H
#define HALIDE_PROFILE_GUIDED_ESTIMATES_ESTIMATES_H

// Analytical per-Func and whole-schedule estimates computed once per `ScheduleTree` and shared
// across all tactics, pruning diagnostics, and schedule explanations:
//   - Occupancy (GPU SM active-thread occupancy & concurrent CTAs/SM; CPU thread utilization)
//   - Efficiency (wave quantization, spatial tile/tail, work/halo, memory coalescing, combined)
//   - Arithmetic Intensity & Roofline balance (`ops / byte` vs hardware `ridge_point`)
//   - Cache / Shared-memory reuse factor (`consumer_reads / producer_writes`)
//   - Register pressure & spill risk (`est_live_regs / available_regs`)
//   - Halo / recompute inflation (`computed_points / unique_points`)
//   - Compile cost proxy (`inlined_ast_ops * unroll_product * num_stages`)

#include "analysis/Analyzer.h"
#include "analysis/ProxyTrace.h"
#include "estimates/CostAlgebra.h"
#include "hardware/Model.h"
#include "runner/Runner.h"
#include "schedule/Schedule.h"
#include "schedule/Simulation.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct FuncEstimate {
    // Topological index of this Func in `FuncGraphInfo::nodes` (-1 if uninitialized).
    int func_idx = -1;
    // Topological index of the enclosing `ComputeRoot` host Func (equal to `func_idx` if root).
    int root_host_idx = -1;
    // False when the Func is `ComputeInline` (no buffer allocation or standalone loop nest).
    bool realized = false;

    // Footprint & parallelism
    uint64_t tile_x = 1;           // Effective tile width in elements along dim 0 (x).
    uint64_t tile_y = 1;           // Effective tile height in elements along dim 1 (y).
    uint64_t alloc_bytes = 0;      // Estimated buffer allocation size in bytes at the store site.
    uint64_t active_l1_bytes = 0;  // Active working-set bytes resident in L1D / GPUShared per tile.
    uint64_t parallel_trips = 1;   // Total parallel tasks (CPU threads) or GPU threadblocks launched.

    // Occupancy
    // GPU threads per cooperative thread array (CTA = CUDA block / Metal threadgroup); 1 on CPU.
    int cta_threads = 1;
    // Total GPU shared / threadgroup memory (bytes) consumed by one CTA of this root kernel.
    uint64_t cta_shared_bytes = 0;
    // Estimated live vector/scalar registers required per thread (SSA values * unroll product).
    int est_live_regs = 0;
    // Concurrent CTAs resident per GPU compute unit / SM bounded by threads, shared mem, and regs; 1 on CPU.
    int blocks_per_sm = 1;
    // Fraction of hardware thread capacity filled in [0, 1]: active GPU threads / max_threads_per_sm,
    // or min(1, parallel_trips / effective_threads) on CPU.
    double occupancy = 1.0;

    // Execution efficiency components, each in (0, 1]
    // Wave-tail utilization: trips / (ceil(trips / par_units) * par_units), where `par_units` is
    // `compute_units * blocks_per_sm` on GPU or `effective_threads` on CPU.
    double parallel_efficiency = 1.0;
    // Spatial tile-divisor utilization: (ext_x / ceil_mult(ext_x, tile_x)) * (ext_y / ceil_mult(ext_y, tile_y)).
    double tile_efficiency = 1.0;
    // Useful-work fraction `1 / halo_inflation`, penalizing redundant recomputation of overlapping halos.
    double work_efficiency = 1.0;
    // Memory-access coalescing efficiency (1.0 for contiguous unit-stride; < 1 for transposed/gather/strided).
    double coalescing_efficiency = 1.0;
    // Product `parallel_efficiency * tile_efficiency * work_efficiency * coalescing_efficiency`.
    double combined_efficiency = 1.0;

    // Intensity, reuse, register pressure, recompute, compile cost
    // Effective ALU operations per byte of memory traffic for this Func.
    double arithmetic_intensity = 0.0;
    // Ratio `arithmetic_intensity / hw.ridge_point_flops_per_byte` (< 1 memory-bound, >= 1 compute-bound).
    double ridge_ratio = 0.0;
    // Convenience flag equal to `ridge_ratio < 1.0`.
    bool is_memory_bound = false;
    // Producer data reuse: total outgoing consumer call sites reading each produced element (>= 1.0).
    double reuse_factor = 1.0;
    // Ratio `est_live_regs / available_regs` (values > 1.0 indicate likely register spilling).
    double register_pressure = 0.0;
    // Recompute inflation factor `computed_points / unique_points` (>= 1.0; 1.0 means zero redundant work).
    double halo_inflation = 1.0;
    // Proxy for LLVM / device shader compile complexity (`stage_ast_ops * unroll_factor * num_stages`).
    double compile_cost = 0.0;
    // Estimated stage latency in nanoseconds (uses measured `FuncProfileMetrics::time_ns` when available).
    double est_ns = 0.0;
    // Unified physical work, memory-tier traffic, and decomposed Roofline latency terms (`CostAlgebra`).
    StageCostTerms cost_terms;
};

struct ScheduleEstimate {
    std::vector<FuncEstimate> funcs;    // Per-Func estimates indexed by `FuncNode::topo_index`.
    ScheduleSimulation simulation;      // Cached loop, box-footprint, and liveness simulation for `tree`.
    double total_est_ns = 0.0;          // Sum of `est_ns` across realized Funcs in scope.
    double avg_occupancy = 1.0;         // Latency-weighted mean occupancy across realized root Funcs.
    double avg_efficiency = 1.0;        // Latency-weighted mean `combined_efficiency` across realized root Funcs.
    double total_compile_cost = 0.0;    // Sum of `compile_cost` across realized Funcs in scope.
    std::vector<int> bottleneck_order;  // Realized Func indices sorted descending by `est_ns`.

    const FuncEstimate *find(int func_idx) const {
        if (func_idx < 0 || static_cast<size_t>(func_idx) >= funcs.size()) {
            return nullptr;
        }
        return &funcs[static_cast<size_t>(func_idx)];
    }
};

// Computes a read-only `ScheduleEstimate` snapshot for `tree` (optionally scoped to `subgraph_id`,
// or `-1` for the whole pipeline, and enriched with measured `telemetry` when available).
ScheduleEstimate estimate_schedule(
    const FuncGraphInfo &dag,
    const TraceReport *trace,
    const ScheduleTree &tree,
    const HardwareModel &hw_model,
    const TuningConfig &tuning,
    int subgraph_id = -1,
    const std::map<std::string, FuncProfileMetrics> *telemetry = nullptr);

// Shared analytical budget, buffer-size, and cost estimators used across tactics & proposals.
uint64_t tier_budget_bytes(const HardwareModel &hw_model, const TuningConfig &tuning, MemoryTierId tier);
uint64_t shared_merge_budget(uint64_t shared_bytes);
double effective_root_buffer_bytes(const FuncNode &node, const FuncScheduleSpec &spec);
double root_materialization_ns(const HardwareModel &hw_model, int64_t bytes);
double estimate_func_alu_per_byte(const FuncNode &node, const FuncProfileMetrics &metrics);
uint64_t estimate_clone_footprint_bytes(const FuncGraphInfo &dag,
                                        const TraceReport *trace,
                                        const FuncNode &pnode,
                                        const FuncNode &hnode,
                                        const FuncScheduleSpec &hspec,
                                        const std::string &store_var,
                                        const std::string &comp_var);
std::pair<int, int> choose_balanced_tile_grid(int target_tasks,
                                              int64_t w,
                                              int64_t h,
                                              int64_t min_tile_x);

// Appends hardware-level stage diagnostic notes (narrow SIMD width, partial warp threadgroups,
// under-parallelized CPU root tasks) for `Explainer` from `HardwareModel` capabilities.
void diagnose_stage_hardware_checks(const FuncNode &node,
                                    const FuncScheduleSpec &spec,
                                    size_t stage_pos,
                                    bool at_root,
                                    const HardwareModel &hw_model,
                                    std::vector<std::string> &checks_out);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_ESTIMATES_ESTIMATES_H
