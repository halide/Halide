#include "proposals/EnvelopeProposals.h"

#include "analysis/Dataflow.h"
#include "estimates/Estimates.h"
#include "proposals/Builders.h"
#include "schedule/Guards.h"
#include "schedule/Simulation.h"
#include "tactics/TacticSupport.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

constexpr uint32_t kEnvelopeTriggers =
    TacticTrigger::Seed | TacticTrigger::CegarPhase | TacticTrigger::ComputeBound |
    TacticTrigger::MemoryBound | TacticTrigger::LaunchBound;

bool has_boundary_or_stencil_input(const FuncNode &node) {
    if (node.has_boundary_clamp_select || node.pyramid_octave >= 1) {
        return true;
    }
    for (const EdgeFootprint &ef : node.incoming_edges) {
        if (!ef.is_pointwise || ef.is_downsample || ef.is_upsample) {
            return true;
        }
    }
    return false;
}

std::string find_cpu_prefetch_scan_var(const FuncNode &node,
                                       const TraceReport *trace,
                                       const StageScheduleSpec &st0) {
    const SimulatedStage sim = simulate_stage_loops(node, trace, st0);
    if (!sim.valid || sim.inner_to_outer.size() < 2) {
        return {};
    }
    for (const SimulatedLoop &sl : sim.inner_to_outer) {
        if (!sl.is_rvar && sl.annotation == LoopAnnotation::Serial && sl.total_extent_est >= 4) {
            return sl.var;
        }
    }
    return {};
}

void decide_seed_max_registers(const DecisionCursor &cursor) {
    const TacticContext &ctx = cursor.ctx;
    if (!ctx.hw_model.caps.supports_cuda_max_registers ||
        ctx.tuning.grammar.gpu_max_registers_candidates.empty()) {
        return;
    }
    const int seed_cap = ctx.tuning.grammar.gpu_max_registers_candidates[0];
    int emitted = 0;
    for (const FuncNode &node : ctx.dag.nodes) {
        if (emitted >= 2) {
            break;
        }
        if ((ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) ||
            is_extern_func(node) || node.stages.empty()) {
            continue;
        }
        const FuncScheduleSpec *spec = cursor.base.find_func(node.name);
        if (!spec || spec->placement != PlacementKind::ComputeRoot || spec->max_registers() == seed_cap) {
            continue;
        }
        if (spec->has_lock(ScheduleLock::Storage)) {
            cursor.skip("TuneExecution:MaxRegisters", node.topo_index,
                        "root CUDA kernel has locked storage directives");
            continue;
        }
        const bool high_reg_pressure =
            spec->unroll_factor >= 4 || total_node_alu_ops(node) >= 24 ||
            any_stage(node, [](const StageAnalysis &sa) { return sa.algebra.contraction.has_value(); });
        if (!high_reg_pressure) {
            continue;
        }
        cursor.emit(
            "TuneExecution:MaxRegisters", node, node.subgraph_id,
            -0.12 * stage_est_ns(ctx, node),
            "capped CUDA registers per thread to " + std::to_string(seed_cap) +
                " on high-register-pressure root kernel to raise SM occupancy",
            {make_func_dir_op(node.topo_index,
                              TargetDirective{TargetDirectiveKind::CUDAMaxRegisters, "", seed_cap})},
            /*clear_compute_with=*/false, ScheduleLock::Storage, {node.name});
        ++emitted;
    }
}

void decide_specialize_guards(const DecisionCursor &cursor) {
    const TacticContext &ctx = cursor.ctx;
    ScheduleTree guarded = cursor.base;
    synthesize_fast_path_guards(guarded, ctx.dag, ctx.tuning.grammar);

    std::vector<EditOp> edits;
    std::set<std::string> mutated;
    const FuncNode *first_node = nullptr;
    for (size_t i = 0; i < ctx.dag.nodes.size() && i < guarded.funcs.size(); ++i) {
        if (guarded.funcs[i].param_guards.size() == cursor.base.funcs[i].param_guards.size()) {
            continue;
        }
        edits.push_back(SpecializeFuncOp{static_cast<int>(i), {}, guarded.funcs[i].param_guards, {}, true});
        mutated.insert(ctx.dag.nodes[i].name);
        if (first_node == nullptr) {
            first_node = &ctx.dag.nodes[i];
        }
    }
    if (first_node != nullptr && !edits.empty()) {
        const double total_ns =
            (ctx.estimate != nullptr && ctx.estimate->total_est_ns > 0.0) ?
                ctx.estimate->total_est_ns :
                stage_est_ns(ctx, *first_node);
        cursor.emit("TuneExecution:SpecializeGuards", *first_node, first_node->subgraph_id,
                    -0.06 * total_ns,
                    "attached fast-path .specialize() guards for expected runtime extents and strides",
                    std::move(edits), /*clear_compute_with=*/false, ScheduleLock::Stages,
                    std::move(mutated));
    }
}

