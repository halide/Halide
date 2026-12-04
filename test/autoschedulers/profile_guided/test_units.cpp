#include "AnalyticalPruner.h"
#include "DAGAnalyzer.h"
#include "HardwareProfile.h"
#include "JsonParser.h"
#include "NNLSSurrogate.h"
#include "PGASOptions.h"
#include "PGASTuningConfig.h"
#include "RuleGenerator.h"
#include "ScheduleCache.h"
#include "ScheduleEmitter.h"
#include "ScheduleTree.h"
#include "Sha256Hasher.h"
#include "TraceAnalyzer.h"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

using namespace Halide;
using namespace Halide::Internal::Autoscheduler::PGAS;

namespace {

#define PGAS_CHECK(cond)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::cerr << "CHECK FAILED at " << __FILE__ << ":" << __LINE__ << ": " \
                      << #cond << "\n";                                            \
            return false;                                                          \
        }                                                                          \
    } while (0)

bool test_sha256_and_json() {
    PGAS_CHECK(sha256_hex("") ==
               "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    PGAS_CHECK(sha256_hex("abc") ==
               "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    const std::string spec_json = R"({
        "arch_family": "arm64",
        "core_topology": {
            "performance_cores": 8,
            "efficiency_cores": 4,
            "smt_threads_per_core": 1,
            "scheduler_policy": "p_cores_only"
        },
        "simd": {
            "vector_bits": 128,
            "fp16_native": true,
            "dot_product_i8": true,
            "num_vector_registers": 32
        },
        "cache_hierarchy": {
            "l1d_bytes_per_core": 131072,
            "l2_bytes_per_core": 16777216,
            "l2_shared_across_cluster": true,
            "slc_or_l3_bytes": 33554432,
            "cache_line_bytes": 128,
            "tlb_entries": 2048,
            "page_size_bytes": 16384
        },
        "memory_system": {
            "sustained_dram_bw_gbps": 200.0,
            "peak_fp32_gflops": 3200.0
        },
        "gpu": {
            "present": true,
            "compute_units": 16,
            "warp_or_simdgroup_width": 32,
            "max_threads_per_threadgroup": 1024,
            "threadgroup_memory_bytes": 32768
        }
    })";

    HardwareProfile hp = HardwareProfile::parse_json(spec_json);
    PGAS_CHECK(hp.arch_family == "arm64");
    PGAS_CHECK(hp.core_topology.performance_cores == 8);
    PGAS_CHECK(hp.core_topology.effective_threads() == 8);
    PGAS_CHECK(hp.simd.natural_lanes(Float(32)) == 4);
    PGAS_CHECK(hp.simd.natural_lanes(UInt(8)) == 16);
    PGAS_CHECK(std::abs(hp.memory_system.ridge_point_flops_per_byte - 16.0) < 1e-6);

    HardwareProfile roundtrip = HardwareProfile::parse_json(hp.to_json());
    PGAS_CHECK(roundtrip.arch_family == hp.arch_family);
    PGAS_CHECK(roundtrip.cache_hierarchy.l1d_bytes_per_core == 131072);
    PGAS_CHECK(roundtrip.gpu.present && roundtrip.gpu.compute_units == 16);

    HardwareProfile host_hp = HardwareProfile::probe_for_target(get_jit_target_from_environment());
    PGAS_CHECK(host_hp.core_topology.performance_cores >= 1);
    PGAS_CHECK(host_hp.simd.vector_bits >= 64);
    PGAS_CHECK(host_hp.cache_hierarchy.l1d_bytes_per_core >= 8192);

    HardwareProfile cuda_hp = HardwareProfile::probe_for_target(
        Target("x86-64-linux-avx2-cuda-cuda_capability_80"));
    PGAS_CHECK(cuda_hp.gpu.present);
    PGAS_CHECK(cuda_hp.gpu.warp_or_simdgroup_width == 32);

    // Test PGASTuningConfig default serialization, partial JSON override, and file loading.
    PGASTuningConfig def_cfg;
    PGASTuningConfig rt_cfg = PGASTuningConfig::parse_json(def_cfg.to_json());
    PGAS_CHECK(rt_cfg.to_json() == def_cfg.to_json());
    PGAS_CHECK(rt_cfg.grammar.cpu_strip_heights.size() == 5);

    const std::string override_json = R"({
        "dag": { "multiscale_min_pyramid_depth": 4 },
        "grammar": { "sliding_stencil_hop_cap": 10, "cpu_strip_heights": [16, 32, 64] },
        "pruner": { "l1d_utilization_cap": 0.80 },
        "search": { "nnls_ridge_lambda": 2.5 }
    })";
    PGASTuningConfig custom_cfg = PGASTuningConfig::parse_json(override_json);
    PGAS_CHECK(custom_cfg.dag.multiscale_min_pyramid_depth == 4);
    PGAS_CHECK(custom_cfg.dag.default_spatial_extent == 1024);
    PGAS_CHECK(custom_cfg.grammar.sliding_stencil_hop_cap == 10);
    PGAS_CHECK(custom_cfg.grammar.cpu_strip_heights.size() == 3);
    PGAS_CHECK(std::abs(custom_cfg.pruner.l1d_utilization_cap - 0.80) < 1e-9);
    PGAS_CHECK(std::abs(custom_cfg.search.nnls_ridge_lambda - 2.5) < 1e-9);

    std::filesystem::path tmp_cfg_path = std::filesystem::temp_directory_path() / "halide_pgas_test_cfg.json";
    {
        std::ofstream ofs(tmp_cfg_path, std::ios::out | std::ios::binary | std::ios::trunc);
        PGAS_CHECK(ofs.good());
        const std::string txt = custom_cfg.to_json();
        ofs.write(txt.data(), static_cast<std::streamsize>(txt.size()));
        PGAS_CHECK(ofs.good());
    }
    AutoschedulerParams params("ProfileGuided", {{"config", tmp_cfg_path.string()}});
    PGASOptions parsed_opts = PGASOptions::parse(params);
    PGAS_CHECK(parsed_opts.tuning.grammar.sliding_stencil_hop_cap == 10);
    std::filesystem::remove(tmp_cfg_path);

    return true;
}

