#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "schedule/State.h"
#include "synthesis/Storage.h"
#include "util/Format.h"

#include <algorithm>
#include <map>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Stages `RVar`-bound producers (or raw input wrappers) inside an update stage's outer `RVar`
// loop (`Stack`/`Auto` on CPU, `GPUShared` on GPU) using `ScheduleState` loop footprints and
// `MemoryHierarchy` capacity budgets.
class RVarSliceStagingTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "RVarSliceStaging";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::GroupMerge | TacticTrigger::MemoryBound;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        const bool is_gpu = ctx.hw_model.caps.is_gpu;
        const uint64_t stack_budget = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
        const uint64_t l2_budget = tier_budget_bytes(ctx, MemoryTierId::L2);
        const uint64_t shared_budget = tier_budget_bytes(ctx, MemoryTierId::GPUShared);
        const uint64_t tier_budget = is_gpu ? shared_budget : l2_budget;
        const double prio = ctx.tuning.tactics.local_rewrite_priority;

        int emitted = 0;
        for (const FuncNode &pnode : ctx.dag.nodes) {
            if (emitted >= ctx.tuning.tactics.rvar_slice_max_producers) {
                break;
            }
            if (pnode.is_output || is_extern_func(pnode) || pnode.consumers.empty()) {
                continue;
            }
            const FuncScheduleSpec *pspec = base_tree.find_func(pnode.name);
            if (!pspec || pspec->has_lock(ScheduleLock::Placement)) {
                continue;
            }
            const bool is_raw_wrapper = pnode.is_wrapper && pnode.producers.empty();
            if (!is_raw_wrapper && pspec->placement == PlacementKind::ComputeInline) {
                continue;
            }
            if (is_raw_wrapper && has_staging(*pspec, StagingKind::WrapEdge)) {
                continue;
            }

            // Follow through inlined intermediates (e.g. `sum_2 -> blur_d -> w -> nlm_sum`)
            // to find a single realized consumer stage.
            const auto read_sites = collect_effective_read_sites(ctx.dag, base_tree, pnode.topo_index);
            int target_cidx = -1;
            int target_stage = -1;
            for (const auto &[c_idx, c_st] : read_sites) {
                if (target_cidx < 0) {
                    target_cidx = c_idx;
                } else if (target_cidx != c_idx) {
                    target_cidx = -1;
                    break;
                }
                if (c_st >= 1 && target_stage < 0) {
                    target_stage = c_st;
                }
            }
            if (target_cidx < 0 || static_cast<size_t>(target_cidx) >= ctx.dag.nodes.size()) {
                continue;
            }
            const FuncNode *cnode = &ctx.dag.nodes[static_cast<size_t>(target_cidx)];
            const FuncScheduleSpec *cspec = base_tree.find_func(cnode->name);
            if (!cspec || cspec->placement == PlacementKind::ComputeInline) {
                continue;
            }

            // Confirm an update stage on `cnode` has an RVar indexing `pnode` (directly or
            // transitively through inlined helpers).
            bool direct_rvar_edge = false;
            for (const EdgeFootprint &ef : cnode->incoming_edges) {
                if (ef.producer_name == pnode.name && ef.consumer_stage >= 1 &&
                    ef.binds_rvar_to_pure_dim) {
                    target_stage = ef.consumer_stage;
                    direct_rvar_edge = true;
                    break;
                }
            }
            if (target_stage < 1) {
                continue;
            }
            if (!direct_rvar_edge) {
                // Only accept indirect edges when `cnode`'s update stage actually reduces over an RVar
                // that shrinks `pnode`'s footprint.
                const StageAnalysis *csa = find_stage_analysis(*cnode, target_stage);
                if (!csa || csa->rvars.empty()) {
                    continue;
                }
            }
            const StageScheduleSpec *cst = find_stage_spec(*cspec, target_stage);
            if (cst == nullptr) {
                continue;
            }
            const SimulatedStage sim = simulate_stage_loops(*cnode, ctx.trace, *cst);
            if (!sim.valid) {
                continue;
            }

            // Pick the outermost serial RVar loop (outside GPUThread/Vectorize so barriers/SIMD stay legal).
            std::string rvar_loop;
            for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
                const SimulatedLoop &sl = sim.inner_to_outer[static_cast<size_t>(k)];
                if (sl.is_rvar && sl.annotation == LoopAnnotation::Serial) {
                    rvar_loop = sl.var;
                    break;
                }
            }
            if (rvar_loop.empty()) {
                continue;
            }
            if (!is_raw_wrapper && pspec->placement == PlacementKind::ComputeAt &&
                pspec->compute_at_func == cnode->name && pspec->compute_at_var == rvar_loop) {
                continue;
            }

            const auto lfp = compute_loop_footprint(*cnode, ctx.trace, *cst, rvar_loop);
            if (!lfp.has_value()) {
                continue;
            }
            // When `cnode` itself is nested (`ComputeAt` with `bound_extents`, e.g. block-register
            // `pw_conv` inside `output.pg_bx`), clamp `c_box` to its active tile extents so the
            // producer slice size reflects the per-block tile rather than the full image.
            std::vector<int64_t> c_box = lfp->pure_box;
            if (cspec->placement == PlacementKind::ComputeAt && !cspec->bound_extents.empty()) {
                for (size_t d = 0; d < cnode->root_bounds.size() && d < c_box.size(); ++d) {
                    for (const BoundExtentSpec &be : cspec->bound_extents) {
                        if (be.dim_var == cnode->root_bounds[d].var && be.extent >= 1) {
                            c_box[d] = (std::min)(c_box[d], static_cast<int64_t>(be.extent));
                            break;
                        }
                    }
                }
            }
            const std::vector<int64_t> pbox = compute_exact_producer_box_extents(
                ctx.dag, pnode, *cnode, c_box, &lfp->rvar_slices);
            const uint64_t slice_bytes = compute_box_bytes(pnode, pbox);
            if (slice_bytes == 0 || slice_bytes > tier_budget) {
                continue;
            }
            if (!direct_rvar_edge) {
                const uint64_t full_bytes = compute_box_bytes(
                    pnode, compute_exact_producer_box_extents(ctx.dag, pnode, *cnode, c_box));
                if (slice_bytes >= full_bytes) {
                    continue;
                }
            }

            const MemoryType mem = is_gpu ?
                                       MemoryType::GPUShared :
                                       (slice_bytes <= stack_budget ? MemoryType::Stack : MemoryType::Auto);
            ScheduleTree cand = base_tree;
            if (is_raw_wrapper) {
                if (!is_gpu && slice_bytes > stack_budget) {
                    continue;
                }
                StagingSpec wrap;
                wrap.kind = StagingKind::WrapEdge;
                wrap.consumer_funcs = {cnode->name};
                wrap.anchor_func = cnode->name;
                wrap.compute_at_var = rvar_loop;
                wrap.memory_type = mem;
                wrap.vec_lanes = is_gpu ? 1 : natural_vector_lanes(pnode, ctx.hw_model.raw_profile);
                if (is_gpu) {
                    GPUCandidateConfig fb;
                    fb.bx = ctx.tuning.tactics.shared_merge_block_x;
                    fb.by = ctx.tuning.tactics.shared_merge_block_y;
                    const auto [hbx, hby] = extract_effective_gpu_threads(*cspec, fb);
                    const int64_t e0 = !pbox.empty() ? pbox[0] : 1;
                    adapt_gpu_shared_in_threads(
                        pnode, ctx.target, ctx.hw_model.raw_profile, e0, hbx, hby,
                        wrap.bx, wrap.by, wrap.vec_lanes);
                    wrap.align_modulus = compute_coprime_stride_modulus(
                        pnode, pbox, /*is_gpu_shared=*/true, wrap.vec_lanes,
                        ctx.hw_model.raw_profile, ctx.tuning.grammar);
                    if (ctx.tuning.grammar.enable_gpu_shared_async &&
                        !ctx.hw_model.caps.async_copy_units.empty()) {
                        GPUCandidateConfig ag;
                        ag.use_async_shared_copy = true;
                        try_upgrade_to_gpu_shared_async(
                            pnode, *cnode, pspec->placement, pbox, ctx.target, ag,
                            ctx.tuning.grammar, wrap);
                    }
                } else {
                    wrap.bx = ctx.tuning.tactics.shared_merge_block_x;
                    wrap.by = ctx.tuning.tactics.shared_merge_block_y;
                }
                wrap.est_bytes = slice_bytes;
                const bool is_async = (wrap.memory_type == MemoryType::GPUSharedAsync);
                if (wrap_stage_edge(cand, ctx.dag, pnode.topo_index, std::move(wrap))) {
                    emit_move(out, std::string(name()), pnode.name, std::move(cand),
                              cnode->subgraph_id, {pnode.name, cnode->name}, prio,
                              "staged " + format_bytes(static_cast<double>(slice_bytes)) +
                                  " RVar input panel in " +
                                  (is_async ? std::string("GPUSharedAsync") :
                                   is_gpu   ? std::string("GPUShared") :
                                              std::string("Stack")) +
                                  " at " + cnode->name + "." + rvar_loop,
                              ScheduleLock::Placement | ScheduleLock::Storage);
                    ++emitted;
                }
            } else if (attach_compute_at(cand, ctx.dag, pnode.topo_index, cnode->name, rvar_loop,
                                         mem, /*hoist_storage=*/false)) {
                FuncScheduleSpec *fs = cand.find_func(pnode.name);
                if (fs != nullptr) {
                    fs->bound_extents.clear();
                    const std::vector<std::string> p_args = get_pure_storage_args(pnode);
                    for (size_t d = 0; d < p_args.size() && d < pbox.size() && d < pnode.root_bounds.size(); ++d) {
                        if (pbox[d] >= 1 && pbox[d] < pnode.root_bounds[d].extent_est &&
                            pbox[d] <= ctx.tuning.tactics.rvar_slice_max_bound_extent) {
                            fs->bound_extents.push_back(BoundExtentSpec{p_args[d], static_cast<int>(pbox[d])});
                        }
                    }
                    if (is_gpu) {
                        retile_attached_gpu_shared(*fs, pnode, ctx, pbox, cspec);
                    } else {
                        retile_attached(*fs, pnode, ctx, DominanceLatticeLevel::OuterTileComputeAt);
                    }
                }
                emit_move(out, std::string(name()), pnode.name, std::move(cand),
                          cnode->subgraph_id, {pnode.name, cnode->name}, prio,
                          "fused RVar-bound producer (" + format_bytes(static_cast<double>(slice_bytes)) +
                              " slice) at " + cnode->name + "." + rvar_loop + " in " +
                              (is_gpu ? std::string("GPUShared") : std::string("Stack")),
                          ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
                ++emitted;
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_rvar_slice_staging_tactic() {
    return std::make_unique<RVarSliceStagingTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
