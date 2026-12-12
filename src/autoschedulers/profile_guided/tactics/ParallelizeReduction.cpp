#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "schedule/State.h"
#include "synthesis/Reduction.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

void propose_scatter_privatization(const TacticalContext &ctx,
                                   const ScheduleTree &base_tree,
                                   std::vector<ScheduleMove> &out) {
    for (const FuncNode &node : ctx.dag.nodes) {
        if (ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) {
            continue;
        }
        if (node.is_output || is_extern_func(node)) {
            continue;
        }
        const FuncScheduleSpec *spec = base_tree.find_func(node.name);
        if (!spec || spec->placement != PlacementKind::ComputeRoot ||
            spec->has_lock(ScheduleLock::Placement)) {
            continue;
        }
        if (spec->stages.empty() ||
            !any_stage(node, [](const StageAnalysis &sa) { return sa.algebra.scatter.has_value(); }) ||
            has_staging(*spec, StagingKind::SelfWrapRoot)) {
            continue;
        }

        // On GPU, `SelfWrapRoot` wraps `node` inside a single `GPUBlock` loop of its wrapper,
        // which is only legal when `node` has <= 2 spatial dims (no extra `GPUBlock` loops on
        // outer z/channel dims like 4D `bilateral_grid` histogram).
        if (ctx.hw_model.caps.is_gpu && node.root_bounds.size() > 2) {
            continue;
        }
        const SimulatedStage sim = simulate_stage_loops(node, ctx.trace, spec->stages[0]);
        if (!sim.valid || sim.inner_to_outer.empty()) {
            continue;
        }
        std::string outer_var;
        for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
            const auto a = sim.inner_to_outer[k].annotation;
            if (a == LoopAnnotation::Parallel || a == LoopAnnotation::GPUBlock) {
                outer_var = sim.inner_to_outer[k].var;
                break;
            }
        }
        if (outer_var.empty()) {
            continue;
        }
        const MemoryType mem = ctx.hw_model.caps.is_gpu ? MemoryType::GPUShared : MemoryType::Stack;
        const int vlanes = natural_vector_lanes(node, ctx.hw_model.raw_profile);
        ScheduleTree cand = base_tree;
        if (self_wrap_scatter(cand, ctx.dag, node.topo_index, outer_var, mem, vlanes)) {
            emit_move(out, "ParallelizeReduction:ScatterPrivatization", node.name, cand, node.subgraph_id,
                      {node.name}, ctx.tuning.tactics.scatter_privatization_priority,
                      "privatized scatter updates per " + outer_var + " in " +
                          (ctx.hw_model.caps.is_gpu ? std::string("GPUShared") : std::string("Stack")) +
                          " via SelfWrapRoot",
                      ScheduleLock::Placement | ScheduleLock::Storage);

            // On CPU, if this scatter reads a cheap shared `ComputeRoot` producer (e.g.
            // shared luma feeding both a row-histogram scatter and later stages), also propose
            // staging a per-row Stack `SplitCone` clone inside the scatter's update loop and
            // inlining the base producer to eliminate the full-image DRAM round trip.
            if (!ctx.hw_model.caps.is_gpu && spec->stages.size() >= 2 && node.root_bounds.size() >= 2) {
                std::string row_var;
                const SimulatedStage usim = simulate_stage_loops(node, ctx.trace, spec->stages[1]);
                if (usim.valid) {
                    for (int k = static_cast<int>(usim.inner_to_outer.size()) - 1; k >= 0; --k) {
                        if (!usim.inner_to_outer[static_cast<size_t>(k)].is_rvar) {
                            row_var = usim.inner_to_outer[static_cast<size_t>(k)].var;
                            break;
                        }
                    }
                }
                if (!row_var.empty()) {
                    const uint64_t stack_cap = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
                    ScheduleTree cone_cand = cand;
                    bool any_cone = false;
                    std::set<std::string> mutated = {node.name};
                    for (const std::string &pname : node.producers) {
                        const FuncNode *pnode = ctx.dag.find_node(pname);
                        const FuncScheduleSpec *pspec = pnode ? cone_cand.find_func(pname) : nullptr;
                        if (!pnode || !pspec || pnode->is_output || is_extern_func(*pnode) ||
                            num_func_stages(*pnode) != 1 || pnode->consumers.size() < 2 ||
                            pspec->placement != PlacementKind::ComputeRoot ||
                            pspec->has_lock(ScheduleLock::Placement) ||
                            has_staging(*pspec, StagingKind::SplitCone) ||
                            total_node_alu_ops(*pnode) > ctx.tuning.grammar.max_inlined_ast_ops) {
                            continue;
                        }
                        const auto ufp =
                            compute_loop_footprint(node, ctx.trace, spec->stages[1], row_var);
                        if (!ufp.has_value()) {
                            continue;
                        }
                        const std::vector<int64_t> pbox =
                            compute_exact_producer_box_extents(ctx.dag, *pnode, node, ufp->pure_box);
                        const uint64_t pbytes = compute_box_bytes(*pnode, pbox);
                        if (pbytes == 0 || pbytes > stack_cap) {
                            continue;
                        }
                        const int p_vl = (std::max)(8, natural_vector_lanes(*pnode, ctx.hw_model.raw_profile));
                        if (split_clone_cone(cone_cand, ctx.dag, pnode->topo_index, {node.name},
                                             node.name, row_var, /*store_var=*/{}, MemoryType::Stack,
                                             p_vl, /*hoist=*/false) &&
                            inline_func(cone_cand, ctx.dag, pnode->topo_index)) {
                            any_cone = true;
                            mutated.insert(pnode->name);
                        }
                    }
                    if (any_cone) {
                        emit_move(out, "ParallelizeReduction:ScatterPrivatization", node.name, std::move(cone_cand),
                                  node.subgraph_id, std::move(mutated),
                                  ctx.tuning.tactics.scatter_privatization_priority,
                                  "privatized scatter updates in Stack via SelfWrapRoot with per-row Stack SplitCone producer clone",
                                  ScheduleLock::Placement | ScheduleLock::Storage);
                    }
                }
            }
        }
    }
}

