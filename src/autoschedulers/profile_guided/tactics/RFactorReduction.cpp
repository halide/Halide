#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "synthesis/Reduction.h"

#include <algorithm>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Parallelism-deficit `.rfactor()` decomposition on associative update stages.
class RFactorReductionTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "RFactorReduction";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::LowParallelism | TacticTrigger::ComputeBound;
    }

    std::string explain_applied(const ExplainContext &ctx, int func_idx) const override {
        if (func_idx < 0 || static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
            return {};
        }
        const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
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
                        emit_move(out, std::string(name()), node.name, std::move(cand),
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
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_rfactor_reduction_tactic() {
    return std::make_unique<RFactorReductionTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
