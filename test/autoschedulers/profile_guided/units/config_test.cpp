// Unit tests for Sha256Hasher, TuningConfig, and Options parsing.

#include "pgas_test_util.h"

#include "Config.h"
#include "analysis/Analyzer.h"
#include "hardware/Profile.h"
#include "schedule/Emitter.h"
#include "schedule/Schedule.h"
#include "synthesis/Candidates.h"
#include "util/Sha256.h"

#include <set>

namespace {

PGAS_TEST(sha256_known_digests) {
    PGAS_CHECK(sha256_hex("") ==
               "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    PGAS_CHECK(sha256_hex("abc") ==
               "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    return true;
}

// Test TuningConfig default serialization, partial JSON override, and file loading.
PGAS_TEST(tuning_config_json_defaults_overrides_and_file) {
    TuningConfig def_cfg;
    TuningConfig rt_cfg = TuningConfig::parse_json(def_cfg.to_json());
    PGAS_CHECK(rt_cfg.to_json() == def_cfg.to_json());
    PGAS_CHECK(rt_cfg.grammar.max_inlined_ast_ops == 64);

    const std::string override_json = R"({
        "func_graph": { "multiscale_min_pyramid_depth": 4 },
        "grammar": { "max_inlined_ast_ops": 80, "max_splits_per_axis": 8 },
        "pruner": { "l1d_utilization_cap": 0.80 },
        "search": { "nnls_ridge_lambda": 2.5, "cegar_low_utilization_ratio": 0.60 }
    })";
    TuningConfig custom_cfg = TuningConfig::parse_json(override_json);
    PGAS_CHECK(custom_cfg.func_graph.multiscale_min_pyramid_depth == 4);
    PGAS_CHECK(custom_cfg.func_graph.default_spatial_extent == 1024);
    PGAS_CHECK(custom_cfg.grammar.max_inlined_ast_ops == 80);
    PGAS_CHECK(custom_cfg.grammar.max_splits_per_axis == 8);
    // Deprecated pruner alias of grammar.l1d_budget_fraction; the grammar key wins when both are set.
    PGAS_CHECK(std::abs(custom_cfg.grammar.l1d_budget_fraction - 0.80) < 1e-9);
    const TuningConfig both_cfg = TuningConfig::parse_json(
        R"({"grammar": {"l2_budget_fraction": 0.7}, "pruner": {"l2_utilization_cap": 0.5}})");
    PGAS_CHECK(std::abs(both_cfg.grammar.l2_budget_fraction - 0.7) < 1e-9);
    PGAS_CHECK(std::abs(custom_cfg.search.nnls_ridge_lambda - 2.5) < 1e-9);
    PGAS_CHECK(std::abs(custom_cfg.search.cegar_low_utilization_ratio - 0.60) < 1e-9);

    std::filesystem::path tmp_cfg_path = std::filesystem::temp_directory_path() / "halide_pgas_test_cfg.json";
    {
        std::ofstream ofs(tmp_cfg_path, std::ios::out | std::ios::binary | std::ios::trunc);
        PGAS_CHECK(ofs.good());
        const std::string txt = custom_cfg.to_json();
        ofs.write(txt.data(), static_cast<std::streamsize>(txt.size()));
        PGAS_CHECK(ofs.good());
    }
    AutoschedulerParams params("ProfileGuided", {{"config", tmp_cfg_path.string()}});
    Options parsed_opts = Options::parse(params);
    PGAS_CHECK(parsed_opts.tuning.grammar.max_inlined_ast_ops == 80);
    std::filesystem::remove(tmp_cfg_path);
    return true;
}

// Verify the `"func_graph"` section and its node-count field names parse.
PGAS_TEST(func_graph_tuning_keys_parse) {
    const TuningConfig fg_cfg = TuningConfig::parse_json(R"({
        "func_graph": {
            "value_bounds_max_func_graph_nodes": 60,
            "large_func_graph_node_threshold": 72
        },
        "search": {
            "isolated_subgraph_min_func_graph_nodes": 18
        }
    })");
    PGAS_CHECK(fg_cfg.func_graph.value_bounds_max_func_graph_nodes == 60);
    PGAS_CHECK(fg_cfg.func_graph.large_func_graph_node_threshold == 72);
    PGAS_CHECK(fg_cfg.search.isolated_subgraph_min_func_graph_nodes == 18);
    return true;
}

