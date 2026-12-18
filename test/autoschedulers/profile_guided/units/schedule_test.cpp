// Unit tests for ScheduleTree JSON, ScheduleEmitter round trips, and lowering of virtual nodes and tails.

#include "pgas_test_util.h"

#include "Config.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Model.h"
#include "runner/Bindings.h"
#include "runner/Runner.h"
#include "schedule/Emitter.h"
#include "schedule/Explainer.h"
#include "schedule/Guards.h"
#include "search/Diagnostics.h"
#include "synthesis/Candidates.h"
#include "synthesis/Legalize.h"
#include "util/BudgetTimer.h"
#include "util/Json.h"

namespace {

PGAS_TEST(specialization_bounds_survive_json) {
    // `GuardAtom` bounds are int64 estimates; every emitted value must parse back.
    ScheduleTree tree;
    FuncScheduleSpec fs;
    fs.func_name = "f";
    fs.add_baseline_guard(GuardAtom::output_dim_eq(0, -(int64_t{1} << 40), int64_t{3} << 33));
    fs.add_baseline_guard(GuardAtom::output_dim_eq(1, -2000000, 7));
    tree.funcs.push_back(fs);
    const std::string json_text = tree.to_json();
    PGAS_CHECK(json_text.find("\"specializations\":") == std::string::npos);
    PGAS_CHECK(json_text.find("\"param_guards\":") == std::string::npos);
    ScheduleTree rt = ScheduleTree::parse_json(json_text);
    PGAS_CHECK(rt.funcs.size() == 1 && rt.funcs[0].stage_specializations.size() == 1);
    const auto &guards = rt.funcs[0].stage_specializations[0].guards;
    PGAS_CHECK(guards.size() == 2);
    PGAS_CHECK(guards[0].min_val == -(int64_t{1} << 40));
    PGAS_CHECK(guards[0].value == (int64_t{3} << 33));
    PGAS_CHECK(guards[1].min_val == -2000000);
    PGAS_CHECK(rt.structural_hash() == tree.structural_hash());
    return true;
}

// Config & ScheduleTree JSON / C++ Emitter round-trip for new Extension 1-5 fields.
PGAS_TEST(extension_fields_roundtrip_through_json_and_emitter) {
    TuningConfig cfg;
    cfg.func_graph.max_phase_lcm_period = 8;
    cfg.func_graph.sublinear_probe_max_growth_ratio = 1.75;
    cfg.grammar.enable_reuse_matrix_axis = false;
    cfg.grammar.enable_two_level_in_staging = false;
    cfg.grammar.enable_narrow_simd_widening = false;
    cfg.grammar.enable_cpu_async = false;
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
    PGAS_CHECK(!rt.grammar.enable_gpu_shared_async);
    PGAS_CHECK(rt.grammar.cpu_prefetch_offset == 3);
    PGAS_CHECK(rt.grammar.gpu_max_registers_candidates.size() == 3 &&
               rt.grammar.gpu_max_registers_candidates[1] == 64);
    PGAS_CHECK(rt.search.parallel_compile_workers == 6);
    PGAS_CHECK(!rt.search.enable_isolated_subgraph_eval);
    PGAS_CHECK(rt.search.isolated_subgraph_min_func_graph_nodes == 32);
    return true;
}

// Verify `CloneInSpec::anchor_func` lowers cleanly across an intermediate `ComputeInline` caller.
PGAS_TEST(clone_in_anchor_lowers_across_inlined_caller) {
    Target host_t = get_host_target();
    HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t, /*allow_host_probe=*/true);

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
    ScheduleTree tree = safe_root_schedule(dag, host_t, cpu_hw);
    FuncScheduleSpec *mid_s = pgas_test::find_func_named(tree, "clone_inl_mid");
    FuncScheduleSpec *c1_s = pgas_test::find_func_named(tree, "clone_c1");
    FuncScheduleSpec *sp_s = pgas_test::find_func_named(tree, "clone_shared_p");
    PGAS_CHECK(mid_s && c1_s && sp_s && !c1_s->stages.empty());
    mid_s->placement = PlacementKind::ComputeInline;
    mid_s->stages.clear();
    StagingSpec ci;
    ci.kind = StagingKind::SplitCone;
    ci.consumer_funcs.push_back(mid_s->func_name);
    ci.anchor_func = c1_s->func_name;
    ci.compute_at_var = c1_s->stages[0].reorder_vars.back();
    ci.vec_lanes = 8;
    sp_s->stagings.push_back(std::move(ci));
    sp_s->placement = PlacementKind::ComputeInline;
    sp_s->stages.clear();

    legalize_schedule(tree, dag, nullptr, host_t, cpu_hw);
    PGAS_CHECK(sp_s->placement == PlacementKind::ComputeInline && sp_s->stagings.size() == 1);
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
    return true;
}

// Module 1 (`VirtualNodes` `SelfWrapRoot` privatized scatter histogram + JSON/C++ round-trip) &
// Module 5 (`GuardSynthesizer` conjunctive scalar + buffer-dim + stride collapse).
PGAS_TEST(self_wrap_scatter_histogram_virtual_node_roundtrip) {
    const Target host_t = get_host_target();
    const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t);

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
    GrammarConfig guard_cfg;
    guard_cfg.specialize_estimate_equality = true;
    synthesize_fast_path_guards(tree, dag, guard_cfg);
    const FuncScheduleSpec *out_sp = tree.find_func(p.outputs()[0].name());
    PGAS_CHECK(out_sp != nullptr && out_sp->total_guard_atoms() > 0);

    bool saw_scalar_eq = false;
    bool saw_stride_eq = false;
    for (const StageSpecialization &ss : out_sp->stage_specializations) {
        for (const GuardAtom &ga : ss.guards) {
            if (ga.kind == GuardKind::ScalarEq && ga.param_name == "gs_krad" && ga.value == 4) {
                saw_scalar_eq = true;
            }
            if (ga.kind == GuardKind::StrideEq && ga.param_name == "gs_dw" &&
                ga.dim_index == 1 && ga.value == 1) {
                saw_stride_eq = true;
            }
        }
    }
    PGAS_CHECK(saw_scalar_eq && saw_stride_eq);

    // Verify JSON serialization + deserialization preserves `stage_specializations` and `stagings`.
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
    return true;
}

