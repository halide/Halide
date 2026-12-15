// Unit tests for ScheduleExplainer.

#include "pgas_test_util.h"

#include "schedule/Emitter.h"
#include "schedule/Explainer.h"
#include "search/Diagnostics.h"

namespace {

// Explanations must state facts that hold for the schedule they describe, so the test fixes the
// target and hardware numbers and checks each derived number, and that "Check:" notes appear
// exactly when those facts warrant them.
PGAS_TEST(schedule_explainer_states_schedule_facts) {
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
            if (pgas_test::is_func_named(node.name, "ex_blur") || pgas_test::is_func_named(node.name, "ex_lev")) {
                spec.placement = PlacementKind::ComputeInline;
            } else if (pgas_test::is_func_named(node.name, "ex_small")) {
                spec.placement = PlacementKind::StoreAtComputeAt;
                spec.compute_at_func = pgas_test::find_node_named(dag, "ex_out")->name;
                spec.compute_at_var = "yi";
                spec.store_at_func = pgas_test::find_node_named(dag, "ex_out")->name;
                spec.store_at_var = "yo";
                spec.fold_storage = StorageFoldSpec{"y", 4, true};
            } else if (pgas_test::is_func_named(node.name, "ex_out")) {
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
    const std::string out_r = pgas_test::find_func_named(good, "ex_out")->reason;
    const std::string table_r = pgas_test::find_func_named(good, "ex_table")->reason;
    const std::string gray_r = pgas_test::find_func_named(good, "ex_gray")->reason;
    const std::string small_r = pgas_test::find_func_named(good, "ex_small")->reason;
    const std::string blur_r = pgas_test::find_func_named(good, "ex_blur")->reason;

    PGAS_CHECK(contains(out_r, "Pipeline output (1024x512 float32, 2.0 MB)."));
    PGAS_CHECK(contains(out_r, "8 parallel tasks over y (~1.0 per hardware thread)"));
    PGAS_CHECK(contains(out_r, "8-wide vectors over x"));
    PGAS_CHECK(out_r.find("Check:") == std::string::npos);

    // 1024 x 512 x 8 floats = 16 MB, above the 4 MB last-level cache. ex_out gathers 2 of its 8
    // levels per point through the inlined pointwise ex_lev, so computing them per point evaluates
    // 1024 x 512 x 2 points instead of 1024 x 512 x 8.
    const std::string lut_r = pgas_test::find_func_named(good, "ex_lut")->reason;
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
    const std::string poor_r = pgas_test::find_func_named(poor, "ex_out")->reason;
    PGAS_CHECK(contains(poor_r, "4 parallel tasks over y (~0.5 per hardware thread)"));
    PGAS_CHECK(contains(poor_r, "Check: only 4 parallel tasks for 8 hardware threads, so some cores sit idle."));
    PGAS_CHECK(contains(poor_r, "Check: vectors over x are 4 lanes, narrower than the native 8 for float32."));

    // Measured runtime shares come from the decision log, and the log keeps every reason.
    DecisionLog log;
    log.bottlenecks.push_back({pgas_test::find_node_named(dag, "ex_table")->name, 0, "root", 3.0, 42.0, 0.0});
    ScheduleTree measured = make_tree(64, 8);
    explain_schedule(measured, dag, cpu_t, hw, &log);
    PGAS_CHECK(contains(pgas_test::find_func_named(measured, "ex_table")->reason, "Measured: 42% of profiled runtime."));
    log.record_winner_tree(dag, measured);
    bool logged = false;
    for (const WinnerFuncEntry &w : log.winner_funcs) {
        logged = logged || (pgas_test::is_func_named(w.func_name, "ex_table") && w.reason == pgas_test::find_func_named(measured, "ex_table")->reason);
    }
    PGAS_CHECK(logged);
    PGAS_CHECK(contains(log.to_json(), "\"reason\": \"At root: 1024x512x8 float32"));

    // Reasons round-trip through JSON and do not change the schedule's identity.
    const ScheduleTree parsed = ScheduleTree::parse_json(good.to_json());
    PGAS_CHECK(pgas_test::find_func_named(parsed, "ex_table")->reason == table_r);
    ScheduleTree unexplained = make_tree(64, 8);
    PGAS_CHECK(unexplained.structural_hash() == good.structural_hash());

    // Emission: each comment sits directly above its Func's first statement, wrapped at 100
    // columns; no comments without reasons.
    const std::string src = emit_schedule_source(good, dag, cpu_t, "// summary");
    // Inlined Funcs the recompute-or-store model chose get their own cost comparison; the plain
    // inlined summary is left out when every inlined Func has one.
    PGAS_CHECK(pgas_test::find_node_named(dag, "ex_lev")->prefer_inline && pgas_test::find_node_named(dag, "ex_blur")->prefer_inline);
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
    FuncScheduleSpec *hs = pgas_test::find_func_named(hoisted, "ex_small");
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
        if (pgas_test::is_func_named(node.name, "ex_out")) {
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
    const std::string gpu_r = pgas_test::find_func_named(gpu_tree, "ex_out")->reason;
    PGAS_CHECK(contains(gpu_r, "GPU blocks of 48 threads"));
    PGAS_CHECK(contains(gpu_r, "Check: 48 threads per block is not a multiple of the 32-thread warp."));
    PGAS_CHECK(contains(pgas_test::find_func_named(gpu_tree, "ex_table")->reason, "At root: 1024x512x8 float32 (16.0 MB, in GPU memory)"));
    PGAS_CHECK(pgas_test::find_func_named(gpu_tree, "ex_table")->reason.find("last-level cache") == std::string::npos);

    // Storage explanations follow what lowering applies: outputs keep their memory type, register
    // caps apply only on CUDA, and `StoreInTile` places a buffer in tile registers.
    ScheduleTree storage_tree = make_tree(64, 8);
    FuncScheduleSpec *storage_out = pgas_test::find_func_named(storage_tree, "ex_out");
    storage_out->memory_type = MemoryType::Stack;
    add_target_directive(storage_out->target_directives, TargetDirective{TargetDirectiveKind::CUDAMaxRegisters, "", 64});
    FuncScheduleSpec *storage_table = pgas_test::find_func_named(storage_tree, "ex_table");
    storage_table->target_directives.push_back({TargetDirectiveKind::StoreInTile, "", 0});
    explain_schedule(storage_tree, dag, cpu_t, hw);
    PGAS_CHECK(storage_out->reason.find("Kept on the stack") == std::string::npos);
    PGAS_CHECK(storage_out->reason.find("registers per thread") == std::string::npos);
    PGAS_CHECK(contains(storage_table->reason, "Held in hardware matrix tile registers."));
    return true;
}

// Generic Explainer support for Tactics: tactic provenance (with empirical timings), DecisionLog
// accepted rewrites, post-hoc `explain_applied` on replayed schedules, and `diagnose_missed` checks.
PGAS_TEST(schedule_explainer_supports_tactics_generically) {
    const Target cpu_t("x86-64-linux-avx-avx2-fma");
    const HardwareProfile hw = HardwareProfile::probe_for_target(cpu_t, /*allow_host_probe=*/false);
    Var x("x"), y("y");

    ImageParam in(Float(32), 2, "te_in");
    in.set_estimates({{0, 256}, {0, 4}});
    RDom rx(0, 256, "rx");
    Func red("te_red");
    red(y) = 0.0f;
    red(y) += in(rx, y);
    red.set_estimates({{0, 4}});
    Pipeline pipe(red);
    FuncGraphInfo dag = analyze_func_graph(pipe, cpu_t, hw);

    // 1. Un-factored associative reduction with low pure parallelism triggers RFactorReduction's
    //    `diagnose_missed` check generically through `TacticRegistry::all_tactics()`.
    ScheduleTree base;
    for (const FuncNode &n : dag.nodes) {
        FuncScheduleSpec fs;
        fs.func_index = n.topo_index;
        fs.func_name = n.name;
        base.funcs.push_back(fs);
    }
    explain_schedule(base, dag, cpu_t, hw);
    PGAS_CHECK(contains(base.find_func(red.name())->reason, "Check: associative reduction over rx"));

    // 2. Provenance attribution with empirical before/after timing is rendered by Explainer,
    //    and accepted DecisionLog rewrites not already in provenance are also included.
    ScheduleTree with_prov = base;
    FuncScheduleSpec *rs = with_prov.find_func(red.name());
    record_tactic_attribution(
        *rs, TacticAttribution{"RFactorReduction", "factored associative reduction over rx by 8x",
                               ScheduleLock::Stages, 4.0, 1.0});
    DecisionLog log;
    log.rewrites.push_back({"TileAndUnroll", {red.name()}, 0.9, true, 0.8, true, "accepted"});
    explain_schedule(with_prov, dag, cpu_t, hw, &log);
    const std::string prov_r = with_prov.find_func(red.name())->reason;
    PGAS_CHECK(contains(prov_r, "Tactic RFactorReduction: factored associative reduction over rx by 8x (measured 4.0 ms -> 1.0 ms, 4.0x faster)."));
    PGAS_CHECK(contains(prov_r, "Tactic TileAndUnroll accepted during search (measured 0.8 ms)."));

    // 3. Replayed schedule with no provenance triggers `TileReduction::explain_applied`
    //    or `diagnose_missed` on a CUDA WMMA fp16 GEMM.
    const Target cuda_sm80("x86-64-linux-cuda-cuda_capability_80");
    const HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_sm80, /*allow_host_probe=*/false);
    Buffer<float16_t> A(64, 64, "te_A"), B(64, 64, "te_B");
    RDom rk(0, 64, "rk");
    Func prod("te_prod"), out("te_out");
    prod(x, y) = 0.0f;
    prod(x, y) += cast<float>(A(rk, y)) * cast<float>(B(x, rk));
    out(x, y) = prod(x, y);
    out.bound(x, 0, 64).bound(y, 0, 64);
    Pipeline gemm_pipe(out);
    FuncGraphInfo gemm_dag = analyze_func_graph(gemm_pipe, cuda_sm80, gpu_hw);

    ScheduleTree gemm_tree;
    for (const FuncNode &n : gemm_dag.nodes) {
        FuncScheduleSpec fs;
        fs.func_index = n.topo_index;
        fs.func_name = n.name;
        gemm_tree.funcs.push_back(fs);
    }
    // Without MemoryType::Tile -> TileReduction::diagnose_missed fires.
    explain_schedule(gemm_tree, gemm_dag, cuda_sm80, gpu_hw);
    PGAS_CHECK(contains(gemm_tree.find_func(prod.name())->reason, "Check: bilinear contraction matches hardware matrix unit"));

    // With MemoryType::Tile and no provenance -> TileReduction::explain_applied fires.
    gemm_tree.find_func(prod.name())->memory_type = MemoryType::Tile;
    explain_schedule(gemm_tree, gemm_dag, cuda_sm80, gpu_hw);
    PGAS_CHECK(contains(gemm_tree.find_func(prod.name())->reason, "Mapped bilinear contraction onto hardware matrix tile unit"));
    return true;
}

}  // namespace