// Unknown TuningConfig JSON keys (e.g. retired skew/phase3 knobs) are logged and ignored.
PGAS_TEST(unknown_tuning_config_keys_are_ignored) {
    const TuningConfig gcfg = TuningConfig::parse_json(
        R"({"search": {"skew_max_subgraphs": 32, "phase3_reserve_fraction": 0.4}})");
    PGAS_CHECK(gcfg.to_json() == TuningConfig{}.to_json());
    return true;
}

// Verify TacticsConfig priorities parse, serialize, and round-trip.
PGAS_TEST(tactics_config_json_overrides) {
    const TuningConfig tcfg = TuningConfig::parse_json(R"({
        "tactics": {
            "slice_pyramid_hoist_priority": -900000,
            "sibling_fusion_priority": -35000,
            "local_rewrite_priority": -5000,
            "fallback_l1d_budget_bytes": 16384,
            "fallback_l2_budget_bytes": 131072,
            "fallback_stack_budget_bytes": 8192,
            "fallback_gpu_shared_budget_bytes": 49152,
            "beam_max_depth": 3,
            "beam_min_width": 4,
            "beam_max_width": 10,
            "beam_max_expansions": 64,
            "beam_depth0_share": 0.7,
            "beam_large_dag_nodes": 48,
            "beam_depth1_rounds_per_tactic": 6,
            "beam_depth2_rounds_per_tactic": 3,
            "gpu_inline_small_alu_ops": 12,
            "max_register_bound_extent": 32
        }
    })");
    PGAS_CHECK(std::abs(tcfg.tactics.slice_pyramid_hoist_priority - (-900000.0)) < 1e-9);
    PGAS_CHECK(std::abs(tcfg.tactics.sibling_fusion_priority - (-35000.0)) < 1e-9);
    PGAS_CHECK(std::abs(tcfg.tactics.local_rewrite_priority - (-5000.0)) < 1e-9);
    PGAS_CHECK(std::abs(tcfg.tactics.matrix_tile_priority - (-400000.0)) < 1e-9);
    PGAS_CHECK(tcfg.tactics.fallback_l1d_budget_bytes == 16384);
    PGAS_CHECK(tcfg.tactics.fallback_l2_budget_bytes == 131072);
    PGAS_CHECK(tcfg.tactics.fallback_stack_budget_bytes == 8192);
    PGAS_CHECK(tcfg.tactics.fallback_gpu_shared_budget_bytes == 49152);
    PGAS_CHECK(tcfg.tactics.beam_max_depth == 3);
    PGAS_CHECK(tcfg.tactics.beam_min_width == 4);
    PGAS_CHECK(tcfg.tactics.beam_max_width == 10);
    PGAS_CHECK(tcfg.tactics.beam_max_expansions == 64);
    PGAS_CHECK(std::abs(tcfg.tactics.beam_depth0_share - 0.7) < 1e-9);
    PGAS_CHECK(tcfg.tactics.beam_large_dag_nodes == 48);
    PGAS_CHECK(tcfg.tactics.beam_depth1_rounds_per_tactic == 6);
    PGAS_CHECK(tcfg.tactics.beam_depth2_rounds_per_tactic == 3);
    PGAS_CHECK(tcfg.tactics.gpu_inline_small_alu_ops == 12);
    PGAS_CHECK(tcfg.tactics.max_register_bound_extent == 32);
    PGAS_CHECK(TuningConfig::parse_json(tcfg.to_json()).to_json() == tcfg.to_json());
    return true;
}

