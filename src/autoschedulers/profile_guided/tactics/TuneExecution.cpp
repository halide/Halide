#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "schedule/State.h"

#include <algorithm>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

void propose_never_partition_and_prefetch_moves(const TacticalContext &ctx,
                                                const ScheduleTree &base_tree,
                                                const FuncNode &node,
                                                std::vector<ScheduleMove> &out) {
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (!orig || orig->placement == PlacementKind::ComputeInline || orig->stages.empty()) {
        return;
    }
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    if (!orig->never_partition_all && !orig->has_lock(ScheduleLock::Stages)) {
        bool has_clamp_or_stencil = node.has_boundary_clamp_select || node.pyramid_octave >= 1;
        for (const EdgeFootprint &ef : node.incoming_edges) {
            if (!ef.is_pointwise || ef.is_downsample || ef.is_upsample) {
                has_clamp_or_stencil = true;
                break;
            }
        }
        if (has_clamp_or_stencil) {
            ScheduleTree cand = base_tree;
            if (set_func_never_partition(cand, node.topo_index, true)) {
                emit_local_move(out, "TuneExecution:NeverPartition", node.name, std::move(cand),
                                node.subgraph_id, {node.name}, prio,
                                "disabled boundary loop partitioning (never_partition_all) to shrink code size",
                                ScheduleLock::Stages);
            }
        }
    }

    if (!ctx.hw_model.caps.is_gpu && orig->placement == PlacementKind::ComputeRoot &&
        !orig->has_lock(ScheduleLock::Stages) && orig->stages[0].prefetches.empty()) {
        SimulatedStage sim = simulate_stage_loops(node, ctx.trace, orig->stages[0]);
        std::string scan_var;
        if (sim.valid && sim.inner_to_outer.size() >= 2) {
            for (const SimulatedLoop &sl : sim.inner_to_outer) {
                if (!sl.is_rvar && sl.annotation == LoopAnnotation::Serial && sl.total_extent_est >= 4) {
                    scan_var = sl.var;
                    break;
                }
            }
        }
        const uint64_t l1_bytes = ctx.hw_model.memory.effective_budget(
            MemoryTierId::L1D,
            ctx.hw_model.raw_profile.cache_hierarchy.l1d_bytes_per_core > 0 ?
                ctx.hw_model.raw_profile.cache_hierarchy.l1d_bytes_per_core :
                32768ULL);
        if (!scan_var.empty()) {
            for (const std::string &pname : node.producers) {
                const FuncNode *pn = ctx.dag.find_node(pname);
                const FuncScheduleSpec *ps = pn ? base_tree.find_func(pn->name) : nullptr;
                if (!pn || !ps || is_extern_func(*pn) || ps->placement != PlacementKind::ComputeRoot ||
                    static_cast<uint64_t>((std::max)(int64_t{0}, pn->estimated_root_bytes)) < l1_bytes) {
                    continue;
                }
                ScheduleTree cand = base_tree;
                if (add_stage_prefetch(cand, node.topo_index, orig->stages[0].stage_index,
                                       PrefetchSpec{pn->name, scan_var, scan_var, 2})) {
                    emit_local_move(out, "TuneExecution:InjectPrefetch", node.name, std::move(cand),
                                    node.subgraph_id, {node.name}, prio,
                                    "injected CPU prefetch of " + pn->name + " along " + scan_var +
                                        " to hide memory latency",
                                    ScheduleLock::Stages);
                }
                break;
            }
        }
    }
}

void propose_specialize_guards(const TacticalContext &ctx,
                               const ScheduleTree &base_tree,
                               std::vector<ScheduleMove> &out) {
    ScheduleTree guarded = base_tree;
    if (!synthesize_guards(guarded, ctx.dag, ctx.tuning.grammar)) {
        return;
    }
    std::set<std::string> g_mut;
    int g_sg = 0;
    std::string first_fn;
    for (size_t i = 0; i < ctx.dag.nodes.size() && i < guarded.funcs.size(); ++i) {
        if (guarded.funcs[i].param_guards.size() != base_tree.funcs[i].param_guards.size()) {
            g_mut.insert(ctx.dag.nodes[i].name);
            g_sg = ctx.dag.nodes[i].subgraph_id;
            if (first_fn.empty()) {
                first_fn = ctx.dag.nodes[i].name;
            }
        }
    }
    if (!g_mut.empty()) {
        emit_move(out, "TuneExecution:SpecializeGuards", first_fn, std::move(guarded), g_sg,
                  std::move(g_mut), ctx.tuning.tactics.guard_synthesis_priority,
                  "attached fast-path .specialize() guards for expected runtime extents and strides",
                  ScheduleLock::Stages);
    }
}

class TuneExecutionTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "TuneExecution";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::CegarPhase |
               TacticTrigger::ComputeBound | TacticTrigger::MemoryBound | TacticTrigger::LaunchBound;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        const double prio = ctx.tuning.tactics.local_rewrite_priority;
        if (ctx.wants_seed() && ctx.hw_model.caps.supports_cuda_max_registers &&
            !ctx.tuning.grammar.gpu_max_registers_candidates.empty()) {
            // In Seed mode, emit a single occupancy-raising `gpu_max_registers` cap (64) on
            // high-register-pressure GPU root kernels (coarsened/unrolled or heavy ALU) so
            // occupancy tradeoffs are screened without waiting for Phase 4 CEGAR.
            const int seed_cap = ctx.tuning.grammar.gpu_max_registers_candidates[0];
            int emitted = 0;
            for (const FuncNode &node : ctx.dag.nodes) {
                if (emitted >= 2) {
                    break;
                }
                if (ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) {
                    continue;
                }
                if (is_extern_func(node) || node.stages.empty()) {
                    continue;
                }
                const FuncScheduleSpec *spec = base_tree.find_func(node.name);
                if (!spec || spec->placement != PlacementKind::ComputeRoot ||
                    spec->has_lock(ScheduleLock::Storage) || spec->gpu_max_registers == seed_cap) {
                    continue;
                }
                const bool high_reg_pressure =
                    spec->unroll_factor >= 4 || total_node_alu_ops(node) >= 24 ||
                    any_stage(node, [](const StageAnalysis &sa) {
                        return sa.algebra.contraction.has_value();
                    });
                if (!high_reg_pressure) {
                    continue;
                }
                ScheduleTree reg_cand = base_tree;
                if (bind_execution_unit(
                        reg_cand, node.topo_index, 0, {}, {},
                        {TargetDirective{TargetDirectiveKind::CUDAMaxRegisters, "", seed_cap}})) {
                    emit_local_move(out, "TuneExecution:MaxRegisters", node.name, std::move(reg_cand),
                                    node.subgraph_id, {node.name}, prio,
                                    "capped CUDA registers per thread to " + std::to_string(seed_cap) +
                                        " on high-register-pressure root kernel to raise SM occupancy",
                                    ScheduleLock::Storage);
                    ++emitted;
                }
            }
        }
        if (!ctx.wants_cegar()) {
            return;
        }
        propose_specialize_guards(ctx, base_tree, out);
        const std::vector<int> b_indices = resolve_cegar_bottlenecks(ctx);
        for (size_t bi = 0; bi < b_indices.size(); ++bi) {
            const int b_idx = b_indices[bi];
            if (b_idx < 0 || b_idx >= static_cast<int>(ctx.dag.nodes.size())) {
                continue;
            }
            const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(b_idx)];
            propose_never_partition_and_prefetch_moves(ctx, base_tree, node, out);

            if (bi == 0 && ctx.hw_model.caps.supports_cuda_max_registers &&
                !ctx.tuning.grammar.gpu_max_registers_candidates.empty()) {
                const FuncScheduleSpec *cur_spec = base_tree.find_func(node.name);
                int root_k_idx = node.topo_index;
                if (cur_spec != nullptr && cur_spec->placement != PlacementKind::ComputeRoot &&
                    !cur_spec->compute_at_func.empty()) {
                    if (const FuncNode *rn = ctx.dag.find_node(cur_spec->compute_at_func)) {
                        root_k_idx = rn->topo_index;
                    }
                }
                if (root_k_idx >= 0 && root_k_idx < static_cast<int>(base_tree.funcs.size()) &&
                    base_tree.funcs[root_k_idx].placement == PlacementKind::ComputeRoot &&
                    !base_tree.funcs[root_k_idx].has_lock(ScheduleLock::Storage)) {
                    for (int cap : ctx.tuning.grammar.gpu_max_registers_candidates) {
                        if (cap <= 0 || base_tree.funcs[root_k_idx].gpu_max_registers == cap) {
                            continue;
                        }
                        ScheduleTree reg_cand = base_tree;
                        if (bind_execution_unit(
                                reg_cand, root_k_idx, 0, {}, {},
                                {TargetDirective{TargetDirectiveKind::CUDAMaxRegisters, "", cap}})) {
                            emit_local_move(out, "TuneExecution:MaxRegisters", ctx.dag.nodes[root_k_idx].name,
                                            std::move(reg_cand), ctx.dag.nodes[root_k_idx].subgraph_id,
                                            {ctx.dag.nodes[root_k_idx].name}, prio,
                                            "capped CUDA registers per thread to " + std::to_string(cap) +
                                                " to raise SM occupancy",
                                            ScheduleLock::Storage);
                        }
                    }
                }
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_tune_execution_tactic() {
    return std::make_unique<TuneExecutionTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