// Over-computing a Func that reads the input only through a boundary condition cannot widen the
// input region, so it may RoundUp; outputs and raw-input readers may not.
PGAS_TEST(round_up_tails_only_on_safe_funcs) {
    const Target host_t = get_host_target();
    const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t);
    Var x("x"), y("y");
    ImageParam in(Float(32), 2, "ct_in");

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
    return true;
}

PGAS_TEST(bound_extents_cover_compute_site) {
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
        ScheduleTree tree = safe_root_schedule(dag, host_t, cpu_hw);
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

        legalize_schedule(tree, dag, nullptr, host_t, cpu_hw);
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

// v1 JSON (`shared_stage_in` + `clone_in`) is rejected with a clear error rather than
// silently loading without its virtual nodes. Without exceptions the error aborts instead.
PGAS_TEST(v1_schedule_json_is_rejected) {
    if (!Halide::exceptions_enabled()) {
        std::cout << "Skipping v1 JSON rejection: Halide was built without exceptions\n";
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

// v3 JSON kept the SME var and register cap in their own fields; loading moves them into
// `target_directives` with the precedence the v3 reader gave them.
PGAS_TEST(v3_schedule_json_moves_legacy_fields_into_directives) {
    const std::string v3_json = R"({
  "format": "halide_pgas_schedule_tree",
  "version": 3,
  "funcs": [
    { "func_index": 0, "func_name": "a", "gpu_max_registers": 96,
      "stages": [ { "stage_index": 0, "sme_streaming_var": "y",
                    "target_directives": [ { "kind": "SMEStreaming", "var_name": "x", "int_value": 512 } ] } ] },
    { "func_index": 1, "func_name": "b", "gpu_max_registers": 96,
      "target_directives": [ { "kind": "CUDAMaxRegisters", "var_name": "", "int_value": 48 } ] }
  ]
})";
    const ScheduleTree tree = ScheduleTree::parse_json(v3_json);
    PGAS_CHECK(tree.funcs.size() == 2);
    PGAS_CHECK(tree.funcs[0].max_registers() == 96);
    PGAS_CHECK(tree.funcs[0].stages.size() == 1 && tree.funcs[0].stages[0].sme_streaming_var() == "y");
    PGAS_CHECK(tree.funcs[0].stages[0].target_directives.size() == 1);
    PGAS_CHECK(tree.funcs[1].max_registers() == 48 && tree.funcs[1].target_directives.size() == 1);

    const ScheduleTree rt = ScheduleTree::parse_json(tree.to_json());
    PGAS_CHECK(rt.structural_hash() == tree.structural_hash());
    return true;
}

// `SelfWrapRoot` scatter parameters live in dedicated `scatter_dim` / `scatter_x_tile` fields
// so distinct scatter layouts hash distinctly and survive JSON round-tripping.
PGAS_TEST(self_wrap_root_scatter_fields_hash_and_roundtrip) {
    auto make_tree = [](int scatter_dim, int scatter_x_tile) {
        ScheduleTree t;
        FuncScheduleSpec f;
        f.func_index = 0;
        f.func_name = "hist";
        f.placement = PlacementKind::ComputeRoot;
        StagingSpec vn;
        vn.kind = StagingKind::SelfWrapRoot;
        vn.memory_type = MemoryType::GPUShared;
        vn.bx = 16;
        vn.scatter_dim = scatter_dim;
        vn.scatter_x_tile = scatter_x_tile;
        f.stagings.push_back(vn);
        t.funcs.push_back(f);
        return t;
    };
    const ScheduleTree a = make_tree(2, 8);
    const ScheduleTree b = make_tree(2, 16);
    const ScheduleTree c = make_tree(3, 8);
    PGAS_CHECK(a.structural_hash() != b.structural_hash());
    PGAS_CHECK(a.structural_hash() != c.structural_hash());

    const ScheduleTree rt = ScheduleTree::parse_json(b.to_json());
    PGAS_CHECK(rt.structural_hash() == b.structural_hash());
    PGAS_CHECK(rt.funcs.size() == 1 && rt.funcs[0].stagings.size() == 1);
    PGAS_CHECK(rt.funcs[0].stagings[0].scatter_dim == 2);
    PGAS_CHECK(rt.funcs[0].stagings[0].scatter_x_tile == 16);
    return true;
}

// ARM `SME2` (`arm-64-macos-sme2-sme_svl512`): candidate generation, JSON/source/lift round-trip,
// explainer note, and legality stripping on non-SME2 or inner-parallel stages.
PGAS_TEST(sme2_candidates_roundtrip_json_source_and_lift) {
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
        if (os && !os->stages.empty() && !os->stages[0].sme_streaming_var().empty()) {
            sme_cand = &cand;
            break;
        }
    }
    PGAS_CHECK(sme_cand != nullptr);

    // Verify 16-lane SVL512 float32 vectorization, JSON round-trip, C++ source emission, and explainer.
    ScheduleTree parsed = ScheduleTree::parse_json(sme_cand->to_json());
    PGAS_CHECK(parsed.structural_hash() == sme_cand->structural_hash());
    const FuncScheduleSpec *pos = parsed.find_func(out_s.name());
    PGAS_CHECK(pos != nullptr && !pos->stages.empty() && !pos->stages[0].sme_streaming_var().empty());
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
               los->stages[0].sme_streaming_var() == pos->stages[0].sme_streaming_var());

    // Verify `Legality` strips `sme_streaming_var` when target lacks `Target::SME2`.
    ScheduleTree non_sme = parsed;
    legalize_schedule(non_sme, fg, nullptr, arm_neon, m5_hw, TuningConfig{});
    PGAS_CHECK(non_sme.find_func(out_s.name())->stages[0].sme_streaming_var().empty());
    return true;
}