// Verify ScheduleDirective registry completeness, JSON/CLI parsing, and schedule enforcement.
PGAS_TEST(allowed_directives_config_cli_and_enforcement) {
    // Every ScheduleDirective enum entry has a unique name that round-trips.
    std::set<std::string> names;
    uint64_t all_bits = 0;
    for (const DirectiveNameEntry &e : kScheduleDirectiveNames) {
        PGAS_CHECK(e.name != nullptr && e.name[0] != '\0');
        PGAS_CHECK(names.insert(e.name).second);
        const auto parsed = parse_schedule_directive_name(e.name);
        PGAS_CHECK(parsed.has_value() && *parsed == e.value);
        all_bits |= directive_bit(e.value);
    }
    PGAS_CHECK(all_bits == kAllDirectivesMask);
    PGAS_CHECK(!parse_schedule_directive_name("not_a_halide_directive").has_value());

    // Default config allows all directives.
    TuningConfig def_cfg;
    PGAS_CHECK(is_all_directives_allowed(def_cfg.grammar));
    PGAS_CHECK(is_directive_allowed(def_cfg.grammar, ScheduleDirective::Parallel));
    PGAS_CHECK(is_directive_allowed(def_cfg.grammar, ScheduleDirective::ComputeAt));

    // JSON array and single string forms parse cleanly.
    const TuningConfig restricted = TuningConfig::parse_json(
        R"({"grammar": {"allowed_directives": ["compute_root", "split", "reorder", "vectorize"]}})");
    PGAS_CHECK(!is_all_directives_allowed(restricted.grammar));
    PGAS_CHECK(is_directive_allowed(restricted.grammar, ScheduleDirective::ComputeRoot));
    PGAS_CHECK(is_directive_allowed(restricted.grammar, ScheduleDirective::Split));
    PGAS_CHECK(is_directive_allowed(restricted.grammar, ScheduleDirective::Vectorize));
    PGAS_CHECK(!is_directive_allowed(restricted.grammar, ScheduleDirective::Parallel));
    PGAS_CHECK(!is_directive_allowed(restricted.grammar, ScheduleDirective::Unroll));
    PGAS_CHECK(!is_directive_allowed(restricted.grammar, ScheduleDirective::ComputeAt));
    PGAS_CHECK(!is_directive_allowed(restricted.grammar, ScheduleDirective::StoreAt));

    const TuningConfig str_all = TuningConfig::parse_json(
        R"({"grammar": {"allowed_directives": "all"}})");
    PGAS_CHECK(is_all_directives_allowed(str_all.grammar));

    // CLI override parses comma-separated directive names.
    AutoschedulerParams params(
        "ProfileGuided",
        {{"allowed_directives", "compute_root, split, vectorize"}});
    Options opts = Options::parse(params);
    PGAS_CHECK(!is_all_directives_allowed(opts.tuning.grammar));
    PGAS_CHECK(is_directive_allowed(opts.tuning.grammar, ScheduleDirective::ComputeRoot));
    PGAS_CHECK(is_directive_allowed(opts.tuning.grammar, ScheduleDirective::Split));
    PGAS_CHECK(is_directive_allowed(opts.tuning.grammar, ScheduleDirective::Vectorize));
    PGAS_CHECK(!is_directive_allowed(opts.tuning.grammar, ScheduleDirective::Parallel));

    // End-to-end enforcement: synthesize candidates on a 2-stage blur with a restricted allow-list
    // and verify disallowed directives never appear in the resulting ScheduleTrees or `.schedule.h`.
    ImageParam in(Float(32), 2, "in");
    in.dim(0).set_estimate(0, 256);
    in.dim(1).set_estimate(0, 256);
    Var x("x"), y("y");
    Func clamped = BoundaryConditions::repeat_edge(in);
    Func blur_x("blur_x"), blur_y("blur_y");
    blur_x(x, y) = (clamped(x - 1, y) + clamped(x, y) + clamped(x + 1, y)) / 3.0f;
    blur_y(x, y) = (blur_x(x, y - 1) + blur_x(x, y) + blur_x(x, y + 1)) / 3.0f;
    blur_y.set_estimates({{0, 256}, {0, 256}});
    Pipeline pipe(blur_y);

    const Target target("x86-64-linux-avx2-fma");
    const HardwareProfile hw = HardwareProfile::probe_for_target(target, /*allow_host_probe=*/false);
    const FuncGraphInfo dag = analyze_func_graph(pipe, target, hw, restricted);
    const TraceReport empty_trace;
    const auto cands = enumerate_subgraph_candidates(
        dag, empty_trace, 0, target, hw, 8, /*seed=*/42, restricted);
    PGAS_CHECK(!cands.empty());
    for (const ScheduleTree &cand : cands) {
        const std::string cpp = emit_schedule_source(cand, dag, target);
        PGAS_CHECK(cpp.find(".parallel(") == std::string::npos);
        PGAS_CHECK(cpp.find(".unroll(") == std::string::npos);
        PGAS_CHECK(cpp.find(".compute_at(") == std::string::npos);
        PGAS_CHECK(cpp.find(".store_at(") == std::string::npos);
        PGAS_CHECK(cpp.find(".specialize(") == std::string::npos);
        PGAS_CHECK(cpp.find(".prefetch(") == std::string::npos);
    }
    return true;
}

