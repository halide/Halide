// Unit tests for Pruner and TLB repair.

#include "pgas_test_util.h"

#include "analysis/ProxyTrace.h"
#include "estimates/CostAlgebra.h"
#include "estimates/Estimates.h"
#include "estimates/Footprint.h"
#include "estimates/Roofline.h"
#include "hardware/Model.h"
#include "proposals/Builders.h"
#include "schedule/Simulation.h"
#include "search/Capacity.h"
#include "search/Pruner.h"
#include "synthesis/Candidates.h"
#include "synthesis/Reduction.h"
#include "tactics/Tactics.h"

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
    const int u_cap = max_live_ssa_unroll(*c1_n, 1, HardwareModel::from_profile(cpu_t, cpu_hw), 0.75);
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

PGAS_TEST(transpose_roofline_taps_and_chunked_chain_l2_budget) {
    const Target cpu_t = fixed_cpu_target();
    HardwareProfile cpu_hw = fixed_cpu_hw();
    cpu_hw.core_topology.performance_cores = 16;
    cpu_hw.core_topology.smt_threads_per_core = 2;
    cpu_hw.cache_hierarchy.l2_bytes_per_core = 512 * 1024;
    cpu_hw.cache_hierarchy.l2_shared_across_cluster = false;

    // 1. Transposed 1-tap read (`transpose(x, y) = src(y, x)`) must not inflate Roofline recompute
    //    by `W * H` when `src` is inlined.
    {
        Var x("x"), y("y");
        ImageParam in(Float(32), 2, "tr_rf_in");
        in.set_estimates({{0, 512}, {0, 512}});
        Func src("tr_rf_src"), tr("tr_rf_out");
        src(x, y) = in(x, y) * 2.0f + 1.0f;
        tr(x, y) = src(y, x);
        tr.set_estimates({{0, 512}, {0, 512}});
        Pipeline p(tr);
        FuncGraphInfo dag = analyze_func_graph(p, cpu_t, cpu_hw);
        ScheduleTree cand = safe_root_schedule(dag, cpu_t, cpu_hw);
        FuncScheduleSpec *ss = cand.find_func(src.name());
        PGAS_CHECK(ss != nullptr);
        ss->placement = PlacementKind::ComputeInline;
        ss->stages.clear();

        const SubgraphFootprintPlan plan =
            compute_subgraph_footprints(cand, dag, TraceReport{}, dag.subgraphs[0], cpu_hw);
        const FuncNode *sn = dag.find_node(src.name());
        PGAS_CHECK(sn != nullptr && plan.by_func.count(sn->topo_index) > 0);
        PGAS_CHECK(plan.by_func.at(sn->topo_index).recompute_rho <= 2.0);
    }

    // 2. Deep 12-stage 2D stencil chain with a pointwise output wrapper triggers
    //    `FuseSubgraph:ChunkedChain` and passes the physical-core L2 capacity check.
    {
        Var x("x"), y("y");
        ImageParam in(UInt(16), 2, "sc_in");
        in.set_estimates({{0, 512}, {0, 512}});
        Func clamped("sc_clamped");
        clamped(x, y) = in(clamp(x, 0, 511), clamp(y, 0, 511));
        std::vector<Func> stages;
        Func prev = clamped;
        for (int s = 0; s < 12; ++s) {
            Func st("sc_s" + std::to_string(s));
            st(x, y) = (prev(x - 1, y - 1) + prev(x, y) + prev(x + 1, y + 1)) / 3;
            stages.push_back(st);
            prev = st;
        }
        Func out("sc_out");
        out(x, y) = prev(x, y);
        out.set_estimates({{0, 512}, {0, 512}});
        Pipeline p(out);

        const TuningConfig tuning;
        const HardwareModel hm = HardwareModel::from_profile(cpu_t, cpu_hw, tuning);
        FuncGraphInfo dag = analyze_func_graph(p, cpu_t, cpu_hw);
        ScheduleTree seed = safe_root_schedule(dag, cpu_t, cpu_hw);
        const auto moves = TacticRegistry::default_registry().propose_legal_moves(
            TacticContext{dag, nullptr, cpu_t, hm, tuning}.with_baseline(&seed).with_subgraph(0),
            seed);
        bool saw_chunked = false;
        for (const ScheduleMove &mv : moves) {
            if (mv.tactic_name == "FuseSubgraph:ChunkedChain") {
                ScheduleTree c = mv.candidate;
                PruneDecision dec =
                    evaluate_and_prune_subgraph(c, dag, TraceReport{}, 0, cpu_t, cpu_hw, 0, tuning);
                if (dec.feasible) {
                    saw_chunked = true;
                    break;
                }
            }
        }
        PGAS_CHECK(saw_chunked);
    }

    // 3. A 3D producer reduced over its extra dim `z` by an intermediate consumer and computed
    //    inside a host loop that slices `z` (`fuse(y, z)`) must retain all `z` slices in its
    //    allocation and charge the `z` recomputation multiplier.
    {
        Var x("x"), y("y"), z("z");
        ImageParam in(Float(32), 3, "zr_in");
        in.set_estimates({{0, 256}, {0, 256}, {0, 16}});
        Func cost("zr_cost"), sum("zr_sum"), out("zr_out");
        cost(x, y, z) = in(x, y, z) * 2.0f;
        RDom r(0, 16, "zr_r");
        sum(x, y) = 0.0f;
        sum(x, y) += cost(x, y, r);
        out(x, y, z) = cost(x, y, z) / (sum(x, y) + 1.0f);
        out.set_estimates({{0, 256}, {0, 256}, {0, 16}});
        Pipeline p(out);

        FuncGraphInfo dag = analyze_func_graph(p, cpu_t, cpu_hw);
        ScheduleTree cand = safe_root_schedule(dag, cpu_t, cpu_hw);
        FuncScheduleSpec *os = cand.find_func(out.name());
        FuncScheduleSpec *ss = cand.find_func(sum.name());
        FuncScheduleSpec *cs = cand.find_func(cost.name());
        PGAS_CHECK(os != nullptr && ss != nullptr && cs != nullptr);
        StageScheduleSpec ost;
        ost.stage_index = 0;
        ost.fuses.push_back({"y", "z", "pg_par"});
        ost.reorder_vars = {"x", "y", "z"};
        ost.bindings.push_back({"pg_par", LoopAnnotation::Parallel, false});
        os->stages = {ost};
        ss->placement = PlacementKind::ComputeAt;
        ss->compute_at_func = out.name();
        ss->compute_at_var = "pg_par";
        cs->placement = PlacementKind::ComputeAt;
        cs->compute_at_func = out.name();
        cs->compute_at_var = "pg_par";

        const SubgraphFootprintPlan plan =
            compute_subgraph_footprints(cand, dag, TraceReport{}, dag.subgraphs[0], cpu_hw);
        const FuncNode *cn = dag.find_node(cost.name());
        PGAS_CHECK(cn != nullptr && plan.by_func.count(cn->topo_index) > 0);
        const PerFuncFootprint &cfp = plan.by_func.at(cn->topo_index);
        PGAS_CHECK(cfp.recompute_rho >= 16.0);
        PGAS_CHECK(cfp.alloc_bytes >= cfp.req_tx * 16ULL * 4ULL);
    }
    return true;
}

