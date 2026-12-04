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

bool json_read_int_array(const std::map<std::string, JsonValue> &obj,
                         const char *section,
                         const char *key,
                         int min_elem,
                         std::vector<int> *out) {
    auto it = obj.find(key);
    if (it == obj.end()) {
        return false;
    }
    const JsonValue &v = it->second;
    user_assert(v.type == JsonType::Array && !v.array_val.empty())
        << "ProfileGuided: expected non-empty integer array for '" << section << "." << key
        << "' in " << kLabel << "\n";
    std::vector<int> vals;
    vals.reserve(v.array_val.size());
    for (const JsonValue &elem : v.array_val) {
        user_assert(elem.type == JsonType::Number && elem.has_int)
            << "ProfileGuided: expected integer elements in '" << section << "." << key
            << "' in " << kLabel << "\n";
        user_assert(elem.int_val >= min_elem && elem.int_val <= 1048576)
            << "ProfileGuided: element " << elem.int_val << " out of bounds in '"
            << section << "." << key << "' in " << kLabel << "\n";
        vals.push_back(static_cast<int>(elem.int_val));
    }
    *out = std::move(vals);
    return true;
}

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

std::string format_int_array(const std::vector<int> &arr) {
    std::ostringstream oss;
    oss << "[";
    for (size_t i = 0; i < arr.size(); ++i) {
        if (i > 0) {
            oss << ", ";
        }
        oss << arr[i];
    }
    oss << "]";
    return oss.str();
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
        json_read_int(*dag, "dag", "default_spatial_extent", 1, &cfg.dag.default_spatial_extent, kLabel);
        json_read_int(*dag, "dag", "multiscale_min_pyramid_depth", 1, &cfg.dag.multiscale_min_pyramid_depth, kLabel);
        json_read_int(*dag, "dag", "multiscale_min_cut_bytes", 0, &cfg.dag.multiscale_min_cut_bytes, kLabel);
        json_read_int(*dag, "dag", "tiny_invariant_table_max_points", 0, &cfg.dag.tiny_invariant_table_max_points, kLabel);
        json_read_int(*dag, "dag", "large_dag_node_threshold", 1, &cfg.dag.large_dag_node_threshold, kLabel);
        json_read_int(*dag, "dag", "shared_helper_inline_max_ops", 0, &cfg.dag.shared_helper_inline_max_ops, kLabel);
    }

    if (const auto *gr = json_find_object(root, "grammar", kLabel)) {
        json_read_int(*gr, "grammar", "input_wrapper_inline_max_ops", 0, &cfg.grammar.input_wrapper_inline_max_ops, kLabel);
        json_read_int(*gr, "grammar", "cpu_host_ast_op_cap", 1, &cfg.grammar.cpu_host_ast_op_cap, kLabel);
        json_read_int(*gr, "grammar", "gpu_host_ast_op_cap", 1, &cfg.grammar.gpu_host_ast_op_cap, kLabel);
        json_read_int(*gr, "grammar", "high_dim_host_ast_op_cap", 1, &cfg.grammar.high_dim_host_ast_op_cap, kLabel);
        json_read_int(*gr, "grammar", "baseline_inline_max_ops", 0, &cfg.grammar.baseline_inline_max_ops, kLabel);
        json_read_int(*gr, "grammar", "conservative_inline_max_ops", 0, &cfg.grammar.conservative_inline_max_ops, kLabel);
        json_read_int(*gr, "grammar", "balanced_inline_max_ops", 0, &cfg.grammar.balanced_inline_max_ops, kLabel);
        json_read_int(*gr, "grammar", "aggressive_inline_max_ops", 0, &cfg.grammar.aggressive_inline_max_ops, kLabel);

        json_read_int(*gr, "grammar", "aggressive_stencil_hop_cap", 1, &cfg.grammar.aggressive_stencil_hop_cap, kLabel);
        json_read_int(*gr, "grammar", "aggressive_total_hop_cap", 1, &cfg.grammar.aggressive_total_hop_cap, kLabel);
        json_read_int(*gr, "grammar", "balanced_stencil_hop_cap", 1, &cfg.grammar.balanced_stencil_hop_cap, kLabel);
        json_read_int(*gr, "grammar", "balanced_light_total_hop_cap", 1, &cfg.grammar.balanced_light_total_hop_cap, kLabel);
        json_read_int(*gr, "grammar", "balanced_heavy_total_hop_cap", 1, &cfg.grammar.balanced_heavy_total_hop_cap, kLabel);
        json_read_int(*gr, "grammar", "sliding_stencil_hop_cap", 1, &cfg.grammar.sliding_stencil_hop_cap, kLabel);
        json_read_int(*gr, "grammar", "sliding_light_total_hop_cap", 1, &cfg.grammar.sliding_light_total_hop_cap, kLabel);
        json_read_int(*gr, "grammar", "sliding_heavy_total_hop_cap", 1, &cfg.grammar.sliding_heavy_total_hop_cap, kLabel);
        json_read_int(*gr, "grammar", "high_dim_stencil_hop_cap", 1, &cfg.grammar.high_dim_stencil_hop_cap, kLabel);
        json_read_int(*gr, "grammar", "high_dim_total_hop_cap", 1, &cfg.grammar.high_dim_total_hop_cap, kLabel);

        json_read_int(*gr, "grammar", "stack_alloc_max_bytes", 0, &cfg.grammar.stack_alloc_max_bytes, kLabel);
        json_read_int(*gr, "grammar", "min_parallel_points", 1, &cfg.grammar.min_parallel_points, kLabel);
        json_read_int(*gr, "grammar", "min_parallel_work_ops", 1, &cfg.grammar.min_parallel_work_ops, kLabel);
        json_read_int(*gr, "grammar", "wide_vec_max_alu_ops", 0, &cfg.grammar.wide_vec_max_alu_ops, kLabel);
        json_read_int(*gr, "grammar", "vertical_unroll_min_alu_ops", 0, &cfg.grammar.vertical_unroll_min_alu_ops, kLabel);

        json_read_positive_double(*gr, "grammar", "gpu_shared_utilization_cap", &cfg.grammar.gpu_shared_utilization_cap, kLabel);
        json_read_int(*gr, "grammar", "portable_gpu_max_workgroup", 32, &cfg.grammar.portable_gpu_max_workgroup, kLabel);

        json_read_int_array(*gr, "grammar", "cpu_strip_heights", 1, &cfg.grammar.cpu_strip_heights);
        json_read_int_array(*gr, "grammar", "checkpoint_spans", 2, &cfg.grammar.checkpoint_spans);
    }

    if (const auto *pr = json_find_object(root, "pruner", kLabel)) {
        json_read_positive_double(*pr, "pruner", "l1d_utilization_cap", &cfg.pruner.l1d_utilization_cap, kLabel);
        json_read_positive_double(*pr, "pruner", "l2_utilization_cap", &cfg.pruner.l2_utilization_cap, kLabel);
        json_read_positive_double(*pr, "pruner", "l2_smt_contention_factor", &cfg.pruner.l2_smt_contention_factor, kLabel);
        json_read_positive_double(*pr, "pruner", "tlb_utilization_cap", &cfg.pruner.tlb_utilization_cap, kLabel);
        json_read_positive_double(*pr, "pruner", "register_unroll_utilization_cap", &cfg.pruner.register_unroll_utilization_cap, kLabel);
        json_read_positive_double(*pr, "pruner", "register_total_utilization_cap", &cfg.pruner.register_total_utilization_cap, kLabel);
        json_read_int(*pr, "pruner", "max_rvar_unroll", 1, &cfg.pruner.max_rvar_unroll, kLabel);

        json_read_nonneg_double(*pr, "pruner", "roofline_memory_bound_ridge_ratio", &cfg.pruner.roofline_memory_bound_ridge_ratio);
        json_read_positive_double(*pr, "pruner", "roofline_fusion_tolerance", &cfg.pruner.roofline_fusion_tolerance, kLabel);
        json_read_positive_double(*pr, "pruner", "fused_archetype_preference_ratio", &cfg.pruner.fused_archetype_preference_ratio, kLabel);

        json_read_nonneg_double(*pr, "pruner", "cpu_parallel_barrier_ns", &cfg.pruner.cpu_parallel_barrier_ns);
        json_read_nonneg_double(*pr, "pruner", "cpu_per_task_dispatch_ns", &cfg.pruner.cpu_per_task_dispatch_ns);
        json_read_nonneg_double(*pr, "pruner", "gpu_kernel_launch_ns", &cfg.pruner.gpu_kernel_launch_ns);
        json_read_uint64(*pr, "pruner", "tiny_serial_table_max_points", 0, &cfg.pruner.tiny_serial_table_max_points, kLabel);
    }

    if (const auto *sr = json_find_object(root, "search", kLabel)) {
        json_read_int(*sr, "search", "profiler_sleep_us", 10, &cfg.search.profiler_sleep_us, kLabel);
        json_read_nonneg_double(*sr, "search", "llc_scrub_multiplier", &cfg.search.llc_scrub_multiplier);
        json_read_nonneg_double(*sr, "search", "phase3_reserve_fraction", &cfg.search.phase3_reserve_fraction);
        json_read_nonneg_double(*sr, "search", "phase3_min_reserve_sec", &cfg.search.phase3_min_reserve_sec);

        json_read_int(*sr, "search", "skew_max_subgraphs", 1, &cfg.search.skew_max_subgraphs, kLabel);
        json_read_nonneg_double(*sr, "search", "skew_share_threshold", &cfg.search.skew_share_threshold);
        json_read_positive_double(*sr, "search", "skew_ratio_threshold", &cfg.search.skew_ratio_threshold, kLabel);
        json_read_int(*sr, "search", "skew_top_candidates", 1, &cfg.search.skew_top_candidates, kLabel);

        json_read_positive_double(*sr, "search", "recompute_hoist_ratio", &cfg.search.recompute_hoist_ratio, kLabel);
        json_read_positive_double(*sr, "search", "inward_fusion_max_growth", &cfg.search.inward_fusion_max_growth, kLabel);
        json_read_positive_double(*sr, "search", "under_parallel_task_mult", &cfg.search.under_parallel_task_mult, kLabel);
        json_read_positive_double(*sr, "search", "under_parallel_thread_ratio", &cfg.search.under_parallel_thread_ratio, kLabel);

        json_read_nonneg_double(*sr, "search", "nnls_ridge_lambda", &cfg.search.nnls_ridge_lambda);
        json_read_int(*sr, "search", "nnls_top_bottlenecks", 1, &cfg.search.nnls_top_bottlenecks, kLabel);
        json_read_int(*sr, "search", "nnls_max_neighbors", 1, &cfg.search.nnls_max_neighbors, kLabel);

        json_read_positive_double(*sr, "search", "worker_per_cand_timeout_fraction", &cfg.search.worker_per_cand_timeout_fraction, kLabel);
        json_read_positive_double(*sr, "search", "worker_per_cand_min_sec", &cfg.search.worker_per_cand_min_sec, kLabel);
        json_read_positive_double(*sr, "search", "worker_per_cand_max_sec", &cfg.search.worker_per_cand_max_sec, kLabel);
        json_read_nonneg_double(*sr, "search", "skip_equiv_min_remaining_sec", &cfg.search.skip_equiv_min_remaining_sec);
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
        << "    \"input_wrapper_inline_max_ops\": " << grammar.input_wrapper_inline_max_ops << ",\n"
        << "    \"cpu_host_ast_op_cap\": " << grammar.cpu_host_ast_op_cap << ",\n"
        << "    \"gpu_host_ast_op_cap\": " << grammar.gpu_host_ast_op_cap << ",\n"
        << "    \"high_dim_host_ast_op_cap\": " << grammar.high_dim_host_ast_op_cap << ",\n"
        << "    \"baseline_inline_max_ops\": " << grammar.baseline_inline_max_ops << ",\n"
        << "    \"conservative_inline_max_ops\": " << grammar.conservative_inline_max_ops << ",\n"
        << "    \"balanced_inline_max_ops\": " << grammar.balanced_inline_max_ops << ",\n"
        << "    \"aggressive_inline_max_ops\": " << grammar.aggressive_inline_max_ops << ",\n"
        << "    \"aggressive_stencil_hop_cap\": " << grammar.aggressive_stencil_hop_cap << ",\n"
        << "    \"aggressive_total_hop_cap\": " << grammar.aggressive_total_hop_cap << ",\n"
        << "    \"balanced_stencil_hop_cap\": " << grammar.balanced_stencil_hop_cap << ",\n"
        << "    \"balanced_light_total_hop_cap\": " << grammar.balanced_light_total_hop_cap << ",\n"
        << "    \"balanced_heavy_total_hop_cap\": " << grammar.balanced_heavy_total_hop_cap << ",\n"
        << "    \"sliding_stencil_hop_cap\": " << grammar.sliding_stencil_hop_cap << ",\n"
        << "    \"sliding_light_total_hop_cap\": " << grammar.sliding_light_total_hop_cap << ",\n"
        << "    \"sliding_heavy_total_hop_cap\": " << grammar.sliding_heavy_total_hop_cap << ",\n"
        << "    \"high_dim_stencil_hop_cap\": " << grammar.high_dim_stencil_hop_cap << ",\n"
        << "    \"high_dim_total_hop_cap\": " << grammar.high_dim_total_hop_cap << ",\n"
        << "    \"stack_alloc_max_bytes\": " << grammar.stack_alloc_max_bytes << ",\n"
        << "    \"min_parallel_points\": " << grammar.min_parallel_points << ",\n"
        << "    \"min_parallel_work_ops\": " << grammar.min_parallel_work_ops << ",\n"
        << "    \"wide_vec_max_alu_ops\": " << grammar.wide_vec_max_alu_ops << ",\n"
        << "    \"vertical_unroll_min_alu_ops\": " << grammar.vertical_unroll_min_alu_ops << ",\n"
        << "    \"gpu_shared_utilization_cap\": " << format_json_double(grammar.gpu_shared_utilization_cap) << ",\n"
        << "    \"portable_gpu_max_workgroup\": " << grammar.portable_gpu_max_workgroup << ",\n"
        << "    \"cpu_strip_heights\": " << format_int_array(grammar.cpu_strip_heights) << ",\n"
        << "    \"checkpoint_spans\": " << format_int_array(grammar.checkpoint_spans) << "\n"
        << "  },\n"
        << "  \"pruner\": {\n"
        << "    \"l1d_utilization_cap\": " << format_json_double(pruner.l1d_utilization_cap) << ",\n"
        << "    \"l2_utilization_cap\": " << format_json_double(pruner.l2_utilization_cap) << ",\n"
        << "    \"l2_smt_contention_factor\": " << format_json_double(pruner.l2_smt_contention_factor) << ",\n"
        << "    \"tlb_utilization_cap\": " << format_json_double(pruner.tlb_utilization_cap) << ",\n"
        << "    \"register_unroll_utilization_cap\": " << format_json_double(pruner.register_unroll_utilization_cap) << ",\n"
        << "    \"register_total_utilization_cap\": " << format_json_double(pruner.register_total_utilization_cap) << ",\n"
        << "    \"max_rvar_unroll\": " << pruner.max_rvar_unroll << ",\n"
        << "    \"roofline_memory_bound_ridge_ratio\": " << format_json_double(pruner.roofline_memory_bound_ridge_ratio) << ",\n"
        << "    \"roofline_fusion_tolerance\": " << format_json_double(pruner.roofline_fusion_tolerance) << ",\n"
        << "    \"fused_archetype_preference_ratio\": " << format_json_double(pruner.fused_archetype_preference_ratio) << ",\n"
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
        << "    \"recompute_hoist_ratio\": " << format_json_double(search.recompute_hoist_ratio) << ",\n"
        << "    \"inward_fusion_max_growth\": " << format_json_double(search.inward_fusion_max_growth) << ",\n"
        << "    \"under_parallel_task_mult\": " << format_json_double(search.under_parallel_task_mult) << ",\n"
        << "    \"under_parallel_thread_ratio\": " << format_json_double(search.under_parallel_thread_ratio) << ",\n"
        << "    \"nnls_ridge_lambda\": " << format_json_double(search.nnls_ridge_lambda) << ",\n"
        << "    \"nnls_top_bottlenecks\": " << search.nnls_top_bottlenecks << ",\n"
        << "    \"nnls_max_neighbors\": " << search.nnls_max_neighbors << ",\n"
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
