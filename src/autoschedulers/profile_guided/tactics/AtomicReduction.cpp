#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "synthesis/Reduction.h"

#include <algorithm>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Hardware-atomic parallelization for associative & commutative reduction/scatter stages.
class AtomicReductionTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "AtomicReduction";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::LowParallelism | TacticTrigger::GatherScatter;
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
                ScheduleTree cand = base_tree;
                FuncScheduleSpec *fs = cand.find_func(node.name);
                if (fs == nullptr) {
                    continue;
                }
                fs->stages.erase(
                    std::remove_if(fs->stages.begin(), fs->stages.end(),
                                   [](const StageScheduleSpec &s) { return s.stage_index >= 1; }),
                    fs->stages.end());
                CPUCandidateConfig ccfg;
                ccfg.rdom_strategy = RDomStrategy::AtomicParallel;
                GPUCandidateConfig gcfg;
                gcfg.rdom_strategy = RDomStrategy::AtomicParallel;
                apply_rdom_decomposition(*fs, node, ctx.trace, ctx.target, hw, ccfg, gcfg,
                                         ctx.tuning.grammar);
                const StageScheduleSpec *new_st = find_stage_spec(*fs, sa.stage_index);
                if (new_st != nullptr && new_st->use_atomic) {
                    emit_move(out, std::string(name()), node.name, std::move(cand),
                              node.subgraph_id, {node.name}, prio,
                              "parallelized associative update stage " + std::to_string(sa.stage_index) +
                                  " with hardware atomics over " + sa.rvars[0].var,
                              ScheduleLock::Stages);
                }
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_atomic_reduction_tactic() {
    return std::make_unique<AtomicReductionTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