PGAS_TEST(gpu_combined_kernel_blockdim_and_separate_root_stages) {
    const Target cuda_t("x86-64-linux-cuda-cuda_capability_80");
    const HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t, false);
    const TuningConfig tuning;

    Var x("x"), y("y");
    ImageParam in(Float(32), 2, "kb_in");
    in.set_estimates({{0, 256}, {0, 256}});
    Func prod("kb_prod"), out("kb_out");
    prod(x, y) = in(clamp(x, 0, 255), clamp(y, 0, 255)) * 2.0f;
    out(x, y) = prod(x, y) + prod(x, clamp(y + 40, 0, 255));
    out.set_estimates({{0, 256}, {0, 256}});
    Pipeline pipe(out);
    FuncGraphInfo dag = analyze_func_graph(pipe, cuda_t, gpu_hw);

    ScheduleTree cand = safe_root_schedule(dag, cuda_t, gpu_hw);
    FuncScheduleSpec *os = cand.find_func(out.name());
    FuncScheduleSpec *ps = cand.find_func(prod.name());
    PGAS_CHECK(os != nullptr && ps != nullptr);

    // Host (32x8 = 256 threads) + nested GPUShared (16x48 = 768 threads): each stage individually
    // <= 1024, but Halide's combined kernel blockDim is (max(32,16) x max(8,48) = 32x48 = 1536 > 1024).
    StageScheduleSpec ost;
    ost.stage_index = 0;
    ost.splits = {{"x", "pg_bx", "pg_tx", 32, TailStrategy::GuardWithIf, false},
                  {"y", "pg_by", "pg_ty", 8, TailStrategy::GuardWithIf, false}};
    ost.reorder_vars = {"pg_tx", "pg_ty", "pg_bx", "pg_by"};
    ost.bindings = {{"pg_tx", LoopAnnotation::GPUThread, false},
                    {"pg_ty", LoopAnnotation::GPUThread, false},
                    {"pg_bx", LoopAnnotation::GPUBlock, false},
                    {"pg_by", LoopAnnotation::GPUBlock, false}};
    os->stages = {ost};

    ps->placement = PlacementKind::ComputeAt;
    ps->compute_at_func = out.name();
    ps->compute_at_var = "pg_bx";
    ps->memory_type = MemoryType::GPUShared;
    StageScheduleSpec pst;
    pst.stage_index = 0;
    pst.splits = {{"x", "pg_pxo", "pg_pxi", 16, TailStrategy::GuardWithIf, false},
                  {"y", "pg_pyo", "pg_pyi", 48, TailStrategy::GuardWithIf, false}};
    pst.reorder_vars = {"pg_pxo", "pg_pyo", "pg_pxi", "pg_pyi"};
    pst.bindings = {{"pg_pxi", LoopAnnotation::GPUThread, false},
                    {"pg_pyi", LoopAnnotation::GPUThread, false}};
    ps->stages = {pst};

    PruneDecision dec = evaluate_and_prune_subgraph(cand, dag, TraceReport{}, 0, cuda_t, gpu_hw, 0, tuning);
    PGAS_CHECK(!dec.feasible && dec.reject_kind == RejectKind::GpuThreads);
    return true;
}

