// Unit tests for ScheduleState.

#include "pgas_test_util.h"

#include "analysis/Dataflow.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Model.h"
#include "schedule/RealizationTree.h"
#include "schedule/Simulation.h"
#include "search/FusionGroups.h"
#include "search/Pruner.h"
#include "synthesis/Candidates.h"
#include "tactics/TacticSupport.h"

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

    ScheduleSimulation diag = simulate_schedule(dag, nullptr, tree, gpu_hm);
    PGAS_CHECK(diag.legal);
    // Single stage is ~(34x18)*4 = 2448 B; two simultaneous stages = ~4900 B > 4608 B budget,
    // while three summed naively would be ~7300 B. Verify exact footprint & broken-anchor detection.
    const EvaluatedFuncState &s2_st = diag.funcs[dag.find_node(s2.name())->topo_index];
    PGAS_CHECK(s2_st.compute_box.size() == 2 && s2_st.compute_box[0] == 34 && s2_st.compute_box[1] == 16);
    PGAS_CHECK(diag.total_runtime_ns > 0.0);

    // Invalid compute_at_var is caught cleanly by ScheduleState::simulate_schedule.
    ScheduleTree bad = tree;
    bad.find_func(s1.name())->compute_at_var = "nonexistent_loop_var";
    ScheduleSimulation bad_diag = simulate_schedule(dag, nullptr, bad, gpu_hm);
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
        ScheduleSimulation diag = simulate_schedule(dag, nullptr, tree, cpu_hm);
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
    ScheduleSimulation diag = simulate_schedule(dag, nullptr, tree, cpu_hm);
    const int ai = dag.find_node(a.name())->topo_index;
    const int bi = dag.find_node(b.name())->topo_index;
    const int ci = dag.find_node(c.name())->topo_index;
    const int64_t expected_ops = total_node_alu_ops(dag.nodes[ai]) +
                                 total_node_alu_ops(dag.nodes[bi]) +
                                 total_node_alu_ops(dag.nodes[ci]);
    PGAS_CHECK(diag.funcs[ci].realized_ast_ops == expected_ops);
    return true;
}

PGAS_TEST(canonical_group_sinks_parity_across_inline_root_extern_and_wrappers) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    const HardwareModel cpu_hm = HardwareModel::from_profile(cpu_t, cpu_hw);
    Var x("x"), y("y");

    ImageParam in(Float(32), 2, "cgs_in");
    in.set_estimates({{0, 64}, {0, 64}});
    Func clamped = BoundaryConditions::repeat_edge(in, {{0, 64}, {0, 64}});

    Func inl("cgs_inl"), root_mid("cgs_root_mid"), ext("cgs_ext");
    Func nested_a("cgs_nested_a"), nested_b("cgs_nested_b"), out1("cgs_out1"), out2("cgs_out2");

    inl(x, y) = clamped(x, y) * 2.0f;
    root_mid(x, y) = inl(x, y) + 1.0f;
    ext.define_extern("cgs_dummy_extern", {root_mid}, Float(32), 2);
    nested_a(x, y) = ext(x, y) * 0.5f;
    nested_b(x, y) = nested_a(x, clamp(y - 1, 0, 63)) + nested_a(x, y);
    out1(x, y) = nested_b(x, y) + 3.0f;
    out2(x, y) = root_mid(x, y) * 4.0f;
    out1.set_estimates({{0, 64}, {0, 64}});
    out2.set_estimates({{0, 64}, {0, 64}});

    Pipeline p({out1, out2});
    FuncGraphInfo dag = analyze_func_graph(p, cpu_t, cpu_hw);

    int im_wrap_idx = -1;
    for (const FuncNode &fn : dag.nodes) {
        if (fn.is_wrapper && fn.producers.empty()) {
            im_wrap_idx = fn.topo_index;
            break;
        }
    }
    PGAS_CHECK(im_wrap_idx >= 0);

    const int inl_idx = dag.find_node(inl.name())->topo_index;
    const int root_mid_idx = dag.find_node(root_mid.name())->topo_index;
    const int ext_idx = dag.find_node(ext.name())->topo_index;
    const int nested_a_idx = dag.find_node(nested_a.name())->topo_index;
    const int nested_b_idx = dag.find_node(nested_b.name())->topo_index;
    const int out1_idx = dag.find_node(out1.name())->topo_index;
    const int out2_idx = dag.find_node(out2.name())->topo_index;

    ScheduleTree tree = generate_baseline_schedule(dag, cpu_t, cpu_hw);
    tree.funcs[im_wrap_idx].placement = PlacementKind::ComputeInline;
    tree.funcs[im_wrap_idx].clear_anchors();
    tree.funcs[inl_idx].placement = PlacementKind::ComputeInline;
    tree.funcs[inl_idx].clear_anchors();
    tree.funcs[root_mid_idx].placement = PlacementKind::ComputeRoot;
    tree.funcs[root_mid_idx].clear_anchors();

    // Even if an `extern` Func's spec is non-root, its canonical sink must remain itself.
    tree.funcs[ext_idx].placement = PlacementKind::ComputeAt;
    tree.funcs[ext_idx].compute_at_func = out1.name();
    tree.funcs[ext_idx].compute_at_var = "y";

    // Two-hop transitive chain: `nested_a -> nested_b -> out1`.
    tree.funcs[nested_b_idx].placement = PlacementKind::StoreAtComputeAt;
    tree.funcs[nested_b_idx].store_at_func = out1.name();
    tree.funcs[nested_b_idx].store_at_var = "y";
    tree.funcs[nested_b_idx].compute_at_func = out1.name();
    tree.funcs[nested_b_idx].compute_at_var = "y";

    tree.funcs[nested_a_idx].placement = PlacementKind::ComputeAt;
    tree.funcs[nested_a_idx].compute_at_func = nested_b.name();
    tree.funcs[nested_a_idx].compute_at_var = "y";

    tree.funcs[out1_idx].placement = PlacementKind::ComputeRoot;
    tree.funcs[out1_idx].compute_with_func = out2.name();
    tree.funcs[out1_idx].compute_with_var = "y";
    tree.funcs[out2_idx].placement = PlacementKind::ComputeRoot;

    const std::vector<FuncId> canon = resolve_canonical_group_sinks(dag, tree);
    const std::vector<int> fg_sinks = group_sinks(dag, tree);
    const std::vector<int> rh_sinks = root_host_indices(dag, tree);
    PGAS_CHECK(canon.size() == dag.nodes.size());
    PGAS_CHECK(fg_sinks.size() == canon.size() && rh_sinks.size() == canon.size());
    for (size_t i = 0; i < canon.size(); ++i) {
        PGAS_CHECK(fg_sinks[i] == canon[i]);
        PGAS_CHECK(rh_sinks[i] == canon[i]);
    }
    PGAS_CHECK(canon[im_wrap_idx] == kInlinedGroupSink);
    PGAS_CHECK(canon[inl_idx] == kInlinedGroupSink);
    PGAS_CHECK(canon[root_mid_idx] == root_mid_idx);
    PGAS_CHECK(canon[ext_idx] == ext_idx);
    PGAS_CHECK(canon[nested_b_idx] == out1_idx);
    PGAS_CHECK(canon[nested_a_idx] == out1_idx);
    PGAS_CHECK(canon[out1_idx] == out1_idx);
    PGAS_CHECK(canon[out2_idx] == out2_idx);

    const RealizationTree rt = build_realization_tree(dag, nullptr, tree, cpu_hm);
    const FusionGroupNode *g1 = rt.group_for_func(out1_idx);
    const FusionGroupNode *g2 = rt.group_for_func(out2_idx);
    PGAS_CHECK(g1 != nullptr && g2 != nullptr);
    PGAS_CHECK(g1->compute_with_peers == std::vector<FuncId>{out2_idx});
    PGAS_CHECK(g2->compute_with_peers == std::vector<FuncId>{out1_idx});

    // Sparse `ScheduleTree` omitting `_im` wrapper and `ext`, plus a broken `ComputeAt` cycle.
    ScheduleTree sparse_tree;
    for (const FuncScheduleSpec &fs : tree.funcs) {
        if (fs.func_index == im_wrap_idx || fs.func_index == ext_idx) {
            continue;
        }
        FuncScheduleSpec copy = fs;
        if (copy.func_index == nested_a_idx) {
            copy.compute_at_func = nested_b.name();
        } else if (copy.func_index == nested_b_idx) {
            copy.compute_at_func = nested_a.name();
        }
        sparse_tree.funcs.push_back(std::move(copy));
    }
    const std::vector<FuncId> sparse_canon = resolve_canonical_group_sinks(dag, sparse_tree);
    const std::vector<int> sparse_fg = group_sinks(dag, sparse_tree);
    const std::vector<int> sparse_rh = root_host_indices(dag, sparse_tree);
    for (size_t i = 0; i < sparse_canon.size(); ++i) {
        PGAS_CHECK(sparse_fg[i] == sparse_canon[i]);
        PGAS_CHECK(sparse_rh[i] == sparse_canon[i]);
    }
    PGAS_CHECK(sparse_canon[im_wrap_idx] == kInlinedGroupSink);
    PGAS_CHECK(sparse_canon[ext_idx] == ext_idx);
    PGAS_CHECK(sparse_canon[nested_a_idx] >= 0 && sparse_canon[nested_b_idx] >= 0);
    return true;
}

