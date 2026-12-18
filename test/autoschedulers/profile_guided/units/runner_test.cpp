// Unit tests for candidate evaluation (CandidateRunner, EvaluationDispatch), PipelineIO, and the worker protocol.

#include "pgas_test_util.h"

#include "Config.h"
#include "runner/Bindings.h"
#include "runner/Dispatch.h"
#include "runner/Protocol.h"
#include "runner/RemoteHook.h"
#include "runner/Runner.h"
#include "synthesis/Candidates.h"
#include "synthesis/Legalize.h"

namespace {

// Worker frames survive arbitrary chunking and carry payloads containing newlines.
PGAS_TEST(worker_frames_survive_chunking) {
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
    return true;
}

// Inputs whose required region depends on their own extent (a reduction over the whole input)
// must be sized from their estimates, as RunGen does; a bounds query alone yields 1x1.
PGAS_TEST(self_sized_inputs_use_estimates) {
    const Target host_t = get_host_target();
    const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t);
    Var x("x");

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

// Isolated sub-pipeline evaluation must cleanly inline/root a shared helper whose full-DAG
// `compute_at_func` points into a peer subgraph, rather than falling back or failing.
PGAS_TEST(isolated_subgraph_eval_handles_peer_anchored_helper) {
    const Target host_t = get_host_target();
    const HardwareProfile cpu_hw = HardwareProfile::probe_for_target(host_t);
    Var x("x"), y("y");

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
    return true;
}

// Verify in-process CPU memory_limit_bytes cleanly rejects oversized intermediates with out_of_memory.
PGAS_TEST(in_process_memory_limit_rejects_oversized_intermediates) {
#ifdef __APPLE__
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
#endif
    return true;
}

// Candidates a batch reaches after its budget runs out are reported as `budget_skipped`, so the
// search can tell them from candidates that ran and failed or timed out.
PGAS_TEST(batch_budget_expiry_marks_budget_skipped) {
#ifdef _WIN32
    std::cout << "Skipping batch budget expiry: the stand-in exec_hook needs a POSIX shell\n";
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
    return true;
}

PGAS_TEST(prepare_schedule_for_measurement_unifies_worker_and_remote_hook) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    Var x("x"), y("y");

    // Build an 11-Func clamped stencil chain (>= 10 nodes to exercise deep-CPU specialization
    // and `PartitionLoops` stripping alongside `round_up_safe` tail promotion).
    ImageParam in(Float(32), 2, "prep_in");
    in.set_estimates({{0, 256}, {0, 256}});
    Func clamped("prep_clamped");
    clamped(x, y) = in(clamp(x, 0, 255), clamp(y, 0, 255));
    std::vector<Func> chain;
    Func prev = clamped;
    for (int s = 0; s < 9; ++s) {
        Func st("prep_st_" + std::to_string(s));
        st(x, y) = prev(x, y) * 1.25f + 1.0f;
        chain.push_back(st);
        prev = st;
    }
    Func out("prep_out");
    out(x, y) = prev(x, y) + 2.0f;
    out.set_estimates({{0, 256}, {0, 256}});
    Pipeline pipe(out);

    const FuncGraphInfo dag = analyze_func_graph(pipe, cpu_t, cpu_hw);
    PGAS_CHECK(dag.nodes.size() >= 10);
    const FuncNode *mid_n = dag.find_node(chain[4].name());
    const FuncNode *out_n = dag.find_node(out.name());
    const FuncNode *inl_n = dag.find_node(clamped.name());
    PGAS_CHECK(mid_n != nullptr && mid_n->round_up_safe);
    PGAS_CHECK(out_n != nullptr && !out_n->round_up_safe);
    PGAS_CHECK(inl_n != nullptr);

    ScheduleTree cand = safe_root_schedule(dag, cpu_t, cpu_hw);
    if (FuncScheduleSpec *cs = cand.find_func(clamped.name())) {
        cs->placement = PlacementKind::ComputeInline;
        cs->stages.clear();
    }
    FuncScheduleSpec *ms = cand.find_func(chain[4].name());
    FuncScheduleSpec *os = cand.find_func(out.name());
    PGAS_CHECK(ms != nullptr && os != nullptr);

