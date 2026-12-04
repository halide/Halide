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
    int input_wrapper_inline_max_ops = 16;
    int cpu_host_ast_op_cap = 48;
    int gpu_host_ast_op_cap = 72;
    int high_dim_host_ast_op_cap = 24;
    int baseline_inline_max_ops = 10;
    int conservative_inline_max_ops = 8;
    int balanced_inline_max_ops = 24;
    int aggressive_inline_max_ops = 28;

    int aggressive_stencil_hop_cap = 4;
    int aggressive_total_hop_cap = 6;
    int balanced_stencil_hop_cap = 7;
    int balanced_light_total_hop_cap = 12;
    int balanced_heavy_total_hop_cap = 6;
    int sliding_stencil_hop_cap = 8;
    int sliding_light_total_hop_cap = 15;
    int sliding_heavy_total_hop_cap = 7;
    int high_dim_stencil_hop_cap = 2;
    int high_dim_total_hop_cap = 3;

    int stack_alloc_max_bytes = 12288;
    int min_parallel_points = 4096;
    int min_parallel_work_ops = 16384;
    int wide_vec_max_alu_ops = 28;
    int vertical_unroll_min_alu_ops = 16;

    double gpu_shared_utilization_cap = 0.70;
    int portable_gpu_max_workgroup = 256;

    std::vector<int> cpu_strip_heights = {8, 16, 32, 64, 128};
    std::vector<int> checkpoint_spans = {8, 11, 16};
};

struct PrunerTuningConfig {
    double l1d_utilization_cap = 0.75;
    double l2_utilization_cap = 0.85;
    double l2_smt_contention_factor = 1.25;
    double tlb_utilization_cap = 0.80;
    double register_unroll_utilization_cap = 0.75;
    double register_total_utilization_cap = 0.85;
    int max_rvar_unroll = 27;

    double roofline_memory_bound_ridge_ratio = 0.25;
    double roofline_fusion_tolerance = 1.05;
    double fused_archetype_preference_ratio = 1.85;

    double cpu_parallel_barrier_ns = 25000.0;
    double cpu_per_task_dispatch_ns = 150.0;
    double gpu_kernel_launch_ns = 5000.0;
    uint64_t tiny_serial_table_max_points = 4096;
};

struct SearchTuningConfig {
    int profiler_sleep_us = 200;
    double llc_scrub_multiplier = 1.5;

    double phase3_reserve_fraction = 0.30;
    double phase3_min_reserve_sec = 2.0;

    int skew_max_subgraphs = 6;
    double skew_share_threshold = 0.05;
    double skew_ratio_threshold = 10.0;
    int skew_top_candidates = 4;

    double recompute_hoist_ratio = 1.5;
    double inward_fusion_max_growth = 1.25;
    double under_parallel_task_mult = 2.0;
    double under_parallel_thread_ratio = 0.75;

    double nnls_ridge_lambda = 1.0;
    int nnls_top_bottlenecks = 3;
    int nnls_max_neighbors = 8;

    double worker_per_cand_timeout_fraction = 0.70;
    double worker_per_cand_min_sec = 12.0;
    double worker_per_cand_max_sec = 20.0;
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
