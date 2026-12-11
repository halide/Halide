// Unit tests for candidate evaluation (CandidateRunner, EvaluationDispatch), PipelineIO, and the worker protocol.

#include "pgas_test_util.h"

#include "Config.h"
#include "runner/Bindings.h"
#include "runner/Dispatch.h"
#include "runner/Protocol.h"
#include "synthesis/Candidates.h"
#include "synthesis/Legality.h"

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

}  // namespace
