// Unit tests for ScheduleState.

#include "pgas_test_util.h"

#include "analysis/Dataflow.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Model.h"
#include "pruner/Pruner.h"
#include "schedule/Simulation.h"
#include "synthesis/Candidates.h"

namespace {

// 22-stage 3x3 stencil chain on Metal: peak live `GPUShared` is only 2 tiles (~5 KB << 32 KB),
// whereas cumulative non-liveness sum would exceed 24 KB (`21 * ~2.5 KB > 24 KB`).
// Verify `Fusion` keeps 1 subgraph (no `gpu_subgraph_partition`) and `Placement` + `Pruner`
// keep all intermediate stencil stages in `GPUShared` without evicting upstream stages to root.
PGAS_TEST(metal_stencil_chain_shared_liveness_keeps_one_subgraph) {
    const Target metal_t("arm-64-macos-metal");
    HardwareProfile hw = HardwareProfile::probe_for_target(metal_t, /*allow_host_probe=*/false);
    hw.gpu.dynamic_caching = true;
    hw.gpu.threadgroup_memory_bytes = 32768;
    hw.memory_system.gpu_launch_ns = 15000.0;
    hw.memory_system.alloc_ns_per_byte = 0.01;
    hw.memory_system.sustained_gops = 1200.0;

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
    return true;
}

PGAS_TEST(shared_memory_footprints_and_broken_anchor_detection) {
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

// ScheduleState accounts for RDom extents in compute_ns and propagates inlined AST ops
// transitively in forward topological order across multi-hop inline chains (`A -> B -> C`).
PGAS_TEST(schedule_state_rdom_compute_and_transitive_inline_ops) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    const HardwareModel cpu_hm = HardwareModel::from_profile(cpu_t, cpu_hw);
    Var x("x"), y("y");

    auto gemm_compute_ns = [&](int k_ext) {
        Buffer<float> A(k_ext, 64, "st_A"), B(64, k_ext, "st_B");
        RDom rk(0, k_ext, "rk");
        Func C("st_C");
        C(x, y) = 0.0f;
        C(x, y) += A(rk, y) * B(x, rk);
        C.set_estimates({{0, 64}, {0, 64}});
        Pipeline p(C);
        FuncGraphInfo dag = analyze_func_graph(p, cpu_t, cpu_hw);
        ScheduleTree tree = generate_baseline_schedule(dag, cpu_t, cpu_hw);
        ScheduleDiagnosis diag = analyze_schedule_state(dag, nullptr, tree, cpu_hm);
        return diag.funcs[dag.find_node(C.name())->topo_index].cost.compute_ns;
    };
    const double ns_k8 = gemm_compute_ns(8);
    const double ns_k64 = gemm_compute_ns(64);
    PGAS_CHECK(ns_k64 > ns_k8 * 5.0);

    // 3-stage chain A -> B -> C with both A and B ComputeInline into C.
    Func a("inl_a"), b("inl_b"), c("inl_c");
    a(x, y) = cast<float>(x + y) * 2.0f + 1.0f;
    b(x, y) = a(x, y) * 3.0f + 2.0f;
    c(x, y) = b(x, y) + 4.0f;
    c.set_estimates({{0, 64}, {0, 64}});
    Pipeline p(c);
    FuncGraphInfo dag = analyze_func_graph(p, cpu_t, cpu_hw);
    ScheduleTree tree = generate_baseline_schedule(dag, cpu_t, cpu_hw);
    tree.find_func(a.name())->placement = PlacementKind::ComputeInline;
    tree.find_func(a.name())->stages.clear();
    tree.find_func(b.name())->placement = PlacementKind::ComputeInline;
    tree.find_func(b.name())->stages.clear();
    ScheduleDiagnosis diag = analyze_schedule_state(dag, nullptr, tree, cpu_hm);
    const int ai = dag.find_node(a.name())->topo_index;
    const int bi = dag.find_node(b.name())->topo_index;
    const int ci = dag.find_node(c.name())->topo_index;
    const int64_t expected_ops = total_node_alu_ops(dag.nodes[ai]) +
                                 total_node_alu_ops(dag.nodes[bi]) +
                                 total_node_alu_ops(dag.nodes[ci]);
    PGAS_CHECK(diag.funcs[ci].realized_ast_ops == expected_ops);
    return true;
}

}  // namespace