// `ScheduleTree::apply_to_pipeline(..., &exec_log)` records the live Pipeline's executed ops and
// resolved hoist/RVar mappings, and `emit_schedule_source(..., &exec_log)` uses them verbatim.
PGAS_TEST(schedule_execution_log_records_live_lowering_for_emitter) {
    const Target host_t = get_host_target();
    const HardwareProfile hw = HardwareProfile::probe_for_target(host_t, /*allow_host_probe=*/false);
    Var x("x"), y("y");
    ImageParam in(Float(32), 2, "elog_in");
    in.set_estimates({{0, 128}, {0, 128}});
    Func prod("elog_prod"), out("elog_out");
    prod(x, y) = in(clamp(x, 0, 127), clamp(y, 0, 127)) + 1.0f;
    out(x, y) = prod(x, y) * 2.0f;
    out.set_estimates({{0, 128}, {0, 128}});
    Pipeline pipe(out);
    FuncGraphInfo dag = analyze_func_graph(pipe, host_t, hw);

    ScheduleTree tree = safe_root_schedule(dag, host_t, hw);
    FuncScheduleSpec *ps = tree.find_func(prod.name());
    FuncScheduleSpec *os = tree.find_func(out.name());
    PGAS_CHECK(ps && os);
    StageScheduleSpec ost;
    ost.stage_index = 0;
    ost.splits.push_back({"y", "yo", "yi", 16, TailStrategy::GuardWithIf, false});
    ost.splits.push_back({"x", "xo", "xi", 8, TailStrategy::GuardWithIf, false});
    ost.reorder_vars = {"xi", "xo", "yi", "yo"};
    ost.bindings = {{"xi", LoopAnnotation::Vectorize, false},
                    {"yo", LoopAnnotation::Parallel, false}};
    os->stages = {ost};
    ps->placement = PlacementKind::ComputeAt;
    ps->compute_at_func = out.name();
    ps->compute_at_var = "yi";
    ps->hoist_storage = true;

    ScheduleExecutionLog exec_log;
    tree.apply_to_pipeline(pipe, host_t, &exec_log);
    PGAS_CHECK(!exec_log.ops.empty());
    auto hit = exec_log.resolved_hoist_vars.find({out.name(), "yi"});
    PGAS_CHECK(hit != exec_log.resolved_hoist_vars.end() && hit->second == "yo");

    const std::string src = emit_schedule_source(tree, dag, host_t, "// exec_log", &exec_log);
    PGAS_CHECK(contains(src, ".compute_at("));
    PGAS_CHECK(contains(src, ".hoist_storage("));
    return true;
}