void propose_rfactor_reduction(const TacticalContext &ctx,
                               const ScheduleTree &base_tree,
                               std::vector<ScheduleMove> &out) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const int target_par = is_gpu ?
                               (std::max)(32, ctx.hw_model.caps.warp_width * 2) :
                               (std::max)(2, hw.core_topology.effective_threads());
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    for (const FuncNode &node : ctx.dag.nodes) {
        if (is_extern_func(node) || node.stages.size() < 2) {
            continue;
        }
        const FuncScheduleSpec *orig = base_tree.find_func(node.name);
        if (!orig || orig->placement != PlacementKind::ComputeRoot ||
            orig->has_lock(ScheduleLock::Stages) || orig->has_lock(ScheduleLock::SplitFactors)) {
            continue;
        }
        const int natural_v = natural_vector_lanes(node, hw);
        for (const StageAnalysis &sa : node.stages) {
            if (sa.is_pure || sa.rvars.empty() || sa.has_sequential_self_dep) {
                continue;
            }
            const StageScheduleSpec *orig_st = find_stage_spec(*orig, sa.stage_index);
            if (orig_st != nullptr && (orig_st->rfactor.enabled || orig_st->use_atomic)) {
                continue;
            }
            size_t best_ri = sa.rvars.size();
            int64_t best_ext = 0;
            for (size_t ri = 0; ri < sa.rvars.size(); ++ri) {
                const bool assoc = ri < sa.rvar_is_associative.size() && sa.rvar_is_associative[ri];
                if (assoc && sa.rvars[ri].extent_est > best_ext) {
                    best_ext = sa.rvars[ri].extent_est;
                    best_ri = ri;
                }
            }
            if (best_ri >= sa.rvars.size() || best_ext < 16 || sa.pure_parallelism_est >= target_par) {
                continue;
            }
            const std::vector<int> splits = synthesize_rfactor_splits(
                best_ext, (std::max<int64_t>)(1, sa.pure_parallelism_est), target_par, natural_v);
            int emitted = 0;
            for (int f : splits) {
                if (f < 2 || emitted >= 2) {
                    break;
                }
                ScheduleTree cand = base_tree;
                if (factor_reduction(cand, ctx.dag, node.topo_index, sa.stage_index,
                                     sa.rvars[best_ri].var, f, /*vectorize_intermediate=*/!is_gpu)) {
                    emit_move(out, "ParallelizeReduction:RFactor", node.name, std::move(cand),
                              node.subgraph_id, {node.name}, prio,
                              "factored associative reduction over " + sa.rvars[best_ri].var +
                                  " by " + std::to_string(f) + "x (.rfactor) to expose parallelism (" +
                                  std::to_string(sa.pure_parallelism_est) + " pure pts < " +
                                  std::to_string(target_par) + " target workers)",
                              ScheduleLock::Stages | ScheduleLock::SplitFactors);
                    ++emitted;
                }
            }
        }
    }
}

