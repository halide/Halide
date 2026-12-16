#ifndef HALIDE_PROFILE_GUIDED_CONFIG_H
#define HALIDE_PROFILE_GUIDED_CONFIG_H

#include "HalidePlugin.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Halide scheduling directives that PGAS may emit. Each name matches the exact `Func` / `Stage`
// C++ method emitted in `.schedule.h` so tests can verify completeness against `Emitter`.
enum class ScheduleDirective : uint8_t {
    // Placement
    ComputeRoot = 0,
    ComputeInline = 1,
    ComputeAt = 2,
    StoreAt = 3,
    StoreRoot = 4,
    // Loop transforms & bindings
    Split = 5,
    Fuse = 6,
    Reorder = 7,
    Vectorize = 8,
    Parallel = 9,
    Unroll = 10,
    GPUBlocks = 11,
    GPUThreads = 12,
    GPULanes = 13,
    // Storage & memory
    StoreIn = 14,
    ReorderStorage = 15,
    AlignStorage = 16,
    BoundExtent = 17,
    FoldStorage = 18,
    HoistStorage = 19,
    // Staging & reductions
    In = 20,
    CloneIn = 21,
    RFactor = 22,
    Atomic = 23,
    AllowRaceConditions = 24,
    ComputeWith = 25,
    // Latency hiding & codegen
    Async = 26,
    Prefetch = 27,
    Specialize = 28,
    NeverPartitionAll = 29,
    // Target-specific
    SMEStreaming = 30,
    GPUMaxRegisters = 31,
    SplitStorage = 32,
    Count = 33,
};

struct DirectiveNameEntry {
    ScheduleDirective value;
    const char *name;
};

inline constexpr DirectiveNameEntry kScheduleDirectiveNames[] = {
    {ScheduleDirective::ComputeRoot, "compute_root"},
    {ScheduleDirective::ComputeInline, "compute_inline"},
    {ScheduleDirective::ComputeAt, "compute_at"},
    {ScheduleDirective::StoreAt, "store_at"},
    {ScheduleDirective::StoreRoot, "store_root"},
    {ScheduleDirective::Split, "split"},
    {ScheduleDirective::Fuse, "fuse"},
    {ScheduleDirective::Reorder, "reorder"},
    {ScheduleDirective::Vectorize, "vectorize"},
    {ScheduleDirective::Parallel, "parallel"},
    {ScheduleDirective::Unroll, "unroll"},
    {ScheduleDirective::GPUBlocks, "gpu_blocks"},
    {ScheduleDirective::GPUThreads, "gpu_threads"},
    {ScheduleDirective::GPULanes, "gpu_lanes"},
    {ScheduleDirective::StoreIn, "store_in"},
    {ScheduleDirective::ReorderStorage, "reorder_storage"},
    {ScheduleDirective::AlignStorage, "align_storage"},
    {ScheduleDirective::BoundExtent, "bound_extent"},
    {ScheduleDirective::FoldStorage, "fold_storage"},
    {ScheduleDirective::HoistStorage, "hoist_storage"},
    {ScheduleDirective::In, "in"},
    {ScheduleDirective::CloneIn, "clone_in"},
    {ScheduleDirective::RFactor, "rfactor"},
    {ScheduleDirective::Atomic, "atomic"},
    {ScheduleDirective::AllowRaceConditions, "allow_race_conditions"},
    {ScheduleDirective::ComputeWith, "compute_with"},
    {ScheduleDirective::Async, "async"},
    {ScheduleDirective::Prefetch, "prefetch"},
    {ScheduleDirective::Specialize, "specialize"},
    {ScheduleDirective::NeverPartitionAll, "never_partition_all"},
    {ScheduleDirective::SMEStreaming, "sme_streaming"},
    {ScheduleDirective::GPUMaxRegisters, "gpu_max_registers"},
    {ScheduleDirective::SplitStorage, "split_storage"},
};

static_assert(sizeof(kScheduleDirectiveNames) / sizeof(kScheduleDirectiveNames[0]) ==
                  static_cast<size_t>(ScheduleDirective::Count),
              "kScheduleDirectiveNames must list every ScheduleDirective");

inline constexpr uint64_t directive_bit(ScheduleDirective d) {
    return uint64_t{1} << static_cast<unsigned>(d);
}

inline constexpr uint64_t kAllDirectivesMask =
    (uint64_t{1} << static_cast<unsigned>(ScheduleDirective::Count)) - 1ULL;

