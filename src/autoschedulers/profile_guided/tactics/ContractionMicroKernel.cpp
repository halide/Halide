#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "schedule/State.h"

#include <algorithm>
#include <utility>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

const FuncNode *find_mma_epilogue(const TacticalContext &ctx,
                                  const ScheduleTree &base_tree,
                                  const FuncNode &prod_node,
                                  const ComputeUnitSpec &unit) {
    if (prod_node.is_output || prod_node.consumers.size() != 1) {
        return nullptr;
    }
    const FuncNode *epilogue = ctx.dag.find_node(prod_node.consumers[0]);
    if (!epilogue || is_extern_func(*epilogue) || epilogue->stages.size() != 1 ||
        !epilogue->stages[0].rvars.empty() || epilogue->root_bounds.size() != 2) {
        return nullptr;
    }
    const FuncScheduleSpec *epi_spec = base_tree.find_func(epilogue->name);
    if (!epi_spec || epi_spec->placement != PlacementKind::ComputeRoot ||
        epi_spec->has_lock(ScheduleLock::Stages)) {
        return nullptr;
    }
    bool is_identity_edge = false;
    for (const EdgeFootprint &ef : epilogue->incoming_edges) {
        if (ef.producer_name == prod_node.name && ef.relation.is_pointwise_identity()) {
            is_identity_edge = true;
            break;
        }
    }
    if (!is_identity_edge) {
        return nullptr;
    }
    if (epilogue->root_bounds[0].extent_est < unit.tile_n || epilogue->root_bounds[1].extent_est < unit.tile_m) {
        return nullptr;
    }
    return epilogue;
}

const FuncNode *find_amx_rhs_operand(const TacticalContext &ctx, const FuncNode &prod_node) {
    for (const EdgeFootprint &ef : prod_node.incoming_edges) {
        if (ef.consumer_stage != 1 || ef.relation.dims.size() != 2) {
            continue;
        }
        const FuncNode *cand_p = ctx.dag.find_node(ef.producer_name);
        if (!cand_p || is_extern_func(*cand_p) || cand_p->stages.size() != 1 ||
            !cand_p->stages[0].rvars.empty() || cand_p->root_bounds.size() != 2) {
            continue;
        }
        if (ef.relation.dims[0].is_identity_on(0) &&
            ef.relation.dims[1].kind == CoordKind::Affine &&
            ef.relation.dims[1].depends_on_rvar &&
            ef.relation.dims[1].var_ordinal == 2) {
            return cand_p;
        }
    }
    return nullptr;
}

std::pair<StageScheduleSpec, StageScheduleSpec> make_mma_stages(const std::string &px,
                                                                const std::string &py,
                                                                const std::string &rk,
                                                                int tile_n,
                                                                int tile_m,
                                                                int tile_k) {
    StageScheduleSpec pst0;
    pst0.stage_index = 0;
    pst0.splits.push_back({px, "pg_rxo", "pg_rxi", tile_n, TailStrategy::GuardWithIf, false});
    pst0.splits.push_back({py, "pg_ryo", "pg_ryi", tile_m, TailStrategy::GuardWithIf, false});
    pst0.reorder_vars = {"pg_rxi", "pg_ryi", "pg_rxo", "pg_ryo"};
    pst0.bindings = {{"pg_rxi", LoopAnnotation::Vectorize, false},
                     {"pg_ryi", LoopAnnotation::Vectorize, false}};

    StageScheduleSpec pst1;
    pst1.stage_index = 1;
    pst1.splits.push_back({px, "pg_uxo", "pg_urxi", tile_n, TailStrategy::GuardWithIf, false});
    pst1.splits.push_back({py, "pg_uyo", "pg_uryi", tile_m, TailStrategy::GuardWithIf, false});
    pst1.splits.push_back({rk, "pg_rro", "pg_rri", tile_k, TailStrategy::GuardWithIf, true});
    pst1.reorder_vars = {"pg_rri", "pg_urxi", "pg_uryi", "pg_uxo", "pg_uyo", "pg_rro"};
    pst1.use_atomic = true;
    pst1.bindings = {{"pg_rri", LoopAnnotation::Vectorize, true},
                     {"pg_urxi", LoopAnnotation::Vectorize, false},
                     {"pg_uryi", LoopAnnotation::Vectorize, false}};
    return {std::move(pst0), std::move(pst1)};
}