PGAS_TEST(realization_tree_visitor_loop_provenance_staging_and_edges) {
    Var x("x"), y("y");
    ImageParam in(Float(32), 2, "rtv_in");
    ImageParam wgt(Float(32), 2, "rtv_wgt");
    in.set_estimates({{0, 64}, {0, 64}});
    wgt.set_estimates({{0, 16}, {0, 64}});

    Func src("rtv_src"), inl_blur("rtv_inl_blur"), clone_cons("rtv_clone_cons");
    Func lane_acc("rtv_lane_acc"), conv("rtv_conv"), out("rtv_out");
    RDom rk(0, 16, "rk");

    src(x, y) = in(clamp(x, 0, 63), clamp(y, 0, 63)) * 1.25f;
    inl_blur(x, y) = src(x - 1, y) + src(x + 1, y);
    clone_cons(x, y) = src(x, y) + 2.0f;
    lane_acc(x, y) = inl_blur(x, y) * 0.5f;
    conv(x, y) = 0.0f;
    conv(x, y) += lane_acc(x, y) * wgt(rk, clamp(y, 0, 63));
    out(x, y) = conv(x, y) + clone_cons(x, y);
    out.set_estimates({{0, 64}, {0, 64}});

    Pipeline p(out);
    const Target cuda_t("x86-64-linux-cuda-cuda_capability_80");
    const HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t, false);
    const HardwareModel gpu_hm = HardwareModel::from_profile(cuda_t, gpu_hw);
    FuncGraphInfo dag = analyze_func_graph(p, cuda_t, gpu_hw);

    const int src_idx = dag.find_node(src.name())->topo_index;
    const int inl_idx = dag.find_node(inl_blur.name())->topo_index;
    const int clone_cons_idx = dag.find_node(clone_cons.name())->topo_index;
    const int lane_acc_idx = dag.find_node(lane_acc.name())->topo_index;
    const int conv_idx = dag.find_node(conv.name())->topo_index;
    const int out_idx = dag.find_node(out.name())->topo_index;

    ScheduleTree tree = safe_root_schedule(dag, cuda_t, gpu_hw);
    tree.funcs[inl_idx].placement = PlacementKind::ComputeInline;
    tree.funcs[inl_idx].stages.clear();
    tree.funcs[inl_idx].clear_anchors();

    // Configure `conv` stage 0 with single-dim split+refuse (`origin_dim == 0, mask == 0x1`)
    // and multi-dim fuse (`origin_dim == -1, mask == 0x3`), plus `GPULane` and `GPUThread`.
    {
        StageScheduleSpec s0;
        s0.stage_index = 0;
        s0.splits.push_back({"x", "blk_x", "sub_x", 32, TailStrategy::GuardWithIf, false});
        s0.splits.push_back({"sub_x", "re_xo", "re_xi", 8, TailStrategy::GuardWithIf, false});
        s0.splits.push_back({"y", "blk_y", "thr_y", 8, TailStrategy::GuardWithIf, false});
        s0.fuses.push_back({"re_xi", "re_xo", "lane_x"});
        s0.fuses.push_back({"blk_x", "blk_y", "grid_xy"});
        s0.reorder_vars = {"lane_x", "thr_y", "grid_xy"};
        s0.bindings = {{"lane_x", LoopAnnotation::GPULane, false},
                       {"thr_y", LoopAnnotation::GPUThread, false},
                       {"grid_xy", LoopAnnotation::GPUBlock, false}};

        StageScheduleSpec s1;
        s1.stage_index = 1;
        s1.splits.push_back({"x", "u_bx", "u_lx", 32, TailStrategy::GuardWithIf, false});
        s1.splits.push_back({"y", "u_by", "u_ty", 8, TailStrategy::GuardWithIf, false});
        s1.splits.push_back({"rk", "r_step", "r_unr", 4, TailStrategy::GuardWithIf, true});
        s1.reorder_vars = {"r_unr", "u_lx", "u_ty", "r_step", "u_bx", "u_by"};
        s1.bindings = {{"r_unr", LoopAnnotation::Unroll, true},
                       {"u_lx", LoopAnnotation::GPULane, false},
                       {"u_ty", LoopAnnotation::GPUThread, false},
                       {"u_bx", LoopAnnotation::GPUBlock, false},
                       {"u_by", LoopAnnotation::GPUBlock, false}};

        tree.funcs[conv_idx].placement = PlacementKind::ComputeRoot;
        tree.funcs[conv_idx].stages = {s0, s1};
    }

    // Attach `lane_acc` inside `conv.lane_x` (`WarpCooperative`, `Register`).
    tree.funcs[lane_acc_idx].placement = PlacementKind::ComputeAt;
    tree.funcs[lane_acc_idx].compute_at_func = conv.name();
    tree.funcs[lane_acc_idx].compute_at_var = "lane_x";
    tree.funcs[lane_acc_idx].memory_type = MemoryType::Register;
    tree.funcs[lane_acc_idx].stages = {StageScheduleSpec{}};

    // Configure `clone_cons` on CPU-like serial/vector loops with `SMEStreaming` to test scopes/roles.
    {
        StageScheduleSpec cs0;
        cs0.stage_index = 0;
        cs0.splits.push_back({"y", "c_yo", "c_yi", 16, TailStrategy::GuardWithIf, false});
        cs0.splits.push_back({"x", "c_xo", "c_xi", 4, TailStrategy::GuardWithIf, false});
        cs0.reorder_vars = {"c_xi", "c_xo", "c_yi", "c_yo"};
        cs0.bindings = {{"c_xi", LoopAnnotation::Vectorize, false}};
        add_target_directive(cs0.target_directives,
                             TargetDirective{TargetDirectiveKind::SMEStreaming, "c_yo", 0});
        tree.funcs[clone_cons_idx].placement = PlacementKind::ComputeRoot;
        tree.funcs[clone_cons_idx].stages = {cs0};
    }

    // Add `WrapEdge` (`GPUSharedAsync` into `lane_acc` at `conv.grid_xy`, 16x16 > 32x8 on dim 1)
    // and `SplitCone` (`Stack` into `clone_cons` at `c_yi`) on `src`.
    {
        StagingSpec wrap;
        wrap.kind = StagingKind::WrapEdge;
        wrap.consumer_funcs = {lane_acc.name()};
        wrap.anchor_func = conv.name();
        wrap.compute_at_var = "grid_xy";
        wrap.memory_type = MemoryType::GPUSharedAsync;
        wrap.bx = 16;
        wrap.by = 16;
        wrap.est_bytes = 2048;

        StagingSpec split_cone;
        split_cone.kind = StagingKind::SplitCone;
        split_cone.consumer_funcs = {clone_cons.name()};
        split_cone.anchor_func = clone_cons.name();
        split_cone.compute_at_var = "c_yi";
        split_cone.memory_type = MemoryType::Stack;
        split_cone.est_bytes = 256;

        tree.funcs[src_idx].stagings = {wrap, split_cone};
    }

    // Verify `simulate_stage_loops` and `stage_scope_path` loop provenance directly.
    const SimulatedStage sim0 =
        simulate_stage_loops(dag.nodes[conv_idx], nullptr, tree.funcs[conv_idx].stages[0]);
    PGAS_CHECK(sim0.valid && sim0.inner_to_outer.size() == 3);
    const auto scope0 = stage_scope_path(dag.nodes[conv_idx], sim0, {});
    PGAS_CHECK(scope0.size() == 3);
    PGAS_CHECK(scope0[0].var_name == "grid_xy" && scope0[0].origin_dim == -1 &&
               scope0[0].origin_dim_mask == 0x3u);
    PGAS_CHECK(scope0[1].var_name == "thr_y" && scope0[1].origin_dim == 1 &&
               scope0[1].origin_dim_mask == 0x2u);
    PGAS_CHECK(scope0[2].var_name == "lane_x" && scope0[2].origin_dim == 0 &&
               scope0[2].origin_dim_mask == 0x1u);

    const RealizationTree rt = build_realization_tree(dag, nullptr, tree, gpu_hm);

    size_t visited_groups = 0;
    size_t visited_instances = 0;
    size_t visited_loops = 0;
    size_t visited_edges = 0;
    bool saw_wrap_edge_inst = false;
    bool saw_split_cone_inst = false;
    bool saw_split_cone_edge = false;
    bool saw_composed_blur_edge = false;

    bool visitor_checks_ok = true;
    auto vcheck = [&](bool cond, int line) {
        if (!cond) {
            std::cerr << "VISITOR CHECK FAILED at " << __FILE__ << ":" << line << "\n";
            visitor_checks_ok = false;
        }
    };

    visit_realization_tree(
        rt,
        [&](const FusionGroupNode &gn) {
            ++visited_groups;
            if (gn.sink_func == conv_idx) {
                vcheck(gn.uses_gpu, __LINE__);
                vcheck(gn.inlined_members.test(inl_idx), __LINE__);
                vcheck(gn.realized_members.test(conv_idx) && gn.realized_members.test(lane_acc_idx), __LINE__);
                vcheck(gn.max_gpu_threads[0] == 32 && gn.max_gpu_threads[1] == 16 &&
                           gn.max_gpu_threads[2] == 1,
                       __LINE__);
                vcheck(gn.peak_shared_bytes >= 2048, __LINE__);
            }
        },
        [&](const StageInstanceNode &sn) {
            ++visited_instances;
            if (sn.func_id == lane_acc_idx && sn.kind == StageInstanceKind::PureStage) {
                vcheck(sn.memory_tier == MemoryTierId::Register, __LINE__);
                vcheck(sn.active_scope == ExecutionScope::WarpCooperative, __LINE__);
            }
            if (sn.func_id == src_idx && sn.kind == StageInstanceKind::WrapEdge) {
                saw_wrap_edge_inst = true;
                vcheck(sn.memory_tier == MemoryTierId::GPUSharedAsync, __LINE__);
                vcheck(sn.active_scope == ExecutionScope::BlockOrCore, __LINE__);
                vcheck(sn.gpu_threads == (std::array<int, 3>{16, 16, 1}), __LINE__);
            }
            if (sn.func_id == src_idx && sn.kind == StageInstanceKind::SplitCone) {
                saw_split_cone_inst = true;
                vcheck(sn.memory_tier == MemoryTierId::CPUStack, __LINE__);
                vcheck(sn.active_scope == ExecutionScope::ClusterStreaming, __LINE__);
            }
        },
        [&](const LoopLevelNode &ln) {
            ++visited_loops;
            if (ln.owner_func == conv_idx && ln.stage_index == 0) {
                if (ln.var_name == "grid_xy") {
                    vcheck(ln.origin_dim == -1 && ln.origin_dim_mask == 0x3u, __LINE__);
                    vcheck(ln.touches_pure_dim(0) && ln.touches_pure_dim(1), __LINE__);
                    vcheck(ln.exec_scope == ExecutionScope::BlockOrCore, __LINE__);
                    vcheck(ln.role == LoopRole::GridOuter, __LINE__);
                } else if (ln.var_name == "thr_y") {
                    vcheck(ln.origin_dim == 1 && ln.origin_dim_mask == 0x2u, __LINE__);
                    vcheck(ln.exec_scope == ExecutionScope::Thread, __LINE__);
                    vcheck(ln.role == LoopRole::SubgroupOrLane, __LINE__);
                } else if (ln.var_name == "lane_x") {
                    vcheck(ln.origin_dim == 0 && ln.origin_dim_mask == 0x1u, __LINE__);
                    vcheck(ln.exec_scope == ExecutionScope::WarpCooperative, __LINE__);
                    vcheck(ln.role == LoopRole::SubgroupOrLane, __LINE__);
                }
            }
            if (ln.owner_func == conv_idx && ln.stage_index == 1) {
                if (ln.var_name == "r_step") {
                    vcheck(ln.is_rvar && ln.origin_dim == -1 && ln.origin_dim_mask == 0u, __LINE__);
                    vcheck(ln.step_extent == 4 && ln.role == LoopRole::ReductionOuter, __LINE__);
                } else if (ln.var_name == "r_unr") {
                    vcheck(ln.is_rvar && ln.role == LoopRole::VectorOrUnroll, __LINE__);
                }
            }
            if (ln.owner_func == clone_cons_idx && ln.stage_index == 0) {
                if (ln.var_name == "c_yo") {
                    vcheck(ln.exec_scope == ExecutionScope::ClusterStreaming, __LINE__);
                    vcheck(ln.role == LoopRole::TileOuter, __LINE__);
                } else if (ln.var_name == "c_yi") {
                    vcheck(ln.role == LoopRole::SubtileInner, __LINE__);
                } else if (ln.var_name == "c_xo") {
                    vcheck(ln.role == LoopRole::SubtileInner, __LINE__);
                } else if (ln.var_name == "c_xi") {
                    vcheck(ln.exec_scope == ExecutionScope::ThreadSIMD, __LINE__);
                    vcheck(ln.role == LoopRole::VectorOrUnroll, __LINE__);
                }
            }
        },
        [&](const ResolvedEdgeNode &en) {
            ++visited_edges;
            if (en.producer_func == src_idx && en.consumer_func == clone_cons_idx) {
                saw_split_cone_edge = en.via_split_cone;
                vcheck(en.source_tier == MemoryTierId::CPUStack, __LINE__);
                vcheck(!en.req_box.empty() && en.reuse_ratio > 0.0, __LINE__);
            }
            if (en.producer_func == src_idx && en.consumer_func == lane_acc_idx) {
                saw_composed_blur_edge = true;
                vcheck(!en.via_split_cone, __LINE__);
                vcheck(en.source_tier == MemoryTierId::GPUSharedAsync, __LINE__);
                vcheck(!en.relation.dims.empty() && en.relation.dims[0].stencil_span() == 3, __LINE__);
            }
        });

    PGAS_CHECK(visitor_checks_ok);

    PGAS_CHECK(visited_groups == rt.groups.size());
    PGAS_CHECK(visited_instances == rt.instances.size());
    PGAS_CHECK(visited_loops == rt.loops.size());
    PGAS_CHECK(visited_edges == rt.edges.size());
    PGAS_CHECK(saw_wrap_edge_inst && saw_split_cone_inst);
    PGAS_CHECK(saw_split_cone_edge && saw_composed_blur_edge);

    // Single-lambda `visit_realization_tree` invocation must skip unhandled node types cleanly.
    size_t loop_only_count = 0;
    visit_realization_tree(rt, [&](const LoopLevelNode &) { ++loop_only_count; });
    PGAS_CHECK(loop_only_count == rt.loops.size());
    (void)out_idx;
    return true;
}

