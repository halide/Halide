#include "proposals/Proposals.h"

#include "estimates/Estimates.h"
#include "synthesis/Legalize.h"
#include "tactics/TacticSupport.h"

#include <algorithm>
#include <cmath>
#include <type_traits>
#include <unordered_set>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

int edit_op_func_idx(const EditOp &op) {
    return std::visit([](const auto &v) { return v.func_idx; }, op);
}

uint32_t edit_op_domains(const EditOp &op) {
    return std::visit(
        [](const auto &v) -> uint32_t {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, PlaceInlineOp>) {
                return ScheduleLock::Placement | ScheduleLock::Stages;
            } else if constexpr (std::is_same_v<T, PlaceRootOp>) {
                return v.keep_loops ? (ScheduleLock::Placement |
                                       (v.parallelize_outermost ? ScheduleLock::Stages : 0u)) :
                                      (ScheduleLock::Placement | ScheduleLock::Storage |
                                       ScheduleLock::Stages);
            } else if constexpr (std::is_same_v<T, PlaceComputeAtOp>) {
                uint32_t m = ScheduleLock::Placement;
                if (!v.store_var.empty() || v.mem_type != MemoryType::Auto) {
                    m |= ScheduleLock::Storage;
                }
                if (v.retile_after || v.retile_gpu_shared) {
                    m |= ScheduleLock::Stages;
                }
                return m;
            } else if constexpr (std::is_same_v<T, BindStorageOp>) {
                return ScheduleLock::Storage;
            } else if constexpr (std::is_same_v<T, SetStagePlanOp>) {
                uint32_t m = ScheduleLock::Stages;
                if (v.check_split_factors_lock || v.tile_x >= 0 || v.tile_y >= 0 ||
                    v.unroll_factor >= 0) {
                    m |= ScheduleLock::SplitFactors;
                }
                return m;
            } else if constexpr (std::is_same_v<T, SetLoopBindingsOp>) {
                uint32_t m = 0u;
                if (!v.bindings.empty() || !v.stage_directives.empty()) {
                    m |= ScheduleLock::Stages;
                }
                if (!v.func_directives.empty() || v.mem_override != MemoryType::Auto) {
                    m |= ScheduleLock::Storage;
                }
                return m;
            } else if constexpr (std::is_same_v<T, FuseSiblingsOp>) {
                return ScheduleLock::Placement;
            } else if constexpr (std::is_same_v<T, AddStagingOp>) {
                if (v.spec.kind == StagingKind::FactorReduction) {
                    return ScheduleLock::Stages;
                }
                return v.replace_matching ? ScheduleLock::Storage :
                                            (ScheduleLock::Placement | ScheduleLock::Storage);
            } else if constexpr (std::is_same_v<T, SetRFactorOp>) {
                return ScheduleLock::Stages | ScheduleLock::SplitFactors;
            } else if constexpr (std::is_same_v<T, SetNeverPartitionOp> ||
                                 std::is_same_v<T, AddPrefetchOp> ||
                                 std::is_same_v<T, SpecializeFuncOp>) {
                return ScheduleLock::Stages;
            } else if constexpr (std::is_same_v<T, ReplaceFuncSpecOp>) {
                return v.required_unlocked_mask != ScheduleLock::None ?
                           v.required_unlocked_mask :
                           (ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
            }
        },
        op);
}

