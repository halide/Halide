// Unit tests for Sha256Hasher, TuningConfig, and Options parsing.

#include "pgas_test_util.h"

#include "Options.h"
#include "Sha256Hasher.h"
#include "TuningConfig.h"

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

}  // namespace