PGAS_TEST(specialize_policy_opt_in_and_user_branches_preserved) {
    const Target host_t = get_host_target();
    const HardwareProfile hw = HardwareProfile::probe_for_target(host_t, /*allow_host_probe=*/false);

    // 1. Default policy emits size-generalizing modulus guards (`% 16 == 0`) without exact
    //    estimate-equality guards (`ScalarEq` / `BufferDimEq`); opt-in enables both.
    {
        Var x("x"), y("y");
        Param<int> radius("sp_radius");
        radius.set_estimate(5);
        ImageParam in(Float(32), 3, "sp_in");
        in.set_estimates({{0, 64}, {0, 64}, {0, 64}});
        ImageParam filt(Float(32), 1, "sp_filt");
        filt.set_estimates({{0, 7}});
        RDom r(0, in.dim(2).extent(), 0, filt.dim(0).extent(), "sp_r");
        Func out("sp_out");
        out(x, y) = 0.0f;
        out(x, y) += in(x, y, r.x) * filt(r.y) * cast<float>(x / max(1, radius));
        out.set_estimates({{0, 64}, {0, 64}});
        Pipeline pipe(out);

        FuncGraphInfo dag = analyze_func_graph(pipe, host_t, hw);
        ScheduleTree base = safe_root_schedule(dag, host_t, hw);

        GrammarConfig def_cfg;
        PGAS_CHECK(!def_cfg.specialize_estimate_equality);
        ScheduleTree guarded_def = base;
        synthesize_fast_path_guards(guarded_def, dag, def_cfg);
        const FuncScheduleSpec *os_def = guarded_def.find_func(out.name());
        PGAS_CHECK(os_def != nullptr);
        bool def_has_mod = false;
        bool def_has_eq = false;
        for (const StageSpecialization &ss : os_def->stage_specializations) {
            for (const GuardAtom &ga : ss.guards) {
                if (ga.kind == GuardKind::DimModulus) {
                    def_has_mod = true;
                }
                if (ga.kind == GuardKind::ScalarEq || ga.kind == GuardKind::ScalarLe ||
                    ga.kind == GuardKind::DimEq) {
                    def_has_eq = true;
                }
            }
        }
        PGAS_CHECK(def_has_mod);
        PGAS_CHECK(!def_has_eq);

        AutoschedulerParams ap("ProfileGuided", {{"specialize_estimate_equality", "1"}});
        Options opt = Options::parse(ap);
        PGAS_CHECK(opt.tuning.grammar.specialize_estimate_equality);
        ScheduleTree guarded_opt = base;
        synthesize_fast_path_guards(guarded_opt, dag, opt.tuning.grammar);
        const FuncScheduleSpec *os_opt = guarded_opt.find_func(out.name());
        PGAS_CHECK(os_opt != nullptr);
        bool opt_has_scalar_eq = false;
        bool opt_has_buf_dim_eq = false;
        for (const StageSpecialization &ss : os_opt->stage_specializations) {
            for (const GuardAtom &ga : ss.guards) {
                if (ga.kind == GuardKind::ScalarEq) {
                    opt_has_scalar_eq = true;
                }
                if (ga.kind == GuardKind::DimEq && !ga.param_name.empty()) {
                    opt_has_buf_dim_eq = true;
                }
            }
        }
        PGAS_CHECK(opt_has_scalar_eq && opt_has_buf_dim_eq);
    }

    // 2. User-authored `.specialize(cond)` and `.specialize_fail(msg)` survive reset/clone,
    //    prevent PGAS from stacking auto guards on top, adapt interleaved strides, and execute cleanly.
    {
        Var x("x"), y("y"), c("c");
        ImageParam in(Float(32), 3, "usp_in");
        in.dim(0).set_stride(Expr());
        in.set_estimates({{0, 64}, {0, 32}, {0, 4}});
        Func mid("usp_mid"), out("usp_out");
        mid(x, y, c) = in(x, y, c) * 2.0f;
        out(x, y, c) = mid(x, y, c) + 1.0f;
        out.output_buffer().dim(0).set_stride(Expr());
        out.set_estimates({{0, 64}, {0, 32}, {0, 4}});

        out.specialize(in.dim(2).stride() == 1 && out.output_buffer().dim(2).stride() == 1 &&
                       out.output_buffer().dim(2).extent() == 4);
        out.specialize(in.dim(0).stride() == 1 && out.output_buffer().dim(0).stride() == 1);
        out.specialize_fail("unsupported layout");

        Pipeline orig_pipe(out);
        FuncGraphInfo dag = analyze_func_graph(orig_pipe, host_t, hw);
        const FuncNode *on = dag.find_node(out.name());
        PGAS_CHECK(on != nullptr && on->has_user_specializations);

        Pipeline cloned = clone_unscheduled_pipeline(orig_pipe);
        Func cloned_out = cloned.outputs()[0];
        PGAS_CHECK(cloned_out.function().definition().specializations().size() == 3);
        PGAS_CHECK(cloned_out.function().definition().specializations()[2].failure_message ==
                   "unsupported layout");

        ScheduleTree tree = safe_root_schedule(dag, host_t, hw);
        FuncScheduleSpec *os = tree.find_func(out.name());
        PGAS_CHECK(os != nullptr && os->stage_specializations.empty());
        GrammarConfig opt_cfg;
        opt_cfg.specialize_estimate_equality = true;
        synthesize_fast_path_guards(tree, dag, opt_cfg);
        PGAS_CHECK(os->stage_specializations.empty());

        StageScheduleSpec planar_st;
        planar_st.stage_index = 0;
        planar_st.splits.push_back({"x", "pg_xo", "pg_xi", 8, TailStrategy::GuardWithIf, false});
        planar_st.reorder_vars = {"pg_xi", "pg_xo", "y", "c"};
        planar_st.bindings = {{"pg_xi", LoopAnnotation::Vectorize, false},
                              {"y", LoopAnnotation::Parallel, false}};
        os->stages = {planar_st};

        tree.apply_to_pipeline(cloned, host_t);
        const auto &specs = cloned_out.function().definition().specializations();
        PGAS_CHECK(specs.size() == 3);
        PGAS_CHECK(specs[0].definition.schedule().touched());
        PGAS_CHECK(specs[1].definition.schedule().touched());
        PGAS_CHECK(specs[2].failure_message == "unsupported layout");
        // Interleaved branch (`stride.2 == 1 && extent.2 == 4`) puts `c` innermost and unrolled,
        // while the planar branch keeps `pg_xi` innermost and vectorized.
        const auto &interleaved_dims = specs[0].definition.schedule().dims();
        PGAS_CHECK(!interleaved_dims.empty() && interleaved_dims[0].var == "c" &&
                   interleaved_dims[0].for_type == Halide::Internal::ForType::Unrolled);
        const auto &planar_dims = specs[1].definition.schedule().dims();
        PGAS_CHECK(!planar_dims.empty() && planar_dims[0].var.find("pg_xi") != std::string::npos &&
                   planar_dims[0].for_type == Halide::Internal::ForType::Vectorized);

        // Execute both interleaved and planar buffers through the scheduled pipeline.
        Buffer<float> in_planar(64, 32, 4);
        in_planar.fill(3.0f);
        Buffer<float> out_planar(64, 32, 4);
        in.set(in_planar);
        cloned.realize(out_planar, host_t);
        PGAS_CHECK(std::abs(out_planar(10, 5, 2) - 7.0f) < 1e-5f);

        Buffer<float> in_interleaved = Buffer<float>::make_interleaved(64, 32, 4);
        in_interleaved.fill(4.0f);
        Buffer<float> out_interleaved = Buffer<float>::make_interleaved(64, 32, 4);
        in.set(in_interleaved);
        cloned.realize(out_interleaved, host_t);
        PGAS_CHECK(std::abs(out_interleaved(10, 5, 2) - 9.0f) < 1e-5f);
    }
    return true;
}

