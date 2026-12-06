#include "AnalyticalPruner.h"
#include "DAGAnalyzer.h"
#include "HardwareProfile.h"
#include "JsonParser.h"
#include "PGASOptions.h"
#include "PGASTuningConfig.h"
#include "RuleGenerator.h"
#include "RuleHelpers.h"
#include "RulePlacement.h"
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
        DAGInfo gpu_dag = analyze_dag(p, gpu_target, gpu_hw);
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
    DAGInfo dag_nlm = analyze_dag(p_nlm, target, hw);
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
    DAGInfo dag_sparse = analyze_dag(p_sparse, target, hw);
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
        DAGInfo d_dummy = analyze_dag(Pipeline(f_dummy), cpu_target, cpu_hw);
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

        // Invariant 8: Hardware-parametric `max_vector_load_bytes` & `target_supports_gpu_lanes`.
        Target cuda_t("x86-64-linux-cuda-cuda_capability_80");
        Target vk_t("x86-64-linux-vulkan");
        Target metal_arm_t("arm-64-macos-metal");
        Target metal_x86_t("x86-64-macos-metal");
        PGAS_CHECK(target_supports_gpu_lanes(cuda_t, gpu_hw));
        PGAS_CHECK(target_supports_gpu_lanes(metal_arm_t, gpu_hw));
        PGAS_CHECK(!target_supports_gpu_lanes(metal_x86_t, gpu_hw));
        PGAS_CHECK(!target_supports_gpu_lanes(vk_t, gpu_hw));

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
        DAGInfo dag_isp = analyze_dag(p_isp, cpu_target, cpu_hw);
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
        DAGInfo dag_comp = analyze_dag(p_comp, cpu_target, cpu_hw);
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
        DAGInfo dag_m = analyze_dag(p_multi, cpu_target, cpu_hw);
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
        apply_rule1_placement_and_storage(
            cand_m, dag_m, nullptr, full_sg, cpu_target, cpu_hw, ccfg, gcfg, GrammarTuningConfig{});
        const FuncScheduleSpec *sp_spec = cand_m.find_func("shared_pre");
        PGAS_CHECK(sp_spec != nullptr && !sp_spec->clone_in_specs.empty());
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
            DAGInfo dag_gemm = analyze_dag(p_gemm, gpu_t, gpu_hw);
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
                    if (fs.shared_stage_in.enabled &&
                        fs.shared_stage_in.memory_type == MemoryType::GPUShared &&
                        fs.shared_stage_in.vec_lanes >= 2) {
                        any_in_staged = true;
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
            DAGInfo dag_mat = analyze_dag(p_mat, gpu_t, gpu_hw);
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
        if (!test_rvar_fusion_l2_segments_and_sparse_inline()) {
            return 1;
        }
        if (!test_nine_algebraic_invariants()) {
            return 1;
        }
    } catch (const std::exception &e) {
        std::cerr << "Unhandled exception: " << e.what() << "\n";
        return 1;
    }
    std::cout << "Success!\n";
    return 0;
}
