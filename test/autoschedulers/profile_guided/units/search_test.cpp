// Unit tests for SearchDriver, ScheduleCache, SurrogateModel, and group evaluation/search.

#include "pgas_test_util.h"

#include "Candidates.h"
#include "DecisionLog.h"
#include "EquivalenceVerifier.h"
#include "FuncQueries.h"
#include "GroupEval.h"
#include "GroupExperiments.h"
#include "HardwareModel.h"
#include "Legality.h"
#include "Options.h"
#include "PrimitiveRewrites.h"
#include "ProxyTrace.h"
#include "Pruner.h"
#include "SandboxedRunner.h"
#include "ScheduleCache.h"
#include "ScheduleEmitter.h"
#include "SearchDriver.h"
#include "SearchPipeline.h"
#include "SurrogateModel.h"
#include "TuningConfig.h"

namespace {

PGAS_TEST(surrogate_model_fits_and_ranks) {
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

PGAS_TEST(pyramid_lut_pipeline_trace_grammar_pruner_and_cache) {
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
    const FuncNode *up_node = dag.find_node(up.name());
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

// `ScheduleCache` persistence/corrupt-file tolerance, `Options::canonical_cache_string()`,
// and `effective_compile_workers` CPU vs. GPU scaling.
PGAS_TEST(schedule_cache_persistence_and_corrupt_file_tolerance) {
    const Target host_t = get_host_target();
    const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t);
    Var x("x"), y("y");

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
    return true;
}

// `SearchDriver`: `run_search` (in-process search + budget_sec=0
// fallback) and `verify_numerical_equivalence` pass/fail detection.
PGAS_TEST(search_driver_runs_in_process_search) {
    const Target host_t = get_host_target();
    const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t);
    Var x("x"), y("y");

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
    return true;
}

// End-to-end group search run + `measure_group_profile_metrics` attribution.
PGAS_TEST(group_search_run_and_profile_attribution) {
    const Target host_t = get_host_target();
    const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t);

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
    return true;
}

// GPU `run_group_additivity_experiment` (`promote_to_root` on Metal GPU).
PGAS_TEST(gpu_group_additivity_experiment) {
#ifdef __APPLE__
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
#endif
    return true;
}

PGAS_TEST(memoized_group_evaluator_reuses_untouched_groups) {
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
    return true;
}

}  // namespace
