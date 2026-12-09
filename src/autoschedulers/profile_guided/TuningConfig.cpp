#include "TuningConfig.h"

#include "JsonParser.h"

#include <cmath>
#include <fstream>
#include <sstream>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

constexpr const char *kLabel = "TuningConfig JSON";

// Reads an optional finite `>= 0.0` numeric field `key` from `obj` into `*out`; asserts on invalid type/range.
bool json_read_nonneg_double(const std::map<std::string, JsonValue> &obj,
                             const char *section,
                             const char *key,
                             double *out) {
    auto it = obj.find(key);
    if (it == obj.end()) {
        return false;
    }
    const JsonValue &v = it->second;
    user_assert(v.type == JsonType::Number && std::isfinite(v.num_val) && v.num_val >= 0.0)
        << "ProfileGuided: expected non-negative number for '" << section << "." << key
        << "' in " << kLabel << "\n";
    *out = v.num_val;
    return true;
}

// Parses a `search.engine` JSON value into `SearchEngine`, raising `user_error` on unknown strings.
SearchEngine parse_search_engine(const JsonValue &se) {
    user_assert(se.type == JsonType::String) << kLabel << ": 'search.engine' must be a string\n";
    const std::string &sv = se.str_val;
    if (sv == "legacy") {
        return SearchEngine::Legacy;
    }
    if (sv == "groups") {
        return SearchEngine::Groups;
    }
    user_error << kLabel << ": unknown search.engine '" << sv
               << "' (expected 'legacy' or 'groups')\n";
    return SearchEngine::Legacy;
}

const char *search_engine_to_string(SearchEngine eng) {
    switch (eng) {
    case SearchEngine::Legacy:
        return "legacy";
    case SearchEngine::Groups:
        return "groups";
    }
    return "legacy";
}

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

// Applies optional `"func_graph"` (or legacy `"dag"`) JSON overrides into `*out`.
void parse_func_graph_tuning(const std::map<std::string, JsonValue> &fg,
                             const char *sec_name,
                             FuncGraphTuningConfig *out) {
    json_read_int(fg, sec_name, "default_spatial_extent", 1, &out->default_spatial_extent, kLabel);
    json_read_int(fg, sec_name, "default_channel_extent", 1, &out->default_channel_extent, kLabel);
    json_read_int(fg, sec_name, "default_batch_extent", 1, &out->default_batch_extent, kLabel);
    json_read_int(fg, sec_name, "default_high_dim_extent", 1, &out->default_high_dim_extent, kLabel);
    json_read_int(fg, sec_name, "small_let_unfold_max_nodes", 1, &out->small_let_unfold_max_nodes, kLabel);
    json_read_int(fg, sec_name, "value_bounds_max_dag_nodes", 1, &out->value_bounds_max_func_graph_nodes, kLabel);
    json_read_int(fg, sec_name, "value_bounds_max_func_graph_nodes", 1, &out->value_bounds_max_func_graph_nodes, kLabel);
    json_read_int(fg, sec_name, "large_reduction_min_rdom_extent", 1, &out->large_reduction_min_rdom_extent, kLabel);
    json_read_int(fg, sec_name, "multiscale_min_pyramid_depth", 1, &out->multiscale_min_pyramid_depth, kLabel);
    json_read_int(fg, sec_name, "multiscale_min_cut_bytes", 0, &out->multiscale_min_cut_bytes, kLabel);
    json_read_nonneg_double(fg, sec_name, "multiscale_l2_fit_fraction", &out->multiscale_l2_fit_fraction);
    json_read_int(fg, sec_name, "tiny_invariant_table_max_points", 0, &out->tiny_invariant_table_max_points, kLabel);
    json_read_int(fg, sec_name, "tiny_table_consumer_ratio", 1, &out->tiny_table_consumer_ratio, kLabel);
    json_read_int(fg, sec_name, "large_dag_node_threshold", 1, &out->large_func_graph_node_threshold, kLabel);
    json_read_int(fg, sec_name, "large_func_graph_node_threshold", 1, &out->large_func_graph_node_threshold, kLabel);
    json_read_int(fg, sec_name, "shared_helper_inline_max_ops", 0, &out->shared_helper_inline_max_ops, kLabel);
    json_read_int(fg, sec_name, "max_phase_lcm_period", 1, &out->max_phase_lcm_period, kLabel);
    json_read_positive_double(fg, sec_name, "sublinear_probe_max_growth_ratio", &out->sublinear_probe_max_growth_ratio, kLabel);
}

