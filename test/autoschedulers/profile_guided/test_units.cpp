#include "Analyzer.h"
#include "Candidates.h"
#include "DecisionLog.h"
#include "FuncQueries.h"
#include "Fusion.h"
#include "GroupEval.h"
#include "GroupExperiments.h"
#include "GuardSynthesizer.h"
#include "HardwareCalibration.h"
#include "HardwareModel.h"
#include "HardwareProfile.h"
#include "IsoSearch.h"
#include "JsonParser.h"
#include "Legality.h"
#include "Options.h"
#include "PipelineIO.h"
#include "Placement.h"
#include "PrimitiveRewrites.h"
#include "ProgramAlgebra.h"
#include "ProxyTrace.h"
#include "Pruner.h"
#include "RecomputeOrStore.h"
#include "SandboxedRunner.h"
#include "ScheduleCache.h"
#include "ScheduleEmitter.h"
#include "ScheduleExplainer.h"
#include "ScheduleState.h"
#include "ScheduleTree.h"
#include "SearchDriver.h"
#include "SearchPipeline.h"
#include "Sha256Hasher.h"
#include "SurrogateModel.h"
#include "Tactics.h"
#include "TensorTiler.h"
#include "Tiling.h"
#include "TuningConfig.h"
#include "VirtualNodes.h"
#include "WorkModel.h"
#include "WorkerProtocol.h"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>

using namespace Halide;
using namespace Halide::Internal::Autoscheduler::ProfileGuided;

namespace {

#define PGAS_CHECK(cond)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::cerr << "CHECK FAILED at " << __FILE__ << ":" << __LINE__ << ": " \
                      << #cond << "\n";                                            \
            return false;                                                          \
        }                                                                          \
    } while (0)

bool test_specialization_int64_roundtrip() {
    // `DimSpecializationSpec` bounds are int64 estimates; every emitted value must parse back.
    ScheduleTree tree;
    FuncScheduleSpec fs;
    fs.func_name = "f";
    fs.specializations.push_back(DimSpecializationSpec{0, -(int64_t{1} << 40), int64_t{3} << 33, 0});
    fs.specializations.push_back(DimSpecializationSpec{1, -2000000, 7, 0});
    tree.funcs.push_back(fs);
    ScheduleTree rt = ScheduleTree::parse_json(tree.to_json());
    PGAS_CHECK(rt.funcs.size() == 1 && rt.funcs[0].specializations.size() == 2);
    PGAS_CHECK(rt.funcs[0].specializations[0].min_val == -(int64_t{1} << 40));
    PGAS_CHECK(rt.funcs[0].specializations[0].extent_val == (int64_t{3} << 33));
    PGAS_CHECK(rt.funcs[0].specializations[1].min_val == -2000000);
    PGAS_CHECK(rt.structural_hash() == tree.structural_hash());
    return true;
}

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

    // Test TuningConfig default serialization, partial JSON override, and file loading.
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
    surrogate.fit(1e-3, SurrogateMode::LinearNNLS);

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
    FuncGraphInfo dag = analyze_func_graph(p, target, hw);
    int touched = 0;
    int nontrivial = 0;
    ScheduleTree lifted = ScheduleTree::lift_from_pipeline(dag, &touched, &nontrivial);
    PGAS_CHECK(touched == 1 && nontrivial >= 2);

    const FuncScheduleSpec *out_spec = lifted.find_func("out");
    const FuncScheduleSpec *bx_spec = lifted.find_func("blur_x");
    PGAS_CHECK(out_spec != nullptr && out_spec->has_lock(ScheduleLock::Placement | ScheduleLock::Stages));
    PGAS_CHECK(bx_spec != nullptr && bx_spec->lock_mask == ScheduleLock::None);

    // Enumerate partial-locked candidates and verify `blur_x` discovers `out`'s `user_yo`/`user_yi` loops!
    auto cands = enumerate_subgraph_candidates(
        dag, TraceReport{}, 0, target, hw, 12, 1337, TuningConfig{}, &lifted);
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

bool test_func_graph_tracer_grammar_pruner_and_cache() {
    Target target = get_jit_target_from_environment();
    HardwareProfile hw = HardwareProfile::probe_for_target(target);
    Options opts;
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
    FuncGraphInfo dag = analyze_func_graph(p, target, hw);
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
    TraceReport trace = run_proxy_trace(p, opts, dag);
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
    std::string serialized = grafted.to_json();
    PGAS_CHECK(serialized.find("\"format\": \"halide_pgas_schedule_tree\"") != std::string::npos);
    ScheduleTree deserialized = ScheduleTree::parse_json(serialized);
    PGAS_CHECK(deserialized.structural_hash() == grafted.structural_hash());

    std::string cpp_body = emit_schedule_source(grafted, dag, target, "Unit test schedule");
    PGAS_CHECK(cpp_body.find("pipeline.get_func(") != std::string::npos);

    // Verify cache key determinism, tuning-config sensitivity, and disk store/load.
    std::string key1 = compute_cache_key(p, target, hw, opts);
    std::string key2 = compute_cache_key(p, target, hw, opts);
    PGAS_CHECK(key1 == key2 && key1.size() == 64);
    Options tweaked_opts = opts;
    tweaked_opts.tuning.grammar.l1d_budget_fraction = 0.60;
    std::string key3 = compute_cache_key(p, target, hw, tweaked_opts);
    PGAS_CHECK(key3 != key1);
    // Equivalent target spellings (bare features vs. with their implied features) share a key.
    PGAS_CHECK(compute_cache_key(p, Target("arm-64-macos-arm_dot_prod-arm_fp16"), hw, opts) ==
               compute_cache_key(p, Target("arm-64-macos-arm_dot_prod-arm_fp16").with_implied_features(), hw, opts));
    std::filesystem::path tmp_cache = std::filesystem::temp_directory_path() / "halide_pgas_unit_cache";
    std::filesystem::remove_all(tmp_cache);
    store_cached_schedule(tmp_cache.string(), key1, grafted, cpp_body);

    ScheduleTree loaded_tree;
    std::string loaded_src;
    PGAS_CHECK(try_load_cached_schedule(tmp_cache.string(), key1, &loaded_tree, &loaded_src));
    PGAS_CHECK(loaded_tree.structural_hash() == grafted.structural_hash());
    PGAS_CHECK(loaded_src == cpp_body);
    std::filesystem::remove_all(tmp_cache);

    // Verify GPU grammar & pruner across all 6 GPU backends (CUDA, Metal, Vulkan, D3D12, OpenCL, WebGPU).
    const char *const gpu_target_strs[] = {
        "x86-64-linux-avx2-cuda-cuda_capability_80",
        "arm-64-macos-metal",
        "x86-64-linux-avx2-vulkan",
        "x86-64-windows-avx2-d3d12compute",
        "x86-64-linux-avx2-opencl",
        "wasm-32-wasmrt-wasm_simd128-webgpu",
    };
    for (const char *ts : gpu_target_strs) {
        Target gpu_target(ts);
        HardwareProfile gpu_hw = HardwareProfile::probe_for_target(gpu_target, /*allow_host_probe=*/false);
        PGAS_CHECK(gpu_hw.gpu.present && gpu_hw.gpu.compute_units >= 1);
        FuncGraphInfo gpu_dag = analyze_func_graph(p, gpu_target, gpu_hw);
        for (size_t s = 0; s < gpu_dag.subgraphs.size(); ++s) {
            auto gpu_cands = enumerate_subgraph_candidates(
                gpu_dag, TraceReport{}, static_cast<int>(s), gpu_target, gpu_hw, 8, opts.seed);
            auto gpu_ranked = filter_and_rank_candidates(
                std::move(gpu_cands), gpu_dag, TraceReport{}, static_cast<int>(s), gpu_target, gpu_hw, 4, 0);
            PGAS_CHECK(!gpu_ranked.empty());
        }
    }

    return true;
}

bool test_rvar_fusion_l2_segments_and_sparse_inline() {
    Target target = get_jit_target_from_environment();
    HardwareProfile hw = HardwareProfile::probe_for_target(target);

    // 1. 4D patch reduction motif (4.1): verify `d_blur` attaches inside `accum`'s `RVar` loop
    //    and slices `(dx, dy)` box extents from 7x7 down to 1x1.
    Buffer<float, 3> patch_in(128, 128, 3);
    patch_in.fill(0.5f);
    Var x("x"), y("y"), c("c"), dx("dx"), dy("dy");
    Func clamped = BoundaryConditions::repeat_edge(patch_in);
    Func d_raw("d_raw"), d_blur("d_blur"), accum("accum"), out("out_nlm");
    d_raw(x, y, dx, dy) = (clamped(x, y, 0) - clamped(x + dx, y + dy, 0)) *
                          (clamped(x, y, 0) - clamped(x + dx, y + dy, 0));
    RDom rp(-1, 3, "rp");
    d_blur(x, y, dx, dy) = 0.0f;
    d_blur(x, y, dx, dy) += d_raw(x + rp, y, dx, dy);

    RDom rs(-3, 7, -3, 7, "rs");
    accum(x, y, c) = 0.0f;
    accum(x, y, c) += d_blur(x, y, rs.x, rs.y) * clamped(x + rs.x, y + rs.y, c);
    out(x, y, c) = accum(x, y, c);
    out.set_estimates({{0, 128}, {0, 128}, {0, 3}});

    Pipeline p_nlm(out);
    FuncGraphInfo dag_nlm = analyze_func_graph(p_nlm, target, hw);
    const FuncNode *accum_node = dag_nlm.find_node("accum");
    const FuncNode *dblur_node = dag_nlm.find_node("d_blur");
    PGAS_CHECK(accum_node != nullptr && dblur_node != nullptr);
    PGAS_CHECK(accum_node->stages.size() >= 2 && accum_node->stages[1].has_rvar_bound_producer);

    std::map<std::string, int64_t> fixed_rv = {{accum_node->stages[1].rvars[0].var, 1},
                                               {accum_node->stages[1].rvars[1].var, 1}};
    auto sliced_box = compute_exact_producer_box_extents(
        dag_nlm, *dblur_node, *accum_node, {32, 16, 3}, &fixed_rv);
    PGAS_CHECK(sliced_box.size() == 4 && sliced_box[2] == 1 && sliced_box[3] == 1);

    auto nlm_cands = enumerate_subgraph_candidates(dag_nlm, TraceReport{}, 0, target, hw, 16, 1337);
    bool found_rvar_compute_at = false;
    for (const ScheduleTree &cand : nlm_cands) {
        const FuncScheduleSpec *dbs = cand.find_func("d_blur");
        if (dbs && dbs->placement == PlacementKind::ComputeAt &&
            dbs->compute_at_func == "accum" &&
            dbs->compute_at_var.find("rs") != std::string::npos) {
            found_rvar_compute_at = true;
            break;
        }
    }
    PGAS_CHECK(found_rvar_compute_at);

    // 2. Sparse-domain work-reducing inline motif (4.4): 4D table `sparse_vol(x, y, z, c)`
    //    sampled at 2 `z` indices by 3D `slice_out(x, y, c)` (`2/8 = 0.25x` work) must inline.
    Func z_idx("z_idx"), sparse_vol("sparse_vol"), slice_out("slice_out");
    z_idx(x, y) = clamp(cast<int>(clamped(x, y, 0) * 7.0f), 0, 6);
    sparse_vol(x, y, dx, c) = clamped(x, y, c) * (cast<float>(dx) * 0.1f + 0.2f) +
                              clamped(x + 1, y, c) * 0.3f - clamped(x, y + 1, c) * 0.15f + 0.05f;
    slice_out(x, y, c) = 0.5f * (sparse_vol(x, y, z_idx(x, y), c) +
                                 sparse_vol(x, y, z_idx(x, y) + 1, c));
    slice_out.set_estimates({{0, 128}, {0, 128}, {0, 3}});

    Pipeline p_sparse(slice_out);
    FuncGraphInfo dag_sparse = analyze_func_graph(p_sparse, target, hw);
    auto sparse_cands = enumerate_subgraph_candidates(
        dag_sparse, TraceReport{}, static_cast<int>(dag_sparse.subgraphs.size() - 1), target, hw, 8, 1337);
    bool inlined_sparse = false;
    for (const ScheduleTree &cand : sparse_cands) {
        const FuncScheduleSpec *sv = cand.find_func("sparse_vol");
        if (sv && sv->placement == PlacementKind::ComputeInline) {
            inlined_sparse = true;
            break;
        }
    }
    PGAS_CHECK(inlined_sparse);

    return true;
}

bool test_nine_algebraic_invariants() {
    const Target cpu_target = get_jit_target_from_environment()
                                  .without_feature(Target::CUDA)
                                  .without_feature(Target::OpenCL)
                                  .without_feature(Target::Vulkan)
                                  .without_feature(Target::D3D12Compute)
                                  .without_feature(Target::Metal)
                                  .without_feature(Target::WebGPU);
    const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(cpu_target);

    // Invariant 7: Coprime stride padding on GPUShared banks and CPU L1D cache sets.
    {
        Var x("x"), y("y");
        Func f_dummy("f_dummy");
        f_dummy(x, y) = cast<float>(x + y);
        f_dummy.set_estimates({{0, 1024}, {0, 64}});
        FuncGraphInfo d_dummy = analyze_func_graph(Pipeline(f_dummy), cpu_target, cpu_hw);
        const FuncNode *fn = d_dummy.find_node("f_dummy");
        PGAS_CHECK(fn != nullptr);

        HardwareProfile gpu_hw = HardwareProfile::probe_for_target(
            Target("x86-64-linux-cuda-cuda_capability_80"), /*allow_host_probe=*/false);
        GrammarTuningConfig gtune;
        const int gpu_pad = compute_coprime_stride_modulus(*fn, {64, 16}, /*is_gpu_shared=*/true, 4, gpu_hw, gtune);
        PGAS_CHECK(gpu_pad == 68);

        HardwareProfile set_hw = cpu_hw;
        set_hw.cache_hierarchy.cache_line_bytes = 64;
        set_hw.cache_hierarchy.l1d_set_stride_bytes = 4096;
        const int cpu_pad = compute_coprime_stride_modulus(*fn, {1024, 8}, /*is_gpu_shared=*/false, 8, set_hw, gtune);
        PGAS_CHECK(cpu_pad == 1040);

        // Invariant 8: Hardware-parametric `max_vector_load_bytes` & `HardwareCapabilities::gpu_lanes_supported`.
        Target cuda_t("x86-64-linux-cuda-cuda_capability_80");
        Target vk_t("x86-64-linux-vulkan");
        Target metal_arm_t("arm-64-macos-metal");
        Target metal_x86_t("x86-64-macos-metal");
        PGAS_CHECK(HardwareCapabilities::gpu_lanes_supported(cuda_t, gpu_hw));
        PGAS_CHECK(HardwareCapabilities::gpu_lanes_supported(metal_arm_t, gpu_hw));
        PGAS_CHECK(!HardwareCapabilities::gpu_lanes_supported(metal_x86_t, gpu_hw));
        PGAS_CHECK(!HardwareCapabilities::gpu_lanes_supported(vk_t, gpu_hw));

        gpu_hw.gpu.max_vector_load_bytes = 8;
        PGAS_CHECK(compute_gpu_vector_load_lanes(*fn, cuda_t, gpu_hw, 64, 16) == 2);
        gpu_hw.gpu.max_vector_load_bytes = 16;
        PGAS_CHECK(compute_gpu_vector_load_lanes(*fn, cuda_t, gpu_hw, 64, 16) == 4);
        gpu_hw.gpu.max_vector_load_bytes = 32;
        PGAS_CHECK(compute_gpu_vector_load_lanes(*fn, cuda_t, gpu_hw, 128, 16) == 8);
        PGAS_CHECK(compute_gpu_vector_load_lanes(*fn, vk_t, gpu_hw, 128, 16) == 4);

        // Verify OS/ABI per-thread stack size defaults and JSON round-trip in `HardwareProfile`.
        HardwareProfile win_hw = HardwareProfile::probe_for_target(Target("x86-64-windows"), false);
        HardwareProfile mac_hw = HardwareProfile::probe_for_target(Target("arm-64-macos"), false);
        HardwareProfile lin_hw = HardwareProfile::probe_for_target(Target("x86-64-linux"), false);
        HardwareProfile wasm_hw = HardwareProfile::probe_for_target(Target("wasm-32-wasmrt"), false);
        PGAS_CHECK(win_hw.core_topology.thread_stack_bytes == 1048576ULL);
        PGAS_CHECK(mac_hw.core_topology.thread_stack_bytes == 524288ULL);
        PGAS_CHECK(lin_hw.core_topology.thread_stack_bytes == 8388608ULL);
        PGAS_CHECK(wasm_hw.core_topology.thread_stack_bytes == 262144ULL);
        mac_hw.core_topology.thread_stack_bytes = 786432ULL;
        HardwareProfile mac_rt = HardwareProfile::parse_json(mac_hw.to_json());
        PGAS_CHECK(mac_rt.core_topology.thread_stack_bytes == 786432ULL);

        // SME streaming vectors only apply to streaming tasks; ordinary loops use NEON.
        const Target sme_t("arm-64-macos-sme2-sme_svl512");
        HardwareProfile sme_hw = HardwareProfile::probe_for_target(sme_t, false);
        PGAS_CHECK(sme_hw.simd.vector_bits == 128);
        PGAS_CHECK(sme_hw.simd.natural_lanes(Float(32)) == sme_t.natural_vector_size<float>());
    }

    // Invariant 1 (Footprint-Invariance Hoisting) & Invariant 9 (Boundary-Clamp Amortization)
    // & Invariant 5 (Guarded `.specialize()` on symbolic channel extent + fallback execution).
    {
        Buffer<float, 2> raw_in(128, 128);
        for (int yy = 0; yy < 128; ++yy) {
            for (int xx = 0; xx < 128; ++xx) {
                raw_in(xx, yy) = static_cast<float>((xx + yy) % 64) / 64.0f;
            }
        }
        Var x("x"), y("y"), c("c");
        Func clamped = BoundaryConditions::repeat_edge(raw_in);
        Func inv_lut("inv_lut"), stencil5("stencil5"), out_isp("out_isp");
        inv_lut(x) = fast_exp(cast<float>(x) * -0.001f) + 0.25f;
        Expr acc = 0.0f;
        for (int dy = -2; dy <= 2; ++dy) {
            for (int dx = -2; dx <= 2; ++dx) {
                acc += clamped(x + dx, y + dy) * 0.04f;
            }
        }
        stencil5(x, y) = acc;
        out_isp(x, y, c) = stencil5(x, y) * inv_lut(0) + inv_lut(512) + cast<float>(c) * 0.1f;
        out_isp.set_estimates({{0, 128}, {0, 128}, {0, 3}});

        Pipeline p_isp(out_isp);
        FuncGraphInfo dag_isp = analyze_func_graph(p_isp, cpu_target, cpu_hw);
        const FuncNode *clamp_node = dag_isp.find_node(clamped.name());
        PGAS_CHECK(clamp_node != nullptr && clamp_node->has_boundary_clamp_select);

        auto cands = enumerate_subgraph_candidates(
            dag_isp, TraceReport{}, static_cast<int>(dag_isp.subgraphs.size() - 1), cpu_target, cpu_hw, 16, 42);
        PGAS_CHECK(!cands.empty());

        bool saw_hoisted_lut = false;
        bool saw_staged_clamp = false;
        bool saw_specialized_out = false;
        size_t spec_cand_idx = 0;
        for (size_t ci = 0; ci < cands.size(); ++ci) {
            const ScheduleTree &cand = cands[ci];
            const FuncScheduleSpec *lut_s = cand.find_func("inv_lut");
            if (lut_s && lut_s->placement == PlacementKind::ComputeRoot) {
                saw_hoisted_lut = true;
            }
            const FuncScheduleSpec *cl_s = cand.find_func(clamped.name());
            if (cl_s && cl_s->placement != PlacementKind::ComputeInline) {
                saw_staged_clamp = true;
            }
            const FuncScheduleSpec *out_s = cand.find_func("out_isp");
            if (out_s && !out_s->specializations.empty() &&
                out_s->specializations[0].dim_index == 2 &&
                out_s->specializations[0].extent_val == 3) {
                saw_specialized_out = true;
                spec_cand_idx = ci;
            }
        }
        PGAS_CHECK(saw_hoisted_lut);
        PGAS_CHECK(saw_staged_clamp);
        PGAS_CHECK(saw_specialized_out);

        // Verify JSON round-trip, C++ emission, and runtime equivalence on BOTH specialized (c=3)
        // and un-specialized fallback (c=2) shapes.
        const ScheduleTree &chosen = cands[spec_cand_idx];
        ScheduleTree rt = ScheduleTree::parse_json(chosen.to_json());
        PGAS_CHECK(rt.structural_hash() == chosen.structural_hash());
        std::string cpp_src = emit_schedule_source(chosen, dag_isp, cpu_target, "// test");
        PGAS_CHECK(cpp_src.find(".specialize(") != std::string::npos);

        Pipeline p_ref(out_isp);
        Buffer<float, 3> ref3(128, 128, 3), got3(128, 128, 3);
        Buffer<float, 3> ref2(128, 128, 2), got2(128, 128, 2);
        p_ref.realize(ref3, cpu_target);
        p_ref.realize(ref2, cpu_target);

        Func clamped_b = BoundaryConditions::repeat_edge(raw_in);
        Func inv_lut_b("inv_lut"), stencil5_b("stencil5"), out_isp_b("out_isp");
        inv_lut_b(x) = fast_exp(cast<float>(x) * -0.001f) + 0.25f;
        Expr acc_b = 0.0f;
        for (int dy = -2; dy <= 2; ++dy) {
            for (int dx = -2; dx <= 2; ++dx) {
                acc_b += clamped_b(x + dx, y + dy) * 0.04f;
            }
        }
        stencil5_b(x, y) = acc_b;
        out_isp_b(x, y, c) = stencil5_b(x, y) * inv_lut_b(0) + inv_lut_b(512) + cast<float>(c) * 0.1f;
        out_isp_b.set_estimates({{0, 128}, {0, 128}, {0, 3}});
        Pipeline p_opt(out_isp_b);
        rt.apply_to_pipeline(p_opt, cpu_target);
        p_opt.realize(got3, cpu_target);
        p_opt.realize(got2, cpu_target);
        for (int cc = 0; cc < 3; ++cc) {
            for (int yy = 0; yy < 128; ++yy) {
                for (int xx = 0; xx < 128; ++xx) {
                    PGAS_CHECK(std::abs(got3(xx, yy, cc) - ref3(xx, yy, cc)) < 1e-4f);
                    if (cc < 2) {
                        PGAS_CHECK(std::abs(got2(xx, yy, cc) - ref2(xx, yy, cc)) < 1e-4f);
                    }
                }
            }
        }
    }

    // Invariant 4 (Variance-Guided Loop Commutation `Var <-> RVar` & AST-Bounded Unrolling).
    {
        Buffer<float, 3> layers(128, 64, 8);
        Buffer<int, 1> ops(7);
        for (int i = 0; i < 7; ++i) {
            ops(i) = i % 5;
        }
        layers.fill(0.25f);
        Var x("x"), y("y");
        Func blend("blend"), out_comp("out_comp");
        blend(x, y) = layers(x, y, 0);
        RDom r(0, 5, 0, 7, "r_op");
        r.where(r.x == ops(r.y));
        Expr src = layers(x, y, r.y + 1);
        blend(x, y) = mux(r.x,
                          {blend(x, y) + src,
                           blend(x, y) * src,
                           blend(x, y) + 0.5f * src,
                           src,
                           blend(x, y) * 0.5f + src * 0.5f});
        out_comp(x, y) = blend(x, y);
        out_comp.set_estimates({{0, 128}, {0, 64}});

        Pipeline p_comp(out_comp);
        FuncGraphInfo dag_comp = analyze_func_graph(p_comp, cpu_target, cpu_hw);
        const FuncNode *blend_node = dag_comp.find_node("blend");
        PGAS_CHECK(blend_node != nullptr && blend_node->stages.size() == 2);
        PGAS_CHECK(blend_node->stages[1].has_pure_invariant_rvar_control);

        auto cands = enumerate_subgraph_candidates(dag_comp, TraceReport{}, 0, cpu_target, cpu_hw, 16, 99);
        bool saw_commuted_unrolled_scanline = false;
        for (const ScheduleTree &cand : cands) {
            const FuncScheduleSpec *bs = cand.find_func("blend");
            if (!bs || bs->placement != PlacementKind::ComputeAt || bs->stages.size() < 2) {
                continue;
            }
            const StageScheduleSpec &upd = bs->stages[1];
            int unrolled_rvars = 0;
            for (const LoopBinding &lb : upd.bindings) {
                if (lb.is_rvar && lb.annotation == LoopAnnotation::Unroll) {
                    ++unrolled_rvars;
                }
            }
            int xo_idx = -1;
            int first_rvar_idx = -1;
            for (int k = 0; k < static_cast<int>(upd.reorder_vars.size()); ++k) {
                if (upd.reorder_vars[k].find("pg_xo") == 0 && xo_idx < 0) {
                    xo_idx = k;
                }
                if (upd.reorder_vars[k].find("pg_ri") == 0 && first_rvar_idx < 0) {
                    first_rvar_idx = k;
                }
            }
            if (unrolled_rvars == 2 && xo_idx >= 0 && first_rvar_idx > xo_idx) {
                saw_commuted_unrolled_scanline = true;
                break;
            }
        }
        PGAS_CHECK(saw_commuted_unrolled_scanline);
    }

    // Invariant 6 (Multi-Consumer Disjoint Cone Splitting via `Func::clone_in`).
    {
        Buffer<float, 2> in2d(128, 128);
        in2d.fill(1.5f);
        Var x("x"), y("y");
        Func shared_pre("shared_pre"), out_a("out_a"), out_b("out_b");
        shared_pre(x, y) = in2d(clamp(x, 0, 127), clamp(y, 0, 127)) * 2.0f + 1.0f;
        out_a(x, y) = shared_pre(x, y) + shared_pre(Halide::min(x + 1, 127), y);
        out_b(x, y) = shared_pre(x, y) * 0.5f - shared_pre(x, Halide::min(y + 1, 127));
        out_a.set_estimates({{0, 128}, {0, 128}});
        out_b.set_estimates({{0, 128}, {0, 128}});

        Pipeline p_multi({out_a, out_b});
        FuncGraphInfo dag_m = analyze_func_graph(p_multi, cpu_target, cpu_hw);
        ScheduleTree baseline_m = generate_baseline_schedule(dag_m, cpu_target, cpu_hw);
        CPUCandidateConfig ccfg;
        ccfg.lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
        ccfg.allow_inline = false;
        ccfg.tile_y = 16;
        GPUCandidateConfig gcfg;
        Subgraph full_sg;
        for (size_t i = 0; i < dag_m.nodes.size(); ++i) {
            full_sg.func_indices.push_back(static_cast<int>(i));
            if (dag_m.nodes[i].is_output) {
                full_sg.root_cut_func_indices.push_back(static_cast<int>(i));
            }
        }
        ScheduleTree cand_m = baseline_m;
        apply_placement_and_storage(
            cand_m, dag_m, nullptr, full_sg, cpu_target, cpu_hw, ccfg, gcfg, GrammarTuningConfig{});
        const FuncScheduleSpec *sp_spec = cand_m.find_func("shared_pre");
        const bool has_split_cone =
            sp_spec != nullptr &&
            std::any_of(sp_spec->virtual_nodes.begin(), sp_spec->virtual_nodes.end(),
                        [](const VirtualStageSpec &vn) { return vn.kind == VirtualNodeKind::SplitCone; });
        PGAS_CHECK(has_split_cone);
        PGAS_CHECK(sp_spec->placement != PlacementKind::ComputeRoot);

        ScheduleTree parsed_m = ScheduleTree::parse_json(cand_m.to_json());
        PGAS_CHECK(parsed_m.structural_hash() == cand_m.structural_hash());
        std::string cpp_m = emit_schedule_source(cand_m, dag_m, cpu_target, "// clone_in");
        PGAS_CHECK(cpp_m.find(".clone_in(") != std::string::npos);
    }

    // Invariant 2 & Invariant 3 on GPU: Block-level `MemoryType::Register` GEMM + `.in()` `GPUShared`
    // staging of raw `ImageParam` wrappers, plus multi-update per-thread `MemoryType::Register` solver.
    {
        const Target gpu_t = get_host_target()
                                 .without_feature(Target::Metal)
                                 .without_feature(Target::Vulkan)
                                 .without_feature(Target::D3D12Compute)
                                 .without_feature(Target::OpenCL)
                                 .without_feature(Target::WebGPU)
                                 .with_feature(Target::CUDA)
                                 .with_feature(Target::CUDACapability80);
        if (gpu_t.supported()) {
            HardwareProfile gpu_hw = HardwareProfile::probe_for_target(gpu_t, /*allow_host_probe=*/false);
            ImageParam A(Float(32), 2, "A_mat"), B(Float(32), 2, "B_mat");
            A.dim(0).set_estimate(0, 128);
            A.dim(1).set_estimate(0, 64);
            B.dim(0).set_estimate(0, 64);
            B.dim(1).set_estimate(0, 128);
            Var x("x"), y("y");
            RDom rk(0, 64, "rk");
            Func prod("prod"), gemm_out("gemm_out");
            prod(x, y) = 0.0f;
            prod(x, y) += A(x, rk) * B(rk, y);
            gemm_out(x, y) = prod(x, y);
            gemm_out.bound(x, 0, 128).bound(y, 0, 128);
            gemm_out.set_estimates({{0, 128}, {0, 128}});

            Pipeline p_gemm(gemm_out);
            FuncGraphInfo dag_gemm = analyze_func_graph(p_gemm, gpu_t, gpu_hw);
            auto gemm_cands = enumerate_subgraph_candidates(dag_gemm, TraceReport{}, 0, gpu_t, gpu_hw, 20, 7);
            auto gemm_ranked = filter_and_rank_candidates(
                std::move(gemm_cands), dag_gemm, TraceReport{}, 0, gpu_t, gpu_hw, 12, 0);
            PGAS_CHECK(!gemm_ranked.empty());

            bool saw_block_reg_and_staged_in = false;
            for (const ScheduleTree &cand : gemm_ranked) {
                const FuncScheduleSpec *ps = cand.find_func("prod");
                if (!ps || ps->memory_type != MemoryType::Register || ps->bound_extents.size() < 2) {
                    continue;
                }
                bool any_in_staged = false;
                for (const FuncScheduleSpec &fs : cand.funcs) {
                    for (const VirtualStageSpec &vn : fs.virtual_nodes) {
                        if (vn.kind == VirtualNodeKind::WrapEdge &&
                            vn.memory_type == MemoryType::GPUShared &&
                            vn.vec_lanes >= 2) {
                            any_in_staged = true;
                            break;
                        }
                    }
                    if (any_in_staged) {
                        break;
                    }
                }
                if (any_in_staged) {
                    // Compile lowered CUDA module to prove `CheckGPUCrossTalk` + `PromoteGPURegisters` legality.
                    Func prod_c("prod"), gemm_c("gemm_out");
                    prod_c(x, y) = 0.0f;
                    prod_c(x, y) += A(x, rk) * B(rk, y);
                    gemm_c(x, y) = prod_c(x, y);
                    gemm_c.bound(x, 0, 128).bound(y, 0, 128);
                    gemm_c.set_estimates({{0, 128}, {0, 128}});
                    Pipeline p_compile(gemm_c);
                    cand.apply_to_pipeline(p_compile, gpu_t);
                    Module m = p_compile.compile_to_module(
                        p_compile.infer_arguments(), "pgas_gemm_reg", gpu_t.with_feature(Target::NoRuntime));
                    PGAS_CHECK(!m.functions().empty());
                    saw_block_reg_and_staged_in = true;
                    break;
                }
            }
            PGAS_CHECK(saw_block_reg_and_staged_in);

            // Multi-update per-thread `MemoryType::Register` solver (Invariant 3).
            ImageParam grid_in(Float(32), 3, "grid_in");
            grid_in.dim(0).set_estimate(0, 32);
            grid_in.dim(1).set_estimate(0, 32);
            grid_in.dim(2).set_estimate(0, 4);
            Var vi("vi"), vj("vj");
            Func mat("mat"), line_out("line_out");
            mat(x, y, vi, vj) = undef<float>();
            for (int i = 0; i < 4; ++i) {
                for (int j = 0; j < 4; ++j) {
                    mat(x, y, i, j) = (i == j ? 2.0f : 0.1f) + grid_in(x, y, i) * 0.01f;
                }
            }
            mat(x, y, 0, 0) = 1.0f / mat(x, y, 0, 0);
            mat(x, y, 1, 1) = mat(x, y, 1, 1) - mat(x, y, 1, 0) * mat(x, y, 0, 0);
            line_out(x, y) = mat(x, y, 0, 0) + mat(x, y, 1, 1) + mat(x, y, 2, 2) + mat(x, y, 3, 3);
            line_out.set_estimates({{0, 32}, {0, 32}});

            Pipeline p_mat(line_out);
            FuncGraphInfo dag_mat = analyze_func_graph(p_mat, gpu_t, gpu_hw);
            auto mat_cands = enumerate_subgraph_candidates(dag_mat, TraceReport{}, 0, gpu_t, gpu_hw, 12, 11);
            bool saw_thread_reg_solver = false;
            for (const ScheduleTree &cand : mat_cands) {
                const FuncScheduleSpec *ms = cand.find_func("mat");
                if (ms && ms->placement == PlacementKind::ComputeAt &&
                    ms->memory_type == MemoryType::Register &&
                    ms->bound_extents.size() == 4) {
                    Func mat_c("mat"), line_c("line_out");
                    mat_c(x, y, vi, vj) = undef<float>();
                    for (int i = 0; i < 4; ++i) {
                        for (int j = 0; j < 4; ++j) {
                            mat_c(x, y, i, j) = (i == j ? 2.0f : 0.1f) + grid_in(x, y, i) * 0.01f;
                        }
                    }
                    mat_c(x, y, 0, 0) = 1.0f / mat_c(x, y, 0, 0);
                    mat_c(x, y, 1, 1) = mat_c(x, y, 1, 1) - mat_c(x, y, 1, 0) * mat_c(x, y, 0, 0);
                    line_c(x, y) = mat_c(x, y, 0, 0) + mat_c(x, y, 1, 1) + mat_c(x, y, 2, 2) + mat_c(x, y, 3, 3);
                    Pipeline p_mat_c(line_c);
                    cand.apply_to_pipeline(p_mat_c, gpu_t);
                    Module m_mat = p_mat_c.compile_to_module(
                        p_mat_c.infer_arguments(), "pgas_mat_reg", gpu_t.with_feature(Target::NoRuntime));
                    PGAS_CHECK(!m_mat.functions().empty());
                    saw_thread_reg_solver = true;
                    break;
                }
            }
            PGAS_CHECK(saw_thread_reg_solver);
        }
    }

    return true;
}