bool test_nnls_surrogate() {
    HardwareProfile hw = HardwareProfile::probe_for_target(Target("x86-64-linux-avx2"));
    NNLSSurrogate surrogate(hw);

    // Cold-start prior weights must all be strictly positive.
    for (double w : surrogate.weights()) {
        PGAS_CHECK(w > 0.0 && std::isfinite(w));
    }

    // Feed synthetic non-negative linear observations at realistic nanosecond scale.
    const auto prior = surrogate.prior_weights();
    const NNLSSurrogate::FeatureVec true_beta = {
        prior[0] * 1.2,
        prior[1] * 0.8,
        prior[2] * 1.1,
        prior[3] * 1.5,
        prior[4] * 0.9,
        prior[5] * 1.3,
    };
    for (int i = 0; i < 30; ++i) {
        NNLSSurrogate::FeatureVec x = {
            0.05 * ((i % 5) + 1),
            0.02 * (((i + 1) % 7) + 1),
            0.01 * (((i + 2) % 11) + 1),
            0.008 * (((i * 3) % 13) + 1),
            0.1 * ((i % 2) + 1),
            0.05 * (i % 3),
        };
        double y = 0.0;
        for (int k = 0; k < NNLSSurrogate::kNumFeatures; ++k) {
            y += true_beta[k] * x[k];
        }
        surrogate.add_observation(x, y);
    }
    surrogate.fit(1e-3);

    for (double w : surrogate.weights()) {
        PGAS_CHECK(w >= 0.0 && std::isfinite(w));
    }
    double pred_low_dram = surrogate.predict_ns({0.1, 0.05, 0.01, 0.001, 0.05, 0.0});
    double pred_high_dram = surrogate.predict_ns({0.1, 0.05, 0.01, 0.050, 0.05, 0.0});
    PGAS_CHECK(pred_high_dram > pred_low_dram);
    return true;
}

