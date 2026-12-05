#include "AnalyticalPruner.h"
#include "DAGAnalyzer.h"
#include "HardwareProfile.h"
#include "JsonParser.h"
#include "PGASOptions.h"
#include "PGASTuningConfig.h"
#include "RuleGenerator.h"
#include "RuleHelpers.h"
#include "ScheduleCache.h"
#include "ScheduleEmitter.h"
#include "ScheduleTree.h"
#include "Sha256Hasher.h"
#include "SurrogateModel.h"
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
    PGAS_CHECK(rt_cfg.grammar.max_inlined_ast_ops == 64);

    const std::string override_json = R"({
        "dag": { "multiscale_min_pyramid_depth": 4 },
        "grammar": { "max_inlined_ast_ops": 80, "max_splits_per_axis": 8 },
        "pruner": { "l1d_utilization_cap": 0.80 },
        "search": { "nnls_ridge_lambda": 2.5, "cegar_low_utilization_ratio": 0.60 }
    })";
    PGASTuningConfig custom_cfg = PGASTuningConfig::parse_json(override_json);
    PGAS_CHECK(custom_cfg.dag.multiscale_min_pyramid_depth == 4);
    PGAS_CHECK(custom_cfg.dag.default_spatial_extent == 1024);
    PGAS_CHECK(custom_cfg.grammar.max_inlined_ast_ops == 80);
    PGAS_CHECK(custom_cfg.grammar.max_splits_per_axis == 8);
    PGAS_CHECK(std::abs(custom_cfg.pruner.l1d_utilization_cap - 0.80) < 1e-9);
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
    PGASOptions parsed_opts = PGASOptions::parse(params);
    PGAS_CHECK(parsed_opts.tuning.grammar.max_inlined_ast_ops == 80);
    std::filesystem::remove(tmp_cfg_path);

    // Verify Algebraic Split Synthesis & Rational q-Alignment.
    auto inner_vf = synthesize_inner_vector_factors(1024, 4, 8, 64, 4);
    PGAS_CHECK(!inner_vf.empty() && inner_vf.front() == 8);
    auto outer_tf = synthesize_outer_tile_factors(768, /*align_quantum=*/16, 4096, 3, hp, def_cfg.grammar);
    PGAS_CHECK(!outer_tf.empty());
    for (int f : outer_tf) {
        PGAS_CHECK(f >= 16 && (f % 16) == 0);
    }

    return true;
}