// `SplitCone` `GPUShared` clones must reserve shared memory in `Pruner`, and stage-spec lookups
// must match by `stage_index` even when `spec.stages` is sparse or out of order.
PGAS_TEST(split_cone_shared_cap_and_stage_index_lookup) {
    const Target cuda_t("x86-64-linux-cuda-cuda_capability_80");
    HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t, false);
    gpu_hw.gpu.threadgroup_memory_bytes = 32768;

    Var x("x"), y("y");
    ImageParam in(Float(32), 2, "sc_in");
    in.set_estimates({{0, 128}, {0, 128}});
    Func p("sc_p"), c1("sc_c1"), out("sc_out");
    p(x, y) = in(x, y) * 2.0f;
    c1(x, y) = p(x, y) + 1.0f;
    out(x, y) = c1(x, y) + p(x, y);
    out.set_estimates({{0, 128}, {0, 128}});
    Pipeline pipe(out);
    FuncGraphInfo dag = analyze_func_graph(pipe, cuda_t, gpu_hw);

    ScheduleTree cand = safe_root_schedule(dag, cuda_t, gpu_hw);
    FuncScheduleSpec *ps = cand.find_func(p.name());
    PGAS_CHECK(ps != nullptr);
    StagingSpec vn;
    vn.kind = StagingKind::SplitCone;
    vn.consumer_funcs = {c1.name()};
    vn.anchor_func = out.name();
    vn.compute_at_var = "pg_bx";
    vn.memory_type = MemoryType::GPUShared;
    vn.est_bytes = 65536;  // Exceeds 32 KB threadgroup shared cap
    ps->stagings.push_back(vn);

    PruneDecision dec = evaluate_and_prune_subgraph(cand, dag, TraceReport{}, 0, cuda_t, gpu_hw, 0, TuningConfig{});
    PGAS_CHECK(!dec.feasible && dec.reject_kind == RejectKind::GpuSharedMemory);

    // Sparse stage list: only stage_index=1 present at index 0.
    FuncNode fake_node;
    fake_node.name = "red";
    StageAnalysis sa1;
    sa1.stage_index = 1;
    sa1.pure_dims.push_back(DimBound{"x", 0, 64, true, false});
    fake_node.stages = {sa1};
    FuncScheduleSpec fake_spec;
    StageScheduleSpec st1;
    st1.stage_index = 1;
    st1.splits.push_back({"x", "xo", "xi", 8, TailStrategy::GuardWithIf, false});
    fake_spec.stages = {st1};
    const StageLoopMetadata meta = compute_stage_loop_metadata(fake_node, fake_spec, /*stage_idx=*/1, true);
    PGAS_CHECK(meta.est_extent.count("xi") == 1 && meta.est_extent.at("xi") == 8);
    PGAS_CHECK(meta.est_extent.count("xo") == 1 && meta.est_extent.at("xo") == 8);
    return true;
}

// `estimate_schedule` computes GPU SM occupancy (bounded by threads/SM, shared mem, and registers),
// wave/tile/halo/coalescing efficiency, arithmetic intensity, reuse, and compile cost from
// `HardwareProfile` limits, and `run_tactic_pipeline` runs Estimate -> Propose -> Synthesize -> Constrain.
PGAS_TEST(estimates_and_proposal_pipeline) {
    const Target cuda_t("x86-64-linux-cuda-cuda_capability_80");
    HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t, false);
    gpu_hw.gpu.compute_units = 48;
    gpu_hw.gpu.max_threads_per_sm = 1536;
    gpu_hw.gpu.max_blocks_per_sm = 16;
    gpu_hw.gpu.registers_per_sm = 65536;
    gpu_hw.gpu.threadgroup_memory_bytes = 49152;
    const HardwareModel gpu_hm = HardwareModel::from_profile(cuda_t, gpu_hw);
    const TuningConfig tuning;

    Var x("x"), y("y");
    ImageParam in(Float(32), 2, "est_in");
    in.set_estimates({{0, 512}, {0, 512}});
    Func blur("est_blur"), out("est_out");
    blur(x, y) = (in(clamp(x - 1, 0, 511), y) + in(x, y) + in(clamp(x + 1, 0, 511), y)) * 0.333f;
    out(x, y) = (blur(x, clamp(y - 1, 0, 511)) + blur(x, y) + blur(x, clamp(y + 1, 0, 511))) * 0.333f;
    out.set_estimates({{0, 512}, {0, 512}});
    Pipeline pipe(out);
    const FuncGraphInfo dag = analyze_func_graph(pipe, cuda_t, gpu_hw);
    const ScheduleTree base = safe_root_schedule(dag, cuda_t, gpu_hw);

    const ScheduleEstimate est = estimate_schedule(dag, nullptr, base, gpu_hm, tuning);
    const FuncNode *out_n = dag.find_node(out.name());
    const FuncNode *blur_n = dag.find_node(blur.name());
    PGAS_CHECK(out_n != nullptr && blur_n != nullptr);
    const FuncEstimate *out_e = est.find(out_n->topo_index);
    const FuncEstimate *blur_e = est.find(blur_n->topo_index);
    PGAS_CHECK(out_e != nullptr && out_e->realized);
    PGAS_CHECK(blur_e != nullptr && blur_e->realized);
    PGAS_CHECK(out_e->cta_threads == 256);
    PGAS_CHECK(out_e->blocks_per_sm == 6);  // 1536 / 256 = 6 concurrent CTAs/SM
    PGAS_CHECK(out_e->occupancy > 0.99 && out_e->occupancy <= 1.0);
    PGAS_CHECK(out_e->tile_efficiency > 0.99);  // 512 divisible by 16
    PGAS_CHECK(out_e->combined_efficiency > 0.0 && out_e->combined_efficiency <= 1.0);
    PGAS_CHECK(blur_e->reuse_factor >= 3.0);  // 3 vertical stencil taps
    PGAS_CHECK(out_e->arithmetic_intensity > 0.0 && out_e->compile_cost > 0.0);
    PGAS_CHECK(!est.bottleneck_order.empty());

    // Verify `run_tactic_pipeline` attaches the shared `ScheduleEstimate` and materializes proposals.
    bool saw_estimate = false;
    static const auto custom_propose = [](const TacticContext &ctx,
                                          const ScheduleTree &tree,
                                          std::vector<Proposal> &out_p) {
        if (ctx.estimate == nullptr) {
            return;
        }
        for (int idx : ctx.estimate->bottleneck_order) {
            const FuncNode &n = ctx.dag.nodes[static_cast<size_t>(idx)];
            if (const FuncScheduleSpec *s = tree.find_func(n.name); s && s->max_registers() != 64) {
                propose_target_directive_func(
                    out_p, "Test:CapRegs", n,
                    TargetDirective{TargetDirectiveKind::CUDAMaxRegisters, "", 64},
                    -10.0, "test proposal");
                break;
            }
        }
    };
    const TacticDef test_tactic{"TestEstimatePipeline", TacticTrigger::All, custom_propose, nullptr, nullptr};
    TacticRegistry custom_reg;
    custom_reg.register_tactic(test_tactic);
    const TacticContext tctx{dag, nullptr, cuda_t, gpu_hm, tuning};
    const std::vector<ScheduleMove> moves = run_tactic_pipeline(custom_reg, tctx, base, TacticTrigger::All);
    saw_estimate = !moves.empty() && moves[0].tactic_name == "Test:CapRegs";
    PGAS_CHECK(saw_estimate);
    return true;
}