PGAS_TEST(polymorphic_envelope_ir_json_and_multiregime_execution) {
    const Target host_t = get_host_target();
    HardwareProfile hw = HardwareProfile::probe_for_target(host_t, /*allow_host_probe=*/true);
    hw.core_topology.performance_cores = (std::max)(4, hw.core_topology.performance_cores);
    const TuningConfig tuning;
    const HardwareModel hm = HardwareModel::from_profile(host_t, hw, tuning);

    // 1. JSON, C++ emitter, and `lift_from_pipeline` round-trip for `WorkGatedParallel`,
    //    `LoopBinding::partition`, `BoundExtentSpec::storage_only`, and `StageSpecialization`.
    {
        Var x("x"), y("y");
        ImageParam ir_in(Float(32), 2, "pe_ir_in");
        ir_in.set_estimates({{0, 64}, {0, 64}});
        Func mid("pe_ir_mid"), out("pe_ir_out");
        mid(x, y) = ir_in(clamp(x, 0, 63), clamp(y, 0, 63)) * 1.5f;
        out(x, y) = mid(x, y) + 2.0f;
        out.set_estimates({{0, 64}, {0, 64}});
        Pipeline ir_pipe(out);

        FuncGraphInfo ir_dag = analyze_func_graph(ir_pipe, host_t, hw);
        ScheduleTree ir_tree = safe_root_schedule(ir_dag, host_t, hw);
        FuncScheduleSpec *ms = ir_tree.find_func(mid.name());
        FuncScheduleSpec *os = ir_tree.find_func(out.name());
        PGAS_CHECK(ms != nullptr && os != nullptr);

        ms->placement = PlacementKind::ComputeRoot;
        ms->bound_extents = {BoundExtentSpec{"x", 64, /*storage_only=*/true}};
        StageScheduleSpec mid_st;
        mid_st.stage_index = 0;
        mid_st.reorder_vars = {"x", "y"};
        mid_st.bindings = {
            LoopBinding{"x", LoopAnnotation::Serial, false, Partition::Always},
            LoopBinding{"y", LoopAnnotation::Serial, false, Partition::Never},
        };
        ms->stages = {mid_st};

        StageScheduleSpec out_st;
        out_st.stage_index = 0;
        out_st.splits = {
            SplitDirective{"x", "pg_xo", "pg_xi", 4, TailStrategy::GuardWithIf, false},
            SplitDirective{"y", "pg_yo", "pg_yi", 8, TailStrategy::GuardWithIf, false,
                           SymbolicSplitKind::WorkGatedParallel, 4096, 0},
        };
        out_st.reorder_vars = {"pg_xi", "pg_xo", "pg_yi", "pg_yo"};
        out_st.bindings = {
            LoopBinding{"pg_xi", LoopAnnotation::Vectorize, false, Partition::Auto},
            LoopBinding{"pg_yi", LoopAnnotation::Serial, false, Partition::Never},
            LoopBinding{"pg_yo", LoopAnnotation::Parallel, false, Partition::Always},
        };
        os->stages = {out_st};

        StageScheduleSpec fast_st = out_st;
        fast_st.splits[0].tail = TailStrategy::ShiftInwards;
        StageSpecialization spec_branch;
        spec_branch.stage_index = 0;
        spec_branch.guards = {
            GuardAtom{GuardKind::DimAtLeast, "", 0, 0, 16},
            GuardAtom{GuardKind::StrideEq, "", 0, 0, 1},
        };
        spec_branch.stage_override = fast_st;
        os->stage_specializations = {spec_branch};

        const ScheduleTree rt = ScheduleTree::parse_json(ir_tree.to_json());
        PGAS_CHECK(rt.structural_hash() == ir_tree.structural_hash());
        const FuncScheduleSpec *rt_ms = rt.find_func(mid.name());
        const FuncScheduleSpec *rt_os = rt.find_func(out.name());
        PGAS_CHECK(rt_ms != nullptr && rt_os != nullptr);
        PGAS_CHECK(rt_ms->bound_extents.size() == 1 && rt_ms->bound_extents[0].storage_only &&
                   rt_ms->bound_extents[0].extent == 64);
        PGAS_CHECK(rt_ms->stages.size() == 1 && rt_ms->stages[0].bindings.size() == 2 &&
                   rt_ms->stages[0].bindings[0].partition == Partition::Always &&
                   rt_ms->stages[0].bindings[1].partition == Partition::Never);
        PGAS_CHECK(rt_os->stages.size() == 1 && rt_os->stages[0].splits.size() == 2 &&
                   rt_os->stages[0].splits[1].symbolic_kind == SymbolicSplitKind::WorkGatedParallel &&
                   rt_os->stages[0].splits[1].min_work_units == 4096);
        PGAS_CHECK(rt_os->stage_specializations.size() == 1 &&
                   rt_os->stage_specializations[0].guards.size() == 2 &&
                   rt_os->stage_specializations[0].stage_override.has_value());

        const std::string cpp = emit_schedule_source(rt, ir_dag, host_t);
        PGAS_CHECK(contains(cpp, ".bound_storage("));
        PGAS_CHECK(contains(cpp, "::Halide::Partition::Always"));
        PGAS_CHECK(contains(cpp, "::Halide::Partition::Never"));
        PGAS_CHECK(contains(cpp, "::Halide::select("));
        PGAS_CHECK(contains(cpp, ".specialize("));

        rt.apply_to_pipeline(ir_pipe, host_t);
        FuncGraphInfo lifted_dag = analyze_func_graph(ir_pipe, host_t, hw);
        const FuncNode *lifted_out_n = lifted_dag.find_node(out.name());
        PGAS_CHECK(lifted_out_n != nullptr && lifted_out_n->has_user_specializations);
        const ScheduleTree lifted = ScheduleTree::lift_from_pipeline(lifted_dag);
        const FuncScheduleSpec *lf_ms = lifted.find_func(mid.name());
        const FuncScheduleSpec *lf_os = lifted.find_func(out.name());
        PGAS_CHECK(lf_ms != nullptr && lf_os != nullptr);
        PGAS_CHECK(lf_ms->bound_extents.size() == 1 && lf_ms->bound_extents[0].storage_only &&
                   lf_ms->bound_extents[0].extent == 64);
        bool saw_always = false;
        bool saw_never = false;
        for (const LoopBinding &lb : lf_ms->stages[0].bindings) {
            if (lb.partition == Partition::Always) saw_always = true;
            if (lb.partition == Partition::Never) saw_never = true;
        }
        PGAS_CHECK(saw_always && saw_never);
        PGAS_CHECK(!lf_os->stages.empty() && lf_os->stages[0].splits.size() == 2 &&
                   lf_os->has_lock(ScheduleLock::SplitFactors));
    }

    // 2. Polymorphic 3D `W x H x C` envelope synthesis, confirmation, and multi-regime execution.
    {
        Var x("x"), y("y"), c("c");
        ImageParam in(Float(32), 3, "poly_in");
        in.dim(0).set_stride(Expr());
        in.set_estimates({{0, 128}, {0, 96}, {0, 3}});
        Func out("poly_out");
        out(x, y, c) = in(clamp(x, 0, in.dim(0).extent() - 1),
                          clamp(y, 0, in.dim(1).extent() - 1),
                          c) *
                           2.0f +
                       1.0f;
        out.output_buffer().dim(0).set_stride(Expr());
        out.set_estimates({{0, 128}, {0, 96}, {0, 3}});
        Pipeline pipe(out);

        FuncGraphInfo dag = analyze_func_graph(pipe, host_t, hw, tuning);
        ScheduleTree tree = generate_baseline_schedule(dag, host_t, hw, tuning);
        synthesize_polymorphic_envelope(tree, dag, host_t, hm, tuning);

        const FuncScheduleSpec *os = tree.find_func(out.name());
        PGAS_CHECK(os != nullptr);

        auto stage_has_work_gated_parallel = [](const StageScheduleSpec &st) {
            std::set<std::string> par_vars;
            for (const LoopBinding &lb : st.bindings) {
                if (lb.annotation == LoopAnnotation::Parallel) {
                    par_vars.insert(lb.var);
                }
            }
            for (const SplitDirective &sp : st.splits) {
                if (sp.symbolic_kind == SymbolicSplitKind::WorkGatedParallel &&
                    sp.min_work_units > 0 && par_vars.count(sp.outer_var) > 0) {
                    return true;
                }
            }
            return false;
        };

        bool saw_work_gated = false;
        for (const StageScheduleSpec &st : os->stages) {
            if (stage_has_work_gated_parallel(st)) {
                saw_work_gated = true;
            }
        }
        bool saw_planar_branch = false;
        bool saw_hwc_branch = false;
        for (const StageSpecialization &sp : os->stage_specializations) {
            if (!sp.stage_override.has_value()) {
                continue;
            }
            if (stage_has_work_gated_parallel(*sp.stage_override)) {
                saw_work_gated = true;
            }
            bool stride0_eq_1 = false;
            bool stride2_eq_1 = false;
            bool stride0_eq_3 = false;
            for (const GuardAtom &g : sp.guards) {
                if (g.param_name.empty() && g.kind == GuardKind::StrideEq) {
                    if (g.dim_index == 0 && g.value == 1) stride0_eq_1 = true;
                    if (g.dim_index == 2 && g.value == 1) stride2_eq_1 = true;
                    if (g.dim_index == 0 && g.value == 3) stride0_eq_3 = true;
                }
            }
            if (stride0_eq_1) saw_planar_branch = true;
            if (stride2_eq_1 && stride0_eq_3) saw_hwc_branch = true;
        }
        PGAS_CHECK(saw_work_gated);
        PGAS_CHECK(saw_planar_branch && saw_hwc_branch);

        const std::string poly_cpp = emit_schedule_source(tree, dag, host_t);
        PGAS_CHECK(contains(poly_cpp, ".specialize("));
        PGAS_CHECK(contains(poly_cpp, "::Halide::select("));

        PGAS_CHECK(confirm_polymorphic_schedule_regimes(pipe, dag, tree, host_t, Options{}));

        tree.apply_to_pipeline(pipe, host_t);
        auto check_regime = [&](Buffer<float> in_buf, Buffer<float> out_buf) -> bool {
            for (int c_i = 0; c_i < in_buf.dim(2).extent(); ++c_i) {
                for (int y_i = 0; y_i < in_buf.dim(1).extent(); ++y_i) {
                    for (int x_i = 0; x_i < in_buf.dim(0).extent(); ++x_i) {
                        in_buf(x_i, y_i, c_i) =
                            0.125f * static_cast<float>(x_i + 3 * y_i + 7 * c_i);
                    }
                }
            }
            in.set(in_buf);
            pipe.realize(out_buf, host_t);
            for (int c_i = 0; c_i < out_buf.dim(2).extent(); ++c_i) {
                for (int y_i = 0; y_i < out_buf.dim(1).extent(); ++y_i) {
                    for (int x_i = 0; x_i < out_buf.dim(0).extent(); ++x_i) {
                        const float expected = in_buf(x_i, y_i, c_i) * 2.0f + 1.0f;
                        PGAS_CHECK(std::abs(out_buf(x_i, y_i, c_i) - expected) <= 1e-5f);
                    }
                }
            }
            return true;
        };

        PGAS_CHECK(check_regime(Buffer<float>(128, 96, 3), Buffer<float>(128, 96, 3)));
        PGAS_CHECK(check_regime(Buffer<float>::make_interleaved(128, 96, 3),
                                Buffer<float>::make_interleaved(128, 96, 3)));
        PGAS_CHECK(check_regime(Buffer<float>(17, 19, 3), Buffer<float>(17, 19, 3)));
        PGAS_CHECK(check_regime(Buffer<float>(1, 7, 3), Buffer<float>(1, 7, 3)));
    }
    return true;
}