// Applies optional `"grammar"` JSON overrides into `*out`.
void parse_grammar_tuning(const std::map<std::string, JsonValue> &gr, GrammarTuningConfig *out) {
    json_read_int(gr, "grammar", "max_inlined_ast_ops", 1, &out->max_inlined_ast_ops, kLabel);
    json_read_int(gr, "grammar", "inline_small_alu_ops", 0, &out->inline_small_alu_ops, kLabel);
    json_read_int(gr, "grammar", "inline_max_fanout", 1, &out->inline_max_fanout, kLabel);
    json_read_nonneg_double(gr, "grammar", "sparse_inline_max_work_ratio", &out->sparse_inline_max_work_ratio);

    json_read_int(gr, "grammar", "max_vector_multiple", 1, &out->max_vector_multiple, kLabel);
    json_read_int(gr, "grammar", "max_splits_per_axis", 1, &out->max_splits_per_axis, kLabel);
    json_read_positive_double(gr, "grammar", "parallel_deficit_core_mult", &out->parallel_deficit_core_mult, kLabel);
    json_read_positive_double(gr, "grammar", "l1d_budget_fraction", &out->l1d_budget_fraction, kLabel);
    json_read_positive_double(gr, "grammar", "l2_budget_fraction", &out->l2_budget_fraction, kLabel);
    json_read_positive_double(gr, "grammar", "l2_smt_sharer_factor", &out->l2_smt_sharer_factor, kLabel);
    json_read_positive_double(gr, "grammar", "sliding_l1_segment_mult", &out->sliding_l1_segment_mult, kLabel);
    json_read_positive_double(gr, "grammar", "apron_checkpoint_max_ratio", &out->apron_checkpoint_max_ratio, kLabel);
    json_read_int(gr, "grammar", "apron_checkpoint_min_points", 1, &out->apron_checkpoint_min_points, kLabel);
    json_read_int(gr, "grammar", "coarse_recompute_min_points", 1, &out->coarse_recompute_min_points, kLabel);
    json_read_positive_double(gr, "grammar", "coarse_recompute_multistage_ratio", &out->coarse_recompute_multistage_ratio, kLabel);
    json_read_int(gr, "grammar", "coarse_recompute_heavy_alu_ops", 1, &out->coarse_recompute_heavy_alu_ops, kLabel);
    json_read_positive_double(gr, "grammar", "coarse_recompute_heavy_ratio", &out->coarse_recompute_heavy_ratio, kLabel);
    json_read_positive_double(gr, "grammar", "coarse_recompute_max_ratio", &out->coarse_recompute_max_ratio, kLabel);
    json_read_int(gr, "grammar", "gather_reorder_max_small_extent", 1, &out->gather_reorder_max_small_extent, kLabel);

    json_read_positive_double(gr, "grammar", "rvar_fusion_max_recompute_ratio", &out->rvar_fusion_max_recompute_ratio, kLabel);
    json_read_int(gr, "grammar", "rvar_stage_chunk_size", 2, &out->rvar_stage_chunk_size, kLabel);
    json_read_positive_double(gr, "grammar", "register_accum_utilization_cap", &out->register_accum_utilization_cap, kLabel);
    json_read_int(gr, "grammar", "max_register_tile_dim", 1, &out->max_register_tile_dim, kLabel);
    json_read_int(gr, "grammar", "small_rvar_unroll_max_extent", 1, &out->small_rvar_unroll_max_extent, kLabel);
    json_read_int(gr, "grammar", "small_rvar_unroll_product_cap", 1, &out->small_rvar_unroll_product_cap, kLabel);
    json_read_int(gr, "grammar", "max_unrolled_rvar_ast_ops", 16, &out->max_unrolled_rvar_ast_ops, kLabel);

    json_read_int(gr, "grammar", "specialize_max_const_extent", 0, &out->specialize_max_const_extent, kLabel);
    json_read_int(gr, "grammar", "clone_in_max_consumers", 0, &out->clone_in_max_consumers, kLabel);
    json_read_positive_double(gr, "grammar", "clone_in_max_recompute_ratio", &out->clone_in_max_recompute_ratio, kLabel);
    json_read_nonneg_double(gr, "grammar", "coprime_pad_max_overhead_ratio", &out->coprime_pad_max_overhead_ratio);
    json_read_nonneg_double(gr, "grammar", "clamp_stage_min_saved_ops_per_byte", &out->clamp_stage_min_saved_ops_per_byte);

    json_read_int(gr, "grammar", "stack_alloc_max_bytes", 0, &out->stack_alloc_max_bytes, kLabel);
    json_read_positive_double(gr, "grammar", "stack_thread_fraction", &out->stack_thread_fraction, kLabel);
    json_read_int(gr, "grammar", "min_parallel_work_ops", 1, &out->min_parallel_work_ops, kLabel);
    json_read_positive_double(gr, "grammar", "gpu_shared_utilization_cap", &out->gpu_shared_utilization_cap, kLabel);
    json_read_int(gr, "grammar", "portable_gpu_max_workgroup", 32, &out->portable_gpu_max_workgroup, kLabel);
    json_read_int(gr, "grammar", "gpu_thread_local_max_bytes", 16, &out->gpu_thread_local_max_bytes, kLabel);
    json_read_positive_double(gr, "grammar", "gpu_thread_local_max_recompute", &out->gpu_thread_local_max_recompute, kLabel);
    json_read_positive_double(gr, "grammar", "gpu_min_blocks_per_sm", &out->gpu_min_blocks_per_sm, kLabel);
    json_read_positive_double(gr, "grammar", "gpu_shared_stage_min_reuse", &out->gpu_shared_stage_min_reuse, kLabel);

    json_read_bool(gr, "grammar", "enable_reuse_matrix_axis", &out->enable_reuse_matrix_axis, kLabel);
    json_read_bool(gr, "grammar", "enable_two_level_in_staging", &out->enable_two_level_in_staging, kLabel);
    json_read_bool(gr, "grammar", "enable_narrow_simd_widening", &out->enable_narrow_simd_widening, kLabel);
    json_read_bool(gr, "grammar", "enable_cpu_async", &out->enable_cpu_async, kLabel);
    json_read_int(gr, "grammar", "max_async_producers_per_subgraph", 0, &out->max_async_producers_per_subgraph, kLabel);
    json_read_bool(gr, "grammar", "enable_gpu_shared_async", &out->enable_gpu_shared_async, kLabel);
    json_read_int(gr, "grammar", "cpu_prefetch_offset", 0, &out->cpu_prefetch_offset, kLabel);
    if (auto reg_it = gr.find("gpu_max_registers_candidates"); reg_it != gr.end()) {
        user_assert(reg_it->second.type == JsonType::Array)
            << "ProfileGuided: expected array for 'grammar.gpu_max_registers_candidates' in " << kLabel << "\n";
        std::vector<int> parsed_caps;
        parsed_caps.reserve(reg_it->second.array_val.size());
        for (const JsonValue &rv : reg_it->second.array_val) {
            user_assert(rv.type == JsonType::Number && std::isfinite(rv.num_val) &&
                        rv.num_val >= 16.0 && rv.num_val <= 255.0)
                << "ProfileGuided: expected integer in [16, 255] in 'grammar.gpu_max_registers_candidates' in "
                << kLabel << "\n";
            parsed_caps.push_back(static_cast<int>(std::llround(rv.num_val)));
        }
        out->gpu_max_registers_candidates = std::move(parsed_caps);
    }
}