void propose_atomic_reduction(const TacticalContext &ctx,
                              const ScheduleTree &base_tree,
                              std::vector<ScheduleMove> &out) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const int target_par = is_gpu ?
                               (std::max)(32, ctx.hw_model.caps.warp_width * 2) :
                               (std::max)(2, hw.core_topology.effective_threads());
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    for (const FuncNode &node : ctx.dag.nodes) {
        if (is_extern_func(node) || node.stages.size() < 2) {
            continue;
        }
        const FuncScheduleSpec *orig = base_tree.find_func(node.name);
        if (!orig || orig->placement != PlacementKind::ComputeRoot ||
            orig->has_lock(ScheduleLock::Stages) || orig->has_lock(ScheduleLock::SplitFactors)) {
            continue;
        }
        const Type out_t = widest_output_type(node);
        if (!ctx.hw_model.caps.supports_atomic(out_t)) {
            continue;
        }
        for (const StageAnalysis &sa : node.stages) {
            if (sa.is_pure || sa.rvars.empty() || sa.has_sequential_self_dep ||
                (!is_gpu && sa.pure_parallelism_est >= target_par) ||
                (is_gpu && !sa.has_scatter_store && sa.pure_parallelism_est >= target_par)) {
                continue;
            }
            const StageScheduleSpec *orig_st = find_stage_spec(*orig, sa.stage_index);
            if (orig_st != nullptr && (orig_st->use_atomic || orig_st->rfactor.enabled)) {
                continue;
            }
            const AssocCheckInfo assoc = check_update_associativity(node, sa.stage_index);
            if (!assoc.associative || !assoc.commutative || assoc.lhs_self_referential) {
                continue;
            }
            // Synthesize atomic update stages into a scratch spec, then apply via Level-A
            // `tile_and_order_stage` so `ScheduleLock` invariants are uniformly enforced.
            FuncScheduleSpec scratch = *orig;
            scratch.stages.erase(
                std::remove_if(scratch.stages.begin(), scratch.stages.end(),
                               [](const StageScheduleSpec &s) { return s.stage_index >= 1; }),
                scratch.stages.end());
            CPUCandidateConfig ccfg;
            ccfg.rdom_strategy = RDomStrategy::AtomicParallel;
            GPUCandidateConfig gcfg;
            gcfg.rdom_strategy = RDomStrategy::AtomicParallel;
            apply_rdom_decomposition(scratch, node, ctx.trace, ctx.target, hw, ccfg, gcfg,
                                     ctx.tuning.grammar);
            const StageScheduleSpec *new_st = find_stage_spec(scratch, sa.stage_index);
            if (new_st == nullptr || !new_st->use_atomic) {
                continue;
            }
            ScheduleTree cand = base_tree;
            bool ok = true;
            for (const StageScheduleSpec &st : scratch.stages) {
                if (st.stage_index >= 1 &&
                    !tile_and_order_stage(cand, ctx.dag, node.topo_index, st)) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                emit_move(out, "ParallelizeReduction:Atomic", node.name, std::move(cand),
                          node.subgraph_id, {node.name}, prio,
                          "parallelized associative update stage " + std::to_string(sa.stage_index) +
                              " with hardware atomics over " + sa.rvars[0].var,
                          ScheduleLock::Stages);
            }
        }
    }
}

