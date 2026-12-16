#include "Config.h"

#include "ASLog.h"
#include "ParamParser.h"
#include "util/Json.h"

#include <cmath>
#include <fstream>
#include <sstream>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

constexpr const char *kLabel = "TuningConfig JSON";

// Parses a `search.surrogate_mode` JSON value into `SurrogateMode`, raising `user_error` on unknown strings.
SurrogateMode parse_surrogate_mode(const JsonValue &sm) {
    user_assert(sm.type == JsonType::String) << kLabel << ": 'search.surrogate_mode' must be a string\n";
    const std::string &sv = sm.str_val;
    if (sv == "nnls" || sv == "linear_nnls") {
        return SurrogateMode::LinearNNLS;
    }
    if (sv == "roofline_max") {
        return SurrogateMode::RooflineMax;
    }
    if (sv == "pairwise_rank") {
        return SurrogateMode::PairwiseRank;
    }
    if (sv == "hybrid") {
        return SurrogateMode::Hybrid;
    }
    user_error << kLabel << ": unknown search.surrogate_mode '" << sv
               << "' (expected 'nnls', 'roofline_max', 'pairwise_rank', or 'hybrid')\n";
    return SurrogateMode::Hybrid;
}

// Returns the canonical JSON string representation of `mode`.
const char *surrogate_mode_to_string(SurrogateMode mode) {
    switch (mode) {
    case SurrogateMode::LinearNNLS:
        return "nnls";
    case SurrogateMode::RooflineMax:
        return "roofline_max";
    case SurrogateMode::PairwiseRank:
        return "pairwise_rank";
    case SurrogateMode::Hybrid:
        return "hybrid";
    }
    return "hybrid";
}

// Validation rules attached to each field; they select the JSON reader in `FieldReader`.
struct Positive {};       // finite number > 0
struct NonNegative {};    // finite number >= 0
struct Finite {};         // any finite number (including negative priorities)
struct DirectiveList {};  // "all" or array of valid ScheduleDirective names
struct IntRange {
    int min_val;
    int max_val;
};

// Each visit() lists a section's fields in canonical order with their validation rule.
// The same list drives parsing (`FieldReader`) and serialization (`FieldWriter`).
template<typename V>
void visit(FuncGraphConfig &c, V &&v) {
    v("default_spatial_extent", c.default_spatial_extent, 1);
    v("default_channel_extent", c.default_channel_extent, 1);
    v("default_batch_extent", c.default_batch_extent, 1);
    v("default_high_dim_extent", c.default_high_dim_extent, 1);
    v("small_let_unfold_max_nodes", c.small_let_unfold_max_nodes, 1);
    v("value_bounds_max_func_graph_nodes", c.value_bounds_max_func_graph_nodes, 1);
    v("large_reduction_min_rdom_extent", c.large_reduction_min_rdom_extent, 1);
    v("multiscale_min_pyramid_depth", c.multiscale_min_pyramid_depth, 1);
    v("multiscale_min_cut_bytes", c.multiscale_min_cut_bytes, 0);
    v("multiscale_l2_fit_fraction", c.multiscale_l2_fit_fraction, NonNegative{});
    v("tiny_invariant_table_max_points", c.tiny_invariant_table_max_points, 0);
    v("tiny_table_consumer_ratio", c.tiny_table_consumer_ratio, 1);
    v("large_func_graph_node_threshold", c.large_func_graph_node_threshold, 1);
    v("shared_helper_inline_max_ops", c.shared_helper_inline_max_ops, 0);
    v("max_phase_lcm_period", c.max_phase_lcm_period, 1);
    v("sublinear_probe_max_growth_ratio", c.sublinear_probe_max_growth_ratio, Positive{});
    v("max_proxy_trace_events", c.max_proxy_trace_events, uint64_t{1000});
    v("max_fused_gpu_octaves", c.max_fused_gpu_octaves, 1);
    v("gpu_split_min_members", c.gpu_split_min_members, 2);
    v("gpu_split_passes", c.gpu_split_passes, 0);
    v("contraction_partition_min_stages", c.contraction_partition_min_stages, 1);
    v("max_contraction_epilogue_hops", c.max_contraction_epilogue_hops, 0);
}