// Guardrail: every `.method(` Halide scheduling call emitted by `schedule/Emitter.cpp` or
// `schedule/Guards.cpp` must be registered in `kScheduleDirectiveNames` (or listed below as a
// non-scheduling Halide/STL introspection helper). Fails immediately when a new scheduling
// directive is added to the emitter without updating `ScheduleDirective`.
PGAS_TEST(emitter_directives_stay_in_sync_with_config) {
    const std::set<std::string> non_scheduling_methods = {
        "args", "back", "defined", "dim", "dimensions", "dims", "emplace", "emplace_back",
        "empty", "end", "extent", "extent_constraint", "find", "function", "get_func",
        "get_schedule", "is_buffer", "is_int", "is_rvar", "is_uint", "min", "min_constraint",
        "name", "num_update_definitions", "output_buffers", "outputs", "push_back", "size",
        "stride_constraint", "substr", "type", "unscheduled", "update"};

    std::set<std::string> registered;
    for (const DirectiveNameEntry &e : kScheduleDirectiveNames) {
        registered.insert(e.name);
    }

    const std::filesystem::path src_root(PGAS_SOURCE_DIR);
    for (const char *rel : {"schedule/Emitter.cpp", "schedule/Guards.cpp"}) {
        std::ifstream ifs(src_root / rel, std::ios::binary);
        PGAS_CHECK(ifs.good());
        const std::string text((std::istreambuf_iterator<char>(ifs)),
                               std::istreambuf_iterator<char>());
        // Scan string literals for `.ident(` occurrences.
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] != '"') {
                continue;
            }
            ++i;
            std::string lit;
            while (i < text.size() && text[i] != '"') {
                if (text[i] == '\\' && i + 1 < text.size()) {
                    lit.push_back(text[i + 1]);
                    i += 2;
                } else {
                    lit.push_back(text[i]);
                    ++i;
                }
            }
            for (size_t j = 0; j + 2 < lit.size(); ++j) {
                if (lit[j] != '.' || !std::islower(static_cast<unsigned char>(lit[j + 1]))) {
                    continue;
                }
                size_t k = j + 1;
                while (k < lit.size() &&
                       (std::islower(static_cast<unsigned char>(lit[k])) ||
                        std::isdigit(static_cast<unsigned char>(lit[k])) || lit[k] == '_')) {
                    ++k;
                }
                if (k < lit.size() && lit[k] == '(') {
                    const std::string method = lit.substr(j + 1, k - (j + 1));
                    const bool known = registered.count(method) > 0 ||
                                       non_scheduling_methods.count(method) > 0;
                    if (!known) {
                        std::cerr << "Unregistered emitted directive '." << method
                                  << "(' in " << rel << "; add it to ScheduleDirective in Config.h\n";
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

}  // namespace