bool test_extensions_1_to_5() {
    Target host_t = get_host_target();
    HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t, /*allow_host_probe=*/true);
    cpu_hw.core_topology.performance_cores = 16;
    cpu_hw.core_topology.smt_threads_per_core = 2;
    cpu_hw.core_topology.thread_stack_bytes = 1048576ULL;
    cpu_hw.simd.vector_bits = 256;
    cpu_hw.simd.num_vector_registers = 16;
    cpu_hw.cache_hierarchy.l1d_bytes_per_core = 32768;
    cpu_hw.cache_hierarchy.l2_bytes_per_core = 524288;
    cpu_hw.cache_hierarchy.slc_or_l3_bytes = 33554432;

    // 1. Config & ScheduleTree JSON / C++ Emitter round-trip for new Extension 1-5 fields.
    {
        TuningConfig cfg;
        cfg.func_graph.max_phase_lcm_period = 8;
        cfg.func_graph.sublinear_probe_max_growth_ratio = 1.75;
        cfg.grammar.enable_reuse_matrix_axis = false;
        cfg.grammar.enable_two_level_in_staging = false;
        cfg.grammar.enable_narrow_simd_widening = false;
        cfg.grammar.enable_cpu_async = false;
        cfg.grammar.max_async_producers_per_subgraph = 2;
        cfg.grammar.enable_gpu_shared_async = false;
        cfg.grammar.cpu_prefetch_offset = 3;
        cfg.grammar.gpu_max_registers_candidates = {48, 64, 96};
        cfg.search.parallel_compile_workers = 6;
        cfg.search.enable_isolated_subgraph_eval = false;
        cfg.search.isolated_subgraph_min_func_graph_nodes = 32;

        TuningConfig rt = TuningConfig::parse_json(cfg.to_json());
        PGAS_CHECK(rt.func_graph.max_phase_lcm_period == 8);
        PGAS_CHECK(std::abs(rt.func_graph.sublinear_probe_max_growth_ratio - 1.75) < 1e-6);
        PGAS_CHECK(!rt.grammar.enable_reuse_matrix_axis);
        PGAS_CHECK(!rt.grammar.enable_two_level_in_staging);
        PGAS_CHECK(!rt.grammar.enable_narrow_simd_widening);
        PGAS_CHECK(!rt.grammar.enable_cpu_async);
        PGAS_CHECK(rt.grammar.max_async_producers_per_subgraph == 2);
        PGAS_CHECK(!rt.grammar.enable_gpu_shared_async);
        PGAS_CHECK(rt.grammar.cpu_prefetch_offset == 3);
        PGAS_CHECK(rt.grammar.gpu_max_registers_candidates.size() == 3 &&
                   rt.grammar.gpu_max_registers_candidates[1] == 64);
        PGAS_CHECK(rt.search.parallel_compile_workers == 6);
        PGAS_CHECK(!rt.search.enable_isolated_subgraph_eval);
        PGAS_CHECK(rt.search.isolated_subgraph_min_func_graph_nodes == 32);
    }

    // 2. Extension 1: Operand reuse-matrix axis discovery (`c` in 4D conv) + CPU/GPU candidate codegen.
    {
        ImageParam in_act(Float(32), 4, "in_act");
        ImageParam filt(Float(32), 4, "filt");
        in_act.dim(0).set_estimate(0, 64);
        in_act.dim(1).set_estimate(0, 50);
        in_act.dim(2).set_estimate(0, 40);
        in_act.dim(3).set_estimate(0, 2);
        filt.dim(0).set_estimate(0, 64);
        filt.dim(1).set_estimate(0, 3);
        filt.dim(2).set_estimate(0, 3);
        filt.dim(3).set_estimate(0, 64);

        Var x("x"), y("y"), c("c"), n("n");
        RDom r(0, 3, 0, 3, 0, 64, "r");
        Func conv("conv"), relu("relu");
        conv(x, y, c, n) = 0.0f;
        conv(x, y, c, n) += filt(c, r.x, r.y, r.z) * in_act(r.z, x + r.x, y + r.y, n);
        relu(x, y, c, n) = max(conv(x, y, c, n), 0.0f);
        relu.set_estimates({{0, 48}, {0, 38}, {0, 64}, {0, 2}});

        Pipeline p_conv(relu);
        FuncGraphInfo dag_cpu = analyze_func_graph(p_conv, host_t, cpu_hw);
        const FuncNode *conv_n = dag_cpu.find_node("conv");
        const FuncNode *relu_n = dag_cpu.find_node("relu");
        PGAS_CHECK(conv_n != nullptr && relu_n != nullptr);
        PGAS_CHECK(conv_n->stages.size() == 2 && conv_n->stages[1].reuse_lane_dim == 2);
        PGAS_CHECK(!conv_n->stages[1].broadcast_partner_dims.empty());
        PGAS_CHECK(conv_n->preferred_reuse_lane_dim == 2 && relu_n->preferred_reuse_lane_dim == 2);

        auto cpu_cands = enumerate_subgraph_candidates(dag_cpu, TraceReport{}, 0, host_t, cpu_hw, 24, 1);
        bool saw_cpu_reuse_axis = false;
        for (const ScheduleTree &cand : cpu_cands) {
            const FuncScheduleSpec *cs = cand.find_func("conv");
            if (cs && !cs->storage_order.empty() && cs->storage_order[0] == "c") {
                saw_cpu_reuse_axis = true;
                break;
            }
        }
        PGAS_CHECK(saw_cpu_reuse_axis);

        if (host_t.arch == Target::X86) {
            Target gpu_t = host_t.with_feature(Target::CUDA).with_feature(Target::CUDACapability80);
            HardwareProfile gpu_hw = HardwareProfile::probe_for_target(gpu_t, /*allow_host_probe=*/false);
            gpu_hw.gpu.warp_or_simdgroup_width = 32;
            gpu_hw.gpu.max_threads_per_threadgroup = 1024;
            gpu_hw.gpu.threadgroup_memory_bytes = 49152;
            gpu_hw.gpu.max_registers_per_thread = 64;
            gpu_hw.gpu.compute_units = 48;

            FuncGraphInfo dag_gpu = analyze_func_graph(p_conv, gpu_t, gpu_hw);
            auto gpu_cands = enumerate_subgraph_candidates(dag_gpu, TraceReport{}, 0, gpu_t, gpu_hw, 20, 3);
            bool saw_gpu_reuse_and_async_shared = false;
            for (const ScheduleTree &cand : gpu_cands) {
                const FuncScheduleSpec *cs = cand.find_func("conv");
                if (!cs || cs->placement != PlacementKind::ComputeAt ||
                    cs->memory_type != MemoryType::Register) {
                    continue;
                }
                bool has_async_in = false;
                for (const FuncScheduleSpec &fs : cand.funcs) {
                    for (const VirtualStageSpec &vn : fs.virtual_nodes) {
                        if (vn.kind == VirtualNodeKind::WrapEdge &&
                            vn.memory_type == MemoryType::GPUSharedAsync) {
                            has_async_in = true;
                            break;
                        }
                    }
                    if (has_async_in) {
                        break;
                    }
                }
                if (has_async_in) {
                    // Compile lowered PTX module to verify `cp.async` + per-lane Register legality!
                    Func conv_c("conv"), relu_c("relu");
                    conv_c(x, y, c, n) = 0.0f;
                    conv_c(x, y, c, n) += filt(c, r.x, r.y, r.z) * in_act(r.z, x + r.x, y + r.y, n);
                    relu_c(x, y, c, n) = max(conv_c(x, y, c, n), 0.0f);
                    relu_c.set_estimates({{0, 48}, {0, 38}, {0, 64}, {0, 2}});
                    ScheduleTree roundtrip = ScheduleTree::parse_json(cand.to_json());
                    PGAS_CHECK(roundtrip.structural_hash() == cand.structural_hash());
                    Pipeline p_mod(relu_c);
                    roundtrip.apply_to_pipeline(p_mod, gpu_t);
                    Module m = p_mod.compile_to_module(
                        p_mod.infer_arguments(), "pgas_conv_reuse_async", gpu_t.with_feature(Target::NoRuntime));
                    PGAS_CHECK(!m.functions().empty());
                    saw_gpu_reuse_and_async_shared = true;
                    break;
                }
            }
            PGAS_CHECK(saw_gpu_reuse_and_async_shared);
        }
    }

    // 3. Extension 2: AST modular phase alignment (`y % 2`) & narrow-integer SIMD widening (`uint8 -> int16`).
    {
        ImageParam raw_u8(UInt(8), 2, "raw_u8");
        raw_u8.dim(0).set_estimate(0, 512);
        raw_u8.dim(1).set_estimate(0, 512);
        Var x("x"), y("y");
        Func demosaic("demosaic");
        demosaic(x, y) = select((y % 2) == 0,
                                cast<int16_t>(raw_u8(x, y)) + int16_t{3},
                                cast<int16_t>(raw_u8(x, y)) * int16_t{2});
        demosaic.set_estimates({{0, 512}, {0, 512}});

        Pipeline p_dem(demosaic);
        FuncGraphInfo dag_dem = analyze_func_graph(p_dem, host_t, cpu_hw);
        const FuncNode *dn = dag_dem.find_node("demosaic");
        PGAS_CHECK(dn != nullptr);
        PGAS_CHECK(dn->bytes_per_point == 2 && dn->min_ast_elem_bytes == 1);
        PGAS_CHECK(dn->phase_period_per_dim.size() >= 2 && dn->phase_period_per_dim[1] == 2);
        PGAS_CHECK((dn->align_quantum_y % 2) == 0);

        auto dem_cands = enumerate_subgraph_candidates(dag_dem, TraceReport{}, 0, host_t, cpu_hw, 12, 5);
        const int base_i16_lanes = cpu_hw.simd.natural_lanes(Int(16));
        bool saw_widened_vec_and_phase_unroll = false;
        for (const ScheduleTree &cand : dem_cands) {
            const FuncScheduleSpec *ds = cand.find_func("demosaic");
            if (!ds || ds->stages.empty()) {
                continue;
            }
            bool vec_widened = false;
            bool phase_unrolled = false;
            for (const SplitDirective &sp : ds->stages[0].splits) {
                for (const LoopBinding &lb : ds->stages[0].bindings) {
                    if (lb.var == sp.inner_var && lb.annotation == LoopAnnotation::Vectorize &&
                        sp.factor >= base_i16_lanes * 2) {
                        vec_widened = true;
                    }
                    if (lb.var == sp.inner_var && lb.annotation == LoopAnnotation::Unroll &&
                        sp.factor == 2) {
                        phase_unrolled = true;
                    }
                }
            }
            if (vec_widened && phase_unrolled) {
                saw_widened_vec_and_phase_unroll = true;
                break;
            }
        }
        PGAS_CHECK(saw_widened_vec_and_phase_unroll);
    }

    // 4. Extension 3: Symbolic finite-difference sublinear resampling detection (`cast<int>(floor(x / s))`).
    {
        ImageParam low_in(Float(32), 3, "low_in");
        low_in.dim(0).set_estimate(0, 32);
        low_in.dim(1).set_estimate(0, 32);
        low_in.dim(2).set_estimate(0, 4);
        Var x("x"), y("y"), c("c");
        RDom rk(0, 3, "rk");
        Func coarse_grid("coarse_grid"), upsampled("upsampled");
        coarse_grid(x, y, c) = 0.0f;
        coarse_grid(x, y, c) += low_in(clamp(x + rk - 1, 0, 31), y, c) * 0.33f;

        Expr gx = clamp(cast<int>(floor(cast<float>(x) / 16.0f)), 0, 30);
        Expr gy = clamp(cast<int>(floor(cast<float>(y) / 16.0f)), 0, 30);
        upsampled(x, y, c) = 0.5f * (coarse_grid(gx, gy, c) + coarse_grid(gx + 1, gy + 1, c));
        upsampled.set_estimates({{0, 512}, {0, 512}, {0, 4}});

        Pipeline p_up(upsampled);
        FuncGraphInfo dag_up = analyze_func_graph(p_up, host_t, cpu_hw);
        const FuncNode *gn = dag_up.find_node("coarse_grid");
        const FuncNode *un = dag_up.find_node("upsampled");
        PGAS_CHECK(gn != nullptr && un != nullptr);
        PGAS_CHECK(gn->is_structural_cut && gn->cut_reason == CutReason::CoarseUpsampleSource);
        bool saw_upsample_edge = false;
        for (const EdgeFootprint &ef : un->incoming_edges) {
            if (ef.producer_name == "coarse_grid" && ef.is_upsample && ef.decimation_factor >= 8) {
                saw_upsample_edge = true;
            }
        }
        PGAS_CHECK(saw_upsample_edge);
    }

    // 5. Extension 4: Strict `.async()`, `.prefetch()`, `.gpu_max_registers()`, and `.in().in()` legality guards.
    {
        Buffer<float, 2> src_buf(256, 256);
        for (int yy = 0; yy < 256; ++yy) {
            for (int xx = 0; xx < 256; ++xx) {
                src_buf(xx, yy) = static_cast<float>((xx * 5 + yy * 11) % 97) * 0.01f;
            }
        }
        auto build_chain = [&]() {
            Var x("x"), y("y");
            Func clamped = BoundaryConditions::repeat_edge(src_buf);
            Func blur_x("async_blur_x"), blur_y("async_blur_y"), out("async_out");
            blur_x(x, y) = (clamped(x - 1, y) + clamped(x, y) + clamped(x + 1, y)) * (1.0f / 3.0f);
            blur_y(x, y) = (blur_x(x, y - 1) + blur_x(x, y) + blur_x(x, y + 1)) * (1.0f / 3.0f);
            out(x, y) = blur_y(x, y) * 2.0f;
            out.set_estimates({{0, 256}, {0, 256}});
            return Pipeline(out);
        };

        Pipeline ref_p = build_chain();
        Buffer<float, 2> ref_out(256, 256);
        ref_p.realize(ref_out, host_t);

        FuncGraphInfo dag_a = analyze_func_graph(ref_p, host_t, cpu_hw);
        auto a_cands = enumerate_subgraph_candidates(dag_a, TraceReport{}, 0, host_t, cpu_hw, 24, 9);
        const ScheduleTree *valid_async_cand = nullptr;
        for (const ScheduleTree &cand : a_cands) {
            const FuncScheduleSpec *bx = cand.find_func("async_blur_x");
            if (bx && bx->async_producer) {
                PGAS_CHECK(!bx->hoist_storage);
                PGAS_CHECK(bx->placement == PlacementKind::StoreAtComputeAt);
                PGAS_CHECK(bx->fold_storage.has_value() && bx->fold_storage->factor >= 2);
                valid_async_cand = &cand;
                break;
            }
        }
        PGAS_CHECK(valid_async_cand != nullptr);

        // Execute valid CPU `.async()` candidate and verify exact numerical match + C++ emitter source!
        {
            ScheduleTree rt = ScheduleTree::parse_json(valid_async_cand->to_json());
            PGAS_CHECK(rt.structural_hash() == valid_async_cand->structural_hash());
            std::string cpp_src = emit_schedule_source(rt, dag_a, host_t, "async_test");
            PGAS_CHECK(cpp_src.find(".async()") != std::string::npos);

            Pipeline p_run = build_chain();
            rt.apply_to_pipeline(p_run, host_t);
            Buffer<float, 2> got_out(256, 256);
            p_run.realize(got_out, host_t);
            for (int yy = 0; yy < 256; ++yy) {
                for (int xx = 0; xx < 256; ++xx) {
                    PGAS_CHECK(std::abs(got_out(xx, yy) - ref_out(xx, yy)) < 1e-5f);
                }
            }
        }

        // Verify `Legality` rejects illegal `.async()` combinations:
        // (a) `hoist_storage == true` + `async_producer == true` -> cleared!
        {
            ScheduleTree bad_hoist = *valid_async_cand;
            FuncScheduleSpec *bx = bad_hoist.find_func("async_blur_x");
            PGAS_CHECK(bx != nullptr);
            bx->hoist_storage = true;
            bx->async_producer = true;
            apply_hardware_binding_and_legality(
                bad_hoist, dag_a, nullptr, host_t, cpu_hw, TuningConfig{}.grammar);
            PGAS_CHECK(!bad_hoist.find_func("async_blur_x")->async_producer);
        }
        // (b) Downstream `async_blur_y` marked `async_producer` while upstream `async_blur_x` is non-async
        //     `ComputeAt` inside `store_at` (`bad_producer_nesting_error` hazard) -> cleared!
        {
            ScheduleTree bad_nest = *valid_async_cand;
            FuncScheduleSpec *bx = bad_nest.find_func("async_blur_x");
            FuncScheduleSpec *by = bad_nest.find_func("async_blur_y");
            PGAS_CHECK(bx != nullptr && by != nullptr);
            bx->async_producer = false;
            bx->placement = PlacementKind::ComputeAt;
            bx->store_at_func.clear();
            bx->store_at_var.clear();
            bx->fold_storage.reset();
            by->placement = PlacementKind::StoreAtComputeAt;
            by->store_at_func = "async_out";
            by->store_at_var = bx->compute_at_var;
            by->hoist_storage = false;
            by->fold_storage = StorageFoldSpec{"y", 4, true};
            by->async_producer = true;
            apply_hardware_binding_and_legality(
                bad_nest, dag_a, nullptr, host_t, cpu_hw, TuningConfig{}.grammar);
            PGAS_CHECK(!bad_nest.find_func("async_blur_y")->async_producer);
        }
        // (c) `.async()` and `.prefetch()` on GPU target -> cleared; `.gpu_max_registers` preserved on CUDA!
        if (host_t.arch == Target::X86) {
            Target cuda_t = host_t.with_feature(Target::CUDA).with_feature(Target::CUDACapability80);
            HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t, /*allow_host_probe=*/false);
            ScheduleTree gpu_check = generate_baseline_schedule(dag_a, cuda_t, gpu_hw);
            FuncScheduleSpec *bx = gpu_check.find_func("async_blur_x");
            FuncScheduleSpec *out_s = gpu_check.find_func("async_out");
            PGAS_CHECK(bx != nullptr && out_s != nullptr);
            bx->async_producer = true;
            if (!out_s->stages.empty()) {
                out_s->stages[0].prefetches.push_back(PrefetchSpec{"async_blur_x", "y", "y", 2});
            }
            out_s->gpu_max_registers = 64;
            apply_hardware_binding_and_legality(
                gpu_check, dag_a, nullptr, cuda_t, gpu_hw, TuningConfig{}.grammar);
            PGAS_CHECK(!gpu_check.find_func("async_blur_x")->async_producer);
            PGAS_CHECK(gpu_check.find_func("async_out")->stages[0].prefetches.empty());
            PGAS_CHECK(gpu_check.find_func("async_out")->gpu_max_registers == 64);

            ScheduleTree rt_gpu = ScheduleTree::parse_json(gpu_check.to_json());
            PGAS_CHECK(rt_gpu.find_func("async_out")->gpu_max_registers == 64);
            std::string gpu_cpp = emit_schedule_source(rt_gpu, dag_a, cuda_t, "maxreg_test");
            PGAS_CHECK(gpu_cpp.find(".gpu_max_registers(::Halide::DeviceAPI::CUDA, 64)") != std::string::npos);
        }
    }

    return true;
}

bool test_five_universal_laws() {
    Target host_t = get_host_target();
    HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t, /*allow_host_probe=*/true);

    // 1. Law 1 (Memory Placement & Staging Law):
    //    (a) Per-edge LUT pass-through: `LUT(g(x, y))` cuts `LUT` (`data_dependent_gather`),
    //        while keeping pointwise image chain `f0 -> g -> out` in the same subgraph!
    //    (b) Slice-independent `(z, c)` pyramid: `has_slice_independent_pyramid == true` and
    //        zero `multiscale_boundary` cut when per-slice octaves fit in L2!
    {
        Var x("x"), y("y");
        Buffer<uint16_t, 2> raw_in(256, 256);
        raw_in.fill(128);
        Func lut("law1_lut"), f0("law1_f0"), g("law1_g"), out("law1_out");
        lut(x) = cast<uint8_t>(clamp(x / 4, 0, 255));
        f0(x, y) = raw_in(clamp(x, 0, 255), clamp(y, 0, 255)) + uint16_t(1);
        g(x, y) = f0(x, y) * uint16_t(2);
        out(x, y) = lut(clamp(cast<int>(g(x, y)), 0, 1023));
        out.set_estimates({{0, 256}, {0, 256}});
        Pipeline p_lut(out);
        FuncGraphInfo dag_lut = analyze_func_graph(p_lut, host_t, cpu_hw);
        const FuncNode *lut_n = dag_lut.find_node(lut.name());
        const FuncNode *f0_n = dag_lut.find_node(f0.name());
        const FuncNode *g_n = dag_lut.find_node(g.name());
        const FuncNode *out_n = dag_lut.find_node(out.name());
        PGAS_CHECK(lut_n && f0_n && g_n && out_n);
        PGAS_CHECK(lut_n->is_structural_cut && lut_n->cut_reason == CutReason::DataDependentGather);
        PGAS_CHECK(!f0_n->is_structural_cut && !g_n->is_structural_cut);
        PGAS_CHECK(f0_n->subgraph_id == out_n->subgraph_id && g_n->subgraph_id == out_n->subgraph_id);

        Var z("z"), c("c");
        Buffer<float, 4> vol_in(128, 128, 16, 2);
        vol_in.fill(1.0f);
        Func p0("law1_pyr0"), p1("law1_pyr1"), p2("law1_pyr2"), p3("law1_pyr3"), pout("law1_pout");
        p0(x, y, z, c) = vol_in(clamp(x, 0, 127), clamp(y, 0, 127), z, c);
        p1(x, y, z, c) = 0.5f * (p0(2 * x, 2 * y, z, c) + p0(2 * x + 1, 2 * y + 1, z, c));
        p2(x, y, z, c) = 0.5f * (p1(2 * x, 2 * y, z, c) + p1(2 * x + 1, 2 * y + 1, z, c));
        p3(x, y, z, c) = 0.5f * (p2(2 * x, 2 * y, z, c) + p2(2 * x + 1, 2 * y + 1, z, c));
        pout(x, y, z, c) = p1(x, y, z, c) + p2(x / 2, y / 2, z, c) + p3(x / 4, y / 4, z, c);
        pout.set_estimates({{0, 64}, {0, 64}, {0, 16}, {0, 2}});
        Pipeline p_pyr(pout);
        FuncGraphInfo dag_pyr = analyze_func_graph(p_pyr, host_t, cpu_hw);
        const FuncNode *p1_n = dag_pyr.find_node(p1.name());
        const FuncNode *p2_n = dag_pyr.find_node(p2.name());
        PGAS_CHECK(p1_n && p2_n);
        PGAS_CHECK(p1_n->has_slice_independent_pyramid && !p1_n->is_structural_cut);
        PGAS_CHECK(p2_n->has_slice_independent_pyramid && !p2_n->is_structural_cut);
    }

    // 2. Law 2 & Law 4 (2D Block-Register GPU GEMM Contraction + Co-Staged `.in()` `compute_with` + `cp.async`):
    if (host_t.arch == Target::X86) {
        Var x("x"), y("y");
        ImageParam A(Float(32), 2, "law2_A");
        ImageParam B(Float(32), 2, "law2_B");
        A.dim(0).set_estimate(0, 128).dim(1).set_estimate(0, 128);
        B.dim(0).set_estimate(0, 128).dim(1).set_estimate(0, 128);
        RDom r(0, 128, "r");
        Func prod("law2_prod"), mm_out("law2_mm_out");
        prod(x, y) = 0.0f;
        prod(x, y) += A(x, r) * B(r, y);
        mm_out(x, y) = prod(x, y);
        mm_out.bound(x, 0, 128).bound(y, 0, 128);
        Pipeline p_mm(mm_out);

        Target cuda_t = host_t.with_feature(Target::CUDA).with_feature(Target::CUDACapability80);
        HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t, /*allow_host_probe=*/false);
        FuncGraphInfo dag_mm = analyze_func_graph(p_mm, cuda_t, gpu_hw);
        auto mm_cands = enumerate_subgraph_candidates(dag_mm, TraceReport{}, 0, cuda_t, gpu_hw, 24, 17);

        bool saw_2d_block_reg_with_fused_async_in = false;
        for (const ScheduleTree &cand : mm_cands) {
            const FuncScheduleSpec *ps = cand.find_func("law2_prod");
            if (!ps || ps->placement != PlacementKind::ComputeAt ||
                ps->memory_type != MemoryType::Register || ps->stages.size() < 2) {
                continue;
            }
            int async_in_cnt = 0;
            bool saw_peer_cw = false;
            for (const FuncScheduleSpec &fs : cand.funcs) {
                for (const VirtualStageSpec &vn : fs.virtual_nodes) {
                    if (vn.kind == VirtualNodeKind::WrapEdge &&
                        vn.memory_type == MemoryType::GPUSharedAsync) {
                        ++async_in_cnt;
                        if (!vn.compute_with_peer_func.empty()) {
                            saw_peer_cw = true;
                        }
                    }
                }
            }
            if (async_in_cnt >= 2 && saw_peer_cw) {
                ScheduleTree rt = ScheduleTree::parse_json(cand.to_json());
                PGAS_CHECK(rt.structural_hash() == cand.structural_hash());
                std::string src = emit_schedule_source(rt, dag_mm, cuda_t, "law2_mm");
                PGAS_CHECK(src.find("MemoryType::GPUSharedAsync") != std::string::npos);
                PGAS_CHECK(src.find(".compute_with(") != std::string::npos);

                // Compile to PTX on a fresh Func clone to verify `CheckGPUCrossTalk`, `PromoteGPURegisters`, and `cp.async`!
                Func prod_c("law2_prod"), out_c("law2_mm_out");
                prod_c(x, y) = 0.0f;
                prod_c(x, y) += A(x, r) * B(r, y);
                out_c(x, y) = prod_c(x, y);
                out_c.bound(x, 0, 128).bound(y, 0, 128);
                Pipeline p_ptx(out_c);
                rt.apply_to_pipeline(p_ptx, cuda_t);
                Module m = p_ptx.compile_to_module(
                    p_ptx.infer_arguments(), "law2_mm_kern", cuda_t.with_feature(Target::NoRuntime));
                PGAS_CHECK(!m.functions().empty());
                saw_2d_block_reg_with_fused_async_in = true;
                break;
            }
        }
        PGAS_CHECK(saw_2d_block_reg_with_fused_async_in);
    }

    // 3. Law 3 & Law 4 (`rvar_mux_branch_factor` Constant-Folding Unroll + Zero-Overlap `ComputeAt(yi)` + Sibling `compute_with`):
    {
        Var x("x"), y("y");
        Buffer<float, 2> img(128, 128);
        img.fill(3.0f);
        Buffer<int, 1> ops(3);
        ops.fill(1);
        Func clamped = BoundaryConditions::repeat_edge(img);
        Func base("law4_base"), ix("law4_ix"), iy("law4_iy"), mux_acc("law3_mux"), out("law3_out");
        base(x, y) = sin(clamped(x, y)) * 2.0f + cos(clamped(x, y));
        ix(x, y) = base(x + 1, y) - base(x - 1, y);
        iy(x, y) = base(x, y + 1) - base(x, y - 1);
        mux_acc(x, y) = (ix(x - 1, y) + ix(x + 1, y)) + (iy(x, y - 1) + iy(x, y + 1));
        RDom r(0, 5, 0, 3, "rmux");
        r.where(r[0] == ops(r[1]));
        Expr v = mux_acc(x, y);
        mux_acc(x, y) = mux(r[0], {v + 1.0f, v * 2.0f + 1.0f, v * 3.0f - 1.0f, v * 0.5f + 2.0f, v + 4.0f});
        out(x, y) = mux_acc(x, y);
        out.set_estimates({{0, 128}, {0, 128}});

        Pipeline p(out);
        FuncGraphInfo dag = analyze_func_graph(p, host_t, cpu_hw);
        const FuncNode *mn = dag.find_node("law3_mux");
        PGAS_CHECK(mn != nullptr && mn->stages.size() == 2);
        PGAS_CHECK(mn->stages[1].rvar_mux_branch_factor >= 4);

        auto cands = enumerate_subgraph_candidates(dag, TraceReport{}, 0, host_t, cpu_hw, 48, 23);
        bool saw_unrolled_mux = false;
        bool saw_sibling_cw = false;
        for (const ScheduleTree &cand : cands) {
            const FuncScheduleSpec *ms = cand.find_func("law3_mux");
            if (ms && ms->stages.size() >= 2) {
                int unrolled_rvars = 0;
                for (const LoopBinding &lb : ms->stages[1].bindings) {
                    if (lb.is_rvar && lb.annotation == LoopAnnotation::Unroll) {
                        ++unrolled_rvars;
                    }
                }
                if (unrolled_rvars >= 2) {
                    saw_unrolled_mux = true;
                }
            }
            const FuncScheduleSpec *ixs = cand.find_func("law4_ix");
            const FuncScheduleSpec *iys = cand.find_func("law4_iy");
            if (ixs && iys &&
                (!ixs->compute_with_func.empty() || !iys->compute_with_func.empty())) {
                saw_sibling_cw = true;
            }
        }
        PGAS_CHECK(saw_unrolled_mux);
        PGAS_CHECK(saw_sibling_cw);
    }

    return true;
}