template<typename V>
void visit(GrammarConfig &c, V &&v) {
    v("max_inlined_ast_ops", c.max_inlined_ast_ops, 1);
    v("inline_small_alu_ops", c.inline_small_alu_ops, 0);
    v("inline_max_fanout", c.inline_max_fanout, 1);
    v("sparse_inline_max_work_ratio", c.sparse_inline_max_work_ratio, NonNegative{});
    v("max_vector_multiple", c.max_vector_multiple, 1);
    v("max_splits_per_axis", c.max_splits_per_axis, 1);
    v("parallel_deficit_core_mult", c.parallel_deficit_core_mult, Positive{});
    v("l1d_budget_fraction", c.l1d_budget_fraction, Positive{});
    v("l2_budget_fraction", c.l2_budget_fraction, Positive{});
    v("l2_smt_sharer_factor", c.l2_smt_sharer_factor, Positive{});
    v("rvar_stage_chunk_size", c.rvar_stage_chunk_size, 2);
    v("register_accum_utilization_cap", c.register_accum_utilization_cap, Positive{});
    v("max_register_tile_dim", c.max_register_tile_dim, 1);
    v("small_rvar_unroll_max_extent", c.small_rvar_unroll_max_extent, 1);
    v("small_rvar_unroll_product_cap", c.small_rvar_unroll_product_cap, 1);
    v("max_unrolled_rvar_ast_ops", c.max_unrolled_rvar_ast_ops, 16);
    v("specialize_max_const_extent", c.specialize_max_const_extent, 0);
    v("specialize_estimate_equality", c.specialize_estimate_equality);
    v("specialize_unit_dim0_divisor", c.specialize_unit_dim0_divisor);
    v("max_param_guards", c.max_param_guards, 0);
    v("large_gpu_table_inline_bytes", c.large_gpu_table_inline_bytes, uint64_t{1024});
    v("clone_in_max_consumers", c.clone_in_max_consumers, 0);
    v("coprime_pad_max_overhead_ratio", c.coprime_pad_max_overhead_ratio, NonNegative{});
    v("stack_alloc_max_bytes", c.stack_alloc_max_bytes, 0);
    v("stack_thread_fraction", c.stack_thread_fraction, Positive{});
    v("min_parallel_work_ops", c.min_parallel_work_ops, 1);
    v("gpu_shared_utilization_cap", c.gpu_shared_utilization_cap, Positive{});
    v("portable_gpu_max_workgroup", c.portable_gpu_max_workgroup, 32);
    v("gpu_thread_local_max_bytes", c.gpu_thread_local_max_bytes, 16);
    v("gpu_min_blocks_per_sm", c.gpu_min_blocks_per_sm, Positive{});
    v("non_divisible_channel_penalty", c.non_divisible_channel_penalty, Positive{});
    v("enable_reuse_matrix_axis", c.enable_reuse_matrix_axis);
    v("enable_two_level_in_staging", c.enable_two_level_in_staging);
    v("enable_narrow_simd_widening", c.enable_narrow_simd_widening);
    v("enable_cpu_async", c.enable_cpu_async);
    v("enable_gpu_shared_async", c.enable_gpu_shared_async);
    v("cpu_prefetch_offset", c.cpu_prefetch_offset, 0);
    v("gpu_max_registers_candidates", c.gpu_max_registers_candidates, IntRange{16, 255});
    v("allowed_directives", c.allowed_directives, DirectiveList{});
}