PGAS_TEST(realization_tree_arbitrary_loop_names_and_schedule_query_invalidation) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile cpu_hw = fixed_cpu_hw();
    const HardwareModel cpu_hm = HardwareModel::from_profile(cpu_t, cpu_hw);
    Var u("u"), v("v");

    Buffer<uint16_t, 2> raw_in(256, 128);
    raw_in.fill(64);
    Func lut("sq_lut"), mid("sq_mid"), out("sq_out");
    lut(u) = cast<float>(clamp(u, 0, 1023)) * 0.25f;
    mid(u, v) = raw_in(clamp(u, 0, 255), clamp(v, 0, 127)) + uint16_t{2};
    out(u, v) = lut(clamp(cast<int>(mid(u, v)) + cast<int>(mid(clamp(u + 1, 0, 255), v)), 0, 1023));
    out.set_estimates({{0, 256}, {0, 128}});

    Pipeline p(out);
    FuncGraphInfo dag = analyze_func_graph(p, cpu_t, cpu_hw);
    PGAS_CHECK(dag.subgraphs.size() >= 2);

    const FuncId lut_id = dag.find_node_index(lut.name());
    const FuncId mid_id = dag.find_node_index(mid.name());
    const FuncId out_id = dag.find_node_index(out.name());
    PGAS_CHECK(lut_id >= 0 && mid_id >= 0 && out_id >= 0);

    const Subgraph &lut_sg = dag.subgraphs[static_cast<size_t>(dag.nodes[lut_id].subgraph_id)];
    const Subgraph &out_sg = dag.subgraphs[static_cast<size_t>(dag.nodes[out_id].subgraph_id)];
    PGAS_CHECK(lut_sg.id != out_sg.id);

    ScheduleTree tree = safe_root_schedule(dag, cpu_t, cpu_hw);

    // 1. 1D Y-strip + inner U-subtile using custom names with zero "xo"/"tile"/"bx" substrings.
    {
        StageScheduleSpec st;
        st.stage_index = 0;
        st.splits.push_back({"v", "my_ custom_strip", "row_walk", 32, TailStrategy::ShiftInwards, false});
        st.splits.push_back({"u", "u_sub_x", "lane_pack", 8, TailStrategy::ShiftInwards, false});
        st.reorder_vars = {"lane_pack", "u_sub_x", "row_walk", "my_ custom_strip"};
        st.bindings = {{"lane_pack", LoopAnnotation::Vectorize, false},
                       {"my_ custom_strip", LoopAnnotation::Parallel, false}};
        tree.funcs[out_id].placement = PlacementKind::ComputeRoot;
        tree.funcs[out_id].stages = {st};
    }

    tree.funcs[mid_id].placement = PlacementKind::ComputeAt;
    tree.funcs[mid_id].compute_at_func = out.name();
    tree.funcs[mid_id].compute_at_var = "u_sub_x";
    tree.funcs[mid_id].memory_type = MemoryType::Stack;

    ScheduleQuery query(dag, nullptr, tree, cpu_hm);
    const RealizationTree *rt_ptr1 = &query.realization_tree();
    const RealizationTree *rt_ptr2 = &query.realization_tree();
    const ScheduleSimulation *sim_ptr1 = &query.simulation();
    const ScheduleSimulation *sim_ptr2 = &query.simulation();
    const SubgraphFootprintPlan *lut_fp_ptr1 = &query.footprints(lut_sg);
    const SubgraphFootprintPlan *out_fp_ptr1 = &query.footprints(out_sg);
    PGAS_CHECK(rt_ptr1 == rt_ptr2 && sim_ptr1 == sim_ptr2);
    PGAS_CHECK(&query.footprints(lut_sg) == lut_fp_ptr1);
    PGAS_CHECK(&query.footprints(out_sg) == out_fp_ptr1);

    PGAS_CHECK(!rt_ptr1->is_dim_tiled_at_or_outside(out_id, "my_ custom_strip", 0, 256));
    PGAS_CHECK(!rt_ptr1->is_dim_tiled_at_or_outside(out_id, "row_walk", 0, 256));
    PGAS_CHECK(rt_ptr1->is_dim_tiled_at_or_outside(out_id, "my_ custom_strip", 1, 128));
    PGAS_CHECK(rt_ptr1->is_dim_tiled_at_or_outside(out_id, "u_sub_x", 0, 256));
    PGAS_CHECK(!rt_ptr1->is_dim_tiled_at_or_outside(out_id, "__root", 0, 256));

    PGAS_CHECK(!rt_ptr1->is_inner_subtile_loop(out_id, "my_ custom_strip", 0, 256));
    PGAS_CHECK(!rt_ptr1->is_inner_subtile_loop(out_id, "my_ custom_strip", 1, 128));
    PGAS_CHECK(!rt_ptr1->is_inner_subtile_loop(out_id, "row_walk", 0, 256));
    PGAS_CHECK(rt_ptr1->is_inner_subtile_loop(out_id, "u_sub_x", 0, 256));

    PGAS_CHECK(query.group_sink_of(mid_id) == out_id);
    PGAS_CHECK(query.has_anchored_children(out_id));
    PGAS_CHECK(query.anchored_children_of(out_id) == std::vector<FuncId>{mid_id});
    PGAS_CHECK(!query.has_anchored_children(mid_id));
    const std::vector<ScopeEntry> lca = query.lca_scope_path(mid_id);
    PGAS_CHECK(lca.size() == 4);
    PGAS_CHECK(lca[0].var_name == "my_ custom_strip" && lca[0].origin_dim == 1);
    PGAS_CHECK(lca[2].var_name == "u_sub_x" && lca[2].origin_dim == 0 && lca[2].origin_dim_mask == 0x1u);

    // Empty `dirty_funcs` must preserve all memoized slots without invalidation.
    query.invalidate_dirty_funcs(FuncBitSet{});
    PGAS_CHECK(&query.realization_tree() == rt_ptr1);
    PGAS_CHECK(&query.footprints(lut_sg) == lut_fp_ptr1);
    PGAS_CHECK(&query.footprints(out_sg) == out_fp_ptr1);

    // 2. Edit `out` + `mid` in `out_sg` to a 2D fused outer strip (`fuse(v_coarse, u_coarse)`) and
    //    `ComputeRoot` on `mid`; `lut_sg` footprint cache must remain intact while `out_sg` refreshes!
    {
        StageScheduleSpec st2d;
        st2d.stage_index = 0;
        st2d.splits.push_back({"u", "u_coarse", "u_rem", 64, TailStrategy::ShiftInwards, false});
        st2d.splits.push_back({"u_rem", "u_sub_x", "lane_pack", 8, TailStrategy::ShiftInwards, false});
        st2d.splits.push_back({"v", "v_coarse", "row_walk", 32, TailStrategy::ShiftInwards, false});
        st2d.fuses.push_back({"v_coarse", "u_coarse", "my_ custom_strip"});
        st2d.reorder_vars = {"lane_pack", "u_sub_x", "row_walk", "my_ custom_strip"};
        st2d.bindings = {{"lane_pack", LoopAnnotation::Vectorize, false},
                         {"my_ custom_strip", LoopAnnotation::Parallel, false}};
        tree.funcs[out_id].stages = {st2d};
    }
    tree.funcs[mid_id] = build_safe_root_func_spec(dag.nodes[mid_id], nullptr, cpu_t, cpu_hw);

    FuncBitSet dirty;
    dirty.set(mid_id);
    dirty.set(out_id);
    query.invalidate_dirty_funcs(dirty);

    PGAS_CHECK(&query.footprints(lut_sg) == lut_fp_ptr1);
    PGAS_CHECK(query.footprints(out_sg).by_func.at(mid_id).root_host_idx == mid_id);
    PGAS_CHECK(query.group_sink_of(mid_id) == mid_id);
    PGAS_CHECK(!query.has_anchored_children(out_id));
    PGAS_CHECK(query.anchored_children_of(out_id).empty());

    const RealizationTree &rt2d = query.realization_tree();
    PGAS_CHECK(rt2d.is_dim_tiled_at_or_outside(out_id, "my_ custom_strip", 0, 256));
    PGAS_CHECK(rt2d.is_dim_tiled_at_or_outside(out_id, "row_walk", 0, 256));
    PGAS_CHECK(!rt2d.is_inner_subtile_loop(out_id, "my_ custom_strip", 0, 256));
    PGAS_CHECK(rt2d.is_inner_subtile_loop(out_id, "u_sub_x", 0, 256));
    return true;
}