// On GPU targets with warp/simdgroup lanes (`supports_gpu_lanes`) and hardware atomics,
// maps compact scatter histograms (<= 1024 bins, associative/commutative RDom >= 4 * warp)
// onto warp-lane atomic blocks (`GPUBlock` outer, `GPULane` inner) to avoid block-wide
// barrier overhead.
void propose_warp_lane_scatter(const TacticalContext &ctx,
                               const ScheduleTree &base_tree,
                               std::vector<ScheduleMove> &out) {
    if (!ctx.hw_model.caps.is_gpu || !ctx.hw_model.caps.supports_gpu_lanes) {
        return;
    }
    const int warp = ctx.hw_model.caps.warp_width;
    if (warp < 16) {
        return;
    }
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    for (const FuncNode &node : ctx.dag.nodes) {
        if (ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) {
            continue;
        }
        if (is_extern_func(node) || node.stages.size() < 2 || node.root_bounds.size() > 2) {
            continue;
        }
        int64_t total_bins = 1;
        for (const DimBound &db : node.root_bounds) {
            total_bins *= (std::max<int64_t>)(1, db.extent_est);
        }
        if (total_bins > 1024) {
            continue;
        }
        const FuncScheduleSpec *orig = base_tree.find_func(node.name);
        if (!orig || orig->placement != PlacementKind::ComputeRoot ||
            orig->has_lock(ScheduleLock::Stages) || orig->has_lock(ScheduleLock::SplitFactors)) {
            continue;
        }
        const Type out_t = widest_output_type(node);
        if (!ctx.hw_model.caps.supports_atomic(out_t)) {
            continue;
        }
        for (const StageAnalysis &sa : node.stages) {
            if (sa.is_pure || !sa.algebra.scatter.has_value() || sa.rvars.empty() ||
                sa.has_sequential_self_dep) {
                continue;
            }
            const AssocCheckInfo assoc = check_update_associativity(node, sa.stage_index);
            if (!assoc.associative || !assoc.commutative || assoc.lhs_self_referential) {
                continue;
            }
            size_t best_ri = sa.rvars.size();
            int64_t best_ext = 0;
            for (size_t ri = 0; ri < sa.rvars.size(); ++ri) {
                if (sa.rvars[ri].extent_est > best_ext) {
                    best_ext = sa.rvars[ri].extent_est;
                    best_ri = ri;
                }
            }
            if (best_ri >= sa.rvars.size() || best_ext < static_cast<int64_t>(warp) * 4) {
                continue;
            }
            ScheduleTree cand = base_tree;
            StageScheduleSpec ust;
            ust.stage_index = sa.stage_index;
            ust.use_atomic = true;
            const std::string &rv = sa.rvars[best_ri].var;
            ust.splits.push_back({rv, "pg_wl_ro", "pg_wl_ri", warp, TailStrategy::GuardWithIf, true});
            ust.bindings.push_back({"pg_wl_ri", LoopAnnotation::GPULane, true});
            ust.bindings.push_back({"pg_wl_ro", LoopAnnotation::GPUBlock, true});
            ust.reorder_vars = {"pg_wl_ri"};
            for (size_t ri = 0; ri < sa.rvars.size(); ++ri) {
                if (ri != best_ri) {
                    ust.reorder_vars.push_back(sa.rvars[ri].var);
                }
            }
            ust.reorder_vars.push_back("pg_wl_ro");
            for (const DimBound &db : sa.pure_dims) {
                ust.reorder_vars.push_back(db.var);
            }
            if (tile_and_order_stage(cand, ctx.dag, node.topo_index, std::move(ust)) &&
                cand.structural_hash() != base_tree.structural_hash()) {
                emit_move(out, "ParallelizeReduction:WarpLaneScatter", node.name, std::move(cand),
                          node.subgraph_id, {node.name}, prio,
                          "mapped compact scatter update stage " + std::to_string(sa.stage_index) +
                              " onto " + std::to_string(warp) + "-wide warp-lane atomics over " + rv,
                          ScheduleLock::Stages | ScheduleLock::SplitFactors);
            }
        }
    }
}

