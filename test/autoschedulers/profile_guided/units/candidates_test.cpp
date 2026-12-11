// Unit tests for candidate enumeration, split-factor synthesis, partial-schedule lifting, and grafting.

#include "pgas_test_util.h"

#include "Config.h"
#include "analysis/ProxyTrace.h"
#include "runner/Bindings.h"
#include "synthesis/Candidates.h"
#include "synthesis/Placement.h"
#include "synthesis/Rewrites.h"
#include "synthesis/Tiling.h"

namespace {

// Verify Algebraic Split Synthesis & Rational q-Alignment.
PGAS_TEST(split_factor_synthesis_respects_alignment) {
    const std::string spec_json = arm64_spec_profile_json();
    HardwareProfile hp = HardwareProfile::parse_json(spec_json);
    TuningConfig def_cfg;

    auto inner_vf = synthesize_inner_vector_factors(1024, 4, 8, 64, 4);
    PGAS_CHECK(!inner_vf.empty() && inner_vf.front() == 8);
    auto outer_tf = synthesize_outer_tile_factors(768, /*align_quantum=*/16, 4096, 3, hp, def_cfg.grammar);
    PGAS_CHECK(!outer_tf.empty());
    for (int f : outer_tf) {
        PGAS_CHECK(f >= 16 && (f % 16) == 0);
    }
    return true;
}

PGAS_TEST(partial_schedule_discovers_user_loop_names) {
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
    FuncGraphInfo dag = analyze_func_graph(p, target, hw);
    int touched = 0;
    int nontrivial = 0;
    ScheduleTree lifted = ScheduleTree::lift_from_pipeline(dag, &touched, &nontrivial);
    PGAS_CHECK(touched == 1 && nontrivial >= 2);

    const FuncScheduleSpec *out_spec = lifted.find_func(out.name());
    const FuncScheduleSpec *bx_spec = lifted.find_func(blur_x.name());
    PGAS_CHECK(out_spec != nullptr && out_spec->has_lock(ScheduleLock::Placement | ScheduleLock::Stages));
    PGAS_CHECK(bx_spec != nullptr && bx_spec->lock_mask == ScheduleLock::None);

    // Enumerate partial-locked candidates and verify `blur_x` discovers `out`'s `user_yo`/`user_yi` loops!
    auto cands = enumerate_subgraph_candidates(
        dag, TraceReport{}, 0, target, hw, 12, 1337, TuningConfig{}, &lifted);
    PGAS_CHECK(cands.size() >= 2);
    bool attached_to_user_var = false;
    for (const ScheduleTree &c : cands) {
        const FuncScheduleSpec *bs = c.find_func(blur_x.name());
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

// Verify `graft_subgraph_schedules` is idempotent on cross-subgraph `SplitCone` `stagings`
// (never duplicating `clone_in` entries when crossing two already-grafted composite trees).
PGAS_TEST(graft_is_idempotent_on_split_cone_stagings) {
    const Target cpu_t = fixed_cpu_target();
    const HardwareProfile hw = fixed_cpu_hw();

    Var x_h("x"), y_h("y");
    RDom r_h(0, 64, "r_h");
    ImageParam in_h(UInt(8), 3, "idemp_in");
    in_h.set_estimates({{0, 128}, {0, 128}, {0, 3}});
    Func Y_h("idemp_Y"), hrows("idemp_hrows"), out_h("idemp_out");
    Y_h(x_h, y_h) = cast<int32_t>(in_h(clamp(x_h, 0, 127), clamp(y_h, 0, 127), 0));
    hrows(x_h, y_h) = 0;
    hrows(clamp(Y_h(r_h, y_h), 0, 127), y_h) += 1;
    out_h(x_h, y_h) = Y_h(x_h, y_h) + hrows(clamp(x_h, 0, 127), y_h);
    out_h.set_estimates({{0, 128}, {0, 128}});
    Pipeline p_h(out_h);
    FuncGraphInfo fg_h = analyze_func_graph(p_h, cpu_t, hw);
    PGAS_CHECK(fg_h.subgraphs.size() >= 2);

    ScheduleTree comp = generate_baseline_schedule(fg_h, cpu_t, hw);
    const int y_idx = fg_h.find_node(Y_h.name())->topo_index;
    const int hr_idx = fg_h.find_node(hrows.name())->topo_index;
    const std::string hr_loop = comp.funcs[hr_idx].stages[0].reorder_vars.back();
    PGAS_CHECK(split_clone_cone(comp, fg_h, y_idx, {hrows.name()}, hrows.name(), hr_loop,
                                /*store_var=*/"", MemoryType::Stack, 8,
                                /*hoist_storage=*/false));
    PGAS_CHECK(comp.funcs[y_idx].stagings.size() == 1);

    std::vector<ScheduleTree> per_sg(fg_h.subgraphs.size(), comp);
    ScheduleTree regrafted = graft_subgraph_schedules(fg_h, per_sg);
    PGAS_CHECK(regrafted.funcs[y_idx].stagings.size() == 1);
    return true;
}

}  // namespace