// Applies optional `"pruner"` JSON overrides into `*out`.
void parse_pruner_tuning(const std::map<std::string, JsonValue> &pr, PrunerTuningConfig *out) {
    json_read_positive_double(pr, "pruner", "l1d_utilization_cap", &out->l1d_utilization_cap, kLabel);
    json_read_positive_double(pr, "pruner", "l2_utilization_cap", &out->l2_utilization_cap, kLabel);
    json_read_positive_double(pr, "pruner", "l2_smt_contention_factor", &out->l2_smt_contention_factor, kLabel);
    json_read_positive_double(pr, "pruner", "tlb_utilization_cap", &out->tlb_utilization_cap, kLabel);
    json_read_positive_double(pr, "pruner", "register_unroll_utilization_cap", &out->register_unroll_utilization_cap, kLabel);
    json_read_positive_double(pr, "pruner", "register_total_utilization_cap", &out->register_total_utilization_cap, kLabel);
    json_read_int(pr, "pruner", "max_rvar_unroll", 1, &out->max_rvar_unroll, kLabel);
    json_read_uint64(pr, "pruner", "stack_hard_cap_bytes", 1024, &out->stack_hard_cap_bytes, kLabel);

    json_read_positive_double(pr, "pruner", "histogram_simd_penalty", &out->histogram_simd_penalty, kLabel);
    json_read_positive_double(pr, "pruner", "strided_load_simd_penalty", &out->strided_load_simd_penalty, kLabel);
    json_read_nonneg_double(pr, "pruner", "cpu_parallel_barrier_ns", &out->cpu_parallel_barrier_ns);
    json_read_nonneg_double(pr, "pruner", "cpu_per_task_dispatch_ns", &out->cpu_per_task_dispatch_ns);
    json_read_nonneg_double(pr, "pruner", "gpu_kernel_launch_ns", &out->gpu_kernel_launch_ns);
    json_read_uint64(pr, "pruner", "tiny_serial_table_max_points", 0, &out->tiny_serial_table_max_points, kLabel);
}