// Legacy v4 JSON containing `"specializations"` and `"param_guards"` upgrades cleanly into
// baseline `stage_specializations` (`GuardAtom`s), drops malformed guard entries, and
// `synthesize_fast_path_guards` emits `ScalarLe` for estimated `clamp` scalar bounds on opt-in.
PGAS_TEST(v4_schedule_json_upgrades_legacy_guards_to_stage_specializations) {
    const std::string v4_json = R"({
  "format": "halide_pgas_schedule_tree",
  "version": 4,
  "funcs": [
    {
      "func_index": 0,
      "func_name": "out",
      "placement": "ComputeRoot",
      "specializations": [
        { "dim_index": 0, "min_val": -4, "extent_val": 128, "modulus_val": 0 },
        { "dim_index": 1, "min_val": 0, "extent_val": 0, "modulus_val": 16 },
        { "dim_index": -1, "min_val": 0, "extent_val": 32, "modulus_val": 0 }
      ],
      "param_guards": [
        { "kind": "scalar_eq", "param_name": "k_rad", "dim_index": 0, "min_val": 0, "value": 5 },
        { "kind": 1, "param_name": "inp", "dim_index": 2, "min_val": 0, "value": 3 },
        { "kind": "BufferStrideEq", "param_name": "inp", "dim_index": 0, "min_val": 0, "value": 1 },
        { "kind": "buffer_modulus", "param_name": "inp", "dim_index": 1, "min_val": 0, "value": 16 },
        { "kind": "ScalarEq", "param_name": "", "dim_index": 0, "min_val": 0, "value": 3 }
      ],
      "stage_specializations": [
        {
          "stage_index": 0,
          "guards": [
            { "kind": "ScalarEq", "param_name": "", "dim_index": 0, "min_val": 0, "value": 1 },
            { "kind": "DimModulus", "param_name": "", "dim_index": 0, "min_val": 0, "value": 1, "check_min_modulus": false }
          ],
          "stage_override": null
        }
      ]
    }
  ]
})";
    const ScheduleTree parsed = ScheduleTree::parse_json(v4_json);
    PGAS_CHECK(parsed.funcs.size() == 1);
    const FuncScheduleSpec &fs = parsed.funcs[0];
    PGAS_CHECK(fs.stage_specializations.size() == 1);
    PGAS_CHECK(!fs.stage_specializations[0].stage_override.has_value());
    const std::vector<GuardAtom> &gs = fs.stage_specializations[0].guards;
    PGAS_CHECK(gs.size() == 6);
    PGAS_CHECK(gs[0] == GuardAtom::output_dim_eq(0, -4, 128));
    PGAS_CHECK(gs[1] == (GuardAtom{GuardKind::DimModulus, "", 1, 0, 16, true}));
    PGAS_CHECK(gs[2] == (GuardAtom{GuardKind::ScalarEq, "k_rad", 0, 0, 5, false}));
    PGAS_CHECK(gs[3] == (GuardAtom{GuardKind::DimEq, "inp", 2, 0, 3, false}));
    PGAS_CHECK(gs[4] == (GuardAtom{GuardKind::StrideEq, "inp", 0, 0, 1, false}));
    PGAS_CHECK(gs[5] == (GuardAtom{GuardKind::DimModulus, "inp", 1, 0, 16, false}));

    const std::string upgraded_json = parsed.to_json();
    PGAS_CHECK(upgraded_json.find("\"specializations\":") == std::string::npos);
    PGAS_CHECK(upgraded_json.find("\"param_guards\":") == std::string::npos);
    PGAS_CHECK(contains(upgraded_json, "\"stage_specializations\":"));
    const ScheduleTree rt = ScheduleTree::parse_json(upgraded_json);
    PGAS_CHECK(rt.structural_hash() == parsed.structural_hash());
    PGAS_CHECK(rt.to_json() == upgraded_json);

    // Verify `ScalarLe` guard synthesis from `dag.estimated_int_scalar_bounds` on `clamp` intervals.
    const Target host_t = get_host_target();
    const HardwareProfile hw = HardwareProfile::probe_for_target(host_t, /*allow_host_probe=*/false);
    Var x("x"), y("y");
    ImageParam c_in(Float(32), 2, "clamp_in");
    Param<int> max_x("clamp_max_x");
    c_in.set_estimates({{0, 64}, {0, 64}});
    max_x.set_estimate(63);
    Func c_out("clamp_out");
    c_out(x, y) = c_in(clamp(x, 0, max_x), clamp(y, 0, 63)) * 2.0f;
    c_out.set_estimates({{0, 64}, {0, 64}});
    Pipeline c_pipe(c_out);
    FuncGraphInfo c_dag = analyze_func_graph(c_pipe, host_t, hw);
    PGAS_CHECK(c_dag.estimated_int_scalar_bounds.count("clamp_max_x") == 1);

    ScheduleTree c_def = safe_root_schedule(c_dag, host_t, hw);
    synthesize_fast_path_guards(c_def, c_dag, GrammarConfig{});
    PGAS_CHECK(c_def.find_func(c_out.name())->stage_specializations.empty());

    GrammarConfig opt_in_cfg;
    opt_in_cfg.specialize_estimate_equality = true;
    ScheduleTree c_opt = safe_root_schedule(c_dag, host_t, hw);
    synthesize_fast_path_guards(c_opt, c_dag, opt_in_cfg);
    bool saw_scalar_le = false;
    for (const StageSpecialization &ss : c_opt.find_func(c_out.name())->stage_specializations) {
        for (const GuardAtom &ga : ss.guards) {
            if (ga.kind == GuardKind::ScalarLe && ga.param_name == "clamp_max_x" && ga.value == 63) {
                saw_scalar_le = true;
            }
        }
    }
    PGAS_CHECK(saw_scalar_le);
    return true;
}