bool test_super_handwritten_extensions_1_to_5() {
    Target host_t = get_host_target();
    HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t, /*allow_host_probe=*/true);
    Target cuda_sm80 = host_t.with_feature(Target::CUDA).with_feature(Target::CUDACapability80);
    HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_sm80, /*allow_host_probe=*/false);

    // 1. Bounded depthwise+pointwise contraction on GPU: block-register promotion + `RVar`-sliced
    //    `GPUShared` `bound_extent` on `depthwise`, plus symbolic-bound thread-register + block-shared fusion.
    if (host_t.arch == Target::X86) {
        ImageParam in(Float(32), 4, "dw_in");
        ImageParam dw_f(Float(32), 3, "dw_f");
        ImageParam pw_f(Float(32), 2, "pw_f");
        Var d("d"), x("x"), y("y"), b("b");
        auto make_dw_pw = [&](bool bound_out) {
            Func dw("dw_conv"), pw("pw_conv"), out("dw_pw_out");
            RDom r_dw(0, 3, 0, 3, "r_dw");
            dw(d, x, y, b) = 0.0f;
            dw(d, x, y, b) += dw_f(d, r_dw.x, r_dw.y) * in(d, x + r_dw.x, y + r_dw.y, b);
            RDom rc(0, 32, "rc");
            pw(d, x, y, b) = 0.0f;
            pw(d, x, y, b) += pw_f(d, rc) * dw(rc, x, y, b);
            out(d, x, y, b) = max(pw(d, x, y, b), 0.0f);
            out.set_estimates({{0, 32}, {0, 64}, {0, 64}, {0, 2}});
            if (bound_out) {
                out.bound(d, 0, 32).bound(x, 0, 64).bound(y, 0, 64).bound(b, 0, 2);
            }
            return Pipeline(out);
        };
        in.set_estimates({{0, 32}, {0, 64}, {0, 64}, {0, 2}});
        dw_f.set_estimates({{0, 32}, {0, 3}, {0, 3}});
        pw_f.set_estimates({{0, 32}, {0, 32}});

        Pipeline p = make_dw_pw(/*bound_out=*/true);
        FuncGraphInfo dag = analyze_func_graph(p, cuda_sm80, gpu_hw);
        auto cands = enumerate_subgraph_candidates(dag, TraceReport{}, 0, cuda_sm80, gpu_hw, 64, 31);
        bool saw_bounded_reg_and_ro_slice = false;
        for (const ScheduleTree &cand : cands) {
            const FuncScheduleSpec *pws = cand.find_func("pw_conv");
            const FuncScheduleSpec *dws = cand.find_func("dw_conv");
            if (pws && dws &&
                pws->placement == PlacementKind::ComputeAt &&
                pws->memory_type == MemoryType::Register &&
                dws->placement == PlacementKind::ComputeAt &&
                dws->memory_type == MemoryType::GPUShared &&
                !dws->bound_extents.empty()) {
                saw_bounded_reg_and_ro_slice = true;
                Pipeline p_chk = make_dw_pw(/*bound_out=*/true);
                cand.apply_to_pipeline(p_chk, cuda_sm80);
                Module m = p_chk.compile_to_module(
                    p_chk.infer_arguments(), "pgas_dw_pw_sm80", cuda_sm80.with_feature(Target::NoRuntime));
                PGAS_CHECK(!m.functions().empty());
                break;
            }
        }
        PGAS_CHECK(saw_bounded_reg_and_ro_slice);

        // Also verify symbolic-bound `dw_pw_out` compiles cleanly to PTX without `guarded` crosstalk!
        Pipeline p_sym = make_dw_pw(/*bound_out=*/false);
        FuncGraphInfo dag_sym = analyze_func_graph(p_sym, cuda_sm80, gpu_hw);
        auto sym_cands = filter_and_rank_candidates(
            enumerate_subgraph_candidates(dag_sym, TraceReport{}, 0, cuda_sm80, gpu_hw, 64, 31),
            dag_sym, TraceReport{}, 0, cuda_sm80, gpu_hw, 6);
        PGAS_CHECK(!sym_cands.empty());
        Pipeline p_sym_chk = make_dw_pw(/*bound_out=*/false);
        sym_cands[0].apply_to_pipeline(p_sym_chk, cuda_sm80);
        Module m_sym = p_sym_chk.compile_to_module(
            p_sym_chk.infer_arguments(), "pgas_dw_pw_sym_sm80", cuda_sm80.with_feature(Target::NoRuntime));
        PGAS_CHECK(!m_sym.functions().empty());
    }

    // 2 & 3. Symbolic 4-channel `mux` output: inner `.unroll(ci)` + preserved 1-scanline
    //        `ComputeAt(pg_yi)` `Stack` fusion + pure `mux` input table inlining + `DimSpecializationSpec::modulus_val`.
    {
        ImageParam img(UInt(8), 3, "comp_in");
        Var x("x"), y("y"), c("c"), k("k");
        auto make_comp = [&]() {
            Func mux_tbl("comp_tbl"), row_state("comp_state"), out("comp_out");
            mux_tbl(x, y, k) = mux(k, {img(x, y, 0), img(x, y, 1), img(x, y, 2), img(x, y, 3)});
            row_state(x, y) = cast<uint16_t>(img(x, y, 0));
            RDom r(0, 3, "r_comp");
            row_state(x, y) = row_state(x, y) + cast<uint16_t>(mux_tbl(x, y, r));
            out(x, y, c) = cast<uint8_t>(mux(c, {row_state(x, y),
                                                 row_state(x, y) + uint16_t(1),
                                                 row_state(x, y) + uint16_t(2),
                                                 row_state(x, y) + uint16_t(3)}));
            out.set_estimates({{0, 256}, {0, 128}, {0, 4}});
            return Pipeline(out);
        };
        img.set_estimates({{0, 256}, {0, 128}, {0, 4}});

        Pipeline p = make_comp();
        FuncGraphInfo dag = analyze_func_graph(p, host_t, cpu_hw);
        const std::string out_name = p.outputs()[0].name();
        std::string state_name;
        std::string tbl_name;
        for (const FuncNode &dn : dag.nodes) {
            if (dn.name.rfind("comp_state", 0) == 0) {
                state_name = dn.name;
            } else if (dn.name.rfind("comp_tbl", 0) == 0) {
                tbl_name = dn.name;
            }
        }
        PGAS_CHECK(!state_name.empty() && !tbl_name.empty());
        auto cands = enumerate_subgraph_candidates(dag, TraceReport{}, 0, host_t, cpu_hw, 48, 37);
        bool saw_unrolled_c_inlined_tbl_and_yi_stack = false;
        for (const ScheduleTree &cand : cands) {
            const FuncScheduleSpec *os = cand.find_func(out_name);
            const FuncScheduleSpec *rs = cand.find_func(state_name);
            const FuncScheduleSpec *ts = cand.find_func(tbl_name);
            if (!os || !rs || !ts || os->stages.empty()) {
                continue;
            }
            bool has_unrolled_c = false;
            for (const LoopBinding &lb : os->stages[0].bindings) {
                if (lb.annotation == LoopAnnotation::Unroll && lb.var.find("pg_ci") == 0) {
                    has_unrolled_c = true;
                    break;
                }
            }
            if (has_unrolled_c &&
                ts->placement == PlacementKind::ComputeInline &&
                rs->placement == PlacementKind::ComputeAt &&
                rs->compute_at_var.find("pg_yi") == 0) {
                saw_unrolled_c_inlined_tbl_and_yi_stack = true;
                ScheduleTree mod_cand = cand;
                mod_cand.find_func(out_name)->specializations.push_back(DimSpecializationSpec{0, 0, 0, 16});
                const std::string json_rt = mod_cand.to_json();
                ScheduleTree parsed = ScheduleTree::parse_json(json_rt);
                PGAS_CHECK(parsed.structural_hash() == mod_cand.structural_hash());
                std::string cpp_src = emit_schedule_source(parsed, dag, host_t, "comp_spec");
                PGAS_CHECK(cpp_src.find(".specialize(") != std::string::npos);
                Pipeline p_chk = make_comp();
                parsed.apply_to_pipeline(p_chk, host_t);
                p_chk.compile_jit(host_t);
                break;
            }
        }
        PGAS_CHECK(saw_unrolled_c_inlined_tbl_and_yi_stack);
    }

    // 4 & 5. Coalesced 1D row-histogram GPU lane atomics + `CloneInSpec::anchor_func` across inlined caller.
    if (host_t.arch == Target::X86) {
        ImageParam lum(UInt(8), 2, "hist_lum");
        Var x("x"), y("y");
        auto make_hist = [&]() {
            Func clamped("hist_clamp"), hrows("hist_rows");
            clamped(x, y) = lum(clamp(x, 0, 255), clamp(y, 0, 127));
            RDom rx(0, 256, "rx");
            hrows(x, y) = 0;
            hrows(clamp(cast<int>(clamped(rx, y)), 0, 255), y) += 1;
            hrows.set_estimates({{0, 256}, {0, 128}});
            return Pipeline(hrows);
        };
        lum.set_estimates({{0, 256}, {0, 128}});

        Pipeline p = make_hist();
        FuncGraphInfo dag = analyze_func_graph(p, cuda_sm80, gpu_hw);
        auto cands = enumerate_subgraph_candidates(dag, TraceReport{}, 0, cuda_sm80, gpu_hw, 48, 41);
        bool saw_coalesced_row_atomic = false;
        for (const ScheduleTree &cand : cands) {
            const FuncScheduleSpec *hs = cand.find_func("hist_rows");
            if (hs && hs->stages.size() >= 2 && hs->stages[1].use_atomic) {
                for (const LoopBinding &lb : hs->stages[1].bindings) {
                    if (lb.is_rvar && (lb.annotation == LoopAnnotation::GPULane ||
                                       lb.annotation == LoopAnnotation::GPUThread)) {
                        saw_coalesced_row_atomic = true;
                        Pipeline p_chk = make_hist();
                        cand.apply_to_pipeline(p_chk, cuda_sm80);
                        Module m = p_chk.compile_to_module(
                            p_chk.infer_arguments(), "pgas_row_hist_sm80", cuda_sm80.with_feature(Target::NoRuntime));
                        PGAS_CHECK(!m.functions().empty());
                        break;
                    }
                }
            }
            if (saw_coalesced_row_atomic) {
                break;
            }
        }
        PGAS_CHECK(saw_coalesced_row_atomic);
    }

    // Halide's Metal backend has no atomics, so Metal scatter candidates must not use them.
    {
        ImageParam lum(UInt(8), 2, "mtl_hist_lum");
        Var x("x"), y("y");
        Func hrows("mtl_hist_rows");
        RDom rx(0, 256, "rx");
        hrows(x, y) = 0;
        hrows(clamp(cast<int>(lum(rx, y)), 0, 255), y) += 1;
        hrows.set_estimates({{0, 256}, {0, 128}});
        lum.set_estimates({{0, 256}, {0, 128}});
        Pipeline p(hrows);
        const Target webgpu_t("arm-64-macos-webgpu");
        const HardwareProfile webgpu_hw = HardwareProfile::probe_for_target(webgpu_t, /*allow_host_probe=*/false);
        FuncGraphInfo wdag = analyze_func_graph(p, webgpu_t, webgpu_hw);
        auto wcands = enumerate_subgraph_candidates(wdag, TraceReport{}, 0, webgpu_t, webgpu_hw, 48, 41);
        PGAS_CHECK(!wcands.empty());
        for (const ScheduleTree &cand : wcands) {
            for (const FuncScheduleSpec &fs : cand.funcs) {
                for (const StageScheduleSpec &ss : fs.stages) {
                    PGAS_CHECK(!ss.use_atomic);
                }
            }
        }

        const Target metal_t("arm-64-macos-metal");
        const HardwareProfile metal_hw = HardwareProfile::probe_for_target(metal_t, /*allow_host_probe=*/false);
        FuncGraphInfo mdag = analyze_func_graph(p, metal_t, metal_hw);
        auto mcands = enumerate_subgraph_candidates(mdag, TraceReport{}, 0, metal_t, metal_hw, 48, 41);
        bool saw_metal_atomic = false;
        for (const ScheduleTree &cand : mcands) {
            for (const FuncScheduleSpec &fs : cand.funcs) {
                for (const StageScheduleSpec &ss : fs.stages) {
                    if (ss.use_atomic) {
                        saw_metal_atomic = true;
                    }
                }
            }
        }
        PGAS_CHECK(saw_metal_atomic);
    }
    // Verify `CloneInSpec::anchor_func` lowers cleanly across an intermediate `ComputeInline` caller.
    {
        Buffer<float, 2> in(128, 128);
        in.fill(2.0f);
        Var x("x"), y("y");
        auto make_clone_dag = [&]() {
            Func shared_p("clone_shared_p"), inl_mid("clone_inl_mid"), c1("clone_c1"), out("clone_out");
            shared_p(x, y) = in(clamp(x, 0, 127), clamp(y, 0, 127)) * 2.0f + 1.0f;
            inl_mid(x, y) = shared_p(x, y) + 3.0f;
            c1(x, y) = inl_mid(x, y) * 0.5f;
            out(x, y) = c1(x, y) + shared_p(x, y);
            out.set_estimates({{0, 128}, {0, 128}});
            return Pipeline(out);
        };

        Pipeline p = make_clone_dag();
        FuncGraphInfo dag = analyze_func_graph(p, host_t, cpu_hw);
        ScheduleTree tree;
        tree.funcs.resize(dag.nodes.size());
        for (size_t i = 0; i < dag.nodes.size(); ++i) {
            tree.funcs[i] = build_safe_root_func_spec(dag.nodes[i], nullptr, host_t, cpu_hw);
        }
        FuncScheduleSpec *mid_s = tree.find_func("clone_inl_mid");
        FuncScheduleSpec *c1_s = tree.find_func("clone_c1");
        FuncScheduleSpec *sp_s = tree.find_func("clone_shared_p");
        PGAS_CHECK(mid_s && c1_s && sp_s && !c1_s->stages.empty());
        mid_s->placement = PlacementKind::ComputeInline;
        mid_s->stages.clear();
        VirtualStageSpec ci;
        ci.kind = VirtualNodeKind::SplitCone;
        ci.consumer_funcs.push_back("clone_inl_mid");
        ci.anchor_func = "clone_c1";
        ci.compute_at_var = c1_s->stages[0].reorder_vars.back();
        ci.vec_lanes = 8;
        sp_s->virtual_nodes.push_back(std::move(ci));
        sp_s->placement = PlacementKind::ComputeInline;
        sp_s->stages.clear();

        apply_hardware_binding_and_legality(tree, dag, nullptr, host_t, cpu_hw);
        PGAS_CHECK(sp_s->placement == PlacementKind::ComputeInline && sp_s->virtual_nodes.size() == 1);
        std::string cpp_src = emit_schedule_source(tree, dag, host_t, "clone_anchor_test");
        PGAS_CHECK(cpp_src.find(".clone_in(") != std::string::npos);

        Pipeline p_chk = make_clone_dag();
        tree.apply_to_pipeline(p_chk, host_t);
        Buffer<float, 2> res(128, 128);
        p_chk.realize(res, host_t);
        PGAS_CHECK(std::abs(res(10, 10) - 9.0f) < 1e-4f);

        // Verify `DecisionLog` records cuts, phases, winner decisions, and emits valid RFC 8259 JSON.
        DecisionLog dlog;
        dlog.target = host_t.to_string();
        dlog.schedule_mode = "full";
        dlog.outcome_mode = "profile_guided";
        dlog.budget_sec = 25.0;
        dlog.total_elapsed_sec = 4.2;
        dlog.total_candidates_evaluated = 12;
        dlog.baseline_wall_ms = 5.0;
        dlog.best_wall_ms = 1.25;
        dlog.speedup_vs_baseline = 4.0;
        dlog.equivalence_verified = true;
        BudgetTimer bt(25.0);
        dlog.record_func_graph_cuts(dag);
        dlog.record_phase("phase1_analyze_func_graph", 0.05, bt, "unit_test");
        dlog.record_winner_tree(dag, tree);
        dlog.rewrites.push_back(RewriteProposalEntry{
            "CloneSoftCut", {"clone_shared_p", "clone_c1"}, 1.30, true, 1.25, true, "accepted"});
        const std::string report_json = dlog.to_json();
        JsonValue parsed_rep = JsonParser(report_json, "DecisionLog").parse_root_object();
        PGAS_CHECK(parsed_rep.type == JsonType::Object);
        PGAS_CHECK(parsed_rep.object_val.count("phases") == 1);
        PGAS_CHECK(parsed_rep.object_val.count("cuts") == 1);
        PGAS_CHECK(parsed_rep.object_val.count("rewrites") == 1);
        PGAS_CHECK(parsed_rep.object_val.count("winner_funcs") == 1);
    }

    return true;
}

bool test_v2_five_modular_pillars() {
    const Target host_t = get_host_target();
    const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t);
    const Target cuda_sm80 = host_t.with_feature(Target::CUDA).with_feature(Target::CUDACapability80);
    const HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_sm80);

    // 1. Transitive diamond inline box propagation (`s1 -> s2 -> s3` + `s1 -> s3` must yield span_y == 3).
    {
        Var x("x"), y("y"), c("c");
        Buffer<float, 3> in(64, 64, 3);
        in.fill(1.0f);
        Func s1("dia_s1"), s2("dia_s2"), s3("dia_s3");
        s1(x, y, c) = in(clamp(x, 0, 63), clamp(y, 0, 63), c);
        s2(x, y, c) = 0.25f * (s1(x, y - 1, c) + 2.0f * s1(x, y, c) + s1(x, y + 1, c));
        s3(x, y, c) = 1.5f * s1(x, y, c) - 0.5f * s2(x, y, c);
        s3.set_estimates({{0, 64}, {0, 64}, {0, 3}});

        Pipeline p(s3);
        FuncGraphInfo dag = analyze_func_graph(p, host_t, cpu_hw);
        const FuncNode *n1 = dag.find_node(s1.name());
        const FuncNode *n3 = dag.find_node(s3.name());
        PGAS_CHECK(n1 != nullptr && n3 != nullptr);
        std::vector<int64_t> box = compute_exact_producer_box_extents(dag, *n1, *n3, {64, 1, 3});
        PGAS_CHECK(box.size() >= 2 && box[1] == 3);
    }

    // 2. Module 1 (`VirtualNodes` `SelfWrapRoot` privatized scatter histogram + JSON/C++ round-trip) &
    //    Module 5 (`GuardSynthesizer` conjunctive scalar + buffer-dim + stride collapse).
    {
        Var d("d"), x("x"), y("y"), b("b");
        ImageParam inp(Float(32), 4, "gs_inp");
        ImageParam dw_f(Float(32), 4, "gs_dw");
        Param<int> k_rad("gs_krad");
        inp.dim(0).set_estimate(0, 16);
        inp.dim(1).set_estimate(0, 64);
        inp.dim(2).set_estimate(0, 64);
        inp.dim(3).set_estimate(0, 2);
        dw_f.dim(0).set_estimate(0, 1);
        dw_f.dim(1).set_estimate(0, 16);
        dw_f.dim(2).set_estimate(0, 3);
        dw_f.dim(3).set_estimate(0, 3);
        k_rad.set_estimate(4);

        auto build_guard_pipe = [&]() {
            Func bounded("gs_bounded"), conv("gs_conv"), out("gs_out");
            bounded(d, x, y, b) = inp(clamp(d, 0, 15), clamp(x, 0, 63), clamp(y, 0, 63), clamp(b, 0, 1));
            RDom r(0, dw_f.dim(0).extent(), 0, dw_f.dim(2).extent(), 0, k_rad, "gs_r");
            conv(d, x, y, b) = 0.0f;
            conv(d, x, y, b) += dw_f(r.x, d, r.y, 0) *
                                bounded(d / dw_f.dim(0).extent(), x + r.y - 1, y + r.z, b);
            out(d, x, y, b) = max(conv(d, x, y, b), 0.0f);
            out.set_estimates({{0, 16}, {0, 64}, {0, 64}, {0, 2}});
            return Pipeline(out);
        };

        Pipeline p = build_guard_pipe();
        FuncGraphInfo dag = analyze_func_graph(p, host_t, cpu_hw);
        ScheduleTree tree = generate_baseline_schedule(dag, host_t, cpu_hw);
        synthesize_fast_path_guards(tree, dag, GrammarTuningConfig{});
        const FuncScheduleSpec *out_sp = tree.find_func(p.outputs()[0].name());
        PGAS_CHECK(out_sp != nullptr && !out_sp->param_guards.empty());

        bool saw_scalar_eq = false;
        bool saw_stride_eq = false;
        for (const ParamGuardSpec &pg : out_sp->param_guards) {
            if (pg.kind == ParamGuardKind::ScalarEq && pg.param_name == "gs_krad" && pg.value == 4) {
                saw_scalar_eq = true;
            }
            if (pg.kind == ParamGuardKind::BufferStrideEq && pg.param_name == "gs_dw" &&
                pg.dim_index == 1 && pg.value == 1) {
                saw_stride_eq = true;
            }
        }
        PGAS_CHECK(saw_scalar_eq && saw_stride_eq);

        // Verify JSON serialization + deserialization preserves `param_guards` and `virtual_nodes`.
        ScheduleTree roundtrip = ScheduleTree::parse_json(tree.to_json());
        PGAS_CHECK(roundtrip.structural_hash() == tree.structural_hash());
        std::string cpp_code = emit_schedule_source(roundtrip, dag, host_t, "guard_test");
        PGAS_CHECK(cpp_code.find(".specialize(pg_guard_cond)") != std::string::npos);

        // Verify live execution on both matching fast-path (`k_rad = 4`) and fallback (`k_rad = 2`).
        Buffer<float, 4> b_in(16, 64, 64, 2);
        Buffer<float, 4> b_dw(1, 16, 3, 3);
        b_in.fill(0.5f);
        b_dw.fill(0.25f);
        inp.set(b_in);
        dw_f.set(b_dw);

        Pipeline p_run = build_guard_pipe();
        roundtrip.apply_to_pipeline(p_run, host_t);
        for (int kr : {4, 2}) {
            k_rad.set(kr);
            Buffer<float, 4> b_out(16, 64, 64, 2);
            p_run.realize(b_out, host_t);
            const float expected = static_cast<float>(3 * kr) * (0.5f * 0.25f);
            PGAS_CHECK(std::abs(b_out(3, 10, 10, 0) - expected) < 1e-4f);
        }
    }

    // 3. Module 2 (`Fusion` Bounded Gather Halo) + Module 3 (`TensorTiler` Multi-Warp CTA) +
    //    Module 4 (`IsoSearch` Subgraph Isomorphism Grouping).
    {
        Var c("c"), x("x"), y("y"), n("n");
        ImageParam act(Float(32), 4, "tt_act");
        ImageParam flt(Float(32), 4, "tt_flt");
        act.dim(0).set_bounds(0, 64);
        act.dim(1).set_bounds(0, 42);
        act.dim(2).set_bounds(0, 34);
        act.dim(3).set_bounds(0, 2);
        flt.dim(0).set_bounds(0, 64);
        flt.dim(1).set_bounds(0, 3);
        flt.dim(2).set_bounds(0, 3);
        flt.dim(3).set_bounds(0, 64);

        auto make_conv = [&]() {
            Func conv("tt_conv"), relu("tt_relu");
            RDom r(0, 64, 0, 3, 0, 3, "tt_r");
            conv(c, x, y, n) = 0.0f;
            conv(c, x, y, n) += flt(c, r.y, r.z, r.x) * act(r.x, x + r.y, y + r.z, n);
            relu(c, x, y, n) = max(conv(c, x, y, n), 0.0f);
            relu.output_buffer().dim(0).set_bounds(0, 64);
            relu.output_buffer().dim(1).set_bounds(0, 40);
            relu.output_buffer().dim(2).set_bounds(0, 32);
            relu.output_buffer().dim(3).set_bounds(0, 2);
            relu.set_estimates({{0, 64}, {0, 40}, {0, 32}, {0, 2}});
            return Pipeline(relu);
        };

        Pipeline p = make_conv();
        FuncGraphInfo dag = analyze_func_graph(p, cuda_sm80, gpu_hw);
        auto cands = enumerate_subgraph_candidates(dag, TraceReport{}, 0, cuda_sm80, gpu_hw, 48, 77);
        bool saw_multiwarp_reg_block = false;
        const std::string relu_name = p.outputs()[0].name();
        std::string conv_name;
        for (const FuncNode &fn : dag.nodes) {
            if (!fn.is_output && !fn.is_wrapper) {
                conv_name = fn.name;
            }
        }
        for (const ScheduleTree &cand : cands) {
            const FuncScheduleSpec *cs = cand.find_func(conv_name);
            const FuncScheduleSpec *rs = cand.find_func(relu_name);
            if (cs && rs && cs->memory_type == MemoryType::Register && !rs->stages.empty()) {
                int n_thr_loops = 0;
                for (const LoopBinding &lb : rs->stages[0].bindings) {
                    if (lb.annotation == LoopAnnotation::GPUThread ||
                        lb.annotation == LoopAnnotation::GPULane) {
                        ++n_thr_loops;
                    }
                }
                if (n_thr_loops >= 2) {
                    Pipeline p_chk = make_conv();
                    cand.apply_to_pipeline(p_chk, cuda_sm80);
                    Module m = p_chk.compile_to_module(
                        p_chk.infer_arguments(), "pgas_multiwarp_conv", cuda_sm80.with_feature(Target::NoRuntime));
                    PGAS_CHECK(!m.functions().empty());
                    saw_multiwarp_reg_block = true;
                    break;
                }
            }
        }
        PGAS_CHECK(saw_multiwarp_reg_block);

        // Verify `IsoSearch` groups structurally identical subgraphs in the same cache regime.
        Func b0("iso_b0"), a1("iso_a1"), a2("iso_a2"), out_iso("iso_out");
        Buffer<float, 2> iso_in(512, 512);
        iso_in.fill(1.0f);
        b0(x, y) = iso_in(clamp(x, 0, 511), clamp(y, 0, 511));
        a1(x, y) = b0(x - 1, y) + 2.0f * b0(x, y) + b0(x + 1, y);
        a2(x, y) = a1(x - 1, y) + 2.0f * a1(x, y) + a1(x + 1, y);
        out_iso(x, y) = a2(x, y) * 0.25f;
        out_iso.set_estimates({{0, 512}, {0, 512}});
        Pipeline p_iso(out_iso);
        FuncGraphInfo iso_dag = analyze_func_graph(p_iso, host_t, cpu_hw);
        const FuncNode *na1 = iso_dag.find_node(a1.name());
        const FuncNode *na2 = iso_dag.find_node(a2.name());
        const FuncNode *nb0 = iso_dag.find_node(b0.name());
        PGAS_CHECK(nb0 && na1 && na2);
        Subgraph sg0{0, {na1->topo_index}, {na1->topo_index}, {nb0->topo_index}};
        Subgraph sg1{1, {na2->topo_index}, {na2->topo_index}, {na1->topo_index}};
        auto groups = build_subgraph_isomorphism_groups(iso_dag, {sg0, sg1}, cpu_hw);
        PGAS_CHECK(groups.size() == 1 && groups[0].member_subgraphs.size() == 2);
    }

    return true;
}

// Compile-throughput changes (PROGRESS.md 6.3): input-safe RoundUp tails and the worker wire format.
bool test_compile_throughput() {
    const Target host_t = get_host_target();
    const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t);
    Var x("x"), y("y");
    ImageParam in(Float(32), 2, "ct_in");

    // Over-computing a Func that reads the input only through a boundary condition cannot widen the
    // input region, so it may RoundUp; outputs and raw-input readers may not.
    Func clamped = BoundaryConditions::repeat_edge(in);
    Func bx("ct_bx"), by("ct_by");
    bx(x, y) = clamped(x - 1, y) + clamped(x, y) + clamped(x + 1, y);
    by(x, y) = bx(x, y - 1) + bx(x, y) + bx(x, y + 1);
    by.set_estimates({{0, 1000}, {0, 600}});
    in.set_estimates({{0, 1000}, {0, 600}});
    Pipeline safe_p(by);
    FuncGraphInfo safe_dag = analyze_func_graph(safe_p, host_t, cpu_hw);
    PGAS_CHECK(safe_dag.find_node(bx.name())->round_up_safe);
    PGAS_CHECK(!safe_dag.find_node(by.name())->round_up_safe);

    Func rx("ct_rx"), rout("ct_rout");
    rx(x, y) = sqrt(in(x, y) * in(x + 1, y) + in(x + 2, y) * in(x + 3, y) + 1.0f);
    rout(x, y) = rx(x, y - 1) + rx(x, y) + rx(x, y + 1) + rx(x - 1, y) + rx(x + 1, y);
    rout.set_estimates({{1, 995}, {1, 598}});
    FuncGraphInfo raw_dag = analyze_func_graph(Pipeline(rout), host_t, cpu_hw);
    PGAS_CHECK(!raw_dag.find_node(rx.name())->round_up_safe);

    // Codegen-time canonicalization promotes ShiftInwards to RoundUp only on safe Funcs, and the
    // result still runs on an input sized exactly to its estimates (an illegal over-read would fail
    // bounds checks).
    auto split_tails = [](const ScheduleTree &tree, const std::string &name) {
        std::set<TailStrategy> tails;
        if (const FuncScheduleSpec *fs = tree.find_func(name)) {
            for (const StageScheduleSpec &st : fs->stages) {
                for (const SplitDirective &sp : st.splits) {
                    tails.insert(sp.tail);
                }
            }
        }
        return tails;
    };
    // Every enumerated (and legalized) candidate across all subgraphs, canonicalized for codegen.
    auto all_candidates = [&](const FuncGraphInfo &dag) {
        std::vector<ScheduleTree> out;
        const int num_sg = (std::max)(1, static_cast<int>(dag.subgraphs.size()));
        for (int sg = 0; sg < num_sg; ++sg) {
            for (ScheduleTree &t : enumerate_subgraph_candidates(dag, TraceReport{}, sg, host_t, cpu_hw, 48, 11)) {
                promote_round_up_tails(t, dag);
                out.push_back(std::move(t));
            }
        }
        return out;
    };
    std::optional<ScheduleTree> rounded;
    for (const ScheduleTree &cand : all_candidates(safe_dag)) {
        const std::set<TailStrategy> tails = split_tails(cand, bx.name());
        PGAS_CHECK(!tails.count(TailStrategy::ShiftInwards));
        if (tails.count(TailStrategy::RoundUp) && !rounded.has_value()) {
            rounded = cand;
        }
    }
    PGAS_CHECK(rounded.has_value());
    bool raw_split = false;
    for (const ScheduleTree &cand : all_candidates(raw_dag)) {
        const std::set<TailStrategy> tails = split_tails(cand, rx.name());
        PGAS_CHECK(!tails.count(TailStrategy::RoundUp));
        raw_split = raw_split || !tails.empty();
    }
    PGAS_CHECK(raw_split);

    Buffer<float> input(1000, 600);
    input.for_each_element([&](int i, int j) { input(i, j) = static_cast<float>((i * 7 + j * 13) % 31); });
    in.set(input);
    Buffer<float> expected = safe_p.realize({1000, 600}, host_t);
    Func bx2("ct_bx"), by2("ct_by");
    bx2(x, y) = clamped(x - 1, y) + clamped(x, y) + clamped(x + 1, y);
    by2(x, y) = bx2(x, y - 1) + bx2(x, y) + bx2(x, y + 1);
    by2.set_estimates({{0, 1000}, {0, 600}});
    Pipeline scheduled(by2);
    rounded->apply_to_pipeline(scheduled, host_t);
    Buffer<float> got = scheduled.realize({1000, 600}, host_t);
    bool same = true;
    got.for_each_element([&](int i, int j) { same = same && got(i, j) == expected(i, j); });
    PGAS_CHECK(same);

    // Worker frames survive arbitrary chunking and carry payloads containing newlines.
    const std::string stream = encode_worker_frame("EVAL", 7, "line1\nline2\n") + encode_worker_frame("GO", 7);
    WorkerFrameDecoder decoder;
    std::vector<WorkerFrame> frames;
    for (size_t i = 0; i < stream.size(); i += 3) {
        decoder.append(stream.data() + i, (std::min)(size_t{3}, stream.size() - i));
        WorkerFrame f;
        while (decoder.pop(&f)) {
            frames.push_back(f);
        }
    }
    PGAS_CHECK(frames.size() == 2);
    PGAS_CHECK(frames[0].command == "EVAL" && frames[0].id == 7 && frames[0].payload == "line1\nline2\n");
    PGAS_CHECK(frames[1].command == "GO" && frames[1].payload.empty());

    // Inputs whose required region depends on their own extent (a reduction over the whole input)
    // must be sized from their estimates, as RunGen does; a bounds query alone yields 1x1.
    ImageParam hist_in(UInt(8), 2, "ct_hist_in");
    hist_in.set_estimates({{0, 64}, {0, 48}});
    RDom r(0, hist_in.width(), 0, hist_in.height());
    Func hist("ct_hist");
    hist(x) = 0;
    hist(clamp(cast<int>(hist_in(r.x, r.y)), 0, 255)) += 1;
    hist.set_estimates({{0, 256}});
    Pipeline hist_p(hist);
    FuncGraphInfo hist_dag = analyze_func_graph(hist_p, host_t, cpu_hw);
    ScopedParameterBindings hist_guard(hist_p);
    PreparedPipelineIO hist_io = prepare_pipeline_io(hist_p, hist_dag, host_t, Options{}, /*use_proxy_scale=*/false);
    const Buffer<> &hb = hist_io.input_buffers.at(hist_in.name());
    PGAS_CHECK(hb.dim(0).extent() == 64 && hb.dim(1).extent() == 48);
    return true;
}