// Applies optional `"search"` JSON overrides into `*out`.
void parse_search_tuning(const std::map<std::string, JsonValue> &sr, SearchTuningConfig *out) {
    if (auto it = sr.find("engine"); it != sr.end()) {
        out->engine = parse_search_engine(it->second);
    }
    json_read_int(sr, "search", "profiler_sleep_us", 10, &out->profiler_sleep_us, kLabel);
    json_read_nonneg_double(sr, "search", "llc_scrub_multiplier", &out->llc_scrub_multiplier);
    json_read_nonneg_double(sr, "search", "phase3_reserve_fraction", &out->phase3_reserve_fraction);
    json_read_nonneg_double(sr, "search", "phase3_min_reserve_sec", &out->phase3_min_reserve_sec);

    json_read_int(sr, "search", "skew_max_subgraphs", 1, &out->skew_max_subgraphs, kLabel);
    json_read_nonneg_double(sr, "search", "skew_share_threshold", &out->skew_share_threshold);
    json_read_positive_double(sr, "search", "skew_ratio_threshold", &out->skew_ratio_threshold, kLabel);
    json_read_int(sr, "search", "skew_top_candidates", 1, &out->skew_top_candidates, kLabel);

    json_read_positive_double(sr, "search", "cegar_low_utilization_ratio", &out->cegar_low_utilization_ratio, kLabel);
    json_read_positive_double(sr, "search", "cegar_recompute_ratio", &out->cegar_recompute_ratio, kLabel);
    json_read_positive_double(sr, "search", "cegar_inward_max_growth", &out->cegar_inward_max_growth, kLabel);
    json_read_positive_double(sr, "search", "cegar_high_alu_per_byte", &out->cegar_high_alu_per_byte, kLabel);
    json_read_positive_double(sr, "search", "cegar_low_alu_per_byte", &out->cegar_low_alu_per_byte, kLabel);

    if (auto it = sr.find("surrogate_mode"); it != sr.end()) {
        out->surrogate_mode = parse_surrogate_mode(it->second);
    }
    json_read_nonneg_double(sr, "search", "nnls_ridge_lambda", &out->nnls_ridge_lambda);
    json_read_int(sr, "search", "nnls_top_bottlenecks", 1, &out->nnls_top_bottlenecks, kLabel);
    json_read_int(sr, "search", "nnls_max_neighbors", 1, &out->nnls_max_neighbors, kLabel);
    json_read_nonneg_double(sr, "search", "refine_freeze_share", &out->refine_freeze_share);
    json_read_int(sr, "search", "cegar_l2_subtile_factor", 2, &out->cegar_l2_subtile_factor, kLabel);
    json_read_uint64(sr, "search", "equiv_proxy_threshold_bytes", 1024, &out->equiv_proxy_threshold_bytes, kLabel);

    json_read_positive_double(sr, "search", "worker_per_cand_max_sec", &out->worker_per_cand_max_sec, kLabel);
    json_read_positive_double(sr, "search", "timing_min_sec", &out->timing_min_sec, kLabel);
    json_read_positive_double(sr, "search", "gpu_timing_min_sec", &out->gpu_timing_min_sec, kLabel);
    json_read_int(sr, "search", "parallel_compile_workers", 0, &out->parallel_compile_workers, kLabel);
    json_read_bool(sr, "search", "enable_isolated_subgraph_eval", &out->enable_isolated_subgraph_eval, kLabel);
    json_read_int(sr, "search", "isolated_subgraph_min_dag_nodes", 1, &out->isolated_subgraph_min_func_graph_nodes, kLabel);
    json_read_int(sr, "search", "isolated_subgraph_min_func_graph_nodes", 1, &out->isolated_subgraph_min_func_graph_nodes, kLabel);
}

}  // namespace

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
    if (const auto *dag = json_find_object(root, "dag", kLabel)) {
        parse_func_graph_tuning(*dag, "dag", &cfg.func_graph);
    }
    if (const auto *fg = json_find_object(root, "func_graph", kLabel)) {
        parse_func_graph_tuning(*fg, "func_graph", &cfg.func_graph);
    }
    if (const auto *gr = json_find_object(root, "grammar", kLabel)) {
        parse_grammar_tuning(*gr, &cfg.grammar);
    }
    if (const auto *pr = json_find_object(root, "pruner", kLabel)) {
        parse_pruner_tuning(*pr, &cfg.pruner);
    }
    if (const auto *sr = json_find_object(root, "search", kLabel)) {
        parse_search_tuning(*sr, &cfg.search);
    }
    return cfg;
}