// First-class `StagingSpec::wrapper_stages` (`"$0"` / `"$1"` split + vectorize + unroll) and
// recursive `nested_stagings` (`DRAM -> Stack` outer tile -> `Stack -> Register` inner micro-tile
// `.in().in()` chain): live Halide lowering, JSON round-trip, and `ScheduleExecutionLog` C++ emission.
PGAS_TEST(first_class_staging_wrapper_stages_and_recursive_nested_stagings_roundtrip) {
    const Target host_t = get_host_target();
    const HardwareProfile hw = HardwareProfile::probe_for_target(host_t, /*allow_host_probe=*/false);

    Var x("x"), y("y");
    ImageParam in(Float(32), 2, "nhop_in");
    in.set_estimates({{0, 64}, {0, 64}});
    auto make_nhop_pipe = [&]() {
        Func prod("nhop_prod"), out("nhop_out");
        prod(x, y) = in(clamp(x, 0, 63), clamp(y, 0, 63)) * 1.5f + 0.5f;
        out(x, y) = prod(x, y) + prod(x + 1, y) + prod(x, y + 1);
        out.set_estimates({{0, 64}, {0, 64}});
        return Pipeline(out);
    };

    Pipeline analysis_pipe = make_nhop_pipe();
    FuncGraphInfo dag = analyze_func_graph(analysis_pipe, host_t, hw);
    const FuncNode *prod_node = pgas_test::find_node_named(dag, "nhop_prod");
    const FuncNode *out_node = pgas_test::find_node_named(dag, "nhop_out");
    PGAS_CHECK(prod_node != nullptr && out_node != nullptr);
    const std::string prod_name = prod_node->name;
    const std::string out_name = out_node->name;

    ScheduleTree tree = safe_root_schedule(dag, host_t, hw);
    for (size_t i = 0; i < dag.nodes.size(); ++i) {
        if (dag.nodes[i].is_wrapper) {
            tree.funcs[i].placement = PlacementKind::ComputeInline;
            tree.funcs[i].stages.clear();
            tree.funcs[i].clear_anchors();
        }
    }
    FuncScheduleSpec *ps = tree.find_func(prod_name);
    FuncScheduleSpec *os = tree.find_func(out_name);
    PGAS_CHECK(ps != nullptr && os != nullptr);

    ps->placement = PlacementKind::ComputeRoot;
    StageScheduleSpec pst;
    pst.stage_index = 0;
    pst.splits.push_back({"x", "p_xo", "p_xi", 8, TailStrategy::ShiftInwards, false});
    pst.reorder_vars = {"p_xi", "p_xo", "y"};
    pst.bindings = {{"p_xi", LoopAnnotation::Vectorize, false}};
    ps->stages = {pst};

    StageScheduleSpec ost;
    ost.stage_index = 0;
    ost.splits = {
        {"x", "c_xo", "c_xt", 16, TailStrategy::ShiftInwards, false},
        {"c_xt", "c_xr", "c_xi", 4, TailStrategy::RoundUp, false},
        {"y", "c_yo", "c_yt", 8, TailStrategy::ShiftInwards, false},
        {"c_yt", "c_yr", "c_yi", 2, TailStrategy::RoundUp, false},
    };
    ost.reorder_vars = {"c_xi", "c_yi", "c_xr", "c_yr", "c_xo", "c_yo"};
    ost.bindings = {
        {"c_xi", LoopAnnotation::Vectorize, false},
        {"c_yi", LoopAnnotation::Unroll, false},
        {"c_yo", LoopAnnotation::Parallel, false},
    };
    os->stages = {ost};

    StagingSpec outer_st;
    outer_st.kind = StagingKind::WrapEdge;
    outer_st.consumer_funcs = {out_name};
    outer_st.anchor_func = out_name;
    outer_st.compute_at_var = "c_xo";
    outer_st.memory_type = MemoryType::Stack;
    StageScheduleSpec outer_wst;
    outer_wst.stage_index = 0;
    outer_wst.splits = {
        {"$0", "w_xo", "w_xi", 4, TailStrategy::GuardWithIf, false},
        {"$1", "w_yo", "w_yi", 2, TailStrategy::GuardWithIf, false},
    };
    outer_wst.reorder_vars = {"w_xi", "w_yi", "w_xo", "w_yo"};
    outer_wst.bindings = {
        {"w_xi", LoopAnnotation::Vectorize, false},
        {"w_yi", LoopAnnotation::Unroll, false},
    };
    outer_st.wrapper_stages = {outer_wst};

    StagingSpec inner_st;
    inner_st.kind = StagingKind::WrapEdge;
    inner_st.consumer_funcs = {out_name};
    inner_st.anchor_func = out_name;
    inner_st.compute_at_var = "c_xr";
    inner_st.memory_type = MemoryType::Register;
    inner_st.bound_extents = {{"$0", 5, false}, {"$1", 3, false}};
    StageScheduleSpec inner_wst;
    inner_wst.stage_index = 0;
    inner_wst.splits = {{"$0", "r_xo", "r_xi", 4, TailStrategy::ShiftInwards, false}};
    inner_wst.reorder_vars = {"r_xi", "r_xo", "$1"};
    inner_wst.bindings = {
        {"r_xi", LoopAnnotation::Vectorize, false},
        {"r_xo", LoopAnnotation::Unroll, false},
        {"$1", LoopAnnotation::Unroll, false},
    };
    inner_st.wrapper_stages = {inner_wst};
    outer_st.nested_stagings = {inner_st};
    ps->stagings = {outer_st};

    // 1. JSON round-trip preserves `wrapper_stages`, recursive `nested_stagings`, and `structural_hash`.
    const std::string json_text = tree.to_json();
    PGAS_CHECK(contains(json_text, "\"wrapper_stages\":"));
    PGAS_CHECK(contains(json_text, "\"nested_stagings\":"));
    const ScheduleTree rt = ScheduleTree::parse_json(json_text);
    PGAS_CHECK(rt.structural_hash() == tree.structural_hash());
    PGAS_CHECK(rt.to_json() == json_text);
    const FuncScheduleSpec *rt_ps = rt.find_func(prod_name);
    PGAS_CHECK(rt_ps != nullptr && rt_ps->stagings.size() == 1);
    PGAS_CHECK(rt_ps->stagings[0].wrapper_stages.size() == 1);
    PGAS_CHECK(rt_ps->stagings[0].nested_stagings.size() == 1);
    PGAS_CHECK(rt_ps->stagings[0].nested_stagings[0].memory_type == MemoryType::Register);
    PGAS_CHECK(rt_ps->stagings[0].nested_stagings[0].wrapper_stages.size() == 1);

    // 2. Live Halide lowering + numerical realization equivalence on `DRAM -> Stack -> Register` `.in().in()`.
    Buffer<float> in_buf(64, 64);
    in_buf.for_each_element([&](int i, int j) { in_buf(i, j) = 0.25f * static_cast<float>((i * 5 + j * 3) % 29); });
    in.set(in_buf);

    Pipeline ref_pipe = make_nhop_pipe();
    Buffer<float> expected = ref_pipe.realize({64, 64}, host_t);

    ScheduleExecutionLog exec_log;
    rt.apply_to_pipeline(analysis_pipe, host_t, &exec_log);
    Buffer<float> got = analysis_pipe.realize({64, 64}, host_t);
    bool match = true;
    got.for_each_element([&](int i, int j) {
        match = match && (std::abs(got(i, j) - expected(i, j)) <= 1e-5f);
    });
    PGAS_CHECK(match);

    // 3. `ScheduleExecutionLog` + `emit_schedule_source` emits valid `.in().in()` C++ schedule code.
    const std::string cpp_src = emit_schedule_source(rt, dag, host_t, "// nhop_staging", &exec_log);
    PGAS_CHECK(contains(cpp_src, "Func pg_vw = "));
    PGAS_CHECK(contains(cpp_src, "Func pg_vgr = pg_vw.in("));
    PGAS_CHECK(contains(cpp_src, "MemoryType::Stack"));
    PGAS_CHECK(contains(cpp_src, "MemoryType::Register"));
    PGAS_CHECK(contains(cpp_src, ".bound_extent(pg_rva[0], 5)"));
    PGAS_CHECK(contains(cpp_src, ".split(pg_va[0], w_xo, w_xi, 4, TailStrategy::GuardWithIf)"));
    PGAS_CHECK(contains(cpp_src, ".split(pg_va[1], w_yo, w_yi, 2, TailStrategy::GuardWithIf)"));
    PGAS_CHECK(contains(cpp_src, ".vectorize(w_xi)"));
    PGAS_CHECK(contains(cpp_src, ".unroll(w_yi)"));
    PGAS_CHECK(contains(cpp_src, ".split(pg_rva[0], r_xo, r_xi, 4, TailStrategy::ShiftInwards)"));
    PGAS_CHECK(contains(cpp_src, ".unroll(pg_rva[1])"));
    return true;
}

}  // namespace
