#include "tactics/TacticHelpers.h"
#include "tactics/Tactics.h"

#include "synthesis/Legality.h"

#include <algorithm>
#include <unordered_set>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

void TacticRegistry::register_tactic(std::unique_ptr<ScheduleTactic> tactic) {
    if (tactic != nullptr) {
        tactics_.push_back(std::move(tactic));
    }
}

std::vector<ScheduleMove> TacticRegistry::propose_raw_moves(const TacticalContext &ctx,
                                                            const ScheduleTree &base_tree,
                                                            uint32_t trigger_mask) const {
    std::vector<ScheduleMove> raw_moves;
    for (const auto &tactic : tactics_) {
        if ((tactic->triggers() & trigger_mask) == 0u) {
            continue;
        }
        tactic->propose(ctx, base_tree, raw_moves);
    }
    return raw_moves;
}

std::vector<ScheduleMove> TacticRegistry::propose_moves(const TacticalContext &ctx,
                                                        const ScheduleTree &base_tree,
                                                        uint32_t trigger_mask) const {
    std::vector<ScheduleMove> raw_moves = propose_raw_moves(ctx, base_tree, trigger_mask);

    std::unordered_set<uint64_t> seen{base_tree.structural_hash()};
    std::vector<ScheduleMove> legal_moves;
    legal_moves.reserve(raw_moves.size());
    for (ScheduleMove &mv : raw_moves) {
        apply_hardware_binding_and_legality(
            mv.candidate, ctx.dag, ctx.trace, ctx.target, ctx.hw_model.raw_profile, ctx.tuning.grammar);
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

std::vector<ScheduleTree> TacticRegistry::propose_candidates(const TacticalContext &ctx,
                                                             const ScheduleTree &base_tree,
                                                             uint32_t trigger_mask) const {
    std::vector<ScheduleMove> moves = propose_moves(ctx, base_tree, trigger_mask);
    std::vector<ScheduleTree> out;
    out.reserve(moves.size());
    for (ScheduleMove &mv : moves) {
        out.push_back(std::move(mv.candidate));
    }
    return out;
}

const TacticRegistry &TacticRegistry::default_registry() {
    static const TacticRegistry reg = []() {
        TacticRegistry r;
        r.register_tactic(make_subgraph_fusion_lattice_tactic());
        r.register_tactic(make_group_merge_tactic());
        r.register_tactic(make_gather_split_cone_tactic());
        r.register_tactic(make_slice_pyramid_hoist_tactic());
        r.register_tactic(make_contraction_micro_kernel_tactic());
        r.register_tactic(make_accumulator_blocking_tactic());
        r.register_tactic(make_scatter_privatization_tactic());
        r.register_tactic(make_rfactor_reduction_tactic());
        r.register_tactic(make_atomic_reduction_tactic());
        r.register_tactic(make_rvar_chunking_tactic());
        r.register_tactic(make_memory_tier_promotion_tactic());
        r.register_tactic(make_edge_operand_staging_tactic());
        r.register_tactic(make_rvar_slice_staging_tactic());
        r.register_tactic(make_external_gather_staging_tactic());
        r.register_tactic(make_async_shared_copy_tactic());
        r.register_tactic(make_double_stage_register_tactic());
        r.register_tactic(make_block_register_accumulator_tactic());
        r.register_tactic(make_sliding_ring_fold_tactic());
        r.register_tactic(make_cache_block_tiling_tactic());
        r.register_tactic(make_gpu_thread_coarsening_tactic());
        r.register_tactic(make_sibling_fusion_tactic());
        return r;
    }();
    return reg;
}

const TacticRegistry &TacticRegistry::cegar_registry() {
    static const TacticRegistry reg = []() {
        TacticRegistry r;
        r.register_tactic(make_sibling_fusion_tactic());
        r.register_tactic(make_guard_synthesis_tactic());
        r.register_tactic(make_gather_scatter_layout_tactic());
        r.register_tactic(make_utilization_and_tail_tactic());
        r.register_tactic(make_vector_and_locality_tactic());
        r.register_tactic(make_outward_hoist_tactic());
        r.register_tactic(make_inward_fusion_tactic());
        r.register_tactic(make_lca_ladder_step_tactic());
        r.register_tactic(make_root_parallel_fuse_tactic());
        r.register_tactic(make_soft_cut_clone_tactic());
        r.register_tactic(make_tile_and_unroll_tactic());
        r.register_tactic(make_execution_tuning_tactic());
        return r;
    }();
    return reg;
}

const TacticRegistry &TacticRegistry::all_tactics() {
    static const TacticRegistry reg = []() {
        TacticRegistry r;
        r.register_tactic(make_subgraph_fusion_lattice_tactic());
        r.register_tactic(make_group_merge_tactic());
        r.register_tactic(make_gather_split_cone_tactic());
        r.register_tactic(make_slice_pyramid_hoist_tactic());
        r.register_tactic(make_contraction_micro_kernel_tactic());
        r.register_tactic(make_accumulator_blocking_tactic());
        r.register_tactic(make_scatter_privatization_tactic());
        r.register_tactic(make_rfactor_reduction_tactic());
        r.register_tactic(make_atomic_reduction_tactic());
        r.register_tactic(make_rvar_chunking_tactic());
        r.register_tactic(make_memory_tier_promotion_tactic());
        r.register_tactic(make_edge_operand_staging_tactic());
        r.register_tactic(make_rvar_slice_staging_tactic());
        r.register_tactic(make_external_gather_staging_tactic());
        r.register_tactic(make_async_shared_copy_tactic());
        r.register_tactic(make_double_stage_register_tactic());
        r.register_tactic(make_block_register_accumulator_tactic());
        r.register_tactic(make_sliding_ring_fold_tactic());
        r.register_tactic(make_cache_block_tiling_tactic());
        r.register_tactic(make_gpu_thread_coarsening_tactic());
        r.register_tactic(make_recompute_or_store_tactic());
        r.register_tactic(make_sibling_fusion_tactic());
        r.register_tactic(make_guard_synthesis_tactic());
        r.register_tactic(make_gather_scatter_layout_tactic());
        r.register_tactic(make_utilization_and_tail_tactic());
        r.register_tactic(make_vector_and_locality_tactic());
        r.register_tactic(make_outward_hoist_tactic());
        r.register_tactic(make_inward_fusion_tactic());
        r.register_tactic(make_lca_ladder_step_tactic());
        r.register_tactic(make_root_parallel_fuse_tactic());
        r.register_tactic(make_soft_cut_clone_tactic());
        r.register_tactic(make_tile_and_unroll_tactic());
        r.register_tactic(make_execution_tuning_tactic());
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