// Rule 4 keeps a `.bound_extent()` only while it covers the producer region required at its
// compute_at loop (PROGRESS.md 6.3 gap 1: a bound from a mis-modeled anchor box failed to compile).
bool test_bound_extents_cover_compute_site() {
    const Target host_t = get_host_target();
    const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t);
    Var x("x"), y("y");
    auto make_pipeline = [&]() {
        Func p("be_p"), c("be_c");
        p(x, y) = x + y * 3;
        c(x, y) = p(x, y) + p(x + 1, y);
        c.set_estimates({{0, 128}, {0, 64}});
        return Pipeline(c);
    };
    Pipeline ref = make_pipeline();
    FuncGraphInfo dag = analyze_func_graph(ref, host_t, cpu_hw);
    PGAS_CHECK(dag.nodes.size() == 2);
    const std::string p_name = dag.nodes[0].name;
    const std::string c_name = dag.nodes[1].name;
    Buffer<int> expected = ref.realize({128, 64}, host_t);

    // `p` needs 9 points in x per `c_xo` iteration and a full 129-point row per `y` iteration.
    for (const std::string at_var : {"c_xo", "y"}) {
        ScheduleTree tree;
        tree.funcs.resize(dag.nodes.size());
        for (size_t i = 0; i < dag.nodes.size(); ++i) {
            tree.funcs[i] = build_safe_root_func_spec(dag.nodes[i], nullptr, host_t, cpu_hw);
        }
        FuncScheduleSpec *ps = tree.find_func(p_name);
        FuncScheduleSpec *cs = tree.find_func(c_name);
        PGAS_CHECK(ps && cs);
        StageScheduleSpec cst;
        cst.stage_index = 0;
        cst.splits.push_back({"x", "c_xo", "c_xi", 8, TailStrategy::ShiftInwards, false});
        cst.reorder_vars = {"c_xi", "c_xo", "y"};
        cs->stages = {cst};
        StageScheduleSpec pst;
        pst.stage_index = 0;
        ps->stages = {pst};
        ps->placement = PlacementKind::ComputeAt;
        ps->compute_at_func = c_name;
        ps->compute_at_var = at_var;
        ps->bound_extents = {{"x", 9}, {"y", 1}};

        apply_hardware_binding_and_legality(tree, dag, nullptr, host_t, cpu_hw);
        PGAS_CHECK(ps->placement == PlacementKind::ComputeAt && ps->compute_at_var == at_var);
        std::set<std::string> bounded;
        for (const BoundExtentSpec &be : ps->bound_extents) {
            bounded.insert(be.dim_var);
        }
        PGAS_CHECK(bounded.count("y") == 1);
        PGAS_CHECK(bounded.count("x") == (at_var == "c_xo" ? 1u : 0u));

        Pipeline p_chk = make_pipeline();
        tree.apply_to_pipeline(p_chk, host_t);
        Buffer<int> got = p_chk.realize({128, 64}, host_t);
        bool same = true;
        got.for_each_element([&](int i, int j) { same = same && got(i, j) == expected(i, j); });
        PGAS_CHECK(same);
    }
    return true;
}

bool test_gpu_upsample_octave_cap_and_multistage_parallel_guard() {
    const Target host_t = get_host_target();
    const Target cuda_t = host_t.with_feature(Target::CUDA).with_feature(Target::CUDACapability80);
    const HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t);
    const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t);
    Var x("x"), y("y");

    // 1. A 4-octave GPU upsampling chain (matching local_laplacian's upsample->pointwise pattern)
    // must be cut rather than fused into one subgraph spanning > 2 octaves.
    {
        ImageParam in(Float(32), 2, "up_in");
        in.set_estimates({{0, 512}, {0, 512}});
        Func clamped = BoundaryConditions::repeat_edge(in);
        std::vector<Func> g(4), outg(4);
        g[0](x, y) = clamped(x, y) * 2.0f;
        for (int j = 1; j < 4; ++j) {
            Func dy("dy_" + std::to_string(j)), dx("dx_" + std::to_string(j));
            dy(x, y) = (g[j - 1](x, 2 * y) + g[j - 1](x, 2 * y + 1)) * 0.5f;
            dx(x, y) = (dy(2 * x, y) + dy(2 * x + 1, y)) * 0.5f;
            g[j] = dx;
        }
        outg[3](x, y) = g[3](x, y) + 1.0f;
        for (int j = 2; j >= 0; --j) {
            Func ux("ux_" + std::to_string(j)), uy("uy_" + std::to_string(j));
            ux(x, y) = lerp(g[j](x, y), outg[j + 1](x / 2, y / 2), 0.5f);
            uy(x, y) = (ux(x, y) + ux(x, y + 1)) * 0.5f;
            outg[j](x, y) = uy(x, y) + g[j](x, y);
        }
        outg[0].set_estimates({{0, 512}, {0, 512}});
        FuncGraphInfo gpu_dag = analyze_func_graph(Pipeline(outg[0]), cuda_t, gpu_hw);
        PGAS_CHECK(gpu_dag.find_node(outg[2].name())->is_structural_cut);
    }

    // 2. A many-stage ComputeRoot Func with small per-stage work must not emit `.parallel()` on
    // its pure update stages.
    {
        Func f("ms_f");
        f(x, y) = x + y;
        for (int s = 0; s < 6; ++s) {
            f(x, y) = f(x, y) + 1;
        }
        f.set_estimates({{0, 128}, {0, 64}});  // 8192 points * 1 op < min_parallel_work_ops * 4
        FuncGraphInfo dag = analyze_func_graph(Pipeline(f), host_t, cpu_hw);
        ScheduleTree base = generate_baseline_schedule(dag, host_t, cpu_hw);
        const FuncScheduleSpec *fs = base.find_func("ms_f");
        PGAS_CHECK(fs && fs->stages.size() >= 6);
        for (const StageScheduleSpec &st : fs->stages) {
            if (st.stage_index == 0) {
                continue;
            }
            for (const LoopBinding &lb : st.bindings) {
                PGAS_CHECK(lb.annotation != LoopAnnotation::Parallel);
            }
        }
    }

    return true;
}

bool test_prefetch_root_only_isolated_helper_and_v1_json_rejection() {
    const Target host_t = get_host_target();
    const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t);
    Var x("x"), y("y");

    // 1. `.prefetch()` targeting a ComputeAt producer must be dropped by Legality (only ComputeRoot
    // targets are legal so enclosing ComputeAt bounds don't expand into giant inner prefetch loops).
    {
        Func prod("pf_prod"), cons("pf_cons"), out("pf_out");
        prod(x, y) = x + y;
        cons(x, y) = prod(x, y) + prod(x + 1, y);
        out(x, y) = cons(x, y) * 2;
        out.set_estimates({{0, 128}, {0, 64}});

        Pipeline p(out);
        FuncGraphInfo dag = analyze_func_graph(p, host_t, cpu_hw);
        ScheduleTree tree;
        tree.funcs.resize(dag.nodes.size());
        for (size_t i = 0; i < dag.nodes.size(); ++i) {
            tree.funcs[i] = build_safe_root_func_spec(dag.nodes[i], nullptr, host_t, cpu_hw);
        }
        FuncScheduleSpec *ps = tree.find_func(prod.name());
        FuncScheduleSpec *cs = tree.find_func(cons.name());
        FuncScheduleSpec *os = tree.find_func(out.name());
        PGAS_CHECK(ps && cs && os && !os->stages.empty() && !cs->stages.empty() && !ps->stages.empty());
        ps->placement = PlacementKind::ComputeAt;
        ps->compute_at_func = cons.name();
        ps->compute_at_var = cs->stages[0].reorder_vars.back();

        PrefetchSpec bad_pf;
        bad_pf.target_func = prod.name();
        bad_pf.at_var = cs->stages[0].reorder_vars.back();
        bad_pf.from_var = cs->stages[0].reorder_vars.front();
        bad_pf.offset = 2;
        cs->stages[0].prefetches.push_back(bad_pf);

        apply_hardware_binding_and_legality(tree, dag, nullptr, host_t, cpu_hw);
        PGAS_CHECK(cs->stages[0].prefetches.empty());
        PGAS_CHECK(ps->placement == PlacementKind::ComputeAt);
    }

    // 2. Isolated sub-pipeline evaluation must cleanly inline/root a shared helper whose full-DAG
    // `compute_at_func` points into a peer subgraph, rather than falling back or failing.
    {
        ImageParam in(Float(32), 2, "iso_in");
        in.set_estimates({{0, 1024}, {0, 1024}});
        Func helper("iso_helper");
        helper(x, y) = in(clamp(x, 0, 1023), clamp(y, 0, 1023)) * 2.0f;

        Func sg0_a("iso_sg0_a"), sg0_b("iso_sg0_b");
        sg0_a(x, y) = helper(x, y) + 1.0f;
        RDom r0(0, 8, "r0");
        sg0_b(x, y) = 0.0f;
        sg0_b(x, y) += sg0_a(x, y) + cast<float>(r0);

        Func sg1_a("iso_sg1_a"), out("iso_out");
        sg1_a(x, y) = sg0_b(clamp(cast<int>(helper(x, y)), 0, 511), clamp(y / 2, 0, 511)) + helper(x, y);
        RDom r1(0, 8, "r1");
        out(x, y) = 0.0f;
        out(x, y) += sg1_a(x, y) + cast<float>(r1);
        out.set_estimates({{0, 1024}, {0, 1024}});

        Pipeline p(out);
        FuncGraphInfo dag = analyze_func_graph(p, host_t, cpu_hw);
        ScheduleTree tree = generate_baseline_schedule(dag, host_t, cpu_hw);
        const FuncNode *h_n = dag.find_node(helper.name());
        const FuncNode *s0_n = dag.find_node(sg0_b.name());
        const FuncNode *out_n = dag.find_node(out.name());
        FuncScheduleSpec *hs = tree.find_func(helper.name());
        FuncScheduleSpec *s0 = tree.find_func(sg0_b.name());
        PGAS_CHECK(h_n != nullptr);
        PGAS_CHECK(s0_n != nullptr);
        PGAS_CHECK(out_n != nullptr);
        PGAS_CHECK(hs != nullptr);
        PGAS_CHECK(s0 != nullptr);
        PGAS_CHECK(!s0->stages.empty());
        PGAS_CHECK(out_n->subgraph_id != s0_n->subgraph_id);
        // Anchor helper inside subgraph 0 (`iso_sg0_b`) while evaluating `iso_out`'s subgraph isolated.
        *hs = build_safe_root_func_spec(*h_n, nullptr, host_t, cpu_hw);
        hs->placement = PlacementKind::ComputeAt;
        hs->compute_at_func = sg0_b.name();
        hs->compute_at_var = s0->stages[0].reorder_vars.back();

        Options opts;
        opts.sandbox_mode = SandboxMode::InProcess;
        CandidateRunResult res = evaluate_candidate_in_process(
            p, tree, dag, host_t, cpu_hw, opts, /*collect_profile_counters=*/false, out_n->subgraph_id);
        PGAS_CHECK(res.succeeded);
    }

    // 3. v1 JSON (`shared_stage_in` + `clone_in`) is rejected with a clear error rather than
    // silently loading without its virtual nodes. Without exceptions the error aborts instead.
    if (!Halide::exceptions_enabled()) {
        std::cout << "[SKIP] v1 JSON rejection: Halide was built without exceptions\n";
    } else {
        const std::string v1_json = R"({
  "format": "halide_pgas_schedule_tree",
  "version": 1,
  "funcs": [ { "func_index": 0, "func_name": "p_in", "placement": "ComputeInline" } ]
})";
        std::string error;
        try {
            (void)ScheduleTree::parse_json(v1_json);
        } catch (const Halide::Error &e) {
            error = e.what();
        }
        PGAS_CHECK(error.find("version 1") != std::string::npos);
    }

    return true;
}

bool test_direct_producer_box_tlb_and_items_1_to_4() {
    const Target host_t = get_host_target();
    const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t);
    Var x("x"), y("y"), c("c"), k("k");

    // 1. `compute_direct_producer_box_extents` must resolve direct edge boxes without pulling in
    //    ComputeRoot pyramid shortcuts (fixing false 766x510 TLB blowups on local_laplacian).
    {
        ImageParam in(Float(32), 2, "dp_in");
        in.set_estimates({{0, 512}, {0, 512}});
        Func gray("dp_gray"), down("dp_down"), out("dp_out");
        gray(x, y) = in(clamp(x, 0, 511), clamp(y, 0, 511)) * 0.5f;
        down(x, y) = (gray(2 * x, 2 * y) + gray(2 * x + 1, 2 * y + 1)) * 0.5f;
        out(x, y) = gray(x, y) + down(clamp(x / 2, 0, 255), clamp(y / 2, 0, 255));
        out.set_estimates({{0, 512}, {0, 512}});

        Pipeline p(out);
        FuncGraphInfo dag = analyze_func_graph(p, host_t, cpu_hw);
        const FuncNode *gn = dag.find_node(gray.name());
        const FuncNode *on = dag.find_node(out.name());
        PGAS_CHECK(gn && on);
        bool matched = false;
        std::vector<int64_t> direct = compute_direct_producer_box_extents(
            dag, *gn, *on, {16, 1}, nullptr, &matched);
        PGAS_CHECK(matched && direct.size() >= 2);
        PGAS_CHECK(direct[0] == 16 && direct[1] == 1);
    }

    // 2. `Rule 3 (TLB thrashing guard)` repairs wide multi-channel ComputeRoot stages without
    //    collapsing outer spatial parallelism onto the 3-element channel axis.
    {
        ImageParam p0(Float(32), 3, "tlb_p0"), p1(Float(32), 3, "tlb_p1");
        ImageParam p2(Float(32), 3, "tlb_p2"), p3(Float(32), 3, "tlb_p3");
        for (auto *im : {&p0, &p1, &p2, &p3}) {
            im->set_estimates({{0, 1536}, {0, 2560}, {0, 8}});
        }
        Func lp0("tlb_lp0"), lp1("tlb_lp1"), out("tlb_out");
        Expr k0 = clamp(cast<int>(p0(x, y, 0) * 7.0f), 0, 7);
        lp0(x, y, c) = p0(x, y, k0) + p1(x, y, k0);
        lp1(x, y, c) = p2(x, y, k0) + p3(x, y, k0);
        out(x, y, c) = lp0(x, y, c) + lp1(x, y, c);
        out.set_estimates({{0, 1536}, {0, 2560}, {0, 3}});

        Pipeline p(out);
        FuncGraphInfo dag = analyze_func_graph(p, host_t, cpu_hw);
        auto cands = enumerate_subgraph_candidates(dag, TraceReport{}, 0, host_t, cpu_hw, 12, 11);
        auto ranked = filter_and_rank_candidates(
            std::move(cands), dag, TraceReport{}, 0, host_t, cpu_hw, 8, 0);
        PGAS_CHECK(!ranked.empty());
        const FuncScheduleSpec *os = ranked[0].find_func(out.name());
        PGAS_CHECK(os && !os->stages.empty());
        const StageScheduleSpec &st0 = os->stages[0];
        bool has_spatial_par = false;
        const std::string c_var = dag.find_node(out.name())->root_bounds[2].var;
        for (const LoopBinding &lb : st0.bindings) {
            if (lb.annotation == LoopAnnotation::Parallel && lb.var != c_var) {
                has_spatial_par = true;
                break;
            }
        }
        PGAS_CHECK(has_spatial_par);
    }

    // 3. CPU coarse pyramid single-consumer same-octave helpers (< 16 KB) stay fused with their
    //    consumer instead of becoming standalone 1-node subgraphs.
    {
        ImageParam in(Float(32), 2, "pyr_in");
        in.set_estimates({{0, 1024}, {0, 1024}});
        Func clamped = BoundaryConditions::repeat_edge(in);
        std::vector<Func> g(7);
        g[0](x, y) = clamped(x, y) * 2.0f;
        for (int j = 1; j < 7; ++j) {
            Func dy("pdy_" + std::to_string(j)), dx("pdx_" + std::to_string(j));
            dy(x, y) = (g[j - 1](x, 2 * y) + g[j - 1](x, 2 * y + 1)) * 0.5f;
            dx(x, y) = (dy(2 * x, y) + dy(2 * x + 1, y)) * 0.5f;
            g[j] = dx;
        }
        Func helper("pyr_helper_6"), upy("pyr_upy_6"), out("pyr_out");
        helper(x, y) = g[6](x, y) + 1.0f;
        upy(x, y) = helper(x, y) + 2.0f;
        out(x, y) = upy(x / 32, y / 32) + g[0](x, y);
        out.set_estimates({{0, 1024}, {0, 1024}});
        FuncGraphInfo dag = analyze_func_graph(Pipeline(out), host_t, cpu_hw);
        PGAS_CHECK(!dag.find_node(helper.name())->is_structural_cut);
        PGAS_CHECK(dag.find_node(upy.name())->is_structural_cut);
    }

    // 4. Zero-halo multi-stage solver fuses inside trailing-channel `perm_in` consumer on CPU.
    {
        Func solver("z_solver"), line("z_line");
        Var z("z"), vi("vi"), vj("vj");
        solver(x, y, z, vi, vj) = cast<float>(x + y + z + vi + vj);
        for (int s = 0; s < 6; ++s) {
            solver(x, y, z, s % 4, (s + 1) % 4) += 0.5f;
        }
        line(x, y, z, c) = solver(x, y, z, clamp(c / 4, 0, 3), clamp(c % 4, 0, 3)) * 2.0f;
        line.set_estimates({{0, 20}, {0, 17}, {0, 8}, {0, 12}});

        Pipeline p(line);
        FuncGraphInfo dag = analyze_func_graph(p, host_t, cpu_hw);
        ScheduleTree cand = generate_baseline_schedule(dag, host_t, cpu_hw);
        CPUCandidateConfig ccfg;
        ccfg.lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
        ccfg.inner_permute_non_stride1 = true;
        ccfg.tile_y = 8;
        ccfg.fuse_outer_parallel = true;
        GPUCandidateConfig dummy_gpu;
        apply_placement_and_storage(
            cand, dag, nullptr, dag.subgraphs[0], host_t, cpu_hw, ccfg, dummy_gpu, GrammarTuningConfig{});
        const FuncScheduleSpec *ss = cand.find_func(solver.name());
        PGAS_CHECK(ss && ss->placement != PlacementKind::ComputeRoot);
    }

    // 5. CPU outer work-stealing task slack refines coarse Y-tiles when >= 2*threads tasks remain
    //    above `min_parallel_work_ops`, and GPU N-D `WrapEdge` register staging emits full bounds.
    {
        HardwareProfile big_cpu = cpu_hw;
        big_cpu.core_topology.performance_cores = 16;
        big_cpu.core_topology.efficiency_cores = 0;
        big_cpu.core_topology.smt_threads_per_core = 2;

        ImageParam in(Float(32), 2, "ws_in");
        in.set_estimates({{0, 1536}, {0, 2560}});
        Func out("ws_out");
        out(x, y) = in(clamp(x, 0, 1535), clamp(y, 0, 2559)) * 2.0f + 1.0f;
        out.set_estimates({{0, 1536}, {0, 2560}});

        FuncGraphInfo dag = analyze_func_graph(Pipeline(out), host_t, big_cpu);
        ScheduleTree tree = generate_baseline_schedule(dag, host_t, big_cpu);
        FuncScheduleSpec *os = tree.find_func(out.name());
        PGAS_CHECK(os);
        CPUCandidateConfig ccfg;
        ccfg.lattice_level = DominanceLatticeLevel::SlidingRing;
        ccfg.tile_y = 128;
        ccfg.fuse_outer_parallel = true;
        GPUCandidateConfig dummy_gpu;
        apply_stage_schedules(
            *os, *dag.find_node(out.name()), nullptr, host_t, big_cpu, ccfg, dummy_gpu, GrammarTuningConfig{});
        PGAS_CHECK(os->tile_y <= 64);

        const Target cuda_t = host_t.with_feature(Target::CUDA).with_feature(Target::CUDACapability80);
        if (cuda_t.supported()) {
            VirtualStageSpec vn;
            vn.kind = VirtualNodeKind::WrapEdge;
            vn.consumer_funcs = {"ws_out"};
            vn.anchor_func = "ws_out";
            vn.compute_at_var = "pg_ro";
            vn.memory_type = MemoryType::GPUShared;
            vn.bx = 16;
            vn.by = 4;
            vn.vec_lanes = 4;
            vn.stage_loads_in_registers = true;
            vn.reg_compute_at_var = "pg_tx";
            vn.reg_vec_lanes = 4;
            vn.reg_unroll_x = 1;
            vn.reg_unroll_y = 2;
            vn.bound_extents = {{"d", 4}, {"x", 2}, {"y", 1}};

            FuncScheduleSpec spec;
            spec.func_index = 0;
            spec.func_name = "ws_in";
            spec.placement = PlacementKind::ComputeInline;
            spec.virtual_nodes.push_back(vn);

            std::ostringstream cpp_out;
            std::set<std::string> used_ids;
            std::map<std::string, size_t> name_to_pos = {{"ws_in", 0}, {"ws_out", 1}};
            std::vector<std::string> func_cnames = {"f_in", "f_out"};
            emit_virtual_stage_nodes_cpp(
                spec, "f_in", /*is_extern=*/false, {}, name_to_pos, func_cnames, cuda_t, cpp_out);
            const std::string emitted = cpp_out.str();
            PGAS_CHECK(emitted.find("MemoryType::Register") != std::string::npos);
            PGAS_CHECK(emitted.find("bound_extent(pg_rva[2], 1)") != std::string::npos);
        }
    }

    // 6. Direct coverage of `evaluate_and_prune_subgraph`, `synthesize_rfactor_splits`,
    //    `max_live_ssa_unroll`, `simulate_stage_loops`, and `collect_effective_read_sites`
    //    (including `SplitCone` filtering).
    {
        Func p("rh_p"), mid("rh_mid"), c1("rh_c1"), c2("rh_c2");
        RDom rk(0, 64, "rk");
        p(x, y) = cast<float>(x + y);
        mid(x, y) = p(x, y) * 2.0f;
        c1(x, y) = 0.0f;
        c1(x, y) += mid(x, y) + cast<float>(rk);
        c2(x, y) = p(x, y) + c1(x, y);
        c2.set_estimates({{0, 256}, {0, 256}});

        Pipeline pipe(c2);
        FuncGraphInfo dag = analyze_func_graph(pipe, host_t, cpu_hw);
        ScheduleTree tree = generate_baseline_schedule(dag, host_t, cpu_hw);

        // `synthesize_rfactor_splits` produces valid divisors/multiples when pure parallelism < target.
        std::vector<int> rf_splits = synthesize_rfactor_splits(64, 8, 64, 8);
        PGAS_CHECK(!rf_splits.empty());
        for (int f : rf_splits) {
            PGAS_CHECK(f >= 2 && f < 64);
        }

        // `max_live_ssa_unroll` returns bounded positive unroll factor.
        const FuncNode *c1_n = dag.find_node(c1.name());
        PGAS_CHECK(c1_n != nullptr);
        const int u_cap = max_live_ssa_unroll(*c1_n, 1, cpu_hw, /*is_gpu=*/false, 0.75);
        PGAS_CHECK(u_cap >= 1 && u_cap <= 24);

        // `simulate_stage_loops` preserves split hierarchy and vector annotations.
        const FuncScheduleSpec *c2_s = tree.find_func(c2.name());
        PGAS_CHECK(c2_s && !c2_s->stages.empty());
        SimulatedStage sim = simulate_stage_loops(*dag.find_node(c2.name()), nullptr, c2_s->stages[0]);
        PGAS_CHECK(sim.valid && !sim.inner_to_outer.empty());

        // `collect_effective_read_sites` skips consumers handled via `SplitCone`.
        FuncScheduleSpec *mid_s = tree.find_func(mid.name());
        FuncScheduleSpec *p_s = tree.find_func(p.name());
        PGAS_CHECK(mid_s && p_s);
        mid_s->placement = PlacementKind::ComputeInline;
        mid_s->stages.clear();
        auto sites_before = collect_effective_read_sites(dag, tree, dag.find_node(p.name())->topo_index);
        PGAS_CHECK(sites_before.size() == 2);
        VirtualStageSpec split_cone;
        split_cone.kind = VirtualNodeKind::SplitCone;
        split_cone.consumer_funcs = {c2.name()};
        split_cone.anchor_func = c2.name();
        split_cone.compute_at_var = c2_s->stages[0].reorder_vars.back();
        p_s->virtual_nodes.push_back(split_cone);
        auto sites_after = collect_effective_read_sites(dag, tree, dag.find_node(p.name())->topo_index);
        PGAS_CHECK(sites_after.size() == 1);

        // `evaluate_and_prune_subgraph` accepts valid baseline and rejects tight `memory_limit_bytes`.
        ScheduleTree ok_tree = generate_baseline_schedule(dag, host_t, cpu_hw);
        PruneDecision ok_dec = evaluate_and_prune_subgraph(
            ok_tree, dag, TraceReport{}, 0, host_t, cpu_hw, /*memory_limit_bytes=*/0);
        PGAS_CHECK(ok_dec.feasible && ok_dec.roofline_lower_bound_ns > 0.0);

        ScheduleTree oom_tree = generate_baseline_schedule(dag, host_t, cpu_hw);
        PruneDecision oom_dec = evaluate_and_prune_subgraph(
            oom_tree, dag, TraceReport{}, 0, host_t, cpu_hw, /*memory_limit_bytes=*/64);
        PGAS_CHECK(!oom_dec.feasible && !oom_dec.reject_reason.empty());
    }

    return true;
}

