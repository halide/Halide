// Unit tests for Pruner and TLB repair.

#include "pgas_test_util.h"

#include "analysis/ProxyTrace.h"
#include "hardware/Model.h"
#include "pruner/Capacity.h"
#include "pruner/Pruner.h"
#include "schedule/State.h"
#include "synthesis/Candidates.h"
#include "synthesis/Reduction.h"

namespace {

// `Rule 3 (TLB thrashing guard)` repairs wide multi-channel ComputeRoot stages without
// collapsing outer spatial parallelism onto the 3-element channel axis.
PGAS_TEST(tlb_guard_repairs_wide_multichannel_root_stages) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    Var x("x"), y("y"), c("c");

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
    FuncGraphInfo dag = analyze_func_graph(p, cpu_t, cpu_hw);
    auto cands = enumerate_subgraph_candidates(dag, TraceReport{}, 0, cpu_t, cpu_hw, 12, 11);
    auto ranked = filter_and_rank_candidates(
        std::move(cands), dag, TraceReport{}, 0, cpu_t, cpu_hw, 8, 0);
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
    return true;
}

// Direct coverage of `evaluate_and_prune_subgraph`, `synthesize_rfactor_splits`,
// `max_live_ssa_unroll`, `simulate_stage_loops`, and `collect_effective_read_sites`
// (including `SplitCone` filtering).
PGAS_TEST(subgraph_pruning_rfactor_synthesis_and_loop_simulation) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    Var x("x"), y("y");

    Func p("rh_p"), mid("rh_mid"), c1("rh_c1"), c2("rh_c2");
    RDom rk(0, 64, "rk");
    p(x, y) = cast<float>(x + y);
    mid(x, y) = p(x, y) * 2.0f;
    c1(x, y) = 0.0f;
    c1(x, y) += mid(x, y) + cast<float>(rk);
    c2(x, y) = p(x, y) + c1(x, y);
    c2.set_estimates({{0, 256}, {0, 256}});

    Pipeline pipe(c2);
    FuncGraphInfo dag = analyze_func_graph(pipe, cpu_t, cpu_hw);
    ScheduleTree tree = generate_baseline_schedule(dag, cpu_t, cpu_hw);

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
    StagingSpec split_cone;
    split_cone.kind = StagingKind::SplitCone;
    split_cone.consumer_funcs = {c2.name()};
    split_cone.anchor_func = c2.name();
    split_cone.compute_at_var = c2_s->stages[0].reorder_vars.back();
    p_s->stagings.push_back(split_cone);
    auto sites_after = collect_effective_read_sites(dag, tree, dag.find_node(p.name())->topo_index);
    PGAS_CHECK(sites_after.size() == 1);

    // `evaluate_and_prune_subgraph` accepts valid baseline and rejects tight `memory_limit_bytes`.
    ScheduleTree ok_tree = generate_baseline_schedule(dag, cpu_t, cpu_hw);
    PruneDecision ok_dec = evaluate_and_prune_subgraph(
        ok_tree, dag, TraceReport{}, 0, cpu_t, cpu_hw, /*memory_limit_bytes=*/0);
    PGAS_CHECK(ok_dec.feasible && ok_dec.roofline_lower_bound_ns > 0.0);

    ScheduleTree oom_tree = generate_baseline_schedule(dag, cpu_t, cpu_hw);
    PruneDecision oom_dec = evaluate_and_prune_subgraph(
        oom_tree, dag, TraceReport{}, 0, cpu_t, cpu_hw, /*memory_limit_bytes=*/64);
    PGAS_CHECK(!oom_dec.feasible && !oom_dec.reject_reason.empty());

    // ConstraintRuleRegistry exposes the default ordered MemoryHierarchy rules.
    PGAS_CHECK(ConstraintRuleRegistry::default_rules().rules().size() == 3);
    return true;
}

// Rejected candidates after a failed TLB repair are never left mutated.
PGAS_TEST(failed_tlb_repair_does_not_mutate_rejected_candidate) {
    const Target cpu_t = fixed_cpu_target();
    HardwareProfile tight_hw = fixed_cpu_hw();
    tight_hw.cache_hierarchy.tlb_entries = 1;  // Impossible to satisfy for a multi-buffer 2D root.
    Var x("x"), y("y");

    ImageParam a(Float(32), 2, "tlb_nm_a"), b(Float(32), 2, "tlb_nm_b");
    a.set_estimates({{0, 2048}, {0, 2048}});
    b.set_estimates({{0, 2048}, {0, 2048}});
    Func out("tlb_nm_out");
    out(x, y) = a(x, y) + b(x, y);
    out.set_estimates({{0, 2048}, {0, 2048}});
    Pipeline p(out);
    FuncGraphInfo dag = analyze_func_graph(p, cpu_t, tight_hw);
    ScheduleTree cand = generate_baseline_schedule(dag, cpu_t, tight_hw);
    const uint64_t hash_before = cand.structural_hash();

    PruneDecision dec = evaluate_and_prune_subgraph(cand, dag, TraceReport{}, 0, cpu_t, tight_hw, 0);
    PGAS_CHECK(!dec.feasible && dec.reject_kind == RejectKind::TlbThrashing);
    PGAS_CHECK(cand.structural_hash() == hash_before);
    return true;
}

}  // namespace
