#include "proposals/ReductionProposals.h"

#include "analysis/Dataflow.h"
#include "proposals/Builders.h"
#include "schedule/Simulation.h"
#include "synthesis/Reduction.h"
#include "synthesis/StorageGPU.h"
#include "synthesis/TensorTiler.h"
#include "synthesis/Tiling.h"
#include "tactics/TacticSupport.h"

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

int reduction_target_parallelism(const TacticContext &ctx) {
    return ctx.hw_model.caps.is_gpu ? (std::max)(32, ctx.hw_model.caps.warp_width * 2) :
                                      (std::max)(2, ctx.hw_model.raw_profile.core_topology.effective_threads());
}

const FuncScheduleSpec *unlocked_root_reduction(const FuncNode &node, const ScheduleTree &base_tree) {
    if (is_extern_func(node) || node.stages.size() < 2) {
        return nullptr;
    }
    const FuncScheduleSpec *spec = base_tree.find_func(node.name);
    if (!spec || spec->placement != PlacementKind::ComputeRoot || spec->has_lock(ScheduleLock::Stages) ||
        spec->has_lock(ScheduleLock::SplitFactors)) {
        return nullptr;
    }
    return spec;
}

void propose_scatter_with_row_clones(const TacticContext &ctx,
                                     const ScheduleTree &base_tree,
                                     const FuncNode &node,
                                     const FuncScheduleSpec &spec,
                                     const std::string &outer_var,
                                     MemoryType mem,
                                     int vlanes,
                                     double prio,
                                     std::vector<Proposal> &out) {
    const StageScheduleSpec *st1 = find_stage_spec(spec, 1);
    if (ctx.hw_model.caps.is_gpu || st1 == nullptr || node.root_bounds.size() < 2) {
        return;
    }
    std::string row_var;
    const SimulatedStage usim = simulate_stage_loops(node, ctx.trace, *st1);
    if (usim.valid) {
        for (int k = static_cast<int>(usim.inner_to_outer.size()) - 1; k >= 0; --k) {
            if (!usim.inner_to_outer[static_cast<size_t>(k)].is_rvar) {
                row_var = usim.inner_to_outer[static_cast<size_t>(k)].var;
                break;
            }
        }
    }
    if (row_var.empty()) {
        return;
    }
    const uint64_t stack_cap = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
    ScheduleTree cone_cand = base_tree;
    if (!add_self_wrapper(cone_cand, ctx.dag, node.topo_index, outer_var, mem, vlanes)) {
        return;
    }
    bool any_cone = false;
    std::set<std::string> mutated = {node.name};
    for (const std::string &pname : node.producers) {
        const FuncNode *pnode = ctx.dag.find_node(pname);
        const FuncScheduleSpec *pspec = pnode ? cone_cand.find_func(pname) : nullptr;
        if (!pnode || !pspec || pnode->is_output || is_extern_func(*pnode) ||
            num_func_stages(*pnode) != 1 || pnode->consumers.size() < 2 ||
            pspec->placement != PlacementKind::ComputeRoot ||
            pspec->has_lock(ScheduleLock::Placement) ||
            has_staging(*pspec, StagingKind::SplitCone) ||
            total_node_alu_ops(*pnode) > ctx.tuning.grammar.max_inlined_ast_ops) {
            continue;
        }
        const auto ufp = compute_loop_footprint(node, ctx.trace, *st1, row_var);
        if (!ufp.has_value()) {
            continue;
        }
        const std::vector<int64_t> pbox =
            compute_exact_producer_box_extents(ctx.dag, *pnode, node, ufp->pure_box);
        const uint64_t pbytes = compute_box_bytes(*pnode, pbox);
        if (pbytes == 0 || pbytes > stack_cap) {
            continue;
        }
        const int p_vl = (std::max)(8, natural_vector_lanes(*pnode, ctx.hw_model.raw_profile));
        if (add_clone_in(cone_cand, ctx.dag, pnode->topo_index, {node.name},
                         node.name, row_var, /*store_var=*/{}, MemoryType::Stack,
                         p_vl, /*hoist=*/false, pbytes) &&
            place_inline(cone_cand, ctx.dag, pnode->topo_index)) {
            any_cone = true;
            mutated.insert(pnode->name);
        }
    }
    if (any_cone) {
        add_synthesized_proposal(
            out, "ParallelizeReduction:ScatterPrivatization", node.name,
            std::move(cone_cand), node.subgraph_id, std::move(mutated), prio,
            "privatized scatter updates in Stack via SelfWrapRoot with per-row Stack SplitCone producer clone",
            ScheduleLock::Placement | ScheduleLock::Storage);
    }
}

void propose_scatter_privatization(const TacticContext &ctx,
                                   const ScheduleTree &base_tree,
                                   std::vector<Proposal> &out) {
    for (const FuncNode &node : ctx.dag.nodes) {
        if ((ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) ||
            node.is_output || is_extern_func(node)) {
            continue;
        }
        const FuncScheduleSpec *spec = base_tree.find_func(node.name);
        if (!spec || spec->placement != PlacementKind::ComputeRoot ||
            spec->has_lock(ScheduleLock::Placement) || spec->stages.empty() ||
            !any_stage(node, [](const StageAnalysis &sa) { return sa.algebra.scatter.has_value(); }) ||
            has_staging(*spec, StagingKind::SelfWrapRoot)) {
            continue;
        }
        if (ctx.hw_model.caps.is_gpu && node.root_bounds.size() > 2) {
            continue;
        }
        const SimulatedStage sim = simulate_stage_loops(node, ctx.trace, spec->stages[0]);
        if (!sim.valid || sim.inner_to_outer.empty()) {
            continue;
        }
        std::string outer_var;
        for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
            const auto a = sim.inner_to_outer[k].annotation;
            if (a == LoopAnnotation::Parallel || a == LoopAnnotation::GPUBlock) {
                outer_var = sim.inner_to_outer[k].var;
                break;
            }
        }
        if (outer_var.empty()) {
            continue;
        }
        const MemoryType mem = ctx.hw_model.caps.is_gpu ? MemoryType::GPUShared : MemoryType::Stack;
        const int vlanes = natural_vector_lanes(node, ctx.hw_model.raw_profile);
        const double prio = ctx.tuning.tactics.scatter_privatization_priority;

        propose_self_wrapper_func(
            out, "ParallelizeReduction:ScatterPrivatization", node, outer_var, mem, vlanes, prio,
            "privatized scatter updates per " + outer_var + " in " +
                (ctx.hw_model.caps.is_gpu ? std::string("GPUShared") : std::string("Stack")) +
                " via SelfWrapRoot");
        propose_scatter_with_row_clones(ctx, base_tree, node, *spec, outer_var, mem, vlanes, prio, out);
    }
}

void propose_rfactor_reduction(const TacticContext &ctx,
                               const ScheduleTree &base_tree,
                               std::vector<Proposal> &out) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const int target_par = reduction_target_parallelism(ctx);
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    for (const FuncNode &node : ctx.dag.nodes) {
        if (ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) {
            continue;
        }
        const FuncScheduleSpec *orig = unlocked_root_reduction(node, base_tree);
        if (orig == nullptr) {
            continue;
        }
        const int natural_v = natural_vector_lanes(node, hw);
        for (const StageAnalysis &sa : node.stages) {
            if (sa.is_pure || sa.rvars.empty() || sa.has_sequential_self_dep) {
                continue;
            }
            const StageScheduleSpec *orig_st = find_stage_spec(*orig, sa.stage_index);
            if (orig_st != nullptr && (orig_st->rfactor.enabled || orig_st->use_atomic)) {
                continue;
            }
            size_t best_ri = sa.rvars.size();
            int64_t best_ext = 0;
            for (size_t ri = 0; ri < sa.rvars.size(); ++ri) {
                const bool assoc = ri < sa.rvar_is_associative.size() && sa.rvar_is_associative[ri];
                if (assoc && sa.rvars[ri].extent_est > best_ext) {
                    best_ext = sa.rvars[ri].extent_est;
                    best_ri = ri;
                }
            }
            if (best_ri >= sa.rvars.size() || best_ext < 16 || sa.pure_parallelism_est >= target_par) {
                continue;
            }
            const std::vector<int> splits = synthesize_rfactor_splits(
                best_ext, (std::max<int64_t>)(1, sa.pure_parallelism_est), target_par, natural_v);
            const std::string rv_name = sa.rvars[best_ri].var;
            const int stage_idx = sa.stage_index;
            int emitted = 0;
            for (int f : splits) {
                if (f < 2 || emitted >= 2) {
                    break;
                }
                propose_rfactor_func(
                    out, "ParallelizeReduction:RFactor", node, stage_idx, rv_name, f,
                    /*vectorize_intermediate=*/!is_gpu, prio,
                    "factored associative reduction over " + rv_name +
                        " by " + std::to_string(f) + "x (.rfactor) to expose parallelism (" +
                        std::to_string(sa.pure_parallelism_est) + " pure pts < " +
                        std::to_string(target_par) + " target workers)");
                ++emitted;
            }
        }
    }
}