template<typename V>
void visit(PrunerConfig &c, V &&v) {
    v("tlb_utilization_cap", c.tlb_utilization_cap, Positive{});
    v("register_total_utilization_cap", c.register_total_utilization_cap, Positive{});
    v("max_rvar_unroll", c.max_rvar_unroll, 1);
    v("stack_hard_cap_bytes", c.stack_hard_cap_bytes, uint64_t{1024});
    v("histogram_simd_penalty", c.histogram_simd_penalty, Positive{});
    v("strided_load_simd_penalty", c.strided_load_simd_penalty, Positive{});
    v("cpu_parallel_barrier_ns", c.cpu_parallel_barrier_ns, NonNegative{});
    v("cpu_per_task_dispatch_ns", c.cpu_per_task_dispatch_ns, NonNegative{});
    v("gpu_kernel_launch_ns", c.gpu_kernel_launch_ns, NonNegative{});
    v("tiny_serial_table_max_points", c.tiny_serial_table_max_points, uint64_t{0});
    v("max_external_input_to_output_ratio", c.max_external_input_to_output_ratio, uint64_t{1});
    v("max_orthogonal_operand_blocks", c.max_orthogonal_operand_blocks, Positive{});
    v("async_staging_overlap_discount", c.async_staging_overlap_discount, Positive{});
    v("single_operand_staging_penalty", c.single_operand_staging_penalty, Positive{});
    v("unstaged_operand_reload_factor", c.unstaged_operand_reload_factor, Positive{});
    v("default_contraction_trips", c.default_contraction_trips, uint64_t{1});
    v("max_dispatched_tasks", c.max_dispatched_tasks, Positive{});
    v("gpu_sustained_peak_fraction", c.gpu_sustained_peak_fraction, Positive{});
    v("cpu_sustained_peak_fraction", c.cpu_sustained_peak_fraction, Positive{});
    v("slc_over_dram_bw", c.slc_over_dram_bw, Positive{});
    v("l2_over_dram_bw", c.l2_over_dram_bw, Positive{});
    v("l1_over_dram_bw", c.l1_over_dram_bw, Positive{});
    v("slc_utilization_cap", c.slc_utilization_cap, Positive{});
    v("scalar_peak_fraction", c.scalar_peak_fraction, Positive{});
    v("dot_product_peak_mult", c.dot_product_peak_mult, Positive{});
    v("sme_streaming_peak_mult", c.sme_streaming_peak_mult, Positive{});
    v("amx_peak_mult", c.amx_peak_mult, Positive{});
    v("wmma_peak_mult", c.wmma_peak_mult, Positive{});
    v("metal_simdgroup_matrix_peak_mult", c.metal_simdgroup_matrix_peak_mult, Positive{});
    v("default_l1d_bytes", c.default_l1d_bytes, uint64_t{1024});
    v("default_l2_bytes", c.default_l2_bytes, uint64_t{4096});
    v("default_thread_stack_bytes", c.default_thread_stack_bytes, uint64_t{4096});
    v("default_gpu_shared_bytes", c.default_gpu_shared_bytes, uint64_t{1024});
    v("tile_register_bytes", c.tile_register_bytes, uint64_t{256});
    v("multi_kernel_shared_min_buffers", c.multi_kernel_shared_min_buffers, 1);
    v("reg_unroll_archetype_small", c.reg_unroll_archetype_small, 2);
    v("reg_unroll_archetype_large", c.reg_unroll_archetype_large, 2);
}

template<typename V>
void visit(SearchConfig &c, V &&v) {
    v("profiler_sleep_us", c.profiler_sleep_us, 10);
    v("llc_scrub_multiplier", c.llc_scrub_multiplier, NonNegative{});
    v("cegar_low_utilization_ratio", c.cegar_low_utilization_ratio, Positive{});
    v("cegar_recompute_ratio", c.cegar_recompute_ratio, Positive{});
    v("cegar_inward_max_growth", c.cegar_inward_max_growth, Positive{});
    v("cegar_high_alu_per_byte", c.cegar_high_alu_per_byte, Positive{});
    v("cegar_low_alu_per_byte", c.cegar_low_alu_per_byte, Positive{});
    v("surrogate_mode", c.surrogate_mode);
    v("nnls_ridge_lambda", c.nnls_ridge_lambda, NonNegative{});
    v("nnls_top_bottlenecks", c.nnls_top_bottlenecks, 1);
    v("nnls_max_neighbors", c.nnls_max_neighbors, 1);
    v("refine_freeze_share", c.refine_freeze_share, NonNegative{});
    v("cegar_l2_subtile_factor", c.cegar_l2_subtile_factor, 2);
    v("equiv_proxy_threshold_bytes", c.equiv_proxy_threshold_bytes, uint64_t{1024});
    v("worker_per_cand_max_sec", c.worker_per_cand_max_sec, Positive{});
    v("timing_min_sec", c.timing_min_sec, Positive{});
    v("gpu_timing_min_sec", c.gpu_timing_min_sec, Positive{});
    v("screen_timing_min_sec", c.screen_timing_min_sec, Positive{});
    v("screen_gpu_timing_min_sec", c.screen_gpu_timing_min_sec, Positive{});
    v("phase4_reserve_fraction", c.phase4_reserve_fraction, NonNegative{});
    v("phase4_reserve_min_sec", c.phase4_reserve_min_sec, NonNegative{});
    v("phase4_reserve_max_fraction", c.phase4_reserve_max_fraction, NonNegative{});
    v("specialize_min_speedup", c.specialize_min_speedup, Positive{});
    v("small_dag_screen_cap", c.small_dag_screen_cap, 1);
    v("screen_cap", c.screen_cap, 1);
    v("isolated_candidates_per_subgraph", c.isolated_candidates_per_subgraph, 1);
    v("max_isolated_subgraphs", c.max_isolated_subgraphs, 1);
    v("contraction_max_isolated_subgraphs", c.contraction_max_isolated_subgraphs, 1);
    v("crossover_ranks", c.crossover_ranks, 1);
    v("max_crossovers", c.max_crossovers, 0);
    v("verification_compile_budget_mult", c.verification_compile_budget_mult, Positive{});
    v("parallel_compile_workers", c.parallel_compile_workers, 0);
    v("enable_isolated_subgraph_eval", c.enable_isolated_subgraph_eval);
    v("isolated_subgraph_min_func_graph_nodes", c.isolated_subgraph_min_func_graph_nodes, 1);
    v("gpu_isolated_sync_batch", c.gpu_isolated_sync_batch, 1);
    v("gpu_isolated_sync_batch_max_sec", c.gpu_isolated_sync_batch_max_sec, NonNegative{});
}