PGAS_TEST(cost_algebra_roofline_parity_and_feature_additivity) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    const TuningConfig tuning;
    const HardwareModel cpu_hm = HardwareModel::from_profile(cpu_t, cpu_hw, tuning);

    const Target cuda_t("x86-64-linux-cuda-cuda_capability_80");
    const HardwareProfile gpu_hw = load_hw_profile("cuda_sm80.json");
    const HardwareModel gpu_hm = HardwareModel::from_profile(cuda_t, gpu_hw, tuning);

    // 1. Verify `derive_roofline_prior_weights` positivity, ordering, and CPU/GPU sync dispatch scaling.
    const auto cpu_prior = derive_roofline_prior_weights(cpu_hm);
    const auto gpu_prior = derive_roofline_prior_weights(gpu_hm);
    for (int k = 0; k < 6; ++k) {
        PGAS_CHECK(std::isfinite(cpu_prior[k]) && cpu_prior[k] > 0.0);
        PGAS_CHECK(std::isfinite(gpu_prior[k]) && gpu_prior[k] > 0.0);
    }
    PGAS_CHECK(cpu_prior[1] <= cpu_prior[2] && cpu_prior[2] <= cpu_prior[3]);
    PGAS_CHECK(gpu_prior[1] <= gpu_prior[2] && gpu_prior[2] <= gpu_prior[3]);
    PGAS_CHECK(std::abs(cpu_prior[0] - 1.0 / cpu_hm.costs.peak_compute_ops_per_ns) <= 1e-12);
    PGAS_CHECK(std::abs(cpu_prior[4] - cpu_hm.costs.per_task_dispatch_ns) <= 1e-12);
    PGAS_CHECK(std::abs(gpu_prior[4] - gpu_hm.costs.launch_or_barrier_ns) <= 1e-12);

    // 2. Build a pipeline with ComputeInline, StoreAtComputeAt, and ComputeRoot stages and check
    //    exact Roofline parity, readonly non-mutation, and StageCostTerms feature additivity.
    Var x("x"), y("y");
    ImageParam in(Float(32), 2, "ca_in");
    in.set_estimates({{0, 512}, {0, 512}});
    Func clamped("ca_clamped"), blur_x("ca_blur_x"), blur_y("ca_blur_y"), out("ca_out");
    clamped(x, y) = in(clamp(x, 0, 511), clamp(y, 0, 511)) * 1.25f;
    blur_x(x, y) = (clamped(x - 1, y) + clamped(x, y) + clamped(x + 1, y)) * 0.333f;
    blur_y(x, y) = (blur_x(x, y - 1) + blur_x(x, y) + blur_x(x, y + 1)) * 0.333f;
    out(x, y) = blur_y(x, y) + 1.0f;
    out.set_estimates({{0, 512}, {0, 512}});
    Pipeline pipe(out);

    const FuncGraphInfo dag = analyze_func_graph(pipe, cpu_t, cpu_hw, tuning);
    PGAS_CHECK(!dag.subgraphs.empty());
    const Subgraph &sg = dag.subgraphs[0];

    ScheduleTree tree = safe_root_schedule(dag, cpu_t, cpu_hw);
    if (FuncScheduleSpec *cs = tree.find_func(clamped.name())) {
        cs->placement = PlacementKind::ComputeInline;
        cs->stages.clear();
    }
    if (FuncScheduleSpec *bxs = tree.find_func(blur_x.name())) {
        bxs->placement = PlacementKind::StoreAtComputeAt;
        bxs->store_at_func = out.name();
        bxs->store_at_var = "pg_yo";
        bxs->compute_at_func = out.name();
        bxs->compute_at_var = "pg_yi";
    }
    if (FuncScheduleSpec *bys = tree.find_func(blur_y.name())) {
        bys->placement = PlacementKind::ComputeAt;
        bys->compute_at_func = out.name();
        bys->compute_at_var = "pg_yi";
        bys->memory_type = MemoryType::Stack;
    }

    const TraceReport trace;
    const SubgraphFootprintPlan plan = compute_subgraph_footprints(tree, dag, trace, sg, cpu_hw);

    ScheduleTree ro_probe = tree;
    for (FuncScheduleSpec &fs : ro_probe.funcs) {
        fs.est_roofline_ns = -42.0;
    }
    const SubgraphCostBreakdown bd_ro = evaluate_subgraph_cost_breakdown_readonly(
        ro_probe, dag, trace, sg, plan, cpu_hm, tuning.pruner);
    for (const FuncScheduleSpec &fs : ro_probe.funcs) {
        PGAS_CHECK(fs.est_roofline_ns == -42.0);
    }

    ScheduleTree cand_algebra = tree;
    const SubgraphCostBreakdown bd = evaluate_subgraph_cost_breakdown(
        cand_algebra, dag, trace, sg, plan, cpu_hm, tuning.pruner, /*annotate_candidate=*/true);

    ScheduleTree cand_hm_rf = tree;
    double rf_hm_ns = 0.0;
    evaluate_roofline_lower_bound(cand_hm_rf, dag, trace, sg, plan, cpu_hm, &rf_hm_ns, tuning.pruner);

    ScheduleTree cand_legacy_rf = tree;
    double rf_legacy_ns = 0.0;
    evaluate_roofline_lower_bound(cand_legacy_rf, dag, trace, sg, plan, cpu_hw,
                                  /*is_gpu=*/false, &rf_legacy_ns, cpu_hm.costs, tuning.pruner);

    PGAS_CHECK(bd.roofline_ns > 0.0);
    PGAS_CHECK(bd.roofline_ns == bd_ro.roofline_ns);
    PGAS_CHECK(bd.roofline_ns == rf_hm_ns);
    PGAS_CHECK(bd.roofline_ns == rf_legacy_ns);
    for (size_t i = 0; i < cand_algebra.funcs.size(); ++i) {
        PGAS_CHECK(cand_algebra.funcs[i].est_roofline_ns == cand_hm_rf.funcs[i].est_roofline_ns);
        PGAS_CHECK(cand_algebra.funcs[i].est_roofline_ns == cand_legacy_rf.funcs[i].est_roofline_ns);
    }

    PGAS_CHECK(bd.per_func.size() == sg.func_indices.size());
    StageCostTerms summed;
    for (const StageCostTerms &st : bd.per_func) {
        const auto feat = st.to_surrogate_features();
        for (double v : feat) {
            PGAS_CHECK(std::isfinite(v) && v >= 0.0);
        }
        summed += st;
    }
    const auto summed_feat = summed.to_surrogate_features();
    const auto total_feat = bd.total.to_surrogate_features();
    for (size_t k = 0; k < 6; ++k) {
        PGAS_CHECK(std::abs(summed_feat[k] - total_feat[k]) <= 1e-9 * (std::max)(1.0, total_feat[k]));
    }
    PGAS_CHECK(total_feat[0] > 0.0 && total_feat[1] > 0.0 && total_feat[3] > 0.0);

    // Verify `ScheduleEstimate` populates `FuncEstimate::cost_terms` consistently.
    const ScheduleEstimate sched_est = estimate_schedule(dag, &trace, tree, cpu_hm, tuning, 0);
    for (size_t pos = 0; pos < sg.func_indices.size(); ++pos) {
        const FuncEstimate *fe = sched_est.find(sg.func_indices[pos]);
        PGAS_CHECK(fe != nullptr);
        PGAS_CHECK(fe->cost_terms.to_surrogate_features() == bd.per_func[pos].to_surrogate_features());
    }
    return true;
}