bool apply_single_edit_op(const TacticContext &ctx,
                          ScheduleTree &cand,
                          const EditOp &edit,
                          const std::unordered_set<int> &stack_set_in_tx) {
    return std::visit(
        [&](const auto &op) -> bool {
            using T = std::decay_t<decltype(op)>;
            if constexpr (std::is_same_v<T, PlaceInlineOp>) {
                if (!place_inline(cand, ctx.dag, op.func_idx)) {
                    return false;
                }
                if (op.scale_roofline != 1.0) {
                    cand.funcs[static_cast<size_t>(op.func_idx)].est_roofline_ns *= op.scale_roofline;
                }
                return true;
            } else if constexpr (std::is_same_v<T, PlaceRootOp>) {
                return op.keep_loops ?
                           place_root_keep_loops(cand, ctx.dag, op.func_idx, op.parallelize_outermost) :
                           place_root(cand, ctx.dag, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                                      ctx.tuning.grammar, op.func_idx);
            } else if constexpr (std::is_same_v<T, PlaceComputeAtOp>) {
                const bool ok = !op.store_var.empty() ?
                                    place_sliding_window(cand, ctx.dag, op.func_idx, op.host_func,
                                                         op.store_var, op.compute_var, op.fold_dim,
                                                         op.fold_factor) :
                                    place_compute_at(cand, ctx.dag, op.func_idx, op.host_func,
                                                     op.compute_var, op.mem_type, op.hoist_storage);
                if (!ok) {
                    return false;
                }
                FuncScheduleSpec &fs = cand.funcs[static_cast<size_t>(op.func_idx)];
                const FuncNode &fn = ctx.dag.nodes[static_cast<size_t>(op.func_idx)];
                if (op.async_producer) {
                    fs.hoist_storage = false;
                    fs.async_producer = true;
                } else if (op.store_var.empty()) {
                    fs.async_producer = false;
                }
                if (op.clear_bound_extents) {
                    fs.bound_extents.clear();
                }
                if (op.retile_gpu_shared) {
                    const FuncId hid = ctx.dag.find_node_index(op.host_func);
                    const FuncScheduleSpec *hspec =
                        (hid != kInvalidFuncId) ? cand.spec_at(hid) : cand.find_func(op.host_func);
                    retile_attached_gpu_shared(fs, fn, ctx, op.retile_box, hspec);
                } else if (op.retile_after) {
                    retile_attached(fs, fn, ctx, op.retile_depth,
                                    op.retile_box.empty() ? nullptr : &op.retile_box);
                }
                if (op.scale_roofline != 1.0) {
                    fs.est_roofline_ns *= op.scale_roofline;
                }
                return true;
            } else if constexpr (std::is_same_v<T, BindStorageOp>) {
                return bind_storage(cand, op.func_idx, op.storage_order, op.align_dim,
                                    op.align_modulus, op.reset_storage_order, op.clear_alignment,
                                    op.mem_type, op.set_mem_type, op.bound_extents,
                                    op.replace_bounds);
            } else if constexpr (std::is_same_v<T, SetStagePlanOp>) {
                if (op.func_idx < 0 || static_cast<size_t>(op.func_idx) >= cand.funcs.size()) {
                    return false;
                }
                FuncScheduleSpec &fs = cand.funcs[static_cast<size_t>(op.func_idx)];
                if (op.check_split_factors_lock && fs.has_lock(ScheduleLock::SplitFactors)) {
                    return false;
                }
                const int old_tx = fs.tile_x;
                const int old_ty = fs.tile_y;
                if (!set_stage_loops(cand, ctx.dag, op.func_idx, op.plan)) {
                    return false;
                }
                if (op.tile_x >= 0) {
                    fs.tile_x = op.tile_x;
                }
                if (op.tile_y >= 0) {
                    fs.tile_y = op.tile_y;
                }
                if (!op.tile_extents.empty()) {
                    fs.tile_extents = op.tile_extents;
                }
                if (op.unroll_factor >= 0) {
                    fs.unroll_factor = op.unroll_factor;
                }
                if (!fs.has_lock(ScheduleLock::Storage)) {
                    if (stack_set_in_tx.count(op.func_idx) == 0 &&
                        ((op.tile_x > old_tx && old_tx > 0) || (op.tile_y > old_ty && old_ty > 0)) &&
                        fs.memory_type == MemoryType::Stack) {
                        fs.memory_type = MemoryType::Auto;
                    }
                    if (!op.adjust_fold_dim.empty() && fs.fold_storage.has_value() &&
                        fs.fold_storage->dim_var == op.adjust_fold_dim &&
                        fs.fold_storage->factor > 0) {
                        const int new_t = (op.tile_y >= 0) ? op.tile_y : op.tile_x;
                        if (new_t > 0) {
                            fs.fold_storage->factor = (std::max)(fs.fold_storage->factor, new_t * 2);
                        }
                    }
                }
                return true;
            } else if constexpr (std::is_same_v<T, SetLoopBindingsOp>) {
                return set_loop_bindings(cand, op.func_idx, op.stage_idx, op.bindings,
                                         op.stage_directives, op.func_directives, op.mem_override);
            } else if constexpr (std::is_same_v<T, FuseSiblingsOp>) {
                return fuse_siblings(cand, ctx.dag, op.func_idx, op.peer_func, op.var_name, op.align);
            } else if constexpr (std::is_same_v<T, AddStagingOp>) {
                return apply_staging_spec(cand, ctx.dag, op.func_idx, op.spec, op.replace_matching);
            } else if constexpr (std::is_same_v<T, SetRFactorOp>) {
                return set_rfactor(cand, ctx.dag, op.func_idx, op.stage_idx, op.rvar_name,
                                   op.factor, op.vectorize_intermediate);
            } else if constexpr (std::is_same_v<T, SetNeverPartitionOp>) {
                return set_never_partition(cand, op.func_idx, op.enable);
            } else if constexpr (std::is_same_v<T, AddPrefetchOp>) {
                return add_prefetch(cand, op.func_idx, op.stage_idx, op.prefetch);
            } else if constexpr (std::is_same_v<T, SpecializeFuncOp>) {
                return specialize_func(cand, op.func_idx, op.dim_specs, op.param_guards,
                                       op.stage_specs, op.replace);
            } else if constexpr (std::is_same_v<T, ReplaceFuncSpecOp>) {
                return replace_func_spec(cand, ctx.dag, op.func_idx, op.spec,
                                         op.required_unlocked_mask);
            }
        },
        edit);
}