template<typename V>
void visit(TacticsConfig &c, V &&v) {
    v("slice_pyramid_hoist_priority", c.slice_pyramid_hoist_priority, Finite{});
    v("invert_broadcast_priority", c.invert_broadcast_priority, Finite{});
    v("matrix_tile_priority", c.matrix_tile_priority, Finite{});
    v("gather_split_cone_priority", c.gather_split_cone_priority, Finite{});
    v("scatter_privatization_priority", c.scatter_privatization_priority, Finite{});
    v("gather_inline_priority", c.gather_inline_priority, Finite{});
    v("sme_streaming_priority", c.sme_streaming_priority, Finite{});
    v("soft_cut_inline_priority", c.soft_cut_inline_priority, Finite{});
    v("soft_cut_clone_priority", c.soft_cut_clone_priority, Finite{});
    v("sibling_fusion_priority", c.sibling_fusion_priority, Finite{});
    v("guard_synthesis_priority", c.guard_synthesis_priority, Finite{});
    v("local_rewrite_priority", c.local_rewrite_priority, Finite{});
    v("max_merge_producers", c.max_merge_producers, 1);
    v("max_lca_outward_steps", c.max_lca_outward_steps, 0);
    v("max_lca_inward_steps", c.max_lca_inward_steps, 0);
    v("max_tile_x_factor", c.max_tile_x_factor, 16);
    v("max_tile_y_factor", c.max_tile_y_factor, 4);
    v("shared_merge_block_x", c.shared_merge_block_x, 2);
    v("shared_merge_block_y", c.shared_merge_block_y, 1);
    v("inline_savings_share", c.inline_savings_share, Positive{});
    v("tile_savings_share", c.tile_savings_share, Positive{});
    v("min_sliding_span_y", c.min_sliding_span_y, 1);
    v("max_sliding_span_y", c.max_sliding_span_y, 1);
    v("max_sliding_fold", c.max_sliding_fold, 2);
    v("clone_block_x", c.clone_block_x, 2);
    v("clone_block_y", c.clone_block_y, 1);
    v("min_gpu_threads_per_block", c.min_gpu_threads_per_block, 16);
    v("soft_cut_clone_roofline_scale", c.soft_cut_clone_roofline_scale, Positive{});
    v("soft_cut_inline_roofline_scale", c.soft_cut_inline_roofline_scale, Positive{});
    v("fallback_l1d_budget_bytes", c.fallback_l1d_budget_bytes, uint64_t{1024});
    v("fallback_l2_budget_bytes", c.fallback_l2_budget_bytes, uint64_t{4096});
    v("fallback_stack_budget_bytes", c.fallback_stack_budget_bytes, uint64_t{1024});
    v("fallback_gpu_shared_budget_bytes", c.fallback_gpu_shared_budget_bytes, uint64_t{1024});
    v("cpu_seed_strip_samples", c.cpu_seed_strip_samples, 1);
    v("cpu_wave_tasks_per_thread", c.cpu_wave_tasks_per_thread, 1);
    v("cpu_guard_max_subgraphs", c.cpu_guard_max_subgraphs, 0);
    v("cpu_guard_max_nodes", c.cpu_guard_max_nodes, 0);
    v("beam_max_depth", c.beam_max_depth, 1);
    v("beam_min_width", c.beam_min_width, 1);
    v("beam_max_width", c.beam_max_width, 1);
    v("beam_min_expansions", c.beam_min_expansions, 1);
    v("beam_max_expansions", c.beam_max_expansions, 1);
    v("beam_depth0_share", c.beam_depth0_share, Positive{});
    v("beam_large_dag_nodes", c.beam_large_dag_nodes, 1);
    v("beam_depth1_rounds_per_tactic", c.beam_depth1_rounds_per_tactic, 1);
    v("beam_depth2_rounds_per_tactic", c.beam_depth2_rounds_per_tactic, 1);
    v("gpu_inline_small_alu_ops", c.gpu_inline_small_alu_ops, 1);
    v("shared_hub_min_consumers", c.shared_hub_min_consumers, 2);
    v("non_inlined_lattice_max_nodes", c.non_inlined_lattice_max_nodes, 1);
    v("max_register_bound_extent", c.max_register_bound_extent, 2);
    v("rvar_slice_max_producers", c.rvar_slice_max_producers, 1);
    v("rvar_slice_max_bound_extent", c.rvar_slice_max_bound_extent, 2);
    v("external_gather_max_producers", c.external_gather_max_producers, 1);
    v("external_gather_min_upsample_factor", c.external_gather_min_upsample_factor, 2);
    v("accumulator_blocking_max_cpu_shapes", c.accumulator_blocking_max_cpu_shapes, 1);
    v("accumulator_blocking_max_gpu_shapes", c.accumulator_blocking_max_gpu_shapes, 1);
    v("contraction_min_rvar_extent", c.contraction_min_rvar_extent, 2);
    v("multi_consumer_stencil_min_area", c.multi_consumer_stencil_min_area, 2);
    v("multi_consumer_stencil_inline_max_alu", c.multi_consumer_stencil_inline_max_alu, 0);
    v("chain_staging_min_edges", c.chain_staging_min_edges, 2);
    v("chain_staging_min_stencil_area", c.chain_staging_min_stencil_area, 2);
    v("chain_staging_coarsen_factor", c.chain_staging_coarsen_factor, 1);
    v("inline_max_realized_siblings", c.inline_max_realized_siblings, 2);
    v("pyramid_hoist_vec_mult", c.pyramid_hoist_vec_mult, 1);
    v("pyramid_hoist_unroll_y", c.pyramid_hoist_unroll_y, 1);
    v("pyramid_graft_max_seeds", c.pyramid_graft_max_seeds, 1);
}