void propose_atomic_reduction(const TacticContext &ctx,
                              const ScheduleTree &base_tree,
                              std::vector<Proposal> &out) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const int target_par = reduction_target_parallelism(ctx);
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    for (const FuncNode &node : ctx.dag.nodes) {
        if (ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) {
            continue;
        }
        const FuncScheduleSpec *orig = unlocked_root_reduction(node, base_tree);
        if (orig == nullptr || orig->memory_type == MemoryType::Tile) {
            continue;
        }
        const Type out_t = widest_output_type(node);
        if (!ctx.hw_model.caps.supports_atomic(out_t)) {
            continue;
        }
        for (const StageAnalysis &sa : node.stages) {
            if (sa.is_pure || sa.rvars.empty() || sa.has_sequential_self_dep ||
                (!is_gpu && sa.pure_parallelism_est >= target_par) ||
                (is_gpu && !sa.has_scatter_store && sa.pure_parallelism_est >= target_par)) {
                continue;
            }
            const StageScheduleSpec *orig_st = find_stage_spec(*orig, sa.stage_index);
            if (orig_st != nullptr && (orig_st->use_atomic || orig_st->rfactor.enabled)) {
                continue;
            }
            const AssocCheckInfo assoc = check_update_associativity(node, sa.stage_index);
            if (!assoc.associative || !assoc.commutative || assoc.lhs_self_referential) {
                continue;
            }
            FuncScheduleSpec scratch = *orig;
            scratch.stages.erase(
                std::remove_if(scratch.stages.begin(), scratch.stages.end(),
                               [](const StageScheduleSpec &s) { return s.stage_index >= 1; }),
                scratch.stages.end());
            CPUCandidateConfig ccfg;
            ccfg.rdom_strategy = RDomStrategy::AtomicParallel;
            GPUCandidateConfig gcfg;
            gcfg.rdom_strategy = RDomStrategy::AtomicParallel;
            apply_rdom_decomposition(scratch, node, ctx.trace, ctx.target, hw, ccfg, gcfg,
                                     ctx.tuning.grammar);
            const StageScheduleSpec *new_st = find_stage_spec(scratch, sa.stage_index);
            if (new_st == nullptr || !new_st->use_atomic) {
                continue;
            }
            ScheduleTree cand = base_tree;
            bool ok = true;
            for (const StageScheduleSpec &st : scratch.stages) {
                if (st.stage_index >= 1 && !set_stage_loops(cand, ctx.dag, node.topo_index, st)) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                add_synthesized_proposal(
                    out, "ParallelizeReduction:Atomic", node.name, std::move(cand), node.subgraph_id,
                    {node.name}, prio,
                    "parallelized associative update stage " + std::to_string(sa.stage_index) +
                        " with hardware atomics over " + sa.rvars[0].var,
                    ScheduleLock::Stages);
            }
        }
    }
}

void propose_warp_lane_scatter(const TacticContext &ctx,
                               const ScheduleTree &base_tree,
                               std::vector<Proposal> &out) {
    if (!ctx.hw_model.caps.is_gpu || !ctx.hw_model.caps.supports_gpu_lanes) {
        return;
    }
    const int warp = ctx.hw_model.caps.warp_width;
    if (warp < 16) {
        return;
    }
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    for (const FuncNode &node : ctx.dag.nodes) {
        if ((ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) ||
            is_extern_func(node) || node.stages.size() < 2 || node.root_bounds.size() > 2) {
            continue;
        }
        int64_t total_bins = 1;
        for (const DimBound &db : node.root_bounds) {
            total_bins *= (std::max<int64_t>)(1, db.extent_est);
        }
        if (total_bins > 1024) {
            continue;
        }
        const FuncScheduleSpec *orig = base_tree.find_func(node.name);
        if (!orig || orig->placement != PlacementKind::ComputeRoot ||
            orig->memory_type == MemoryType::Tile ||
            orig->has_lock(ScheduleLock::Stages) || orig->has_lock(ScheduleLock::SplitFactors)) {
            continue;
        }
        if (!ctx.hw_model.caps.supports_atomic(widest_output_type(node))) {
            continue;
        }
        for (const StageAnalysis &sa : node.stages) {
            if (sa.is_pure || !sa.algebra.scatter.has_value() || sa.rvars.empty() ||
                sa.has_sequential_self_dep) {
                continue;
            }
            const AssocCheckInfo assoc = check_update_associativity(node, sa.stage_index);
            if (!assoc.associative || !assoc.commutative || assoc.lhs_self_referential) {
                continue;
            }
            size_t best_ri = sa.rvars.size();
            int64_t best_ext = 0;
            for (size_t ri = 0; ri < sa.rvars.size(); ++ri) {
                if (sa.rvars[ri].extent_est > best_ext) {
                    best_ext = sa.rvars[ri].extent_est;
                    best_ri = ri;
                }
            }
            if (best_ri >= sa.rvars.size() || best_ext < static_cast<int64_t>(warp) * 4) {
                continue;
            }
            StageScheduleSpec ust;
            ust.stage_index = sa.stage_index;
            ust.use_atomic = true;
            const std::string &rv = sa.rvars[best_ri].var;
            ust.splits.push_back({rv, "pg_wl_ro", "pg_wl_ri", warp, TailStrategy::GuardWithIf, true});
            ust.bindings.push_back({"pg_wl_ri", LoopAnnotation::GPULane, true});
            ust.bindings.push_back({"pg_wl_ro", LoopAnnotation::GPUBlock, true});
            ust.reorder_vars = {"pg_wl_ri"};
            for (size_t ri = 0; ri < sa.rvars.size(); ++ri) {
                if (ri != best_ri) {
                    ust.reorder_vars.push_back(sa.rvars[ri].var);
                }
            }
            ust.reorder_vars.push_back("pg_wl_ro");
            for (const DimBound &db : sa.pure_dims) {
                ust.reorder_vars.push_back(db.var);
            }
            propose_stage_loops_func(
                out, "ParallelizeReduction:WarpLaneScatter", node, std::move(ust), prio,
                "mapped compact scatter update stage " + std::to_string(sa.stage_index) +
                    " onto " + std::to_string(warp) + "-wide warp-lane atomics over " + rv,
                ScheduleLock::Stages | ScheduleLock::SplitFactors);
        }
    }
}

const FuncNode *find_mma_epilogue(const TacticContext &ctx,
                                  const ScheduleTree &base_tree,
                                  const FuncNode &prod_node,
                                  const ComputeUnitSpec &unit) {
    const FuncNode *epilogue =
        find_mma_epilogue_node(ctx.dag, prod_node, unit.tile_n, unit.tile_m);
    if (!epilogue) {
        return nullptr;
    }
    const FuncScheduleSpec *epi_spec = base_tree.find_func(epilogue->name);
    if (!epi_spec || epi_spec->placement != PlacementKind::ComputeRoot ||
        epi_spec->has_lock(ScheduleLock::Stages)) {
        return nullptr;
    }
    return epilogue;
}

void link_staged_wrapper_peers(const FuncGraphInfo &dag,
                               ScheduleTree &cand,
                               std::vector<std::pair<int, std::vector<int64_t>>> &staged_wraps) {
    if (staged_wraps.size() < 2) {
        return;
    }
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
        dag.nodes[static_cast<size_t>(i0)].root_bounds.size() >= 2 &&
        dag.nodes[static_cast<size_t>(i0)].root_bounds.size() ==
            dag.nodes[static_cast<size_t>(i1)].root_bounds.size()) {
        w1->compute_with_peer_func = dag.nodes[static_cast<size_t>(i0)].name;
    }
}

void stage_gpu_contraction_operands_in_shared(const TacticContext &ctx,
                                              ScheduleTree &cand,
                                              const FuncNode &node,
                                              const FuncScheduleSpec *ps,
                                              const std::vector<int64_t> &pbox,
                                              int eff_bx,
                                              int eff_by,
                                              uint64_t shared_budget,
                                              std::set<std::string> &mutated) {
    if (!ps || ps->stages.size() < 2) {
        return;
    }
    const std::string rvar_loop = find_serial_rvar_loop(node, ctx.trace, ps->stages[1], /*from_outer=*/true);
    if (rvar_loop.empty()) {
        return;
    }
    const auto rfp = compute_loop_footprint(node, ctx.trace, ps->stages[1], rvar_loop);
    if (!rfp.has_value()) {
        return;
    }

    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const GrammarConfig &gtune = ctx.tuning.grammar;
    uint64_t sh_used = 0;
    std::vector<std::pair<int, std::vector<int64_t>>> staged_wraps;

    for (const std::string &in_name : node.producers) {
        const FuncNode *in_node = ctx.dag.find_node(in_name);
        if (!in_node) {
            continue;
        }
        const FuncScheduleSpec *in_spec = cand.find_func(in_name);
        const bool is_raw_input = (in_node->is_wrapper && in_node->producers.empty());
        const bool is_external_root =
            (!is_raw_input && in_node->subgraph_id != node.subgraph_id &&
             in_spec != nullptr && in_spec->placement == PlacementKind::ComputeRoot);
        if (!is_raw_input && !is_external_root) {
            continue;
        }
        bool read_in_s0 = false;
        bool read_in_s1 = false;
        for (const EdgeFootprint &ef : node.incoming_edges) {
            if (ef.producer_name == in_name) {
                read_in_s0 |= (ef.consumer_stage == 0);
                read_in_s1 |= (ef.consumer_stage == 1);
            }
        }
        if (!read_in_s1 || read_in_s0) {
            continue;
        }
        const std::vector<int64_t> ibox =
            compute_exact_producer_box_extents(ctx.dag, *in_node, node, pbox, &rfp->rvar_slices);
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
        adapt_gpu_shared_in_threads(*in_node, ctx.target, hw, !ibox.empty() ? ibox[0] : 1,
                                    eff_bx, eff_by, vn.bx, vn.by, vn.vec_lanes);
        vn.align_modulus = compute_coprime_stride_modulus(
            *in_node, ibox, /*is_gpu_shared=*/true, vn.vec_lanes, hw, gtune);
        vn.est_bytes = ibytes;
        if (add_wrapper_in(cand, ctx.dag, in_node->topo_index, std::move(vn))) {
            sh_used += ibytes;
            mutated.insert(in_node->name);
            staged_wraps.emplace_back(in_node->topo_index, ibox);
        }
    }

    for (const std::string &in_name : node.producers) {
        const FuncNode *in_node = ctx.dag.find_node(in_name);
        if (!in_node || in_node->is_output || is_extern_func(*in_node) ||
            (in_node->is_wrapper && in_node->producers.empty()) || in_node->consumers.size() != 1 ||
            in_node->subgraph_id != node.subgraph_id) {
            continue;
        }
        const FuncScheduleSpec *in_spec = cand.find_func(in_name);
        const bool stageable_placement =
            in_spec != nullptr &&
            (in_spec->placement == PlacementKind::ComputeRoot ||
             (in_spec->placement == PlacementKind::ComputeInline && in_node->has_boundary_clamp_select));
        if (!stageable_placement || in_spec->has_lock(ScheduleLock::Placement)) {
            continue;
        }
        const bool binds_rvar = std::any_of(
            node.incoming_edges.begin(), node.incoming_edges.end(), [&](const EdgeFootprint &ef) {
                return ef.producer_name == in_name && ef.consumer_stage == 1 && ef.binds_rvar_to_pure_dim;
            });
        if (!binds_rvar) {
            continue;
        }
        const std::vector<int64_t> ibox =
            compute_exact_producer_box_extents(ctx.dag, *in_node, node, pbox, &rfp->rvar_slices);
        const uint64_t ibytes = compute_box_bytes(*in_node, ibox);
        if (ibytes == 0 || sh_used + ibytes > shared_budget ||
            !place_compute_at(cand, ctx.dag, in_node->topo_index, node.name,
                              rvar_loop, MemoryType::GPUShared, /*hoist_storage=*/false)) {
            continue;
        }
        if (FuncScheduleSpec *ifs = cand.find_func(in_name)) {
            bind_sliced_extents(*ifs, *in_node, ibox, ctx.tuning.tactics.rvar_slice_max_bound_extent);
            retile_attached_gpu_shared(*ifs, *in_node, ctx, ibox, ps);
        }
        sh_used += ibytes;
        mutated.insert(in_name);
    }

    link_staged_wrapper_peers(ctx.dag, cand, staged_wraps);
}