// Unified associative-reduction & scatter parallelizer combining privatization (`SelfWrapRoot`),
// associative `.rfactor()`, and hardware `.atomic()` decomposition.
class ParallelizeReductionTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "ParallelizeReduction";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::LowParallelism |
               TacticTrigger::ComputeBound | TacticTrigger::GatherScatter;
    }

    std::string explain_applied(const ExplainContext &ctx, int func_idx) const override {
        if (func_idx < 0 || static_cast<size_t>(func_idx) >= ctx.dag.nodes.size() ||
            static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
            return {};
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(func_idx)];
        const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
        if (has_staging(spec, StagingKind::SelfWrapRoot) &&
            any_stage(node, [](const StageAnalysis &sa) { return sa.algebra.scatter.has_value(); })) {
            return "Privatizes scatter updates into a per-task local buffer before writing back to root.";
        }
        for (const StageScheduleSpec &st : spec.stages) {
            if (st.stage_index >= 1 && st.rfactor.enabled) {
                return "Parallelizes associative update stage " + std::to_string(st.stage_index) +
                       " via .rfactor(" + st.rfactor.rvar_name + ", " +
                       std::to_string(st.rfactor.factor) + ").";
            }
        }
        return {};
    }

    std::string diagnose_missed(const ExplainContext &ctx, int func_idx) const override {
        if (func_idx < 0 || static_cast<size_t>(func_idx) >= ctx.dag.nodes.size() ||
            static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
            return {};
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(func_idx)];
        const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
        if (is_extern_func(node) || spec.placement != PlacementKind::ComputeRoot ||
            has_staging(spec, StagingKind::SelfWrapRoot)) {
            return {};
        }
        const int target_par = ctx.hw_model.caps.is_gpu ?
                                   (std::max)(32, ctx.hw_model.caps.warp_width * 2) :
                                   (std::max)(2, ctx.hw_model.raw_profile.core_topology.effective_threads());
        for (const StageAnalysis &sa : node.stages) {
            if (sa.is_pure || sa.rvars.empty() || sa.has_sequential_self_dep) {
                continue;
            }
            const StageScheduleSpec *st = find_stage_spec(spec, sa.stage_index);
            if (st != nullptr && (st->rfactor.enabled || st->use_atomic)) {
                continue;
            }
            if (sa.pure_parallelism_est >= target_par) {
                continue;
            }
            for (size_t ri = 0; ri < sa.rvars.size(); ++ri) {
                const bool assoc = ri < sa.rvar_is_associative.size() && sa.rvar_is_associative[ri];
                if (assoc && sa.rvars[ri].extent_est >= static_cast<int64_t>(target_par) * 4) {
                    return "associative reduction over " + sa.rvars[ri].var + " (" +
                           std::to_string(sa.rvars[ri].extent_est) + " steps) has only " +
                           std::to_string(sa.pure_parallelism_est) +
                           " pure parallel points; splitting with .rfactor() or atomics would expose more parallelism.";
                }
            }
        }
        return {};
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        propose_scatter_privatization(ctx, base_tree, out);
        propose_rfactor_reduction(ctx, base_tree, out);
        propose_atomic_reduction(ctx, base_tree, out);
        propose_warp_lane_scatter(ctx, base_tree, out);
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_parallelize_reduction_tactic() {
    return std::make_unique<ParallelizeReductionTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