bool test_analyzer_cache_and_tournament() {
    const Target host_t = get_host_target();
    const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t);
    Var x("x"), y("y");

    // 1. Direct `Analyzer` stage/edge classification (`has_scatter_store`, `has_sequential_self_dep`,
    //    `has_data_dependent_gather`, and `shared_across_subgraphs` vs. small shared helper).
    {
        ImageParam in(Int(32), 2, "da_in");
        in.set_estimates({{0, 128}, {0, 128}});
        Func small_h("da_small_h"), heavy_h("da_heavy_h"), hist("da_hist"), seq("da_seq"), out("da_out");
        small_h(x, y) = in(clamp(x, 0, 127), clamp(y, 0, 127)) + 1;
        // >20 ops so `heavy_h` exceeds `shared_helper_inline_max_ops` and triggers `shared_across_subgraphs`.
        Expr hv = small_h(x, y);
        for (int k = 0; k < 12; ++k) {
            hv = hv * 3 + k;
        }
        heavy_h(x, y) = hv;

        RDom rh(0, 128, 0, 16, "rh");
        hist(x) = 0;
        hist(clamp(heavy_h(rh.x, rh.y), 0, 127)) += 1;

        RDom rx(1, 127, "rx");
        seq(x, y) = heavy_h(x, y);
        seq(rx, y) = seq(rx - 1, y) + 1;

        out(x, y) = seq(x, y) + hist(clamp(small_h(x, y), 0, 127));
        out.set_estimates({{0, 128}, {0, 128}});

        FuncGraphInfo dag = analyze_func_graph(Pipeline(out), host_t, cpu_hw);
        const FuncNode *hn = dag.find_node(hist.name());
        const FuncNode *sn = dag.find_node(seq.name());
        const FuncNode *on = dag.find_node(out.name());
        const FuncNode *sm = dag.find_node(small_h.name());
        const FuncNode *hv_n = dag.find_node(heavy_h.name());
        PGAS_CHECK(hn && sn && on && sm && hv_n);
        PGAS_CHECK(hn->stages.size() >= 2 && hn->stages[1].has_scatter_store);
        PGAS_CHECK(sn->stages.size() >= 2 && sn->stages[1].has_sequential_self_dep);
        bool saw_gather = false;
        for (const EdgeFootprint &ef : on->incoming_edges) {
            if (ef.producer_name == hist.name() && ef.has_data_dependent_gather) {
                saw_gather = true;
            }
        }
        PGAS_CHECK(saw_gather);
        PGAS_CHECK(!sm->is_structural_cut);
        PGAS_CHECK(hv_n->is_structural_cut && hv_n->cut_reason == CutReason::SharedAcrossSubgraphs);
    }

    // 2. `ScheduleCache` persistence/corrupt-file tolerance, `Options::canonical_cache_string()`,
    //    and `effective_compile_workers` CPU vs. GPU scaling.
    {
        const std::filesystem::path tmp_cache =
            std::filesystem::temp_directory_path() / "pgas_unit_sched_cache";
        std::error_code ec;
        std::filesystem::remove_all(tmp_cache, ec);
        std::filesystem::create_directories(tmp_cache, ec);

        Func f("sc_f");
        f(x, y) = x + y;
        f.set_estimates({{0, 64}, {0, 64}});
        Pipeline pipe(f);
        FuncGraphInfo dag = analyze_func_graph(pipe, host_t, cpu_hw);
        ScheduleTree tree = generate_baseline_schedule(dag, host_t, cpu_hw);

        Options opt_a;
        opt_a.budget_sec = 10.0;
        Options opt_b;
        opt_b.budget_sec = 20.0;
        PGAS_CHECK(opt_a.canonical_cache_string() == opt_b.canonical_cache_string());
        Options opt_c;
        opt_c.tuning.grammar.max_inlined_ast_ops = 32;
        PGAS_CHECK(opt_a.canonical_cache_string() != opt_c.canonical_cache_string());

        const std::string key = compute_cache_key(pipe, host_t, cpu_hw, opt_a);
        ScheduleTree loaded;
        std::string loaded_src;
        PGAS_CHECK(!try_load_cached_schedule(tmp_cache.string(), key, &loaded, &loaded_src));
        store_cached_schedule(tmp_cache.string(), key, tree, "// cached_unit");
        PGAS_CHECK(try_load_cached_schedule(tmp_cache.string(), key, &loaded, &loaded_src));
        PGAS_CHECK(loaded.structural_hash() == tree.structural_hash());
        PGAS_CHECK(loaded_src == "// cached_unit");

        // Corrupt entry on disk must cleanly miss rather than crash.
        {
            std::ofstream corrupt(tmp_cache / (key + ".pgas"), std::ios::binary | std::ios::trunc);
            corrupt << "{not valid cache payload";
        }
        PGAS_CHECK(!try_load_cached_schedule(tmp_cache.string(), key, &loaded, &loaded_src));
        std::filesystem::remove_all(tmp_cache, ec);

        HardwareProfile hw16 = cpu_hw;
        hw16.core_topology.performance_cores = 16;
        hw16.core_topology.efficiency_cores = 0;
        Options w_opt;
        w_opt.tuning.search.parallel_compile_workers = 0;
        PGAS_CHECK(effective_compile_workers(w_opt, hw16, host_t) == 4);
        const Target cuda_t = host_t.with_feature(Target::CUDA).with_feature(Target::CUDACapability80);
        PGAS_CHECK(effective_compile_workers(w_opt, hw16, cuda_t) == 8);
    }

    // 3. `SearchDriver`: `run_search` (in-process search + budget_sec=0
    //    fallback) and `verify_numerical_equivalence` pass/fail detection.
    {
        Func a("ts_a"), b("ts_b");
        a(x, y) = cast<float>(x * 3 + y);
        b(x, y) = a(x, y) + a(x + 1, y);
        b.set_estimates({{0, 64}, {0, 64}});

        Pipeline p(b);
        FuncGraphInfo dag = analyze_func_graph(p, host_t, cpu_hw);
        Options opts;
        opts.sandbox_mode = SandboxMode::InProcess;
        opts.num_candidates = 4;
        opts.profile_runs = 2;
        opts.warmup_runs = 1;
        opts.budget_sec = 0.0;

        BudgetTimer zero_timer(0.0);
        std::string summary;
        ScheduleTree fallback_winner = run_search(
            p, dag, TraceReport{}, host_t, cpu_hw, opts, zero_timer, &summary);
        PGAS_CHECK(!fallback_winner.funcs.empty());

        EquivalenceResult eq_ok = verify_numerical_equivalence(p, fallback_winner, dag, host_t, opts);
        PGAS_CHECK(eq_ok.equivalent);

        // An invalid `bound_extents` constraint triggers a runtime check failure and must be
        // rejected deterministically by `verify_numerical_equivalence`.
        ScheduleTree broken = generate_baseline_schedule(dag, host_t, cpu_hw);
        FuncScheduleSpec *as = broken.find_func(a.name());
        PGAS_CHECK(as != nullptr && !dag.nodes[0].root_bounds.empty());
        as->placement = PlacementKind::ComputeRoot;
        as->bound_extents.push_back(BoundExtentSpec{dag.nodes[0].root_bounds[0].var, 1});
        EquivalenceResult eq_fail = verify_numerical_equivalence(p, broken, dag, host_t, opts);
        PGAS_CHECK(!eq_fail.equivalent && !eq_fail.mismatch_detail.empty());
    }

    return true;
}

bool test_gpu_scatter_inlining_and_tiling_rules() {
    const Target host_t = get_host_target();
    const Target cuda_t = host_t.with_feature(Target::CUDA).with_feature(Target::CUDACapability80);
    const HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t);
    Var x("x"), y("y"), c("c"), t("t"), k("k"), b("b");

    // 1. `is_pure_input_boundary_wrapper` accepts a pure clamped wrapper over `ImageParam`,
    //    but rejects derived arithmetic functions (`gray`).
    {
        ImageParam in(Float(32), 3, "ibw_in");
        in.set_estimates({{0, 256}, {0, 256}, {0, 3}});
        Func clamped = BoundaryConditions::repeat_edge(in);
        Func gray("ibw_gray"), out("ibw_out");
        gray(x, y) = 0.299f * clamped(x, y, 0) + 0.587f * clamped(x, y, 1) + 0.114f * clamped(x, y, 2);
        out(x, y) = gray(x, y) * 2.0f;
        out.set_estimates({{0, 256}, {0, 256}});

        FuncGraphInfo dag = analyze_func_graph(Pipeline(out), host_t, HardwareProfile::probe_for_target(host_t));
        const FuncNode *gn = dag.find_node(gray.name());
        PGAS_CHECK(gn != nullptr);
        PGAS_CHECK(!is_pure_input_boundary_wrapper(dag, *gn, total_node_alu_ops(*gn), 32));
        bool found_pure_wrap = false;
        for (const FuncNode &n : dag.nodes) {
            if (n.is_wrapper && is_pure_input_boundary_wrapper(dag, n, total_node_alu_ops(n), 32)) {
                found_pure_wrap = true;
            }
        }
        PGAS_CHECK(found_pure_wrap);
    }

    // 2. GPU `allow_large_table_inline` inlines `>= 64 MB` gather tables (`max_filter` `vert` and
    //    `local_laplacian` `gPyramid0` with `3.0x` eval ratio into `downy` + `lPyramid0`).
    {
        ImageParam in_mf(Float(32), 3, "mf_in");
        in_mf.set_estimates({{0, 1536}, {0, 2560}, {0, 3}});
        Func vert_log("mf_vert_log"), slice_lut("mf_slice_lut"), vert("mf_vert"),
            fh("mf_fh"), out_mf("mf_out");
        vert_log(x, y, c, t) = in_mf(clamp(x, 0, 1535), clamp(y, 0, 2559), c);
        RDom r_vl(0, 1536, 1, 5, "r_vl");
        vert_log(x, r_vl.x, c, r_vl.y) =
            max(vert_log(x, r_vl.x, c, r_vl.y - 1),
                vert_log(x, clamp(r_vl.x + (1 << (r_vl.y - 1)), 0, 1535), c, r_vl.y - 1));
        slice_lut(t) = clamp(t / 4, 0, 5);
        Expr sl = slice_lut(t);
        vert(x, y, c, t) = max(
            vert_log(x, clamp(y - t, 0, 2559), c, sl),
            vert_log(x, clamp(y + t, 0, 2559), c, sl));
        RDom r_fh(0, 26, "r_fh");
        fh(x) = sum(select(x * x + r_fh * r_fh < 676, 1, 0));
        RDom dx(-26, 53, "dx");
        out_mf(x, y, c) = maximum(vert(x + dx, y, c, clamp(fh(dx), 0, 26)));
        out_mf.set_estimates({{0, 1536}, {0, 2560}, {0, 3}});

        FuncGraphInfo mf_dag = analyze_func_graph(Pipeline(out_mf), cuda_t, gpu_hw);
        const FuncNode *vn = mf_dag.find_node(vert.name());
        PGAS_CHECK(vn != nullptr);
        std::vector<ScheduleTree> mf_cands =
            enumerate_subgraph_candidates(mf_dag, TraceReport{}, vn->subgraph_id, cuda_t, gpu_hw, 12, 42ULL);
        bool vert_inlined = false;
        for (const ScheduleTree &cand : mf_cands) {
            const FuncScheduleSpec *vs = cand.find_func(vert.name());
            if (vs != nullptr && vs->placement == PlacementKind::ComputeInline) {
                vert_inlined = true;
                break;
            }
        }
        PGAS_CHECK(vert_inlined);
    }
    {
        ImageParam in_ll(Float(32), 2, "ll_in");
        in_ll.set_estimates({{0, 1536}, {0, 2560}});
        Func remap("ll_remap"), g0("ll_g0"), downy("ll_downy"), downx("ll_downx"), l0("ll_l0"), out_ll("ll_out");
        remap(x) = cast<float>(x) * 0.01f;
        Expr idx = clamp(cast<int>(in_ll(x, y) * 255.0f), 0, 255);
        g0(x, y, k) = in_ll(x, y) + remap(clamp(idx - 32 * k, 0, 255));
        downy(x, y, k) = (g0(x, clamp(2 * y - 1, 0, 2559), k) +
                          3.0f * (g0(x, clamp(2 * y, 0, 2559), k) + g0(x, clamp(2 * y + 1, 0, 2559), k)) +
                          g0(x, clamp(2 * y + 2, 0, 2559), k)) /
                         8.0f;
        downx(x, y, k) = (downy(clamp(2 * x - 1, 0, 1535), y, k) +
                          downy(clamp(2 * x, 0, 1535), y, k)) /
                         2.0f;
        l0(x, y, k) = g0(x, y, k) - downx(clamp(x / 2, 0, 767), clamp(y / 2, 0, 1279), k);
        out_ll(x, y) = l0(x, y, clamp(cast<int>(in_ll(x, y) * 7.0f), 0, 7));
        out_ll.set_estimates({{0, 1536}, {0, 2560}});

        FuncGraphInfo ll_dag = analyze_func_graph(Pipeline(out_ll), cuda_t, gpu_hw);
        const FuncNode *g0n = ll_dag.find_node(g0.name());
        PGAS_CHECK(g0n != nullptr);
        std::vector<ScheduleTree> ll_cands =
            enumerate_subgraph_candidates(ll_dag, TraceReport{}, g0n->subgraph_id, cuda_t, gpu_hw, 12, 42ULL);
        bool g0_inlined = false;
        for (const ScheduleTree &cand : ll_cands) {
            const FuncScheduleSpec *g0s = cand.find_func(g0.name());
            if (g0s != nullptr && g0s->placement == PlacementKind::ComputeInline) {
                g0_inlined = true;
                break;
            }
        }
        PGAS_CHECK(g0_inlined);
    }

    // 3. `Fusion`: GPU `spatially_pure_scatter` cuts the pointwise `(x, y)` consumer (`blurz`)
    //    via `scatter_consumer_root` and skips `upx` half-steps for `multiscale_boundary`.
    {
        ImageParam in_bg(Float(32), 2, "bg_in");
        in_bg.set_estimates({{0, 1536}, {0, 2560}});
        Func hist("bg_hist"), blurz("bg_blurz"), blury("bg_blury"), out_bg("bg_out");
        hist(x, y, k, c) = 0.0f;
        RDom rbg(0, 8, 0, 8, "rbg");
        Expr gx = x * 8 + rbg.x;
        Expr gy = y * 8 + rbg.y;
        Expr zi = clamp(cast<int>(in_bg(clamp(gx, 0, 1535), clamp(gy, 0, 2559)) * 7.0f), 0, 7);
        hist(x, y, zi, 0) += in_bg(clamp(gx, 0, 1535), clamp(gy, 0, 2559));
        hist(x, y, zi, 1) += 1.0f;
        blurz(x, y, k, c) = hist(x, y, clamp(k - 1, 0, 7), c) + 2.0f * hist(x, y, k, c) +
                            hist(x, y, clamp(k + 1, 0, 7), c);
        blury(x, y, k, c) = blurz(x, clamp(y - 1, 0, 319), k, c) + 2.0f * blurz(x, y, k, c) +
                            blurz(x, clamp(y + 1, 0, 319), k, c);
        out_bg(x, y) = blury(clamp(x / 8, 0, 191), clamp(y / 8, 0, 319), 0, 0);
        out_bg.set_estimates({{0, 1536}, {0, 2560}});

        FuncGraphInfo bg_dag = analyze_func_graph(Pipeline(out_bg), cuda_t, gpu_hw);
        const FuncNode *bn = bg_dag.find_node(blurz.name());
        const FuncNode *hn = bg_dag.find_node(hist.name());
        PGAS_CHECK(bn && hn);
        PGAS_CHECK(bn->is_structural_cut && bn->cut_reason == CutReason::ScatterConsumerRoot);
        PGAS_CHECK(!hn->is_structural_cut);

        // Single-producer `upx` upsample half-step must not produce a separate `multiscale_boundary` cut.
        Func small("up_small"), upx("up_upx"), upy("up_upy");
        small(x, y) = cast<float>(x + y);
        upx(x, y) = 0.5f * (small(clamp(x / 2, 0, 127), y) + small(clamp((x + 1) / 2, 0, 127), y));
        upy(x, y) = 0.5f * (upx(x, clamp(y / 2, 0, 127)) + upx(x, clamp((y + 1) / 2, 0, 127)));
        upy.set_estimates({{0, 256}, {0, 256}});
        FuncGraphInfo up_dag = analyze_func_graph(Pipeline(upy), cuda_t, gpu_hw);
        const FuncNode *uxn = up_dag.find_node(upx.name());
        PGAS_CHECK(uxn != nullptr && !uxn->is_structural_cut);
    }

    // 4. `Tiling` & `Reduction`:
    //    - 3D `(x, y, c)` (`c=3`) output unrolls `c` via `specialized_back_c` without triggering
    //      `is_contraction_epilogue` when `preferred_reuse_lane_dim < 0`; 4D `b=4` batch does not unroll `b`.
    //    - 1D GPU reduction uses `AtomicParallel` (`gpu_blocks(pg_ro)`) under SM underfill, while
    //      2D+ multi-RVar scatter binds `GPUThread` + `atomic()`.
    {
        ImageParam in_rgb(Float(32), 3, "rt_in");
        in_rgb.set_estimates({{0, 512}, {0, 512}, {0, 3}});
        Func out_3d("rt_out3d");
        out_3d(x, y, c) = in_rgb(x, y, c) * 2.0f + 1.0f;
        out_3d.set_estimates({{0, 512}, {0, 512}, {0, 3}});
        FuncGraphInfo d3 = analyze_func_graph(Pipeline(out_3d), cuda_t, gpu_hw);
        FuncScheduleSpec s3 = build_safe_root_func_spec(*d3.find_node(out_3d.name()), nullptr, cuda_t, gpu_hw);
        GPUCandidateConfig gcfg;
        gcfg.coarsen_x = 1;
        apply_stage_schedules(
            s3, *d3.find_node(out_3d.name()), nullptr, cuda_t, gpu_hw, CPUCandidateConfig{}, gcfg, GrammarTuningConfig{});
        bool unrolled_c3 = false;
        for (const SplitDirective &sp : s3.stages[0].splits) {
            if (sp.old_var == "c" && sp.factor == 3) {
                unrolled_c3 = true;
            }
        }
        PGAS_CHECK(unrolled_c3);

        ImageParam in_4d(Float(32), 4, "rt_in4d");
        in_4d.set_estimates({{0, 16}, {0, 112}, {0, 112}, {0, 4}});
        Func out_4d("rt_out4d");
        out_4d(k, x, y, b) = in_4d(k, x, y, b) * 2.0f;
        out_4d.set_estimates({{0, 16}, {0, 112}, {0, 112}, {0, 4}});
        FuncGraphInfo d4 = analyze_func_graph(Pipeline(out_4d), cuda_t, gpu_hw);
        FuncScheduleSpec s4 = build_safe_root_func_spec(*d4.find_node(out_4d.name()), nullptr, cuda_t, gpu_hw);
        apply_stage_schedules(
            s4, *d4.find_node(out_4d.name()), nullptr, cuda_t, gpu_hw, CPUCandidateConfig{}, gcfg, GrammarTuningConfig{});
        bool unrolled_b4 = false;
        for (const SplitDirective &sp : s4.stages[0].splits) {
            if (sp.old_var == "b" && sp.factor == 4) {
                unrolled_b4 = true;
            }
        }
        PGAS_CHECK(!unrolled_b4);

        ImageParam in_h(Int(32), 2, "rr_in");
        in_h.set_estimates({{0, 256}, {0, 2560}});
        Func h1d("rr_h1d");
        h1d(x) = 0;
        RDom ry(0, 2560, "rr_ry");
        h1d(x) += in_h(x, ry);
        h1d.set_estimates({{0, 256}});
        FuncGraphInfo dh = analyze_func_graph(Pipeline(h1d), cuda_t, gpu_hw);
        ScheduleTree th = generate_baseline_schedule(dh, cuda_t, gpu_hw);
        const FuncScheduleSpec *hs = th.find_func(h1d.name());
        PGAS_CHECK(hs != nullptr && hs->stages.size() >= 2);
        bool saw_ro_block = false;
        for (const LoopBinding &lb : hs->stages[1].bindings) {
            if (lb.annotation == LoopAnnotation::GPUBlock && lb.var.find("pg_ro") == 0) {
                saw_ro_block = true;
            }
        }
        PGAS_CHECK(saw_ro_block);
        PGAS_CHECK(hs->stages[1].use_atomic);
    }

    // 5. Internal CPU checkpoint sliver absorption & exact 1-wave 2D sliding-window grid preservation.
    {
        ImageParam in_sc(UInt(16), 2, "sc_in");
        in_sc.set_estimates({{0, 1656}, {0, 2680}});
        Func mid("sc_mid"), out_sc("sc_out");
        mid(x, y) = in_sc(clamp(x, 0, 1655), clamp(y, 0, 2679)) + uint16_t(1);
        out_sc(x, y) = mid(x, y) + mid(x + 120, y + 120);
        out_sc.set_estimates({{0, 1536}, {0, 2560}});

        HardwareProfile hw16 = HardwareProfile::probe_for_target(host_t);
        hw16.core_topology.performance_cores = 8;
        hw16.core_topology.efficiency_cores = 0;
        hw16.core_topology.smt_threads_per_core = 2;

        FuncGraphInfo dsc = analyze_func_graph(Pipeline(out_sc), host_t, hw16);
        CPUCandidateConfig ccfg;
        ccfg.lattice_level = DominanceLatticeLevel::SlidingRing;
        ccfg.tile_x = 384;
        ccfg.tile_y = 640;
        ccfg.fuse_outer_parallel = true;

        FuncScheduleSpec s_out = build_safe_root_func_spec(*dsc.find_node(out_sc.name()), nullptr, host_t, hw16);
        apply_stage_schedules(
            s_out, *dsc.find_node(out_sc.name()), nullptr, host_t, hw16, ccfg, GPUCandidateConfig{}, GrammarTuningConfig{});
        PGAS_CHECK(s_out.tile_x == 384 && s_out.tile_y == 640);

        FuncScheduleSpec s_mid = build_safe_root_func_spec(*dsc.find_node(mid.name()), nullptr, host_t, hw16);
        apply_stage_schedules(
            s_mid, *dsc.find_node(mid.name()), nullptr, host_t, hw16, ccfg, GPUCandidateConfig{}, GrammarTuningConfig{});
        PGAS_CHECK(s_mid.tile_x > 384 && s_mid.tile_x * 4 >= 1656);
        PGAS_CHECK(s_mid.tile_y > 640 && s_mid.tile_y * 4 >= 2680);
    }

    // 6. CPU cheap single-tap input conversion (`Y` -> `hist_rows`/`output`) inlines across subgraphs,
    //    while 4D multi-stage reduction (`sum_2`) Stage 0 avoids serializing its trailing spatial axis.
    {
        ImageParam in_y(UInt(8), 3, "hy_in");
        in_y.set_estimates({{0, 512}, {0, 512}, {0, 3}});
        Func wrap("hy_wrap"), ylum("hy_y"), hrows("hy_rows"), out_y("hy_out");
        wrap(x, y, c) = in_y(clamp(x, 0, 511), clamp(y, 0, 511), c);
        ylum(x, y) = cast<int>(0.299f * wrap(x, y, 0) + 0.587f * wrap(x, y, 1) + 0.114f * wrap(x, y, 2));
        RDom rx(0, 512, "hy_rx");
        hrows(x, y) = 0;
        hrows(clamp(ylum(rx, y), 0, 255), y) += 1;
        out_y(x, y) = ylum(x, y) + hrows(clamp(ylum(x, y), 0, 255), y);
        out_y.set_estimates({{0, 512}, {0, 512}});

        const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t);
        FuncGraphInfo dy = analyze_func_graph(Pipeline(out_y), host_t, cpu_hw);
        const FuncNode *on = dy.find_node(out_y.name());
        PGAS_CHECK(on != nullptr);
        std::vector<ScheduleTree> cands =
            enumerate_subgraph_candidates(dy, TraceReport{}, on->subgraph_id, host_t, cpu_hw, 12, 42ULL);
        bool y_inlined = false;
        for (const ScheduleTree &cand : cands) {
            const FuncScheduleSpec *ys = cand.find_func(ylum.name());
            if (ys != nullptr && ys->placement == PlacementKind::ComputeInline) {
                y_inlined = true;
                break;
            }
        }
        PGAS_CHECK(y_inlined);

        ImageParam in_4r(Float(32), 2, "r4_in");
        in_4r.set_estimates({{0, 256}, {0, 256}});
        Func red4("r4_sum");
        RDom r4(0, 8, "r4_dom");
        red4(x, y, k, b) = in_4r(clamp(x, 0, 255), clamp(y, 0, 255));
        red4(x, y, k, b) += cast<float>(r4) * 0.1f;
        red4.set_estimates({{0, 256}, {0, 256}, {0, 7}, {0, 7}});
        FuncGraphInfo dr4 = analyze_func_graph(Pipeline(red4), cuda_t, gpu_hw);
        FuncScheduleSpec sr4 = build_safe_root_func_spec(*dr4.find_node(red4.name()), nullptr, cuda_t, gpu_hw);
        GPUCandidateConfig gcfg;
        apply_stage_schedules(
            sr4, *dr4.find_node(red4.name()), nullptr, cuda_t, gpu_hw, CPUCandidateConfig{}, gcfg, GrammarTuningConfig{});
        bool b_is_block = false;
        for (const LoopBinding &lb : sr4.stages[0].bindings) {
            if (lb.annotation == LoopAnnotation::GPUBlock && lb.var.find("pg_bz") == 0) {
                b_is_block = true;
            }
        }
        PGAS_CHECK(b_is_block);
    }

    return true;
}

}  // namespace

bool test_group_partition_and_gather_work() {
    const Target host_t = get_host_target();
    const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t);
    Var x("x"), y("y"), k("k");
    Func g("gw_g"), h("gw_h"), table("gw_table"), out("gw_out");
    g(x, y) = cast<float>(x + y) * 0.01f;
    h(x, y) = g(x, y) + g(x + 1, y);
    table(x, y, k) = g(x, y) * cast<float>(k);
    Expr idx = clamp(cast<int>(g(x, y)), 0, 6);
    out(x, y) = table(x, y, idx) + table(x, y, idx + 1) + h(x, y);
    out.set_estimates({{0, 256}, {0, 128}});
    table.set_estimate(k, 0, 8);
    Pipeline p(out);
    FuncGraphInfo dag = analyze_func_graph(p, host_t, cpu_hw);

    // The gather reads 2 of table's 8 levels per output point.
    const FuncNode *out_node = dag.find_node(out.name());
    PGAS_CHECK(out_node != nullptr);
    const EdgeFootprint *table_edge = nullptr;
    for (const EdgeFootprint &e : out_node->incoming_edges) {
        if (e.producer_name == table.name()) {
            table_edge = &e;
        }
    }
    PGAS_CHECK(table_edge != nullptr && table_edge->data_dependent_dims.size() == 3);
    PGAS_CHECK(!table_edge->data_dependent_dims[0] && !table_edge->data_dependent_dims[1]);
    PGAS_CHECK(table_edge->data_dependent_dims[2] && table_edge->distinct_index_exprs_per_dim[2] == 2);
    const PipelineWork work = compute_pipeline_work(dag);
    bool found_gather = false;
    for (const GatherWork &gw : work.gathers) {
        if (gw.producer == table.name()) {
            found_gather = true;
            PGAS_CHECK(gw.points_if_recomputed * 4 == gw.points_at_root);
        }
    }
    PGAS_CHECK(found_gather);

    // g at root, h computed inside out, table inlined into out: two groups, and out's group
    // reads g both directly and through the inlined table.
    ScheduleTree tree;
    for (const FuncNode &node : dag.nodes) {
        FuncScheduleSpec spec;
        spec.func_index = node.topo_index;
        spec.func_name = node.name;
        if (node.name == table.name()) {
            spec.placement = PlacementKind::ComputeInline;
        } else if (node.name == h.name()) {
            spec.placement = PlacementKind::ComputeAt;
            spec.compute_at_func = out.name();
            spec.compute_at_var = "y";
        }
        tree.funcs.push_back(spec);
    }
    const std::vector<Subgraph> groups = partition_into_groups(dag, tree);
    PGAS_CHECK(groups.size() == 2);
    const int g_idx = dag.find_node(g.name())->topo_index;
    const Subgraph *out_group = nullptr;
    for (const Subgraph &sg : groups) {
        if (dag.nodes[sg.root_cut_func_indices.at(0)].name == out.name()) {
            out_group = &sg;
        }
    }
    PGAS_CHECK(out_group != nullptr && out_group->func_indices.size() == 3);
    PGAS_CHECK(out_group->external_producer_indices == std::vector<int>{g_idx});

    Options opts;
    const GroupingMeasurement m = measure_grouping(p, dag, tree, host_t, cpu_hw, opts, "unit");
    PGAS_CHECK(m.whole_succeeded && m.groups.size() == 2 && m.all_groups_succeeded());
    PGAS_CHECK(m.sum_group_ms() > 0.0);
    return true;
}

bool contains(const std::string &haystack, const std::string &needle) {
    if (haystack.find(needle) != std::string::npos) {
        return true;
    }
    std::cerr << "  expected to find: \"" << needle << "\"\n  in: \"" << haystack << "\"\n";
    return false;
}