bool test_dag_tracer_grammar_pruner_and_cache() {
    Target target = get_jit_target_from_environment();
    HardwareProfile hw = HardwareProfile::probe_for_target(target);
    PGASOptions opts;
    opts.num_candidates = 12;

    // Build a 5-octave pyramid + fixed 3x4 color matrix + LUT pipeline to verify
    // pyramid-safe proxy sizing, fixed-weight preservation, and structural cuts.
    ImageParam img(UInt(16), 3, "img");
    ImageParam color_mtx(Float(32), 2, "color_mtx");
    Param<float> gain("gain");

    img.set_estimates({{0, 1024}, {0, 768}, {0, 3}});
    color_mtx.set_estimates({{0, 4}, {0, 3}});
    gain.set_estimate(1.25f);

    Var x("x"), y("y"), c("c"), i("i");
    Func lut("lut");
    lut(i) = pow(cast<float>(clamp(i, 0, 255)) / 255.0f, 0.5f);

    Func clamped = BoundaryConditions::repeat_edge(img, {{0, 1024}, {0, 768}, {0, 3}});
    Func ccm("ccm");
    ccm(x, y, c) = color_mtx(0, c) * clamped(x, y, 0) +
                   color_mtx(1, c) * clamped(x, y, 1) +
                   color_mtx(2, c) * clamped(x, y, 2) +
                   color_mtx(3, c);

    std::vector<Func> pyr(5);
    pyr[0] = Func("pyr0");
    pyr[0](x, y, c) = ccm(x, y, c) * gain;
    for (int l = 1; l < 5; ++l) {
        pyr[l] = Func("pyr" + std::to_string(l));
        pyr[l](x, y, c) = 0.25f * (pyr[l - 1](2 * x, 2 * y, c) +
                                   pyr[l - 1](2 * x + 1, 2 * y, c) +
                                   pyr[l - 1](2 * x, 2 * y + 1, c) +
                                   pyr[l - 1](2 * x + 1, 2 * y + 1, c));
    }

    Func up("up");
    up(x, y, c) = pyr[0](x, y, c) + pyr[4](x / 16, y / 16, c);

    Func out("out");
    Expr idx = clamp(cast<int>(up(x, y, c)), 0, 255);
    out(x, y, c) = lut(idx);
    out.set_estimates({{0, 1024}, {0, 768}, {0, 3}});

    Pipeline p(out);
    DAGInfo dag = analyze_dag(p, target, hw);
    PGAS_CHECK(dag.nodes.size() >= 8);
    PGAS_CHECK(dag.max_pyramid_depth >= 4);
    PGAS_CHECK(!dag.subgraphs.empty());

    // Verify Parameter state is untouched across proxy trace.
    PGAS_CHECK(!img.get().defined());
    PGAS_CHECK(!color_mtx.get().defined());
    TraceReport trace = run_proxy_trace(p, target, opts, dag);
    PGAS_CHECK(trace.trace_succeeded);
    PGAS_CHECK(!img.get().defined());
    PGAS_CHECK(!color_mtx.get().defined());

    // Enumerate & prune candidates across all subgraphs and test serialization + emission.
    std::vector<ScheduleTree> winners;
    for (size_t s = 0; s < dag.subgraphs.size(); ++s) {
        auto raw = enumerate_subgraph_candidates(dag, trace, static_cast<int>(s), target, hw, 12, opts.seed);
        PGAS_CHECK(!raw.empty());
        auto ranked = filter_and_rank_candidates(std::move(raw), dag, trace, static_cast<int>(s), target, hw, 8, 0);
        PGAS_CHECK(!ranked.empty());
        winners.push_back(ranked.front());
    }
    ScheduleTree grafted = graft_subgraph_schedules(dag, winners);
    std::string serialized = grafted.serialize_text();
    ScheduleTree deserialized = ScheduleTree::deserialize_text(serialized);
    PGAS_CHECK(deserialized.structural_hash() == grafted.structural_hash());

    std::string cpp_body = emit_schedule_source(grafted, dag, target, "Unit test schedule");
    PGAS_CHECK(cpp_body.find("pipeline.get_func(") != std::string::npos);

    // Verify cache key determinism, tuning-config sensitivity, and disk store/load.
    std::string key1 = compute_cache_key(p, target, hw, opts);
    std::string key2 = compute_cache_key(p, target, hw, opts);
    PGAS_CHECK(key1 == key2 && key1.size() == 64);
    PGASOptions tweaked_opts = opts;
    tweaked_opts.tuning.pruner.l1d_utilization_cap = 0.60;
    std::string key3 = compute_cache_key(p, target, hw, tweaked_opts);
    PGAS_CHECK(key3 != key1);

    std::filesystem::path tmp_cache = std::filesystem::temp_directory_path() / "halide_pgas_unit_cache";
    std::filesystem::remove_all(tmp_cache);
    store_cached_schedule(tmp_cache.string(), key1, grafted, cpp_body);

    ScheduleTree loaded_tree;
    std::string loaded_src;
    PGAS_CHECK(try_load_cached_schedule(tmp_cache.string(), key1, &loaded_tree, &loaded_src));
    PGAS_CHECK(loaded_tree.structural_hash() == grafted.structural_hash());
    PGAS_CHECK(loaded_src == cpp_body);
    std::filesystem::remove_all(tmp_cache);

    // Also verify GPU grammar & pruner produces valid ScheduleTrees for CUDA targets.
    Target gpu_target("x86-64-linux-avx2-cuda-cuda_capability_80");
    HardwareProfile gpu_hw = HardwareProfile::probe_for_target(gpu_target);
    DAGInfo gpu_dag = analyze_dag(p, gpu_target, gpu_hw);
    for (size_t s = 0; s < gpu_dag.subgraphs.size(); ++s) {
        auto gpu_cands = enumerate_subgraph_candidates(
            gpu_dag, TraceReport{}, static_cast<int>(s), gpu_target, gpu_hw, 8, opts.seed);
        auto gpu_ranked = filter_and_rank_candidates(
            std::move(gpu_cands), gpu_dag, TraceReport{}, static_cast<int>(s), gpu_target, gpu_hw, 4, 0);
        PGAS_CHECK(!gpu_ranked.empty());
    }

    return true;
}

}  // namespace

int main() {
    if (!test_sha256_and_json()) {
        return 1;
    }
    if (!test_nnls_surrogate()) {
        return 1;
    }
    if (!test_dag_tracer_grammar_pruner_and_cache()) {
        return 1;
    }
    std::cout << "Success!\n";
    return 0;
}
