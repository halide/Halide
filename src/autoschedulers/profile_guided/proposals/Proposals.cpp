#include "proposals/Proposals.h"

#include "estimates/Estimates.h"
#include "synthesis/Legalize.h"
#include "tactics/TacticSupport.h"

#include <algorithm>
#include <unordered_set>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

bool proposal_touches_target_subgraph(const FuncGraphInfo &dag,
                                      int target_sg,
                                      int sg_id,
                                      const std::set<std::string> &mutated) {
    if (target_sg < 0 || sg_id < 0 || sg_id == target_sg) {
        return true;
    }
    for (const std::string &fn : mutated) {
        if (const FuncNode *mn = dag.find_node(fn); mn != nullptr && mn->subgraph_id == target_sg) {
            return true;
        }
    }
    return false;
}

// Stage 4: Filter to target subgraph, run `legalize_schedule`, deduplicate by hash, and rank.
std::vector<ScheduleMove> constrain_and_rank_moves(const TacticContext &ctx,
                                                   const ScheduleTree &base_tree,
                                                   std::vector<ScheduleMove> &raw_moves) {
    std::unordered_set<uint64_t> seen{base_tree.structural_hash()};
    std::vector<ScheduleMove> legal_moves;
    legal_moves.reserve(raw_moves.size());
    for (ScheduleMove &mv : raw_moves) {
        if (!proposal_touches_target_subgraph(
                ctx.dag, ctx.target_subgraph_id, mv.subgraph_id, mv.mutated_funcs)) {
            continue;
        }
        legalize_schedule(
            mv.candidate, ctx.dag, ctx.trace, ctx.target, ctx.hw_model.raw_profile, ctx.tuning);
        if (seen.insert(mv.candidate.structural_hash()).second) {
            legal_moves.push_back(std::move(mv));
        }
    }
    std::stable_sort(legal_moves.begin(), legal_moves.end(),
                     [](const ScheduleMove &a, const ScheduleMove &b) {
                         return a.estimated_delta_ns < b.estimated_delta_ns;
                     });
    return legal_moves;
}

}  // namespace

bool synthesize_proposal(const TacticContext &ctx,
                         const ScheduleTree &base_tree,
                         Proposal &p,
                         ScheduleTree &cand) {
    if (p.kind == ProposalKind::PrebuiltTree) {
        if (!p.prebuilt.has_value()) {
            return false;
        }
        cand = std::move(*p.prebuilt);
        return true;
    }

    cand = base_tree;
    if (p.has_flag(ProposalFlags::ClearComputeWith) && !p.target_func.empty()) {
        clear_compute_with_links(cand, p.target_func);
    }

    switch (p.kind) {
    case ProposalKind::Inline:
        return place_inline(cand, ctx.dag, p.target_func_idx);
    case ProposalKind::ComputeAt: {
        if (!place_compute_at(cand, ctx.dag, p.target_func_idx, p.host_func, p.compute_var,
                              p.mem_type, p.has_flag(ProposalFlags::HoistStorage))) {
            return false;
        }
        if (p.has_flag(ProposalFlags::ClearBoundExtents)) {
            if (FuncScheduleSpec *fs = cand.find_func(p.target_func)) {
                fs->bound_extents.clear();
            }
        }
        if (p.has_flag(ProposalFlags::RetileGpuShared)) {
            retile_attached_gpu_shared(
                cand.funcs[static_cast<size_t>(p.target_func_idx)],
                ctx.dag.nodes[static_cast<size_t>(p.target_func_idx)],
                ctx, p.retile_box, cand.find_func(p.host_func));
        } else if (p.has_flag(ProposalFlags::RetileAfterPlace)) {
            retile_attached(
                cand.funcs[static_cast<size_t>(p.target_func_idx)],
                ctx.dag.nodes[static_cast<size_t>(p.target_func_idx)],
                ctx, p.retile_depth);
        }
        return true;
    }
    case ProposalKind::SlidingWindow: {
        if (!place_sliding_window(cand, ctx.dag, p.target_func_idx, p.host_func,
                                  p.store_var, p.compute_var, p.dim_var, p.factor)) {
            return false;
        }
        if (p.has_flag(ProposalFlags::RetileAfterPlace)) {
            retile_attached(
                cand.funcs[static_cast<size_t>(p.target_func_idx)],
                ctx.dag.nodes[static_cast<size_t>(p.target_func_idx)],
                ctx, p.retile_depth);
        }
        return true;
    }
    case ProposalKind::StorageLayout:
        return set_storage_layout(cand, p.target_func_idx, p.storage_order, p.dim_var,
                                  p.factor, p.has_flag(ProposalFlags::ResetStorageOrder),
                                  p.has_flag(ProposalFlags::ClearAlignment));
    case ProposalKind::StageLoops:
        return set_stage_loops(cand, ctx.dag, p.target_func_idx, std::move(p.stage_plan));
    case ProposalKind::NeverPartition:
        return set_never_partition(cand, p.target_func_idx, p.has_flag(ProposalFlags::Enable));
    case ProposalKind::Prefetch:
        return add_prefetch(cand, p.target_func_idx, p.stage_idx, p.prefetch);
    case ProposalKind::TargetDirective:
        return set_loop_bindings(cand, p.target_func_idx, 0, {}, {}, {p.directive});
    case ProposalKind::RFactor:
        return set_rfactor(cand, ctx.dag, p.target_func_idx, p.stage_idx, p.dim_var, p.factor,
                           p.has_flag(ProposalFlags::VectorizeIntermediate));
    case ProposalKind::SelfWrapper:
        return add_self_wrapper(cand, ctx.dag, p.target_func_idx, p.compute_var, p.mem_type, p.factor);
    case ProposalKind::RootKeepLoops:
        return place_root_keep_loops(cand, ctx.dag, p.target_func_idx,
                                     p.has_flag(ProposalFlags::ParallelizeOutermost));
    case ProposalKind::PrebuiltTree:
        return false;
    }
    return false;
}