std::optional<ScheduleDirective> parse_schedule_directive_name(const std::string &name);
uint64_t resolve_allowed_directives_mask(const std::vector<std::string> &allowed);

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
    uint64_t max_proxy_trace_events = 5000000ULL;
    int max_fused_gpu_octaves = 2;
    int gpu_split_min_members = 18;
    int gpu_split_passes = 2;
    int contraction_partition_min_stages = 3;
    int max_contraction_epilogue_hops = 6;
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
    double l2_smt_sharer_factor = 1.0;

    // Reduction RVar fusion, variance commutation & 2D/3D register-blocked micro-kernel bounds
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
    bool specialize_estimate_equality = false;
    bool specialize_unit_dim0_divisor = true;
    int max_param_guards = 6;
    uint64_t large_gpu_table_inline_bytes = 67108864ULL;
    int clone_in_max_consumers = 4;
    double coprime_pad_max_overhead_ratio = 0.25;

    // Physical dispatch/stack/workgroup & GPU occupancy/staging boundaries
    int stack_alloc_max_bytes = 12288;
    double stack_thread_fraction = 0.0625;
    int min_parallel_work_ops = 16384;
    double gpu_shared_utilization_cap = 0.75;
    int portable_gpu_max_workgroup = 256;
    int gpu_thread_local_max_bytes = 256;
    double gpu_min_blocks_per_sm = 2.0;
    double non_divisible_channel_penalty = 0.95;

    // Extensions 1-4: Reuse-matrix axis, two-level staging, narrow SIMD, software pipelining & occupancy
    bool enable_reuse_matrix_axis = true;
    bool enable_two_level_in_staging = true;
    bool enable_narrow_simd_widening = true;
    bool enable_cpu_async = true;
    bool enable_gpu_shared_async = true;
    int cpu_prefetch_offset = 2;
    std::vector<int> gpu_max_registers_candidates = {32, 48, 64, 96, 128};
    // Allowed Halide scheduling directives: `{"all"}` permits every directive; otherwise
    // restricts synthesized and emitted schedules to the listed directive names.
    std::vector<std::string> allowed_directives = {"all"};
};

// Returns true when all directives are permitted (fast path for default config).
inline bool is_all_directives_allowed(const GrammarConfig &gtune) {
    if (gtune.allowed_directives.size() == 1 && gtune.allowed_directives[0] == "all") {
        return true;
    }
    return resolve_allowed_directives_mask(gtune.allowed_directives) == kAllDirectivesMask;
}

// Returns true when `d` is permitted by `gtune.allowed_directives`.
inline bool is_directive_allowed(const GrammarConfig &gtune, ScheduleDirective d) {
    if (gtune.allowed_directives.size() == 1 && gtune.allowed_directives[0] == "all") {
        return true;
    }
    return (resolve_allowed_directives_mask(gtune.allowed_directives) & directive_bit(d)) != 0;
}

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

    // Sustained compute & cache bandwidth model ratios shared across HardwareModel/Fusion/Recompute
    double gpu_sustained_peak_fraction = 0.35;
    double cpu_sustained_peak_fraction = 0.40;
    double slc_over_dram_bw = 2.5;
    double l2_over_dram_bw = 6.0;
    double l1_over_dram_bw = 14.0;
    double slc_utilization_cap = 0.85;

    // HardwareModel compute-unit throughput multipliers (relative to profile peak FP32 rate)
    double scalar_peak_fraction = 0.05;
    double dot_product_peak_mult = 4.0;
    double sme_streaming_peak_mult = 1.5;
    double amx_peak_mult = 8.0;
    double wmma_peak_mult = 4.0;
    double metal_simdgroup_matrix_peak_mult = 2.0;

    // HardwareModel fallback tier capacities when a hardware profile leaves a field at 0
    uint64_t default_l1d_bytes = 32768;
    uint64_t default_l2_bytes = 1048576;
    uint64_t default_thread_stack_bytes = 1048576;
    uint64_t default_gpu_shared_bytes = 32768;
    uint64_t tile_register_bytes = 8192;

    // Archetype classification thresholds for diversity-preserving candidate selection
    int multi_kernel_shared_min_buffers = 2;
    int reg_unroll_archetype_small = 4;
    int reg_unroll_archetype_large = 8;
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

    // Screening windows, Phase 4 budget reserves, and candidate batch caps
    double screen_timing_min_sec = 0.03;
    double screen_gpu_timing_min_sec = 0.08;
    double phase4_reserve_fraction = 0.25;
    double phase4_reserve_min_sec = 3.5;
    double phase4_reserve_max_fraction = 0.35;
    double specialize_min_speedup = 1.03;
    int small_dag_screen_cap = 12;
    int screen_cap = 8;
    int isolated_candidates_per_subgraph = 8;
    int max_isolated_subgraphs = 5;
    int contraction_max_isolated_subgraphs = 16;
    int crossover_ranks = 4;
    int max_crossovers = 6;
    double verification_compile_budget_mult = 4.0;

    // Extension 5: Parallel candidate compilation & isolated subgraph micro-evaluation
    // Concurrent candidate compiles; 0 = auto (GPU targets: half the physical cores, CPU targets:
    // a quarter). Never more than half the physical cores.
    int parallel_compile_workers = 0;
    bool enable_isolated_subgraph_eval = true;
    int isolated_subgraph_min_func_graph_nodes = 24;
    // Number of back-to-back async GPU launches per device sync when timing short isolated
    // subgraphs, amortizing per-command-buffer sync overhead so kernel compute differences remain
    // visible. Whole-pipeline timing always uses 1 to stay identical to RunGen.
    int gpu_isolated_sync_batch = 8;
    double gpu_isolated_sync_batch_max_sec = 0.002;
};

