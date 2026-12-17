#include "tactics/Tactics.h"

#include "estimates/Estimates.h"
#include "proposals/Proposals.h"
#include "synthesis/Legalize.h"
#include "tactics/TacticSupport.h"

#include <algorithm>
#include <unordered_set>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

std::vector<ScheduleMove> TacticRegistry::propose_raw_moves(
    const TacticContext &ctx,
    const ScheduleTree &base_tree,
    uint32_t trigger_mask,
    std::optional<DecisionStage> stage_filter) const {
    ScheduleEstimate owned_estimate;
    TacticContext eff_ctx = ctx;
    eff_ctx.active_triggers = trigger_mask;
    if (eff_ctx.estimate == nullptr) {
        owned_estimate = estimate_schedule(
            ctx.dag, ctx.trace, base_tree, ctx.hw_model, ctx.tuning, ctx.target_subgraph_id, ctx.telemetry);
        eff_ctx.estimate = &owned_estimate;
    }
    std::vector<ScheduleMove> raw_moves;
    for (const TacticDef *tactic : tactics_) {
        if ((stage_filter.has_value() && tactic->stage != *stage_filter) ||
            !eff_ctx.matches_triggers(tactic->triggers) ||
            tactic->make_proposals == nullptr) {
            continue;
        }
        std::vector<Proposal> t_proposals;
        tactic->make_proposals(eff_ctx, base_tree, t_proposals);
        for (Proposal &p : t_proposals) {
            p.stage = tactic->stage;
            ScheduleTree cand;
            if (!synthesize_proposal(eff_ctx, base_tree, p, cand)) {
                continue;
            }
            if (p.mutated_funcs.empty() && !p.target_func.empty()) {
                p.mutated_funcs.insert(p.target_func);
            }
            emit_move(raw_moves, std::move(p.tactic_name), std::move(p.target_func), std::move(cand),
                      p.subgraph_id, std::move(p.mutated_funcs), p.estimated_delta_ns,
                      std::move(p.rationale), p.domains_mask, p.stage);
        }
    }
    return raw_moves;
}

std::vector<ScheduleMove> TacticRegistry::propose_legal_moves(
    const TacticContext &ctx,
    const ScheduleTree &base_tree,
    uint32_t trigger_mask,
    std::optional<DecisionStage> stage_filter) const {
    return run_tactic_pipeline(*this, ctx, base_tree, trigger_mask, stage_filter);
}

const TacticRegistry &TacticRegistry::default_registry() {
    static const TacticRegistry reg = []() {
        TacticRegistry r;
        r.register_tactic(topology_tree_tactic);
        r.register_tactic(residency_tree_tactic);
        r.register_tactic(mapping_tree_tactic);
        r.register_tactic(envelope_tree_tactic);
        return r;
    }();
    return reg;
}

uint32_t classify_bottleneck_triggers(const FuncNode &node,
                                      const FuncProfileMetrics &metrics,
                                      const HardwareModel &hw_model,
                                      const SearchConfig &stune) {
    uint32_t mask = TacticTrigger::None;
    if (metrics.gathers + metrics.scatters > 0) {
        mask |= TacticTrigger::GatherScatter;
    }
    const int eff_threads = (std::max)(1, hw_model.raw_profile.core_topology.effective_threads());
    if (!hw_model.caps.is_gpu && eff_threads > 1) {
        const double eta = metrics.avg_active_threads > 0.0 ?
                               (metrics.avg_active_threads / static_cast<double>(eff_threads)) :
                               1.0;
        if (eta < stune.cegar_low_utilization_ratio ||
            (metrics.parallel_tasks > 0 && static_cast<int>(metrics.parallel_tasks) < 2 * eff_threads)) {
            mask |= TacticTrigger::LowParallelism;
        }
    }
    const double alu_per_byte = estimate_func_alu_per_byte(node, metrics);
    if (metrics.bytes_loaded + metrics.bytes_stored > 0) {
        if (alu_per_byte < stune.cegar_low_alu_per_byte) {
            mask |= TacticTrigger::MemoryBound;
        }
        if (alu_per_byte > stune.cegar_high_alu_per_byte) {
            mask |= TacticTrigger::ComputeBound;
        }
    }
    if (!hw_model.caps.is_gpu &&
        metrics.vector_loads == 0 && metrics.vector_stores == 0 && metrics.scalar_stores > 0) {
        mask |= TacticTrigger::ComputeBound;
    }
    if (hw_model.caps.is_gpu && metrics.time_ns > 0.0 &&
        metrics.time_ns < hw_model.costs.launch_or_barrier_ns * 4.0) {
        mask |= TacticTrigger::LaunchBound;
    }
    return mask == TacticTrigger::None ? TacticTrigger::Cegar : mask;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
