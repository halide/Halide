#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "schedule/State.h"
#include "synthesis/Reduction.h"
#include "synthesis/Storage.h"
#include "synthesis/TensorTiler.h"
#include "synthesis/Tiling.h"

#include <algorithm>
#include <set>
#include <string>
#include <utility>
#include <vector>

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

class TileReductionTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "TileReduction";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::ComputeBound | TacticTrigger::MemoryBound;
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
        propose_accumulator_blocking(ctx, base_tree, out);
        propose_rvar_chunking(ctx, base_tree, out);
        propose_block_register_accumulator(ctx, base_tree, out);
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
        // Entering SME2 streaming mode incurs coprocessor transition latency (`smstart`/`smstop`);
        // skip tiny stages whose vector axis is narrower than one SME vector or whose total work
        // falls below the parallelization work threshold (`min_parallel_work_ops`).
        const auto &pdims = !sa.pure_dims.empty() ? sa.pure_dims : node.root_bounds;
        int64_t total_points = 1;
        for (const DimBound &db : pdims) {
            total_points *= (std::max<int64_t>)(1, db.extent_est);
        }
        for (const DimBound &rv : sa.rvars) {
            total_points *= (std::max<int64_t>)(1, rv.extent_est);
        }
        const int64_t stage_ops = (std::max<int64_t>)(1, sa.ops.total_alu_ops() + sa.ops.loads);
        if (total_points < ctx.tuning.grammar.min_parallel_work_ops / stage_ops) {
            return;
        }
        int64_t vec_dim_ext = 0;
        for (const SplitDirective &sp : orig_st->splits) {
            if (sp.inner_var == vec_var && !sp.is_rvar) {
                for (const DimBound &db : pdims) {
                    if (db.var == sp.old_var) {
                        vec_dim_ext = db.extent_est;
                        break;
                    }
                }
                break;
            }
        }
        if (vec_dim_ext < sme_lanes) {
            return;
        }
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
        const bool is_gpu = ctx.hw_model.caps.is_gpu;
        const int64_t ext_x = epilogue->root_bounds[0].extent_est;
        const int64_t ext_k = upd_sa.rvars[0].extent_est;

        // Descriptor capturing the target-specific matrix-tile differences (AMX VNNI vs. GPU WMMA)
        // so epilogue tiling, accumulator attachment, and move emission share one path.
        struct MatrixTilePlan {
            int warps = 1;
            int eff_tile_k = 0;
            int vnni_group = 0;
            const FuncNode *rhs_node = nullptr;
            std::string accum_anchor;
            std::string desc_suffix;
        };
        MatrixTilePlan plan;
        if (is_gpu) {
            if (ext_k < unit.tile_k) {
                return;
            }
            plan.warps = (ext_x >= static_cast<int64_t>(unit.tile_n) * 2) ? 2 : 1;
            plan.eff_tile_k = unit.tile_k;
            plan.accum_anchor = "pg_xt";
            plan.desc_suffix = ") MemoryType::Tile cooperative matrix unit";
        } else {
            plan.rhs_node = find_amx_rhs_operand(ctx, prod_node);
            if (!plan.rhs_node) {
                return;
            }
            const int elem_bytes = std::max(1, widest_output_type(*plan.rhs_node).bytes());
            if (elem_bytes > 2 || (4 % elem_bytes) != 0) {
                return;
            }
            plan.vnni_group = 4 / elem_bytes;
            plan.eff_tile_k = (elem_bytes == 2) ? std::min(unit.tile_k, 32) : unit.tile_k;
            if (ext_k < plan.eff_tile_k || (plan.eff_tile_k % plan.vnni_group) != 0) {
                return;
            }
            plan.accum_anchor = "pg_by";
            plan.desc_suffix = ") MemoryType::Tile with VNNI-packed RHS";
        }

        ScheduleTree cand = base_tree;
        {
            const std::string &ox = epilogue->root_bounds[0].var;
            const std::string &oy = epilogue->root_bounds[1].var;
            StageScheduleSpec ost;
            ost.stage_index = 0;
            if (is_gpu) {
                ost.splits.push_back({ox, "pg_bx", "pg_xi", unit.tile_n * plan.warps,
                                      TailStrategy::GuardWithIf, false});
                ost.splits.push_back({"pg_xi", "pg_xt", "pg_mmxi", unit.tile_n,
                                      TailStrategy::GuardWithIf, false});
                ost.splits.push_back({oy, "pg_by", "pg_mmyi", unit.tile_m,
                                      TailStrategy::GuardWithIf, false});
                ost.reorder_vars = {"pg_mmxi", "pg_mmyi", "pg_xt", "pg_bx", "pg_by"};
                ost.bindings.push_back({"pg_mmxi", LoopAnnotation::Vectorize, false});
                ost.bindings.push_back({"pg_mmyi", LoopAnnotation::Vectorize, false});
                if (plan.warps > 1) {
                    ost.bindings.push_back({"pg_xt", LoopAnnotation::GPUThread, false});
                }
                ost.bindings.push_back({"pg_bx", LoopAnnotation::GPUBlock, false});
                ost.bindings.push_back({"pg_by", LoopAnnotation::GPUBlock, false});
            } else {
                ost.splits.push_back({ox, "pg_bx", "pg_mmxi", unit.tile_n,
                                      TailStrategy::GuardWithIf, false});
                ost.splits.push_back({oy, "pg_by", "pg_mmyi", unit.tile_m,
                                      TailStrategy::GuardWithIf, false});
                ost.reorder_vars = {"pg_mmxi", "pg_mmyi", "pg_by", "pg_bx"};
                ost.bindings.push_back({"pg_mmxi", LoopAnnotation::Vectorize, false});
                ost.bindings.push_back({"pg_mmyi", LoopAnnotation::Vectorize, false});
                if (ctx.hw_model.caps.supports_cpu_threads &&
                    ext_x >= static_cast<int64_t>(unit.tile_n) * 2) {
                    ost.bindings.push_back({"pg_bx", LoopAnnotation::Parallel, false});
                }
            }
            if (!tile_and_order_stage(cand, ctx.dag, epilogue->topo_index, std::move(ost))) {
                return;
            }
        }

        std::set<std::string> mutated{prod_node.name, epilogue->name};
        if (plan.rhs_node != nullptr && plan.vnni_group > 0) {
            if (!attach_compute_at(cand, ctx.dag, plan.rhs_node->topo_index, epilogue->name,
                                   "pg_bx", MemoryType::Auto, /*hoist=*/false)) {
                return;
            }
            const std::string &bx_var = plan.rhs_node->root_bounds[0].var;
            const std::string &bk_var = plan.rhs_node->root_bounds[1].var;
            StageScheduleSpec bst;
            bst.stage_index = 0;
            bst.splits.push_back({bx_var, "pg_bxo", "pg_bxi", unit.tile_n,
                                  TailStrategy::GuardWithIf, false});
            bst.splits.push_back({bk_var, "pg_lko", "pg_lki", plan.vnni_group,
                                  TailStrategy::GuardWithIf, false});
            bst.reorder_vars = {"pg_lki", "pg_bxi", "pg_bxo", "pg_lko"};
            bst.bindings = {{"pg_lki", LoopAnnotation::Vectorize, false},
                            {"pg_bxi", LoopAnnotation::Vectorize, false}};
            if (!tile_and_order_stage(cand, ctx.dag, plan.rhs_node->topo_index, std::move(bst)) ||
                !bind_execution_unit(
                    cand, plan.rhs_node->topo_index, 0, {}, {},
                    {TargetDirective{TargetDirectiveKind::VNNISplitStorage, bk_var, plan.vnni_group}})) {
                return;
            }
            mutated.insert(plan.rhs_node->name);
        }

        if (attach_mma_accumulator(cand, ctx, prod_node, upd_sa, *epilogue,
                                   plan.accum_anchor, unit, plan.eff_tile_k)) {
            emit_move(out, std::string(name()) + ":" + unit.id, prod_node.name, std::move(cand),
                      epilogue->subgraph_id, std::move(mutated),
                      ctx.tuning.tactics.matrix_tile_priority,
                      "mapped bilinear contraction to " + unit.id + " (" +
                          std::to_string(unit.tile_m) + "x" + std::to_string(unit.tile_n) + "x" +
                          std::to_string(plan.eff_tile_k) + plan.desc_suffix,
                      ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
        }
    }

    static bool is_spatially_thread_private(const FuncGraphInfo &dag, const FuncNode &node) {
        for (const std::string &cname : node.consumers) {
            const FuncNode *cn = dag.find_node(cname);
            if (!cn) {
                continue;
            }
            for (const EdgeFootprint &ef : cn->incoming_edges) {
                if (ef.producer_name != node.name) {
                    continue;
                }
                if (ef.has_data_dependent_gather || ef.is_upsample || ef.is_downsample ||
                    !ef.is_pointwise) {
                    return false;
                }
            }
        }
        return true;
    }

    void propose_accumulator_blocking(const TacticalContext &ctx,
                                      const ScheduleTree &base_tree,
                                      std::vector<ScheduleMove> &out) const {
        const bool is_gpu = ctx.hw_model.caps.is_gpu;
        const HardwareProfile &hw = ctx.hw_model.raw_profile;
        const GrammarConfig &gtune = ctx.tuning.grammar;
        const double prio = ctx.tuning.tactics.local_rewrite_priority;

        for (const FuncNode &node : ctx.dag.nodes) {
            if (is_extern_func(node) || node.stages.size() < 2 || node.root_bounds.size() < 2) {
                continue;
            }
            const FuncScheduleSpec *orig = base_tree.find_func(node.name);
            if (!orig || orig->placement != PlacementKind::ComputeRoot ||
                orig->memory_type == MemoryType::Tile ||
                orig->has_lock(ScheduleLock::Stages) || orig->has_lock(ScheduleLock::SplitFactors) ||
                has_upstream_attached_producers(base_tree, node.name)) {
                continue;
            }
            const int min_rvar = (std::max)(2, ctx.tuning.tactics.contraction_min_rvar_extent);
            const bool has_contraction = any_stage(node, [&](const StageAnalysis &sa) {
                if (!sa.algebra.contraction.has_value() || sa.rvars.empty()) {
                    return false;
                }
                int64_t total_rv = 1;
                for (const auto &rv : sa.rvars) {
                    total_rv *= (std::max<int64_t>)(1, rv.extent_est);
                    if (total_rv >= min_rvar) {
                        return true;
                    }
                }
                return false;
            });
            if (!has_contraction) {
                continue;
            }

            if (!is_gpu) {
                const int nat_v = (std::max)(2, natural_vector_lanes(node, hw));
                const bool channel_first =
                    (node.preferred_reuse_lane_dim == 0 ||
                     (node.preferred_reuse_lane_dim < 0 && node.root_bounds.size() >= 3 &&
                      node.root_bounds[0].extent_est >= nat_v && node.root_bounds[0].extent_est <= 128 &&
                      node.root_bounds[1].extent_est >= 16 && node.root_bounds[2].extent_est >= 16));
                if ((node.preferred_reuse_lane_dim < 0 && !channel_first) ||
                    !gtune.enable_reuse_matrix_axis) {
                    continue;
                }
                const int64_t ext_x =
                    node.root_bounds.size() >= 2 ? node.root_bounds[1].extent_est : 0;
                const int64_t ext_y =
                    node.root_bounds.size() >= 3 ? node.root_bounds[2].extent_est : 0;
                const auto shapes = synthesize_cpu_register_micro_tiles(
                    ctx.hw_model, gtune, ctx.tuning.tactics.accumulator_blocking_max_cpu_shapes,
                    ext_x, ext_y);
                const std::vector<std::string> pargs = get_pure_storage_args(node);
                std::vector<std::string> reuse_order;
                if (node.preferred_reuse_lane_dim > 0 &&
                    static_cast<size_t>(node.preferred_reuse_lane_dim) < pargs.size()) {
                    reuse_order.push_back(pargs[static_cast<size_t>(node.preferred_reuse_lane_dim)]);
                    for (size_t d = 0; d < pargs.size(); ++d) {
                        if (static_cast<int>(d) != node.preferred_reuse_lane_dim) {
                            reuse_order.push_back(pargs[d]);
                        }
                    }
                }

                const FuncNode *epi_node = nullptr;
                if (node.consumers.size() == 1) {
                    const FuncNode *cn = ctx.dag.find_node(node.consumers[0]);
                    const FuncScheduleSpec *cs = cn ? base_tree.find_func(cn->name) : nullptr;
                    if (cn && cs && cs->placement == PlacementKind::ComputeRoot &&
                        !cs->has_lock(ScheduleLock::Stages) &&
                        cn->root_bounds.size() == node.root_bounds.size() &&
                        all_outgoing_edges_pointwise(ctx.dag, node)) {
                        epi_node = cn;
                    }
                }

                for (size_t mt_idx = 0; mt_idx < shapes.size(); ++mt_idx) {
                    const CpuMicroTileShape &mt = shapes[mt_idx];
                    CPUCandidateConfig ccfg;
                    ccfg.lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
                    ccfg.unroll_c = mt.uc;
                    ccfg.unroll_x = mt.ux;
                    ccfg.unroll_y = mt.uy;
                    ccfg.prefer_reuse_axis = true;
                    ccfg.fuse_outer_parallel = true;
                    ccfg.rvar_chunk = (std::max)(nat_v * mt.uc, gtune.rvar_stage_chunk_size);

                    if (epi_node != nullptr && !orig->has_lock(ScheduleLock::Placement)) {
                        ScheduleTree epi_cand = base_tree;
                        FuncScheduleSpec *es = epi_cand.find_func(epi_node->name);
                        FuncScheduleSpec *ps = epi_cand.find_func(node.name);
                        if (es && ps) {
                            CPUCandidateConfig ecfg = ccfg;
                            ecfg.lattice_level = DominanceLatticeLevel::InnerSubtileComputeAt;
                            apply_stage_schedules(*es, *epi_node, ctx.trace, ctx.target, hw, ecfg,
                                                  GPUCandidateConfig{}, gtune);
                            std::string xo_var;
                            if (!es->stages.empty()) {
                                const SimulatedStage esim =
                                    simulate_stage_loops(*epi_node, ctx.trace, es->stages[0]);
                                if (esim.valid) {
                                    for (const SimulatedLoop &sl : esim.inner_to_outer) {
                                        if (sl.annotation == LoopAnnotation::Serial &&
                                            (sl.var.find(kVecTileOuterPrefix) == 0 ||
                                             sl.var.find(kChannelTileOuterPrefix) == 0)) {
                                            xo_var = sl.var;
                                            break;
                                        }
                                    }
                                }
                            }
                            if (!xo_var.empty() &&
                                attach_compute_at(epi_cand, ctx.dag, node.topo_index, epi_node->name,
                                                  xo_var, MemoryType::Stack, /*hoist_storage=*/false)) {
                                ps = epi_cand.find_func(node.name);
                                const auto xfp = compute_loop_footprint(*epi_node, ctx.trace, es->stages[0], xo_var);
                                std::vector<int64_t> pbox;
                                if (xfp.has_value()) {
                                    pbox = compute_exact_producer_box_extents(
                                        ctx.dag, node, *epi_node, xfp->pure_box);
                                }
                                apply_stage_schedules(*ps, node, ctx.trace, ctx.target, hw, ecfg,
                                                      GPUCandidateConfig{}, gtune,
                                                      pbox.empty() ? nullptr : &pbox);
                                if (!reuse_order.empty()) {
                                    align_and_order_storage(epi_cand, node.topo_index, reuse_order, {}, 0);
                                }
                                ps->lock_mask |= ScheduleLock::Placement | ScheduleLock::Stages |
                                                 ScheduleLock::SplitFactors | ScheduleLock::Storage;
                                es->lock_mask |= ScheduleLock::Placement | ScheduleLock::Stages |
                                                 ScheduleLock::SplitFactors;
                                emit_move(out, "TileReduction:AccumulatorBlocking", node.name, epi_cand,
                                          epi_node->subgraph_id, {node.name, epi_node->name}, prio,
                                          "fused " + std::to_string(mt.uc) + "x" + std::to_string(mt.ux) + "x" +
                                              std::to_string(mt.uy) + " register-blocked contraction into " +
                                              epi_node->name + "." + xo_var,
                                          ScheduleLock::Placement | ScheduleLock::Stages |
                                              ScheduleLock::SplitFactors | ScheduleLock::Storage);
                                // Coupled RVar-slice producer fusion: if `node`'s reduction loop
                                // (`pg_ro`) reads a private computed upstream producer (e.g.
                                // `depthwise_convolved` + `input_bounded` feeding
                                // `pointwise_convolved`), fuse that producer cone into
                                // `(node, pg_ro)` in `Stack` so the micro-kernel reaches full
                                // cross-stage locality in one step.
                                std::string rvar_outer;
                                if (ps->stages.size() >= 2) {
                                    const SimulatedStage psim =
                                        simulate_stage_loops(node, ctx.trace, ps->stages[1]);
                                    if (psim.valid) {
                                        for (int k = static_cast<int>(psim.inner_to_outer.size()) - 1; k >= 0; --k) {
                                            const SimulatedLoop &sl = psim.inner_to_outer[static_cast<size_t>(k)];
                                            if (sl.is_rvar && sl.annotation == LoopAnnotation::Serial) {
                                                rvar_outer = sl.var;
                                                break;
                                            }
                                        }
                                    }
                                }
                                if (!rvar_outer.empty()) {
                                    const uint64_t stack_cap = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
                                    const auto rfp = compute_loop_footprint(node, ctx.trace, ps->stages[1], rvar_outer);
                                    if (rfp.has_value()) {
                                        std::vector<int64_t> c_rbox = rfp->pure_box;
                                        for (size_t d = 0; d < pbox.size() && d < c_rbox.size(); ++d) {
                                            if (pbox[d] >= 1) {
                                                c_rbox[d] = (std::min)(c_rbox[d], pbox[d]);
                                            }
                                        }
                                        ScheduleTree coupled = std::move(epi_cand);
                                        std::set<std::string> coupled_mut = {node.name, epi_node->name};
                                        uint64_t used_stack = 0;
                                        bool any_coupled = false;
                                        for (const EdgeFootprint &ef : node.incoming_edges) {
                                            if (ef.consumer_stage < 1 || !ef.binds_rvar_to_pure_dim) {
                                                continue;
                                            }
                                            const FuncNode *rn = ctx.dag.find_node(ef.producer_name);
                                            if (!rn || rn->is_output || is_extern_func(*rn) ||
                                                rn->is_wrapper || rn->consumers.size() != 1) {
                                                continue;
                                            }
                                            const bool is_real_compute =
                                                (rn->stages.size() >= 2) ||
                                                (!rn->stages.empty() && rn->stages[0].ops.total_alu_ops() > 0);
                                            if (!is_real_compute) {
                                                continue;
                                            }
                                            const FuncScheduleSpec *rs = coupled.find_func(rn->name);
                                            if (!rs || rs->placement == PlacementKind::ComputeInline ||
                                                rs->has_lock(ScheduleLock::Placement)) {
                                                continue;
                                            }
                                            const std::vector<int64_t> rbox = compute_exact_producer_box_extents(
                                                ctx.dag, *rn, node, c_rbox, &rfp->rvar_slices);
                                            const uint64_t rbytes = compute_box_bytes(*rn, rbox);
                                            if (rbytes == 0 || used_stack + rbytes > stack_cap) {
                                                continue;
                                            }
                                            if (!attach_compute_at(coupled, ctx.dag, rn->topo_index, node.name,
                                                                   rvar_outer, MemoryType::Stack,
                                                                   /*hoist_storage=*/false)) {
                                                continue;
                                            }
                                            if (FuncScheduleSpec *rfs = coupled.find_func(rn->name)) {
                                                rfs->bound_extents.clear();
                                                const std::vector<std::string> rargs = get_pure_storage_args(*rn);
                                                for (size_t d = 0; d < rargs.size() && d < rbox.size() &&
                                                                   d < rn->root_bounds.size();
                                                     ++d) {
                                                    if (rbox[d] >= 1 && rbox[d] < rn->root_bounds[d].extent_est &&
                                                        rbox[d] <= ctx.tuning.tactics.rvar_slice_max_bound_extent) {
                                                        rfs->bound_extents.push_back(
                                                            BoundExtentSpec{rargs[d], static_cast<int>(rbox[d])});
                                                    }
                                                }
                                                CPUCandidateConfig rcfg = ecfg;
                                                rcfg.rvar_chunk = 0;
                                                apply_stage_schedules(*rfs, *rn, ctx.trace, ctx.target, hw, rcfg,
                                                                      GPUCandidateConfig{}, gtune, &rbox);
                                                rfs->lock_mask |= ScheduleLock::Placement | ScheduleLock::Stages |
                                                                  ScheduleLock::SplitFactors | ScheduleLock::Storage;
                                            }
                                            used_stack += rbytes;
                                            coupled_mut.insert(rn->name);
                                            any_coupled = true;
                                            // Also stage any private stencil-reused boundary/input
                                            // wrapper feeding `rn` in `Stack` at `(node, rvar_outer)`
                                            // to amortize boundary clamping and index division.
                                            for (const std::string &up_name : rn->producers) {
                                                const FuncNode *up_n = ctx.dag.find_node(up_name);
                                                if (!up_n || up_n->is_output || is_extern_func(*up_n) ||
                                                    (up_n->is_wrapper && up_n->producers.empty()) ||
                                                    up_n->consumers.size() != 1) {
                                                    continue;
                                                }
                                                const int64_t up_area =
                                                    max_outgoing_stencil_span(ctx.dag, *up_n, 0) *
                                                    max_outgoing_stencil_span(ctx.dag, *up_n, 1) *
                                                    max_outgoing_stencil_span(ctx.dag, *up_n, 2);
                                                if (up_area < ctx.tuning.tactics.multi_consumer_stencil_min_area &&
                                                    !up_n->has_boundary_clamp_select) {
                                                    continue;
                                                }
                                                const std::vector<int64_t> up_box =
                                                    compute_exact_producer_box_extents(ctx.dag, *up_n, *rn, rbox);
                                                const uint64_t up_bytes = compute_box_bytes(*up_n, up_box);
                                                if (up_bytes == 0 || used_stack + up_bytes > stack_cap) {
                                                    continue;
                                                }
                                                if (attach_compute_at(coupled, ctx.dag, up_n->topo_index,
                                                                      node.name, rvar_outer,
                                                                      MemoryType::Stack,
                                                                      /*hoist_storage=*/false)) {
                                                    if (FuncScheduleSpec *ufs = coupled.find_func(up_name)) {
                                                        retile_attached(*ufs, *up_n, ctx,
                                                                        DominanceLatticeLevel::OuterTileComputeAt, &up_box);
                                                    }
                                                    used_stack += up_bytes;
                                                    coupled_mut.insert(up_name);
                                                }
                                            }
                                        }
                                        if (any_coupled) {
                                            emit_move(out, "TileReduction:AccumulatorBlocking", node.name,
                                                      std::move(coupled), epi_node->subgraph_id,
                                                      std::move(coupled_mut), prio,
                                                      "fused " + std::to_string(mt.uc) + "x" +
                                                          std::to_string(mt.ux) + "x" + std::to_string(mt.uy) +
                                                          " register-blocked contraction into " + epi_node->name +
                                                          "." + xo_var + " with coupled RVar producer cone at " +
                                                          node.name + "." + rvar_outer,
                                                      ScheduleLock::Placement | ScheduleLock::Stages |
                                                          ScheduleLock::SplitFactors | ScheduleLock::Storage);
                                        }
                                    }
                                }
                            }
                        }
                    }

                    if (epi_node == nullptr || mt_idx == 0) {
                        ScheduleTree cand = base_tree;
                        FuncScheduleSpec *fs = cand.find_func(node.name);
                        if (fs == nullptr) {
                            continue;
                        }
                        apply_stage_schedules(*fs, node, ctx.trace, ctx.target, hw, ccfg,
                                              GPUCandidateConfig{}, gtune);
                        if (!reuse_order.empty()) {
                            align_and_order_storage(cand, node.topo_index, reuse_order, {}, 0);
                        }
                        if (cand.structural_hash() != base_tree.structural_hash()) {
                            emit_move(out, "TileReduction:AccumulatorBlocking", node.name, std::move(cand),
                                      node.subgraph_id, {node.name}, prio,
                                      "blocked contraction accumulators into " + std::to_string(mt.uc) + "x" +
                                          std::to_string(mt.ux) + "x" + std::to_string(mt.uy) +
                                          " register micro-tile from SIMD register capacity",
                                      ScheduleLock::Stages | ScheduleLock::SplitFactors | ScheduleLock::Storage);
                        }
                    }
                }
            } else {
                const int warp = (std::max)(16, ctx.hw_model.caps.warp_width);
                const int max_rdim = (std::max)(2, gtune.max_register_tile_dim);
                const int reg_cap = max_live_ssa_unroll(
                    node, 1, hw, /*is_gpu=*/true, gtune.register_accum_utilization_cap);
                const auto shapes = synthesize_gpu_register_tiles(
                    max_rdim, (std::max)(4, reg_cap * 2),
                    ctx.tuning.tactics.accumulator_blocking_max_gpu_shapes);
                const int bx = (std::min)(warp, 16);
                const int by = (std::max)(4, (std::min)(8, ctx.hw_model.caps.max_gpu_workgroup_threads / bx));
                for (const GpuRegisterTileShape &rt : shapes) {
                    ScheduleTree cand = base_tree;
                    FuncScheduleSpec *fs = cand.find_func(node.name);
                    if (fs == nullptr) {
                        continue;
                    }
                    GPUCandidateConfig gcfg;
                    gcfg.bx = bx;
                    gcfg.by = by;
                    gcfg.coarsen_x = rt.cx;
                    gcfg.coarsen_y = rt.cy;
                    gcfg.lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
                    gcfg.stage_rvar_in_shared = true;
                    gcfg.rvar_chunk = gtune.rvar_stage_chunk_size;
                    apply_stage_schedules(*fs, node, ctx.trace, ctx.target, hw,
                                          CPUCandidateConfig{}, gcfg, gtune);
                    if (cand.structural_hash() != base_tree.structural_hash()) {
                        emit_move(out, "TileReduction:AccumulatorBlocking", node.name, std::move(cand),
                                  node.subgraph_id, {node.name}, prio,
                                  "blocked GPU contraction into " + std::to_string(rt.cx) + "x" +
                                      std::to_string(rt.cy) + " per-thread register accumulators",
                                  ScheduleLock::Stages | ScheduleLock::SplitFactors);
                    }
                }
            }
        }
    }

    void propose_rvar_chunking(const TacticalContext &ctx,
                               const ScheduleTree &base_tree,
                               std::vector<ScheduleMove> &out) const {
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
                FuncScheduleSpec scratch = *orig;
                scratch.stages.erase(
                    std::remove_if(scratch.stages.begin(), scratch.stages.end(),
                                   [](const StageScheduleSpec &s) { return s.stage_index >= 1; }),
                    scratch.stages.end());
                CPUCandidateConfig ccfg;
                ccfg.rvar_chunk = chunk;
                GPUCandidateConfig gcfg;
                gcfg.rvar_chunk = chunk;
                apply_rdom_decomposition(scratch, node, ctx.trace, ctx.target, hw, ccfg, gcfg,
                                         ctx.tuning.grammar);
                ScheduleTree cand = base_tree;
                bool ok = true;
                for (const StageScheduleSpec &st : scratch.stages) {
                    if (st.stage_index >= 1 &&
                        !tile_and_order_stage(cand, ctx.dag, node.topo_index, st)) {
                        ok = false;
                        break;
                    }
                }
                if (ok && cand.structural_hash() != base_tree.structural_hash()) {
                    emit_move(out, "TileReduction:RVarChunking", node.name, std::move(cand),
                              node.subgraph_id, {node.name}, prio,
                              "chunked reduction axis " + sa.rvars[0].var + " into " +
                                  std::to_string(chunk) + "-step blocks for local operand reuse",
                              ScheduleLock::Stages | ScheduleLock::SplitFactors);
                }
            }
        }
    }

    void propose_block_register_accumulator(const TacticalContext &ctx,
                                            const ScheduleTree &base_tree,
                                            std::vector<ScheduleMove> &out) const {
        if (!ctx.hw_model.caps.is_gpu) {
            return;
        }
        const HardwareProfile &hw = ctx.hw_model.raw_profile;
        const GrammarConfig &gtune = ctx.tuning.grammar;
        const int warp = (std::max)(16, ctx.hw_model.caps.warp_width);
        const uint64_t thread_reg_cap = static_cast<uint64_t>((std::max)(16, gtune.gpu_thread_local_max_bytes));
        const uint64_t shared_budget = tier_budget_bytes(ctx, MemoryTierId::GPUShared);
        const double prio = ctx.tuning.tactics.local_rewrite_priority;

        for (const FuncNode &node : ctx.dag.nodes) {
            if (node.is_output || is_extern_func(node) || node.stages.size() < 2 ||
                node.consumers.size() != 1 || node.root_bounds.size() < 2) {
                continue;
            }
            const bool is_contraction = any_stage(node, [](const StageAnalysis &sa) {
                return sa.algebra.contraction.has_value() && !sa.rvars.empty();
            });
            if (!is_contraction || !is_spatially_thread_private(ctx.dag, node)) {
                continue;
            }
            const FuncScheduleSpec *orig = base_tree.find_func(node.name);
            if (!orig || orig->memory_type == MemoryType::Register || orig->memory_type == MemoryType::Tile ||
                orig->has_lock(ScheduleLock::Placement) || orig->has_lock(ScheduleLock::Storage) ||
                orig->has_lock(ScheduleLock::Stages)) {
                continue;
            }
            const FuncNode *cnode = ctx.dag.find_node(node.consumers[0]);
            const FuncScheduleSpec *cspec = cnode ? base_tree.find_func(cnode->name) : nullptr;
            if (!cnode || !cspec || cspec->placement != PlacementKind::ComputeRoot ||
                cspec->has_lock(ScheduleLock::Stages) ||
                cnode->root_bounds.size() != node.root_bounds.size()) {
                continue;
            }

            bool const_spatial = true;
            for (size_t d = 0; d < (std::min)(size_t{2}, cnode->root_bounds.size()); ++d) {
                if (!cnode->root_bounds[d].is_constant) {
                    const_spatial = false;
                    break;
                }
            }
            if (!const_spatial) {
                continue;
            }

            const std::vector<std::string> p_args = get_pure_storage_args(node);
            if (p_args.size() != node.root_bounds.size()) {
                continue;
            }

            const auto try_config = [&](int bx, int by, int cx, int cy, bool prefer_reuse,
                                        int rchunk_override = 0) {
                ScheduleTree cand = base_tree;
                GPUCandidateConfig gcfg;
                gcfg.bx = bx;
                gcfg.by = by;
                gcfg.coarsen_x = cx;
                gcfg.coarsen_y = cy;
                gcfg.prefer_reuse_axis = prefer_reuse;
                gcfg.stage_rvar_in_shared = true;
                gcfg.rvar_chunk = rchunk_override > 0 ? rchunk_override : gtune.rvar_stage_chunk_size;
                gcfg.lattice_level = DominanceLatticeLevel::OuterTileComputeAt;

                FuncScheduleSpec *cs = cand.find_func(cnode->name);
                FuncScheduleSpec *ps = cand.find_func(node.name);
                if (!cs || !ps) {
                    return false;
                }
                apply_stage_schedules(*cs, *cnode, ctx.trace, ctx.target, hw, CPUCandidateConfig{}, gcfg, gtune);
                std::string block_var;
                std::string unused_inner;
                if (cs->stages.empty() ||
                    !find_root_host_anchors(*cnode, ctx.trace, cand, /*is_gpu=*/true, &block_var, &unused_inner)) {
                    return false;
                }
                const auto bfp = compute_loop_footprint(*cnode, ctx.trace, cs->stages[0], block_var);
                if (!bfp.has_value()) {
                    return false;
                }
                const std::vector<int64_t> pbox =
                    compute_exact_producer_box_extents(ctx.dag, node, *cnode, bfp->pure_box);
                if (pbox.size() != p_args.size()) {
                    return false;
                }

                for (size_t d = 0; d < cnode->root_bounds.size(); ++d) {
                    if (pbox[d] > 1 && (!cnode->root_bounds[d].is_constant ||
                                        (cnode->root_bounds[d].extent_est % pbox[d]) != 0)) {
                        return false;
                    }
                }
                const auto [eff_bx, eff_by] = extract_effective_gpu_threads(*cs, gcfg);
                const uint64_t n_thr = static_cast<uint64_t>((std::max)(1, eff_bx)) *
                                       static_cast<uint64_t>((std::max)(1, eff_by));
                if (!prefer_reuse && ((pbox[0] % (std::max)(1, eff_bx)) != 0 ||
                                      (pbox[1] % (std::max)(1, eff_by)) != 0)) {
                    return false;
                }
                const uint64_t pbox_bytes = compute_box_bytes(node, pbox);
                if (pbox_bytes == 0 || (pbox_bytes / n_thr) > thread_reg_cap) {
                    return false;
                }

                if (!attach_compute_at(cand, ctx.dag, node.topo_index, cnode->name, block_var,
                                       MemoryType::Register, /*hoist_storage=*/false)) {
                    return false;
                }
                ps = cand.find_func(node.name);
                ps->bound_extents.clear();
                for (size_t d = 0; d < p_args.size(); ++d) {
                    ps->bound_extents.push_back(
                        BoundExtentSpec{p_args[d], static_cast<int>((std::max<int64_t>)(1, pbox[d]))});
                }
                GPUCandidateConfig eff_gcfg = gcfg;
                eff_gcfg.bx = eff_bx;
                eff_gcfg.by = eff_by;
                if (!prefer_reuse && eff_bx > 0 && eff_by > 0) {
                    eff_gcfg.coarsen_x = static_cast<int>((std::max<int64_t>)(1, pbox[0] / eff_bx));
                    eff_gcfg.coarsen_y = static_cast<int>((std::max<int64_t>)(1, pbox[1] / eff_by));
                }
                apply_stage_schedules(*ps, node, ctx.trace, ctx.target, hw, CPUCandidateConfig{},
                                      eff_gcfg, gtune, &pbox);

                std::string rvar_loop;
                if (ps->stages.size() >= 2) {
                    const SimulatedStage sim = simulate_stage_loops(node, ctx.trace, ps->stages[1]);
                    if (sim.valid) {
                        for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
                            if (sim.inner_to_outer[static_cast<size_t>(k)].is_rvar &&
                                sim.inner_to_outer[static_cast<size_t>(k)].annotation == LoopAnnotation::Serial) {
                                rvar_loop = sim.inner_to_outer[static_cast<size_t>(k)].var;
                                break;
                            }
                        }
                    }
                }
                uint64_t sh_used = 0;
                std::set<std::string> mutated = {node.name, cnode->name};
                std::vector<std::pair<int, std::vector<int64_t>>> staged_wraps;
                if (!rvar_loop.empty()) {
                    const auto rfp = compute_loop_footprint(node, ctx.trace, ps->stages[1], rvar_loop);
                    if (rfp.has_value()) {
                        for (const std::string &in_name : node.producers) {
                            const FuncNode *in_node = ctx.dag.find_node(in_name);
                            if (!in_node || !in_node->is_wrapper || !in_node->producers.empty()) {
                                continue;
                            }
                            bool read_in_s0 = false;
                            bool read_in_s1 = false;
                            for (const EdgeFootprint &ef : node.incoming_edges) {
                                if (ef.producer_name != in_name) {
                                    continue;
                                }
                                if (ef.consumer_stage == 0) read_in_s0 = true;
                                if (ef.consumer_stage == 1) read_in_s1 = true;
                            }
                            if (!read_in_s1 || read_in_s0) {
                                continue;
                            }
                            const std::vector<int64_t> ibox = compute_exact_producer_box_extents(
                                ctx.dag, *in_node, node, pbox, &rfp->rvar_slices);
                            const uint64_t ibytes = compute_box_bytes(*in_node, ibox);
                            if (ibytes == 0 || sh_used + ibytes > shared_budget) {
                                continue;
                            }
                            StagingSpec vn;
                            vn.kind = StagingKind::WrapEdge;
                            vn.consumer_funcs = {node.name};
                            vn.anchor_func = node.name;
                            vn.compute_at_var = rvar_loop;
                            vn.memory_type = MemoryType::GPUShared;
                            const int64_t e0 = !ibox.empty() ? ibox[0] : 1;
                            adapt_gpu_shared_in_threads(*in_node, ctx.target, hw, e0, eff_bx, eff_by,
                                                        vn.bx, vn.by, vn.vec_lanes);
                            vn.align_modulus = compute_coprime_stride_modulus(
                                *in_node, ibox, /*is_gpu_shared=*/true, vn.vec_lanes, hw, gtune);
                            vn.est_bytes = ibytes;
                            if (wrap_stage_edge(cand, ctx.dag, in_node->topo_index, std::move(vn))) {
                                sh_used += ibytes;
                                mutated.insert(in_node->name);
                                staged_wraps.emplace_back(in_node->topo_index, ibox);
                            }
                        }
                        for (const std::string &in_name : node.producers) {
                            const FuncNode *in_node = ctx.dag.find_node(in_name);
                            if (!in_node || in_node->is_output || is_extern_func(*in_node) ||
                                (in_node->is_wrapper && in_node->producers.empty()) ||
                                in_node->consumers.size() != 1) {
                                continue;
                            }
                            const FuncScheduleSpec *in_spec = cand.find_func(in_name);
                            if (!in_spec || in_spec->placement != PlacementKind::ComputeRoot ||
                                in_spec->has_lock(ScheduleLock::Placement)) {
                                continue;
                            }
                            bool binds_rvar = false;
                            for (const EdgeFootprint &ef : node.incoming_edges) {
                                if (ef.producer_name == in_name && ef.consumer_stage == 1 &&
                                    ef.binds_rvar_to_pure_dim) {
                                    binds_rvar = true;
                                    break;
                                }
                            }
                            if (!binds_rvar) {
                                continue;
                            }
                            const std::vector<int64_t> ibox = compute_exact_producer_box_extents(
                                ctx.dag, *in_node, node, pbox, &rfp->rvar_slices);
                            const uint64_t ibytes = compute_box_bytes(*in_node, ibox);
                            if (ibytes == 0 || sh_used + ibytes > shared_budget) {
                                continue;
                            }
                            if (attach_compute_at(cand, ctx.dag, in_node->topo_index, node.name,
                                                  rvar_loop, MemoryType::GPUShared,
                                                  /*hoist_storage=*/false)) {
                                FuncScheduleSpec *ifs = cand.find_func(in_name);
                                if (ifs != nullptr) {
                                    ifs->bound_extents.clear();
                                    const std::vector<std::string> i_args = get_pure_storage_args(*in_node);
                                    for (size_t d = 0;
                                         d < i_args.size() && d < ibox.size() && d < in_node->root_bounds.size();
                                         ++d) {
                                        if (ibox[d] >= 1 && ibox[d] < in_node->root_bounds[d].extent_est &&
                                            ibox[d] <= ctx.tuning.tactics.rvar_slice_max_bound_extent) {
                                            ifs->bound_extents.push_back(
                                                BoundExtentSpec{i_args[d], static_cast<int>(ibox[d])});
                                        }
                                    }
                                    retile_attached_gpu_shared(*ifs, *in_node, ctx, ibox, ps);
                                }
                                sh_used += ibytes;
                                mutated.insert(in_name);
                            }
                        }
                    }
                }

                if (staged_wraps.size() >= 2) {
                    std::sort(staged_wraps.begin(), staged_wraps.end(),
                              [](const auto &a, const auto &b) { return a.first < b.first; });
                    const int i0 = staged_wraps[0].first;
                    const int i1 = staged_wraps[1].first;
                    auto find_wrap = [](FuncScheduleSpec &fs) -> StagingSpec * {
                        for (StagingSpec &s : fs.stagings) {
                            if (s.kind == StagingKind::WrapEdge) return &s;
                        }
                        return nullptr;
                    };
                    StagingSpec *w0 = find_wrap(cand.funcs[static_cast<size_t>(i0)]);
                    StagingSpec *w1 = find_wrap(cand.funcs[static_cast<size_t>(i1)]);
                    if (w0 && w1 && w0->bx == w1->bx && w0->by == w1->by &&
                        ((w0->vec_lanes >= 2) == (w1->vec_lanes >= 2)) &&
                        ctx.dag.nodes[static_cast<size_t>(i0)].root_bounds.size() >= 2 &&
                        ctx.dag.nodes[static_cast<size_t>(i0)].root_bounds.size() ==
                            ctx.dag.nodes[static_cast<size_t>(i1)].root_bounds.size()) {
                        w1->compute_with_peer_func = ctx.dag.nodes[static_cast<size_t>(i0)].name;
                    }
                }

                emit_move(out, "TileReduction:BlockRegisterAccumulator", node.name, std::move(cand),
                          node.subgraph_id, std::move(mutated), prio,
                          "promoted GPU contraction accumulator to block-level MemoryType::Register (" +
                              std::to_string(eff_bx) + "x" + std::to_string(eff_by) + " threads, " +
                              std::to_string(cx) + "x" + std::to_string(cy) +
                              " register tile) with cooperative GPUShared operand staging",
                          ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
                return true;
            };

            const int max_rdim = (std::max)(2, gtune.max_register_tile_dim);
            const int reg_cap = max_live_ssa_unroll(
                node, 1, hw, /*is_gpu=*/true, gtune.register_accum_utilization_cap);
            const int elem_bytes = (std::max)(1, node.bytes_per_point);
            const int reg_budget_acc = static_cast<int>(thread_reg_cap / static_cast<uint64_t>(elem_bytes));
            const int max_acc = (std::max)(4, (std::max)(reg_cap * 2, reg_budget_acc));
            const auto shapes = synthesize_gpu_register_tiles(
                max_rdim, max_acc, /*max_results=*/4);

            if (node.root_bounds.size() >= 3 && node.preferred_reuse_lane_dim >= 0 &&
                gtune.enable_reuse_matrix_axis) {
                try_config(warp, 8, 2, 2, /*prefer_reuse=*/true);
                try_config(warp, 8, 4, 2, /*prefer_reuse=*/true);
                try_config(warp, 4, 2, 2, /*prefer_reuse=*/true);
            }
            const int bx = (std::min)(warp, 16);
            const int by = (std::max)(4, (std::min)(8, ctx.hw_model.caps.max_gpu_workgroup_threads / bx));
            const int base_rchunk = (std::max)(4, gtune.rvar_stage_chunk_size);
            for (const GpuRegisterTileShape &rt : shapes) {
                try_config(bx, by, rt.cx, rt.cy, /*prefer_reuse=*/false, base_rchunk);
                if (rt.cx * rt.cy >= 16 && rt.cx * rt.cy <= 32) {
                    try_config(bx, by, rt.cx, rt.cy, /*prefer_reuse=*/false, base_rchunk * 2);
                }
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_tile_reduction_tactic() {
    return std::make_unique<TileReductionTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