// Explanations must state facts that hold for the schedule they describe, so the test fixes the
// target and hardware numbers and checks each derived number, and that "Check:" notes appear
// exactly when those facts warrant them.
bool test_schedule_explainer() {
    const Target cpu_t("x86-64-linux-avx-avx2-fma");
    HardwareProfile hw = HardwareProfile::probe_for_target(cpu_t, /*allow_host_probe=*/false);
    hw.core_topology.performance_cores = 4;
    hw.core_topology.efficiency_cores = 0;
    hw.core_topology.smt_threads_per_core = 2;
    hw.core_topology.scheduler_policy = "p_cores_only";
    hw.cache_hierarchy.l1d_bytes_per_core = 32 * 1024;
    hw.cache_hierarchy.l2_bytes_per_core = 1024 * 1024;
    hw.cache_hierarchy.slc_or_l3_bytes = 4 * 1024 * 1024;
    PGAS_CHECK(hw.core_topology.effective_threads() == 8);

    Var x("x"), y("y"), k("k");
    auto make_pipeline = [&]() {
        Func gray("ex_gray"), level("ex_level"), table("ex_table"), lev("ex_lev"), lut("ex_lut"),
            small("ex_small"), blur("ex_blur"), out("ex_out");
        gray(x, y) = cast<float>(x + y) * 0.01f;
        // Integer gather indices, so float rounding differences between schedules cannot change them.
        level(x, y) = (x * 3 + y) % 7;
        table(x, y, k) = gray(x, y) * cast<float>(k);
        lev(x, y, k) = table(x, y, k) - 1.0f;
        lut(x) = cast<float>(x) * 0.5f;
        small(x, y) = gray(x, y) + 1.0f;
        blur(x, y) = small(x, y - 1) + small(x, y) + small(x, y + 1);
        Expr idx = clamp(level(x, y), 0, 6);
        out(x, y) = lev(x, y, idx) + lev(x, y, idx + 1) + blur(x, y) + lut(clamp(level(x, y) * 37, 0, 255));
        out.set_estimates({{0, 1024}, {0, 512}});
        table.set_estimate(k, 0, 8);
        return Pipeline(out);
    };
    Pipeline p = make_pipeline();
    FuncGraphInfo dag = analyze_func_graph(p, cpu_t, hw);

    // out: 64-row strips (512 / 64 = 8 tasks for 8 threads), 8-wide float vectors (native on AVX2).
    // ex_small slides over out's rows in a 4-row ring; ex_blur is inlined; ex_gray and ex_table
    // are at root.
    auto make_tree = [&](int strip_rows, int lanes) {
        ScheduleTree tree;
        for (const FuncNode &node : dag.nodes) {
            FuncScheduleSpec spec;
            spec.func_index = node.topo_index;
            spec.func_name = node.name;
            if (node.name == "ex_blur" || node.name == "ex_lev") {
                spec.placement = PlacementKind::ComputeInline;
            } else if (node.name == "ex_small") {
                spec.placement = PlacementKind::StoreAtComputeAt;
                spec.compute_at_func = "ex_out";
                spec.compute_at_var = "yi";
                spec.store_at_func = "ex_out";
                spec.store_at_var = "yo";
                spec.fold_storage = StorageFoldSpec{"y", 4, true};
            } else if (node.name == "ex_out") {
                StageScheduleSpec st;
                st.splits.push_back({"y", "yo", "yi", strip_rows, TailStrategy::GuardWithIf, false});
                st.splits.push_back({"x", "xo", "xi", lanes, TailStrategy::GuardWithIf, false});
                st.reorder_vars = {"xi", "xo", "yi", "yo"};
                st.bindings.push_back({"xi", LoopAnnotation::Vectorize, false});
                st.bindings.push_back({"yo", LoopAnnotation::Parallel, false});
                spec.stages.push_back(st);
            }
            tree.funcs.push_back(spec);
        }
        return tree;
    };

    ScheduleTree good = make_tree(64, 8);
    explain_schedule(good, dag, cpu_t, hw);
    const std::string out_r = good.find_func("ex_out")->reason;
    const std::string table_r = good.find_func("ex_table")->reason;
    const std::string gray_r = good.find_func("ex_gray")->reason;
    const std::string small_r = good.find_func("ex_small")->reason;
    const std::string blur_r = good.find_func("ex_blur")->reason;

    PGAS_CHECK(contains(out_r, "Pipeline output (1024x512 float32, 2.0 MB)."));
    PGAS_CHECK(contains(out_r, "8 parallel tasks over y (~1.0 per hardware thread)"));
    PGAS_CHECK(contains(out_r, "8-wide vectors over x"));
    PGAS_CHECK(out_r.find("Check:") == std::string::npos);

    // 1024 x 512 x 8 floats = 16 MB, above the 4 MB last-level cache. ex_out gathers 2 of its 8
    // levels per point through the inlined pointwise ex_lev, so computing them per point evaluates
    // 1024 x 512 x 2 points instead of 1024 x 512 x 8.
    const std::string lut_r = good.find_func("ex_lut")->reason;
    PGAS_CHECK(contains(table_r, "At root: 1024x512x8 float32 (16.0 MB, exceeds the 4.0 MB last-level cache, "
                                 "so it goes through DRAM)."));
    PGAS_CHECK(contains(table_r, "Check: ex_out reads it (via inlined ex_lev) with a data-dependent index, "
                                 "needing 2 of 8 along k per point; computing it inside ex_out would evaluate "
                                 "about 4.0x fewer points."));
    // The more specific gather note replaces the generic too-large-for-cache note.
    PGAS_CHECK(table_r.find("larger than the last-level cache") == std::string::npos);
    // A lookup table (indices 0..6 * 37, so 223 entries) read once per point of a 512K-point
    // consumer is cheaper at root.
    PGAS_CHECK(contains(lut_r, "At root: 223 float32 (892 B, fits in L1)."));
    PGAS_CHECK(lut_r.find("Check:") == std::string::npos);

    PGAS_CHECK(contains(gray_r, "At root: 1024x514 float32"));
    PGAS_CHECK(contains(gray_r, "computed once and shared by its 2 consumers ("));
    PGAS_CHECK(gray_r.find("Check:") == std::string::npos);

    PGAS_CHECK(contains(small_r, "Sliding window: stored per ex_out.yo, computed per ex_out.yi; values from the "
                                 "previous iteration are reused, not recomputed (rolling buffer of 4 along y)."));
    PGAS_CHECK(contains(blur_r, "Inlined into ex_out"));

    // The explained schedule is a real one: it applies and computes the same result.
    {
        Pipeline ref = make_pipeline();
        Buffer<float> expected = ref.realize({1024, 512});
        Pipeline sched = make_pipeline();
        good.apply_to_pipeline(sched, get_host_target());
        Buffer<float> got = sched.realize({1024, 512});
        float max_err = 0.0f;
        got.for_each_element([&](int i, int j) {
            max_err = (std::max)(max_err, std::abs(got(i, j) - expected(i, j)) /
                                              (std::max)(1.0f, std::abs(expected(i, j))));
        });
        if (max_err > 1e-5f) {
            std::cerr << "  explained schedule differs from the reference: max rel err " << max_err << "\n";
        }
        PGAS_CHECK(max_err <= 1e-5f);
    }

    // 128-row strips leave 4 tasks for 8 threads; 4 float lanes are half the native AVX2 width.
    ScheduleTree poor = make_tree(128, 4);
    explain_schedule(poor, dag, cpu_t, hw);
    const std::string poor_r = poor.find_func("ex_out")->reason;
    PGAS_CHECK(contains(poor_r, "4 parallel tasks over y (~0.5 per hardware thread)"));
    PGAS_CHECK(contains(poor_r, "Check: only 4 parallel tasks for 8 hardware threads, so some cores sit idle."));
    PGAS_CHECK(contains(poor_r, "Check: vectors over x are 4 lanes, narrower than the native 8 for float32."));

    // Measured runtime shares come from the decision log, and the log keeps every reason.
    DecisionLog log;
    log.bottlenecks.push_back({"ex_table", 0, "root", 3.0, 42.0, 0.0});
    ScheduleTree measured = make_tree(64, 8);
    explain_schedule(measured, dag, cpu_t, hw, &log);
    PGAS_CHECK(contains(measured.find_func("ex_table")->reason, "Measured: 42% of profiled runtime."));
    log.record_winner_tree(dag, measured);
    bool logged = false;
    for (const WinnerFuncEntry &w : log.winner_funcs) {
        logged = logged || (w.func_name == "ex_table" && w.reason == measured.find_func("ex_table")->reason);
    }
    PGAS_CHECK(logged);
    PGAS_CHECK(contains(log.to_json(), "\"reason\": \"At root: 1024x512x8 float32"));

    // Reasons round-trip through JSON and do not change the schedule's identity.
    const ScheduleTree parsed = ScheduleTree::parse_json(good.to_json());
    PGAS_CHECK(parsed.find_func("ex_table")->reason == table_r);
    ScheduleTree unexplained = make_tree(64, 8);
    PGAS_CHECK(unexplained.structural_hash() == good.structural_hash());

    // Emission: each comment sits directly above its Func's first statement, wrapped at 100
    // columns; no comments without reasons.
    const std::string src = emit_schedule_source(good, dag, cpu_t, "// summary");
    // Inlined Funcs the recompute-or-store model chose get their own cost comparison; the plain
    // inlined summary is left out when every inlined Func has one.
    PGAS_CHECK(dag.find_node("ex_lev")->prefer_inline && dag.find_node("ex_blur")->prefer_inline);
    PGAS_CHECK(contains(src, "// ex_lev: Inlined into ex_out: recomputing it where it is used (~"));
    PGAS_CHECK(contains(src, "// ex_blur: Inlined into ex_out: recomputing it where it is used (~"));
    PGAS_CHECK(src.find("// Inlined: recomputed inside their consumers") == std::string::npos);
    PGAS_CHECK(src.find("allocated once per") == std::string::npos);
    std::istringstream lines(src);
    std::string line;
    bool in_out_comment = false;
    bool out_comment_precedes_code = false;
    while (std::getline(lines, line)) {
        const size_t first = line.find_first_not_of(' ');
        const std::string trimmed = first == std::string::npos ? "" : line.substr(first);
        if (trimmed.rfind("//", 0) == 0) {
            PGAS_CHECK(trimmed.size() <= 100);
            if (trimmed.rfind("// ex_out: ", 0) == 0) {
                in_out_comment = true;
            }
        } else if (in_out_comment) {
            out_comment_precedes_code = trimmed.rfind("ex_out", 0) == 0;
            in_out_comment = false;
        }
    }
    PGAS_CHECK(out_comment_precedes_code);
    ScheduleTree hoisted = make_tree(64, 8);
    FuncScheduleSpec *hs = hoisted.find_func("ex_small");
    hs->placement = PlacementKind::ComputeAt;
    hs->store_at_func.clear();
    hs->store_at_var.clear();
    hs->fold_storage.reset();
    hs->hoist_storage = true;
    explain_schedule(hoisted, dag, cpu_t, hw);
    const std::string hoisted_src = emit_schedule_source(hoisted, dag, cpu_t, "// summary");
    PGAS_CHECK(contains(hoisted_src, ".hoist_storage(ex_out, yo)"));
    PGAS_CHECK(contains(hoisted_src, "allocated once per ex_out.yo iteration and reused."));
    PGAS_CHECK(contains(hs->reason, "Computed per ex_out.yi iteration, right before use"));

    const std::string plain_src = emit_schedule_source(unexplained, dag, cpu_t, "// summary");
    PGAS_CHECK(plain_src.find("// ex_out:") == std::string::npos);
    PGAS_CHECK(plain_src.find("// Inlined:") == std::string::npos);

    // GPU: 16 x 3 = 48 threads per block is not a whole number of 32-thread warps.
    const Target cuda_t("x86-64-linux-avx-avx2-fma-cuda-cuda_capability_80");
    HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t, /*allow_host_probe=*/false);
    gpu_hw.gpu.warp_or_simdgroup_width = 32;
    FuncGraphInfo gpu_dag = analyze_func_graph(p, cuda_t, gpu_hw);
    ScheduleTree gpu_tree;
    for (const FuncNode &node : gpu_dag.nodes) {
        FuncScheduleSpec spec;
        spec.func_index = node.topo_index;
        spec.func_name = node.name;
        if (node.name == "ex_out") {
            StageScheduleSpec st;
            st.splits.push_back({"x", "xo", "xi", 16, TailStrategy::GuardWithIf, false});
            st.splits.push_back({"y", "yo", "yi", 3, TailStrategy::GuardWithIf, false});
            st.reorder_vars = {"xi", "yi", "xo", "yo"};
            st.bindings = {{"xi", LoopAnnotation::GPUThread, false},
                           {"yi", LoopAnnotation::GPUThread, false},
                           {"xo", LoopAnnotation::GPUBlock, false},
                           {"yo", LoopAnnotation::GPUBlock, false}};
            spec.stages.push_back(st);
        }
        gpu_tree.funcs.push_back(spec);
    }
    explain_schedule(gpu_tree, gpu_dag, cuda_t, gpu_hw);
    const std::string gpu_r = gpu_tree.find_func("ex_out")->reason;
    PGAS_CHECK(contains(gpu_r, "GPU blocks of 48 threads"));
    PGAS_CHECK(contains(gpu_r, "Check: 48 threads per block is not a multiple of the 32-thread warp."));
    PGAS_CHECK(contains(gpu_tree.find_func("ex_table")->reason, "At root: 1024x512x8 float32 (16.0 MB, in GPU memory)"));
    PGAS_CHECK(gpu_tree.find_func("ex_table")->reason.find("last-level cache") == std::string::npos);

    // Storage explanations follow what lowering applies: outputs keep their memory type, register
    // caps apply only on CUDA, and `StoreInTile` places a buffer in tile registers.
    ScheduleTree storage_tree = make_tree(64, 8);
    FuncScheduleSpec *storage_out = storage_tree.find_func("ex_out");
    storage_out->memory_type = MemoryType::Stack;
    storage_out->gpu_max_registers = 64;
    FuncScheduleSpec *storage_table = storage_tree.find_func("ex_table");
    storage_table->target_directives.push_back({TargetDirectiveKind::StoreInTile, "", 0});
    explain_schedule(storage_tree, dag, cpu_t, hw);
    PGAS_CHECK(storage_out->reason.find("Kept on the stack") == std::string::npos);
    PGAS_CHECK(storage_out->reason.find("registers per thread") == std::string::npos);
    PGAS_CHECK(contains(storage_table->reason, "Held in hardware matrix tile registers."));
    return true;
}

// Recompute-or-store compares inlining a Func into every consumer against computing it once at
// root plus allocating it and, when the pipeline's intermediates overflow the last-level cache,
// writing it to and reading it back from DRAM. Fixed hardware numbers keep the decisions exact.
// A sequential IIR scan only has parallelism across its vector lanes, so every scan step must issue
// several independent vector chains, including with Apple's 128 B cache lines on 128-bit NEON.
bool test_sequential_recurrence_ilp() {
    const Target arm_t("arm-64-macos");
    const HardwareProfile hw = HardwareProfile::probe_for_target(arm_t, /*allow_host_probe=*/false);
    PGAS_CHECK(hw.cache_hierarchy.cache_line_bytes == 128 && hw.simd.vector_bits == 128);
    const int natural_v = arm_t.natural_vector_size<float>();

    ImageParam in(Float(32), 2, "sr_in");
    Var x("x"), y("y");
    Func blur("sr_blur");
    blur(x, y) = undef<float>();
    blur(x, 0) = in(x, 0);
    RDom ry(1, 511, "sr_ry");
    blur(x, ry) = 0.75f * blur(x, ry - 1) + 0.25f * in(x, ry);
    blur.set_estimates({{0, 1024}, {0, 512}});
    in.set_estimates({{0, 1024}, {0, 512}});
    Pipeline p(blur);

    FuncGraphInfo dag = analyze_func_graph(p, arm_t, hw);
    int scans = 0;
    for (size_t s = 0; s < dag.subgraphs.size(); ++s) {
        for (const ScheduleTree &cand :
             enumerate_subgraph_candidates(dag, TraceReport{}, static_cast<int>(s), arm_t, hw, 64, 7)) {
            const FuncScheduleSpec *fs = cand.find_func(blur.name());
            if (!fs) {
                continue;
            }
            for (const StageScheduleSpec &st : fs->stages) {
                const bool is_scan = std::any_of(st.splits.begin(), st.splits.end(), [](const SplitDirective &d) {
                    return d.outer_var.rfind("pg_rscan_o", 0) == 0;
                });
                if (!is_scan) {
                    continue;
                }
                ++scans;
                int lanes = 1;
                int strip = 0;
                std::string vec_var;
                for (const LoopBinding &b : st.bindings) {
                    if (b.annotation == LoopAnnotation::Vectorize) {
                        vec_var = b.var;
                    }
                }
                std::string xti_var;
                for (const SplitDirective &d : st.splits) {
                    if (d.inner_var == vec_var) {
                        lanes = d.factor;
                        xti_var = d.outer_var;
                    }
                }
                for (const SplitDirective &d : st.splits) {
                    if (d.inner_var.rfind("pg_xblk", 0) == 0) {
                        strip = d.factor;
                    }
                }
                const bool xti_unrolled = std::any_of(st.bindings.begin(), st.bindings.end(), [&](const LoopBinding &b) {
                    return b.var == xti_var && b.annotation == LoopAnnotation::Unroll;
                });
                const int chains = (lanes / natural_v) * ((xti_unrolled && strip > 0) ? strip / lanes : 1);
                PGAS_CHECK(chains >= 4);
            }
        }
    }
    PGAS_CHECK(scans > 0);
    return true;
}

bool test_recompute_or_store() {
    const Target cpu_t("x86-64-linux-avx-avx2-fma");
    HardwareProfile hw = HardwareProfile::probe_for_target(cpu_t, /*allow_host_probe=*/false);
    hw.cache_hierarchy.slc_or_l3_bytes = 4 * 1024 * 1024;
    hw.memory_system.sustained_gops = 256.0;
    hw.memory_system.sustained_dram_bw_gbps = 25.0;
    hw.memory_system.alloc_ns_per_byte = 0.15;

    Var x("x"), y("y"), k("k");
    Func gray("rs_gray"), levels("rs_levels"), table("rs_table"), lut("rs_heavy"), hist("rs_hist"),
        small("rs_small"), out("rs_out");
    gray(x, y) = cast<float>(x + y) * 0.01f;
    // A level stack read at levels 1 and 6: materializing computes levels 1..6, inlining only the
    // 2 that are read.
    levels(x, y, k) = gray(x, y) * cast<float>(k) + 0.5f;
    // Read at one data-dependent level of 8 per point: inlining evaluates 1 point instead of 8.
    table(x, y, k) = gray(x, y) * cast<float>(k);
    // Expensive per point and read at 3x3 taps: materializing once is cheaper than 9 recomputes.
    Expr v = cast<float>(x + y);
    for (int i = 0; i < 16; i++) {
        v = v * 0.99f + sqrt(v + 1.0f);
    }
    lut(x, y) = v;
    // Funcs with update stages are never inlined.
    hist(x) = 0.0f;
    hist(x) += 1.0f;
    // Read at 3 taps by out: cheaper to recompute only while storing it costs allocation and DRAM.
    small(x, y) = gray(x, y) + 1.0f;
    Expr idx = clamp(cast<int>(gray(x, y)), 0, 7);
    Expr heavy_taps = 0.0f;
    for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
            heavy_taps += lut(x + dx, y + dy);
        }
    }
    out(x, y) = levels(x, y, 1) + levels(x, y, 6) + table(x, y, idx) + heavy_taps + hist(clamp(x, 0, 15)) +
                small(x, y - 1) + small(x, y) + small(x, y + 1);
    out.set_estimates({{0, 2048}, {0, 2048}});
    Pipeline p(out);

    FuncGraphInfo dag = analyze_func_graph(p, cpu_t, hw);
    auto node = [&](const Func &f) { return dag.find_node(f.name()); };
    PGAS_CHECK(node(levels)->prefer_inline);
    PGAS_CHECK(node(levels)->recompute_ns * 3.0 < node(levels)->materialize_ns);
    PGAS_CHECK(!node(lut)->prefer_inline && node(lut)->recompute_ns > node(lut)->materialize_ns);
    PGAS_CHECK(!node(hist)->prefer_inline && node(hist)->recompute_ns == 0.0);
    PGAS_CHECK(node(table)->prefer_inline);
    PGAS_CHECK(!node(out)->prefer_inline);
    PGAS_CHECK(node(small)->prefer_inline);

    // With free allocation and intermediates that fit in cache, the 3-tap Func is cheaper to store.
    HardwareProfile roomy = hw;
    roomy.memory_system.alloc_ns_per_byte = 0.0;
    roomy.cache_hierarchy.slc_or_l3_bytes = uint64_t{1} << 40;
    FuncGraphInfo roomy_dag = analyze_func_graph(p, cpu_t, roomy);
    PGAS_CHECK(!roomy_dag.find_node(small.name())->prefer_inline);
    PGAS_CHECK(roomy_dag.find_node(levels.name())->prefer_inline);

    // Root placements of prefer_inline Funcs become inline unless something is anchored to them or
    // the placement is locked.
    auto all_root = [&]() {
        ScheduleTree tree;
        for (const FuncNode &n : dag.nodes) {
            FuncScheduleSpec spec;
            spec.func_index = n.topo_index;
            spec.func_name = n.name;
            tree.funcs.push_back(spec);
        }
        return tree;
    };
    auto spec_of = [](ScheduleTree &tree, const Func &f) { return tree.find_func(f.name()); };
    ScheduleTree tree = all_root();
    PGAS_CHECK(node(gray)->prefer_inline);
    PGAS_CHECK(inline_cheaper_to_recompute(tree, dag) == 4);
    PGAS_CHECK(spec_of(tree, gray)->placement == PlacementKind::ComputeInline);
    PGAS_CHECK(spec_of(tree, levels)->placement == PlacementKind::ComputeInline);
    PGAS_CHECK(spec_of(tree, small)->placement == PlacementKind::ComputeInline);
    PGAS_CHECK(spec_of(tree, lut)->placement == PlacementKind::ComputeRoot);

    tree = all_root();
    spec_of(tree, gray)->placement = PlacementKind::ComputeAt;
    spec_of(tree, gray)->compute_at_func = levels.name();
    spec_of(tree, gray)->compute_at_var = "y";
    spec_of(tree, small)->lock_mask = ScheduleLock::Placement;
    PGAS_CHECK(!nothing_anchored_to(tree, levels.name()));
    PGAS_CHECK(inline_cheaper_to_recompute(tree, dag) == 1);
    PGAS_CHECK(spec_of(tree, table)->placement == PlacementKind::ComputeInline);
    PGAS_CHECK(spec_of(tree, levels)->placement == PlacementKind::ComputeRoot);
    PGAS_CHECK(spec_of(tree, small)->placement == PlacementKind::ComputeRoot);

    // Through the legality pass, the inlined Funcs lose their storage and loop directives.
    tree = all_root();
    apply_hardware_binding_and_legality(tree, dag, nullptr, cpu_t, hw, GrammarTuningConfig{});
    PGAS_CHECK(spec_of(tree, levels)->placement == PlacementKind::ComputeInline);
    PGAS_CHECK(spec_of(tree, levels)->stages.empty());
    PGAS_CHECK(spec_of(tree, lut)->placement == PlacementKind::ComputeRoot);
    explain_schedule(tree, dag, cpu_t, hw);
    PGAS_CHECK(contains(spec_of(tree, levels)->reason, "is cheaper than storing it at root (96.0 MB, ~"));
    return true;
}

bool test_macos_metal_profile_and_memory_limit() {
    HardwareProfile hp;
    hp.arch_family = "arm64";
    hp.core_topology.performance_cores = 18;
    hp.core_topology.heterogeneous_perf_cores = true;
    hp.memory_system.sustained_dram_bw_gbps = 440.0;
    hp.memory_system.peak_fp32_gflops = 13824.0;
    hp.memory_system.gpu_launch_ns = 12000.0;
    hp.gpu.present = true;
    hp.gpu.compute_units = 40;
    hp.gpu.threadgroup_memory_bytes = 32768;
    hp.gpu.max_registers_per_thread = 128;
    hp.gpu.unified_memory = true;
    hp.gpu.dynamic_caching = true;

    const HardwareProfile rt = HardwareProfile::parse_json(hp.to_json());
    PGAS_CHECK(rt.core_topology.heterogeneous_perf_cores);
    PGAS_CHECK(std::abs(rt.memory_system.gpu_launch_ns - 12000.0) < 1e-6);
    PGAS_CHECK(rt.gpu.unified_memory);
    PGAS_CHECK(rt.gpu.dynamic_caching);

    // Verify the `"func_graph"` section and its node-count field names parse.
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

    const HardwareProfile metal_cross =
        HardwareProfile::probe_for_target(Target("arm-64-macos-metal"), /*allow_host_probe=*/false);
    PGAS_CHECK(metal_cross.gpu.present);
    PGAS_CHECK(metal_cross.gpu.unified_memory);
    PGAS_CHECK(metal_cross.gpu.threadgroup_memory_bytes == 32768);

#ifdef __APPLE__
    const Target host_metal = get_host_target().with_feature(Target::Metal);
    if (host_metal.arch == Target::ARM) {
        const HardwareProfile host_mtl_hp = HardwareProfile::probe_for_target(host_metal);
        PGAS_CHECK(host_mtl_hp.gpu.present);
        PGAS_CHECK(host_mtl_hp.gpu.unified_memory);
        PGAS_CHECK(host_mtl_hp.gpu.threadgroup_memory_bytes >= 32768);
        PGAS_CHECK(host_mtl_hp.cache_hierarchy.slc_or_l3_bytes >= 16777216ULL);
    }

    // Verify in-process CPU memory_limit_bytes cleanly rejects oversized intermediates with out_of_memory.
    {
        Var x("x"), y("y");
        Func big("big"), out("out");
        big(x, y) = cast<float>(x + y);
        out(x, y) = big(x, y) + 1.0f;
        out.set_estimates({{0, 2048}, {0, 2048}});  // 16 MiB intermediate `big`
        Pipeline p(out);
        const Target host_cpu = get_host_target();
        const HardwareProfile host_hw = HardwareProfile::probe_for_target(host_cpu);
        const FuncGraphInfo fg = analyze_func_graph(p, host_cpu, host_hw);
        ScheduleTree tree = generate_baseline_schedule(fg, host_cpu, host_hw);
        if (FuncScheduleSpec *bs = tree.find_func(big.name())) {
            bs->placement = PlacementKind::ComputeRoot;
            bs->lock_mask = ScheduleLock::Placement;
        }
        Options opts;
        opts.sandbox_mode = SandboxMode::InProcess;
        opts.memory_limit_bytes = 2ULL << 20;  // 2 MiB cap < 16 MiB intermediate
        const CandidateRunResult res =
            evaluate_candidate_in_process(p, tree, fg, host_cpu, host_hw, opts, /*collect_profile_counters=*/false);
        PGAS_CHECK(!res.succeeded && res.out_of_memory);
    }
#endif
    return true;
}

bool test_gpu_liveness_fusion_and_register_accum() {
    const Target metal_t("arm-64-macos-metal");
    HardwareProfile hw = HardwareProfile::probe_for_target(metal_t, /*allow_host_probe=*/false);
    hw.gpu.dynamic_caching = true;
    hw.gpu.threadgroup_memory_bytes = 32768;
    hw.memory_system.gpu_launch_ns = 15000.0;
    hw.memory_system.alloc_ns_per_byte = 0.01;
    hw.memory_system.sustained_gops = 1200.0;

    // 1. 22-stage 3x3 stencil chain on Metal: peak live `GPUShared` is only 2 tiles (~5 KB << 32 KB),
    //    whereas cumulative non-liveness sum would exceed 24 KB (`21 * ~2.5 KB > 24 KB`).
    //    Verify `Fusion` keeps 1 subgraph (no `gpu_subgraph_partition`) and `Placement` + `Pruner`
    //    keep all intermediate stencil stages in `GPUShared` without evicting upstream stages to root.
    {
        Var x("x"), y("y");
        ImageParam in(Float(32), 2, "chain_in");
        in.set_estimates({{0, 1024}, {0, 1024}});
        Func cur = BoundaryConditions::repeat_edge(in, {{0, 1024}, {0, 1024}});
        std::vector<Func> stages;
        for (int i = 0; i < 22; ++i) {
            Func s("st_" + std::to_string(i));
            s(x, y) = 0.2f * (cur(x - 1, y) + cur(x + 1, y) + cur(x, y - 1) + cur(x, y + 1) + cur(x, y));
            stages.push_back(s);
            cur = s;
        }
        stages.back().set_estimates({{0, 1024}, {0, 1024}});
        Pipeline p(stages.back());
        const FuncGraphInfo fg = analyze_func_graph(p, metal_t, hw);
        PGAS_CHECK(fg.subgraphs.size() == 1);

        TraceReport tr;
        std::vector<ScheduleTree> cands =
            enumerate_subgraph_candidates(fg, tr, 0, metal_t, hw, 8, 1337);
        PGAS_CHECK(!cands.empty());
        bool found_all_shared = false;
        for (ScheduleTree &cand : cands) {
            const PruneDecision pd = evaluate_and_prune_subgraph(cand, fg, tr, 0, metal_t, hw);
            if (!pd.feasible) {
                continue;
            }
            bool all_sh = true;
            for (size_t i = 0; i + 1 < stages.size(); ++i) {
                const FuncScheduleSpec *sp = cand.find_func(stages[i].name());
                if (!sp || sp->placement != PlacementKind::ComputeAt ||
                    sp->memory_type != MemoryType::GPUShared) {
                    all_sh = false;
                    break;
                }
            }
            if (all_sh) {
                found_all_shared = true;
                break;
            }
        }
        PGAS_CHECK(found_all_shared);
    }

    // 2. `nl_means`-shaped 4-channel accumulator (`sum(x, y, 0..3)`) normalized into 3-channel output
    //    (`out(x, y, c) = sum(x, y, c) / sum(x, y, 3)`): spatial dims `(x, y)` are 1:1 thread-private,
    //    so `sum` must be eligible for `MemoryType::Register` at `GPUThread`.
    {
        Var x("x"), y("y"), c("c");
        ImageParam img(Float(32), 3, "nlm_in");
        img.set_estimates({{0, 512}, {0, 512}, {0, 4}});
        Func sum("nlm_sum"), out("nlm_out");
        RDom r(-2, 5, -2, 5);
        sum(x, y, c) = 0.0f;
        sum(x, y, c) += img(clamp(x + r.x, 0, 511), clamp(y + r.y, 0, 511), c);
        out(x, y, c) = sum(x, y, c) / (sum(x, y, 3) + 1e-4f);
        out.output_buffer().dim(2).set_bounds(0, 3);
        out.set_estimates({{0, 512}, {0, 512}, {0, 3}});

        Pipeline p(out);
        const FuncGraphInfo fg = analyze_func_graph(p, metal_t, hw);
        TraceReport tr;
        std::vector<ScheduleTree> cands =
            enumerate_subgraph_candidates(fg, tr, 0, metal_t, hw, 12, 1337);
        bool saw_register_sum = false;
        for (const ScheduleTree &cand : cands) {
            if (const FuncScheduleSpec *ss = cand.find_func(sum.name())) {
                if (ss->placement == PlacementKind::ComputeAt &&
                    ss->memory_type == MemoryType::Register) {
                    saw_register_sum = true;
                    break;
                }
            }
        }
        PGAS_CHECK(saw_register_sum);
    }
    return true;
}