PGAS_TEST(footprint_invariance_under_loop_variable_renaming) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    Var x("x"), y("y"), c("c");

    ImageParam in(Float(32), 3, "rn_in");
    in.set_estimates({{0, 512}, {0, 512}, {0, 3}});
    Func blur_x("rn_blur_x"), blur_y("rn_blur_y"), out("rn_out");
    blur_x(x, y, c) = (in(clamp(x - 1, 0, 511), y, c) +
                       in(clamp(x, 0, 511), y, c) +
                       in(clamp(x + 1, 0, 511), y, c)) *
                      0.333f;
    blur_y(x, y, c) = (blur_x(x, clamp(y - 1, 0, 511), c) +
                       blur_x(x, clamp(y, 0, 511), c) +
                       blur_x(x, clamp(y + 1, 0, 511), c)) *
                      0.333f;
    out(x, y, c) = blur_y(x, y, c) * 2.0f;
    out.set_estimates({{0, 512}, {0, 512}, {0, 3}});

    Pipeline pipe(out);
    const FuncGraphInfo dag = analyze_func_graph(pipe, cpu_t, cpu_hw);
    PGAS_CHECK(!dag.subgraphs.empty());
    const Subgraph &sg = dag.subgraphs[0];
    const FuncNode *out_n = dag.find_node(out.name());
    const FuncNode *bx_n = dag.find_node(blur_x.name());
    const FuncNode *by_n = dag.find_node(blur_y.name());
    PGAS_CHECK(out_n != nullptr && bx_n != nullptr && by_n != nullptr);
    const std::string vx = out_n->root_bounds[0].var;
    const std::string vy = out_n->root_bounds[1].var;
    const std::string vc = out_n->root_bounds[2].var;

    auto assert_plans_identical = [&](const ScheduleTree &a, const ScheduleTree &b) -> bool {
        const SubgraphFootprintPlan pa = compute_subgraph_footprints(a, dag, TraceReport{}, sg, cpu_hw);
        const SubgraphFootprintPlan pb = compute_subgraph_footprints(b, dag, TraceReport{}, sg, cpu_hw);
        PGAS_CHECK(pa.by_func.size() == pb.by_func.size());
        for (int f_idx : sg.func_indices) {
            const PerFuncFootprint &fa = pa.by_func.at(f_idx);
            const PerFuncFootprint &fb = pb.by_func.at(f_idx);
            PGAS_CHECK(fa.alloc_bytes == fb.alloc_bytes);
            PGAS_CHECK(fa.active_l1_bytes == fb.active_l1_bytes);
            PGAS_CHECK(fa.recompute_rho == fb.recompute_rho);
            PGAS_CHECK(fa.req_tx == fb.req_tx && fa.req_ty == fb.req_ty);
            const FuncNode &fn = dag.nodes[static_cast<size_t>(f_idx)];
            const FuncScheduleSpec *sa = a.spec_for(fn);
            const FuncScheduleSpec *sb = b.spec_for(fn);
            if (sa && sb && sa->placement == PlacementKind::ComputeRoot) {
                const uint64_t trips_a = estimate_parallel_trips(fn, *sa, fa.tile_x, fa.tile_y, false);
                const uint64_t trips_b = estimate_parallel_trips(fn, *sb, fb.tile_x, fb.tile_y, false);
                PGAS_CHECK(trips_a == trips_b && trips_a > 1ULL);
            }
        }
        return true;
    };

    // Case 1: 2D L2 tile + fused outer parallel loop + StoreAtComputeAt sliding window + inner subtile ComputeAt.
    auto make_tiled_schedule = [&](const std::string &xo,
                                   const std::string &xtile,
                                   const std::string &xti,
                                   const std::string &xi,
                                   const std::string &yo,
                                   const std::string &yi,
                                   const std::string &par_grid,
                                   bool with_reorder) {
        ScheduleTree t = safe_root_schedule(dag, cpu_t, cpu_hw);
        FuncScheduleSpec *os = t.find_func(out.name());
        FuncScheduleSpec *bys = t.find_func(blur_y.name());
        FuncScheduleSpec *bxs = t.find_func(blur_x.name());
        StageScheduleSpec ost;
        ost.stage_index = 0;
        ost.splits = {
            {vx, xo, xtile, 128, TailStrategy::ShiftInwards, false},
            {xtile, xti, xi, 8, TailStrategy::ShiftInwards, false},
            {vy, yo, yi, 32, TailStrategy::GuardWithIf, false},
        };
        if (with_reorder) {
            ost.reorder_vars = {xi, xti, yi, vc, xo, yo};
        }
        ost.fuses = {{xo, yo, par_grid}};
        ost.bindings = {
            {xi, LoopAnnotation::Vectorize, false},
            {par_grid, LoopAnnotation::Parallel, false},
        };
        os->tile_x = 128;
        os->tile_y = 32;
        os->stages = {ost};

        bxs->placement = PlacementKind::StoreAtComputeAt;
        bxs->store_at_func = out.name();
        bxs->store_at_var = par_grid;
        bxs->compute_at_func = out.name();
        bxs->compute_at_var = yi;

        bys->placement = PlacementKind::ComputeAt;
        bys->compute_at_func = out.name();
        bys->compute_at_var = xti;
        bys->memory_type = MemoryType::Auto;
        return t;
    };

    const ScheduleTree pg_named = make_tiled_schedule(
        "pg_xo", "pg_xtile", "pg_xti", "pg_xi", "pg_yo", "pg_yi", "pg_tile", /*with_reorder=*/true);
    const ScheduleTree user_named = make_tiled_schedule(
        "u_col", "u_sub_w", "u_strip", "u_lane", "u_band", "u_scan", "u_outer_grid", /*with_reorder=*/true);
    PGAS_CHECK(assert_plans_identical(pg_named, user_named));

    // Also verify empty `reorder_vars` path (`simulate_stage_loops` order without `reorder_vars`).
    const ScheduleTree pg_no_reorder = make_tiled_schedule(
        "pg_xo", "pg_xtile", "pg_xti", "pg_xi", "pg_yo", "pg_yi", "pg_fused", /*with_reorder=*/false);
    const ScheduleTree user_no_reorder = make_tiled_schedule(
        "u_col", "u_sub_w", "u_strip", "u_lane", "u_band", "u_scan", "u_outer_grid", /*with_reorder=*/false);
    PGAS_CHECK(assert_plans_identical(pg_no_reorder, user_no_reorder));

    // Case 2: 1D vector-strip inner subtile `ComputeAt` (`pg_xo` vs `u_strip` with `MemoryType::Auto`
    // and multi-row stencil `blur_x` so `alloc_y > 1` tests inner-subtile `active_l1_bytes == alloc_bytes`).
    auto make_subtile_schedule = [&](const std::string &xo,
                                     const std::string &xi,
                                     const std::string &yo,
                                     const std::string &yi,
                                     const std::string &fused_par) {
        ScheduleTree t = safe_root_schedule(dag, cpu_t, cpu_hw);
        FuncScheduleSpec *os = t.find_func(out.name());
        FuncScheduleSpec *bys = t.find_func(blur_y.name());
        FuncScheduleSpec *bxs = t.find_func(blur_x.name());
        StageScheduleSpec ost;
        ost.stage_index = 0;
        ost.splits = {
            {vx, xo, xi, 8, TailStrategy::ShiftInwards, false},
            {vy, yo, yi, 32, TailStrategy::GuardWithIf, false},
        };
        ost.reorder_vars = {xi, xo, yi, yo, vc};
        ost.fuses = {{yo, vc, fused_par}};
        ost.bindings = {
            {xi, LoopAnnotation::Vectorize, false},
            {fused_par, LoopAnnotation::Parallel, false},
        };
        os->tile_x = 8;
        os->tile_y = 32;
        os->stages = {ost};

        bys->placement = PlacementKind::ComputeInline;
        bys->stages.clear();

        bxs->placement = PlacementKind::ComputeAt;
        bxs->compute_at_func = out.name();
        bxs->compute_at_var = xo;
        bxs->memory_type = MemoryType::Auto;
        return t;
    };

    const ScheduleTree sub_pg = make_subtile_schedule("pg_xo", "pg_xi", "pg_yo", "pg_yi", "pg_fused");
    const ScheduleTree sub_user = make_subtile_schedule("u_strip", "u_vec", "u_col", "u_row", "u_outer_grid");
    PGAS_CHECK(assert_plans_identical(sub_pg, sub_user));
    const SubgraphFootprintPlan sub_plan = compute_subgraph_footprints(sub_user, dag, TraceReport{}, sg, cpu_hw);
    const PerFuncFootprint &bx_fp = sub_plan.by_func.at(bx_n->topo_index);
    PGAS_CHECK(bx_fp.alloc_bytes > 0 && bx_fp.active_l1_bytes == bx_fp.alloc_bytes);
    return true;
}

