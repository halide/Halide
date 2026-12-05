#include "PGASTuningConfig.h"

#include "JsonParser.h"

#include <cmath>
#include <fstream>
#include <sstream>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

namespace {

constexpr const char *kLabel = "PGASTuningConfig JSON";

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

// Applies optional `"dag"` JSON overrides into `*out`.
void parse_dag_tuning(const std::map<std::string, JsonValue> &dag, DAGTuningConfig *out) {
    json_read_int(dag, "dag", "default_spatial_extent", 1, &out->default_spatial_extent, kLabel);
    json_read_int(dag, "dag", "multiscale_min_pyramid_depth", 1, &out->multiscale_min_pyramid_depth, kLabel);
    json_read_int(dag, "dag", "multiscale_min_cut_bytes", 0, &out->multiscale_min_cut_bytes, kLabel);
    json_read_int(dag, "dag", "tiny_invariant_table_max_points", 0, &out->tiny_invariant_table_max_points, kLabel);
    json_read_int(dag, "dag", "large_dag_node_threshold", 1, &out->large_dag_node_threshold, kLabel);
    json_read_int(dag, "dag", "shared_helper_inline_max_ops", 0, &out->shared_helper_inline_max_ops, kLabel);
}

// Applies optional `"grammar"` JSON overrides into `*out`.
void parse_grammar_tuning(const std::map<std::string, JsonValue> &gr, GrammarTuningConfig *out) {
    json_read_int(gr, "grammar", "max_inlined_ast_ops", 1, &out->max_inlined_ast_ops, kLabel);
    json_read_int(gr, "grammar", "max_vector_multiple", 1, &out->max_vector_multiple, kLabel);
    json_read_int(gr, "grammar", "max_splits_per_axis", 1, &out->max_splits_per_axis, kLabel);
    json_read_positive_double(gr, "grammar", "parallel_deficit_core_mult", &out->parallel_deficit_core_mult, kLabel);
    json_read_int(gr, "grammar", "stack_alloc_max_bytes", 0, &out->stack_alloc_max_bytes, kLabel);
    json_read_int(gr, "grammar", "min_parallel_work_ops", 1, &out->min_parallel_work_ops, kLabel);
    json_read_positive_double(gr, "grammar", "gpu_shared_utilization_cap", &out->gpu_shared_utilization_cap, kLabel);
    json_read_int(gr, "grammar", "portable_gpu_max_workgroup", 32, &out->portable_gpu_max_workgroup, kLabel);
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

    json_read_nonneg_double(pr, "pruner", "cpu_parallel_barrier_ns", &out->cpu_parallel_barrier_ns);
    json_read_nonneg_double(pr, "pruner", "cpu_per_task_dispatch_ns", &out->cpu_per_task_dispatch_ns);
    json_read_nonneg_double(pr, "pruner", "gpu_kernel_launch_ns", &out->gpu_kernel_launch_ns);
    json_read_uint64(pr, "pruner", "tiny_serial_table_max_points", 0, &out->tiny_serial_table_max_points, kLabel);
}

// Applies optional `"search"` JSON overrides into `*out`.
void parse_search_tuning(const std::map<std::string, JsonValue> &sr, SearchTuningConfig *out) {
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

    json_read_positive_double(sr, "search", "worker_per_cand_timeout_fraction", &out->worker_per_cand_timeout_fraction, kLabel);
    json_read_positive_double(sr, "search", "worker_per_cand_min_sec", &out->worker_per_cand_min_sec, kLabel);
    json_read_positive_double(sr, "search", "worker_per_cand_max_sec", &out->worker_per_cand_max_sec, kLabel);
    json_read_nonneg_double(sr, "search", "skip_equiv_min_remaining_sec", &out->skip_equiv_min_remaining_sec);
}

}  // namespace