bool test_m5_cpu_contraction_scatter_and_sme2() {
    const Target arm_neon("arm-64-macos");
    HardwareProfile m5_hw = HardwareProfile::probe_for_target(arm_neon, /*allow_host_probe=*/false);
    m5_hw.core_topology.performance_cores = 18;
    m5_hw.core_topology.efficiency_cores = 0;
    m5_hw.core_topology.smt_threads_per_core = 1;
    m5_hw.core_topology.heterogeneous_perf_cores = true;
    m5_hw.cache_hierarchy.l1d_bytes_per_core = 65536;
    m5_hw.cache_hierarchy.l2_bytes_per_core = 8 * 1024 * 1024;
    m5_hw.cache_hierarchy.slc_or_l3_bytes = 48 * 1024 * 1024;
    m5_hw.cache_hierarchy.cache_line_bytes = 128;
    m5_hw.simd.vector_bits = 128;
    m5_hw.simd.num_vector_registers = 32;

    // 1. `conv_layer`-shaped 4D contraction with raw input/filter wrappers:
    //    `TensorTiler` selects 4x5 (20 NEON accumulators, channel-outer `do_var = c`) and
    //    `Placement` nests `conv` inside `relu` (`InnerSubtileComputeAt`) despite input wrappers.
    {
        Var c("c"), x("x"), y("y"), n("n");
        ImageParam inp(Float(32), 4, "cl_in");
        ImageParam flt(Float(32), 4, "cl_flt");
        ImageParam bias(Float(32), 1, "cl_bias");
        inp.set_estimates({{0, 64}, {0, 128}, {0, 128}, {0, 4}});
        flt.set_estimates({{0, 64}, {0, 3}, {0, 3}, {0, 64}});
        bias.set_estimates({{0, 64}});

        Func in_w("cl_in_w"), flt_w("cl_flt_w"), conv("cl_conv"), relu("cl_relu");
        in_w(c, x, y, n) = inp(c, x, y, n);
        flt_w(c, x, y, n) = flt(c, x, y, n);
        RDom r(0, 64, 0, 3, 0, 3, "cl_r");
        conv(c, x, y, n) = bias(c);
        conv(c, x, y, n) += flt_w(c, r.y, r.z, r.x) * in_w(r.x, x + r.y, y + r.z, n);
        relu(c, x, y, n) = max(0.0f, conv(c, x, y, n));
        relu.set_estimates({{0, 64}, {0, 126}, {0, 126}, {0, 4}});

        Pipeline p(relu);
        const FuncGraphInfo fg = analyze_func_graph(p, arm_neon, m5_hw);
        const FuncNode *cn = fg.find_node(conv.name());
        PGAS_CHECK(cn != nullptr);
        const FuncNode *rn = fg.find_node(relu.name());
        PGAS_CHECK(rn != nullptr);
        std::vector<ScheduleTree> cands =
            enumerate_subgraph_candidates(fg, TraceReport{}, rn->subgraph_id, arm_neon, m5_hw, 16, 42);
        bool saw_subtile_4x5_conv = false;
        for (const ScheduleTree &cand : cands) {
            const FuncScheduleSpec *cs = cand.find_func(conv.name());
            const FuncScheduleSpec *rs = cand.find_func(relu.name());
            if (!cs || !rs || cs->placement != PlacementKind::ComputeAt ||
                cs->compute_at_func != relu.name() ||
                cs->compute_at_var.find("pg_xo") != 0) {
                continue;
            }
            bool saw_c16 = false;
            bool saw_x5 = false;
            bool c_outer_parallel = false;
            if (!rs->stages.empty()) {
                for (const SplitDirective &sp : rs->stages[0].splits) {
                    if (sp.old_var == "c" && sp.factor == 16) {
                        saw_c16 = true;
                    }
                    if (sp.old_var == "x" && sp.factor == 5) {
                        saw_x5 = true;
                    }
                }
                // Verify `do` (channel outer) sits outside `xo`/`yo` in `reorder_vars`.
                int pos_do = -1;
                int pos_xo = -1;
                for (int k = 0; k < static_cast<int>(rs->stages[0].reorder_vars.size()); ++k) {
                    const std::string &rv = rs->stages[0].reorder_vars[k];
                    if (rv.find("pg_do") == 0 || rv.find("pg_c_b") == 0) {
                        pos_do = k;
                    }
                    if (rv.find("pg_xo") == 0) {
                        pos_xo = k;
                    }
                }
                c_outer_parallel = (pos_do > pos_xo && pos_xo >= 0);
            }
            if (saw_c16 && saw_x5 && c_outer_parallel) {
                saw_subtile_4x5_conv = true;
                break;
            }
        }
        PGAS_CHECK(saw_subtile_4x5_conv);
    }

    // 2. `hist`-shaped RGB->luma `Y` shared between scalar scatter `hist_rows.update(0)` and `output`:
    //    `graft_subgraph_schedules` keeps `Y` `ComputeInline` into `output` while attaching a
    //    vectorized L1 `SplitCone` (`Y.clone_in(hist_rows)`) on `MemoryType::Stack`.
    {
        Var x("x"), y("y"), c("c");
        ImageParam rgb(UInt(8), 3, "hs_rgb");
        rgb.set_estimates({{0, 512}, {0, 512}, {0, 3}});
        Func ylum("hs_y"), hrows("hs_rows"), hsum("hs_sum"), out("hs_out");
        ylum(x, y) = 0.299f * rgb(clamp(x, 0, 511), clamp(y, 0, 511), 0) +
                     0.587f * rgb(clamp(x, 0, 511), clamp(y, 0, 511), 1) +
                     0.114f * rgb(clamp(x, 0, 511), clamp(y, 0, 511), 2);
        RDom rx(0, 512, "hs_rx");
        hrows(x, y) = 0;
        hrows(clamp(cast<int>(ylum(rx, y)), 0, 255), y) += 1;
        RDom ry(0, 512, "hs_ry");
        hsum(x) = 0;
        hsum(x) += hrows(x, ry);
        out(x, y) = ylum(x, y) + cast<float>(hsum(clamp(cast<int>(ylum(x, y)), 0, 255)));
        out.set_estimates({{0, 512}, {0, 512}});

        Pipeline p(out);
        const FuncGraphInfo fg = analyze_func_graph(p, arm_neon, m5_hw);
        PGAS_CHECK(fg.subgraphs.size() >= 2);
        std::vector<ScheduleTree> per_sg;
        for (size_t s = 0; s < fg.subgraphs.size(); ++s) {
            std::vector<ScheduleTree> sc =
                enumerate_subgraph_candidates(fg, TraceReport{}, static_cast<int>(s), arm_neon, m5_hw, 8, 42);
            PGAS_CHECK(!sc.empty());
            ScheduleTree pick = sc.front();
            for (const ScheduleTree &cand : sc) {
                const FuncScheduleSpec *ys = cand.find_func(ylum.name());
                if (ys && (ys->placement == PlacementKind::ComputeInline || !ys->virtual_nodes.empty())) {
                    pick = cand;
                    break;
                }
            }
            per_sg.push_back(std::move(pick));
        }
        ScheduleTree grafted = graft_subgraph_schedules(fg, per_sg);
        const FuncScheduleSpec *ys = grafted.find_func(ylum.name());
        PGAS_CHECK(ys != nullptr && ys->placement == PlacementKind::ComputeInline);
        bool saw_split_cone = false;
        for (const VirtualStageSpec &vn : ys->virtual_nodes) {
            if (vn.kind == VirtualNodeKind::SplitCone &&
                vn.effective_anchor_func() == hrows.name() &&
                vn.memory_type == MemoryType::Stack &&
                vn.vec_lanes >= 8) {
                saw_split_cone = true;
                break;
            }
        }
        PGAS_CHECK(saw_split_cone);
    }

    // 3. ARM `SME2` (`arm-64-macos-sme2-sme_svl512`): candidate generation, JSON/source/lift round-trip,
    //    explainer note, and legality stripping on non-SME2 or inner-parallel stages.
    {
        const Target sme_t("arm-64-macos-sme2-sme_svl512");
        PGAS_CHECK(sme_t.sme_streaming_vector_bits() == 512);
        Var x("x"), y("y");
        ImageParam in_s(Float(32), 2, "sme_in");
        in_s.set_estimates({{0, 1024}, {0, 1024}});
        Func blur("sme_blur"), out_s("sme_out");
        blur(x, y) = 0.25f * (in_s(clamp(x - 1, 0, 1023), y) + 2.0f * in_s(clamp(x, 0, 1023), y) +
                              in_s(clamp(x + 1, 0, 1023), y));
        Expr acc = 0.0f;
        for (int dy = -2; dy <= 2; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                acc += blur(clamp(x + dx, 0, 1023), clamp(y + dy, 0, 1023)) * 0.0625f;
            }
        }
        out_s(x, y) = acc;
        out_s.set_estimates({{0, 1024}, {0, 1024}});

        Pipeline p(out_s);
        const FuncGraphInfo fg = analyze_func_graph(p, sme_t, m5_hw);
        std::vector<ScheduleTree> cands =
            enumerate_subgraph_candidates(fg, TraceReport{}, 0, sme_t, m5_hw, 16, 42);
        const ScheduleTree *sme_cand = nullptr;
        for (const ScheduleTree &cand : cands) {
            const FuncScheduleSpec *os = cand.find_func(out_s.name());
            if (os && !os->stages.empty() && !os->stages[0].sme_streaming_var.empty()) {
                sme_cand = &cand;
                break;
            }
        }
        PGAS_CHECK(sme_cand != nullptr);

        // Verify 16-lane SVL512 float32 vectorization, JSON round-trip, C++ source emission, and explainer.
        ScheduleTree parsed = ScheduleTree::parse_json(sme_cand->to_json());
        PGAS_CHECK(parsed.structural_hash() == sme_cand->structural_hash());
        const FuncScheduleSpec *pos = parsed.find_func(out_s.name());
        PGAS_CHECK(pos != nullptr && !pos->stages.empty() && !pos->stages[0].sme_streaming_var.empty());
        bool saw_16_lanes = false;
        for (const SplitDirective &sp : pos->stages[0].splits) {
            if (sp.factor == 16) {
                saw_16_lanes = true;
            }
        }
        PGAS_CHECK(saw_16_lanes);

        explain_schedule(parsed, fg, sme_t, m5_hw);
        PGAS_CHECK(contains(parsed.find_func(out_s.name())->reason, "SME2 streaming (512-bit)"));
        const std::string src = emit_schedule_source(parsed, fg, sme_t, "// sme2");
        PGAS_CHECK(contains(src, ".sme_streaming("));

        // Verify `ScheduleTree::lift_from_pipeline` round-trips `.sme_streaming(...)` from a live `Halide::Pipeline`.
        Pipeline p_lift(out_s);
        parsed.apply_to_pipeline(p_lift, sme_t);
        const ScheduleTree lifted = ScheduleTree::lift_from_pipeline(fg);
        const FuncScheduleSpec *los = lifted.find_func(out_s.name());
        PGAS_CHECK(los != nullptr && !los->stages.empty() &&
                   los->stages[0].sme_streaming_var == pos->stages[0].sme_streaming_var);

        // Verify `Legality` strips `sme_streaming_var` when target lacks `Target::SME2`.
        ScheduleTree non_sme = parsed;
        apply_hardware_binding_and_legality(non_sme, fg, nullptr, arm_neon, m5_hw, GrammarTuningConfig{});
        PGAS_CHECK(non_sme.find_func(out_s.name())->stages[0].sme_streaming_var.empty());
    }
    return true;
}

bool test_group_search_and_gpu_additivity() {
    // 1. Unknown TuningConfig JSON keys (e.g. retired skew/phase3 knobs) are logged and ignored.
    {
        const TuningConfig gcfg = TuningConfig::parse_json(
            R"({"search": {"skew_max_subgraphs": 32, "phase3_reserve_fraction": 0.4}})");
        PGAS_CHECK(gcfg.to_json() == TuningConfig{}.to_json());
    }

    const Target host_t = get_host_target();
    const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t);

    // 2. Per-edge gather `SplitCone` (`local_laplacian` pattern) + 4D `(z, c)` slice-pyramid hoisting
    //    (`lens_blur` pattern) among the default tactic registry's candidates.
    const TuningConfig default_tuning;
    const HardwareModel cpu_hm = HardwareModel::from_profile(host_t, cpu_hw, default_tuning);
    auto propose_group_candidates = [&](const FuncGraphInfo &fg, const ScheduleTree &base) {
        return TacticRegistry::default_registry().propose_candidates(
            TacticalContext{fg, nullptr, host_t, cpu_hm, default_tuning}, base);
    };
    {
        Var x("x"), y("y"), k("k");
        ImageParam in_ll(Float(32), 2, "gs_ll_in");
        in_ll.set_estimates({{0, 512}, {0, 512}});
        Func g0("gs_g0"), down("gs_down"), out_ll("gs_ll_out");
        Expr base_v = in_ll(clamp(x, 0, 511), clamp(y, 0, 511)) + cast<float>(k) * 0.125f;
        for (int iter = 0; iter < 12; ++iter) {
            base_v = base_v * 0.99f + sqrt(abs(base_v) + 1.0f);
        }
        g0(x, y, k) = base_v;
        Expr dsum = 0.0f;
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                dsum += g0(clamp(2 * x + dx, 0, 511), clamp(2 * y + dy, 0, 511), k);
            }
        }
        down(x, y, k) = dsum * (1.0f / 9.0f);
        Expr kidx = clamp(cast<int>(in_ll(clamp(x, 0, 511), clamp(y, 0, 511)) * 6.0f), 0, 6);
        out_ll(x, y) = g0(x, y, kidx) + g0(x, y, kidx + 1) +
                       down(clamp(x / 2, 0, 255), clamp(y / 2, 0, 255), 0) +
                       down(clamp(x / 2, 0, 255), clamp(y / 2, 0, 255), 7);
        out_ll.set_estimates({{0, 512}, {0, 512}});
        g0.set_estimate(k, 0, 8);

        Pipeline p_ll(out_ll);
        const FuncGraphInfo fg_ll = analyze_func_graph(p_ll, host_t, cpu_hw);
        ScheduleTree root_ll = generate_baseline_schedule(fg_ll, host_t, cpu_hw);
        const std::vector<ScheduleTree> moves_ll =
            propose_group_candidates(fg_ll, root_ll);
        bool saw_gather_split_cone = false;
        for (const ScheduleTree &mv : moves_ll) {
            const FuncScheduleSpec *gs = mv.find_func(g0.name());
            if (!gs) continue;
            for (const VirtualStageSpec &vn : gs->virtual_nodes) {
                if (vn.kind == VirtualNodeKind::SplitCone &&
                    !vn.consumer_funcs.empty() && vn.consumer_funcs[0] == out_ll.name()) {
                    saw_gather_split_cone = true;
                    break;
                }
            }
        }
        PGAS_CHECK(saw_gather_split_cone);

        // 4D `(x, y, z, c)` multi-octave pyramid hoisting (`lens_blur` pattern).
        Var z("z"), c("c");
        ImageParam in_4d(Float(32), 2, "gs_lb_in");
        in_4d.set_estimates({{0, 256}, {0, 256}});
        Func p0("gs_p0"), p1("gs_p1"), p2("gs_p2"), sink4("gs_sink4"), out4("gs_out4");
        p0(x, y, z, c) = in_4d(clamp(x, 0, 255), clamp(y, 0, 255)) * cast<float>(z + c + 1);
        p1(x, y, z, c) = 0.5f * (p0(clamp(2 * x, 0, 255), clamp(2 * y, 0, 255), z, c) +
                                 p0(clamp(2 * x + 1, 0, 255), clamp(2 * y + 1, 0, 255), z, c));
        p2(x, y, z, c) = 0.5f * (p1(clamp(2 * x, 0, 127), clamp(2 * y, 0, 127), z, c) +
                                 p1(clamp(2 * x + 1, 0, 127), clamp(2 * y + 1, 0, 127), z, c));
        sink4(x, y, z, c) = p1(x, y, z, c) + p2(clamp(x / 2, 0, 63), clamp(y / 2, 0, 63), z, c);
        RDom rz(0, 8, "gs_rz");
        out4(x, y, c) = 0.0f;
        out4(x, y, c) += sink4(x, y, rz, c);
        out4.set_estimates({{0, 128}, {0, 128}, {0, 3}});

        Pipeline p_lb(out4);
        const FuncGraphInfo fg_lb = analyze_func_graph(p_lb, host_t, cpu_hw);
        ScheduleTree all_root_lb;
        for (const FuncNode &fn : fg_lb.nodes) {
            all_root_lb.funcs.push_back(build_safe_root_func_spec(fn, nullptr, host_t, cpu_hw));
        }
        const std::vector<ScheduleTree> moves_lb =
            propose_group_candidates(fg_lb, all_root_lb);
        bool saw_zc_hoist = false;
        for (const ScheduleTree &mv : moves_lb) {
            const FuncScheduleSpec *p1s = mv.find_func(p1.name());
            if (p1s && p1s->placement == PlacementKind::ComputeAt &&
                p1s->compute_at_func == sink4.name() &&
                p1s->compute_at_var == "pg_zc_par" && p1s->hoist_storage) {
                saw_zc_hoist = true;
                break;
            }
        }
        PGAS_CHECK(saw_zc_hoist);
    }

    // 3. End-to-end group search run + `measure_group_profile_metrics` attribution.
    {
        Var x("x"), y("y");
        Func a("gs_a"), b("gs_b"), out("gs_out");
        a(x, y) = cast<float>(x * 3 + y) * 0.01f;
        b(x, y) = a(clamp(x - 1, 0, 255), y) + 2.0f * a(clamp(x, 0, 255), y) + a(clamp(x + 1, 0, 255), y);
        out(x, y) = b(x, clamp(y - 1, 0, 255)) + b(x, clamp(y + 1, 0, 255));
        out.set_estimates({{0, 256}, {0, 256}});

        Pipeline p(out);
        const FuncGraphInfo fg = analyze_func_graph(p, host_t, cpu_hw);
        Options opts;
        opts.sandbox_mode = SandboxMode::InProcess;
        opts.budget_sec = 8.0;
        opts.num_candidates = 6;
        opts.tuning.search.timing_min_sec = 0.01;
        BudgetTimer timer(opts.budget_sec);
        DecisionLog dlog;
        std::string summary;
        ScheduleTree win = run_search(
            p, fg, TraceReport{}, host_t, cpu_hw, opts, timer, &summary, nullptr, 0, 0, &dlog);
        PGAS_CHECK(dlog.equivalence_verified);
        bool saw_groups_phase = false;
        for (const PhaseTimingEntry &pe : dlog.phases) {
            if (pe.phase.find("phase3g_") == 0) {
                saw_groups_phase = true;
                break;
            }
        }
        PGAS_CHECK(saw_groups_phase);

        // Verify `measure_group_profile_metrics` on a 2-group tree populates bottlenecks.
        ScheduleTree two_grp;
        for (const FuncNode &fn : fg.nodes) {
            two_grp.funcs.push_back(build_safe_root_func_spec(fn, nullptr, host_t, cpu_hw));
        }
        int evals = 0;
        std::map<std::string, FuncProfileMetrics> gmetrics;
        DecisionLog glog;
        BudgetTimer gtimer(6.0);
        PGAS_CHECK(measure_group_profile_metrics(
            p, fg, two_grp, host_t, cpu_hw, opts, gtimer, 0.2, evals, gmetrics, &glog));
        PGAS_CHECK(!gmetrics.empty() && !glog.bottlenecks.empty());
    }

#ifdef __APPLE__
    // 4. GPU `run_group_additivity_experiment` (`promote_to_root` on Metal GPU).
    {
        const Target metal_t = get_host_target().with_feature(Target::Metal);
        if (can_host_jit_execute(metal_t)) {
            const HardwareProfile mtl_hw = HardwareProfile::probe_for_target(metal_t);
            Var x("x"), y("y");
            Func g1("mtl_g1"), g2("mtl_g2"), out_m("mtl_out");
            g1(x, y) = cast<float>(x + y) * 0.25f;
            g2(x, y) = g1(clamp(x - 1, 0, 255), y) + g1(clamp(x + 1, 0, 255), y);
            out_m(x, y) = g2(x, clamp(y - 1, 0, 255)) + g2(x, clamp(y + 1, 0, 255));
            out_m.set_estimates({{0, 256}, {0, 256}});

            Pipeline pm(out_m);
            const FuncGraphInfo fgm = analyze_func_graph(pm, metal_t, mtl_hw);
            ScheduleTree base_m = generate_baseline_schedule(fgm, metal_t, mtl_hw);
            if (FuncScheduleSpec *g2s = base_m.find_func(g2.name())) {
                g2s->placement = PlacementKind::ComputeInline;
                g2s->stages.clear();
            }
            Options mopts;
            mopts.sandbox_mode = SandboxMode::InProcess;
            mopts.experiment_rounds = 1;
            mopts.tuning.search.gpu_timing_min_sec = 0.02;
            const std::filesystem::path tmp_json =
                std::filesystem::temp_directory_path() / "pgas_test_metal_g1.json";
            run_group_additivity_experiment(pm, fgm, base_m, metal_t, mtl_hw, mopts, 1, tmp_json.string());
            std::ifstream ifs(tmp_json);
            std::stringstream buf;
            buf << ifs.rdbuf();
            std::filesystem::remove(tmp_json);
            PGAS_CHECK(contains(buf.str(), "\"whole_ok\": true"));
            PGAS_CHECK(contains(buf.str(), "\"promote:"));
            PGAS_CHECK(contains(buf.str(), "\"gpu_launch_ns\":"));
        }
    }
#endif
    return true;
}

bool test_program_algebra_and_composition() {
    Var x("x"), y("y"), c("c"), k("k");
    RDom r(0, 16, "r");

    // 1. Standalone <1ms StageAlgebra: widening u8 * i8 -> i32 bilinear MMA vs narrow Max reduction.
    {
        ImageParam a_u8(UInt(8), 2, "alg_a_u8");
        ImageParam b_i8(Int(8), 2, "alg_b_i8");
        StageAlgebra dot_alg = analyze_reduction_expr(
            {x, c}, cast<int32_t>(a_u8(r, x)) * cast<int32_t>(b_i8(c, r)), AssocOpKind::Sum);
        PGAS_CHECK(dot_alg.contraction.has_value());
        PGAS_CHECK(dot_alg.contraction->op == AssocOpKind::Sum);
        PGAS_CHECK(dot_alg.contraction->is_bilinear_mma);
        PGAS_CHECK(dot_alg.contraction->acc_type == Int(32));
        PGAS_CHECK(dot_alg.ops.widening_macc_ops >= 1 || dot_alg.ops.min_elem_bytes == 1);

        StageAlgebra max_alg = analyze_reduction_expr(
            {x, y}, a_u8(x + r, y), AssocOpKind::Max);
        PGAS_CHECK(max_alg.contraction.has_value());
        PGAS_CHECK(max_alg.contraction->op == AssocOpKind::Max);
        PGAS_CHECK(!max_alg.contraction->is_bilinear_mma);

        Buffer<uint8_t> raw_buf(64, 64, "alg_raw_buf");
        StageAlgebra id_wrap = analyze_pure_expr({x, y}, raw_buf(x, y));
        PGAS_CHECK(id_wrap.branch_folding.is_identity_image_wrapper);
    }

    // 2. AccessRelation algebraic laws: identity, nested affine solving, unify, and compose.
    {
        AccessRelation id2 = AccessRelation::identity(2);
        PGAS_CHECK(id2.is_pointwise_identity());

        // Nested affine expression `2 * (x + 3) - 1` == `2 * x + 5` solved via `solve_expression`.
        AccessRelation nested = analyze_call_access({"x", "y"}, {}, {2 * (x + 3) - 1, (y + 4) / 2});
        PGAS_CHECK(nested.dims.size() == 2);
        PGAS_CHECK(nested.dims[0].kind == CoordKind::Affine);
        PGAS_CHECK(nested.dims[0].scale_num == 2 && nested.dims[0].scale_den == 1);
        PGAS_CHECK(nested.dims[0].min_offset == 5 && nested.dims[0].max_offset == 5);
        PGAS_CHECK(nested.dims[1].kind == CoordKind::Affine);
        PGAS_CHECK(nested.dims[1].scale_num == 1 && nested.dims[1].scale_den == 2);

        // Identity law: `compose(I, R) == R` and `compose(R, I) == R`.
        AccessRelation left_id = AccessRelation::compose(id2, nested);
        AccessRelation right_id = AccessRelation::compose(nested, id2);
        PGAS_CHECK(left_id.dims[0].scale_num == 2 && left_id.dims[0].min_offset == 5);
        PGAS_CHECK(right_id.dims[1].scale_den == 2);

        // Metamorphic composition check: `u(x) -> v(x) = u(2*x)` composed with `w(x) = v(x-1) + v(x+1)`
        // equals direct inlined relation `w_inl(x) = u(2*(x-1)) + u(2*(x+1))` (`scale=2/1`, `[-2..2]`, `span=5`).
        AccessRelation u_to_v = analyze_call_access({"x"}, {}, {2 * x});
        AccessRelation v_to_w = analyze_multi_site_access({"x"}, {}, {{x - 1}, {x + 1}});
        AccessRelation composed = AccessRelation::compose(u_to_v, v_to_w);
        AccessRelation direct_inlined =
            analyze_multi_site_access({"x"}, {}, {{2 * (x - 1)}, {2 * (x + 1)}});
        PGAS_CHECK(composed.dims[0].kind == CoordKind::Affine);
        PGAS_CHECK(composed.dims[0].scale_num == direct_inlined.dims[0].scale_num);
        PGAS_CHECK(composed.dims[0].min_offset == direct_inlined.dims[0].min_offset);
        PGAS_CHECK(composed.dims[0].max_offset == direct_inlined.dims[0].max_offset);
        PGAS_CHECK(composed.dims[0].stencil_span() == 5);

        // Gather selectivity composition (`local_laplacian` pattern):
        // `g0(x, y, k) -> l0(x, y, k)` (Identity) composed with `out(x, y) = l0(x, y, idx) + l0(x, y, idx+1)`.
        ImageParam idx_im(Int(32), 2, "alg_idx_im");
        Expr idx = clamp(idx_im(x, y), 0, 6);
        AccessRelation g0_to_l0 = AccessRelation::identity(3);
        AccessRelation l0_to_out =
            analyze_multi_site_access({"x", "y"}, {}, {{x, y, idx}, {x, y, clamp(idx + 1, 0, 7)}}, {1024, 1024, 8});
        AccessRelation g0_to_out = AccessRelation::compose(g0_to_l0, l0_to_out);
        PGAS_CHECK(g0_to_out.is_pure_spatial_affine(2));
        PGAS_CHECK(g0_to_out.dims[2].is_data_dependent());
        PGAS_CHECK(g0_to_out.dims[2].distinct_exprs == 2);
        PGAS_CHECK(g0_to_out.evaluated_points_per_consumer_point({1024, 1024, 8}) == 2);
    }

    // 3. Target-free `analyze_program_graph` reused across distinct CPU and GPU `partition_for_hardware` runs.
    {
        ImageParam in(Float(32), 2, "alg_reuse_in");
        in.set_estimates({{0, 512}, {0, 512}});
        Func f0("alg_f0"), f1("alg_f1"), out("alg_out");
        f0(x, y) = in(clamp(x, 0, 511), clamp(y, 0, 511)) * 2.0f;
        f1(x, y) = f0(x - 1, y) + f0(x + 1, y);
        out(x, y) = f1(x, y - 1) + f1(x, y + 1);
        out.set_estimates({{0, 512}, {0, 512}});
        Pipeline p(out);

        FuncGraphInfo base_prog = analyze_program_graph(p);
        PGAS_CHECK(base_prog.subgraphs.empty());  // No hardware partitioning applied yet!
        const int f0_i = base_prog.find_node(f0.name())->topo_index;
        const int out_i = base_prog.find_node(out.name())->topo_index;
        AccessRelation eff_rel = compose_effective_edge_relation(base_prog, f0_i, out_i);
        PGAS_CHECK(eff_rel.dims.size() == 2);
        PGAS_CHECK(eff_rel.dims[0].stencil_span() == 3 && eff_rel.dims[1].stencil_span() == 3);

        // A chain of 30 diamonds has 2^30 producer->consumer paths; composition must stay linear.
        {
            ImageParam din(Float(32), 2, "alg_diamond_in");
            din.set_estimates({{0, 512}, {0, 512}});
            Func head("alg_diamond_head");
            head(x, y) = din(clamp(x, 0, 511), clamp(y, 0, 511));
            Func cur = head;
            for (int i = 0; i < 30; ++i) {
                Func l("alg_diamond_l" + std::to_string(i)), r("alg_diamond_r" + std::to_string(i));
                Func j("alg_diamond_j" + std::to_string(i));
                l(x, y) = cur(x, y) * 2.0f;
                r(x, y) = cur(x + 1, y) + 1.0f;
                j(x, y) = l(x, y) + r(x, y);
                cur = j;
            }
            cur.set_estimates({{0, 512}, {0, 512}});
            FuncGraphInfo diamond = analyze_program_graph(Pipeline(cur));
            AccessRelation chain_rel = compose_effective_edge_relation(
                diamond, diamond.find_node(head.name())->topo_index, diamond.find_node(cur.name())->topo_index);
            PGAS_CHECK(chain_rel.dims.size() == 2);
        }

        const Target cpu_t("x86-64-linux-avx2");
        const Target gpu_t("x86-64-linux-cuda-cuda_capability_80");
        FuncGraphInfo cpu_dag = base_prog;
        FuncGraphInfo gpu_dag = base_prog;
        partition_for_hardware(cpu_t, HardwareProfile::probe_for_target(cpu_t, false), TuningConfig{}, cpu_dag);
        partition_for_hardware(gpu_t, HardwareProfile::probe_for_target(gpu_t, false), TuningConfig{}, gpu_dag);
        PGAS_CHECK(!cpu_dag.subgraphs.empty() && !gpu_dag.subgraphs.empty());
    }

    return true;
}

bool test_hardware_model_and_target_directives() {
    Var x("x"), y("y"), c("c");
    RDom r(0, 16, "r");

    // 1. CUDA sm_80 exposes WMMA MatrixTile units, cp.async DMA, GPULane, and fp32/i32 atomics.
    {
        const Target cuda_sm80("x86-64-linux-cuda-cuda_capability_80");
        const HardwareProfile hw = HardwareProfile::probe_for_target(cuda_sm80, false);
        const HardwareModel hm = HardwareModel::from_profile(cuda_sm80, hw);
        PGAS_CHECK(hm.caps.is_gpu && hm.caps.supports_gpu_lanes);
        PGAS_CHECK(hm.caps.supports_atomic(Float(32)) && hm.caps.supports_atomic(Int(32)));
        PGAS_CHECK(!hm.caps.async_copy_units.empty());
        PGAS_CHECK(hm.caps.find_unit("cuda_wmma_16x16x16") != nullptr);
        PGAS_CHECK(hm.memory.find_tier(MemoryTierId::TileRegister) != nullptr);
        PGAS_CHECK(hm.memory.find_tier(MemoryTierId::GPUSharedAsync) != nullptr);

        // Bilinear fp16 -> fp32 contraction matches WMMA units; narrow Max filter does NOT!
        ImageParam af16(Float(16), 2, "hm_af16"), bf16(Float(16), 2, "hm_bf16");
        StageAlgebra mma_alg = analyze_reduction_expr(
            {x, y}, cast<float>(af16(r, y)) * cast<float>(bf16(x, r)), AssocOpKind::Sum);
        auto mma_units = hm.caps.matching_units_for_stage(mma_alg, Float(32));
        bool found_wmma = false;
        for (const ComputeUnitSpec *u : mma_units) {
            if (u->kind == ComputeUnitKind::MatrixTile) {
                found_wmma = true;
            }
        }
        PGAS_CHECK(found_wmma);

        StageAlgebra max_alg = analyze_reduction_expr({x, y}, af16(x + r, y), AssocOpKind::Max);
        auto max_units = hm.caps.matching_units_for_stage(max_alg, Float(16));
        for (const ComputeUnitSpec *u : max_units) {
            PGAS_CHECK(u->kind != ComputeUnitKind::MatrixTile);
        }
    }

    // 2. Metal on Apple Silicon supports 32-bit atomics, GPULane, and `MemoryType::Tile`
    //    `simdgroup_matrix` (`8x8x8` `metal_simdgroup_8x8`).
    {
        const Target metal_m5("arm-64-macos-metal");
        const HardwareProfile hw = HardwareProfile::probe_for_target(metal_m5, false);
        const HardwareModel hm = HardwareModel::from_profile(metal_m5, hw);
        PGAS_CHECK(hm.caps.supports_atomic(Int(32)) && hm.caps.supports_atomic(Float(32)) &&
                   !hm.caps.supports_atomic(Int(64)));
        PGAS_CHECK(hm.caps.supports_gpu_lanes);
        const ComputeUnitSpec *mtl_mma = hm.caps.find_unit("metal_simdgroup_8x8");
        PGAS_CHECK(mtl_mma != nullptr && mtl_mma->enabled_in_halide_codegen);
    }

    // 3. ARM64 SME2 + DotProd + X86 SapphireRapids AMX capabilities & TargetDirective round-trip.
    {
        const Target sme_t("arm-64-macos-arm_dot_prod-sme2-sme_svl512");
        const HardwareProfile hw = HardwareProfile::probe_for_target(sme_t, false);
        const HardwareModel hm = HardwareModel::from_profile(sme_t, hw);
        PGAS_CHECK(hm.caps.find_unit("arm_dotprod_i8") != nullptr);
        const ComputeUnitSpec *sme_u = hm.caps.find_unit("arm_sme2_streaming");
        PGAS_CHECK(sme_u != nullptr && !sme_u->compatible_with_profiler && sme_u->vector_bits == 512);

        const Target spr_t("x86-64-linux-avx512_sapphirerapids");
        const HardwareModel spr_hm =
            HardwareModel::from_profile(spr_t, HardwareProfile::probe_for_target(spr_t, false));
        PGAS_CHECK(spr_hm.caps.find_unit("x86_amx_tile") != nullptr);
        PGAS_CHECK(spr_hm.caps.find_unit("x86_vnni_i8") != nullptr);

        // Verify TargetDirective JSON round-trip, C++ emission, and profiler-incompatibility query.
        Func prod("td_prod"), out("td_out");
        prod(x, y) = cast<float>(x + y);
        out(x, y) = prod(x, y) * 2.0f;
        out.set_estimates({{0, 64}, {0, 64}});
        Pipeline p(out);
        FuncGraphInfo dag = analyze_func_graph(p, sme_t, hw);

        ScheduleTree tree;
        for (const FuncNode &n : dag.nodes) {
            FuncScheduleSpec fs;
            fs.func_index = n.topo_index;
            fs.func_name = n.name;
            if (n.name == prod.name()) {
                fs.target_directives.push_back(TargetDirective{TargetDirectiveKind::StoreInTile, "", 0});
                fs.target_directives.push_back(TargetDirective{TargetDirectiveKind::CUDAMaxRegisters, "", 64});
            } else if (n.name == out.name()) {
                StageScheduleSpec st;
                st.splits.push_back({"x", "xo", "xi", 16, TailStrategy::GuardWithIf, false});
                st.reorder_vars = {"xi", "xo", "y"};
                st.bindings = {{"xi", LoopAnnotation::Vectorize, false},
                               {"y", LoopAnnotation::Parallel, false}};
                st.target_directives.push_back(
                    TargetDirective{TargetDirectiveKind::SMEStreaming, "xo", 512});
                fs.stages.push_back(std::move(st));
            }
            tree.funcs.push_back(std::move(fs));
        }

        PGAS_CHECK(schedule_uses_profiler_incompatible_feature(tree, hm.caps));
        const ScheduleTree rt = ScheduleTree::parse_json(tree.to_json());
        PGAS_CHECK(rt.structural_hash() == tree.structural_hash());
        const std::string cpp_sme = emit_schedule_source(rt, dag, sme_t);
        PGAS_CHECK(contains(cpp_sme, ".sme_streaming("));
        PGAS_CHECK(contains(cpp_sme, ".store_in(MemoryType::Tile)"));
        const Target cuda_t("x86-64-linux-cuda-cuda_capability_80");
        const std::string cpp_cuda = emit_schedule_source(rt, dag, cuda_t);
        PGAS_CHECK(contains(cpp_cuda, ".gpu_max_registers(::Halide::DeviceAPI::CUDA, 64)"));
    }

    return true;
}