bool attach_mma_accumulator(ScheduleTree &cand,
                            const TacticalContext &ctx,
                            const FuncNode &prod_node,
                            const StageAnalysis &upd_sa,
                            const FuncNode &epilogue,
                            const std::string &anchor_var,
                            const ComputeUnitSpec &unit,
                            int tile_k) {
    if (!attach_compute_at(cand, ctx.dag, prod_node.topo_index, epilogue.name, anchor_var,
                           MemoryType::Tile, /*hoist=*/false)) {
        return false;
    }
    auto [pst0, pst1] = make_mma_stages(prod_node.root_bounds[0].var, prod_node.root_bounds[1].var,
                                        upd_sa.rvars[0].var, unit.tile_n, unit.tile_m, tile_k);
    return tile_and_order_stage(cand, ctx.dag, prod_node.topo_index, std::move(pst0)) &&
           tile_and_order_stage(cand, ctx.dag, prod_node.topo_index, std::move(pst1));
}

class ContractionMicroKernelTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "ContractionMicroKernel";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::ComputeBound;
    }

    std::string explain_applied(const ExplainContext &ctx, int func_idx) const override {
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

    std::string diagnose_missed(const ExplainContext &ctx, int func_idx) const override {
        if (func_idx < 0 || static_cast<size_t>(func_idx) >= ctx.dag.nodes.size() ||
            static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
            return {};
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(func_idx)];
        const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
        if (node.is_output || is_extern_func(node) || spec.memory_type == MemoryType::Tile ||
            node.stages.size() != 2) {
            return {};
        }
        const StageAnalysis &upd_sa = node.stages[1];
        if (!upd_sa.algebra.contraction.has_value() || !upd_sa.algebra.contraction->is_bilinear_mma ||
            upd_sa.pure_dims.size() != 2 || upd_sa.rvars.size() != 1) {
            return {};
        }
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
        return {};
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        for (const FuncNode &node : ctx.dag.nodes) {
            if (is_extern_func(node)) {
                continue;
            }
            const FuncScheduleSpec *fspec = base_tree.find_func(node.name);
            if (!fspec || fspec->has_lock(ScheduleLock::Stages)) {
                continue;
            }
            const Type out_t = widest_output_type(node);

            for (const StageAnalysis &sa : node.stages) {
                auto units = ctx.hw_model.caps.matching_units_for_stage(sa.algebra, out_t);
                for (const ComputeUnitSpec *unit : units) {
                    if (unit->kind == ComputeUnitKind::StreamingSIMD &&
                        fspec->placement != PlacementKind::ComputeInline) {
                        propose_sme_streaming_move(ctx, base_tree, node, sa, *unit, out);
                    } else if (unit->kind == ComputeUnitKind::MatrixTile &&
                               sa.stage_index == 1 && node.stages.size() == 2 &&
                               sa.pure_dims.size() == 2 && sa.rvars.size() == 1) {
                        propose_matrix_tile_move(ctx, base_tree, node, sa, *unit, out);
                    }
                }
            }
        }
    }

private:
    void propose_sme_streaming_move(const TacticalContext &ctx,
                                    const ScheduleTree &base_tree,
                                    const FuncNode &node,
                                    const StageAnalysis &sa,
                                    const ComputeUnitSpec &unit,
                                    std::vector<ScheduleMove> &out) const {
        const FuncScheduleSpec *orig = base_tree.find_func(node.name);
        if (!orig) {
            return;
        }
        const StageScheduleSpec *orig_st = find_stage_spec(*orig, sa.stage_index);
        if (!orig_st || orig_st->rfactor.enabled || orig_st->use_atomic ||
            !orig_st->sme_streaming_var.empty()) {
            return;
        }

        const SimulatedStage sim = simulate_stage_loops(node, ctx.trace, *orig_st);
        if (!sim.valid || sim.inner_to_outer.size() < 2) {
            return;
        }
        std::string vec_var;
        std::string stream_var;
        for (const SimulatedLoop &sl : sim.inner_to_outer) {
            if (sl.annotation == LoopAnnotation::Parallel) {
                break;
            }
            if (sl.annotation == LoopAnnotation::Vectorize && vec_var.empty()) {
                vec_var = sl.var;
            }
            stream_var = sl.var;
        }
        if (vec_var.empty() || stream_var.empty() || stream_var == vec_var) {
            return;
        }

        const int elem_bits = std::max(8, node.bytes_per_point * 8);
        const int sme_lanes = std::max(2, unit.vector_bits / elem_bits);
        ScheduleTree cand = base_tree;
        StageScheduleSpec new_st = *orig_st;
        for (SplitDirective &sp : new_st.splits) {
            if (sp.inner_var == vec_var && !sp.is_rvar && sp.factor < sme_lanes) {
                sp.factor = sme_lanes;
                sp.tail = TailStrategy::GuardWithIf;
            }
        }
        if (orig->placement == PlacementKind::ComputeRoot) {
            new_st.sme_streaming_var = stream_var;
        }
        if (tile_and_order_stage(cand, ctx.dag, node.topo_index, std::move(new_st)) &&
            bind_execution_unit(
                cand, node.topo_index, sa.stage_index, {},
                {TargetDirective{TargetDirectiveKind::SMEStreaming, stream_var, unit.vector_bits}})) {
            emit_move(out, std::string(name()) + ":" + unit.id, node.name, std::move(cand), node.subgraph_id,
                      {node.name}, ctx.tuning.tactics.sme_streaming_priority,
                      "enabled " + std::to_string(unit.vector_bits) + "-bit SME2 streaming on loop " + stream_var,
                      ScheduleLock::Stages);
        }
    }

    void propose_matrix_tile_move(const TacticalContext &ctx,
                                  const ScheduleTree &base_tree,
                                  const FuncNode &prod_node,
                                  const StageAnalysis &upd_sa,
                                  const ComputeUnitSpec &unit,
                                  std::vector<ScheduleMove> &out) const {
        const FuncNode *epilogue = find_mma_epilogue(ctx, base_tree, prod_node, unit);
        if (epilogue == nullptr) {
            return;
        }
        if (ctx.hw_model.caps.is_gpu) {
            propose_wmma_tile_move(ctx, base_tree, prod_node, upd_sa, *epilogue, unit, out);
        } else {
            propose_amx_tile_move(ctx, base_tree, prod_node, upd_sa, *epilogue, unit, out);
        }
    }

    void propose_amx_tile_move(const TacticalContext &ctx,
                               const ScheduleTree &base_tree,
                               const FuncNode &prod_node,
                               const StageAnalysis &upd_sa,
                               const FuncNode &epilogue,
                               const ComputeUnitSpec &unit,
                               std::vector<ScheduleMove> &out) const {
        const FuncNode *rhs_node = find_amx_rhs_operand(ctx, prod_node);
        if (!rhs_node) {
            return;
        }
        const int elem_bytes = std::max(1, widest_output_type(*rhs_node).bytes());
        if (elem_bytes > 2 || (4 % elem_bytes) != 0) {
            return;
        }
        const int vnni_group = 4 / elem_bytes;
        const int eff_tile_k = (elem_bytes == 2) ? std::min(unit.tile_k, 32) : unit.tile_k;
        const int64_t ext_x = epilogue.root_bounds[0].extent_est;
        const int64_t ext_k = upd_sa.rvars[0].extent_est;
        if (ext_k < eff_tile_k || (eff_tile_k % vnni_group) != 0) {
            return;
        }

        ScheduleTree cand = base_tree;
        {
            const std::string &ox = epilogue.root_bounds[0].var;
            const std::string &oy = epilogue.root_bounds[1].var;
            StageScheduleSpec ost;
            ost.stage_index = 0;
            ost.splits.push_back({ox, "pg_bx", "pg_mmxi", unit.tile_n, TailStrategy::GuardWithIf, false});
            ost.splits.push_back({oy, "pg_by", "pg_mmyi", unit.tile_m, TailStrategy::GuardWithIf, false});
            ost.reorder_vars = {"pg_mmxi", "pg_mmyi", "pg_by", "pg_bx"};
            ost.bindings.push_back({"pg_mmxi", LoopAnnotation::Vectorize, false});
            ost.bindings.push_back({"pg_mmyi", LoopAnnotation::Vectorize, false});
            if (ctx.hw_model.caps.supports_cpu_threads && ext_x >= static_cast<int64_t>(unit.tile_n) * 2) {
                ost.bindings.push_back({"pg_bx", LoopAnnotation::Parallel, false});
            }
            if (!tile_and_order_stage(cand, ctx.dag, epilogue.topo_index, std::move(ost))) {
                return;
            }
        }

        {
            if (!attach_compute_at(cand, ctx.dag, rhs_node->topo_index, epilogue.name,
                                   "pg_bx", MemoryType::Auto, /*hoist=*/false)) {
                return;
            }
            const std::string &bx_var = rhs_node->root_bounds[0].var;
            const std::string &bk_var = rhs_node->root_bounds[1].var;
            StageScheduleSpec bst;
            bst.stage_index = 0;
            bst.splits.push_back({bx_var, "pg_bxo", "pg_bxi", unit.tile_n, TailStrategy::GuardWithIf, false});
            bst.splits.push_back({bk_var, "pg_lko", "pg_lki", vnni_group, TailStrategy::GuardWithIf, false});
            bst.reorder_vars = {"pg_lki", "pg_bxi", "pg_bxo", "pg_lko"};
            bst.bindings = {{"pg_lki", LoopAnnotation::Vectorize, false},
                            {"pg_bxi", LoopAnnotation::Vectorize, false}};
            if (!tile_and_order_stage(cand, ctx.dag, rhs_node->topo_index, std::move(bst)) ||
                !bind_execution_unit(
                    cand, rhs_node->topo_index, 0, {}, {},
                    {TargetDirective{TargetDirectiveKind::VNNISplitStorage, bk_var, vnni_group}})) {
                return;
            }
        }

        if (attach_mma_accumulator(cand, ctx, prod_node, upd_sa, epilogue, "pg_by", unit, eff_tile_k)) {
            emit_move(out, std::string(name()) + ":" + unit.id, prod_node.name, std::move(cand),
                      epilogue.subgraph_id, {prod_node.name, epilogue.name, rhs_node->name},
                      ctx.tuning.tactics.matrix_tile_priority,
                      "mapped bilinear contraction to " + unit.id + " (" +
                          std::to_string(unit.tile_m) + "x" + std::to_string(unit.tile_n) + "x" +
                          std::to_string(eff_tile_k) + ") MemoryType::Tile with VNNI-packed RHS",
                      ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
        }
    }

    void propose_wmma_tile_move(const TacticalContext &ctx,
                                const ScheduleTree &base_tree,
                                const FuncNode &prod_node,
                                const StageAnalysis &upd_sa,
                                const FuncNode &epilogue,
                                const ComputeUnitSpec &unit,
                                std::vector<ScheduleMove> &out) const {
        const int64_t ext_x = epilogue.root_bounds[0].extent_est;
        const int64_t ext_k = upd_sa.rvars[0].extent_est;
        if (ext_k < unit.tile_k) {
            return;
        }

        const int warps = (ext_x >= static_cast<int64_t>(unit.tile_n) * 2) ? 2 : 1;
        ScheduleTree cand = base_tree;

        {
            const std::string &ox = epilogue.root_bounds[0].var;
            const std::string &oy = epilogue.root_bounds[1].var;
            StageScheduleSpec ost;
            ost.stage_index = 0;
            ost.splits.push_back({ox, "pg_bx", "pg_xi", unit.tile_n * warps, TailStrategy::GuardWithIf, false});
            ost.splits.push_back({"pg_xi", "pg_xt", "pg_mmxi", unit.tile_n, TailStrategy::GuardWithIf, false});
            ost.splits.push_back({oy, "pg_by", "pg_mmyi", unit.tile_m, TailStrategy::GuardWithIf, false});
            ost.reorder_vars = {"pg_mmxi", "pg_mmyi", "pg_xt", "pg_bx", "pg_by"};
            ost.bindings.push_back({"pg_mmxi", LoopAnnotation::Vectorize, false});
            ost.bindings.push_back({"pg_mmyi", LoopAnnotation::Vectorize, false});
            if (warps > 1) {
                ost.bindings.push_back({"pg_xt", LoopAnnotation::GPUThread, false});
            }
            ost.bindings.push_back({"pg_bx", LoopAnnotation::GPUBlock, false});
            ost.bindings.push_back({"pg_by", LoopAnnotation::GPUBlock, false});
            if (!tile_and_order_stage(cand, ctx.dag, epilogue.topo_index, std::move(ost))) {
                return;
            }
        }

        if (attach_mma_accumulator(cand, ctx, prod_node, upd_sa, epilogue, "pg_xt", unit, unit.tile_k)) {
            emit_move(out, std::string(name()) + ":" + unit.id, prod_node.name, std::move(cand),
                      epilogue.subgraph_id, {prod_node.name, epilogue.name}, ctx.tuning.tactics.matrix_tile_priority,
                      "mapped bilinear contraction to " + unit.id + " (" +
                          std::to_string(unit.tile_m) + "x" + std::to_string(unit.tile_n) + "x" +
                          std::to_string(unit.tile_k) + ") MemoryType::Tile cooperative matrix unit",
                      ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_contraction_micro_kernel_tactic() {
    return std::make_unique<ContractionMicroKernelTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
