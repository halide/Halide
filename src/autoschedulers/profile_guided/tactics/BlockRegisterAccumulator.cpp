#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "schedule/State.h"
#include "synthesis/Storage.h"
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

bool is_spatially_thread_private(const FuncGraphInfo &dag, const FuncNode &node) {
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

// Promotes single-consumer GPU contraction accumulators (`prod` -> `gemm_out`, `conv` -> `relu`)
// into block-level `MemoryType::Register` with exact static `bound_extents`, matching consumer
// `(bx, by, cx, cy)` register-tile schedule, and cooperative `GPUShared` operand staging via
// `WrapEdge` (`.in()`) at the reduction `pg_ro` loop.
class BlockRegisterAccumulatorTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "BlockRegisterAccumulator";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::ComputeBound | TacticTrigger::MemoryBound;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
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

            // Require constant consumer spatial bounds so Halide can statically prove per-thread
            // non-overlapping register array indices outside GPUThread loops.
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

            const auto try_config = [&](int bx, int by, int cx, int cy, bool prefer_reuse) {
                ScheduleTree cand = base_tree;
                GPUCandidateConfig gcfg;
                gcfg.bx = bx;
                gcfg.by = by;
                gcfg.coarsen_x = cx;
                gcfg.coarsen_y = cy;
                gcfg.prefer_reuse_axis = prefer_reuse;
                gcfg.stage_rvar_in_shared = true;
                gcfg.rvar_chunk = gtune.rvar_stage_chunk_size;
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

                // Law 1 & Law 2 static divisibility + per-thread register capacity checks.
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

                // Cooperatively stage input operand panels into `GPUShared` at `node`'s outer `pg_ro` loop.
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
                            // Only stage operands read exclusively in the reduction stage (`stage == 1`);
                            // stage-0 initializers (like `bias_im`) are read outside `pg_ro`.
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
                        // Also fuse single-consumer RVar-bound intermediate producers (e.g.
                        // `dw_conv` feeding `pw_conv` along `rc`) into `GPUShared` at `rvar_loop`
                        // with static `bound_extents` when the slice fits the remaining budget.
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

                // Pair co-staged 2D+ operand panels sharing `(anchor, compute_at_var)` via
                // `compute_with` to halve barrier synchronizations per reduction chunk.
                // Sort by `topo_index` so `peer_n->topo_index < func_idx` holds in `Legality`.
                // Preserve an unpaired full-width copy when shrinking `bx` reduces copy threads.
                ScheduleTree unpaired_cand = cand;
                bool shrunk_for_pair = false;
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
                    if (w0 && w1 && w0->by == w1->by &&
                        ((w0->vec_lanes >= 2) == (w1->vec_lanes >= 2)) &&
                        ctx.dag.nodes[static_cast<size_t>(i0)].root_bounds.size() >= 2 &&
                        ctx.dag.nodes[static_cast<size_t>(i0)].root_bounds.size() ==
                            ctx.dag.nodes[static_cast<size_t>(i1)].root_bounds.size()) {
                        if (w0->bx != w1->bx) {
                            const int common_bx = (std::min)(w0->bx, w1->bx);
                            const int64_t e0 = !staged_wraps[0].second.empty() ? staged_wraps[0].second[0] : 0;
                            const int64_t e1 = !staged_wraps[1].second.empty() ? staged_wraps[1].second[0] : 0;
                            const int64_t w0_need = static_cast<int64_t>(common_bx) * (std::max)(1, w0->vec_lanes);
                            const int64_t w1_need = static_cast<int64_t>(common_bx) * (std::max)(1, w1->vec_lanes);
                            if (common_bx >= 2 && (e0 == 0 || (e0 % w0_need) == 0) &&
                                (e1 == 0 || (e1 % w1_need) == 0)) {
                                w0->bx = common_bx;
                                w1->bx = common_bx;
                                shrunk_for_pair = true;
                            }
                        }
                        if (w0->bx == w1->bx) {
                            w1->compute_with_peer_func = ctx.dag.nodes[static_cast<size_t>(i0)].name;
                        }
                    }
                }

                // Upgrade staged `WrapEdge` panels to `GPUSharedAsync` (`cp.async`) when eligible
                // instead of emitting a redundant synchronous duplicate that crowds out tile shapes.
                auto upgrade_async = [&](ScheduleTree &t) -> bool {
                    if (staged_wraps.empty() || !gtune.enable_gpu_shared_async ||
                        ctx.hw_model.caps.async_copy_units.empty()) {
                        return false;
                    }
                    GPUCandidateConfig async_gcfg = eff_gcfg;
                    async_gcfg.use_async_shared_copy = true;
                    bool any_async = false;
                    for (const auto &[widx, ibox] : staged_wraps) {
                        FuncScheduleSpec &wfs = t.funcs[static_cast<size_t>(widx)];
                        for (StagingSpec &vn : wfs.stagings) {
                            if (vn.kind == StagingKind::WrapEdge &&
                                vn.memory_type == MemoryType::GPUShared) {
                                try_upgrade_to_gpu_shared_async(
                                    ctx.dag.nodes[static_cast<size_t>(widx)], node, wfs.placement,
                                    ibox, ctx.target, async_gcfg, gtune, vn);
                                if (vn.memory_type == MemoryType::GPUSharedAsync) {
                                    any_async = true;
                                }
                            }
                        }
                    }
                    return any_async;
                };

                if (shrunk_for_pair) {
                    const bool unp_async = upgrade_async(unpaired_cand);
                    emit_move(out, std::string(name()), node.name, std::move(unpaired_cand),
                              node.subgraph_id, mutated, prio,
                              "promoted GPU contraction accumulator to block-level MemoryType::Register (" +
                                  std::to_string(eff_bx) + "x" + std::to_string(eff_by) + " threads, " +
                                  std::to_string(cx) + "x" + std::to_string(cy) +
                                  " register tile) with full-width " +
                                  (unp_async ? std::string("GPUSharedAsync (cp.async)") : std::string("GPUShared")) +
                                  " operand staging",
                              ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
                }

                // Keep `cand` in synchronous `GPUShared` (with sibling `compute_with` when paired);
                // `AsyncSharedCopy` upgrades all co-anchored panels to `GPUSharedAsync` in one depth-2 step.
                emit_move(out, std::string(name()), node.name, std::move(cand),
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
            const auto shapes = synthesize_gpu_register_tiles(
                max_rdim, (std::max)(4, reg_cap * 2), /*max_results=*/2);

            if (node.root_bounds.size() >= 3 && node.preferred_reuse_lane_dim >= 0 &&
                gtune.enable_reuse_matrix_axis) {
                try_config(warp, 8, 2, 2, /*prefer_reuse=*/true);
                try_config(warp, 8, 4, 2, /*prefer_reuse=*/true);
                try_config(warp, 4, 2, 2, /*prefer_reuse=*/true);
            }
            const int bx = (std::min)(warp, 16);
            const int by = (std::max)(4, (std::min)(8, ctx.hw_model.caps.max_gpu_workgroup_threads / bx));
            for (const GpuRegisterTileShape &rt : shapes) {
                try_config(bx, by, rt.cx, rt.cy, /*prefer_reuse=*/false);
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_block_register_accumulator_tactic() {
    return std::make_unique<BlockRegisterAccumulatorTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
