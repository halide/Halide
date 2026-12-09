#ifndef HALIDE_PROFILE_GUIDED_TUNING_CONFIG_H
#define HALIDE_PROFILE_GUIDED_TUNING_CONFIG_H

#include "HalidePlugin.h"

#include <cstdint>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct FuncGraphTuningConfig {
    int default_spatial_extent = 1024;
    int default_channel_extent = 3;
    int default_batch_extent = 4;
    int default_high_dim_extent = 16;
    int small_let_unfold_max_nodes = 32;
    int value_bounds_max_func_graph_nodes = 48;
    int large_reduction_min_rdom_extent = 32;
    int multiscale_min_pyramid_depth = 3;
    int multiscale_min_cut_bytes = 16384;
    double multiscale_l2_fit_fraction = 0.50;
    int tiny_invariant_table_max_points = 256;
    int tiny_table_consumer_ratio = 16;
    int large_func_graph_node_threshold = 50;
    int shared_helper_inline_max_ops = 20;
    int max_phase_lcm_period = 16;
    double sublinear_probe_max_growth_ratio = 1.50;
};

struct GrammarTuningConfig {
    // Compiler AST tractability & inlining bounds
    int max_inlined_ast_ops = 64;
    int inline_small_alu_ops = 8;
    int inline_max_fanout = 2;
    double sparse_inline_max_work_ratio = 1.0;

    // Algebraic split, cache-segment & recomputation bounds
    int max_vector_multiple = 8;
    int max_splits_per_axis = 6;
    double parallel_deficit_core_mult = 2.0;
    double l1d_budget_fraction = 0.75;
    double l2_budget_fraction = 0.85;
    double l2_smt_sharer_factor = 1.25;
    double sliding_l1_segment_mult = 4.00;
    double apron_checkpoint_max_ratio = 2.5;
    int apron_checkpoint_min_points = 4096;
    int coarse_recompute_min_points = 1024;
    double coarse_recompute_multistage_ratio = 1.50;
    int coarse_recompute_heavy_alu_ops = 16;
    double coarse_recompute_heavy_ratio = 2.0;
    double coarse_recompute_max_ratio = 4.0;
    int gather_reorder_max_small_extent = 32;

    // Reduction RVar fusion, variance commutation & 2D/3D register-blocked micro-kernel bounds
    double rvar_fusion_max_recompute_ratio = 1.50;
    int rvar_stage_chunk_size = 16;
    double register_accum_utilization_cap = 0.75;
    int max_register_tile_dim = 8;
    int small_rvar_unroll_max_extent = 8;
    int small_rvar_unroll_product_cap = 36;
    int max_unrolled_rvar_ast_ops = 4096;

    // Specialization, multi-consumer cone splitting, coprime padding & edge staging bounds
    int specialize_max_const_extent = 4;
    int clone_in_max_consumers = 4;
    double clone_in_max_recompute_ratio = 2.0;
    double coprime_pad_max_overhead_ratio = 0.25;
    double clamp_stage_min_saved_ops_per_byte = 1.0;

    // Physical dispatch/stack/workgroup & GPU occupancy/staging boundaries
    int stack_alloc_max_bytes = 12288;
    double stack_thread_fraction = 0.0625;
    int min_parallel_work_ops = 16384;
    double gpu_shared_utilization_cap = 0.75;
    int portable_gpu_max_workgroup = 256;
    int gpu_thread_local_max_bytes = 256;
    double gpu_thread_local_max_recompute = 1.25;
    double gpu_min_blocks_per_sm = 2.0;
    double gpu_shared_stage_min_reuse = 2.0;

    // Extensions 1-4: Reuse-matrix axis, two-level staging, narrow SIMD, software pipelining & occupancy
    bool enable_reuse_matrix_axis = true;
    bool enable_two_level_in_staging = true;
    bool enable_narrow_simd_widening = true;
    bool enable_cpu_async = true;
    int max_async_producers_per_subgraph = 1;
    bool enable_gpu_shared_async = true;
    int cpu_prefetch_offset = 2;
    std::vector<int> gpu_max_registers_candidates = {32, 48, 64, 96, 128};
};

