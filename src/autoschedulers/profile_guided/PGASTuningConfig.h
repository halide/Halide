#ifndef HALIDE_PGAS_TUNING_CONFIG_H
#define HALIDE_PGAS_TUNING_CONFIG_H

#include "HalidePlugin.h"

#include <cstdint>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

struct DAGTuningConfig {
    int default_spatial_extent = 1024;
    int multiscale_min_pyramid_depth = 3;
    int multiscale_min_cut_bytes = 16384;
    int tiny_invariant_table_max_points = 256;
    int large_dag_node_threshold = 50;
    int shared_helper_inline_max_ops = 20;
};

struct GrammarTuningConfig {
    // Compiler AST tractability bound (prevents exponential LLVM compile time on chained inlining)
    int max_inlined_ast_ops = 64;
    int max_vector_multiple = 8;
    int max_splits_per_axis = 6;
    double parallel_deficit_core_mult = 2.0;

    // Physical dispatch/stack/workgroup boundaries
    int stack_alloc_max_bytes = 12288;
    int min_parallel_work_ops = 16384;
    double gpu_shared_utilization_cap = 0.75;
    int portable_gpu_max_workgroup = 256;
};

struct PrunerTuningConfig {
    // Hard physical hardware capacity & live-SSA register feasibility bounds
    double l1d_utilization_cap = 0.75;
    double l2_utilization_cap = 0.85;
    double l2_smt_contention_factor = 1.25;
    double tlb_utilization_cap = 0.80;
    double register_unroll_utilization_cap = 0.75;
    double register_total_utilization_cap = 0.85;
    int max_rvar_unroll = 32;

    // Physical barrier / dispatch overhead constants for Roofline lower-bound accounting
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

struct SearchTuningConfig {
    int profiler_sleep_us = 200;
    double llc_scrub_multiplier = 1.5;

    double phase3_reserve_fraction = 0.35;
    double phase3_min_reserve_sec = 6.0;

    int skew_max_subgraphs = 6;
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

    double worker_per_cand_timeout_fraction = 0.55;
    double worker_per_cand_min_sec = 7.5;
    double worker_per_cand_max_sec = 12.0;
    double skip_equiv_min_remaining_sec = 2.5;
};

struct PGASTuningConfig {
    DAGTuningConfig dag;
    GrammarTuningConfig grammar;
    PrunerTuningConfig pruner;
    SearchTuningConfig search;

    // Loads tuning overrides from a JSON file (partial overrides supported; unspecified
    // fields keep their defaults).
    static PGASTuningConfig load_from_json_file(const std::string &path);

    // Parses tuning overrides from a JSON string.
    static PGASTuningConfig parse_json(const std::string &json_str);

    // Serializes the complete resolved configuration to canonical JSON.
    std::string to_json() const;
};

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PGAS_TUNING_CONFIG_H
