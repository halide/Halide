#include "proposals/MappingProposals.h"
#include "tactics/TacticSupport.h"

#include "analysis/Dataflow.h"
#include "util/Format.h"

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

    if (spec.memory_type == MemoryType::Tile) {
        const Type out_t = widest_output_type(node);
        for (const StageAnalysis &sa : node.stages) {
            for (const ComputeUnitSpec *unit :
                 ctx.hw_model.caps.matching_units_for_stage(sa.algebra, out_t)) {
                if (unit->kind == ComputeUnitKind::MatrixTile) {
                    return "Mapped bilinear contraction onto hardware matrix tile unit " + unit->id +
                           " (" + std::to_string(unit->tile_m) + "x" + std::to_string(unit->tile_n) +
                           "x" + std::to_string(unit->tile_k) + ").";
                }
            }
        }
    }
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
    if (spec.placement == PlacementKind::ComputeRoot && !spec.stages.empty()) {
        for (const SplitDirective &sp : spec.stages[0].splits) {
            if (sp.outer_var == "pg_inv_yo") {
                return "Inverts outer broadcast slice loops inside spatial strip parallelism to avoid redundant lower-dimensional producer work.";
            }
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
    if (is_extern_func(node)) {
        return {};
    }

    // 1. Hardware matrix tile / contraction register blocking checks (`TileReduction`).
    if (!node.is_output && spec.memory_type != MemoryType::Tile && node.stages.size() == 2) {
        const StageAnalysis &upd_sa = node.stages[1];
        if (upd_sa.algebra.contraction.has_value() && upd_sa.algebra.contraction->is_bilinear_mma &&
            upd_sa.pure_dims.size() == 2 && upd_sa.rvars.size() == 1) {
            const Type out_t = widest_output_type(node);
            for (const ComputeUnitSpec *unit :
                 ctx.hw_model.caps.matching_units_for_stage(upd_sa.algebra, out_t)) {
                if (unit->kind == ComputeUnitKind::MatrixTile &&
                    upd_sa.rvars[0].extent_est >= unit->tile_k &&
                    node.root_bounds.size() == 2 &&
                    node.root_bounds[0].extent_est >= unit->tile_n &&
                    node.root_bounds[1].extent_est >= unit->tile_m) {
                    return "bilinear contraction matches hardware matrix unit " + unit->id + " (" +
                           std::to_string(unit->tile_m) + "x" + std::to_string(unit->tile_n) + "x" +
                           std::to_string(unit->tile_k) + "), but is not staged in MemoryType::Tile.";
                }
            }
        }
    }
    if (spec.placement == PlacementKind::ComputeRoot && spec.memory_type != MemoryType::Tile &&
        spec.unroll_factor <= 1 && node.stages.size() >= 2 && node.root_bounds.size() >= 2) {
        for (const StageAnalysis &sa : node.stages) {
            if (sa.algebra.contraction.has_value() && sa.algebra.contraction->is_bilinear_mma &&
                !sa.rvars.empty() && sa.rvars[0].extent_est >= 32) {
                return "bilinear contraction has no register accumulator blocking (unroll_factor=1); register tiling would raise arithmetic intensity.";
            }
        }
    }

    // 2. Starved associative reduction parallelism check (`ParallelizeReduction`).
    if (spec.placement == PlacementKind::ComputeRoot &&
        !has_staging(spec, StagingKind::SelfWrapRoot)) {
        const int target_par =
            ctx.hw_model.caps.is_gpu ?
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
    }

    // 3. CPU spatial tiling & sliding-window fold checks (`TuneLoops`).
    if (!ctx.hw_model.caps.is_gpu && node.root_bounds.size() >= 2) {
        if (!node.is_output && spec.placement == PlacementKind::StoreAtComputeAt &&
            !spec.fold_storage.has_value()) {
            const int64_t span_y = max_outgoing_stencil_span(ctx.dag, node, 1);
            if (span_y >= 2 && span_y <= ctx.tuning.tactics.max_sliding_span_y &&
                node.root_bounds[1].extent_est >= 32) {
                return "sliding window along " + node.root_bounds[1].var +
                       " has no explicit fold_storage; a power-of-two ring buffer bounds its L1/L2 footprint.";
            }
        }
        if (spec.placement == PlacementKind::ComputeRoot && !spec.stages.empty() &&
            spec.stages[0].splits.empty() && node.root_bounds[1].extent_est >= 64) {
            const uint64_t l1_budget = tier_budget_bytes(ctx, MemoryTierId::L1D);
            const uint64_t row_bytes =
                static_cast<uint64_t>((std::max<int64_t>)(1, node.root_bounds[0].extent_est)) *
                static_cast<uint64_t>((std::max)(1, node.bytes_per_point));
            if (row_bytes > l1_budget * 2) {
                return "large 2D root stage (row " + format_bytes(static_cast<double>(row_bytes)) +
                       " > L1D budget) has no spatial tiling splits.";
            }
        }
    }
    return {};
}

}  // namespace

const TacticDef mapping_tree_tactic{
    "MappingTree",
    TacticTrigger::Seed | TacticTrigger::GroupMerge | TacticTrigger::CegarPhase |
        TacticTrigger::MemoryBound | TacticTrigger::ComputeBound |
        TacticTrigger::GatherScatter | TacticTrigger::LowParallelism,
    make_mapping_proposals,
    explain_applied,
    diagnose_missed,
    DecisionStage::Mapping};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
