#ifndef HALIDE_PROFILE_GUIDED_CONFIG_H
#define HALIDE_PROFILE_GUIDED_CONFIG_H

#include "HalidePlugin.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct FuncGraphConfig {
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

struct GrammarConfig {
    // Compiler AST tractability & inlining bounds
    int max_inlined_ast_ops = 64;
    int inline_small_alu_ops = 8;
    int inline_max_fanout = 2;
    double sparse_inline_max_work_ratio = 1.0;

    // Algebraic split, cache-segment & recomputation bounds
    int max_vector_multiple = 8;
    int max_splits_per_axis = 6;
    double parallel_deficit_core_mult = 2.0;
    // Cache capacity fractions shared by tiling/placement and the Pruner's capacity checks.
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
    // Fraction of vector registers available to accumulators and unrolled live values (also
    // the Pruner's register unroll cap).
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

struct PrunerConfig {
    // Hard physical hardware capacity & live-SSA register feasibility bounds
    // L1D/L2/register unroll caps live in GrammarConfig (l1d_budget_fraction, ...).
    double tlb_utilization_cap = 0.80;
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

    // Roofline DRAM & contraction reload model parameters
    uint64_t max_external_input_to_output_ratio = 16;
    double max_orthogonal_operand_blocks = 64.0;
    double async_staging_overlap_discount = 0.90;
    double single_operand_staging_penalty = 1.35;
    double unstaged_operand_reload_factor = 4.0;
    uint64_t default_contraction_trips = 16;
    double max_dispatched_tasks = 512.0;
};

enum class SurrogateMode {
    LinearNNLS = 0,    // Additive Roofline-regularized NNLS with w_i = 1/y_i^2 & D = diag(beta_0^{-1})
    RooflineMax = 1,   // Piecewise-linear max(ALU, L1, L2, DRAM) + sync + gather bottleneck surrogate
    PairwiseRank = 2,  // Within-Func pairwise squared-hinge ranking refinement
    Hybrid = 3,        // RooflineMax + PairwiseRank + per-stage 4D Matern-5/2 GP (Expected Improvement)
};

struct SearchConfig {
    int profiler_sleep_us = 200;
    double llc_scrub_multiplier = 1.5;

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
    FuncGraphConfig func_graph;
    GrammarConfig grammar;
    PrunerConfig pruner;
    SearchConfig search;

    // Loads tuning overrides from a JSON file (partial overrides supported; unspecified
    // fields keep their defaults).
    static TuningConfig load_from_json_file(const std::string &path);

    // Parses tuning overrides from a JSON string.
    static TuningConfig parse_json(const std::string &json_str);

    // Serializes the complete resolved configuration to canonical JSON.
    std::string to_json() const;
};

enum class SandboxMode {
    Worker,
    InProcess,
};

enum class ScheduleMode {
    Auto = 0,      // Detect unscheduled -> Full, partially scheduled -> Partial, fully scheduled -> Refine
    Full = 1,      // Ignore/reset existing schedule state and synthesize from scratch
    Partial = 2,   // Lock user-scheduled stages as anchors; span unlocked stages
    Refine = 3,    // Monotonic recursive refinement: profile lifted seed, freeze cold stages, refine hot stages
    Retarget = 4,  // Lock placement skeleton; re-synthesize hardware-specific split/vector/unroll factors
};

struct Options {
    ScheduleMode schedule_mode = ScheduleMode::Auto;
    std::string hw_profile_path;
    std::string config_path;
    std::string schedule_in_path;
    std::string schedule_out_path;
    std::string report_out_path;
    TuningConfig tuning;
    double budget_sec = 60.0;
    int profile_runs = 5;
    int warmup_runs = 2;
    int num_candidates = 24;
    std::string input_spec;
    SandboxMode sandbox_mode = SandboxMode::Worker;
    std::string exec_hook;
    std::string cache_dir;
    bool strict_determinism = false;
    uint64_t seed = 1337;
    uint64_t memory_limit_bytes = 0;
    std::string worker_path;
    // Screening strips `.specialize()` fast paths on GPU and >= 10-stage CPU pipelines to halve
    // compile time; the final confirmation measurement sets this so the emitted code is what runs.
    bool compile_specializations = false;
    // Annotate the emitted schedule with a comment per Func explaining its directives
    // (`ScheduleExplainer`), and the ScheduleTree JSON / decision report with the same text.
    bool explain = true;
    // Diagnostic experiment run instead of searching: "group_additivity" (spike G1 on the
    // `schedule_in` tree, see `GroupEval.h`), "time" (whole-pipeline time of the `schedule_in`
    // tree) or "work" (schedule-independent work and I/O bytes, see `WorkModel.h`), with its
    // variant and round counts and JSON output.
    std::string experiment;
    int experiment_variants = 0;
    int experiment_rounds = 3;
    std::string experiment_out;

    static Options parse(const AutoschedulerParams &params);
    std::string canonical_cache_string() const;
};

class BudgetTimer {
    std::chrono::steady_clock::time_point start_time_;
    double budget_sec_;

public:
    explicit BudgetTimer(double budget_sec)
        : start_time_(std::chrono::steady_clock::now()),
          budget_sec_(budget_sec) {
    }

    double elapsed_sec() const {
        auto now = std::chrono::steady_clock::now();
        return std::chrono::duration<double>(now - start_time_).count();
    }

    double remaining_sec() const {
        double rem = budget_sec_ - elapsed_sec();
        return rem > 0.0 ? rem : 0.0;
    }

    bool expired(double reserve_sec = 0.0) const {
        return elapsed_sec() + reserve_sec >= budget_sec_;
    }
};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_CONFIG_H