bool test_schedule_state_oracle() {
    Var x("x"), y("y");
    ImageParam in(Float(32), 2, "sso_in");
    in.set_estimates({{0, 512}, {0, 512}});
    Func s0("sso_s0"), s1("sso_s1"), s2("sso_s2"), out("sso_out");
    s0(x, y) = in(clamp(x, 0, 511), clamp(y, 0, 511)) * 1.5f;
    s1(x, y) = s0(x - 1, y) + s0(x + 1, y);
    s2(x, y) = s1(x, y - 1) + s1(x, y + 1);
    out(x, y) = s2(x - 1, y) + s2(x + 1, y);
    out.set_estimates({{0, 512}, {0, 512}});
    Pipeline p(out);

    const Target cuda_t("x86-64-linux-cuda-cuda_capability_80");
    HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t, false);
    gpu_hw.gpu.threadgroup_memory_bytes = 6144;  // Tight 6 KB cap (75% budget = 4608 B)
    const HardwareModel gpu_hm = HardwareModel::from_profile(cuda_t, gpu_hw);
    FuncGraphInfo dag = analyze_func_graph(p, cuda_t, gpu_hw);

    // Non-overlapping chain `s0 -> s1 -> s2 -> out` in GPUShared at `out.pg_bx` (32x16 floats = 2 KB + halo):
    // `[s0, s1]` and `[s2, out]` do not overlap at peak when packed by liveness intervals!
    ScheduleTree tree = generate_baseline_schedule(dag, cuda_t, gpu_hw);
    const int out_idx = dag.find_node(out.name())->topo_index;
    {
        StageScheduleSpec st;
        st.splits.push_back({"x", "pg_bx", "pg_tx", 32, TailStrategy::GuardWithIf, false});
        st.splits.push_back({"y", "pg_by", "pg_ty", 16, TailStrategy::GuardWithIf, false});
        st.reorder_vars = {"pg_tx", "pg_ty", "pg_bx", "pg_by"};
        st.bindings = {{"pg_tx", LoopAnnotation::GPUThread, false},
                       {"pg_ty", LoopAnnotation::GPUThread, false},
                       {"pg_bx", LoopAnnotation::GPUBlock, false},
                       {"pg_by", LoopAnnotation::GPUBlock, false}};
        tree.funcs[out_idx].stages = {st};
    }
    for (const Func &f : {s0, s1, s2}) {
        FuncScheduleSpec *fs = tree.find_func(f.name());
        PGAS_CHECK(fs != nullptr);
        fs->placement = PlacementKind::ComputeAt;
        fs->compute_at_func = out.name();
        fs->compute_at_var = "pg_bx";
        fs->memory_type = MemoryType::GPUShared;
    }

    ScheduleDiagnosis diag = analyze_schedule_state(dag, nullptr, tree, gpu_hm);
    PGAS_CHECK(diag.legal);
    // Single stage is ~(34x18)*4 = 2448 B; two simultaneous stages = ~4900 B > 4608 B budget,
    // while three summed naively would be ~7300 B. Verify exact footprint & broken-anchor detection.
    const EvaluatedFuncState &s2_st = diag.funcs[dag.find_node(s2.name())->topo_index];
    PGAS_CHECK(s2_st.compute_box.size() == 2 && s2_st.compute_box[0] == 34 && s2_st.compute_box[1] == 16);
    PGAS_CHECK(diag.total_runtime_ns > 0.0);

    // Invalid compute_at_var is caught cleanly by ScheduleState::analyze_schedule_state.
    ScheduleTree bad = tree;
    bad.find_func(s1.name())->compute_at_var = "nonexistent_loop_var";
    ScheduleDiagnosis bad_diag = analyze_schedule_state(dag, nullptr, bad, gpu_hm);
    PGAS_CHECK(!bad_diag.legal);

    return true;
}

bool test_tactics_and_wmma_tile_lowering() {
    Var x("x"), y("y");

    // 1. Level-A PrimitiveRewrites honor ScheduleLock bits and compose cleanly.
    {
        ImageParam in(Float(32), 2, "pr_in");
        in.set_estimates({{0, 128}, {0, 128}});
        Func p0("pr_p0"), out("pr_out");
        p0(x, y) = in(clamp(x, 0, 127), clamp(y, 0, 127)) * 2.0f;
        out(x, y) = p0(x, y - 1) + p0(x, y + 1);
        out.set_estimates({{0, 128}, {0, 128}});
        Pipeline pipe(out);
        const Target cpu_t("arm-64-macos");
        const HardwareProfile hw = HardwareProfile::probe_for_target(cpu_t, false);
        FuncGraphInfo dag = analyze_func_graph(pipe, cpu_t, hw);

        ScheduleTree base = generate_baseline_schedule(dag, cpu_t, hw);
        const int p0_idx = dag.find_node(p0.name())->topo_index;
        base.funcs[p0_idx].lock_mask = ScheduleLock::Placement;
        PGAS_CHECK(!prim_inline_func(base, dag, p0_idx));  // Placement lock respected!

        base.funcs[p0_idx].lock_mask = ScheduleLock::None;
        PGAS_CHECK(prim_inline_func(base, dag, p0_idx));
        PGAS_CHECK(base.funcs[p0_idx].placement == PlacementKind::ComputeInline);
    }

    // 2. End-to-end future-hardware proof point: ContractionMicroKernelTactic synthesizes a
    //    `MemoryType::Tile` CUDA WMMA (`16x16x16` / `32x8x16` / `8x32x16`) schedule on an
    //    `fp16 -> fp32` GEMM, and `libHalide` `ExtractWMMAOperations` lowers it to `wmma_mma`!
    {
        auto build_fp16_gemm = [&]() {
            Buffer<float16_t> A(64, 64, "wmma_A");
            Buffer<float16_t> B(64, 64, "wmma_B");
            RDom rk(0, 64, "rk");
            Func prod("wmma_prod"), out("wmma_out");
            prod(x, y) = 0.0f;
            prod(x, y) += cast<float>(A(rk, y)) * cast<float>(B(x, rk));
            out(x, y) = prod(x, y);
            out.bound(x, 0, 64).bound(y, 0, 64);
            out.set_estimates({{0, 64}, {0, 64}});
            return std::make_pair(Pipeline(out), prod.name());
        };

        const Target cuda_sm80("x86-64-linux-cuda-cuda_capability_80");
        const HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_sm80, false);
        const HardwareModel gpu_hm = HardwareModel::from_profile(cuda_sm80, gpu_hw);

        auto [pipe, prod_name] = build_fp16_gemm();
        FuncGraphInfo dag = analyze_func_graph(pipe, cuda_sm80, gpu_hw);
        ScheduleTree base = generate_baseline_schedule(dag, cuda_sm80, gpu_hw);

        TacticalContext ctx{dag, nullptr, cuda_sm80, gpu_hm, TuningConfig{}};
        std::vector<ScheduleMove> moves = TacticRegistry::default_registry().propose_moves(ctx, base);

        const ScheduleMove *wmma_move = nullptr;
        for (const ScheduleMove &mv : moves) {
            if (mv.tactic_name.find("ContractionMicroKernel:cuda_wmma_16x16x16") == 0) {
                wmma_move = &mv;
                break;
            }
        }
        PGAS_CHECK(wmma_move != nullptr);
        const FuncScheduleSpec *pspec = wmma_move->candidate.find_func(prod_name);
        PGAS_CHECK(pspec != nullptr && pspec->memory_type == MemoryType::Tile);

        // Apply to a fresh Pipeline and lower to a Halide Module on `cuda_sm80`, confirming
        // `ExtractWMMAOperations` emits `Call::wmma_mma` in the conceptual Stmt AND `CodeGen_PTX_Dev`
        // emits `wmma.mma` Tensor Core PTX instructions in the offloaded device kernel buffer!
        auto [lower_pipe, _] = build_fp16_gemm();
        wmma_move->candidate.apply_to_pipeline(lower_pipe, cuda_sm80);
        Module mod = lower_pipe.compile_to_module(lower_pipe.infer_arguments(), "wmma_test_mod", cuda_sm80);
        bool saw_wmma_mma = false;
        if (mod.get_conceptual_stmt().defined()) {
            Internal::visit_with(mod.get_conceptual_stmt(), [&](auto *self, const Internal::Call *op) {
                if (op->is_intrinsic(Internal::Call::wmma_mma)) {
                    saw_wmma_mma = true;
                }
                self->visit_base(op);
            });
        }
        bool saw_ptx_wmma = false;
        for (const Buffer<> &dev_buf : mod.buffers()) {
            if (dev_buf.type() != UInt(8) || dev_buf.data() == nullptr) {
                continue;
            }
            const std::string ptx(reinterpret_cast<const char *>(dev_buf.data()), dev_buf.size_in_bytes());
            if (ptx.find("wmma.mma") != std::string::npos) {
                saw_ptx_wmma = true;
            }
        }
        PGAS_CHECK(saw_wmma_mma && saw_ptx_wmma);

        // Verify Phase 2 `enumerate_subgraph_candidates` also injects WMMA `MemoryType::Tile` directly!
        const std::vector<ScheduleTree> p2_wmma_pool =
            enumerate_subgraph_candidates(dag, TraceReport{}, 0, cuda_sm80, gpu_hw, 12, 1337);
        bool p2_has_wmma_tile = false;
        for (const ScheduleTree &c : p2_wmma_pool) {
            if (const FuncScheduleSpec *ps = c.find_func(prod_name)) {
                if (ps->memory_type == MemoryType::Tile) {
                    p2_has_wmma_tile = true;
                    break;
                }
            }
        }
        PGAS_CHECK(p2_has_wmma_tile);
    }

    // 2b. Second future-hardware proof point: ContractionMicroKernelTactic synthesizes a CPU
    //     `MemoryType::Tile` + `VNNISplitStorage` Intel AMX (`16x16x64` int8 -> int32) schedule on
    //     `x86-64-linux-avx512_sapphirerapids`, and `libHalide` `ExtractTileOperations` lowers it to
    //     `tile_zero`, `tile_load`, `tile_matmul`, and `tile_store` intrinsics!
    {
        auto build_int8_amx_gemm = [&]() {
            Buffer<int8_t> A(64, 64, "amx_A");
            Buffer<int8_t> B(64, 64, "amx_B");
            RDom rk(0, 64, "rk");
            Func Bf("amx_Bf"), prod("amx_prod"), out("amx_out");
            Bf(x, y) = B(x, y);
            prod(x, y) = 0;
            prod(x, y) += cast<int32_t>(A(rk, y)) * cast<int32_t>(Bf(x, rk));
            out(x, y) = prod(x, y);
            out.bound(x, 0, 64).bound(y, 0, 64);
            return std::make_tuple(Pipeline(out), prod.name(), Bf.name());
        };

        const Target amx_t("x86-64-linux-avx512_sapphirerapids");
        const HardwareProfile amx_hw = HardwareProfile::probe_for_target(amx_t, false);
        auto [amx_pipe, amx_prod_name, amx_bf_name] = build_int8_amx_gemm();
        FuncGraphInfo amx_dag = analyze_func_graph(amx_pipe, amx_t, amx_hw);

        // Phase 2 `enumerate_subgraph_candidates` should inject the AMX `MemoryType::Tile` candidate!
        const std::vector<ScheduleTree> amx_pool =
            enumerate_subgraph_candidates(amx_dag, TraceReport{}, 0, amx_t, amx_hw, 12, 1337);
        const ScheduleTree *amx_cand = nullptr;
        for (const ScheduleTree &c : amx_pool) {
            if (const FuncScheduleSpec *ps = c.find_func(amx_prod_name)) {
                if (ps->memory_type == MemoryType::Tile) {
                    amx_cand = &c;
                    break;
                }
            }
        }
        PGAS_CHECK(amx_cand != nullptr);
        const FuncScheduleSpec *bf_spec = amx_cand->find_func(amx_bf_name);
        PGAS_CHECK(bf_spec != nullptr && !bf_spec->target_directives.empty() &&
                   bf_spec->target_directives[0].kind == TargetDirectiveKind::VNNISplitStorage &&
                   bf_spec->target_directives[0].int_value == 4);

        // JSON round-trip of `VNNISplitStorage` + `libHalide` `ExtractTileOperations` lowering!
        const ScheduleTree amx_rt = ScheduleTree::parse_json(amx_cand->to_json());
        auto [amx_lower_pipe, _1, _2] = build_int8_amx_gemm();
        amx_rt.apply_to_pipeline(amx_lower_pipe, amx_t);
        Module amx_mod =
            amx_lower_pipe.compile_to_module(amx_lower_pipe.infer_arguments(), "amx_test_mod", amx_t);
        bool saw_tile_matmul = false;
        bool saw_tile_store = false;
        for (const auto &fn : amx_mod.functions()) {
            Internal::visit_with(fn.body, [&](auto *self, const Internal::Call *op) {
                if (op->call_type == Internal::Call::Intrinsic && op->name == "tile_matmul") {
                    saw_tile_matmul = true;
                } else if (op->call_type == Internal::Call::Intrinsic && op->name == "tile_store") {
                    saw_tile_store = true;
                }
                self->visit_base(op);
            });
        }
        PGAS_CHECK(saw_tile_matmul && saw_tile_store);
    }

    // 2c. Third future-hardware proof point: ContractionMicroKernelTactic synthesizes a GPU
    //     `MemoryType::Tile` Apple Silicon `simdgroup_matrix` (`8x8x8` fp16 -> fp32) schedule on
    //     `arm-64-macos-metal`, lowers through `ExtractWMMAOperations` + `CodeGen_Metal_Dev`, and
    //     executes live on Apple Silicon Metal matching exact CPU reference GEMM!
    {
        Buffer<float16_t> mtl_A(32, 32, "mtl_mma_A");
        Buffer<float16_t> mtl_B(32, 32, "mtl_mma_B");
        for (int j = 0; j < 32; ++j) {
            for (int i = 0; i < 32; ++i) {
                mtl_A(i, j) = float16_t(static_cast<float>((i * 3 + j * 5) % 11 - 5) * 0.25f);
                mtl_B(i, j) = float16_t(static_cast<float>((i * 7 + j * 2) % 9 - 4) * 0.25f);
            }
        }
        auto build_mtl_gemm = [&]() {
            RDom rk(0, 32, "rk");
            Func prod("mtl_mma_prod"), out("mtl_mma_out");
            prod(x, y) = 0.0f;
            prod(x, y) += cast<float>(mtl_A(rk, y)) * cast<float>(mtl_B(x, rk));
            out(x, y) = prod(x, y);
            out.bound(x, 0, 32).bound(y, 0, 32);
            return std::make_pair(Pipeline(out), prod.name());
        };

        const Target mtl_t("arm-64-macos-metal");
        const HardwareProfile mtl_hw = HardwareProfile::probe_for_target(mtl_t, false);
        auto [mtl_pipe, mtl_prod_name] = build_mtl_gemm();
        FuncGraphInfo mtl_dag = analyze_func_graph(mtl_pipe, mtl_t, mtl_hw);
        const std::vector<ScheduleTree> mtl_pool =
            enumerate_subgraph_candidates(mtl_dag, TraceReport{}, 0, mtl_t, mtl_hw, 12, 1337);
        const ScheduleTree *mtl_tile_cand = nullptr;
        for (const ScheduleTree &c : mtl_pool) {
            if (const FuncScheduleSpec *ps = c.find_func(mtl_prod_name)) {
                if (ps->memory_type == MemoryType::Tile) {
                    mtl_tile_cand = &c;
                    break;
                }
            }
        }
        PGAS_CHECK(mtl_tile_cand != nullptr);

        auto [mtl_lower_pipe, _] = build_mtl_gemm();
        mtl_tile_cand->apply_to_pipeline(mtl_lower_pipe, mtl_t);
        Module mtl_mod = mtl_lower_pipe.compile_to_module(
            mtl_lower_pipe.infer_arguments(), "mtl_simdgroup_mod", mtl_t.with_feature(Target::NoRuntime));
        PGAS_CHECK(!mtl_mod.functions().empty());

        const Target host_mtl = get_host_target().with_feature(Target::Metal);
        if (host_mtl.arch == Target::ARM && can_host_jit_execute(host_mtl)) {
            auto [ref_pipe, _r] = build_mtl_gemm();
            Buffer<float> ref_out(32, 32);
            ref_pipe.realize(ref_out, get_host_target());

            auto [jit_pipe, _j] = build_mtl_gemm();
            mtl_tile_cand->apply_to_pipeline(jit_pipe, host_mtl);
            Buffer<float> gpu_out(32, 32);
            jit_pipe.realize(gpu_out, host_mtl);
            gpu_out.copy_to_host();
            for (int j = 0; j < 32; ++j) {
                for (int i = 0; i < 32; ++i) {
                    PGAS_CHECK(std::abs(gpu_out(i, j) - ref_out(i, j)) < 1e-3f);
                }
            }
        }
    }

    // 3. Custom user/research ScheduleTactic plugs into TacticRegistry without touching core passes.
    {
        class CustomPrefetchTactic final : public ScheduleTactic {
        public:
            std::string_view name() const override {
                return "CustomTestTactic";
            }
            void propose(const TacticalContext &ctx,
                         const ScheduleTree &base_tree,
                         std::vector<ScheduleMove> &out) const override {
                for (const FuncNode &fn : ctx.dag.nodes) {
                    if (fn.is_output && !fn.root_bounds.empty()) {
                        ScheduleTree c = base_tree;
                        StageScheduleSpec st{0};
                        st.splits.push_back(
                            {fn.root_bounds[0].var, "ct_xo", "ct_xi", 8, TailStrategy::GuardWithIf, false});
                        st.reorder_vars = {"ct_xi", "ct_xo", fn.root_bounds[1].var};
                        st.bindings = {{"ct_xi", LoopAnnotation::Vectorize, false},
                                       {fn.root_bounds[1].var, LoopAnnotation::Parallel, false}};
                        prim_tile_and_order_stage(c, ctx.dag, fn.topo_index, std::move(st));
                        out.push_back({std::string(name()), fn.name, std::move(c), -100.0});
                    }
                }
            }
        };

        ImageParam in(Float(32), 2, "ct_in");
        in.set_estimates({{0, 64}, {0, 64}});
        Func mid("ct_mid"), f("ct_f");
        mid(x, y) = in(clamp(x, 0, 63), clamp(y, 0, 63)) * 2.0f;
        f(x, y) = mid(x, y) + 1.0f;
        f.set_estimates({{0, 64}, {0, 64}});
        Pipeline p(f);
        const Target cpu_t("arm-64-macos");
        const HardwareProfile hw = HardwareProfile::probe_for_target(cpu_t, false);
        const HardwareModel hm = HardwareModel::from_profile(cpu_t, hw);
        FuncGraphInfo dag = analyze_func_graph(p, cpu_t, hw);
        ScheduleTree base = generate_baseline_schedule(dag, cpu_t, hw);

        TacticRegistry custom_reg;
        custom_reg.register_tactic(std::make_unique<CustomPrefetchTactic>());
        auto moves = custom_reg.propose_moves(TacticalContext{dag, nullptr, cpu_t, hm, TuningConfig{}}, base);
        PGAS_CHECK(moves.size() == 1 && moves[0].tactic_name == "CustomTestTactic");
    }

    return true;
}

bool test_memoized_group_evaluator() {
    Var x("x"), y("y");
    ImageParam in(Float(32), 2, "sp_in");
    in.set_estimates({{0, 256}, {0, 256}});
    Func g0("sp_g0"), g1("sp_g1"), g2("sp_g2"), out("sp_out");
    g0(x, y) = in(clamp(x, 0, 255), clamp(y, 0, 255)) * 1.25f + 0.5f;
    g1(x, y) = g0(x - 1, y) + 2.0f * g0(x, y) + g0(x + 1, y);
    g2(x, y) = g1(x, y - 1) + 2.0f * g1(x, y) + g1(x, y + 1);
    out(x, y) = g2(x - 1, y) + g2(x + 1, y);
    out.set_estimates({{0, 256}, {0, 256}});
    Pipeline pipe(out);

    const Target host_t = get_host_target();
    const HardwareProfile hw = HardwareProfile::probe_for_target(host_t);
    const HardwareModel hm = HardwareModel::from_profile(host_t, hw);
    FuncGraphInfo dag = analyze_func_graph(pipe, host_t, hw);

    // Build an all-root 4-group schedule, then mutate ONLY `g2 -> out` so groups `g0` and `g1`
    // remain identical and hit `MemoizedGroupEvaluator`'s pre-lowering group cache in O(1)!
    ScheduleTree all_root = generate_baseline_schedule(dag, host_t, hw);
    for (FuncScheduleSpec &fs : all_root.funcs) {
        if (fs.placement == PlacementKind::ComputeInline) {
            const FuncNode *fn = dag.find_node(fs.func_name);
            if (fn != nullptr && !fn->is_wrapper) {
                fs = build_safe_root_func_spec(*fn, nullptr, host_t, hw);
            }
        }
    }
    const auto groups_a = partition_into_groups(dag, all_root);
    PGAS_CHECK(groups_a.size() >= 3);

    Options opts;
    opts.sandbox_mode = SandboxMode::InProcess;
    opts.budget_sec = 10.0;
    MemoizedGroupEvaluator memo_eval(pipe, dag, host_t, hm, opts);

    BudgetTimer timer(10.0);
    int evals = 0;
    const auto res_a = memo_eval.evaluate_batch({all_root}, timer, 0.0, evals);
    PGAS_CHECK(res_a.size() == 1 && res_a[0].succeeded && res_a[0].estimated_ns > 0.0);
    PGAS_CHECK(memo_eval.cache_hits() == 0 && memo_eval.cache_misses() >= 3);

    ScheduleTree merged_last = all_root;
    const int g2_idx = dag.find_node(g2.name())->topo_index;
    PGAS_CHECK(prim_inline_func(merged_last, dag, g2_idx));
    apply_hardware_binding_and_legality(merged_last, dag, nullptr, host_t, hw);

    const auto res_b = memo_eval.evaluate_batch({merged_last}, timer, 0.0, evals);
    PGAS_CHECK(res_b.size() == 1 && res_b[0].succeeded && res_b[0].estimated_ns > 0.0);
    // Groups `g0` and `g1` were untouched and MUST hit the pre-lowering group cache!
    PGAS_CHECK(memo_eval.cache_hits() >= 2);

    EquivalenceResult eq = verify_numerical_equivalence(pipe, merged_last, dag, host_t, opts);
    PGAS_CHECK(eq.equivalent);

    // Verify measured DRAM bandwidth probe, HardwareProfile JSON round-trip, and CostModelParams decoupling.
    const double measured_dram = sustained_dram_bandwidth_gbps(host_t, 8ULL << 20);
    PGAS_CHECK(measured_dram > 5.0 && std::isfinite(measured_dram));
    HardwareProfile hw_with_dram = hw;
    hw_with_dram.memory_system.sustained_dram_bw_gbps = 128.0;
    hw_with_dram.memory_system.measured_dram_bw_gbps = 340.0;
    const HardwareProfile parsed_hw = HardwareProfile::parse_json(hw_with_dram.to_json());
    PGAS_CHECK(std::abs(parsed_hw.memory_system.measured_dram_bw_gbps - 340.0) < 1e-3);
    PGAS_CHECK(std::abs(parsed_hw.memory_system.sustained_dram_bw_gbps - 128.0) < 1e-3);
    const HardwareModel hm_dram = HardwareModel::from_profile(host_t, parsed_hw);
    PGAS_CHECK(std::abs(hm_dram.costs.dram_bw_bytes_per_ns - 340.0) < 1e-3);

    // Verify `graft_subgraph_schedules` is idempotent on cross-subgraph `SplitCone` `virtual_nodes`
    // (never duplicating `clone_in` entries when crossing two already-grafted composite trees).
    {
        Var x_h("x"), y_h("y");
        RDom r_h(0, 64, "r_h");
        ImageParam in_h(UInt(8), 3, "idemp_in");
        in_h.set_estimates({{0, 128}, {0, 128}, {0, 3}});
        Func Y_h("idemp_Y"), hrows("idemp_hrows"), out_h("idemp_out");
        Y_h(x_h, y_h) = cast<int32_t>(in_h(clamp(x_h, 0, 127), clamp(y_h, 0, 127), 0));
        hrows(x_h, y_h) = 0;
        hrows(clamp(Y_h(r_h, y_h), 0, 127), y_h) += 1;
        out_h(x_h, y_h) = Y_h(x_h, y_h) + hrows(clamp(x_h, 0, 127), y_h);
        out_h.set_estimates({{0, 128}, {0, 128}});
        Pipeline p_h(out_h);
        FuncGraphInfo fg_h = analyze_func_graph(p_h, host_t, hw);
        PGAS_CHECK(fg_h.subgraphs.size() >= 2);

        ScheduleTree comp = generate_baseline_schedule(fg_h, host_t, hw);
        const int y_idx = fg_h.find_node(Y_h.name())->topo_index;
        const int hr_idx = fg_h.find_node(hrows.name())->topo_index;
        const std::string hr_loop = comp.funcs[hr_idx].stages[0].reorder_vars.back();
        PGAS_CHECK(prim_split_clone_cone(comp, fg_h, y_idx, {hrows.name()}, hrows.name(), hr_loop,
                                         /*store_var=*/"", MemoryType::Stack, 8,
                                         /*hoist_storage=*/false));
        PGAS_CHECK(comp.funcs[y_idx].virtual_nodes.size() == 1);

        std::vector<ScheduleTree> per_sg(fg_h.subgraphs.size(), comp);
        ScheduleTree regrafted = graft_subgraph_schedules(fg_h, per_sg);
        PGAS_CHECK(regrafted.funcs[y_idx].virtual_nodes.size() == 1);
    }
    return true;
}

bool test_producer_box_queries_and_algebra_firewall() {
    Var x("x"), y("y"), k("k");
    ImageParam a(Float(32), 2, "bo_a"), b(Float(32), 2, "bo_b");
    a.set_estimates({{0, 64}, {0, 64}});
    b.set_estimates({{0, 64}, {0, 64}});

    Func mux_tbl("bo_mux"), blur("bo_blur"), out("bo_out");
    mux_tbl(x, y, k) = mux(k, {a(x, y), b(x, y)});
    blur(x, y) = mux_tbl(x - 1, y, 0) + mux_tbl(x, y, 1) + mux_tbl(x + 1, y, 0);
    out(x, y) = blur(x, y) * 0.5f;
    out.set_estimates({{0, 64}, {0, 64}});

    Pipeline p(out);
    const Target host_t = get_host_target();
    HardwareProfile hw = HardwareProfile::probe_for_target(host_t, /*allow_host_probe=*/false);
    FuncGraphInfo dag = analyze_func_graph(p, host_t, hw);

    const FuncNode *mux_n = dag.find_node(mux_tbl.name());
    const FuncNode *blur_n = dag.find_node(blur.name());
    const FuncNode *out_n = dag.find_node(out.name());
    PGAS_CHECK(mux_n != nullptr && blur_n != nullptr && out_n != nullptr);
    PGAS_CHECK(!mux_n->stages.empty() &&
               mux_n->stages[0].algebra.branch_folding.has_select_or_mux &&
               mux_n->stages[0].algebra.branch_folding.is_pure_select_mux_only);
    PGAS_CHECK(!blur_n->stages.empty() &&
               !blur_n->stages[0].algebra.branch_folding.is_pure_select_mux_only);

    bool matched = false;
    const std::vector<int64_t> direct_box =
        compute_direct_producer_box_extents(dag, *mux_n, *blur_n, {16, 8}, nullptr, &matched);
    PGAS_CHECK(matched && direct_box.size() == 3 && direct_box[0] == 18 && direct_box[1] == 8);
    const std::vector<int64_t> exact_box =
        compute_exact_producer_box_extents(dag, *mux_n, *out_n, {16, 8});
    PGAS_CHECK(exact_box.size() == 3 && exact_box[0] == 18 && exact_box[1] == 8);
    return true;
}

// Candidates a batch reaches after its budget runs out are reported as `budget_skipped`, so the
// search can tell them from candidates that ran and failed or timed out.
bool test_batch_budget_expiry_marks_budget_skipped() {
#ifdef _WIN32
    std::cout << "[SKIP] batch budget expiry: the stand-in exec_hook needs a POSIX shell\n";
    return true;
#else
    const Target host_t = get_host_target();
    const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t, /*allow_host_probe=*/false);
    Var x("x");
    Func f("budget_f");
    f(x) = x * 2;
    f.set_estimates({{0, 64}});
    Pipeline p(f);
    const FuncGraphInfo dag = analyze_func_graph(p, host_t, cpu_hw);
    const std::vector<ScheduleTree> candidates(3, generate_baseline_schedule(dag, host_t, cpu_hw));

    // The hook outlives the batch's minimum 0.5 s budget, so the first candidate uses it all up.
    Options opts;
    opts.exec_hook = "exec sleep 2 #";
    const std::vector<CandidateRunResult> results =
        evaluate_candidates_batch(p, candidates, dag, host_t, cpu_hw, opts,
                                  /*collect_profile_counters=*/false, /*total_timeout_sec=*/0.0);
    PGAS_CHECK(results.size() == 3);
    PGAS_CHECK(!results[0].budget_skipped && !results[0].succeeded);
    for (size_t i = 1; i < results.size(); ++i) {
        PGAS_CHECK(results[i].budget_skipped && results[i].timed_out && !results[i].succeeded);
        PGAS_CHECK(results[i].error_message == "Batch budget expired");
    }
    return true;
#endif
}

int main() {
    try {
        if (!test_sha256_and_json()) {
            return 1;
        }
        if (!test_specialization_int64_roundtrip()) {
            return 1;
        }
        if (!test_surrogate_model()) {
            return 1;
        }
        if (!test_partial_schedule_lifting()) {
            return 1;
        }
        if (!test_func_graph_tracer_grammar_pruner_and_cache()) {
            return 1;
        }
        if (!test_rvar_fusion_l2_segments_and_sparse_inline()) {
            return 1;
        }
        if (!test_nine_algebraic_invariants()) {
            return 1;
        }
        if (!test_extensions_1_to_5()) {
            return 1;
        }
        if (!test_five_universal_laws()) {
            return 1;
        }
        if (!test_super_handwritten_extensions_1_to_5()) {
            return 1;
        }
        if (!test_v2_five_modular_pillars()) {
            return 1;
        }
        if (!test_compile_throughput()) {
            return 1;
        }
        if (!test_bound_extents_cover_compute_site()) {
            return 1;
        }
        if (!test_gpu_upsample_octave_cap_and_multistage_parallel_guard()) {
            return 1;
        }
        if (!test_prefetch_root_only_isolated_helper_and_v1_json_rejection()) {
            return 1;
        }
        if (!test_direct_producer_box_tlb_and_items_1_to_4()) {
            return 1;
        }
        if (!test_analyzer_cache_and_tournament()) {
            return 1;
        }
        if (!test_gpu_scatter_inlining_and_tiling_rules()) {
            return 1;
        }
        if (!test_group_partition_and_gather_work()) {
            return 1;
        }
        if (!test_schedule_explainer()) {
            return 1;
        }
        if (!test_recompute_or_store()) {
            return 1;
        }
        if (!test_sequential_recurrence_ilp()) {
            return 1;
        }
        if (!test_macos_metal_profile_and_memory_limit()) {
            return 1;
        }
        if (!test_gpu_liveness_fusion_and_register_accum()) {
            return 1;
        }
        if (!test_m5_cpu_contraction_scatter_and_sme2()) {
            return 1;
        }
        if (!test_group_search_and_gpu_additivity()) {
            return 1;
        }
        if (!test_program_algebra_and_composition()) {
            return 1;
        }
        if (!test_hardware_model_and_target_directives()) {
            return 1;
        }
        if (!test_schedule_state_oracle()) {
            return 1;
        }
        if (!test_tactics_and_wmma_tile_lowering()) {
            return 1;
        }
        if (!test_memoized_group_evaluator()) {
            return 1;
        }
        if (!test_producer_box_queries_and_algebra_firewall()) {
            return 1;
        }
        if (!test_batch_budget_expiry_marks_budget_skipped()) {
            return 1;
        }
    } catch (const Halide::Error &e) {
        std::cerr << "Halide error: " << e.what() << std::endl;
        return 1;
    } catch (const std::exception &e) {
        std::cerr << "Unhandled exception: " << e.what() << std::endl;
        return 1;
    }
    std::cout << "Success!\n";
    return 0;
}