bool proposal_touches_target_subgraph(const FuncGraphInfo &dag,
                                      int target_sg,
                                      int sg_id,
                                      const std::set<std::string> &mutated) {
    if (target_sg < 0 || sg_id < 0 || sg_id == target_sg) {
        return true;
    }
    for (const std::string &fn : mutated) {
        if (const FuncNode *mn = dag.node_at(dag.find_node_index(fn));
            mn != nullptr && mn->subgraph_id == target_sg) {
            return true;
        }
    }
    return false;
}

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
        const std::set<std::string> *dirty_scope =
            (ctx.target_subgraph_id >= 0 && ctx.dag.subgraphs.size() > 1 &&
             !mv.mutated_funcs.empty()) ?
                &mv.mutated_funcs :
                nullptr;
        legalize_schedule(mv.candidate, ctx.dag, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                          ctx.tuning, dirty_scope);
        if (seen.insert(mv.candidate.structural_hash()).second) {
            legal_moves.push_back(std::move(mv));
        }
    }
    std::stable_sort(legal_moves.begin(), legal_moves.end(),
                     [](const ScheduleMove &a, const ScheduleMove &b) {
                         if (std::abs(a.estimated_delta_ns - b.estimated_delta_ns) > 1e-6) {
                             return a.estimated_delta_ns < b.estimated_delta_ns;
                         }
                         return static_cast<int>(a.stage) < static_cast<int>(b.stage);
                     });
    return legal_moves;
}

}  // namespace

void infer_proposal_metadata(const FuncGraphInfo &dag, Proposal &p) {
    uint32_t inferred_domains = 0u;
    std::set<std::string> inferred_mutated;
    int first_valid_idx = -1;
    const int n_nodes = static_cast<int>(dag.nodes.size());

    for (const EditOp &ed : p.edits) {
        inferred_domains |= edit_op_domains(ed);
        const int idx = edit_op_func_idx(ed);
        if (idx >= 0 && idx < n_nodes) {
            if (first_valid_idx < 0) {
                first_valid_idx = idx;
            }
            inferred_mutated.insert(dag.nodes[static_cast<size_t>(idx)].name);
        }
        if (const auto *ca = std::get_if<PlaceComputeAtOp>(&ed); ca != nullptr && !ca->host_func.empty()) {
            inferred_mutated.insert(ca->host_func);
        } else if (const auto *fs = std::get_if<FuseSiblingsOp>(&ed); fs != nullptr && !fs->peer_func.empty()) {
            inferred_mutated.insert(fs->peer_func);
        } else if (const auto *st = std::get_if<AddStagingOp>(&ed); st != nullptr) {
            const std::string anchor_fn = st->spec.effective_anchor_func();
            if (!anchor_fn.empty() && dag.find_node_index(anchor_fn) != kInvalidFuncId) {
                inferred_mutated.insert(anchor_fn);
            }
        }
    }
    if (p.domains_mask == 0u) {
        p.domains_mask = inferred_domains;
    }
    if (p.mutated_funcs.empty()) {
        p.mutated_funcs = std::move(inferred_mutated);
    }
    if (p.target_func.empty() && first_valid_idx >= 0) {
        p.target_func = dag.nodes[static_cast<size_t>(first_valid_idx)].name;
    }
    if (p.subgraph_id < 0 && !p.target_func.empty()) {
        if (const FuncNode *tn = dag.node_at(dag.find_node_index(p.target_func))) {
            p.subgraph_id = tn->subgraph_id;
        }
    }
}