// Calls `f(name, section)` for each top-level section in canonical order.
template<typename F>
void for_each_section(TuningConfig &cfg, F &&f) {
    f("func_graph", cfg.func_graph);
    f("grammar", cfg.grammar);
    f("pruner", cfg.pruner);
    f("search", cfg.search);
    f("tactics", cfg.tactics);
}

// Applies the overrides present in one JSON section object; absent fields keep their values.
struct FieldReader {
    const std::map<std::string, JsonValue> &obj;
    const char *section;

    void operator()(const char *key, int &f, int min_val) const {
        json_read_int(obj, section, key, min_val, &f, kLabel);
    }
    void operator()(const char *key, uint64_t &f, uint64_t min_val) const {
        json_read_uint64(obj, section, key, min_val, &f, kLabel);
    }
    void operator()(const char *key, double &f, Positive) const {
        json_read_positive_double(obj, section, key, &f, kLabel);
    }
    void operator()(const char *key, double &f, NonNegative) const {
        json_read_nonneg_double(obj, section, key, &f, kLabel);
    }
    void operator()(const char *key, double &f, Finite) const {
        auto it = obj.find(key);
        if (it == obj.end()) {
            return;
        }
        user_assert(it->second.type == JsonType::Number && std::isfinite(it->second.num_val))
            << "ProfileGuided: expected finite number for '" << section << "." << key
            << "' in " << kLabel << "\n";
        f = it->second.num_val;
    }
    void operator()(const char *key, std::vector<std::string> &f, DirectiveList) const {
        auto it = obj.find(key);
        if (it == obj.end()) {
            return;
        }
        std::vector<std::string> parsed;
        if (it->second.type == JsonType::String) {
            parsed.push_back(it->second.str_val);
        } else {
            user_assert(it->second.type == JsonType::Array)
                << "ProfileGuided: expected string or string array for '" << section << "." << key
                << "' in " << kLabel << "\n";
            parsed.reserve(it->second.array_val.size());
            for (const JsonValue &rv : it->second.array_val) {
                user_assert(rv.type == JsonType::String)
                    << "ProfileGuided: expected directive name string in '" << section << "." << key
                    << "' in " << kLabel << "\n";
                parsed.push_back(rv.str_val);
            }
        }
        (void)resolve_allowed_directives_mask(parsed);
        f = std::move(parsed);
    }
    void operator()(const char *key, bool &f) const {
        json_read_bool(obj, section, key, &f, kLabel);
    }
    void operator()(const char *key, SurrogateMode &f) const {
        if (auto it = obj.find(key); it != obj.end()) {
            f = parse_surrogate_mode(it->second);
        }
    }
    void operator()(const char *key, std::vector<int> &f, IntRange range) const {
        auto it = obj.find(key);
        if (it == obj.end()) {
            return;
        }
        user_assert(it->second.type == JsonType::Array)
            << "ProfileGuided: expected array for '" << section << "." << key << "' in " << kLabel << "\n";
        std::vector<int> parsed;
        parsed.reserve(it->second.array_val.size());
        for (const JsonValue &rv : it->second.array_val) {
            user_assert(rv.type == JsonType::Number && std::isfinite(rv.num_val) &&
                        rv.num_val >= range.min_val && rv.num_val <= range.max_val)
                << "ProfileGuided: expected integer in [" << range.min_val << ", " << range.max_val
                << "] in '" << section << "." << key << "' in " << kLabel << "\n";
            parsed.push_back(static_cast<int>(std::llround(rv.num_val)));
        }
        f = std::move(parsed);
    }
};