PGAS_TEST(pruner_tiebreak_is_func_name_invariant_and_prefers_lower_onchip_traffic) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    Var x("x"), y("y");

    Func mid_a("alpha_mid"), out_a("alpha_out");
    mid_a(x, y) = cast<float>((x * 3 + y) & 255) * 0.333f;
    out_a(x, y) = (mid_a(x, y - 1) + mid_a(x, y) + mid_a(x, y + 1)) * 0.333f;
    out_a.set_estimates({{0, 512}, {0, 512}});
    Pipeline pipe_a(out_a);

    // Advance Halide's unique-name counters so `zzz_mid` / `zzz_out` receive `$99` suffixes.
    for (int i = 0; i < 99; ++i) {
        Func dummy_mid("zzz_mid"), dummy_out("zzz_out");
        (void)dummy_mid;
        (void)dummy_out;
    }
    Func mid_b("zzz_mid"), out_b("zzz_out");
    PGAS_CHECK(mid_b.name().find('$') != std::string::npos);
    PGAS_CHECK(out_b.name().find('$') != std::string::npos);
    mid_b(x, y) = cast<float>((x * 3 + y) & 255) * 0.333f;
    out_b(x, y) = (mid_b(x, y - 1) + mid_b(x, y) + mid_b(x, y + 1)) * 0.333f;
    out_b.set_estimates({{0, 512}, {0, 512}});
    Pipeline pipe_b(out_b);

    const FuncGraphInfo dag_a = analyze_func_graph(pipe_a, cpu_t, cpu_hw);
    const FuncGraphInfo dag_b = analyze_func_graph(pipe_b, cpu_t, cpu_hw);
    PGAS_CHECK(!dag_a.subgraphs.empty() && dag_a.subgraphs.size() == dag_b.subgraphs.size());
    const Subgraph &sg_a = dag_a.subgraphs[0];
    const Subgraph &sg_b = dag_b.subgraphs[0];

    // 1. Equal-Roofline tie broken by lower on-chip L1/L2 traffic (`StoreAtComputeAt` sliding
    //    window `recompute_rho == 1` vs per-row `ComputeAt` `recompute_rho == 3` on a DRAM-bound
    //    subgraph where `dram_transfer_ns > compute_side_ns`).
    auto make_fused_schedule = [&](const FuncGraphInfo &dag,
                                   const std::string &mid_name,
                                   const std::string &out_name,
                                   bool sliding_window) {
        ScheduleTree t = safe_root_schedule(dag, cpu_t, cpu_hw);
        const FuncNode *mn = dag.find_node(mid_name);
        const FuncNode *on = dag.find_node(out_name);
        FuncScheduleSpec *ms = t.find_func(mid_name);
        FuncScheduleSpec *os = t.find_func(out_name);
        StageScheduleSpec ost;
        ost.stage_index = 0;
        ost.splits = {
            {on->root_bounds[0].var, "pg_xo", "pg_xi", 8, TailStrategy::ShiftInwards, false},
            {on->root_bounds[1].var, "pg_yo", "pg_yi", 16, TailStrategy::ShiftInwards, false},
        };
        ost.reorder_vars = {"pg_xi", "pg_xo", "pg_yi", "pg_yo"};
        ost.bindings = {
            {"pg_xi", LoopAnnotation::Vectorize, false},
            {"pg_yo", LoopAnnotation::Parallel, false},
        };
        os->tile_x = 512;
        os->tile_y = 16;
        os->stages = {ost};

        StageScheduleSpec mst;
        mst.stage_index = 0;
        mst.splits = {
            {mn->root_bounds[0].var, "pg_mxo", "pg_mxi", 8, TailStrategy::ShiftInwards, false},
        };
        mst.reorder_vars = {"pg_mxi", "pg_mxo", mn->root_bounds[1].var};
        mst.bindings = {{"pg_mxi", LoopAnnotation::Vectorize, false}};
        ms->stages = {mst};
        ms->memory_type = MemoryType::Stack;
        if (sliding_window) {
            ms->placement = PlacementKind::StoreAtComputeAt;
            ms->store_at_func = out_name;
            ms->store_at_var = "__root";
            ms->compute_at_func = out_name;
            ms->compute_at_var = "pg_yi";
            ms->fold_storage = {mn->root_bounds[1].var, 4, true};
        } else {
            ms->placement = PlacementKind::ComputeAt;
            ms->compute_at_func = out_name;
            ms->compute_at_var = "pg_yo";
        }
        os->stages[0].bindings = {
            {"pg_xi", LoopAnnotation::Vectorize, false},
            {"pg_yo", LoopAnnotation::Parallel, false},
        };
        return t;
    };

    ScheduleTree low_a = make_fused_schedule(dag_a, mid_a.name(), out_a.name(), /*sliding_window=*/true);
    ScheduleTree high_a = make_fused_schedule(dag_a, mid_a.name(), out_a.name(), /*sliding_window=*/false);
    ScheduleTree low_b = make_fused_schedule(dag_b, mid_b.name(), out_b.name(), /*sliding_window=*/true);
    ScheduleTree high_b = make_fused_schedule(dag_b, mid_b.name(), out_b.name(), /*sliding_window=*/false);

    PGAS_CHECK(low_a.structural_hash() != low_b.structural_hash());
    PGAS_CHECK(compute_name_free_schedule_hash(low_a, dag_a, &sg_a) ==
               compute_name_free_schedule_hash(low_b, dag_b, &sg_b));
    PGAS_CHECK(compute_name_free_schedule_hash(high_a, dag_a, &sg_a) ==
               compute_name_free_schedule_hash(high_b, dag_b, &sg_b));
    PGAS_CHECK(compute_name_free_schedule_hash(low_a, dag_a, &sg_a) !=
               compute_name_free_schedule_hash(high_a, dag_a, &sg_a));

    ScheduleTree probe_low = low_a;
    ScheduleTree probe_high = high_a;
    const PruneDecision dec_low = evaluate_and_prune_subgraph(probe_low, dag_a, TraceReport{}, 0, cpu_t, cpu_hw);
    const PruneDecision dec_high = evaluate_and_prune_subgraph(probe_high, dag_a, TraceReport{}, 0, cpu_t, cpu_hw);
    PGAS_CHECK(dec_low.feasible && dec_high.feasible);
    PGAS_CHECK(dec_low.roofline_lower_bound_ns == dec_high.roofline_lower_bound_ns);
    PGAS_CHECK(dec_low.onchip_traffic_ns > 0.0 && dec_low.onchip_traffic_ns < dec_high.onchip_traffic_ns);

    // Lower on-chip traffic wins on both pipelines even when the higher-traffic schedule comes first.
    const auto pair_ranked_a = filter_and_rank_candidates(
        {high_a, low_a}, dag_a, TraceReport{}, 0, cpu_t, cpu_hw, /*keep_top_k=*/2);
    const auto pair_ranked_b = filter_and_rank_candidates(
        {high_b, low_b}, dag_b, TraceReport{}, 0, cpu_t, cpu_hw, /*keep_top_k=*/2);
    PGAS_CHECK(pair_ranked_a.size() == 2 && pair_ranked_b.size() == 2);
    PGAS_CHECK(pair_ranked_a[0].find_func(mid_a.name())->placement == PlacementKind::StoreAtComputeAt);
    PGAS_CHECK(pair_ranked_b[0].find_func(mid_b.name())->placement == PlacementKind::StoreAtComputeAt);

    // 2. Exact `(roofline_ns, onchip_traffic_ns)` tie broken deterministically by `name_free_hash`
    //    regardless of Func names or candidate input order.
    auto make_order_variant = [&](const FuncGraphInfo &dag,
                                  const std::string &mid_name,
                                  const std::string &out_name,
                                  bool swap_inner_outer) {
        ScheduleTree t = safe_root_schedule(dag, cpu_t, cpu_hw);
        const FuncNode *on = dag.find_node(out_name);
        FuncScheduleSpec *ms = t.find_func(mid_name);
        FuncScheduleSpec *os = t.find_func(out_name);
        ms->placement = PlacementKind::ComputeInline;
        ms->stages.clear();
        StageScheduleSpec ost;
        ost.stage_index = 0;
        ost.splits = {
            {on->root_bounds[0].var, "pg_xo", "pg_xi", 8, TailStrategy::ShiftInwards, false},
            {on->root_bounds[1].var, "pg_yo", "pg_yi", 16, TailStrategy::ShiftInwards, false},
        };
        ost.reorder_vars = swap_inner_outer ?
                               std::vector<std::string>{"pg_xi", "pg_yi", "pg_xo", "pg_yo"} :
                               std::vector<std::string>{"pg_xi", "pg_xo", "pg_yi", "pg_yo"};
        ost.bindings = {
            {"pg_xi", LoopAnnotation::Vectorize, false},
            {"pg_yo", LoopAnnotation::Parallel, false},
        };
        os->tile_x = 8;
        os->tile_y = 16;
        os->stages = {ost};
        return t;
    };

    const ScheduleTree ord0_a = make_order_variant(dag_a, mid_a.name(), out_a.name(), false);
    const ScheduleTree ord1_a = make_order_variant(dag_a, mid_a.name(), out_a.name(), true);
    const ScheduleTree ord0_b = make_order_variant(dag_b, mid_b.name(), out_b.name(), false);
    const ScheduleTree ord1_b = make_order_variant(dag_b, mid_b.name(), out_b.name(), true);
    PGAS_CHECK(compute_name_free_schedule_hash(ord0_a, dag_a, &sg_a) !=
               compute_name_free_schedule_hash(ord1_a, dag_a, &sg_a));
    const auto tie_ranked_a = filter_and_rank_candidates(
        {ord0_a, ord1_a}, dag_a, TraceReport{}, 0, cpu_t, cpu_hw, /*keep_top_k=*/2);
    const auto tie_ranked_b = filter_and_rank_candidates(
        {ord1_b, ord0_b}, dag_b, TraceReport{}, 0, cpu_t, cpu_hw, /*keep_top_k=*/2);
    PGAS_CHECK(tie_ranked_a.size() == 2 && tie_ranked_b.size() == 2);
    for (size_t i = 0; i < 2; ++i) {
        PGAS_CHECK(compute_name_free_schedule_hash(tie_ranked_a[i], dag_a, &sg_a) ==
                   compute_name_free_schedule_hash(tie_ranked_b[i], dag_b, &sg_b));
    }

    // 3. Full candidate enumeration + pruning produces identical ranked order across both pipelines.
    auto cands_a = enumerate_subgraph_candidates(dag_a, TraceReport{}, 0, cpu_t, cpu_hw, 16, 8);
    auto cands_b = enumerate_subgraph_candidates(dag_b, TraceReport{}, 0, cpu_t, cpu_hw, 16, 8);
    PGAS_CHECK(!cands_a.empty() && cands_a.size() == cands_b.size());
    for (size_t i = 0; i < cands_a.size(); ++i) {
        PGAS_CHECK(cands_a[i].structural_hash() != cands_b[i].structural_hash());
        PGAS_CHECK(compute_name_free_schedule_hash(cands_a[i], dag_a, &sg_a) ==
                   compute_name_free_schedule_hash(cands_b[i], dag_b, &sg_b));
    }

    const auto ranked_a = filter_and_rank_candidates(
        std::move(cands_a), dag_a, TraceReport{}, 0, cpu_t, cpu_hw, /*keep_top_k=*/8);
    const auto ranked_b = filter_and_rank_candidates(
        std::move(cands_b), dag_b, TraceReport{}, 0, cpu_t, cpu_hw, /*keep_top_k=*/8);
    PGAS_CHECK(!ranked_a.empty() && ranked_a.size() == ranked_b.size());
    for (size_t i = 0; i < ranked_a.size(); ++i) {
        PGAS_CHECK(compute_name_free_schedule_hash(ranked_a[i], dag_a, &sg_a) ==
                   compute_name_free_schedule_hash(ranked_b[i], dag_b, &sg_b));
    }
    return true;
}

}  // namespace
