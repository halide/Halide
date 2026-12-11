#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "schedule/State.h"
#include "synthesis/TensorTiler.h"
#include "synthesis/Tiling.h"

#include <algorithm>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Proposes closed-form register-blocked accumulator micro-tiles on contraction stages, derived
// parametrically from `ComputeUnitSpec` register counts via `synthesize_{cpu,gpu}_register_tiles`.
class AccumulatorBlockingTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "AccumulatorBlocking";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::ComputeBound;
    }

    std::string diagnose_missed(const ExplainContext &ctx, int func_idx) const override {
        if (func_idx < 0 || static_cast<size_t>(func_idx) >= ctx.dag.nodes.size() ||
            static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
            return {};
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(func_idx)];
        const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
        if (is_extern_func(node) || spec.placement != PlacementKind::ComputeRoot ||
            spec.memory_type == MemoryType::Tile || spec.unroll_factor > 1 ||
            node.stages.size() < 2 || node.root_bounds.size() < 2) {
            return {};
        }
        for (const StageAnalysis &sa : node.stages) {
            if (sa.algebra.contraction.has_value() && sa.algebra.contraction->is_bilinear_mma &&
                !sa.rvars.empty() && sa.rvars[0].extent_est >= 32) {
                return "bilinear contraction has no register accumulator blocking (unroll_factor=1); register tiling would raise arithmetic intensity.";
            }
        }
        return {};
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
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
                const auto shapes = synthesize_cpu_register_micro_tiles(
                    ctx.hw_model, gtune, ctx.tuning.tactics.accumulator_blocking_max_cpu_shapes);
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

                // Check for a single pointwise epilogue consumer (e.g. `relu(conv)`).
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

                    // Epilogue-fused InnerSubtileComputeAt variant first: tile the pointwise
                    // epilogue consumer with `(uc, ux, uy)` and nest the contraction inside its
                    // `pg_xo` loop to avoid writing the full contraction tensor to DRAM.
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
                                            sl.var.find(kVecTileOuterPrefix) == 0) {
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
                                emit_move(out, std::string(name()), node.name, std::move(epi_cand),
                                          epi_node->subgraph_id, {node.name, epi_node->name}, prio,
                                          "fused " + std::to_string(mt.uc) + "x" + std::to_string(mt.ux) + "x" +
                                              std::to_string(mt.uy) + " register-blocked contraction into " +
                                              epi_node->name + "." + xo_var,
                                          ScheduleLock::Placement | ScheduleLock::Stages |
                                              ScheduleLock::SplitFactors | ScheduleLock::Storage);
                            }
                        }
                    }

                    // Keep the un-fused ComputeRoot variant for standalone contractions (or the
                    // top micro-tile shape when an epilogue consumer exists).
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
                            emit_move(out, std::string(name()), node.name, std::move(cand),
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
                        emit_move(out, std::string(name()), node.name, std::move(cand),
                                  node.subgraph_id, {node.name}, prio,
                                  "blocked GPU contraction into " + std::to_string(rt.cx) + "x" +
                                      std::to_string(rt.cy) + " per-thread register accumulators",
                                  ScheduleLock::Stages | ScheduleLock::SplitFactors);
                    }
                }
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_accumulator_blocking_tactic() {
    return std::make_unique<AccumulatorBlockingTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