// Writes each field of one section as an object member.
struct FieldWriter {
    JsonWriter &w;

    template<typename T, typename Rule>
    void operator()(const char *key, const T &f, Rule) {
        w.field(key, f);
    }
    void operator()(const char *key, bool f) {
        w.field(key, f);
    }
    void operator()(const char *key, SurrogateMode f) {
        w.field(key, surrogate_mode_to_string(f));
    }
    void operator()(const char *key, const std::vector<int> &f, IntRange) {
        w.key(key).begin_array(JsonWriter::Layout::Inline);
        for (int v : f) {
            w.value(v);
        }
        w.end_array();
    }
    void operator()(const char *key, const std::vector<std::string> &f, DirectiveList) {
        w.key(key).begin_array(JsonWriter::Layout::Inline);
        for (const std::string &s : f) {
            w.value(s);
        }
        w.end_array();
    }
};

// Pruner key names that were merged into identical grammar knobs. They are still accepted
// (the grammar key wins when both are set) and will be removed in a later release.
struct DeprecatedAlias {
    const char *section;
    const char *key;
    const char *grammar_key;
    double GrammarConfig::*field;
};

constexpr DeprecatedAlias kDeprecatedAliases[] = {
    {"pruner", "l1d_utilization_cap", "l1d_budget_fraction", &GrammarConfig::l1d_budget_fraction},
    {"pruner", "l2_utilization_cap", "l2_budget_fraction", &GrammarConfig::l2_budget_fraction},
    {"pruner", "l2_smt_contention_factor", "l2_smt_sharer_factor", &GrammarConfig::l2_smt_sharer_factor},
    {"pruner", "register_unroll_utilization_cap", "register_accum_utilization_cap",
     &GrammarConfig::register_accum_utilization_cap},
};

bool is_deprecated_alias(const std::string &section, const std::string &key) {
    for (const DeprecatedAlias &a : kDeprecatedAliases) {
        if (section == a.section && key == a.key) {
            return true;
        }
    }
    return false;
}

void apply_deprecated_aliases(const std::map<std::string, JsonValue> &root, GrammarConfig *grammar) {
    const auto *grammar_obj = json_find_object(root, "grammar", kLabel);
    for (const DeprecatedAlias &a : kDeprecatedAliases) {
        const auto *obj = json_find_object(root, a.section, kLabel);
        if (obj == nullptr || obj->count(a.key) == 0) {
            continue;
        }
        if (grammar_obj != nullptr && grammar_obj->count(a.grammar_key) != 0) {
            aslog(1) << "ProfileGuided: ignoring deprecated " << kLabel << " key '" << a.section << "." << a.key
                     << "' because 'grammar." << a.grammar_key << "' is set\n";
            continue;
        }
        aslog(1) << "ProfileGuided: " << kLabel << " key '" << a.section << "." << a.key
                 << "' is deprecated; use 'grammar." << a.grammar_key << "'\n";
        json_read_positive_double(*obj, a.section, a.key, &(grammar->*a.field), kLabel);
    }
}

// Logs keys in `root` that `TuningConfig::to_json()` never emits; they are ignored.
void log_unknown_keys(const std::map<std::string, JsonValue> &root) {
    static const JsonValue schema = JsonParser(TuningConfig{}.to_json(), kLabel).parse_root_object();
    for (const auto &[section, value] : root) {
        auto known = schema.object_val.find(section);
        if (known == schema.object_val.end()) {
            aslog(1) << "ProfileGuided: ignoring unknown " << kLabel << " section '" << section << "'\n";
            continue;
        }
        if (value.type != JsonType::Object) {
            continue;
        }
        for (const auto &kv : value.object_val) {
            if (known->second.object_val.count(kv.first) == 0 && !is_deprecated_alias(section, kv.first)) {
                aslog(1) << "ProfileGuided: ignoring unknown " << kLabel << " key '" << section << "."
                         << kv.first << "'\n";
            }
        }
    }
}

}  // namespace