std::string TuningConfig::to_json() const {
    std::ostringstream oss;
    oss << "{\n"
        << "  \"func_graph\": {\n"
        << "    \"default_spatial_extent\": " << func_graph.default_spatial_extent << ",\n"
        << "    \"default_channel_extent\": " << func_graph.default_channel_extent << ",\n"
        << "    \"default_batch_extent\": " << func_graph.default_batch_extent << ",\n"
        << "    \"default_high_dim_extent\": " << func_graph.default_high_dim_extent << ",\n"
        << "    \"small_let_unfold_max_nodes\": " << func_graph.small_let_unfold_max_nodes << ",\n"
        << "    \"value_bounds_max_func_graph_nodes\": " << func_graph.value_bounds_max_func_graph_nodes << ",\n"
        << "    \"large_reduction_min_rdom_extent\": " << func_graph.large_reduction_min_rdom_extent << ",\n"
        << "    \"multiscale_min_pyramid_depth\": " << func_graph.multiscale_min_pyramid_depth << ",\n"
        << "    \"multiscale_min_cut_bytes\": " << func_graph.multiscale_min_cut_bytes << ",\n"
        << "    \"multiscale_l2_fit_fraction\": " << format_json_double(func_graph.multiscale_l2_fit_fraction) << ",\n"
        << "    \"tiny_invariant_table_max_points\": " << func_graph.tiny_invariant_table_max_points << ",\n"
        << "    \"tiny_table_consumer_ratio\": " << func_graph.tiny_table_consumer_ratio << ",\n"
        << "    \"large_func_graph_node_threshold\": " << func_graph.large_func_graph_node_threshold << ",\n"
        << "    \"shared_helper_inline_max_ops\": " << func_graph.shared_helper_inline_max_ops << ",\n"
        << "    \"max_phase_lcm_period\": " << func_graph.max_phase_lcm_period << ",\n"
        << "    \"sublinear_probe_max_growth_ratio\": " << format_json_double(func_graph.sublinear_probe_max_growth_ratio) << "\n"
        << "  },\n"
        << "  \"grammar\": {\n"
        << "    \"max_inlined_ast_ops\": " << grammar.max_inlined_ast_ops << ",\n"
        << "    \"inline_small_alu_ops\": " << grammar.inline_small_alu_ops << ",\n"
        << "    \"inline_max_fanout\": " << grammar.inline_max_fanout << ",\n"
        << "    \"sparse_inline_max_work_ratio\": " << format_json_double(grammar.sparse_inline_max_work_ratio) << ",\n"
        << "    \"max_vector_multiple\": " << grammar.max_vector_multiple << ",\n"
        << "    \"max_splits_per_axis\": " << grammar.max_splits_per_axis << ",\n"
        << "    \"parallel_deficit_core_mult\": " << format_json_double(grammar.parallel_deficit_core_mult) << ",\n"
        << "    \"l1d_budget_fraction\": " << format_json_double(grammar.l1d_budget_fraction) << ",\n"
        << "    \"l2_budget_fraction\": " << format_json_double(grammar.l2_budget_fraction) << ",\n"
        << "    \"l2_smt_sharer_factor\": " << format_json_double(grammar.l2_smt_sharer_factor) << ",\n"
        << "    \"sliding_l1_segment_mult\": " << format_json_double(grammar.sliding_l1_segment_mult) << ",\n"
        << "    \"apron_checkpoint_max_ratio\": " << format_json_double(grammar.apron_checkpoint_max_ratio) << ",\n"
        << "    \"apron_checkpoint_min_points\": " << grammar.apron_checkpoint_min_points << ",\n"
        << "    \"coarse_recompute_min_points\": " << grammar.coarse_recompute_min_points << ",\n"
        << "    \"coarse_recompute_multistage_ratio\": " << format_json_double(grammar.coarse_recompute_multistage_ratio) << ",\n"
        << "    \"coarse_recompute_heavy_alu_ops\": " << grammar.coarse_recompute_heavy_alu_ops << ",\n"
        << "    \"coarse_recompute_heavy_ratio\": " << format_json_double(grammar.coarse_recompute_heavy_ratio) << ",\n"
        << "    \"coarse_recompute_max_ratio\": " << format_json_double(grammar.coarse_recompute_max_ratio) << ",\n"
        << "    \"gather_reorder_max_small_extent\": " << grammar.gather_reorder_max_small_extent << ",\n"
        << "    \"rvar_fusion_max_recompute_ratio\": " << format_json_double(grammar.rvar_fusion_max_recompute_ratio) << ",\n"
        << "    \"rvar_stage_chunk_size\": " << grammar.rvar_stage_chunk_size << ",\n"
        << "    \"register_accum_utilization_cap\": " << format_json_double(grammar.register_accum_utilization_cap) << ",\n"
        << "    \"max_register_tile_dim\": " << grammar.max_register_tile_dim << ",\n"
        << "    \"small_rvar_unroll_max_extent\": " << grammar.small_rvar_unroll_max_extent << ",\n"
        << "    \"small_rvar_unroll_product_cap\": " << grammar.small_rvar_unroll_product_cap << ",\n"
        << "    \"max_unrolled_rvar_ast_ops\": " << grammar.max_unrolled_rvar_ast_ops << ",\n"
        << "    \"specialize_max_const_extent\": " << grammar.specialize_max_const_extent << ",\n"
        << "    \"clone_in_max_consumers\": " << grammar.clone_in_max_consumers << ",\n"
        << "    \"clone_in_max_recompute_ratio\": " << format_json_double(grammar.clone_in_max_recompute_ratio) << ",\n"
        << "    \"coprime_pad_max_overhead_ratio\": " << format_json_double(grammar.coprime_pad_max_overhead_ratio) << ",\n"
        << "    \"clamp_stage_min_saved_ops_per_byte\": " << format_json_double(grammar.clamp_stage_min_saved_ops_per_byte) << ",\n"
        << "    \"stack_alloc_max_bytes\": " << grammar.stack_alloc_max_bytes << ",\n"
        << "    \"stack_thread_fraction\": " << format_json_double(grammar.stack_thread_fraction) << ",\n"
        << "    \"min_parallel_work_ops\": " << grammar.min_parallel_work_ops << ",\n"
        << "    \"gpu_shared_utilization_cap\": " << format_json_double(grammar.gpu_shared_utilization_cap) << ",\n"
        << "    \"portable_gpu_max_workgroup\": " << grammar.portable_gpu_max_workgroup << ",\n"
        << "    \"gpu_thread_local_max_bytes\": " << grammar.gpu_thread_local_max_bytes << ",\n"
        << "    \"gpu_thread_local_max_recompute\": " << format_json_double(grammar.gpu_thread_local_max_recompute) << ",\n"
        << "    \"gpu_min_blocks_per_sm\": " << format_json_double(grammar.gpu_min_blocks_per_sm) << ",\n"
        << "    \"gpu_shared_stage_min_reuse\": " << format_json_double(grammar.gpu_shared_stage_min_reuse) << ",\n"
        << "    \"enable_reuse_matrix_axis\": " << (grammar.enable_reuse_matrix_axis ? "true" : "false") << ",\n"
        << "    \"enable_two_level_in_staging\": " << (grammar.enable_two_level_in_staging ? "true" : "false") << ",\n"
        << "    \"enable_narrow_simd_widening\": " << (grammar.enable_narrow_simd_widening ? "true" : "false") << ",\n"
        << "    \"enable_cpu_async\": " << (grammar.enable_cpu_async ? "true" : "false") << ",\n"
        << "    \"max_async_producers_per_subgraph\": " << grammar.max_async_producers_per_subgraph << ",\n"
        << "    \"enable_gpu_shared_async\": " << (grammar.enable_gpu_shared_async ? "true" : "false") << ",\n"
        << "    \"cpu_prefetch_offset\": " << grammar.cpu_prefetch_offset << ",\n"
        << "    \"gpu_max_registers_candidates\": [";
    for (size_t i = 0; i < grammar.gpu_max_registers_candidates.size(); ++i) {
        if (i > 0) {
            oss << ", ";
        }
        oss << grammar.gpu_max_registers_candidates[i];
    }
    oss << "]\n"
        << "  },\n"
        << "  \"pruner\": {\n"
        << "    \"l1d_utilization_cap\": " << format_json_double(pruner.l1d_utilization_cap) << ",\n"
        << "    \"l2_utilization_cap\": " << format_json_double(pruner.l2_utilization_cap) << ",\n"
        << "    \"l2_smt_contention_factor\": " << format_json_double(pruner.l2_smt_contention_factor) << ",\n"
        << "    \"tlb_utilization_cap\": " << format_json_double(pruner.tlb_utilization_cap) << ",\n"
        << "    \"register_unroll_utilization_cap\": " << format_json_double(pruner.register_unroll_utilization_cap) << ",\n"
        << "    \"register_total_utilization_cap\": " << format_json_double(pruner.register_total_utilization_cap) << ",\n"
        << "    \"max_rvar_unroll\": " << pruner.max_rvar_unroll << ",\n"
        << "    \"stack_hard_cap_bytes\": " << pruner.stack_hard_cap_bytes << ",\n"
        << "    \"histogram_simd_penalty\": " << format_json_double(pruner.histogram_simd_penalty) << ",\n"
        << "    \"strided_load_simd_penalty\": " << format_json_double(pruner.strided_load_simd_penalty) << ",\n"
        << "    \"cpu_parallel_barrier_ns\": " << format_json_double(pruner.cpu_parallel_barrier_ns) << ",\n"
        << "    \"cpu_per_task_dispatch_ns\": " << format_json_double(pruner.cpu_per_task_dispatch_ns) << ",\n"
        << "    \"gpu_kernel_launch_ns\": " << format_json_double(pruner.gpu_kernel_launch_ns) << ",\n"
        << "    \"tiny_serial_table_max_points\": " << pruner.tiny_serial_table_max_points << "\n"
        << "  },\n"
        << "  \"search\": {\n"
        << "    \"engine\": \"" << search_engine_to_string(search.engine) << "\",\n"
        << "    \"profiler_sleep_us\": " << search.profiler_sleep_us << ",\n"
        << "    \"llc_scrub_multiplier\": " << format_json_double(search.llc_scrub_multiplier) << ",\n"
        << "    \"phase3_reserve_fraction\": " << format_json_double(search.phase3_reserve_fraction) << ",\n"
        << "    \"phase3_min_reserve_sec\": " << format_json_double(search.phase3_min_reserve_sec) << ",\n"
        << "    \"skew_max_subgraphs\": " << search.skew_max_subgraphs << ",\n"
        << "    \"skew_share_threshold\": " << format_json_double(search.skew_share_threshold) << ",\n"
        << "    \"skew_ratio_threshold\": " << format_json_double(search.skew_ratio_threshold) << ",\n"
        << "    \"skew_top_candidates\": " << search.skew_top_candidates << ",\n"
        << "    \"cegar_low_utilization_ratio\": " << format_json_double(search.cegar_low_utilization_ratio) << ",\n"
        << "    \"cegar_recompute_ratio\": " << format_json_double(search.cegar_recompute_ratio) << ",\n"
        << "    \"cegar_inward_max_growth\": " << format_json_double(search.cegar_inward_max_growth) << ",\n"
        << "    \"cegar_high_alu_per_byte\": " << format_json_double(search.cegar_high_alu_per_byte) << ",\n"
        << "    \"cegar_low_alu_per_byte\": " << format_json_double(search.cegar_low_alu_per_byte) << ",\n"
        << "    \"surrogate_mode\": \"" << surrogate_mode_to_string(search.surrogate_mode) << "\",\n"
        << "    \"nnls_ridge_lambda\": " << format_json_double(search.nnls_ridge_lambda) << ",\n"
        << "    \"nnls_top_bottlenecks\": " << search.nnls_top_bottlenecks << ",\n"
        << "    \"nnls_max_neighbors\": " << search.nnls_max_neighbors << ",\n"
        << "    \"refine_freeze_share\": " << format_json_double(search.refine_freeze_share) << ",\n"
        << "    \"cegar_l2_subtile_factor\": " << search.cegar_l2_subtile_factor << ",\n"
        << "    \"equiv_proxy_threshold_bytes\": " << search.equiv_proxy_threshold_bytes << ",\n"
        << "    \"worker_per_cand_max_sec\": " << format_json_double(search.worker_per_cand_max_sec) << ",\n"
        << "    \"timing_min_sec\": " << format_json_double(search.timing_min_sec) << ",\n"
        << "    \"gpu_timing_min_sec\": " << format_json_double(search.gpu_timing_min_sec) << ",\n"
        << "    \"parallel_compile_workers\": " << search.parallel_compile_workers << ",\n"
        << "    \"enable_isolated_subgraph_eval\": " << (search.enable_isolated_subgraph_eval ? "true" : "false") << ",\n"
        << "    \"isolated_subgraph_min_func_graph_nodes\": " << search.isolated_subgraph_min_func_graph_nodes << "\n"
        << "  }\n"
        << "}\n";
    return oss.str();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