std::vector<ScheduleMove> run_tactic_pipeline(const TacticRegistry &registry,
                                              const TacticContext &ctx,
                                              const ScheduleTree &base_tree,
                                              uint32_t trigger_mask) {
    // Stage 1: Estimate (computed once per `base_tree` and shared across all matching tactics).
    ScheduleEstimate owned_estimate;
    TacticContext eff_ctx = ctx;
    eff_ctx.active_triggers = trigger_mask;
    if (eff_ctx.estimate == nullptr) {
        owned_estimate = estimate_schedule(
            ctx.dag, ctx.trace, base_tree, ctx.hw_model, ctx.tuning, ctx.target_subgraph_id, ctx.telemetry);
        eff_ctx.estimate = &owned_estimate;
    }

    // Stage 2 & 3: Propose & Synthesize in tactic registration order.
    const uint32_t req_phase = trigger_mask & TacticTrigger::PhaseMask;
    std::vector<ScheduleMove> raw_moves;
    for (const TacticDef *tactic : registry.tactics()) {
        const uint32_t t_trig = tactic->triggers;
        if ((t_trig & trigger_mask) == 0u) {
            continue;
        }
        const uint32_t t_phase = t_trig & TacticTrigger::PhaseMask;
        if (req_phase != 0u && t_phase != 0u && (t_phase & req_phase) == 0u) {
            continue;
        }
        if (tactic->make_proposals != nullptr) {
            std::vector<Proposal> t_proposals;
            tactic->make_proposals(eff_ctx, base_tree, t_proposals);
            for (Proposal &p : t_proposals) {
                if (!proposal_touches_target_subgraph(
                        ctx.dag, ctx.target_subgraph_id, p.subgraph_id, p.mutated_funcs)) {
                    continue;
                }
                ScheduleTree cand;
                if (!synthesize_proposal(eff_ctx, base_tree, p, cand)) {
                    continue;
                }
                if (p.mutated_funcs.empty() && !p.target_func.empty()) {
                    p.mutated_funcs.insert(p.target_func);
                }
                emit_move(raw_moves, std::move(p.tactic_name), std::move(p.target_func), std::move(cand),
                          p.subgraph_id, std::move(p.mutated_funcs), p.estimated_delta_ns,
                          std::move(p.rationale), p.domains_mask);
            }
        }
    }

    // Stage 4: Constrain (subgraph filter, legalize, hash dedup, rank).
    return constrain_and_rank_moves(eff_ctx, base_tree, raw_moves);
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