std::optional<ScheduleDirective> parse_schedule_directive_name(const std::string &name) {
    for (const DirectiveNameEntry &e : kScheduleDirectiveNames) {
        if (name == e.name) {
            return e.value;
        }
    }
    return std::nullopt;
}

uint64_t resolve_allowed_directives_mask(const std::vector<std::string> &allowed) {
    uint64_t mask = 0;
    for (const std::string &entry : allowed) {
        if (entry == "all") {
            return kAllDirectivesMask;
        }
        const std::optional<ScheduleDirective> d = parse_schedule_directive_name(entry);
        user_assert(d.has_value())
            << "ProfileGuided: unknown directive '" << entry
            << "' in grammar.allowed_directives (use 'all' or Halide scheduling directive names)\n";
        mask |= directive_bit(*d);
    }
    return mask;
}

TuningConfig TuningConfig::load_from_json_file(const std::string &path) {
    user_assert(!path.empty()) << "ProfileGuided: tuning config path is empty\n";
    std::ifstream ifs(path, std::ios::in | std::ios::binary);
    user_assert(ifs.good())
        << "ProfileGuided: failed to open tuning config JSON file '" << path << "'\n";
    std::ostringstream buffer;
    buffer << ifs.rdbuf();
    user_assert(!ifs.bad())
        << "ProfileGuided: I/O error reading tuning config JSON file '" << path << "'\n";
    return parse_json(buffer.str());
}

TuningConfig TuningConfig::parse_json(const std::string &json_str) {
    JsonParser parser(json_str, kLabel);
    JsonValue root_val = parser.parse_root_object();
    const auto &root = root_val.object_val;

    TuningConfig cfg;
    log_unknown_keys(root);
    for_each_section(cfg, [&](const char *name, auto &section) {
        if (const auto *obj = json_find_object(root, name, kLabel)) {
            visit(section, FieldReader{*obj, name});
        }
    });
    apply_deprecated_aliases(root, &cfg.grammar);
    return cfg;
}

std::string TuningConfig::to_json() const {
    // visit() takes mutable sections so one field list serves both parsing and writing.
    TuningConfig cfg = *this;
    JsonWriter w;
    w.begin_object();
    for_each_section(cfg, [&](const char *name, auto &section) {
        w.key(name).begin_object();
        visit(section, FieldWriter{w});
        w.end_object();
    });
    w.end_object();
    return w.str() + "\n";
}

namespace {

// Parses `sandbox_mode` parameter text into `SandboxMode`, raising `user_error` on invalid values.
SandboxMode parse_sandbox_mode(const std::string &mode_str) {
    if (mode_str == "worker") {
        return SandboxMode::Worker;
    }
    if (mode_str == "in_process") {
        return SandboxMode::InProcess;
    }
    user_error << "ProfileGuided: unknown sandbox_mode '" << mode_str
               << "' (expected 'worker' or 'in_process')\n";
    return SandboxMode::Worker;
}

// Parses `mode` parameter text into `ScheduleMode`, raising `user_error` on invalid values.
ScheduleMode parse_schedule_mode(const std::string &sched_mode_str) {
    if (sched_mode_str == "auto") {
        return ScheduleMode::Auto;
    }
    if (sched_mode_str == "full") {
        return ScheduleMode::Full;
    }
    if (sched_mode_str == "partial") {
        return ScheduleMode::Partial;
    }
    if (sched_mode_str == "refine") {
        return ScheduleMode::Refine;
    }
    if (sched_mode_str == "retarget") {
        return ScheduleMode::Retarget;
    }
    user_error << "ProfileGuided: unknown mode '" << sched_mode_str
               << "' (expected 'auto', 'full', 'partial', 'refine', or 'retarget')\n";
    return ScheduleMode::Auto;
}

// Accepts and ignores the Mullapudi2016 machine params (`parallelism`, `last_level_cache_size`,
// `balance`) so build scripts written for that autoscheduler (tutorial lesson 21, several
// apps/ CMakeLists) can switch to ProfileGuided unchanged; the hardware comes from
// `hw_profile` or probing instead. Remove once those scripts pass per-autoscheduler params.
void consume_legacy_machine_params(ParamParser &parser) {
    int dummy_parallelism = 0;
    uint64_t dummy_llc = 0;
    float dummy_balance = 0.0f;
    parser.parse("parallelism", &dummy_parallelism);
    parser.parse("last_level_cache_size", &dummy_llc);
    parser.parse("balance", &dummy_balance);
}

}  // namespace

