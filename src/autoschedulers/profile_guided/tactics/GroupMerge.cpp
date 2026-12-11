#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "analysis/Recompute.h"
#include "schedule/State.h"
#include "util/Format.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// GPUShared budget assumed when the hardware model does not know it.
constexpr uint64_t kDefaultGpuSharedBytes = 24576;

// A merged producer may use at most two thirds of the GPUShared budget.
uint64_t shared_merge_budget(uint64_t shared_bytes) {
    return (shared_bytes * 2) / 3;
}

// Root producers GroupMerge may merge into a consumer group, largest `estimated_root_bytes` first.
std::vector<std::pair<int, int64_t>> rank_root_producers(const FuncGraphInfo &dag, const ScheduleTree &tree) {
    std::vector<std::pair<int, int64_t>> root_prods;
    for (const FuncNode &node : dag.nodes) {
        if (node.is_output || is_extern_func(node)) {
            continue;
        }
        const FuncScheduleSpec *ps = tree.find_func(node.name);
        if (!ps || ps->placement != PlacementKind::ComputeRoot ||
            ps->has_lock(ScheduleLock::Placement)) {
            continue;
        }
        if (any_stage(node, [](const StageAnalysis &sa) {
                return sa.algebra.scan.has_value() && sa.pure_dims.empty();
            })) {
            continue;
        }
        root_prods.emplace_back(node.topo_index,
                                (std::max)(int64_t{1}, node.estimated_root_bytes));
    }
    std::stable_sort(root_prods.begin(), root_prods.end(),
                     [](const auto &a, const auto &b) { return a.second > b.second; });
    return root_prods;
}

// The single group sink hosting every effective reader of `p_idx`, or -1 otherwise.
int single_group_host(const FuncGraphInfo &dag,
                      const ScheduleTree &tree,
                      const std::vector<int> &sink,
                      int p_idx) {
    const auto sites = collect_effective_read_sites(dag, tree, p_idx);
    int single_host = -1;
    for (const auto &[c_idx, _st] : sites) {
        if (c_idx < 0 || c_idx >= static_cast<int>(sink.size()) || sink[static_cast<size_t>(c_idx)] < 0) {
            return -1;
        }
        const int h = sink[static_cast<size_t>(c_idx)];
        if (single_host < 0) {
            single_host = h;
        } else if (single_host != h) {
            return -1;
        }
    }
    return single_host;
}

// DRAM round trip, allocation and launch cost of materializing `bytes` at root.
double root_materialization_ns(const HardwareModel &hw_model, int64_t bytes) {
    return static_cast<double>(bytes) *
               (2.0 / std::max(1.0, hw_model.costs.dram_bw_bytes_per_ns) + hw_model.costs.alloc_ns_per_byte) +
           hw_model.costs.launch_or_barrier_ns;
}

class GroupMergeTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "GroupMerge";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::GroupMerge;
    }

    std::string diagnose_missed(const ExplainContext &ctx, int func_idx) const override {
        if (func_idx < 0 || static_cast<size_t>(func_idx) >= ctx.dag.nodes.size() ||
            static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
            return {};
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(func_idx)];
        const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
        if (ctx.hw_model.caps.is_gpu || node.is_output || spec.placement != PlacementKind::ComputeRoot ||
            node.consumers.size() != 1 || node.stages.size() != 1) {
            return {};
        }
        if (!sparse_gather_diagnostic(ctx, func_idx).empty()) {
            return {};
        }
        const MemoryTierSpec *llc = ctx.hw_model.memory.find_tier(MemoryTierId::SLCOrLLC);
        const double llc_cap = llc != nullptr && llc->capacity_bytes > 0 ?
                                   static_cast<double>(llc->capacity_bytes) :
                                   static_cast<double>(ctx.hw_model.raw_profile.cache_hierarchy.slc_or_l3_bytes);
        const double buffer_bytes = effective_root_buffer_bytes(node, spec);
        if (llc_cap > 0.0 && buffer_bytes > llc_cap) {
            return "single-consumer intermediate larger than the last-level cache; fusing it into " +
                   node.consumers[0] + " would avoid the DRAM round trip.";
        }
        return {};
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        const bool is_gpu = ctx.hw_model.caps.is_gpu;
        const std::vector<int> sink = resolve_group_sinks(ctx.dag, base_tree);

        int merge_prods_tried = 0;
        for (const auto &[p_idx, sink_bytes] : rank_root_producers(ctx.dag, base_tree)) {
            if (merge_prods_tried >= ctx.tuning.tactics.max_merge_producers) {
                break;
            }
            const FuncNode &pnode = ctx.dag.nodes[static_cast<size_t>(p_idx)];
            const double saved_ns = root_materialization_ns(ctx.hw_model, sink_bytes);

            if (total_node_alu_ops(pnode) <= ctx.tuning.grammar.max_inlined_ast_ops * 2) {
                ScheduleTree inl = base_tree;
                if (inline_func(inl, ctx.dag, p_idx)) {
                    emit_move(out, std::string(name()), pnode.name, std::move(inl), pnode.subgraph_id,
                              {pnode.name}, -ctx.tuning.tactics.inline_savings_share * saved_ns,
                              "inlined cheap producer into consumers to avoid " +
                                  format_bytes(static_cast<double>(sink_bytes)) + " root buffer",
                              ScheduleLock::Placement | ScheduleLock::Stages);
                }
            }

            const int single_host = single_group_host(ctx.dag, base_tree, sink, p_idx);
            if (single_host < 0 || single_host == p_idx || !nothing_anchored_to(base_tree, pnode.name)) {
                continue;
            }
            if (any_stage(pnode, [](const StageAnalysis &sa) { return sa.algebra.scatter.has_value(); })) {
                continue;
            }

            const FuncNode &hnode = ctx.dag.nodes[static_cast<size_t>(single_host)];
            std::string outer_var;
            std::string inner_var;
            if (!find_root_host_anchors(hnode, ctx.trace, base_tree, is_gpu, &outer_var, &inner_var)) {
                continue;
            }
            ++merge_prods_tried;

            if (is_gpu) {
                propose_gpu_shared_merge(ctx, base_tree, pnode, hnode, outer_var, saved_ns, out);
            } else {
                propose_cpu_tile_merge(ctx, base_tree, pnode, hnode, outer_var, inner_var, saved_ns, out);
                propose_cpu_sliding_merge(ctx, base_tree, pnode, hnode, outer_var, inner_var, saved_ns, out);
            }
        }
    }