void propose_sme_streaming_move(const TacticContext &ctx,
                                const ScheduleTree &base_tree,
                                const FuncNode &node,
                                const StageAnalysis &sa,
                                const ComputeUnitSpec &unit,
                                std::vector<Proposal> &out) {
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (!orig) {
        return;
    }
    const StageScheduleSpec *orig_st = find_stage_spec(*orig, sa.stage_index);
    if (!orig_st || orig_st->rfactor.enabled || orig_st->use_atomic ||
        !orig_st->sme_streaming_var().empty()) {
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
    const auto &pdims = !sa.pure_dims.empty() ? sa.pure_dims : node.root_bounds;
    int64_t total_points = 1;
    for (const DimBound &db : pdims) {
        total_points *= (std::max<int64_t>)(1, db.extent_est);
    }
    for (const DimBound &rv : sa.rvars) {
        total_points *= (std::max<int64_t>)(1, rv.extent_est);
    }
    if (total_points < ctx.tuning.grammar.min_parallel_work_ops) {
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
    if (set_stage_loops(cand, ctx.dag, node.topo_index, std::move(new_st)) &&
        set_loop_bindings(
            cand, node.topo_index, sa.stage_index, {},
            {TargetDirective{TargetDirectiveKind::SMEStreaming, stream_var, unit.vector_bits}})) {
        add_synthesized_proposal(
            out, std::string("TileReduction") + ":" + unit.id, node.name, std::move(cand), node.subgraph_id,
            {node.name}, ctx.tuning.tactics.sme_streaming_priority,
            "enabled " + std::to_string(unit.vector_bits) + "-bit SME2 streaming on loop " + stream_var,
            ScheduleLock::Stages);
    }
}

const FuncNode *find_contraction_epilogue_root(const FuncGraphInfo &dag,
                                               const ScheduleTree &base_tree,
                                               const FuncNode &node,
                                               int max_hops,
                                               std::vector<int> *inlined_hops_out);

void propose_nd_gpu_matrix_tile_move(const TacticContext &ctx,
                                     const ScheduleTree &base_tree,
                                     const FuncNode &prod_node,
                                     const StageAnalysis &upd_sa,
                                     const ComputeUnitSpec &unit,
                                     std::vector<Proposal> &out) {
    if (!ctx.hw_model.caps.is_gpu || prod_node.root_bounds.size() != 3 ||
        upd_sa.rvars.empty() || prod_node.consumers.size() != 1) {
        return;
    }
    const int tn = unit.tile_n;
    const int tm = unit.tile_m;
    const int tk = unit.tile_k;
    if (tn < 2 || tm < 2 || tk < 2) {
        return;
    }
    if (upd_sa.rvars[0].extent_est < tk || (upd_sa.rvars[0].extent_est % tk) != 0) {
        return;
    }
    std::vector<std::string> extra_rvars;
    for (size_t ri = 1; ri < upd_sa.rvars.size(); ++ri) {
        if (upd_sa.rvars[ri].extent_est < 1) {
            return;
        }
        extra_rvars.push_back(upd_sa.rvars[ri].var);
    }
    const FuncNode *pad_node = nullptr;
    for (const std::string &in_name : prod_node.producers) {
        const FuncNode *in_node = ctx.dag.find_node(in_name);
        if (in_node && in_node->has_boundary_clamp_select) {
            if (pad_node != nullptr || in_node->subgraph_id != prod_node.subgraph_id ||
                in_node->consumers.size() != 1 || in_node->root_bounds.size() != 3 ||
                in_node->stages.size() != 1) {
                return;
            }
            pad_node = in_node;
        }
    }
    std::vector<int> epilogue_hops;
    const FuncNode *epi_node = find_contraction_epilogue_root(
        ctx.dag, base_tree, prod_node,
        ctx.tuning.func_graph.max_contraction_epilogue_hops, &epilogue_hops);
    if (!epi_node || epi_node->root_bounds.size() != 3 ||
        (epi_node->is_output &&
         (!epi_node->root_bounds[0].is_constant || !epi_node->root_bounds[1].is_constant))) {
        return;
    }
    const FuncScheduleSpec *epi_spec = base_tree.find_func(epi_node->name);
    if (!epi_spec || epi_spec->placement != PlacementKind::ComputeRoot ||
        epi_spec->has_lock(ScheduleLock::Stages) || epi_spec->has_lock(ScheduleLock::Placement)) {
        return;
    }
    const int64_t ext_c = epi_node->root_bounds[0].extent_est;
    const int64_t ext_x = epi_node->root_bounds[1].extent_est;
    if (ext_c < static_cast<int64_t>(tn) * 2 || (ext_c % tn) != 0 || ext_x < tm) {
        return;
    }
    for (size_t d = 0; d < 3; ++d) {
        if (prod_node.root_bounds[d].extent_est != epi_node->root_bounds[d].extent_est) {
            return;
        }
    }

    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const int warp = (std::max)(1, hw.gpu.warp_or_simdgroup_width);
    const uint64_t shared_budget = tier_budget_bytes(ctx, MemoryTierId::GPUShared);
    const std::string &oc = epi_node->root_bounds[0].var;
    const std::string &ox = epi_node->root_bounds[1].var;
    const std::string &oy = epi_node->root_bounds[2].var;
    const std::string &pc = prod_node.root_bounds[0].var;
    const std::string &px = prod_node.root_bounds[1].var;
    const std::string &py = prod_node.root_bounds[2].var;

    struct TileShape {
        int tiles_n;
        int tiles_m;
        int warps;
    };
    const std::vector<TileShape> candidates = {
        {4, 1, 4}, {4, 2, 4}, {2, 2, 4}, {2, 1, 4}, {2, 2, 2}, {2, 1, 2}};
    int emitted = 0;
    for (const TileShape &sh : candidates) {
        if (emitted >= ctx.tuning.tactics.accumulator_blocking_max_gpu_shapes) {
            break;
        }
        const int block_c = tn * sh.tiles_n * sh.warps;
        const int block_x = tm * sh.tiles_m;
        if (block_c > ext_c || (ext_c % block_c) != 0 || block_x > ext_x) {
            continue;
        }
        if (block_c < warp || (block_c % warp) != 0) {
            continue;
        }
        const int cw = block_c / warp;
        if (cw < sh.warps && ((sh.warps % cw) != 0 || (block_x % (sh.warps / cw)) != 0)) {
            continue;
        }
        if (cw > sh.warps && (cw % sh.warps) != 0) {
            continue;
        }
        const uint64_t bridge_bytes =
            static_cast<uint64_t>(block_c) * static_cast<uint64_t>(block_x) *
            static_cast<uint64_t>((std::max)(1, prod_node.bytes_per_point));
        if (bridge_bytes == 0 || bridge_bytes > shared_budget) {
            continue;
        }
        std::vector<int64_t> pad_box;
        uint64_t pad_bytes = 0;
        if (pad_node != nullptr) {
            const uint64_t max_shared_bytes =
                hw.gpu.threadgroup_memory_bytes > 0 ?
                    static_cast<uint64_t>(hw.gpu.threadgroup_memory_bytes) :
                    shared_budget;
            const std::vector<int64_t> prod_box = {
                static_cast<int64_t>(block_c), static_cast<int64_t>(block_x), 1};
            pad_box = compute_exact_producer_box_extents(ctx.dag, *pad_node, prod_node, prod_box);
            pad_bytes = compute_box_bytes(*pad_node, pad_box);
            if (pad_box.size() != 3 || pad_bytes == 0 ||
                pad_bytes + bridge_bytes > max_shared_bytes || pad_box[0] < warp) {
                continue;
            }
        }

        ScheduleTree cand = base_tree;
        std::set<std::string> mutated = {prod_node.name, epi_node->name};
        for (int hop_idx : epilogue_hops) {
            if (place_inline(cand, ctx.dag, hop_idx)) {
                mutated.insert(ctx.dag.nodes[static_cast<size_t>(hop_idx)].name);
            }
        }

        StageScheduleSpec ost;
        ost.stage_index = 0;
        ost.splits.push_back({oc, "pg_bx", "pg_xi", block_c, TailStrategy::ShiftInwards, false});
        ost.splits.push_back({"pg_xi", "pg_xw", "pg_lane", warp, TailStrategy::ShiftInwards, false});
        ost.splits.push_back({ox, "pg_by", "pg_yi", block_x, TailStrategy::ShiftInwards, false});
        if (cw == sh.warps) {
            ost.reorder_vars = {"pg_yi", "pg_lane", "pg_xw", "pg_bx", "pg_by", oy};
            ost.bindings.push_back({"pg_lane", LoopAnnotation::GPULane, false});
            if (sh.warps > 1) {
                ost.bindings.push_back({"pg_xw", LoopAnnotation::GPUThread, false});
            }
        } else if (cw > sh.warps) {
            ost.splits.push_back({"pg_xw", "pg_xrem", "pg_xw2", sh.warps,
                                  TailStrategy::ShiftInwards, false});
            ost.reorder_vars = {"pg_yi", "pg_xrem", "pg_lane", "pg_xw2", "pg_bx", "pg_by", oy};
            ost.bindings.push_back({"pg_lane", LoopAnnotation::GPULane, false});
            if (sh.warps > 1) {
                ost.bindings.push_back({"pg_xw2", LoopAnnotation::GPUThread, false});
            }
        } else {
            const int yw = sh.warps / cw;
            ost.splits.push_back({"pg_yi", "pg_yrem", "pg_yw", yw,
                                  TailStrategy::ShiftInwards, false});
            if (cw > 1) {
                ost.reorder_vars = {"pg_yrem", "pg_lane", "pg_xw", "pg_yw", "pg_bx", "pg_by", oy};
                ost.bindings.push_back({"pg_lane", LoopAnnotation::GPULane, false});
                ost.bindings.push_back({"pg_xw", LoopAnnotation::GPUThread, false});
            } else {
                ost.reorder_vars = {"pg_yrem", "pg_xw", "pg_lane", "pg_yw", "pg_bx", "pg_by", oy};
                ost.bindings.push_back({"pg_lane", LoopAnnotation::GPULane, false});
            }
            ost.bindings.push_back({"pg_yw", LoopAnnotation::GPUThread, false});
        }
        ost.bindings.push_back({"pg_bx", LoopAnnotation::GPUBlock, false});
        ost.bindings.push_back({"pg_by", LoopAnnotation::GPUBlock, false});
        ost.bindings.push_back({oy, LoopAnnotation::GPUBlock, false});

        if (!set_stage_loops(cand, ctx.dag, epi_node->topo_index, std::move(ost)) ||
            !place_root(cand, ctx.dag, ctx.trace, ctx.target, hw, ctx.tuning.grammar,
                        prod_node.topo_index)) {
            continue;
        }
        auto [pst0, pst1] = synthesize_mma_stages(
            pc, px, upd_sa.rvars[0].var, tn, tm, tk, {py}, extra_rvars, /*unroll_subtiles=*/false);
        if (!set_stage_loops(cand, ctx.dag, prod_node.topo_index, std::move(pst0)) ||
            !set_stage_loops(cand, ctx.dag, prod_node.topo_index, std::move(pst1))) {
            continue;
        }
        FuncScheduleSpec *es = cand.find_func(epi_node->name);
        FuncScheduleSpec *ps = cand.find_func(prod_node.name);
        if (!es || !ps) {
            continue;
        }
        es->never_partition_all = true;
        es->tile_x = warp;
        es->tile_y = sh.warps;
        ps->never_partition_all = true;
        ps->bound_extents.clear();
        ps->stagings.clear();
        StagingSpec sw;
        sw.kind = StagingKind::SelfWrapRoot;
        sw.consumer_funcs = prod_node.consumers;
        sw.anchor_func = epi_node->name;
        sw.compute_at_var = "pg_bx";
        sw.memory_type = MemoryType::Tile;
        sw.bx = tn;
        sw.by = tm;
        sw.reg_unroll_x = sh.tiles_n;
        sw.reg_unroll_y = sh.tiles_m;
        sw.unroll_outer = sh.warps;
        sw.est_bytes = bridge_bytes;
        ps->stagings.push_back(std::move(sw));

        if (pad_node != nullptr) {
            for (const std::string &up_name : pad_node->producers) {
                const FuncNode *up_n = ctx.dag.find_node(up_name);
                if (up_n && up_n->subgraph_id == prod_node.subgraph_id &&
                    up_n->consumers.size() == 1 && can_inline_func(*up_n) &&
                    up_n->stages.size() == 1 &&
                    up_n->stages[0].ops.total_alu_ops() <= ctx.tuning.tactics.gpu_inline_small_alu_ops) {
                    if (place_inline(cand, ctx.dag, up_n->topo_index)) {
                        mutated.insert(up_n->name);
                    }
                }
            }
            if (!place_compute_at(cand, ctx.dag, pad_node->topo_index, epi_node->name,
                                  "pg_bx", MemoryType::GPUShared, /*hoist=*/false)) {
                continue;
            }
            const std::string &pd0 = pad_node->root_bounds[0].var;
            const std::string &pd1 = pad_node->root_bounds[1].var;
            const std::string &pd2 = pad_node->root_bounds[2].var;
            const int pvec = compute_gpu_vector_load_lanes(*pad_node, ctx.target, hw, pad_box[0], warp);
            StageScheduleSpec pad_st;
            pad_st.stage_index = 0;
            if (pvec >= 2) {
                pad_st.splits.push_back({pd0, "pg_po", "pg_pvec", warp * pvec,
                                         TailStrategy::GuardWithIf, false});
                pad_st.splits.push_back({"pg_pvec", "pg_pl", "pg_pv", pvec,
                                         TailStrategy::ShiftInwards, false});
            } else {
                pad_st.splits.push_back({pd0, "pg_po", "pg_pl", warp,
                                         TailStrategy::GuardWithIf, false});
            }
            if (sh.warps > 1) {
                pad_st.splits.push_back({pd1, "pg_pyo", "pg_pw", sh.warps,
                                         TailStrategy::GuardWithIf, false});
                if (pvec >= 2) {
                    pad_st.reorder_vars = {"pg_pv", pd2, "pg_po", "pg_pyo", "pg_pl", "pg_pw"};
                    pad_st.bindings.push_back({"pg_pv", LoopAnnotation::Vectorize, false});
                } else {
                    pad_st.reorder_vars = {pd2, "pg_po", "pg_pyo", "pg_pl", "pg_pw"};
                }
                pad_st.bindings.push_back({"pg_pl", LoopAnnotation::GPULane, false});
                pad_st.bindings.push_back({"pg_pw", LoopAnnotation::GPUThread, false});
            } else {
                if (pvec >= 2) {
                    pad_st.reorder_vars = {"pg_pv", pd2, pd1, "pg_po", "pg_pl"};
                    pad_st.bindings.push_back({"pg_pv", LoopAnnotation::Vectorize, false});
                } else {
                    pad_st.reorder_vars = {pd2, pd1, "pg_po", "pg_pl"};
                }
                pad_st.bindings.push_back({"pg_pl", LoopAnnotation::GPULane, false});
            }
            if (!set_stage_loops(cand, ctx.dag, pad_node->topo_index, std::move(pad_st))) {
                continue;
            }
            if (FuncScheduleSpec *pads = cand.find_func(pad_node->name)) {
                pads->never_partition_all = true;
                pads->tile_x = warp;
                pads->tile_y = sh.warps;
                bind_sliced_extents(*pads, *pad_node, pad_box,
                                    ctx.tuning.tactics.rvar_slice_max_bound_extent);
            }
            mutated.insert(pad_node->name);
        }

        add_synthesized_proposal(
            out, std::string("TileReduction:") + unit.id, prod_node.name, std::move(cand),
            epi_node->subgraph_id, std::move(mutated),
            ctx.tuning.tactics.matrix_tile_priority,
            "mapped 3D contraction onto " + unit.id + " (" + std::to_string(tm) + "x" +
                std::to_string(tn) + "x" + std::to_string(tk) + ", " +
                std::to_string(sh.tiles_n) + "x" + std::to_string(sh.tiles_m) + " tiles/warp, " +
                std::to_string(sh.warps) + " warps) with fused GPUShared epilogue " + epi_node->name,
            ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages |
                ScheduleLock::SplitFactors);
        ++emitted;
    }
}

void propose_matrix_tile_move(const TacticContext &ctx,
                              const ScheduleTree &base_tree,
                              const FuncNode &prod_node,
                              const StageAnalysis &upd_sa,
                              const ComputeUnitSpec &unit,
                              std::vector<Proposal> &out) {
    if (prod_node.root_bounds.size() == 3 && ctx.hw_model.caps.is_gpu) {
        propose_nd_gpu_matrix_tile_move(ctx, base_tree, prod_node, upd_sa, unit, out);
        return;
    }
    const FuncNode *epilogue = find_mma_epilogue(ctx, base_tree, prod_node, unit);
    if (epilogue == nullptr) {
        return;
    }
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const int64_t ext_x = epilogue->root_bounds[0].extent_est;
    const int64_t ext_k = upd_sa.rvars[0].extent_est;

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
        if (!epilogue->root_bounds[0].is_constant || !epilogue->root_bounds[1].is_constant ||
            !upd_sa.rvars[0].is_constant ||
            (ext_x % (unit.tile_n * plan.warps)) != 0 ||
            (epilogue->root_bounds[1].extent_est % unit.tile_m) != 0 ||
            (ext_k % plan.eff_tile_k) != 0) {
            return;
        }
        plan.accum_anchor = "pg_xt";
        plan.desc_suffix = ") MemoryType::Tile cooperative matrix unit";
    } else {
        plan.rhs_node = find_amx_rhs_operand(ctx.dag, prod_node);
        if (!plan.rhs_node) {
            return;
        }
        const int elem_bytes = std::max(1, widest_output_type(*plan.rhs_node).bytes());
        if (elem_bytes > 2 || (4 % elem_bytes) != 0) {
            return;
        }
        plan.vnni_group = 4 / elem_bytes;
        plan.eff_tile_k = (elem_bytes == 2) ? std::min(unit.tile_k, 32) : unit.tile_k;
        if (ext_k < plan.eff_tile_k || (plan.eff_tile_k % plan.vnni_group) != 0 ||
            !epilogue->root_bounds[0].is_constant || !epilogue->root_bounds[1].is_constant ||
            !upd_sa.rvars[0].is_constant ||
            (ext_x % unit.tile_n) != 0 ||
            (epilogue->root_bounds[1].extent_est % unit.tile_m) != 0 ||
            (ext_k % plan.eff_tile_k) != 0) {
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
        if (!set_stage_loops(cand, ctx.dag, epilogue->topo_index, std::move(ost))) {
            return;
        }
    }

    std::set<std::string> mutated{prod_node.name, epilogue->name};
    if (plan.rhs_node != nullptr && plan.vnni_group > 0) {
        if (!place_compute_at(cand, ctx.dag, plan.rhs_node->topo_index, epilogue->name,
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
        if (!set_stage_loops(cand, ctx.dag, plan.rhs_node->topo_index, std::move(bst)) ||
            !set_loop_bindings(
                cand, plan.rhs_node->topo_index, 0, {}, {},
                {TargetDirective{TargetDirectiveKind::VNNISplitStorage, bk_var, plan.vnni_group}})) {
            return;
        }
        mutated.insert(plan.rhs_node->name);
    }

    if (attach_mma_accumulator(cand, ctx.dag, prod_node, upd_sa, *epilogue,
                               plan.accum_anchor, unit, plan.eff_tile_k)) {
        add_synthesized_proposal(
            out, std::string("TileReduction") + ":" + unit.id, prod_node.name, std::move(cand),
            epilogue->subgraph_id, std::move(mutated),
            ctx.tuning.tactics.matrix_tile_priority,
            "mapped bilinear contraction to " + unit.id + " (" +
                std::to_string(unit.tile_m) + "x" + std::to_string(unit.tile_n) + "x" +
                std::to_string(plan.eff_tile_k) + plan.desc_suffix,
            ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
    }
}

void stage_cpu_rvar_upstream_wrappers(const TacticContext &ctx,
                                      const FuncNode &node,
                                      const FuncNode &rn,
                                      const std::string &rvar_outer,
                                      const std::vector<int64_t> &rbox,
                                      uint64_t stack_cap,
                                      uint64_t &used_stack,
                                      ScheduleTree &coupled,
                                      std::set<std::string> &coupled_mut) {
    for (const std::string &up_name : rn.producers) {
        const FuncNode *up_n = ctx.dag.find_node(up_name);
        if (!up_n || up_n->is_output || is_extern_func(*up_n) ||
            (up_n->is_wrapper && up_n->producers.empty()) || up_n->consumers.size() != 1) {
            continue;
        }
        const int64_t up_area = max_outgoing_stencil_span(ctx.dag, *up_n, 0) *
                                max_outgoing_stencil_span(ctx.dag, *up_n, 1) *
                                max_outgoing_stencil_span(ctx.dag, *up_n, 2);
        if (up_area < ctx.tuning.tactics.multi_consumer_stencil_min_area &&
            !up_n->has_boundary_clamp_select) {
            continue;
        }
        const std::vector<int64_t> up_box =
            compute_exact_producer_box_extents(ctx.dag, *up_n, rn, rbox);
        const uint64_t up_bytes = compute_box_bytes(*up_n, up_box);
        if (up_bytes == 0 || used_stack + up_bytes > stack_cap ||
            !place_compute_at(coupled, ctx.dag, up_n->topo_index,
                              node.name, rvar_outer, MemoryType::Stack, /*hoist_storage=*/false)) {
            continue;
        }
        if (FuncScheduleSpec *ufs = coupled.find_func(up_name)) {
            retile_attached(*ufs, *up_n, ctx, FusionDepth::OuterTileComputeAt, &up_box);
        }
        used_stack += up_bytes;
        coupled_mut.insert(up_name);
    }
}

void propose_cpu_coupled_rvar_cone(const TacticContext &ctx,
                                   ScheduleTree coupled,
                                   const FuncNode &node,
                                   const FuncNode &epi_node,
                                   const FuncScheduleSpec &ps,
                                   const CpuMicroTileShape &mt,
                                   const CPUCandidateConfig &ecfg,
                                   const std::string &xo_var,
                                   const std::vector<int64_t> &pbox,
                                   double prio,
                                   std::vector<Proposal> &out) {
    if (ps.stages.size() < 2) {
        return;
    }
    const std::string rvar_outer = find_serial_rvar_loop(node, ctx.trace, ps.stages[1], /*from_outer=*/true);
    if (rvar_outer.empty()) {
        return;
    }
    const auto rfp = compute_loop_footprint(node, ctx.trace, ps.stages[1], rvar_outer);
    if (!rfp.has_value()) {
        return;
    }
    std::vector<int64_t> c_rbox = rfp->pure_box;
    for (size_t d = 0; d < pbox.size() && d < c_rbox.size(); ++d) {
        if (pbox[d] >= 1) {
            c_rbox[d] = (std::min)(c_rbox[d], pbox[d]);
        }
    }
    const uint64_t stack_cap = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
    std::set<std::string> coupled_mut = {node.name, epi_node.name};
    uint64_t used_stack = 0;
    bool any_coupled = false;
    for (const EdgeFootprint &ef : node.incoming_edges) {
        if (ef.consumer_stage < 1 || !ef.binds_rvar_to_pure_dim) {
            continue;
        }
        const FuncNode *rn = ctx.dag.find_node(ef.producer_name);
        if (!rn || rn->is_output || is_extern_func(*rn) || rn->is_wrapper || rn->consumers.size() != 1) {
            continue;
        }
        const bool is_real_compute =
            (rn->stages.size() >= 2) || (!rn->stages.empty() && rn->stages[0].ops.total_alu_ops() > 0);
        const FuncScheduleSpec *rs = coupled.find_func(rn->name);
        if (!is_real_compute || !rs || rs->placement == PlacementKind::ComputeInline ||
            rs->has_lock(ScheduleLock::Placement)) {
            continue;
        }
        const std::vector<int64_t> rbox =
            compute_exact_producer_box_extents(ctx.dag, *rn, node, c_rbox, &rfp->rvar_slices);
        const uint64_t rbytes = compute_box_bytes(*rn, rbox);
        if (rbytes == 0 || used_stack + rbytes > stack_cap ||
            !place_compute_at(coupled, ctx.dag, rn->topo_index, node.name,
                              rvar_outer, MemoryType::Stack, /*hoist_storage=*/false)) {
            continue;
        }
        if (FuncScheduleSpec *rfs = coupled.find_func(rn->name)) {
            bind_sliced_extents(*rfs, *rn, rbox, ctx.tuning.tactics.rvar_slice_max_bound_extent);
            CPUCandidateConfig rcfg = ecfg;
            rcfg.rvar_chunk = 0;
            apply_stage_schedules(*rfs, *rn, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                                  rcfg, GPUCandidateConfig{}, ctx.tuning.grammar, &rbox);
            rfs->lock_mask |= ScheduleLock::Placement | ScheduleLock::Stages |
                              ScheduleLock::SplitFactors | ScheduleLock::Storage;
        }
        used_stack += rbytes;
        coupled_mut.insert(rn->name);
        any_coupled = true;
        stage_cpu_rvar_upstream_wrappers(
            ctx, node, *rn, rvar_outer, rbox, stack_cap, used_stack, coupled, coupled_mut);
    }
    if (any_coupled) {
        add_synthesized_proposal(
            out, "TileReduction:AccumulatorBlocking", node.name,
            std::move(coupled), epi_node.subgraph_id, std::move(coupled_mut), prio,
            "fused " + std::to_string(mt.uc) + "x" + std::to_string(mt.ux) + "x" +
                std::to_string(mt.uy) + " register-blocked contraction into " + epi_node.name +
                "." + xo_var + " with coupled RVar producer cone at " + node.name + "." + rvar_outer,
            ScheduleLock::Placement | ScheduleLock::Stages |
                ScheduleLock::SplitFactors | ScheduleLock::Storage);
    }
}

// Walks forward from a contraction `node` through single-consumer pointwise pure intermediates
// in the same subgraph (e.g. `conv -> norm -> scale -> [sum] -> relu`) to find the realized
// `ComputeRoot` epilogue Func, recording intermediate hop indices to inline into the epilogue.
const FuncNode *find_contraction_epilogue_root(const FuncGraphInfo &dag,
                                               const ScheduleTree &base_tree,
                                               const FuncNode &node,
                                               int max_hops,
                                               std::vector<int> *inlined_hops_out = nullptr) {
    if (inlined_hops_out != nullptr) {
        inlined_hops_out->clear();
    }
    const FuncNode *cur = &node;
    for (int hop = 0; hop < (std::max)(1, max_hops); ++hop) {
        if (cur->consumers.size() != 1 || !all_outgoing_edges_pointwise(dag, *cur)) {
            return nullptr;
        }
        const FuncNode *next = dag.find_node(cur->consumers[0]);
        if (!next || is_extern_func(*next) || next->stages.size() != 1 ||
            next->subgraph_id != node.subgraph_id ||
            next->root_bounds.size() != node.root_bounds.size()) {
            return nullptr;
        }
        const FuncScheduleSpec *ns = base_tree.find_func(next->name);
        if (!ns) {
            return nullptr;
        }
        if (ns->placement == PlacementKind::ComputeRoot &&
            (next->is_output || next->is_structural_cut || next->consumers.size() != 1 ||
             !all_outgoing_edges_pointwise(dag, *next))) {
            return ns->has_lock(ScheduleLock::Stages) ? nullptr : next;
        }
        if (!can_inline_func(*next) || ns->has_lock(ScheduleLock::Placement)) {
            if (ns->placement == PlacementKind::ComputeRoot && !ns->has_lock(ScheduleLock::Stages)) {
                return next;
            }
            return nullptr;
        }
        if (inlined_hops_out != nullptr) {
            inlined_hops_out->push_back(next->topo_index);
        }
        cur = next;
    }
    return nullptr;
}

void propose_cpu_epilogue_coupled_blocking(const TacticContext &ctx,
                                           const ScheduleTree &base_tree,
                                           const FuncNode &node,
                                           const FuncNode &epi_node,
                                           const std::vector<int> &epilogue_hops,
                                           const CpuMicroTileShape &mt,
                                           const CPUCandidateConfig &ccfg,
                                           const std::vector<std::string> &reuse_order,
                                           const ComputeUnitSpec *streaming_unit,
                                           double prio,
                                           std::vector<Proposal> &out) {
    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const GrammarConfig &gtune = ctx.tuning.grammar;
    ScheduleTree epi_cand = base_tree;
    std::set<std::string> epi_mutated = {node.name, epi_node.name};
    for (int hop_idx : epilogue_hops) {
        if (place_inline(epi_cand, ctx.dag, hop_idx)) {
            epi_mutated.insert(ctx.dag.nodes[static_cast<size_t>(hop_idx)].name);
        }
    }
    FuncScheduleSpec *es = epi_cand.find_func(epi_node.name);
    FuncScheduleSpec *ps = epi_cand.find_func(node.name);
    if (!es || !ps) {
        return;
    }
    CPUCandidateConfig ecfg = ccfg;
    ecfg.lattice_level = FusionDepth::InnerSubtileComputeAt;
    apply_stage_schedules(*es, epi_node, ctx.trace, ctx.target, hw, ecfg,
                          GPUCandidateConfig{}, gtune);
    std::string xo_var;
    std::string outer_stream_var;
    if (!es->stages.empty()) {
        const SimulatedStage esim = simulate_stage_loops(epi_node, ctx.trace, es->stages[0]);
        for (const SimulatedLoop &sl : esim.inner_to_outer) {
            if (!esim.valid) {
                break;
            }
            if (sl.annotation == LoopAnnotation::Parallel) {
                break;
            }
            if (xo_var.empty() && sl.annotation == LoopAnnotation::Serial &&
                (sl.var.find(kVecTileOuterPrefix) == 0 ||
                 sl.var.find(kChannelTileOuterPrefix) == 0)) {
                xo_var = sl.var;
            }
            if (sl.annotation == LoopAnnotation::Serial) {
                outer_stream_var = sl.var;
            }
        }
    }
    if (xo_var.empty() ||
        !place_compute_at(epi_cand, ctx.dag, node.topo_index, epi_node.name,
                          xo_var, MemoryType::Stack, /*hoist_storage=*/false)) {
        return;
    }
    ps = epi_cand.find_func(node.name);
    const auto xfp = compute_loop_footprint(epi_node, ctx.trace, es->stages[0], xo_var);
    std::vector<int64_t> pbox;
    if (xfp.has_value()) {
        pbox = compute_exact_producer_box_extents(ctx.dag, node, epi_node, xfp->pure_box);
    }
    apply_stage_schedules(*ps, node, ctx.trace, ctx.target, hw, ecfg,
                          GPUCandidateConfig{}, gtune, pbox.empty() ? nullptr : &pbox);
    if (!reuse_order.empty()) {
        set_storage_layout(epi_cand, node.topo_index, reuse_order, {}, 0);
    }
    if (streaming_unit != nullptr && !outer_stream_var.empty()) {
        set_loop_bindings(
            epi_cand, epi_node.topo_index, 0, {},
            {TargetDirective{TargetDirectiveKind::SMEStreaming, outer_stream_var,
                             streaming_unit->vector_bits}});
    }
    ps->lock_mask |= ScheduleLock::Placement | ScheduleLock::Stages |
                     ScheduleLock::SplitFactors | ScheduleLock::Storage;
    es->lock_mask |= ScheduleLock::Placement | ScheduleLock::Stages | ScheduleLock::SplitFactors;
    const std::string tactic_tag =
        streaming_unit != nullptr ?
            (std::string("TileReduction:") + streaming_unit->id) :
            std::string("TileReduction:AccumulatorBlocking");
    add_synthesized_proposal(
        out, tactic_tag, node.name, epi_cand,
        epi_node.subgraph_id, epi_mutated, prio,
        "fused " + std::to_string(mt.uc) + "x" + std::to_string(mt.ux) + "x" +
            std::to_string(mt.uy) + " register-blocked contraction into " +
            epi_node.name + "." + xo_var +
            (streaming_unit != nullptr ?
                 (" (" + std::to_string(streaming_unit->vector_bits) + "-bit SME2 streaming)") :
                 std::string{}),
        ScheduleLock::Placement | ScheduleLock::Stages |
            ScheduleLock::SplitFactors | ScheduleLock::Storage);

    if (streaming_unit == nullptr) {
        // Pack strided N-D weight/filter tensors (e.g. `W(c, ky, kz, r.x)`) into a contiguous
        // L1D/Stack panel via `W.in(conv)` at the outer parallel channel strip (`epi_node.par_var`)
        // when the channel tile divides `ext_c` cleanly (preventing `RoundUp` over-reads) and the
        // panel fits in L1D/Stack for reuse across all spatial micro-tiles.
        const int nat_v = (std::max)(2, natural_vector_lanes(node, hw));
        const int64_t tile_c = static_cast<int64_t>(mt.uc) * static_cast<int64_t>(nat_v);
        const bool exact_c_div =
            !node.root_bounds.empty() && tile_c > 0 && (node.root_bounds[0].extent_est % tile_c) == 0;
        if (exact_c_div && ps != nullptr && !es->stages.empty() && ps->stages.size() >= 2) {
            const uint64_t stack_cap = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
            std::string par_var;
            const SimulatedStage es_sim = simulate_stage_loops(epi_node, ctx.trace, es->stages[0]);
            if (es_sim.valid) {
                for (const SimulatedLoop &sl : es_sim.inner_to_outer) {
                    if (sl.annotation == LoopAnnotation::Parallel) {
                        par_var = sl.var;
                        break;
                    }
                }
            }
            for (const std::string &in_name : node.producers) {
                const FuncNode *wn = ctx.dag.find_node(in_name);
                if (!wn || !wn->is_wrapper || !wn->producers.empty() ||
                    wn->root_bounds.size() < 3 || node.root_bounds.empty() ||
                    wn->root_bounds[0].extent_est != node.root_bounds[0].extent_est) {
                    continue;
                }
                bool read_s0 = false;
                bool read_s1 = false;
                for (const EdgeFootprint &ef : node.incoming_edges) {
                    if (ef.producer_name == in_name) {
                        read_s0 |= (ef.consumer_stage == 0);
                        read_s1 |= (ef.consumer_stage == 1);
                    }
                }
                if (!read_s1 || read_s0 || par_var.empty()) {
                    continue;
                }
                const auto pfp = compute_loop_footprint(epi_node, ctx.trace, es->stages[0], par_var);
                if (!pfp.has_value()) {
                    break;
                }
                const std::vector<int64_t> nbox =
                    compute_exact_producer_box_extents(ctx.dag, node, epi_node, pfp->pure_box);
                const std::vector<int64_t> wbox =
                    compute_exact_producer_box_extents(ctx.dag, *wn, node, nbox);
                const uint64_t w_bytes = compute_box_bytes(*wn, wbox);
                const int64_t spatial_pts =
                    (nbox.size() >= 3 ? nbox[1] * nbox[2] : (nbox.size() >= 2 ? nbox[1] : 1));
                const int64_t micro_pts = static_cast<int64_t>(mt.ux) * static_cast<int64_t>(mt.uy);
                if (w_bytes > 0 && w_bytes <= stack_cap && spatial_pts > micro_pts) {
                    ScheduleTree pack_cand = epi_cand;
                    StagingSpec vn;
                    vn.kind = StagingKind::WrapEdge;
                    vn.consumer_funcs = {node.name};
                    vn.anchor_func = epi_node.name;
                    vn.compute_at_var = par_var;
                    vn.memory_type = MemoryType::Stack;
                    vn.vec_lanes = (std::max)(2, natural_vector_lanes(*wn, hw));
                    vn.est_bytes = w_bytes;
                    if (add_wrapper_in(pack_cand, ctx.dag, wn->topo_index, std::move(vn))) {
                        std::set<std::string> pack_mut = epi_mutated;
                        pack_mut.insert(wn->name);
                        add_synthesized_proposal(
                            out, "TileReduction:WeightPanelPack", node.name, std::move(pack_cand),
                            epi_node.subgraph_id, std::move(pack_mut), prio,
                            "packed " + wn->name + " into contiguous L1D panel at " +
                                epi_node.name + "." + par_var + " (" + std::to_string(w_bytes) + " B)",
                            ScheduleLock::Placement | ScheduleLock::Stages |
                                ScheduleLock::SplitFactors | ScheduleLock::Storage);
                    }
                }
                break;
            }
        }
        const FuncScheduleSpec ps_copy = *ps;
        propose_cpu_coupled_rvar_cone(
            ctx, std::move(epi_cand), node, epi_node, ps_copy, mt, ecfg, xo_var, pbox, prio, out);
    }
}

void propose_cpu_accumulator_blocking(const TacticContext &ctx,
                                      const ScheduleTree &base_tree,
                                      const FuncNode &node,
                                      const FuncScheduleSpec &orig,
                                      double prio,
                                      std::vector<Proposal> &out) {
    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const GrammarConfig &gtune = ctx.tuning.grammar;
    const int nat_v = (std::max)(2, natural_vector_lanes(node, hw));
    const bool channel_first =
        (node.preferred_reuse_lane_dim == 0 ||
         (node.preferred_reuse_lane_dim < 0 && node.root_bounds.size() >= 3 &&
          node.root_bounds[0].extent_est >= nat_v && node.root_bounds[0].extent_est <= 128 &&
          node.root_bounds[1].extent_est >= 16 && node.root_bounds[2].extent_est >= 16));
    if ((node.preferred_reuse_lane_dim < 0 && !channel_first) || !gtune.enable_reuse_matrix_axis) {
        return;
    }
    const int64_t ext_c = !node.root_bounds.empty() ? node.root_bounds[0].extent_est : 0;
    const int64_t ext_x = node.root_bounds.size() >= 2 ? node.root_bounds[1].extent_est : 0;
    const int64_t ext_y = node.root_bounds.size() >= 3 ? node.root_bounds[2].extent_est : 0;
    const auto shapes = synthesize_cpu_register_micro_tiles(
        ctx.hw_model, gtune, ctx.tuning.tactics.accumulator_blocking_max_cpu_shapes,
        ext_x, ext_y, ext_c, nat_v);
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

    std::vector<int> epilogue_hops;
    const FuncNode *epi_node = find_contraction_epilogue_root(
        ctx.dag, base_tree, node, ctx.tuning.func_graph.max_contraction_epilogue_hops, &epilogue_hops);

    for (size_t mt_idx = 0; mt_idx < shapes.size(); ++mt_idx) {
        const CpuMicroTileShape &mt = shapes[mt_idx];
        CPUCandidateConfig ccfg;
        ccfg.lattice_level = FusionDepth::OuterTileComputeAt;
        ccfg.unroll_c = mt.uc;
        ccfg.unroll_x = mt.ux;
        ccfg.unroll_y = mt.uy;
        ccfg.prefer_reuse_axis = true;
        ccfg.fuse_outer_parallel = true;
        ccfg.rvar_chunk = (std::max)(nat_v * mt.uc, gtune.rvar_stage_chunk_size);

        if (epi_node != nullptr && !orig.has_lock(ScheduleLock::Placement)) {
            propose_cpu_epilogue_coupled_blocking(
                ctx, base_tree, node, *epi_node, epilogue_hops, mt, ccfg, reuse_order,
                /*streaming_unit=*/nullptr, prio, out);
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
                set_storage_layout(cand, node.topo_index, reuse_order, {}, 0);
            }
            if (cand.structural_hash() != base_tree.structural_hash()) {
                add_synthesized_proposal(
                    out, "TileReduction:AccumulatorBlocking", node.name, std::move(cand),
                    node.subgraph_id, {node.name}, prio,
                    "blocked contraction accumulators into " + std::to_string(mt.uc) + "x" +
                        std::to_string(mt.ux) + "x" + std::to_string(mt.uy) +
                        " register micro-tile from SIMD register capacity",
                    ScheduleLock::Stages | ScheduleLock::SplitFactors | ScheduleLock::Storage);
            }
        }
    }
}

void propose_gpu_accumulator_blocking(const TacticContext &ctx,
                                      const ScheduleTree &base_tree,
                                      const FuncNode &node,
                                      double prio,
                                      std::vector<Proposal> &out) {
    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const GrammarConfig &gtune = ctx.tuning.grammar;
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
        gcfg.lattice_level = FusionDepth::OuterTileComputeAt;
        gcfg.stage_rvar_in_shared = true;
        gcfg.rvar_chunk = gtune.rvar_stage_chunk_size;
        apply_stage_schedules(*fs, node, ctx.trace, ctx.target, hw,
                              CPUCandidateConfig{}, gcfg, gtune);
        if (cand.structural_hash() != base_tree.structural_hash()) {
            add_synthesized_proposal(
                out, "TileReduction:AccumulatorBlocking", node.name, std::move(cand),
                node.subgraph_id, {node.name}, prio,
                "blocked GPU contraction into " + std::to_string(rt.cx) + "x" +
                    std::to_string(rt.cy) + " per-thread register accumulators",
                ScheduleLock::Stages | ScheduleLock::SplitFactors);
        }
    }
}

void propose_accumulator_blocking(const TacticContext &ctx,
                                  const ScheduleTree &base_tree,
                                  std::vector<Proposal> &out) {
    const double prio = ctx.tuning.tactics.local_rewrite_priority;
    const int min_rvar = (std::max)(2, ctx.tuning.tactics.contraction_min_rvar_extent);

    for (const FuncNode &node : ctx.dag.nodes) {
        if ((ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) ||
            is_extern_func(node) || node.stages.size() < 2 || node.root_bounds.size() < 2) {
            continue;
        }
        const FuncScheduleSpec *orig = base_tree.find_func(node.name);
        if (!orig || orig->placement != PlacementKind::ComputeRoot ||
            orig->memory_type == MemoryType::Tile ||
            orig->has_lock(ScheduleLock::Stages) || orig->has_lock(ScheduleLock::SplitFactors) ||
            has_upstream_attached_producers(base_tree, node.name)) {
            continue;
        }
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
        if (!ctx.hw_model.caps.is_gpu) {
            propose_cpu_accumulator_blocking(ctx, base_tree, node, *orig, prio, out);
        } else {
            propose_gpu_accumulator_blocking(ctx, base_tree, node, prio, out);
        }
    }
}

void propose_rvar_chunking(const TacticContext &ctx,
                           const ScheduleTree &base_tree,
                           std::vector<Proposal> &out) {
    const int chunk = ctx.tuning.grammar.rvar_stage_chunk_size;
    if (chunk < 4) {
        return;
    }
    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    for (const FuncNode &node : ctx.dag.nodes) {
        if ((ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) ||
            is_extern_func(node) || node.stages.size() < 2) {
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
                if (st.stage_index >= 1 && !set_stage_loops(cand, ctx.dag, node.topo_index, st)) {
                    ok = false;
                    break;
                }
            }
            if (ok && cand.structural_hash() != base_tree.structural_hash()) {
                add_synthesized_proposal(
                    out, "TileReduction:RVarChunking", node.name, std::move(cand),
                    node.subgraph_id, {node.name}, prio,
                    "chunked reduction axis " + sa.rvars[0].var + " into " +
                        std::to_string(chunk) + "-step blocks for local operand reuse",
                    ScheduleLock::Stages | ScheduleLock::SplitFactors);
            }
        }
    }
}

bool try_emit_block_register_config(const TacticContext &ctx,
                                    const ScheduleTree &base_tree,
                                    const FuncNode &node,
                                    const FuncNode &cnode,
                                    const std::vector<int> &epilogue_hops,
                                    const std::vector<std::string> &p_args,
                                    uint64_t thread_reg_cap,
                                    uint64_t shared_budget,
                                    double prio,
                                    int bx,
                                    int by,
                                    int cx,
                                    int cy,
                                    bool prefer_reuse,
                                    int rchunk_override,
                                    std::vector<Proposal> &out) {
    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const GrammarConfig &gtune = ctx.tuning.grammar;
    ScheduleTree cand = base_tree;
    std::set<std::string> mutated = {node.name, cnode.name};
    for (int hop_idx : epilogue_hops) {
        if (place_inline(cand, ctx.dag, hop_idx)) {
            mutated.insert(ctx.dag.nodes[static_cast<size_t>(hop_idx)].name);
        }
    }
    GPUCandidateConfig gcfg;
    gcfg.bx = bx;
    gcfg.by = by;
    gcfg.coarsen_x = cx;
    gcfg.coarsen_y = cy;
    gcfg.prefer_reuse_axis = prefer_reuse;
    gcfg.stage_rvar_in_shared = true;
    gcfg.rvar_chunk = rchunk_override > 0 ? rchunk_override : gtune.rvar_stage_chunk_size;
    gcfg.lattice_level = FusionDepth::OuterTileComputeAt;

    FuncScheduleSpec *cs = cand.find_func(cnode.name);
    FuncScheduleSpec *ps = cand.find_func(node.name);
    if (!cs || !ps) {
        return false;
    }
    apply_stage_schedules(*cs, cnode, ctx.trace, ctx.target, hw, CPUCandidateConfig{}, gcfg, gtune);
    std::string block_var, unused_inner;
    if (cs->stages.empty() ||
        !find_root_host_anchors(cnode, ctx.trace, cand, /*is_gpu=*/true, &block_var, &unused_inner)) {
        return false;
    }
    const auto bfp = compute_loop_footprint(cnode, ctx.trace, cs->stages[0], block_var);
    if (!bfp.has_value()) {
        return false;
    }
    const std::vector<int64_t> pbox =
        compute_exact_producer_box_extents(ctx.dag, node, cnode, bfp->pure_box);
    if (pbox.size() != p_args.size()) {
        return false;
    }
    for (size_t d = 0; d < cnode.root_bounds.size(); ++d) {
        const bool require_const = cnode.is_output;
        if (pbox[d] > 1 && ((require_const && !cnode.root_bounds[d].is_constant) ||
                            cnode.root_bounds[d].extent_est < pbox[d] ||
                            (cnode.root_bounds[d].extent_est % pbox[d]) != 0)) {
            return false;
        }
    }
    // `cnode` extents are verified exact multiples of `pbox`; use `ShiftInwards` on `cs`'s
    // pure spatial splits so Halide proves constant `MemoryType::Register` allocation bounds
    // even when `cnode` is an internal subgraph cut without explicit buffer `.set_bounds()`.
    if (!cs->stages.empty()) {
        for (SplitDirective &sp : cs->stages[0].splits) {
            if (!sp.is_rvar && sp.tail == TailStrategy::GuardWithIf) {
                sp.tail = TailStrategy::ShiftInwards;
            }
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
    if (pbox_bytes == 0 || (pbox_bytes / n_thr) > thread_reg_cap ||
        !place_compute_at(cand, ctx.dag, node.topo_index, cnode.name, block_var,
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

    // Emit both the zero-barrier direct-cache register accumulator (optimal on unified-memory
    // GPUs where inner-K `threadgroup_barrier` overhead exceeds shared-memory reuse) and the
    // cooperatively `GPUShared`-staged variant so `IsoSearch` selects the winner per layer.
    {
        ScheduleTree direct_cand = cand;
        std::set<std::string> direct_mut = mutated;
        for (const std::string &in_name : node.producers) {
            const FuncNode *in_node = ctx.dag.find_node(in_name);
            if (!in_node || in_node->subgraph_id != node.subgraph_id ||
                in_node->consumers.size() != 1 || in_node->stages.size() != 1 ||
                !can_inline_func(*in_node) ||
                (!in_node->has_boundary_clamp_select &&
                 in_node->stages[0].ops.total_alu_ops() > ctx.tuning.tactics.gpu_inline_small_alu_ops)) {
                continue;
            }
            for (const std::string &up_name : in_node->producers) {
                const FuncNode *up_n = ctx.dag.find_node(up_name);
                if (up_n && up_n->subgraph_id == node.subgraph_id &&
                    up_n->consumers.size() == 1 && can_inline_func(*up_n) &&
                    up_n->stages.size() == 1 &&
                    up_n->stages[0].ops.total_alu_ops() <= ctx.tuning.tactics.gpu_inline_small_alu_ops &&
                    place_inline(direct_cand, ctx.dag, up_n->topo_index)) {
                    direct_mut.insert(up_n->name);
                }
            }
            if (place_inline(direct_cand, ctx.dag, in_node->topo_index)) {
                direct_mut.insert(in_node->name);
            }
        }
        add_synthesized_proposal(
            out, "TileReduction:BlockRegisterDirect", node.name, std::move(direct_cand),
            node.subgraph_id, std::move(direct_mut), prio,
            "promoted GPU contraction accumulator to block-level MemoryType::Register (" +
                std::to_string(eff_bx) + "x" + std::to_string(eff_by) + " threads, " +
                std::to_string(cx) + "x" + std::to_string(cy) +
                " register tile, direct cache loads)",
            ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
    }

    stage_gpu_contraction_operands_in_shared(
        ctx, cand, node, ps, pbox, eff_bx, eff_by, shared_budget, mutated);

    add_synthesized_proposal(
        out, "TileReduction:BlockRegisterAccumulator", node.name, std::move(cand),
        node.subgraph_id, std::move(mutated), prio,
        "promoted GPU contraction accumulator to block-level MemoryType::Register (" +
            std::to_string(eff_bx) + "x" + std::to_string(eff_by) + " threads, " +
            std::to_string(cx) + "x" + std::to_string(cy) +
            " register tile) with cooperative GPUShared operand staging",
        ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
    return true;
}

void propose_block_register_accumulator(const TacticContext &ctx,
                                        const ScheduleTree &base_tree,
                                        std::vector<Proposal> &out) {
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
        if ((ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) ||
            node.is_output || is_extern_func(node) || node.stages.size() < 2 ||
            node.consumers.size() != 1 || node.root_bounds.size() < 2) {
            continue;
        }
        const bool is_contraction = any_stage(node, [](const StageAnalysis &sa) {
            return sa.algebra.contraction.has_value() && !sa.rvars.empty();
        });
        const FuncScheduleSpec *orig = base_tree.find_func(node.name);
        if (!is_contraction || !is_spatially_thread_private(ctx.dag, node) ||
            !orig || orig->memory_type == MemoryType::Register || orig->memory_type == MemoryType::Tile ||
            orig->has_lock(ScheduleLock::Placement) || orig->has_lock(ScheduleLock::Storage) ||
            orig->has_lock(ScheduleLock::Stages)) {
            continue;
        }
        std::vector<int> epilogue_hops;
        const FuncNode *cnode = find_contraction_epilogue_root(
            ctx.dag, base_tree, node, ctx.tuning.func_graph.max_contraction_epilogue_hops, &epilogue_hops);
        if (!cnode || (cnode->is_output &&
                       (!cnode->root_bounds[0].is_constant || !cnode->root_bounds[1].is_constant))) {
            continue;
        }
        const std::vector<std::string> p_args = get_pure_storage_args(node);
        if (p_args.size() != node.root_bounds.size()) {
            continue;
        }

        const int max_rdim = (std::max)(2, gtune.max_register_tile_dim);
        const int reg_cap = max_live_ssa_unroll(
            node, 1, hw, /*is_gpu=*/true, gtune.register_accum_utilization_cap);
        const int elem_bytes = (std::max)(1, node.bytes_per_point);
        const int reg_budget_acc = static_cast<int>(thread_reg_cap / static_cast<uint64_t>(elem_bytes));
        const auto shapes = synthesize_gpu_register_tiles(
            max_rdim, (std::max)(4, (std::max)(reg_cap * 2, reg_budget_acc)), /*max_results=*/4);

        if (node.root_bounds.size() >= 3 && node.preferred_reuse_lane_dim >= 0 &&
            gtune.enable_reuse_matrix_axis) {
            try_emit_block_register_config(ctx, base_tree, node, *cnode, epilogue_hops, p_args,
                                           thread_reg_cap, shared_budget, prio, warp, 8, 2, 2, true, 0, out);
            try_emit_block_register_config(ctx, base_tree, node, *cnode, epilogue_hops, p_args,
                                           thread_reg_cap, shared_budget, prio, warp, 8, 4, 2, true, 0, out);
            try_emit_block_register_config(ctx, base_tree, node, *cnode, epilogue_hops, p_args,
                                           thread_reg_cap, shared_budget, prio, warp, 4, 2, 2, true, 0, out);
            try_emit_block_register_config(ctx, base_tree, node, *cnode, epilogue_hops, p_args,
                                           thread_reg_cap, shared_budget, prio, warp, 4, 2, 1, true, 0, out);
        }
        const int bx = (std::min)(warp, 16);
        const int by = (std::max)(4, (std::min)(8, ctx.hw_model.caps.max_gpu_workgroup_threads / bx));
        const int base_rchunk = (std::max)(4, gtune.rvar_stage_chunk_size);
        for (const GpuRegisterTileShape &rt : shapes) {
            try_emit_block_register_config(ctx, base_tree, node, *cnode, epilogue_hops, p_args,
                                           thread_reg_cap, shared_budget, prio, bx, by, rt.cx, rt.cy, false,
                                           base_rchunk, out);
            if (rt.cx * rt.cy >= 16 && rt.cx * rt.cy <= 32) {
                try_emit_block_register_config(ctx, base_tree, node, *cnode, epilogue_hops, p_args,
                                               thread_reg_cap, shared_budget, prio, bx, by, rt.cx, rt.cy, false,
                                               base_rchunk * 2, out);
            }
        }
    }
}

}  // namespace

void make_parallelize_reduction_proposals(const TacticContext &ctx,
                                          const ScheduleTree &base_tree,
                                          std::vector<Proposal> &out) {
    propose_scatter_privatization(ctx, base_tree, out);
    propose_rfactor_reduction(ctx, base_tree, out);
    propose_atomic_reduction(ctx, base_tree, out);
    propose_warp_lane_scatter(ctx, base_tree, out);
}

void make_tile_reduction_proposals(const TacticContext &ctx,
                                   const ScheduleTree &base_tree,
                                   std::vector<Proposal> &out) {
    for (const FuncNode &node : ctx.dag.nodes) {
        if ((ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) ||
            is_extern_func(node)) {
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
                           ((sa.pure_dims.size() == 2 && sa.rvars.size() == 1) ||
                            (ctx.hw_model.caps.is_gpu && sa.pure_dims.size() == 3 && !sa.rvars.empty()))) {
                    propose_matrix_tile_move(ctx, base_tree, node, sa, *unit, out);
                }
            }
        }
    }
    propose_accumulator_blocking(ctx, base_tree, out);
    propose_rvar_chunking(ctx, base_tree, out);
    propose_block_register_accumulator(ctx, base_tree, out);
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