void decide_polymorphic_envelope(const DecisionCursor &cursor) {
    const TacticContext &ctx = cursor.ctx;
    if (!ctx.tuning.grammar.enable_polymorphic_envelopes || ctx.hw_model.caps.is_gpu) {
        return;
    }

    ScheduleTree fast_only = cursor.base;
    synthesize_fast_path_guards(fast_only, ctx.dag, ctx.tuning.grammar);

    ScheduleTree enveloped = cursor.base;
    synthesize_polymorphic_envelope(enveloped, ctx.dag, ctx.target, ctx.hw_model, ctx.tuning);
    if (ctx.dag.subgraphs.size() > 3) {
        // `Legalize` suppresses stage specializations on graphs with > 3 subgraphs during search;
        // keep only symbolic `WorkGatedParallel` split edits here and defer specializations to Phase 4b.
        for (size_t i = 0; i < enveloped.funcs.size() && i < cursor.base.funcs.size(); ++i) {
            enveloped.funcs[i].specializations.clear();
            enveloped.funcs[i].param_guards.clear();
            enveloped.funcs[i].stage_specializations.clear();
            for (size_t s = 0;
                 s < enveloped.funcs[i].stages.size() && s < cursor.base.funcs[i].stages.size();
                 ++s) {
                auto &dst_splits = enveloped.funcs[i].stages[s].splits;
                const auto &src_splits = cursor.base.funcs[i].stages[s].splits;
                for (size_t k = 0; k < dst_splits.size() && k < src_splits.size(); ++k) {
                    if (dst_splits[k].symbolic_kind == SymbolicSplitKind::Constant) {
                        dst_splits[k].tail = src_splits[k].tail;
                    }
                }
            }
        }
    }

    const uint64_t env_hash = enveloped.structural_hash();
    if (env_hash == cursor.base.structural_hash() || env_hash == fast_only.structural_hash()) {
        return;
    }

    std::vector<EditOp> edits;
    std::set<std::string> mutated;
    const FuncNode *first_node = nullptr;
    for (size_t i = 0; i < ctx.dag.nodes.size() && i < enveloped.funcs.size(); ++i) {
        const FuncScheduleSpec &orig_fs = cursor.base.funcs[i];
        const FuncScheduleSpec &env_fs = enveloped.funcs[i];
        if (orig_fs.has_lock(ScheduleLock::Stages)) {
            continue;
        }
        bool func_changed = false;
        if (!env_fs.stages.empty() && !orig_fs.stages.empty()) {
            ScheduleTree t_a, t_b;
            t_a.funcs.push_back(orig_fs);
            t_b.funcs.push_back(orig_fs);
            t_b.funcs[0].stages = env_fs.stages;
            if (t_a.structural_hash() != t_b.structural_hash()) {
                edits.push_back(SetStagePlanOp{static_cast<int>(i), env_fs.stages[0]});
                func_changed = true;
            }
        }
        const bool specs_differ =
            env_fs.stage_specializations.size() != orig_fs.stage_specializations.size() ||
            env_fs.param_guards.size() != orig_fs.param_guards.size() ||
            env_fs.specializations.size() != orig_fs.specializations.size();
        if (specs_differ || !env_fs.stage_specializations.empty()) {
            edits.push_back(SpecializeFuncOp{static_cast<int>(i), {}, {}, {}, true});
            if (!env_fs.specializations.empty() || !env_fs.param_guards.empty() ||
                !env_fs.stage_specializations.empty()) {
                edits.push_back(SpecializeFuncOp{static_cast<int>(i),
                                                 env_fs.specializations,
                                                 env_fs.param_guards,
                                                 env_fs.stage_specializations,
                                                 true});
            }
            func_changed = true;
        }
        if (func_changed) {
            mutated.insert(ctx.dag.nodes[i].name);
            if (first_node == nullptr) {
                first_node = &ctx.dag.nodes[i];
            }
        }
    }

    if (first_node != nullptr && !edits.empty()) {
        const double total_ns =
            (ctx.estimate != nullptr && ctx.estimate->total_est_ns > 0.0) ?
                ctx.estimate->total_est_ns :
                stage_est_ns(ctx, *first_node);
        cursor.emit("TuneExecution:PolymorphicEnvelope", *first_node, first_node->subgraph_id,
                    -0.07 * total_ns,
                    "synthesized polymorphic envelope with work-gated parallelism and layout/tail fast paths",
                    std::move(edits), /*clear_compute_with=*/false, ScheduleLock::Stages,
                    std::move(mutated));
    }
}

