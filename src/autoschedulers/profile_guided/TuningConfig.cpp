#include "TuningConfig.h"

#include "ASLog.h"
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
struct Positive {};     // finite number > 0
struct NonNegative {};  // finite number >= 0
struct IntRange {
    int min_val;
    int max_val;
};

// Each visit() lists a section's fields in canonical order with their validation rule.
// The same list drives parsing (`FieldReader`) and serialization (`FieldWriter`).
template<typename V>
void visit(FuncGraphTuningConfig &c, V &&v) {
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
}

template<typename V>
void visit(GrammarTuningConfig &c, V &&v) {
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
    v("sliding_l1_segment_mult", c.sliding_l1_segment_mult, Positive{});
    v("apron_checkpoint_max_ratio", c.apron_checkpoint_max_ratio, Positive{});
    v("apron_checkpoint_min_points", c.apron_checkpoint_min_points, 1);
    v("coarse_recompute_min_points", c.coarse_recompute_min_points, 1);
    v("coarse_recompute_multistage_ratio", c.coarse_recompute_multistage_ratio, Positive{});
    v("coarse_recompute_heavy_alu_ops", c.coarse_recompute_heavy_alu_ops, 1);
    v("coarse_recompute_heavy_ratio", c.coarse_recompute_heavy_ratio, Positive{});
    v("coarse_recompute_max_ratio", c.coarse_recompute_max_ratio, Positive{});
    v("gather_reorder_max_small_extent", c.gather_reorder_max_small_extent, 1);
    v("rvar_fusion_max_recompute_ratio", c.rvar_fusion_max_recompute_ratio, Positive{});
    v("rvar_stage_chunk_size", c.rvar_stage_chunk_size, 2);
    v("register_accum_utilization_cap", c.register_accum_utilization_cap, Positive{});
    v("max_register_tile_dim", c.max_register_tile_dim, 1);
    v("small_rvar_unroll_max_extent", c.small_rvar_unroll_max_extent, 1);
    v("small_rvar_unroll_product_cap", c.small_rvar_unroll_product_cap, 1);
    v("max_unrolled_rvar_ast_ops", c.max_unrolled_rvar_ast_ops, 16);
    v("specialize_max_const_extent", c.specialize_max_const_extent, 0);
    v("clone_in_max_consumers", c.clone_in_max_consumers, 0);
    v("clone_in_max_recompute_ratio", c.clone_in_max_recompute_ratio, Positive{});
    v("coprime_pad_max_overhead_ratio", c.coprime_pad_max_overhead_ratio, NonNegative{});
    v("clamp_stage_min_saved_ops_per_byte", c.clamp_stage_min_saved_ops_per_byte, NonNegative{});
    v("stack_alloc_max_bytes", c.stack_alloc_max_bytes, 0);
    v("stack_thread_fraction", c.stack_thread_fraction, Positive{});
    v("min_parallel_work_ops", c.min_parallel_work_ops, 1);
    v("gpu_shared_utilization_cap", c.gpu_shared_utilization_cap, Positive{});
    v("portable_gpu_max_workgroup", c.portable_gpu_max_workgroup, 32);
    v("gpu_thread_local_max_bytes", c.gpu_thread_local_max_bytes, 16);
    v("gpu_thread_local_max_recompute", c.gpu_thread_local_max_recompute, Positive{});
    v("gpu_min_blocks_per_sm", c.gpu_min_blocks_per_sm, Positive{});
    v("gpu_shared_stage_min_reuse", c.gpu_shared_stage_min_reuse, Positive{});
    v("enable_reuse_matrix_axis", c.enable_reuse_matrix_axis);
    v("enable_two_level_in_staging", c.enable_two_level_in_staging);
    v("enable_narrow_simd_widening", c.enable_narrow_simd_widening);
    v("enable_cpu_async", c.enable_cpu_async);
    v("max_async_producers_per_subgraph", c.max_async_producers_per_subgraph, 0);
    v("enable_gpu_shared_async", c.enable_gpu_shared_async);
    v("cpu_prefetch_offset", c.cpu_prefetch_offset, 0);
    v("gpu_max_registers_candidates", c.gpu_max_registers_candidates, IntRange{16, 255});
}