Options Options::parse(const AutoschedulerParams &params) {
    Options opts;
    std::map<std::string, std::string> extra = params.extra;
    std::string allowed_dirs_str;
    bool has_allowed_dirs_override = false;
    if (auto it = extra.find("allowed_directives"); it != extra.end()) {
        allowed_dirs_str = it->second;
        has_allowed_dirs_override = true;
        extra.erase(it);
    }
    ParamParser parser(extra);

    parser.parse("hw_profile", &opts.hw_profile_path);
    parser.parse("config", &opts.config_path);
    parser.parse("schedule_in", &opts.schedule_in_path);
    parser.parse("schedule_out", &opts.schedule_out_path);
    parser.parse("report_out", &opts.report_out_path);
    parser.parse("budget_sec", &opts.budget_sec);
    parser.parse("profile_runs", &opts.profile_runs);
    parser.parse("warmup_runs", &opts.warmup_runs);
    parser.parse("num_candidates", &opts.num_candidates);
    parser.parse("input_spec", &opts.input_spec);
    parser.parse("exec_hook", &opts.exec_hook);
    parser.parse("cache_dir", &opts.cache_dir);
    parser.parse("strict_determinism", &opts.strict_determinism);
    parser.parse("seed", &opts.seed);
    parser.parse("memory_limit", &opts.memory_limit_bytes);
    parser.parse("worker_path", &opts.worker_path);
    parser.parse("explain", &opts.explain);
    parser.parse("experiment", &opts.experiment);
    parser.parse("experiment_variants", &opts.experiment_variants);
    parser.parse("experiment_rounds", &opts.experiment_rounds);
    parser.parse("experiment_out", &opts.experiment_out);

    std::string mode_str;
    if (parser.parse("sandbox_mode", &mode_str)) {
        opts.sandbox_mode = parse_sandbox_mode(mode_str);
    }

    std::string sched_mode_str;
    if (parser.parse("mode", &sched_mode_str)) {
        opts.schedule_mode = parse_schedule_mode(sched_mode_str);
    }

    bool specialize_eq_override = false;
    const bool has_specialize_eq_override =
        parser.parse("specialize_estimate_equality", &specialize_eq_override);

    consume_legacy_machine_params(parser);
    parser.finish();

    if (!opts.config_path.empty()) {
        opts.tuning = TuningConfig::load_from_json_file(opts.config_path);
    }
    if (has_specialize_eq_override) {
        opts.tuning.grammar.specialize_estimate_equality = specialize_eq_override;
    }

    if (has_allowed_dirs_override) {
        std::vector<std::string> parsed;
        std::istringstream iss(allowed_dirs_str);
        std::string item;
        while (std::getline(iss, item, ',')) {
            const size_t b = item.find_first_not_of(" \t\r\n");
            if (b == std::string::npos) {
                continue;
            }
            const size_t e = item.find_last_not_of(" \t\r\n");
            parsed.push_back(item.substr(b, e - b + 1));
        }
        (void)resolve_allowed_directives_mask(parsed);
        opts.tuning.grammar.allowed_directives = std::move(parsed);
    }

    user_assert(opts.budget_sec > 0.0) << "ProfileGuided: budget_sec must be > 0\n";
    user_assert(opts.profile_runs >= 1) << "ProfileGuided: profile_runs must be >= 1\n";
    user_assert(opts.warmup_runs >= 0) << "ProfileGuided: warmup_runs must be >= 0\n";
    user_assert(opts.num_candidates >= 1) << "ProfileGuided: num_candidates must be >= 1\n";
    user_assert(opts.experiment.empty() || opts.experiment == "group_additivity" ||
                opts.experiment == "time" || opts.experiment == "work")
        << "ProfileGuided: unknown experiment '" << opts.experiment
        << "' (expected 'group_additivity', 'time' or 'work')\n";
    user_assert(opts.experiment.empty() || !opts.experiment_out.empty())
        << "ProfileGuided: experiment requires experiment_out\n";
    user_assert(opts.experiment == "work" || opts.experiment.empty() || !opts.schedule_in_path.empty())
        << "ProfileGuided: experiment=" << opts.experiment << " requires schedule_in\n";

    return opts;
}

std::string Options::canonical_cache_string() const {
    std::ostringstream oss;
    oss << "mode=" << static_cast<int>(schedule_mode)
        << ";num_candidates=" << num_candidates
        << ";strict_determinism=" << (strict_determinism ? 1 : 0)
        << ";seed=" << seed
        << ";memory_limit=" << memory_limit_bytes
        << ";input_spec=" << input_spec
        << ";explain=" << (explain ? 1 : 0)
        << ";tuning=" << tuning.to_json();
    return oss.str();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