private:
    void propose_gpu_shared_merge(const TacticalContext &ctx,
                                  const ScheduleTree &base_tree,
                                  const FuncNode &pnode,
                                  const FuncNode &hnode,
                                  const std::string &outer_var,
                                  double saved_ns,
                                  std::vector<ScheduleMove> &out) const {
        std::vector<int64_t> cbox(hnode.root_bounds.size(), 1);
        if (!cbox.empty()) {
            cbox[0] = std::min<int64_t>(ctx.tuning.tactics.shared_merge_block_x,
                                        hnode.root_bounds[0].extent_est);
        }
        if (cbox.size() >= 2) {
            cbox[1] = std::min<int64_t>(ctx.tuning.tactics.shared_merge_block_y,
                                        hnode.root_bounds[1].extent_est);
        }
        const std::vector<int64_t> pbox =
            compute_exact_producer_box_extents(ctx.dag, pnode, hnode, cbox);
        const uint64_t sh_bytes = compute_box_bytes(pnode, pbox);
        const uint64_t sh_cap =
            ctx.hw_model.memory.effective_budget(MemoryTierId::GPUShared, kDefaultGpuSharedBytes);
        if (sh_bytes > 0 && sh_bytes <= shared_merge_budget(sh_cap)) {
            ScheduleTree sh_cand = base_tree;
            if (attach_compute_at(sh_cand, ctx.dag, pnode.topo_index, hnode.name, outer_var,
                                  MemoryType::GPUShared, /*hoist=*/false)) {
                retile_attached_gpu_shared(sh_cand.funcs[static_cast<size_t>(pnode.topo_index)], pnode, ctx, pbox);
                emit_move(out, std::string(name()), pnode.name, std::move(sh_cand), hnode.subgraph_id,
                          {pnode.name}, -saved_ns,
                          "staged " + format_bytes(static_cast<double>(sh_bytes)) +
                              " block tile in GPUShared at " + hnode.name + "." + outer_var +
                              " to fuse into consumer kernel",
                          ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
            }
        }
    }

    void propose_cpu_tile_merge(const TacticalContext &ctx,
                                const ScheduleTree &base_tree,
                                const FuncNode &pnode,
                                const FuncNode &hnode,
                                const std::string &outer_var,
                                const std::string &inner_var,
                                double saved_ns,
                                std::vector<ScheduleMove> &out) const {
        ScheduleTree tile_cand = base_tree;
        const std::string &at_v = !inner_var.empty() ? inner_var : outer_var;
        if (attach_compute_at(tile_cand, ctx.dag, pnode.topo_index, hnode.name, at_v,
                              MemoryType::Auto, /*hoist=*/!inner_var.empty())) {
            retile_attached(tile_cand.funcs[static_cast<size_t>(pnode.topo_index)], pnode, ctx,
                            DominanceLatticeLevel::OuterTileComputeAt);
            emit_move(out, std::string(name()), pnode.name, std::move(tile_cand), hnode.subgraph_id,
                      {pnode.name}, -ctx.tuning.tactics.tile_savings_share * saved_ns,
                      "fused per-tile into " + hnode.name + "." + at_v + " to eliminate root round-trip",
                      ScheduleLock::Placement | ScheduleLock::Stages);
        }
    }

    void propose_cpu_sliding_merge(const TacticalContext &ctx,
                                   const ScheduleTree &base_tree,
                                   const FuncNode &pnode,
                                   const FuncNode &hnode,
                                   const std::string &outer_var,
                                   const std::string &inner_var,
                                   double saved_ns,
                                   std::vector<ScheduleMove> &out) const {
        const int64_t span_y = max_outgoing_stencil_span(ctx.dag, pnode, 1);
        const FuncScheduleSpec *hs = base_tree.find_func(hnode.name);
        if (!inner_var.empty() && pnode.root_bounds.size() >= 2 &&
            hnode.root_bounds.size() >= 2 && hs != nullptr && !hs->stages.empty() &&
            span_y >= ctx.tuning.tactics.min_sliding_span_y &&
            span_y <= ctx.tuning.tactics.max_sliding_span_y) {
            const StageLoopMetadata hmd = compute_stage_loop_metadata(hnode, *hs, 0);
            auto root_it = hmd.origin_dim.find(inner_var);
            const auto inner_fp =
                compute_loop_footprint(hnode, ctx.trace, hs->stages[0], inner_var);
            bool can_slide_y =
                !hnode.has_boundary_clamp_select &&
                inner_fp.has_value() &&
                root_it != hmd.origin_dim.end() &&
                root_it->second == hnode.root_bounds[1].var;
            for (const EdgeFootprint &ef : hnode.incoming_edges) {
                if (ef.producer_name == pnode.name &&
                    (ef.is_downsample || !ef.relation.supports_sliding_along(1))) {
                    can_slide_y = false;
                    break;
                }
            }
            if (can_slide_y) {
                const std::vector<int64_t> req_pbox =
                    compute_exact_producer_box_extents(ctx.dag, pnode, hnode, inner_fp->pure_box);
                const int64_t min_fold =
                    std::max<int64_t>(span_y, req_pbox.size() >= 2 ? req_pbox[1] : span_y) + 1;
                int fold_f = 2;
                while (fold_f < min_fold && fold_f < ctx.tuning.tactics.max_sliding_fold) {
                    fold_f *= 2;
                }
                if (fold_f >= min_fold &&
                    pnode.root_bounds[1].extent_est > fold_f * 2) {
                    ScheduleTree slide_cand = base_tree;
                    if (attach_sliding_ring(slide_cand, ctx.dag, pnode.topo_index, hnode.name, outer_var,
                                            inner_var, pnode.root_bounds[1].var, fold_f)) {
                        retile_attached(slide_cand.funcs[static_cast<size_t>(pnode.topo_index)], pnode, ctx,
                                        DominanceLatticeLevel::SlidingRing);
                        emit_move(out, std::string(name()), pnode.name, std::move(slide_cand), hnode.subgraph_id,
                                  {pnode.name}, -saved_ns,
                                  "fused as " + std::to_string(fold_f) + "-row sliding window inside " +
                                      hnode.name + "." + inner_var + " to reuse stencil rows in cache",
                                  ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
                    }
                }
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_group_merge_tactic() {
    return std::make_unique<GroupMergeTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