    // Attach constant `ShiftInwards` split + symbolic `WorkGatedParallel` outer split +
    // specializations / param guards / stage specializations.
    StageScheduleSpec mst;
    mst.stage_index = 0;
    SplitDirective const_sp{mid_n->root_bounds[0].var, "pg_xo", "pg_xi", 8, TailStrategy::ShiftInwards, false};
    SplitDirective sym_sp{mid_n->root_bounds[1].var, "pg_yo", "pg_yi", 16, TailStrategy::ShiftInwards, false};
    sym_sp.symbolic_kind = SymbolicSplitKind::WorkGatedParallel;
    sym_sp.min_work_units = 4096;
    sym_sp.target_tasks = 8;
    mst.splits = {const_sp, sym_sp};
    mst.reorder_vars = {"pg_xi", "pg_xo", "pg_yi", "pg_yo"};
    mst.bindings = {{"pg_xi", LoopAnnotation::Vectorize, false},
                    {"pg_yo", LoopAnnotation::Parallel, false}};
    ms->stages = {mst};
    ms->add_baseline_guard(GuardAtom::output_dim_modulus(0, 8, true));
    ms->add_baseline_guard(GuardAtom{GuardKind::DimEq, in.name(), 0, 0, 256, false});
    StageSpecialization st_spec;
    st_spec.stage_index = 0;
    st_spec.guards.push_back(GuardAtom{GuardKind::DimAtLeast, "", 0, 0, 64, false});
    st_spec.stage_override = mst;
    ms->stage_specializations.push_back(st_spec);

    StageScheduleSpec ost;
    ost.stage_index = 0;
    ost.splits = {{out_n->root_bounds[0].var, "pg_oxo", "pg_oxi", 8, TailStrategy::ShiftInwards, false}};
    ost.reorder_vars = {"pg_oxi", "pg_oxo", out_n->root_bounds[1].var};
    ost.bindings = {{"pg_oxi", LoopAnnotation::Vectorize, false}};
    os->stages = {ost};

    // 1. `compile_specializations == false`: promotes constant `ShiftInwards` to `RoundUp` on
    //    `round_up_safe` Funcs, keeps output `ShiftInwards`, strips specializations and symbolic
    //    split metadata, and enables `never_partition_all` on non-inline stages of deep CPU graphs.
    const ScheduleTree screen_tree =
        prepare_schedule_for_measurement(cand, dag, cpu_t, /*compile_specializations=*/false);
    const FuncScheduleSpec *screen_ms = screen_tree.find_func(chain[4].name());
    const FuncScheduleSpec *screen_os = screen_tree.find_func(out.name());
    const FuncScheduleSpec *screen_cs = screen_tree.find_func(clamped.name());
    PGAS_CHECK(screen_ms != nullptr && screen_os != nullptr && screen_cs != nullptr);
    PGAS_CHECK(screen_ms->stages[0].splits[0].tail == TailStrategy::RoundUp);
    PGAS_CHECK(screen_ms->stages[0].splits[1].symbolic_kind == SymbolicSplitKind::Constant);
    PGAS_CHECK(screen_ms->stages[0].splits[1].min_work_units == 0);
    PGAS_CHECK(screen_ms->stages[0].splits[1].target_tasks == 0);
    PGAS_CHECK(screen_ms->stage_specializations.empty());
    PGAS_CHECK(screen_ms->never_partition_all);
    PGAS_CHECK(!screen_cs->never_partition_all);
    PGAS_CHECK(screen_os->stages[0].splits[0].tail == TailStrategy::ShiftInwards);