bool synthesize_proposal(const TacticContext &ctx,
                         const ScheduleTree &base_tree,
                         Proposal &p,
                         ScheduleTree &cand) {
    if (p.edits.empty()) {
        return false;
    }
    infer_proposal_metadata(ctx.dag, p);
    cand = base_tree;

    if (p.clear_compute_with_on_targets) {
        if (!p.target_func.empty()) {
            clear_compute_with_links(cand, p.target_func);
        }
        for (const EditOp &ed : p.edits) {
            const int idx = edit_op_func_idx(ed);
            if (idx >= 0 && static_cast<size_t>(idx) < ctx.dag.nodes.size()) {
                clear_compute_with_links(cand, ctx.dag.nodes[static_cast<size_t>(idx)].name);
            }
        }
    }

    std::vector<int> resync_hosts;
    std::unordered_set<int> stack_set_in_tx;
    std::vector<std::pair<int, uint32_t>> pending_locks;
    for (const EditOp &ed : p.edits) {
        if (const auto *ca = std::get_if<PlaceComputeAtOp>(&ed)) {
            if (ca->mem_type == MemoryType::Stack) {
                stack_set_in_tx.insert(ca->func_idx);
            }
            if (ca->add_lock_mask != ScheduleLock::None) {
                pending_locks.emplace_back(ca->func_idx, ca->add_lock_mask);
            }
        } else if (const auto *bs = std::get_if<BindStorageOp>(&ed)) {
            if (bs->set_mem_type && bs->mem_type == MemoryType::Stack) {
                stack_set_in_tx.insert(bs->func_idx);
            }
        } else if (const auto *sp = std::get_if<SetStagePlanOp>(&ed)) {
            if (sp->add_lock_mask != ScheduleLock::None) {
                pending_locks.emplace_back(sp->func_idx, sp->add_lock_mask);
            }
        }
        if (!apply_single_edit_op(ctx, cand, ed, stack_set_in_tx)) {
            return false;
        }
        if (const auto *sp = std::get_if<SetStagePlanOp>(&ed);
            sp != nullptr && sp->resync_gpu_shared && sp->func_idx >= 0 &&
            static_cast<size_t>(sp->func_idx) < ctx.dag.nodes.size()) {
            resync_hosts.push_back(sp->func_idx);
        }
    }

    for (int h_idx : resync_hosts) {
        resync_gpu_shared_children(cand, ctx.dag.nodes[static_cast<size_t>(h_idx)], ctx);
    }
    for (const auto &[f_idx, mask] : pending_locks) {
        if (f_idx >= 0 && static_cast<size_t>(f_idx) < cand.funcs.size()) {
            cand.funcs[static_cast<size_t>(f_idx)].lock_mask |= mask;
        }
    }
    return true;
}

std::vector<ScheduleMove> run_tactic_pipeline(const TacticRegistry &registry,
                                              const TacticContext &ctx,
                                              const ScheduleTree &base_tree,
                                              uint32_t trigger_mask,
                                              std::optional<DecisionStage> stage_filter) {
    ScheduleEstimate owned_estimate;
    TacticContext eff_ctx = ctx;
    eff_ctx.active_triggers = trigger_mask;
    if (eff_ctx.estimate == nullptr) {
        owned_estimate = estimate_schedule(
            ctx.dag, ctx.trace, base_tree, ctx.hw_model, ctx.tuning, ctx.target_subgraph_id, ctx.telemetry);
        eff_ctx.estimate = &owned_estimate;
    }

    std::vector<ScheduleMove> raw_moves;
    for (const TacticDef *tactic : registry.tactics()) {
        if ((stage_filter.has_value() && tactic->stage != *stage_filter) ||
            !eff_ctx.matches_triggers(tactic->triggers) ||
            tactic->make_proposals == nullptr) {
            continue;
        }
        std::vector<Proposal> t_proposals;
        tactic->make_proposals(eff_ctx, base_tree, t_proposals);
        for (Proposal &p : t_proposals) {
            p.stage = tactic->stage;
            infer_proposal_metadata(ctx.dag, p);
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
                      std::move(p.rationale), p.domains_mask, p.stage);
        }
    }

    return constrain_and_rank_moves(eff_ctx, base_tree, raw_moves);
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