bool test_surrogate_model() {
    HardwareProfile hw = HardwareProfile::probe_for_target(Target("x86-64-linux-avx2"));
    SurrogateModel surrogate(hw);

    // Cold-start prior weights must all be strictly positive.
    for (double w : surrogate.weights()) {
        PGAS_CHECK(w > 0.0 && std::isfinite(w));
    }

    // Feed synthetic non-negative linear observations at realistic nanosecond scale.
    const auto prior = surrogate.prior_weights();
    const SurrogateModel::FeatureVec true_beta = {
        prior[0] * 1.2,
        prior[1] * 0.8,
        prior[2] * 1.1,
        prior[3] * 1.5,
        prior[4] * 0.9,
        prior[5] * 1.3,
    };
    for (int i = 0; i < 30; ++i) {
        SurrogateModel::FeatureVec x = {
            0.05 * ((i % 5) + 1),
            0.02 * (((i + 1) % 7) + 1),
            0.01 * (((i + 2) % 11) + 1),
            0.008 * (((i * 3) % 13) + 1),
            0.1 * ((i % 2) + 1),
            0.05 * (i % 3),
        };
        double y = 0.0;
        for (int k = 0; k < SurrogateModel::kNumFeatures; ++k) {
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

    // Test RooflineMax, PairwiseRank, and Hybrid (4D Matern-5/2 GP Expected Improvement).
    SurrogateModel hybrid_surr(hw);
    for (int i = 0; i < 10; ++i) {
        FuncScheduleSpec sp;
        sp.tile_x = 8 << (i % 3);
        sp.tile_y = 8 << ((i / 2) % 4);
        sp.unroll_factor = (i % 2) + 1;
        sp.placement = PlacementKind::StoreAtComputeAt;
        auto coords = SurrogateModel::extract_numeric_coords(sp);
        SurrogateModel::FeatureVec x = {
            0.04, 0.02, 0.01 * (1 + (i % 3)), 0.005 * (1 + (i % 4)), 0.05, 0.0};
        // Sweet spot around tile_y == 32 (log2 == 5).
        double sweet_bonus = (sp.tile_y == 32) ? 0.65 : 1.0;
        double y_ns = sweet_bonus *
                      (std::max(prior[0] * x[0], prior[3] * x[3] * 1.4) + prior[4] * x[4]);
        hybrid_surr.add_observation(x, y_ns, "hot_stage", &coords);
    }
    PGAS_CHECK(hybrid_surr.num_func_observations("hot_stage") == 10);

    hybrid_surr.fit(1.0, SurrogateMode::RooflineMax);
    // In RooflineMax mode, increasing sub-dominant L1 traffic below the DRAM ceiling has zero additive inflation.
    double rmax_a = hybrid_surr.predict_ns({0.001, 0.001, 0.001, 0.050, 0.02, 0.0});
    double rmax_b = hybrid_surr.predict_ns({0.001, 0.010, 0.001, 0.050, 0.02, 0.0});
    PGAS_CHECK(std::abs(rmax_a - rmax_b) < 1e-6);

    hybrid_surr.fit(1.0, SurrogateMode::Hybrid);
    FuncScheduleSpec cand_sweet;
    cand_sweet.tile_x = 16;
    cand_sweet.tile_y = 32;
    cand_sweet.unroll_factor = 1;
    cand_sweet.placement = PlacementKind::StoreAtComputeAt;
    double gp_score = hybrid_surr.predict_func_candidate_score_ns(
        "hot_stage", cand_sweet, {0.04, 0.02, 0.015, 0.008, 0.05, 0.0});
    PGAS_CHECK(std::isfinite(gp_score) && gp_score >= 0.0);

    return true;
}

bool test_partial_schedule_lifting() {
    Target target = get_jit_target_from_environment();
    HardwareProfile hw = HardwareProfile::probe_for_target(target);

    Buffer<float> in(128, 128);
    in.fill(1.0f);
    Var x("x"), y("y"), user_yo("user_yo"), user_yi("user_yi"), user_xi("user_xi");

    Func clamped = BoundaryConditions::repeat_edge(in);
    Func blur_x("blur_x"), out("out");
    blur_x(x, y) = 0.5f * clamped(x, y) + 0.25f * (clamped(x - 1, y) + clamped(x + 1, y));
    out(x, y) = 0.5f * blur_x(x, y) + 0.25f * (blur_x(x, y - 1) + blur_x(x, y + 1));
    out.set_estimates({{0, 128}, {0, 128}});

    // User pins only `out`'s schedule with custom loop names, leaving `blur_x` unscheduled!
    out.compute_root()
        .split(y, user_yo, user_yi, 16, TailStrategy::GuardWithIf)
        .split(x, x, user_xi, 8, TailStrategy::ShiftInwards)
        .reorder(user_xi, x, user_yi, user_yo)
        .vectorize(user_xi)
        .parallel(user_yo);

    Pipeline p(out);
    DAGInfo dag = analyze_dag(p, target, hw);
    int touched = 0;
    int nontrivial = 0;
    ScheduleTree lifted = ScheduleTree::lift_from_pipeline(p, dag, &touched, &nontrivial);
    PGAS_CHECK(touched == 1 && nontrivial >= 2);

    const FuncScheduleSpec *out_spec = lifted.find_func("out");
    const FuncScheduleSpec *bx_spec = lifted.find_func("blur_x");
    PGAS_CHECK(out_spec != nullptr && out_spec->has_lock(ScheduleLock::Placement | ScheduleLock::Stages));
    PGAS_CHECK(bx_spec != nullptr && bx_spec->lock_mask == ScheduleLock::None);

    // Enumerate partial-locked candidates and verify `blur_x` discovers `out`'s `user_yo`/`user_yi` loops!
    auto cands = enumerate_subgraph_candidates(
        dag, TraceReport{}, 0, target, hw, 12, 1337, PGASTuningConfig{}, &lifted);
    PGAS_CHECK(cands.size() >= 2);
    bool attached_to_user_var = false;
    for (const ScheduleTree &c : cands) {
        const FuncScheduleSpec *bs = c.find_func("blur_x");
        if (bs && (bs->compute_at_var == "user_yo" || bs->compute_at_var == "user_yi" ||
                   bs->store_at_var == "user_yo")) {
            attached_to_user_var = true;
        }
        // Verify idempotent reset + apply_to_pipeline compiles and runs cleanly.
        reset_pipeline_schedules_in_place(p);
        c.apply_to_pipeline(p, target);
    }
    PGAS_CHECK(attached_to_user_var);
    Buffer<float> res(128, 128);
    p.realize(res, target);
    PGAS_CHECK(std::abs(res(64, 64) - 1.0f) < 1e-5f);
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

    // Verify rational Jacobian denominator q == 16 and exact box_required on `up` -> `pyr4`.
    const FuncNode *up_node = dag.find_node("up");
    const FuncNode *pyr4_node = dag.find_node("pyr4");
    PGAS_CHECK(up_node != nullptr && pyr4_node != nullptr);
    PGAS_CHECK(up_node->align_quantum_x == 16 && up_node->align_quantum_y == 16);
    auto exact_pyr4_box = compute_exact_producer_box_extents(dag, *pyr4_node, *up_node, {64, 32, 1});
    PGAS_CHECK(exact_pyr4_box.size() == 3 && exact_pyr4_box[0] == 4 && exact_pyr4_box[1] == 2);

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
    try {
        if (!test_sha256_and_json()) {
            return 1;
        }
        if (!test_surrogate_model()) {
            return 1;
        }
        if (!test_partial_schedule_lifting()) {
            return 1;
        }
        if (!test_dag_tracer_grammar_pruner_and_cache()) {
            return 1;
        }
    } catch (const std::exception &e) {
        std::cerr << "Unhandled exception: " << e.what() << "\n";
        return 1;
    }
    std::cout << "Success!\n";
    return 0;
}