    // 2. `compile_specializations == true`: still promotes `RoundUp` on `round_up_safe` Funcs,
    //    while preserving all specializations, symbolic splits, and `never_partition_all == false`.
    const ScheduleTree confirm_tree =
        prepare_schedule_for_measurement(cand, dag, cpu_t, /*compile_specializations=*/true);
    const FuncScheduleSpec *confirm_ms = confirm_tree.find_func(chain[4].name());
    const FuncScheduleSpec *confirm_os = confirm_tree.find_func(out.name());
    PGAS_CHECK(confirm_ms != nullptr && confirm_os != nullptr);
    PGAS_CHECK(confirm_ms->stages[0].splits[0].tail == TailStrategy::RoundUp);
    PGAS_CHECK(confirm_ms->stages[0].splits[1].symbolic_kind == SymbolicSplitKind::WorkGatedParallel);
    PGAS_CHECK(confirm_ms->stages[0].splits[1].min_work_units == 4096);
    PGAS_CHECK(confirm_ms->stages[0].splits[1].target_tasks == 8);
    PGAS_CHECK(confirm_ms->stage_specializations.size() == 2);
    PGAS_CHECK(confirm_ms->total_guard_atoms() == 3);
    PGAS_CHECK(!confirm_ms->never_partition_all);
    PGAS_CHECK(confirm_os->stages[0].splits[0].tail == TailStrategy::ShiftInwards);

    // 3. `resolve_measurement_target`: strips AOT/trace flags, preserves cross-target OS/arch,
    //    enables `Target::Profile` when compatible, and suppresses `Target::Profile` on SME2
    //    `.sme_streaming()` schedules.
    const Target noisy_sme_target(
        "arm-64-linux-sme2-sme_svl512-no_runtime-no_bounds_query-profile_by_timer-trace_loads");
    const Target resolved_prof =
        resolve_measurement_target(cand, noisy_sme_target, /*collect_profile_counters=*/true);
    PGAS_CHECK(resolved_prof.os == Target::Linux && resolved_prof.arch == Target::ARM);
    PGAS_CHECK(resolved_prof.has_feature(Target::SME2));
    PGAS_CHECK(resolved_prof.has_feature(Target::Profile));
    PGAS_CHECK(!resolved_prof.has_feature(Target::NoRuntime));
    PGAS_CHECK(!resolved_prof.has_feature(Target::NoBoundsQuery));
    PGAS_CHECK(!resolved_prof.has_feature(Target::ProfileByTimer));
    PGAS_CHECK(!resolved_prof.has_feature(Target::TraceLoads));

    const Target resolved_noprof =
        resolve_measurement_target(cand, noisy_sme_target, /*collect_profile_counters=*/false);
    PGAS_CHECK(!resolved_noprof.has_feature(Target::Profile));

    ScheduleTree sme_cand = cand;
    add_target_directive(sme_cand.find_func(out.name())->stages[0].target_directives,
                         TargetDirective{TargetDirectiveKind::SMEStreaming, "pg_oxo", 512});
    const Target resolved_sme =
        resolve_measurement_target(sme_cand, noisy_sme_target, /*collect_profile_counters=*/true);
    PGAS_CHECK(resolved_sme.has_feature(Target::SME2));
    PGAS_CHECK(!resolved_sme.has_feature(Target::Profile));

    const Target resolved_unknown =
        resolve_measurement_target(cand, Target(), /*collect_profile_counters=*/false);
    PGAS_CHECK(!resolved_unknown.has_unknowns());

#ifndef _WIN32
    // Verify `evaluate_candidate_via_remote_hook` routes bundle compilation through
    // `resolve_measurement_target` + `prepare_schedule_for_measurement`.
    const Target host_noisy = get_host_target()
                                  .with_feature(Target::NoRuntime)
                                  .with_feature(Target::TraceLoads);
    Options hook_opts;
    hook_opts.compile_specializations = false;
    hook_opts.exec_hook =
        "grep -q '\"collect_profile_counters\": false' \"$1/metadata.json\" && "
        "! grep -q 'no_runtime' \"$1/metadata.json\" && "
        "! grep -q 'trace_loads' \"$1/metadata.json\" && "
        "test -f \"$1/pgas_candidate.h\" && "
        "printf 'pgas_candidate_result_v1\\nsucceeded=1\\nwall_time_ns=1234\\n' > \"$2\" #";
    const CandidateRunResult hook_res = evaluate_candidate_via_remote_hook(
        pipe, sme_cand, host_noisy, hook_opts, /*collect_profile_counters=*/true, /*timeout_sec=*/30.0);
    PGAS_CHECK(hook_res.succeeded && hook_res.wall_time_ns == 1234.0);
#endif

    return true;
}

}  // namespace