struct PrunerTuningConfig {
    // Hard physical hardware capacity & live-SSA register feasibility bounds
    double l1d_utilization_cap = 0.75;
    double l2_utilization_cap = 0.85;
    double l2_smt_contention_factor = 1.25;
    double tlb_utilization_cap = 0.80;
    double register_unroll_utilization_cap = 0.75;
    double register_total_utilization_cap = 0.85;
    int max_rvar_unroll = 64;
    uint64_t stack_hard_cap_bytes = 32768;

    // Physical Roofline throughput & dispatch overhead parameters
    double histogram_simd_penalty = 2.00;
    double strided_load_simd_penalty = 1.25;
    double cpu_parallel_barrier_ns = 25000.0;
    double cpu_per_task_dispatch_ns = 150.0;
    double gpu_kernel_launch_ns = 5000.0;
    uint64_t tiny_serial_table_max_points = 4096;
};

enum class SurrogateMode {
    LinearNNLS = 0,    // Additive Roofline-regularized NNLS with w_i = 1/y_i^2 & D = diag(beta_0^{-1})
    RooflineMax = 1,   // Piecewise-linear max(ALU, L1, L2, DRAM) + sync + gather bottleneck surrogate
    PairwiseRank = 2,  // Within-Func pairwise squared-hinge ranking refinement
    Hybrid = 3,        // RooflineMax + PairwiseRank + per-stage 4D Matern-5/2 GP (Expected Improvement)
};

enum class SearchEngine {
    Legacy = 0,  // Simultaneous subgraph tournament + surrogate-guided coordinate descent
    Groups = 1,  // Measurement-driven Group-and-Measure (isolated group timing, merging, per-edge moves)
};

struct SearchTuningConfig {
    SearchEngine engine = SearchEngine::Legacy;
    int profiler_sleep_us = 200;
    double llc_scrub_multiplier = 1.5;

    double phase3_reserve_fraction = 0.35;
    double phase3_min_reserve_sec = 6.0;

    int skew_max_subgraphs = 64;
    double skew_share_threshold = 0.05;
    double skew_ratio_threshold = 10.0;
    int skew_top_candidates = 4;

    // Counterexample-Guided Schedule Repair (CEGAR) anomaly thresholds
    double cegar_low_utilization_ratio = 0.50;
    double cegar_recompute_ratio = 1.50;
    double cegar_inward_max_growth = 1.25;
    double cegar_high_alu_per_byte = 8.0;
    double cegar_low_alu_per_byte = 1.0;

    // Online Surrogate Cost Model configuration
    SurrogateMode surrogate_mode = SurrogateMode::Hybrid;
    double nnls_ridge_lambda = 1.0;
    int nnls_top_bottlenecks = 3;
    int nnls_max_neighbors = 8;

    // Recursive refinement cold-stage freeze share (< 5% of total runtime)
    double refine_freeze_share = 0.05;
    int cegar_l2_subtile_factor = 16;
    uint64_t equiv_proxy_threshold_bytes = 67108864ULL;

    // Longest a compiled candidate may spend in warmup + timing before it is treated as hung.
    double worker_per_cand_max_sec = 16.0;
    // Minimum measurement time of the wall-clock benchmark loop (Halide::Tools::benchmark default).
    double timing_min_sec = 0.1;
    // GPU targets: GPU clocks ramp down during idle compile gaps and take longer than
    // `timing_min_sec` to recover, so shorter windows can measure the same schedule up to 5x slow.
    double gpu_timing_min_sec = 0.5;

    // Extension 5: Parallel candidate compilation & isolated subgraph micro-evaluation
    // Concurrent candidate compiles; 0 = auto (GPU targets: half the physical cores, CPU targets:
    // a quarter). Never more than half the physical cores.
    int parallel_compile_workers = 0;
    bool enable_isolated_subgraph_eval = true;
    int isolated_subgraph_min_func_graph_nodes = 24;
};

struct TuningConfig {
    FuncGraphTuningConfig func_graph;
    GrammarTuningConfig grammar;
    PrunerTuningConfig pruner;
    SearchTuningConfig search;

    // Loads tuning overrides from a JSON file (partial overrides supported; unspecified
    // fields keep their defaults).
    static TuningConfig load_from_json_file(const std::string &path);

    // Parses tuning overrides from a JSON string.
    static TuningConfig parse_json(const std::string &json_str);

    // Serializes the complete resolved configuration to canonical JSON.
    std::string to_json() const;
};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_TUNING_CONFIG_H
