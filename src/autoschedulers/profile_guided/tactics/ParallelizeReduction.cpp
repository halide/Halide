#include "proposals/ReductionProposals.h"
#include "tactics/TacticSupport.h"

#include "analysis/Dataflow.h"

#include <algorithm>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

std::string explain_applied(const ExplainContext &ctx, int func_idx) {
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

std::string diagnose_missed(const ExplainContext &ctx, int func_idx) {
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
        if ((st != nullptr && (st->rfactor.enabled || st->use_atomic)) ||
            sa.pure_parallelism_est >= target_par) {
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

}  // namespace

const TacticDef parallelize_reduction_tactic{
    "ParallelizeReduction",
    TacticTrigger::Seed | TacticTrigger::LowParallelism | TacticTrigger::ComputeBound |
        TacticTrigger::GatherScatter,
    make_parallelize_reduction_proposals,
    explain_applied,
    diagnose_missed};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