PGAS_TEST(realization_tree_unified_sliding_ring_footprints_and_nested_staging_tiers) {
    // 1. CPU planar 3D sliding-ring auto-fold + inner-subtile parity across `ScheduleQuery`,
    //    `RealizationTree::compute_footprints`, `compute_subgraph_footprints`, and `StageInstanceNode`.
    {
        const Target cpu_t = fixed_cpu_target();
        const HardwareProfile cpu_hw = fixed_cpu_hw();
        const HardwareModel cpu_hm = HardwareModel::from_profile(cpu_t, cpu_hw);
        Var x("x"), y("y"), c("c");

        ImageParam in(Float(32), 3, "usr_in");
        in.set_estimates({{0, 256}, {0, 128}, {0, 3}});
        Func inl_clamp("usr_inl_clamp"), blur_x("usr_blur_x"), blur_y("usr_blur_y"), out("usr_out");
        inl_clamp(x, y, c) = in(clamp(x, 0, 255), clamp(y, 0, 127), clamp(c, 0, 2));
        blur_x(x, y, c) = (inl_clamp(x - 1, y, c) + inl_clamp(x, y, c) + inl_clamp(x + 1, y, c)) * 0.333f;
        blur_y(x, y, c) = (blur_x(x, y - 1, c) + blur_x(x, y, c) + blur_x(x, y + 1, c)) * 0.333f;
        out(x, y, c) = blur_y(x, y, c) * 2.0f;
        out.set_estimates({{0, 256}, {0, 128}, {0, 3}});

        Pipeline cpu_pipe(out);
        const FuncGraphInfo cpu_dag = analyze_func_graph(cpu_pipe, cpu_t, cpu_hw);
        PGAS_CHECK(!cpu_dag.subgraphs.empty());
        const Subgraph &sg = cpu_dag.subgraphs[0];

        const FuncId inl_id = cpu_dag.find_node_index(inl_clamp.name());
        const FuncId bx_id = cpu_dag.find_node_index(blur_x.name());
        const FuncId by_id = cpu_dag.find_node_index(blur_y.name());
        const FuncId out_id = cpu_dag.find_node_index(out.name());
        PGAS_CHECK(inl_id >= 0 && bx_id >= 0 && by_id >= 0 && out_id >= 0);

        ScheduleTree cpu_tree = safe_root_schedule(cpu_dag, cpu_t, cpu_hw);
        for (size_t i = 0; i < cpu_dag.nodes.size(); ++i) {
            if (cpu_dag.nodes[i].is_wrapper) {
                cpu_tree.funcs[i].placement = PlacementKind::ComputeInline;
                cpu_tree.funcs[i].stages.clear();
                cpu_tree.funcs[i].clear_anchors();
            }
        }
        cpu_tree.funcs[inl_id].placement = PlacementKind::ComputeInline;
        cpu_tree.funcs[inl_id].stages.clear();
        cpu_tree.funcs[inl_id].clear_anchors();

        const std::string vx = cpu_dag.nodes[out_id].root_bounds[0].var;
        const std::string vy = cpu_dag.nodes[out_id].root_bounds[1].var;
        const std::string vc = cpu_dag.nodes[out_id].root_bounds[2].var;
        {
            StageScheduleSpec ost;
            ost.stage_index = 0;
            ost.splits = {
                {vx, "xo_tile", "x_tile", 128, TailStrategy::ShiftInwards, false},
                {"x_tile", "x_sub", "x_vec", 8, TailStrategy::ShiftInwards, false},
                {vy, "yo_tile", "y_scan", 32, TailStrategy::GuardWithIf, false},
            };
            ost.reorder_vars = {"x_vec", "x_sub", "y_scan", "xo_tile", "yo_tile", vc};
            ost.fuses = {{"xo_tile", "yo_tile", "tile_grid"}};
            ost.bindings = {
                {"x_vec", LoopAnnotation::Vectorize, false},
                {"tile_grid", LoopAnnotation::Parallel, false},
            };
            cpu_tree.funcs[out_id].placement = PlacementKind::ComputeRoot;
            cpu_tree.funcs[out_id].tile_x = 128;
            cpu_tree.funcs[out_id].tile_y = 32;
            cpu_tree.funcs[out_id].stages = {ost};
        }

        cpu_tree.funcs[bx_id].placement = PlacementKind::StoreAtComputeAt;
        cpu_tree.funcs[bx_id].store_at_func = out.name();
        cpu_tree.funcs[bx_id].store_at_var = "tile_grid";
        cpu_tree.funcs[bx_id].compute_at_func = out.name();
        cpu_tree.funcs[bx_id].compute_at_var = "y_scan";
        cpu_tree.funcs[bx_id].memory_type = MemoryType::Auto;

        cpu_tree.funcs[by_id].placement = PlacementKind::ComputeAt;
        cpu_tree.funcs[by_id].compute_at_func = out.name();
        cpu_tree.funcs[by_id].compute_at_var = "x_sub";
        cpu_tree.funcs[by_id].memory_type = MemoryType::Auto;

        PGAS_CHECK(is_dim_hoisted_outside_spatial_tile(cpu_dag.nodes[out_id], cpu_tree.funcs[out_id], vc));
        PGAS_CHECK(is_channel_hoisted_outside_spatial_tile(cpu_dag.nodes[out_id], cpu_tree.funcs[out_id], vc));
        FuncScheduleSpec interleaved_spec = cpu_tree.funcs[out_id];
        interleaved_spec.stages[0].reorder_vars = {"x_vec", "x_sub", vc, "y_scan", "xo_tile", "yo_tile"};
        PGAS_CHECK(!is_dim_hoisted_outside_spatial_tile(cpu_dag.nodes[out_id], interleaved_spec, vc));
        PGAS_CHECK(!is_channel_hoisted_outside_spatial_tile(cpu_dag.nodes[out_id], interleaved_spec, vc));

        const TraceReport empty_trace;
        const SubgraphFootprintPlan legacy_plan =
            compute_subgraph_footprints(cpu_tree, cpu_dag, empty_trace, sg, cpu_hw);
        ScheduleQuery cpu_q(cpu_dag, &empty_trace, cpu_tree, cpu_hm);
        const SubgraphFootprintPlan &query_sg_plan = cpu_q.subgraph_footprints(sg.id);
        const SubgraphFootprintPlan &query_all_plan = cpu_q.subgraph_footprints();

        PGAS_CHECK(query_sg_plan.root_funcs == legacy_plan.root_funcs);
        PGAS_CHECK(query_sg_plan.by_func.size() == legacy_plan.by_func.size());
        for (int fid : sg.func_indices) {
            PGAS_CHECK(resolve_enclosing_root_host(cpu_dag, cpu_tree, fid) ==
                       resolve_root_host_index(fid, cpu_tree, cpu_dag));
            const PerFuncFootprint &a = query_sg_plan.by_func.at(fid);
            const PerFuncFootprint &b = legacy_plan.by_func.at(fid);
            const PerFuncFootprint &c_fp = query_all_plan.by_func.at(fid);
            PGAS_CHECK(a.root_host_idx == b.root_host_idx && c_fp.root_host_idx == b.root_host_idx);
            PGAS_CHECK(a.tile_x == b.tile_x && a.tile_y == b.tile_y);
            PGAS_CHECK(a.req_tx == b.req_tx && a.req_ty == b.req_ty);
            PGAS_CHECK(a.req_box == b.req_box && c_fp.req_box == b.req_box);
            PGAS_CHECK(a.max_cons_span_y == b.max_cons_span_y);
            PGAS_CHECK(a.alloc_bytes == b.alloc_bytes && c_fp.alloc_bytes == b.alloc_bytes);
            PGAS_CHECK(a.active_l1_bytes == b.active_l1_bytes && c_fp.active_l1_bytes == b.active_l1_bytes);
            PGAS_CHECK(a.recompute_rho == b.recompute_rho && c_fp.recompute_rho == b.recompute_rho);
        }

        const RealizationTree &cpu_rt = cpu_q.realization_tree();
        const StageInstanceNode *bx_inst = cpu_rt.primary_instance(bx_id);
        const StageInstanceNode *by_inst = cpu_rt.primary_instance(by_id);
        PGAS_CHECK(bx_inst != nullptr && by_inst != nullptr);

        // `blur_x` is 128 wide x 34 rows demanded per tile, auto-folded to 4 ring rows (1 plane):
        // `128 * 4 * 4 = 2048` B allocated (`< 128 * 34 * 4 = 17408` B unfolded) and 3 active rows (`1536` B).
        const PerFuncFootprint &bx_fp = query_sg_plan.by_func.at(bx_id);
        PGAS_CHECK(bx_fp.req_tx == 128 && bx_fp.req_ty == 34 && bx_fp.max_cons_span_y == 3);
        PGAS_CHECK(bx_fp.alloc_bytes == 128ULL * 4ULL * 4ULL);
        PGAS_CHECK(bx_fp.active_l1_bytes == 128ULL * 3ULL * 4ULL);
        PGAS_CHECK(bx_inst->alloc_bytes == bx_fp.alloc_bytes);
        PGAS_CHECK(bx_inst->active_tier_bytes == bx_fp.active_l1_bytes);
        PGAS_CHECK(bx_inst->recompute_multiplier == bx_fp.recompute_rho);
        PGAS_CHECK(bx_inst->memory_tier == MemoryTierId::L1D);

        // `blur_y` is `ComputeAt` at inner subtile `x_sub` (`active_l1_bytes == alloc_bytes`).
        const PerFuncFootprint &by_fp = query_sg_plan.by_func.at(by_id);
        PGAS_CHECK(by_fp.alloc_bytes > 0 && by_fp.active_l1_bytes == by_fp.alloc_bytes);
        PGAS_CHECK(by_inst->alloc_bytes == by_fp.alloc_bytes);
        PGAS_CHECK(by_inst->active_tier_bytes == by_fp.active_l1_bytes);

        std::map<int, std::pair<uint64_t, uint64_t>> leaves_a, leaves_b;
        uint64_t ext_a = 0, ext_b = 0;
        std::unordered_set<int> vis_a, vis_b;
        collect_realization_read_leaves(bx_id, 128, 34, cpu_tree, cpu_dag, &leaves_a, &ext_a, &vis_a);
        collect_active_read_leaves(bx_id, 128, 34, cpu_tree, cpu_dag, &leaves_b, &ext_b, &vis_b);
        PGAS_CHECK(leaves_a == leaves_b && ext_a == ext_b && ext_a > 0);
    }

    // 2. GPU `StagingSpec::wrapper_stages` thread inference + 2-hop `nested_stagings`
    //    (`GPUShared -> Register`) resolving `ResolvedEdgeNode::source_tier == MemoryTierId::Register`.
    {
        Var x("x"), y("y");
        ImageParam in(Float(32), 2, "nst_in");
        in.set_estimates({{0, 64}, {0, 64}});
        Func src("nst_src"), cons("nst_cons");
        src(x, y) = in(clamp(x, 0, 63), clamp(y, 0, 63)) * 1.5f;
        cons(x, y) = src(x - 1, y) + src(x + 1, y) + src(x, y - 1) + src(x, y + 1);
        cons.set_estimates({{0, 64}, {0, 64}});

        Pipeline gpu_pipe(cons);
        const Target cuda_t("x86-64-linux-cuda-cuda_capability_80");
        const HardwareProfile gpu_hw = HardwareProfile::probe_for_target(cuda_t, false);
        const HardwareModel gpu_hm = HardwareModel::from_profile(cuda_t, gpu_hw);
        const FuncGraphInfo gpu_dag = analyze_func_graph(gpu_pipe, cuda_t, gpu_hw);

        const FuncId src_id = gpu_dag.find_node_index(src.name());
        const FuncId cons_id = gpu_dag.find_node_index(cons.name());
        PGAS_CHECK(src_id >= 0 && cons_id >= 0);

        ScheduleTree gpu_tree = safe_root_schedule(gpu_dag, cuda_t, gpu_hw);
        {
            StageScheduleSpec cst;
            cst.stage_index = 0;
            cst.splits = {
                {"x", "c_bx", "c_tx", 16, TailStrategy::GuardWithIf, false},
                {"y", "c_by", "c_ty", 4, TailStrategy::GuardWithIf, false},
            };
            cst.reorder_vars = {"c_tx", "c_ty", "c_bx", "c_by"};
            cst.bindings = {
                {"c_tx", LoopAnnotation::GPUThread, false},
                {"c_ty", LoopAnnotation::GPUThread, false},
                {"c_bx", LoopAnnotation::GPUBlock, false},
                {"c_by", LoopAnnotation::GPUBlock, false},
            };
            gpu_tree.funcs[cons_id].placement = PlacementKind::ComputeRoot;
            gpu_tree.funcs[cons_id].stages = {cst};
        }

        // Outer staging in `GPUShared` with explicit `wrapper_stages[0]` (`32` GPULane x `8` GPUThread,
        // distinct from scalar `bx = 8, by = 2`) and nested child staging in `MemoryType::Register`.
        StagingSpec sh_wrap;
        sh_wrap.kind = StagingKind::WrapEdge;
        sh_wrap.consumer_funcs = {cons.name()};
        sh_wrap.anchor_func = cons.name();
        sh_wrap.compute_at_var = "c_bx";
        sh_wrap.memory_type = MemoryType::GPUShared;
        sh_wrap.bx = 8;
        sh_wrap.by = 2;
        sh_wrap.est_bytes = 1536;
        {
            StageScheduleSpec wst;
            wst.stage_index = 0;
            wst.splits = {
                {"$0", "w_xo", "w_xvec", 64, TailStrategy::GuardWithIf, false},
                {"w_xvec", "w_tx", "w_xv", 2, TailStrategy::GuardWithIf, false},
                {"$1", "w_yo", "w_ty", 8, TailStrategy::GuardWithIf, false},
            };
            wst.reorder_vars = {"w_xv", "w_xo", "w_yo", "w_tx", "w_ty"};
            wst.bindings = {
                {"w_xv", LoopAnnotation::Vectorize, false},
                {"w_tx", LoopAnnotation::GPULane, false},
                {"w_ty", LoopAnnotation::GPUThread, false},
            };
            sh_wrap.wrapper_stages = {wst};
        }

        StagingSpec reg_child;
        reg_child.kind = StagingKind::WrapEdge;
        reg_child.compute_at_var = "c_ty";
        reg_child.memory_type = MemoryType::Register;
        reg_child.bound_extents = {{"$0", 3, false}, {"$1", 3, false}};
        {
            StageScheduleSpec rwst;
            rwst.stage_index = 0;
            rwst.bindings = {
                {"$0", LoopAnnotation::Unroll, false},
                {"$1", LoopAnnotation::Unroll, false},
            };
            reg_child.wrapper_stages = {rwst};
        }
        sh_wrap.nested_stagings = {reg_child};
        gpu_tree.funcs[src_id].stagings = {sh_wrap};

        ScheduleQuery gpu_q(gpu_dag, nullptr, gpu_tree, gpu_hm);
        const RealizationTree &gpu_rt = gpu_q.realization_tree();

        int sh_inst_id = -1;
        int reg_inst_id = -1;
        for (const StageInstanceNode &sn : gpu_rt.instances) {
            if (sn.func_id != src_id || sn.kind != StageInstanceKind::WrapEdge) continue;
            if (sn.memory_tier == MemoryTierId::GPUShared) {
                sh_inst_id = sn.instance_id;
                PGAS_CHECK(sn.parent_staging_instance == -1 && sn.staging_index == 0);
                PGAS_CHECK(sn.gpu_threads == (std::array<int, 3>{32, 8, 1}));
            } else if (sn.memory_tier == MemoryTierId::Register) {
                reg_inst_id = sn.instance_id;
                PGAS_CHECK(sn.staging_index == 0);
                PGAS_CHECK(sn.gpu_threads == (std::array<int, 3>{1, 1, 1}));
                PGAS_CHECK(sn.compute_box == (std::vector<int64_t>{3, 3}));
            }
        }
        PGAS_CHECK(sh_inst_id >= 0 && reg_inst_id >= 0);
        PGAS_CHECK(gpu_rt.instances[static_cast<size_t>(reg_inst_id)].parent_staging_instance == sh_inst_id);

        const FusionGroupNode *cons_group = gpu_rt.group_for_func(cons_id);
        PGAS_CHECK(cons_group != nullptr && cons_group->uses_gpu);
        PGAS_CHECK(cons_group->max_gpu_threads == (std::array<int, 3>{32, 8, 1}));
        PGAS_CHECK(cons_group->peak_shared_bytes >= 1536);

        bool saw_reg_edge = false;
        for (const ResolvedEdgeNode &en : gpu_rt.edges) {
            if (en.producer_func == src_id && en.consumer_func == cons_id) {
                saw_reg_edge = true;
                PGAS_CHECK(en.source_tier == MemoryTierId::Register);
            }
        }
        PGAS_CHECK(saw_reg_edge);
    }
    return true;
}

}  // namespace