PGASTuningConfig PGASTuningConfig::load_from_json_file(const std::string &path) {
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

PGASTuningConfig PGASTuningConfig::parse_json(const std::string &json_str) {
    JsonParser parser(json_str, kLabel);
    JsonValue root_val = parser.parse_root_object();
    const auto &root = root_val.object_val;

    PGASTuningConfig cfg;
    if (const auto *dag = json_find_object(root, "dag", kLabel)) {
        parse_dag_tuning(*dag, &cfg.dag);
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

std::string PGASTuningConfig::to_json() const {
    std::ostringstream oss;
    oss << "{\n"
        << "  \"dag\": {\n"
        << "    \"default_spatial_extent\": " << dag.default_spatial_extent << ",\n"
        << "    \"multiscale_min_pyramid_depth\": " << dag.multiscale_min_pyramid_depth << ",\n"
        << "    \"multiscale_min_cut_bytes\": " << dag.multiscale_min_cut_bytes << ",\n"
        << "    \"tiny_invariant_table_max_points\": " << dag.tiny_invariant_table_max_points << ",\n"
        << "    \"large_dag_node_threshold\": " << dag.large_dag_node_threshold << ",\n"
        << "    \"shared_helper_inline_max_ops\": " << dag.shared_helper_inline_max_ops << "\n"
        << "  },\n"
        << "  \"grammar\": {\n"
        << "    \"max_inlined_ast_ops\": " << grammar.max_inlined_ast_ops << ",\n"
        << "    \"max_vector_multiple\": " << grammar.max_vector_multiple << ",\n"
        << "    \"max_splits_per_axis\": " << grammar.max_splits_per_axis << ",\n"
        << "    \"parallel_deficit_core_mult\": " << format_json_double(grammar.parallel_deficit_core_mult) << ",\n"
        << "    \"stack_alloc_max_bytes\": " << grammar.stack_alloc_max_bytes << ",\n"
        << "    \"min_parallel_work_ops\": " << grammar.min_parallel_work_ops << ",\n"
        << "    \"gpu_shared_utilization_cap\": " << format_json_double(grammar.gpu_shared_utilization_cap) << ",\n"
        << "    \"portable_gpu_max_workgroup\": " << grammar.portable_gpu_max_workgroup << "\n"
        << "  },\n"
        << "  \"pruner\": {\n"
        << "    \"l1d_utilization_cap\": " << format_json_double(pruner.l1d_utilization_cap) << ",\n"
        << "    \"l2_utilization_cap\": " << format_json_double(pruner.l2_utilization_cap) << ",\n"
        << "    \"l2_smt_contention_factor\": " << format_json_double(pruner.l2_smt_contention_factor) << ",\n"
        << "    \"tlb_utilization_cap\": " << format_json_double(pruner.tlb_utilization_cap) << ",\n"
        << "    \"register_unroll_utilization_cap\": " << format_json_double(pruner.register_unroll_utilization_cap) << ",\n"
        << "    \"register_total_utilization_cap\": " << format_json_double(pruner.register_total_utilization_cap) << ",\n"
        << "    \"max_rvar_unroll\": " << pruner.max_rvar_unroll << ",\n"
        << "    \"cpu_parallel_barrier_ns\": " << format_json_double(pruner.cpu_parallel_barrier_ns) << ",\n"
        << "    \"cpu_per_task_dispatch_ns\": " << format_json_double(pruner.cpu_per_task_dispatch_ns) << ",\n"
        << "    \"gpu_kernel_launch_ns\": " << format_json_double(pruner.gpu_kernel_launch_ns) << ",\n"
        << "    \"tiny_serial_table_max_points\": " << pruner.tiny_serial_table_max_points << "\n"
        << "  },\n"
        << "  \"search\": {\n"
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
        << "    \"worker_per_cand_timeout_fraction\": " << format_json_double(search.worker_per_cand_timeout_fraction) << ",\n"
        << "    \"worker_per_cand_min_sec\": " << format_json_double(search.worker_per_cand_min_sec) << ",\n"
        << "    \"worker_per_cand_max_sec\": " << format_json_double(search.worker_per_cand_max_sec) << ",\n"
        << "    \"skip_equiv_min_remaining_sec\": " << format_json_double(search.skip_equiv_min_remaining_sec) << "\n"
        << "  }\n"
        << "}\n";
    return oss.str();
}

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
