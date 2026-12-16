#include "proposals/ReductionProposals.h"
#include "tactics/TacticSupport.h"

#include "analysis/Dataflow.h"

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
    return {};
}

std::string diagnose_missed(const ExplainContext &ctx, int func_idx) {
    if (func_idx < 0 || static_cast<size_t>(func_idx) >= ctx.dag.nodes.size() ||
        static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
        return {};
    }
    const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(func_idx)];
    const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
    if (!node.is_output && !is_extern_func(node) && spec.memory_type != MemoryType::Tile &&
        node.stages.size() == 2) {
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
                    return "bilinear contraction matches hardware matrix unit " + unit->id +
                           " (" + std::to_string(unit->tile_m) + "x" + std::to_string(unit->tile_n) +
                           "x" + std::to_string(unit->tile_k) + "), but is not staged in MemoryType::Tile.";
                }
            }
        }
    }
    if (!is_extern_func(node) && spec.placement == PlacementKind::ComputeRoot &&
        spec.memory_type != MemoryType::Tile && spec.unroll_factor <= 1 &&
        node.stages.size() >= 2 && node.root_bounds.size() >= 2) {
        for (const StageAnalysis &sa : node.stages) {
            if (sa.algebra.contraction.has_value() && sa.algebra.contraction->is_bilinear_mma &&
                !sa.rvars.empty() && sa.rvars[0].extent_est >= 32) {
                return "bilinear contraction has no register accumulator blocking (unroll_factor=1); register tiling would raise arithmetic intensity.";
            }
        }
    }
    return {};
}

}  // namespace

const TacticDef tile_reduction_tactic{
    "TileReduction",
    TacticTrigger::Seed | TacticTrigger::ComputeBound | TacticTrigger::MemoryBound,
    make_tile_reduction_proposals,
    explain_applied,
    diagnose_missed};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
