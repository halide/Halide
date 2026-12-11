#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "synthesis/Reduction.h"

#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Splits large contraction reduction axes into outer/inner chunks to enable local operand staging.
class RVarChunkingTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "RVarChunking";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::ComputeBound | TacticTrigger::MemoryBound;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        const int chunk = ctx.tuning.grammar.rvar_stage_chunk_size;
        if (chunk < 4) {
            return;
        }
        const HardwareProfile &hw = ctx.hw_model.raw_profile;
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
            for (const StageAnalysis &sa : node.stages) {
                if (sa.is_pure || sa.rvars.empty() || sa.has_sequential_self_dep ||
                    !sa.algebra.contraction.has_value() || sa.rvars[0].extent_est < 32) {
                    continue;
                }
                const StageScheduleSpec *orig_st = find_stage_spec(*orig, sa.stage_index);
                if (orig_st != nullptr && orig_st->rfactor.enabled) {
                    continue;
                }
                bool already_split_rvar = false;
                if (orig_st != nullptr) {
                    for (const SplitDirective &sp : orig_st->splits) {
                        if (sp.is_rvar && sp.old_var == sa.rvars[0].var) {
                            already_split_rvar = true;
                            break;
                        }
                    }
                }
                if (already_split_rvar) {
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
                ccfg.rvar_chunk = chunk;
                GPUCandidateConfig gcfg;
                gcfg.rvar_chunk = chunk;
                apply_rdom_decomposition(*fs, node, ctx.trace, ctx.target, hw, ccfg, gcfg,
                                         ctx.tuning.grammar);
                if (cand.structural_hash() != base_tree.structural_hash()) {
                    emit_move(out, std::string(name()), node.name, std::move(cand),
                              node.subgraph_id, {node.name}, prio,
                              "chunked reduction axis " + sa.rvars[0].var + " into " +
                                  std::to_string(chunk) + "-step blocks for local operand reuse",
                              ScheduleLock::Stages | ScheduleLock::SplitFactors);
                }
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_rvar_chunking_tactic() {
    return std::make_unique<RVarChunkingTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