template<typename V>
void visit(PrunerTuningConfig &c, V &&v) {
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
}

template<typename V>
void visit(SearchTuningConfig &c, V &&v) {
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
    v("parallel_compile_workers", c.parallel_compile_workers, 0);
    v("enable_isolated_subgraph_eval", c.enable_isolated_subgraph_eval);
    v("isolated_subgraph_min_func_graph_nodes", c.isolated_subgraph_min_func_graph_nodes, 1);
}

// Calls `f(name, section)` for each top-level section in canonical order.
template<typename F>
void for_each_section(TuningConfig &cfg, F &&f) {
    f("func_graph", cfg.func_graph);
    f("grammar", cfg.grammar);
    f("pruner", cfg.pruner);
    f("search", cfg.search);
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

// Appends `"key": value` lines of one section to `oss`, comma-separated.
class FieldWriter {
    std::ostringstream &oss;
    bool first = true;

    std::ostringstream &key(const char *k) {
        oss << (first ? "" : ",\n") << "    \"" << k << "\": ";
        first = false;
        return oss;
    }

public:
    explicit FieldWriter(std::ostringstream &oss)
        : oss(oss) {
    }

    void operator()(const char *k, int f, int) {
        key(k) << f;
    }
    void operator()(const char *k, uint64_t f, uint64_t) {
        key(k) << f;
    }
    void operator()(const char *k, double f, Positive) {
        key(k) << format_json_double(f);
    }
    void operator()(const char *k, double f, NonNegative) {
        key(k) << format_json_double(f);
    }
    void operator()(const char *k, bool f) {
        key(k) << (f ? "true" : "false");
    }
    void operator()(const char *k, SurrogateMode f) {
        key(k) << "\"" << surrogate_mode_to_string(f) << "\"";
    }
    void operator()(const char *k, const std::vector<int> &f, IntRange) {
        key(k) << "[";
        for (size_t i = 0; i < f.size(); ++i) {
            oss << (i > 0 ? ", " : "") << f[i];
        }
        oss << "]";
    }
};

// Pruner key names that were merged into identical grammar knobs. They are still accepted
// (the grammar key wins when both are set) and will be removed in a later release.
struct DeprecatedAlias {
    const char *section;
    const char *key;
    const char *grammar_key;
    double GrammarTuningConfig::*field;
};

constexpr DeprecatedAlias kDeprecatedAliases[] = {
    {"pruner", "l1d_utilization_cap", "l1d_budget_fraction", &GrammarTuningConfig::l1d_budget_fraction},
    {"pruner", "l2_utilization_cap", "l2_budget_fraction", &GrammarTuningConfig::l2_budget_fraction},
    {"pruner", "l2_smt_contention_factor", "l2_smt_sharer_factor", &GrammarTuningConfig::l2_smt_sharer_factor},
    {"pruner", "register_unroll_utilization_cap", "register_accum_utilization_cap",
     &GrammarTuningConfig::register_accum_utilization_cap},
};

bool is_deprecated_alias(const std::string &section, const std::string &key) {
    for (const DeprecatedAlias &a : kDeprecatedAliases) {
        if (section == a.section && key == a.key) {
            return true;
        }
    }
    return false;
}

void apply_deprecated_aliases(const std::map<std::string, JsonValue> &root, GrammarTuningConfig *grammar) {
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
    std::ostringstream oss;
    oss << "{";
    bool first_section = true;
    for_each_section(cfg, [&](const char *name, auto &section) {
        oss << (first_section ? "\n" : "\n  },\n") << "  \"" << name << "\": {\n";
        first_section = false;
        visit(section, FieldWriter(oss));
    });
    oss << "\n  }\n}\n";
    return oss.str();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