// Move-ordering priorities for Phase 2 seeding and Phase 4 group-merge passes.
// `propose_legal_moves` sorts ascending by priority, so more negative values are tried first.
struct TacticsConfig {
    double slice_pyramid_hoist_priority = -5e5;
    double invert_broadcast_priority = -4e5;
    double matrix_tile_priority = -4e5;
    double gather_split_cone_priority = -2e5;
    double scatter_privatization_priority = -1.5e5;
    double gather_inline_priority = -1e5;
    double sme_streaming_priority = -1e5;
    double soft_cut_inline_priority = -1e5;
    double soft_cut_clone_priority = -8e4;
    double sibling_fusion_priority = -2e4;
    double guard_synthesis_priority = -1.5e4;
    double local_rewrite_priority = -1e4;

    // Phase 4 group-merge / neighborhood bounds
    int max_merge_producers = 8;
    int max_lca_outward_steps = 3;
    int max_lca_inward_steps = 2;
    int max_tile_x_factor = 1024;
    int max_tile_y_factor = 256;
    int shared_merge_block_x = 32;
    int shared_merge_block_y = 8;
    double inline_savings_share = 0.5;
    double tile_savings_share = 0.8;
    int min_sliding_span_y = 2;
    int max_sliding_span_y = 16;
    int max_sliding_fold = 64;
    int clone_block_x = 16;
    int clone_block_y = 8;
    int min_gpu_threads_per_block = 64;
    double soft_cut_clone_roofline_scale = 0.25;
    double soft_cut_inline_roofline_scale = 0.1;

    // Fallback tier capacities (used only when HardwareModel has no explicit tier entry)
    uint64_t fallback_l1d_budget_bytes = 24576;
    uint64_t fallback_l2_budget_bytes = 524288;
    uint64_t fallback_stack_budget_bytes = 16384;
    uint64_t fallback_gpu_shared_budget_bytes = 24576;

    // Phase 2 canonical seeding & tactical beam-search bounds
    int cpu_seed_strip_samples = 5;
    int cpu_wave_tasks_per_thread = 4;
    int cpu_guard_max_subgraphs = 2;
    int cpu_guard_max_nodes = 10;
    int beam_max_depth = 2;
    int beam_min_width = 12;
    int beam_max_width = 16;
    int beam_min_expansions = 64;
    int beam_max_expansions = 160;
    double beam_depth0_share = 0.65;
    int beam_large_dag_nodes = 64;
    int beam_depth1_rounds_per_tactic = 12;
    int beam_depth2_rounds_per_tactic = 2;

    // Tactic-level caps & structural thresholds
    int gpu_inline_small_alu_ops = 16;
    int shared_hub_min_consumers = 3;
    int non_inlined_lattice_max_nodes = 8;
    int max_register_bound_extent = 16;
    int rvar_slice_max_producers = 6;
    int rvar_slice_max_bound_extent = 128;
    int external_gather_max_producers = 4;
    int external_gather_min_upsample_factor = 4;
    int accumulator_blocking_max_cpu_shapes = 4;
    int accumulator_blocking_max_gpu_shapes = 2;
    int contraction_min_rvar_extent = 16;
    int multi_consumer_stencil_min_area = 3;
    int multi_consumer_stencil_inline_max_alu = 3;
    int chain_staging_min_edges = 4;
    int chain_staging_min_stencil_area = 9;
    int chain_staging_coarsen_factor = 2;
    int inline_max_realized_siblings = 4;
    int pyramid_hoist_vec_mult = 2;
    int pyramid_hoist_unroll_y = 2;
    int pyramid_graft_max_seeds = 2;
};

struct TuningConfig {
    FuncGraphConfig func_graph;
    GrammarConfig grammar;
    PrunerConfig pruner;
    SearchConfig search;
    TacticsConfig tactics;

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

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_CONFIG_H