void decide_cegar_bottleneck_envelope(const DecisionCursor &cursor,
                                      const FuncNode &node,
                                      bool is_primary_bottleneck) {
    const TacticContext &ctx = cursor.ctx;
    const FuncScheduleSpec *orig = cursor.base.find_func(node.name);
    if (orig != nullptr && orig->placement != PlacementKind::ComputeInline && !orig->stages.empty()) {
        if (!orig->never_partition_all && !orig->has_lock(ScheduleLock::Stages) &&
            has_boundary_or_stencil_input(node)) {
            cursor.emit(
                "TuneExecution:NeverPartition", node, node.subgraph_id,
                -0.04 * stage_est_ns(ctx, node),
                "disabled boundary loop partitioning (never_partition_all) to shrink code size",
                {SetNeverPartitionOp{node.topo_index, true}}, /*clear_compute_with=*/false,
                ScheduleLock::Stages, {node.name});
        }

        if (!ctx.hw_model.caps.is_gpu && orig->placement == PlacementKind::ComputeRoot &&
            !orig->has_lock(ScheduleLock::Stages) && orig->stages[0].prefetches.empty()) {
            const std::string scan_var = find_cpu_prefetch_scan_var(node, ctx.trace, orig->stages[0]);
            if (!scan_var.empty()) {
                const uint64_t l1_bytes = tier_budget_bytes(ctx, MemoryTierId::L1D);
                const int offset = (std::max)(1, ctx.tuning.grammar.cpu_prefetch_offset);
                for (const std::string &pname : node.producers) {
                    const FuncNode *pn = ctx.dag.find_node(pname);
                    const FuncScheduleSpec *ps = pn ? cursor.base.find_func(pn->name) : nullptr;
                    const uint64_t prod_bytes =
                        pn ? static_cast<uint64_t>((std::max)(int64_t{0}, pn->estimated_root_bytes)) : 0;
                    if (!pn || !ps || is_extern_func(*pn) || ps->placement != PlacementKind::ComputeRoot ||
                        prod_bytes < l1_bytes) {
                        continue;
                    }
                    cursor.emit(
                        "TuneExecution:InjectPrefetch", node, node.subgraph_id,
                        -0.08 * stage_est_ns(ctx, node),
                        "injected CPU prefetch of " + pn->name + " along " + scan_var +
                            " to hide memory latency",
                        {AddPrefetchOp{node.topo_index, orig->stages[0].stage_index,
                                       PrefetchSpec{pn->name, scan_var, scan_var, offset}}},
                        /*clear_compute_with=*/false, ScheduleLock::Stages, {node.name});
                    break;
                }
            }
        }
    }

    if (!is_primary_bottleneck || !ctx.hw_model.caps.supports_cuda_max_registers ||
        ctx.tuning.grammar.gpu_max_registers_candidates.empty()) {
        return;
    }
    int root_k_idx = node.topo_index;
    if (orig != nullptr && orig->placement != PlacementKind::ComputeRoot &&
        !orig->compute_at_func.empty()) {
        if (const FuncNode *rn = ctx.dag.find_node(orig->compute_at_func)) {
            root_k_idx = rn->topo_index;
        }
    }
    if (root_k_idx < 0 || root_k_idx >= static_cast<int>(cursor.base.funcs.size()) ||
        cursor.base.funcs[root_k_idx].placement != PlacementKind::ComputeRoot ||
        cursor.base.funcs[root_k_idx].has_lock(ScheduleLock::Storage)) {
        return;
    }
    const FuncNode &root_node = ctx.dag.nodes[static_cast<size_t>(root_k_idx)];
    const double base_delta = -0.10 * stage_est_ns(ctx, root_node);
    for (int cap : ctx.tuning.grammar.gpu_max_registers_candidates) {
        if (cap <= 0 || cursor.base.funcs[root_k_idx].max_registers() == cap) {
            continue;
        }
        cursor.emit("TuneExecution:MaxRegisters", root_node, root_node.subgraph_id, base_delta,
                    "capped CUDA registers per thread to " + std::to_string(cap) +
                        " to raise SM occupancy",
                    {make_func_dir_op(root_k_idx,
                                      TargetDirective{TargetDirectiveKind::CUDAMaxRegisters, "", cap})},
                    /*clear_compute_with=*/false, ScheduleLock::Storage, {root_node.name});
    }
}

}  // namespace

void make_envelope_proposals(const TacticContext &ctx,
                             const ScheduleTree &base_tree,
                             std::vector<Proposal> &out) {
    if (!ctx.matches_triggers(kEnvelopeTriggers)) {
        return;
    }
    const DecisionCursor cursor{ctx, base_tree, out, ctx.missed_log, DecisionStage::Envelope};
    if (ctx.wants_seed()) {
        decide_seed_max_registers(cursor);
    }
    if (!ctx.wants_cegar()) {
        return;
    }
    decide_specialize_guards(cursor);
    decide_polymorphic_envelope(cursor);
    const std::vector<int> b_indices = resolve_cegar_bottlenecks(ctx);
    for (size_t bi = 0; bi < b_indices.size(); ++bi) {
        const int b_idx = b_indices[bi];
        if (b_idx >= 0 && b_idx < static_cast<int>(ctx.dag.nodes.size())) {
            decide_cegar_bottleneck_envelope(
                cursor, ctx.dag.nodes[static_cast<size_t>(b_idx)], bi == 0);
        }
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
