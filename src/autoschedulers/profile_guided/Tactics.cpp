#include "Tactics.h"

#include "ASLog.h"
#include "FuncQueries.h"
#include "GuardSynthesizer.h"
#include "Legality.h"
#include "RecomputeOrStore.h"
#include "ScheduleState.h"
#include "Tiling.h"
#include "WorkModel.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <unordered_set>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Index of the root-realized group sink each Func is computed under, or -1 for inlined Funcs.
// Unlike `group_sinks` (GroupEval.h), Funcs without a spec or whose `compute_at` host is not in
// `dag` are -1 rather than their own sink.
std::vector<int> resolve_group_sinks(const FuncGraphInfo &dag, const ScheduleTree &tree) {
    const int n = static_cast<int>(dag.nodes.size());
    std::vector<int> sink(static_cast<size_t>(n), -1);
    for (int i = n - 1; i >= 0; --i) {
        const FuncNode &node = dag.nodes[static_cast<size_t>(i)];
        const FuncScheduleSpec *spec = tree.find_func(node.name);
        if (spec == nullptr) {
            continue;
        }
        if (node.is_output || spec->placement == PlacementKind::ComputeRoot) {
            sink[static_cast<size_t>(i)] = i;
        } else if (spec->placement == PlacementKind::ComputeAt ||
                   spec->placement == PlacementKind::StoreAtComputeAt) {
            if (const FuncNode *hn = dag.find_node(spec->compute_at_func)) {
                sink[static_cast<size_t>(i)] = sink[static_cast<size_t>(hn->topo_index)];
            }
        }
    }
    return sink;
}

bool find_root_host_anchors(const FuncNode &host_node,
                            const TraceReport *trace,
                            const ScheduleTree &tree,
                            bool is_gpu,
                            std::string *outer_anchor,
                            std::string *inner_anchor) {
    outer_anchor->clear();
    inner_anchor->clear();
    const FuncScheduleSpec *hspec = tree.find_func(host_node.name);
    if (hspec == nullptr || hspec->placement != PlacementKind::ComputeRoot || hspec->stages.empty()) {
        return false;
    }
    const SimulatedStage sim = simulate_stage_loops(host_node, trace, hspec->stages[0]);
    if (!sim.valid || sim.inner_to_outer.empty()) {
        return false;
    }
    if (is_gpu) {
        for (const SimulatedLoop &sl : sim.inner_to_outer) {
            if (sl.annotation == LoopAnnotation::GPUBlock) {
                *outer_anchor = sl.var;
                break;
            }
        }
        return !outer_anchor->empty();
    }
    int par_pos = -1;
    for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
        if (sim.inner_to_outer[k].annotation == LoopAnnotation::Parallel) {
            par_pos = k;
            *outer_anchor = sim.inner_to_outer[k].var;
            break;
        }
    }
    if (par_pos < 0) {
        *outer_anchor = sim.inner_to_outer.back().var;
        par_pos = static_cast<int>(sim.inner_to_outer.size()) - 1;
    }
    for (int k = par_pos - 1; k >= 0; --k) {
        if (!sim.inner_to_outer[k].is_rvar &&
            sim.inner_to_outer[k].annotation == LoopAnnotation::Serial) {
            *inner_anchor = sim.inner_to_outer[k].var;
            break;
        }
    }
    return !outer_anchor->empty();
}

// Fixed `ScheduleMove::estimated_delta_ns` priorities. `propose_moves` sorts moves ascending by
// delta, so more negative moves are tried first (Phase 2 seeding inserts them in that order, and
// the Phase 4 group-merge passes evaluate them in that order). The values only rank moves; they
// are not time estimates. Phase 4 CEGAR replaces them with surrogate predictions before ranking.
namespace MovePriority {
// Re-anchors a whole slice-independent pyramid cone inside one fused `(z, c)` parallel loop.
constexpr double kSlicePyramidHoist = -5e5;
// Stops re-evaluating a lower-dimensional producer for every `(z, c)` slice of its consumer.
constexpr double kInvertBroadcast = -4e5;
// Maps a bilinear contraction onto AMX / WMMA `MemoryType::Tile` units.
constexpr double kMatrixTile = -4e5;
// Clones a sparse-gather producer into each gathering consumer's host loop.
constexpr double kGatherSplitCone = -2e5;
// Privatizes a scatter into a per-task `SelfWrapRoot` buffer.
constexpr double kScatterPrivatization = -1.5e5;
// Inlines a producer that every consumer reads only through sparse gathers.
constexpr double kGatherInline = -1e5;
// Runs a stage in SME streaming mode.
constexpr double kSmeStreaming = -1e5;
// Inlines a cheap multi-consumer producer instead of materializing it across a soft cut.
constexpr double kSoftCutInline = -1e5;
// Splits a cheap multi-consumer producer into per-host `SplitCone` clones.
constexpr double kSoftCutClone = -8e4;
// Sibling `compute_with` fusion.
constexpr double kSiblingFusion = -2e4;
// Synthesized `.specialize()` parameter guards.
constexpr double kGuardSynthesis = -1.5e4;
// Single-Func Phase 4 neighborhood rewrites (loop order, tiles, placement steps, ...).
constexpr double kLocalRewrite = -1e4;
}  // namespace MovePriority

void emit_move(std::vector<ScheduleMove> &out,
               std::string tactic_name,
               const std::string &target_func,
               ScheduleTree cand,
               int subgraph_id,
               std::set<std::string> mutated_funcs,
               double delta_ns = MovePriority::kLocalRewrite) {
    out.push_back(ScheduleMove{std::move(tactic_name), target_func, std::move(cand), delta_ns,
                               subgraph_id, std::move(mutated_funcs)});
}

template<typename Pred>
bool any_stage(const FuncNode &node, Pred pred) {
    return std::any_of(node.stages.begin(), node.stages.end(), pred);
}

bool has_virtual_node(const FuncScheduleSpec &spec, VirtualNodeKind kind) {
    return std::any_of(spec.virtual_nodes.begin(), spec.virtual_nodes.end(),
                       [&](const VirtualStageSpec &vn) { return vn.kind == kind; });
}

// Detaches `spec` from any host loop: computed and stored at root with no folding or hoisting.
void clear_placement_anchors(FuncScheduleSpec &spec) {
    spec.placement = PlacementKind::ComputeRoot;
    spec.compute_at_func.clear();
    spec.compute_at_var.clear();
    spec.store_at_func.clear();
    spec.store_at_var.clear();
    spec.fold_storage.reset();
    spec.hoist_storage = false;
}

// Rebuilds the loop nest of a Func a tactic just attached inside a CPU host at lattice `level`.
void retile_attached(FuncScheduleSpec &spec,
                     const FuncNode &node,
                     const TacticalContext &ctx,
                     DominanceLatticeLevel level) {
    CPUCandidateConfig ccfg;
    ccfg.lattice_level = level;
    apply_stage_schedules(spec, node, ctx.trace, ctx.target, ctx.hw_model.raw_profile, ccfg,
                          GPUCandidateConfig{}, ctx.tuning.grammar);
}

// GPU thread block (and per-block producer box) of a GroupMerge producer staged in `GPUShared`
// under a host block loop.
constexpr int kSharedMergeBlockX = 32;
constexpr int kSharedMergeBlockY = 8;

// Rebuilds the loop nest of a Func attached in `GPUShared` under a GPU host block, computing the
// per-block `compute_box` region.
void retile_attached_gpu_shared(FuncScheduleSpec &spec,
                                const FuncNode &node,
                                const TacticalContext &ctx,
                                const std::vector<int64_t> &compute_box) {
    GPUCandidateConfig gcfg;
    gcfg.bx = kSharedMergeBlockX;
    gcfg.by = kSharedMergeBlockY;
    apply_stage_schedules(spec, node, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                          CPUCandidateConfig{}, gcfg, ctx.tuning.grammar, &compute_box);
}

// -----------------------------------------------------------------------------
// 1. GroupMergeTactic: Inline, ComputeAt / GPUShared, & Folded Sliding Windows
// -----------------------------------------------------------------------------

// GroupMerge ranks each move by the share of the root producer's round-trip cost it removes.
constexpr double kInlineSavingsShare = 0.5;
constexpr double kTileSavingsShare = 0.8;
// Largest root producers (by bytes) that get merge moves per call.
constexpr int kMaxMergeProducers = 8;
// GPUShared budget assumed when the hardware model does not know it.
constexpr uint64_t kDefaultGpuSharedBytes = 24576;
// Row-stencil spans for which a folded sliding window along y is proposed.
constexpr int64_t kMinSlidingSpanY = 2;
constexpr int64_t kMaxSlidingSpanY = 16;
// Largest power-of-two storage fold a sliding window may use.
constexpr int kMaxSlidingFold = 64;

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

// The single group sink (see `resolve_group_sinks`) hosting every effective reader of `p_idx`,
// or -1 when readers span several groups or one is unresolved.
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

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        const bool is_gpu = ctx.hw_model.caps.is_gpu;
        const std::vector<int> sink = resolve_group_sinks(ctx.dag, base_tree);

        int merge_prods_tried = 0;
        for (const auto &[p_idx, sink_bytes] : rank_root_producers(ctx.dag, base_tree)) {
            if (merge_prods_tried >= kMaxMergeProducers) {
                break;
            }
            const FuncNode &pnode = ctx.dag.nodes[static_cast<size_t>(p_idx)];
            const double saved_ns = root_materialization_ns(ctx.hw_model, sink_bytes);

            if (total_node_alu_ops(pnode) <= ctx.tuning.grammar.max_inlined_ast_ops * 2) {
                ScheduleTree inl = base_tree;
                if (prim_inline_func(inl, ctx.dag, p_idx)) {
                    emit_move(out, std::string(name()), pnode.name, std::move(inl), /*subgraph_id=*/0, {},
                              -kInlineSavingsShare * saved_ns);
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
    // Stages `pnode` in `GPUShared` at the host's block loop when its per-block box fits.
    void propose_gpu_shared_merge(const TacticalContext &ctx,
                                  const ScheduleTree &base_tree,
                                  const FuncNode &pnode,
                                  const FuncNode &hnode,
                                  const std::string &outer_var,
                                  double saved_ns,
                                  std::vector<ScheduleMove> &out) const {
        std::vector<int64_t> cbox(hnode.root_bounds.size(), 1);
        if (!cbox.empty()) {
            cbox[0] = std::min<int64_t>(kSharedMergeBlockX, hnode.root_bounds[0].extent_est);
        }
        if (cbox.size() >= 2) {
            cbox[1] = std::min<int64_t>(kSharedMergeBlockY, hnode.root_bounds[1].extent_est);
        }
        const std::vector<int64_t> pbox =
            compute_exact_producer_box_extents(ctx.dag, pnode, hnode, cbox);
        const uint64_t sh_bytes = compute_box_bytes(pnode, pbox);
        const uint64_t sh_cap =
            ctx.hw_model.memory.effective_budget(MemoryTierId::GPUShared, kDefaultGpuSharedBytes);
        if (sh_bytes > 0 && sh_bytes <= shared_merge_budget(sh_cap)) {
            ScheduleTree sh_cand = base_tree;
            if (prim_attach_compute_at(sh_cand, ctx.dag, pnode.topo_index, hnode.name, outer_var,
                                       MemoryType::GPUShared, /*hoist=*/false)) {
                retile_attached_gpu_shared(sh_cand.funcs[static_cast<size_t>(pnode.topo_index)], pnode, ctx, pbox);
                emit_move(out, std::string(name()), pnode.name, std::move(sh_cand), /*subgraph_id=*/0, {}, -saved_ns);
            }
        }
    }

    // Computes `pnode` at the host's serial tile loop (or its parallel loop when there is none).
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
        if (prim_attach_compute_at(tile_cand, ctx.dag, pnode.topo_index, hnode.name, at_v,
                                   MemoryType::Auto, /*hoist=*/!inner_var.empty())) {
            retile_attached(tile_cand.funcs[static_cast<size_t>(pnode.topo_index)], pnode, ctx,
                            DominanceLatticeLevel::OuterTileComputeAt);
            emit_move(out, std::string(name()), pnode.name, std::move(tile_cand), /*subgraph_id=*/0, {},
                      -kTileSavingsShare * saved_ns);
        }
    }

    // Slides `pnode` along y inside the host's tile loop with a folded power-of-two ring buffer.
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
            span_y >= kMinSlidingSpanY && span_y <= kMaxSlidingSpanY) {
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
                while (fold_f < min_fold && fold_f < kMaxSlidingFold) {
                    fold_f *= 2;
                }
                if (fold_f >= min_fold &&
                    pnode.root_bounds[1].extent_est > fold_f * 2) {
                    ScheduleTree slide_cand = base_tree;
                    if (prim_attach_sliding_ring(slide_cand, ctx.dag, pnode.topo_index, hnode.name, outer_var,
                                                 inner_var, pnode.root_bounds[1].var, fold_f)) {
                        retile_attached(slide_cand.funcs[static_cast<size_t>(pnode.topo_index)], pnode, ctx,
                                        DominanceLatticeLevel::SlidingRing);
                        emit_move(out, std::string(name()), pnode.name, std::move(slide_cand), /*subgraph_id=*/0, {},
                                  -saved_ns);
                    }
                }
            }
        }
    }
};

// -----------------------------------------------------------------------------
// 2. GatherSplitConeTactic: Asymmetric Per-Edge Gather `SplitCone` (`clone_in`)
// -----------------------------------------------------------------------------
class GatherSplitConeTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "GatherSplitCone";
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        const bool is_gpu = ctx.hw_model.caps.is_gpu;
        const std::vector<int> sink = resolve_group_sinks(ctx.dag, base_tree);
        const PipelineWork pwork = compute_pipeline_work(ctx.dag);
        std::set<std::pair<std::string, std::string>> sparse_gather_edges;
        for (const GatherWork &gw : pwork.gathers) {
            if (gw.points_if_recomputed < gw.points_at_root) {
                sparse_gather_edges.emplace(gw.producer, gw.consumer);
            }
        }

        for (const FuncNode &pnode : ctx.dag.nodes) {
            if (pnode.is_output || is_extern_func(pnode) || num_func_stages(pnode) != 1) {
                continue;
            }
            const FuncScheduleSpec *orig_ps = base_tree.find_func(pnode.name);
            if (!orig_ps || orig_ps->placement != PlacementKind::ComputeRoot ||
                orig_ps->has_lock(ScheduleLock::Placement)) {
                continue;
            }
            if (has_virtual_node(*orig_ps, VirtualNodeKind::SplitCone)) {
                continue;
            }

            std::vector<int64_t> prod_exts;
            for (const DimBound &db : pnode.root_bounds) {
                prod_exts.push_back(db.extent_est);
            }

            std::vector<const FuncNode *> gather_direct_consumers;
            for (const std::string &cname : pnode.consumers) {
                const FuncNode *cn = ctx.dag.find_node(cname);
                if (!cn) {
                    continue;
                }
                bool edge_gathers = sparse_gather_edges.count({pnode.name, cn->name}) > 0;
                for (const EdgeFootprint &ef : cn->incoming_edges) {
                    if (ef.producer_name != pnode.name) {
                        continue;
                    }
                    if (ef.has_data_dependent_gather) {
                        edge_gathers = true;
                        break;
                    }
                    for (size_t d = 0; d < ef.relation.dims.size() && d < prod_exts.size(); ++d) {
                        if (ef.relation.dims[d].is_data_dependent() &&
                            ef.relation.dims[d].distinct_exprs > 0 &&
                            ef.relation.dims[d].distinct_exprs < prod_exts[d]) {
                            edge_gathers = true;
                            break;
                        }
                    }
                    if (edge_gathers) {
                        break;
                    }
                }
                if (edge_gathers) {
                    gather_direct_consumers.push_back(cn);
                }
            }
            if (gather_direct_consumers.empty()) {
                continue;
            }

            if (gather_direct_consumers.size() == pnode.consumers.size()) {
                ScheduleTree inl_g = base_tree;
                if (prim_inline_func(inl_g, ctx.dag, pnode.topo_index)) {
                    emit_move(out, std::string(name()), pnode.name, std::move(inl_g), /*subgraph_id=*/0, {},
                              MovePriority::kGatherInline);
                }
                continue;
            }

            if (pnode.consumers.size() >= 2) {
                ScheduleTree clone_cand = base_tree;
                bool added_clone = false;
                const int vlanes = is_gpu ? 1 : natural_vector_lanes(pnode, ctx.hw_model.raw_profile);
                for (const FuncNode *gcons : gather_direct_consumers) {
                    const int h_idx =
                        (gcons->topo_index >= 0 && gcons->topo_index < static_cast<int>(sink.size())) ?
                            sink[static_cast<size_t>(gcons->topo_index)] :
                            -1;
                    if (h_idx < 0 || h_idx == pnode.topo_index) {
                        continue;
                    }
                    const FuncNode &hnode = ctx.dag.nodes[static_cast<size_t>(h_idx)];
                    std::string outer_var;
                    std::string inner_var;
                    if (!find_root_host_anchors(hnode, ctx.trace, base_tree, is_gpu, &outer_var, &inner_var)) {
                        continue;
                    }
                    const std::string comp_v = (!is_gpu && !inner_var.empty()) ? inner_var : outer_var;
                    const std::string store_v = (!is_gpu && !inner_var.empty()) ? outer_var : std::string{};
                    const MemoryType mem = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
                    if (prim_split_clone_cone(clone_cand, ctx.dag, pnode.topo_index,
                                              {gcons->name}, hnode.name, comp_v, store_v,
                                              mem, vlanes, /*hoist=*/!is_gpu)) {
                        added_clone = true;
                    }
                }
                if (added_clone) {
                    emit_move(out, std::string(name()), pnode.name, std::move(clone_cand), /*subgraph_id=*/0, {},
                              MovePriority::kGatherSplitCone);
                }
            }
        }
    }
};

// -----------------------------------------------------------------------------
// 3. SlicePyramidHoistTactic: 4D `(x, y, z, c)` Slice-Loop Pyramid Hoisting
// -----------------------------------------------------------------------------
// Whether a non-inlined Func outside `cone` is computed or stored inside a member of `cone`.
bool cone_has_external_anchor(const ScheduleTree &base_tree, const FuncGraphInfo &dag, const std::set<int> &cone) {
    for (size_t fi = 0; fi < base_tree.funcs.size(); ++fi) {
        if (cone.count(static_cast<int>(fi)) > 0) {
            continue;
        }
        const FuncScheduleSpec &fs = base_tree.funcs[fi];
        if (fs.placement == PlacementKind::ComputeInline) {
            continue;
        }
        for (int ci : cone) {
            const std::string &cname = dag.nodes[static_cast<size_t>(ci)].name;
            if (fs.compute_at_func == cname || fs.store_at_func == cname) {
                return true;
            }
        }
    }
    return false;
}

class SlicePyramidHoistTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "SlicePyramidHoist";
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        if (ctx.hw_model.caps.is_gpu) {
            return;
        }
        for (const FuncNode &rnode : ctx.dag.nodes) {
            propose_invert_broadcast(ctx, base_tree, rnode, out);
        }
        if (ctx.dag.max_pyramid_depth < 2) {
            return;
        }
        const uint64_t llc_cap = ctx.hw_model.memory.effective_budget(
            MemoryTierId::SLCOrLLC, ctx.hw_model.raw_profile.cache_hierarchy.l2_bytes_per_core * 2);
        for (const FuncNode &snode : ctx.dag.nodes) {
            propose_zc_hoist(ctx, base_tree, snode, llc_cap, out);
        }
    }

private:
    // Inverts outer `(z, c)` inside `pg_yo [Parallel]` when a 4D `ComputeRoot` stage reads a
    // lower-dimensional (`2D`) reduction/stencil producer fused inside it (e.g., a cost volume
    // `f(x, y, z, c)` reading a confidence map `g(x, y)`), eliminating `z * c` redundant
    // broadcast evaluations of the lower-dimensional producer.
    void propose_invert_broadcast(const TacticalContext &ctx,
                                  const ScheduleTree &base_tree,
                                  const FuncNode &rnode,
                                  std::vector<ScheduleMove> &out) const {
        if (is_extern_func(rnode) || rnode.root_bounds.size() < 4 || rnode.stages.size() != 1 ||
            !rnode.stages[0].is_pure) {
            return;
        }
        const FuncScheduleSpec *rs = base_tree.find_func(rnode.name);
        if (!rs || rs->placement != PlacementKind::ComputeRoot ||
            rs->has_lock(ScheduleLock::Stages) || rs->stages.empty()) {
            return;
        }
        const int64_t y_ext = rnode.root_bounds[1].extent_est;
        const int64_t z_ext = rnode.root_bounds[2].extent_est;
        const int64_t c_ext = rnode.root_bounds[3].extent_est;
        if (y_ext < 32 || z_ext * c_ext < 4) {
            return;
        }

        std::vector<int> nested_subspace_prods;
        bool has_2d_reduction_prod = false;
        std::set<int> r_cone{rnode.topo_index};
        for (int pi = rnode.topo_index - 1; pi >= 0; --pi) {
            const FuncNode &pn = ctx.dag.nodes[static_cast<size_t>(pi)];
            if (pn.is_output || is_extern_func(pn) || pn.is_structural_cut ||
                pn.subgraph_id != rnode.subgraph_id || pn.consumers.empty()) {
                continue;
            }
            const bool all_in_rcone = std::all_of(
                pn.consumers.begin(), pn.consumers.end(), [&](const std::string &cn) {
                    const FuncNode *cnode = ctx.dag.find_node(cn);
                    return cnode != nullptr && r_cone.count(cnode->topo_index) > 0;
                });
            if (!all_in_rcone) {
                continue;
            }
            const FuncScheduleSpec &ps = base_tree.funcs[static_cast<size_t>(pi)];
            if (ps.has_lock(ScheduleLock::Placement)) {
                continue;
            }
            r_cone.insert(pi);
            if (ps.placement != PlacementKind::ComputeInline) {
                nested_subspace_prods.push_back(pi);
            }
            if (pn.root_bounds.size() < rnode.root_bounds.size() && pn.stages.size() >= 2) {
                has_2d_reduction_prod = true;
            }
        }
        if (!has_2d_reduction_prod) {
            return;
        }

        ScheduleTree inv_cand = base_tree;
        // Temporarily clear anchors pointing at `rnode`'s old stage-0 loops before replacing `st0`.
        for (int pi : nested_subspace_prods) {
            clear_placement_anchors(inv_cand.funcs[static_cast<size_t>(pi)]);
        }

        StageScheduleSpec st0;
        st0.stage_index = 0;
        const int vlanes = natural_vector_lanes(rnode, ctx.hw_model.raw_profile);
        const TailStrategy x_tail = rnode.round_up_safe ? TailStrategy::RoundUp : TailStrategy::GuardWithIf;
        const std::string &vx = rnode.root_bounds[0].var;
        const std::string &vy = rnode.root_bounds[1].var;
        const std::string &vz = rnode.root_bounds[2].var;
        const std::string &vc = rnode.root_bounds[3].var;
        st0.splits.push_back({vy, "pg_inv_yo", "pg_inv_yi", 4, TailStrategy::GuardWithIf, false});
        if (vlanes >= 2 && rnode.root_bounds[0].extent_est >= vlanes) {
            st0.splits.push_back({vx, "pg_inv_xo", "pg_inv_xi", vlanes, x_tail, false});
            st0.bindings.push_back({"pg_inv_xi", LoopAnnotation::Vectorize, false});
            st0.reorder_vars = {"pg_inv_xi", vc, "pg_inv_xo", vz, "pg_inv_yi", "pg_inv_yo"};
        } else {
            st0.reorder_vars = {vx, vc, vz, "pg_inv_yi", "pg_inv_yo"};
        }
        for (size_t d = 4; d < rnode.root_bounds.size(); ++d) {
            st0.reorder_vars.insert(st0.reorder_vars.end() - 1, rnode.root_bounds[d].var);
        }
        if (c_ext >= 2 && c_ext <= 4 && rnode.root_bounds[3].is_constant) {
            st0.bindings.push_back({vc, LoopAnnotation::Unroll, false});
        }
        st0.bindings.push_back({"pg_inv_yo", LoopAnnotation::Parallel, false});

        if (prim_tile_and_order_stage(inv_cand, ctx.dag, rnode.topo_index, std::move(st0))) {
            std::set<std::string> mutated{rnode.name};
            for (int pi : nested_subspace_prods) {
                const FuncNode &pn = ctx.dag.nodes[static_cast<size_t>(pi)];
                if (prim_attach_compute_at(inv_cand, ctx.dag, pi, rnode.name, "pg_inv_yi",
                                           MemoryType::Auto, /*hoist=*/true)) {
                    retile_attached(inv_cand.funcs[static_cast<size_t>(pi)], pn, ctx,
                                    DominanceLatticeLevel::OuterTileComputeAt);
                    mutated.insert(pn.name);
                }
            }
            emit_move(out, std::string(name()) + ":InvertBroadcastOuter", rnode.name, std::move(inv_cand),
                      rnode.subgraph_id, std::move(mutated), MovePriority::kInvertBroadcast);
        }
    }

    // Hoists a multi-octave 4D `(x, y, z, c)` slice-independent pyramid inside one outer fused
    // `(z, c)` parallel loop on the pyramid sink `snode`, re-anchoring internal octaves and helpers
    // so all 2D octave slices stay L1/L2-resident per thread.
    void propose_zc_hoist(const TacticalContext &ctx,
                          const ScheduleTree &base_tree,
                          const FuncNode &snode,
                          uint64_t llc_cap,
                          std::vector<ScheduleMove> &out) const {
        if (is_extern_func(snode) || snode.root_bounds.size() < 4 || snode.stages.size() != 1 ||
            !snode.stages[0].is_pure) {
            return;
        }
        const FuncScheduleSpec *ss = base_tree.find_func(snode.name);
        if (!ss || ss->placement != PlacementKind::ComputeRoot ||
            ss->has_lock(ScheduleLock::Stages)) {
            return;
        }
        const int64_t z_ext = snode.root_bounds[2].extent_est;
        const int64_t c_ext = snode.root_bounds[3].extent_est;
        if (z_ext * c_ext < 4) {
            return;
        }

        std::set<int> cone{snode.topo_index};
        std::vector<int> cone_members;
        bool saw_pyramid_octave = (snode.pyramid_octave >= 1);
        for (int i = snode.topo_index - 1; i >= 0; --i) {
            const FuncNode &un = ctx.dag.nodes[static_cast<size_t>(i)];
            const bool is_octave0_multiscale_cut =
                (un.is_structural_cut && un.pyramid_octave == 0 &&
                 un.cut_reason == CutReason::MultiscaleBoundary);
            if (un.is_output || is_extern_func(un) || is_octave0_multiscale_cut ||
                un.root_bounds.size() != snode.root_bounds.size() ||
                un.root_bounds[2].extent_est != z_ext || un.root_bounds[3].extent_est != c_ext ||
                un.consumers.empty()) {
                continue;
            }
            const bool all_in_cone = std::all_of(
                un.consumers.begin(), un.consumers.end(), [&](const std::string &cn) {
                    const FuncNode *cnode = ctx.dag.find_node(cn);
                    return cnode != nullptr && cone.count(cnode->topo_index) > 0;
                });
            if (!all_in_cone) {
                continue;
            }
            const uint64_t slice_2d_bytes = static_cast<uint64_t>(
                std::max<int64_t>(1, un.estimated_root_bytes) / std::max<int64_t>(1, z_ext * c_ext));
            if (slice_2d_bytes > llc_cap / 2) {
                continue;
            }
            const FuncScheduleSpec *us = base_tree.find_func(un.name);
            if (!us || us->has_lock(ScheduleLock::Placement)) {
                continue;
            }
            cone.insert(i);
            cone_members.push_back(i);
            if (un.pyramid_octave >= 1) {
                saw_pyramid_octave = true;
            }
        }
        if (cone_members.empty() || !saw_pyramid_octave) {
            return;
        }

        if (cone_has_external_anchor(base_tree, ctx.dag, cone)) {
            return;
        }

        ScheduleTree zc_cand = base_tree;
        // Clear internal placements for non-inlined members of `cone` before re-tiling `snode`
        // so `prim_tile_and_order_stage` and `prim_attach_compute_at` see no stale loop anchors.
        std::vector<int> hoist_members;
        for (int u_idx : cone_members) {
            FuncScheduleSpec &us = zc_cand.funcs[static_cast<size_t>(u_idx)];
            if (us.placement == PlacementKind::ComputeInline) {
                continue;
            }
            clear_placement_anchors(us);
            hoist_members.push_back(u_idx);
        }
        if (hoist_members.empty()) {
            return;
        }

        StageScheduleSpec st0;
        st0.stage_index = 0;
        const int vlanes = natural_vector_lanes(snode, ctx.hw_model.raw_profile);
        const TailStrategy s_tail = snode.round_up_safe ? TailStrategy::RoundUp : TailStrategy::GuardWithIf;
        if (vlanes >= 2 && snode.root_bounds[0].extent_est >= vlanes) {
            st0.splits.push_back(
                {snode.root_bounds[0].var, "pg_zc_xo", "pg_zc_xi", vlanes, s_tail, false});
            st0.bindings.push_back({"pg_zc_xi", LoopAnnotation::Vectorize, false});
            st0.reorder_vars = {"pg_zc_xi", "pg_zc_xo", snode.root_bounds[1].var,
                                snode.root_bounds[2].var, snode.root_bounds[3].var};
        } else {
            st0.reorder_vars = {snode.root_bounds[0].var, snode.root_bounds[1].var,
                                snode.root_bounds[2].var, snode.root_bounds[3].var};
        }
        for (size_t d = 4; d < snode.root_bounds.size(); ++d) {
            st0.reorder_vars.push_back(snode.root_bounds[d].var);
        }
        st0.fuses.push_back({snode.root_bounds[2].var, snode.root_bounds[3].var, "pg_zc_par"});
        st0.bindings.push_back({"pg_zc_par", LoopAnnotation::Parallel, false});
        if (!prim_tile_and_order_stage(zc_cand, ctx.dag, snode.topo_index, std::move(st0))) {
            return;
        }

        std::set<std::string> mutated{snode.name};
        for (int u_idx : hoist_members) {
            const FuncNode &un = ctx.dag.nodes[static_cast<size_t>(u_idx)];
            if (!prim_attach_compute_at(zc_cand, ctx.dag, u_idx, snode.name, "pg_zc_par",
                                        MemoryType::Auto, /*hoist=*/true)) {
                continue;
            }
            FuncScheduleSpec &us = zc_cand.funcs[static_cast<size_t>(u_idx)];
            us.stages.clear();
            if (un.stages.size() == 1 && un.stages[0].is_pure && !un.root_bounds.empty()) {
                const int u_vlanes = natural_vector_lanes(un, ctx.hw_model.raw_profile);
                const int64_t u_ext0 = un.root_bounds[0].extent_est;
                StageScheduleSpec ust0;
                ust0.stage_index = 0;
                if (u_vlanes >= 2 && u_ext0 >= 2) {
                    const TailStrategy u_tail =
                        un.round_up_safe ? TailStrategy::RoundUp : TailStrategy::GuardWithIf;
                    ust0.splits.push_back(
                        {un.root_bounds[0].var, "pg_zcu_xo", "pg_zcu_xi", u_vlanes, u_tail, false});
                    ust0.bindings.push_back({"pg_zcu_xi", LoopAnnotation::Vectorize, false});
                    ust0.reorder_vars.push_back("pg_zcu_xi");
                    ust0.reorder_vars.push_back("pg_zcu_xo");
                    for (size_t d = 1; d < un.root_bounds.size(); ++d) {
                        ust0.reorder_vars.push_back(un.root_bounds[d].var);
                    }
                    us.stages.push_back(std::move(ust0));
                }
            } else {
                retile_attached(us, un, ctx, DominanceLatticeLevel::OuterTileComputeAt);
            }
            mutated.insert(un.name);
        }
        emit_move(out, std::string(name()), snode.name, std::move(zc_cand), snode.subgraph_id,
                  std::move(mutated), MovePriority::kSlicePyramidHoist);
    }
};

// -----------------------------------------------------------------------------
// 4. ContractionMicroKernelTactic: Capability-Driven `MemoryType::Tile` WMMA/AMX & SME2
// -----------------------------------------------------------------------------
// Returns the 1-to-1 pointwise `ComputeRoot` epilogue `out(x, y)` that is the only consumer of
// MMA contraction `prod_node`, when it spans at least one `unit` tile in x and y.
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

// Finds the 2D pure RHS producer `B(x, rk)` of contraction `prod_node`, whose `K` dimension AMX
// packs into 32-bit VNNI groups via `VNNISplitStorage`.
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

// Pure (stage 0) and update (stage 1) `MemoryType::Tile` accumulator stages of a 2D contraction
// `prod(px, py) += ...` over `rk`: both tiled `tile_n x tile_m` with all fragment dims vectorized,
// the update's reduction split by `tile_k` and made atomic.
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

// Attaches contraction `prod_node` at `(epilogue, anchor_var)` in `MemoryType::Tile` and gives it
// the `make_mma_stages` loop nests.
bool attach_mma_accumulator(ScheduleTree &cand,
                            const TacticalContext &ctx,
                            const FuncNode &prod_node,
                            const StageAnalysis &upd_sa,
                            const FuncNode &epilogue,
                            const std::string &anchor_var,
                            const ComputeUnitSpec &unit,
                            int tile_k) {
    if (!prim_attach_compute_at(cand, ctx.dag, prod_node.topo_index, epilogue.name, anchor_var,
                                MemoryType::Tile, /*hoist=*/false)) {
        return false;
    }
    auto [pst0, pst1] = make_mma_stages(prod_node.root_bounds[0].var, prod_node.root_bounds[1].var,
                                        upd_sa.rvars[0].var, unit.tile_n, unit.tile_m, tile_k);
    return prim_tile_and_order_stage(cand, ctx.dag, prod_node.topo_index, std::move(pst0)) &&
           prim_tile_and_order_stage(cand, ctx.dag, prod_node.topo_index, std::move(pst1));
}

class ContractionMicroKernelTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "ContractionMicroKernel";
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
        if (prim_tile_and_order_stage(cand, ctx.dag, node.topo_index, std::move(new_st)) &&
            prim_bind_execution_unit(
                cand, node.topo_index, sa.stage_index, {},
                {TargetDirective{TargetDirectiveKind::SMEStreaming, stream_var, unit.vector_bits}})) {
            emit_move(out, std::string(name()) + ":" + unit.id, node.name, std::move(cand), node.subgraph_id,
                      {node.name}, MovePriority::kSmeStreaming);
        }
    }

    // Synthesizes a canonical `MemoryType::Tile` matrix-multiply schedule on a 2D bilinear MMA
    // contraction `prod(x, y) += cast(acc, A) * cast(acc, B)` feeding a 1-to-1 pointwise epilogue
    // `out(x, y) = ...`:
    //   - GPU (`ExecutionScope::WarpCooperative`, CUDA WMMA): matches `src/ExtractWMMAOperations.cpp`.
    //   - CPU (`ExecutionScope::Thread`, Intel AMX): stages VNNI-packed `B` (`VNNISplitStorage`) at
    //     the column panel loop and `prod` in `MemoryType::Tile`, matching `src/ExtractTileOperations.cpp`.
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

    // CPU MatrixTile (Intel AMX `ExtractTileOperations`).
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
        // 1. Tile epilogue `out(x, y)` into `(pg_mmxi [Vec], pg_mmyi [Vec], pg_by, pg_bx [Parallel])`.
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
            if (!prim_tile_and_order_stage(cand, ctx.dag, epilogue.topo_index, std::move(ost))) {
                return;
            }
        }

        // 2. Stage VNNI-packed `rhs_node` at `(epilogue, pg_bx)` across each column panel.
        {
            if (!prim_attach_compute_at(cand, ctx.dag, rhs_node->topo_index, epilogue.name,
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
            if (!prim_tile_and_order_stage(cand, ctx.dag, rhs_node->topo_index, std::move(bst)) ||
                !prim_bind_execution_unit(
                    cand, rhs_node->topo_index, 0, {}, {},
                    {TargetDirective{TargetDirectiveKind::VNNISplitStorage, bk_var, vnni_group}})) {
                return;
            }
        }

        // 3. Attach `prod_node` at `(epilogue, pg_by)` in `MemoryType::Tile` for AMX tile lowering.
        if (attach_mma_accumulator(cand, ctx, prod_node, upd_sa, epilogue, "pg_by", unit, eff_tile_k)) {
            emit_move(out, std::string(name()) + ":" + unit.id, prod_node.name, std::move(cand),
                      epilogue.subgraph_id, {prod_node.name, epilogue.name, rhs_node->name},
                      MovePriority::kMatrixTile);
        }
    }

    // GPU MatrixTile (CUDA WMMA `ExtractWMMAOperations`).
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

        // 1. Tile epilogue `out` into `(pg_mmxi [Vec], pg_mmyi [Vec], pg_xt [GPUThread if warps>1], pg_bx/by [GPUBlock])`.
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
            if (!prim_tile_and_order_stage(cand, ctx.dag, epilogue.topo_index, std::move(ost))) {
                return;
            }
        }

        // 2. Attach `prod` at `(epilogue, pg_xt)` in `MemoryType::Tile` and vectorize `(M, N, K)` fragment dims.
        if (attach_mma_accumulator(cand, ctx, prod_node, upd_sa, epilogue, "pg_xt", unit, unit.tile_k)) {
            emit_move(out, std::string(name()) + ":" + unit.id, prod_node.name, std::move(cand),
                      epilogue.subgraph_id, {prod_node.name, epilogue.name}, MovePriority::kMatrixTile);
        }
    }
};

// -----------------------------------------------------------------------------
// 5. ScatterPrivatizationTactic: per-task `SelfWrapRoot` scatter buffers
// -----------------------------------------------------------------------------
class ScatterPrivatizationTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "ScatterPrivatization";
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        for (const FuncNode &node : ctx.dag.nodes) {
            if (node.is_output || is_extern_func(node)) {
                continue;
            }
            const FuncScheduleSpec *spec = base_tree.find_func(node.name);
            if (!spec || spec->placement != PlacementKind::ComputeRoot ||
                spec->has_lock(ScheduleLock::Placement)) {
                continue;
            }
            if (spec->stages.empty() ||
                !any_stage(node, [](const StageAnalysis &sa) { return sa.algebra.scatter.has_value(); }) ||
                has_virtual_node(*spec, VirtualNodeKind::SelfWrapRoot)) {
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
            ScheduleTree cand = base_tree;
            if (prim_self_wrap_scatter(cand, ctx.dag, node.topo_index, outer_var, mem, vlanes)) {
                emit_move(out, std::string(name()), node.name, std::move(cand), /*subgraph_id=*/0, {},
                          MovePriority::kScatterPrivatization);
            }
        }
    }
};

// -----------------------------------------------------------------------------
// 6. SiblingFusionTactic & GuardSynthesisTactic
// -----------------------------------------------------------------------------

void clear_compute_with_links(ScheduleTree &tree, const std::string &func_name) {
    for (FuncScheduleSpec &fs : tree.funcs) {
        if (fs.func_name == func_name || fs.compute_with_func == func_name) {
            fs.compute_with_func.clear();
            fs.compute_with_var.clear();
        }
    }
}

bool is_var_referenced_externally(const ScheduleTree &tree,
                                  const std::string &func_name,
                                  const std::string &var_name) {
    for (const FuncScheduleSpec &fs : tree.funcs) {
        if ((fs.compute_at_func == func_name && fs.compute_at_var == var_name) ||
            (fs.store_at_func == func_name && fs.store_at_var == var_name) ||
            (fs.compute_with_func == func_name && fs.compute_with_var == var_name)) {
            return true;
        }
    }
    return false;
}

bool has_upstream_attached_producers(const ScheduleTree &tree, const std::string &func_name) {
    for (const FuncScheduleSpec &fs : tree.funcs) {
        if (fs.func_name != func_name &&
            (fs.compute_at_func == func_name || fs.store_at_func == func_name)) {
            return true;
        }
    }
    return false;
}

LoopAnnotation get_loop_annotation(const StageScheduleSpec &st, const std::string &var) {
    for (const LoopBinding &lb : st.bindings) {
        if (lb.var == var) {
            return lb.annotation;
        }
    }
    return LoopAnnotation::Serial;
}

void set_loop_annotation(StageScheduleSpec &st,
                         const std::string &var,
                         LoopAnnotation ann,
                         bool is_rvar = false) {
    for (LoopBinding &lb : st.bindings) {
        if (lb.var == var) {
            lb.annotation = ann;
            return;
        }
    }
    st.bindings.push_back(LoopBinding{var, ann, is_rvar});
}

bool is_fused_source_var(const StageScheduleSpec &st, const std::string &var) {
    for (const FuseDirective &fd : st.fuses) {
        if (fd.var1 == var || fd.var2 == var) {
            return true;
        }
    }
    return false;
}

int min_downstream_split_factor(const StageScheduleSpec &st, const std::string &split_inner_var) {
    int min_f = 1;
    for (const SplitDirective &sp : st.splits) {
        if (sp.old_var == split_inner_var) {
            min_f = (std::max)(min_f, sp.factor);
        }
    }
    return min_f;
}

void classify_stage_loop_rvar(const FuncNode &node,
                              int stage_index,
                              const std::string &loop_var,
                              bool &is_rvar_out,
                              bool &is_sequential_rvar_out) {
    is_rvar_out = false;
    is_sequential_rvar_out = false;
    if (stage_index < 0 || stage_index >= static_cast<int>(node.stages.size())) {
        return;
    }
    const StageAnalysis &sa = node.stages[stage_index];
    for (size_t ri = 0; ri < sa.rvars.size(); ++ri) {
        const std::string &rname = sa.rvars[ri].var;
        if (loop_var == rname ||
            loop_var.rfind(rname + ".", 0) == 0 ||
            loop_var.rfind(rname + "_", 0) == 0) {
            is_rvar_out = true;
            if (sa.has_sequential_self_dep ||
                (ri < sa.rvar_is_associative.size() && !sa.rvar_is_associative[ri])) {
                is_sequential_rvar_out = true;
            }
        }
    }
}

double estimate_func_alu_per_byte(const FuncNode &node, const FuncProfileMetrics &metrics) {
    int64_t ops_per_pt = 1;
    for (const StageAnalysis &sa : node.stages) {
        ops_per_pt += sa.ops.total_alu_ops() + sa.ops.loads;
    }
    const double total_alu_est =
        static_cast<double>((std::max)(uint64_t{1}, metrics.points_computed)) *
        static_cast<double>(ops_per_pt);
    const double total_bytes_obs =
        static_cast<double>((std::max)(uint64_t{1}, metrics.bytes_loaded + metrics.bytes_stored));
    return total_alu_est / total_bytes_obs;
}

class SiblingFusionTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "FuseSiblings";
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        for (const Subgraph &sg : ctx.dag.subgraphs) {
            ScheduleTree cand = base_tree;
            try_apply_sibling_compute_with(cand, ctx.dag, ctx.trace, sg);
            if (cand.structural_hash() == base_tree.structural_hash()) {
                continue;
            }
            std::set<std::string> mutated;
            std::string first_fn;
            for (size_t i = 0; i < cand.funcs.size(); ++i) {
                if (cand.funcs[i].compute_with_func != base_tree.funcs[i].compute_with_func) {
                    mutated.insert(cand.funcs[i].func_name);
                    if (first_fn.empty()) {
                        first_fn = cand.funcs[i].func_name;
                    }
                }
            }
            if (!mutated.empty()) {
                emit_move(out, "FuseSiblings", first_fn, std::move(cand), sg.id, std::move(mutated),
                          MovePriority::kSiblingFusion);
            }
        }
    }
};

class GuardSynthesisTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "SynthesizeGuards";
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        ScheduleTree guarded = base_tree;
        if (!prim_synthesize_guards(
                guarded, ctx.dag, ctx.tuning.grammar)) {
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
            emit_move(out, "SynthesizeGuards", first_fn, std::move(guarded), g_sg, std::move(g_mut),
                      MovePriority::kGuardSynthesis);
        }
    }
};

// -----------------------------------------------------------------------------
// 7. BottleneckRefinementTactic: CEGAR Repairs & Local Neighborhood Rewrites
// -----------------------------------------------------------------------------

// SIMD lanes for the first output type of `node` (4 when it has none). Phase 4 moves size vector
// splits from this rather than `natural_vector_lanes`, which looks at the widest output type.
int cegar_lanes(const FuncNode &node, const HardwareModel &hw_model) {
    return !node.output_types.empty() ? hw_model.raw_profile.simd.natural_lanes(node.output_types[0]) : 4;
}

// Splits `var` of `st` by `factor` and puts `(inner, outer)` where `var` was in the loop order.
void split_loop_in_place(StageScheduleSpec &st,
                         const std::string &var,
                         const std::string &outer,
                         const std::string &inner,
                         int factor,
                         TailStrategy tail,
                         bool is_rvar) {
    st.splits.push_back(SplitDirective{var, outer, inner, factor, tail, is_rvar});
    std::vector<std::string> order;
    order.reserve(st.reorder_vars.size() + 1);
    for (const std::string &v : st.reorder_vars) {
        if (v == var) {
            order.push_back(inner);
            order.push_back(outer);
        } else {
            order.push_back(v);
        }
    }
    st.reorder_vars = std::move(order);
}

void propose_gather_scatter_moves(const ScheduleTree &base_tree,
                                  const FuncNode &node,
                                  const FuncProfileMetrics &metrics,
                                  const HardwareModel &hw_model,
                                  std::vector<ScheduleMove> &out) {
    if (metrics.gathers + metrics.scatters == 0) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement == PlacementKind::ComputeInline || orig->stages.empty()) {
        return;
    }
    if (node.stages.empty() || node.stages[0].pure_dims.size() < 2) {
        return;
    }

    if (!node.is_output && !node.is_extern && !node.is_structural_cut && node.root_bounds.size() >= 2) {
        ScheduleTree cand = base_tree;
        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
            const std::string &d0 = node.root_bounds[0].var;
            const bool currently_planar = fs->storage_order.empty() || fs->storage_order[0] == d0;
            fs->storage_order.clear();
            if (currently_planar) {
                if (node.root_bounds.size() >= 3) {
                    fs->storage_order.push_back(node.root_bounds[2].var);
                    fs->storage_order.push_back(node.root_bounds[0].var);
                    fs->storage_order.push_back(node.root_bounds[1].var);
                    for (size_t d = 3; d < node.root_bounds.size(); ++d) {
                        fs->storage_order.push_back(node.root_bounds[d].var);
                    }
                } else {
                    fs->storage_order.push_back(node.root_bounds[1].var);
                    fs->storage_order.push_back(node.root_bounds[0].var);
                }
                fs->align_dim_var = fs->storage_order[0];
            } else {
                fs->align_dim_var.clear();
                fs->align_modulus = 0;
            }
            emit_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
        }
    }

    const StageScheduleSpec &st0 = orig->stages[0];
    if (st0.stage_index != 0 || st0.reorder_vars.size() < 2) {
        return;
    }
    const std::string &v0 = st0.reorder_vars[0];
    const std::string &v1 = st0.reorder_vars[1];
    const LoopAnnotation a0 = get_loop_annotation(st0, v0);
    const LoopAnnotation a1 = get_loop_annotation(st0, v1);

    const bool safe_to_swap =
        a0 != LoopAnnotation::Parallel && a1 != LoopAnnotation::Parallel &&
        a0 != LoopAnnotation::GPUBlock && a1 != LoopAnnotation::GPUBlock &&
        !is_var_referenced_externally(base_tree, node.name, v0) &&
        !is_var_referenced_externally(base_tree, node.name, v1);
    if (!safe_to_swap) {
        return;
    }

    ScheduleTree cand = base_tree;
    FuncScheduleSpec *fs = cand.find_func(node.name);
    if (fs == nullptr) {
        return;
    }
    clear_compute_with_links(cand, node.name);
    std::swap(fs->stages[0].reorder_vars[0], fs->stages[0].reorder_vars[1]);

    if (a0 == LoopAnnotation::Vectorize && a1 == LoopAnnotation::Serial) {
        for (SplitDirective &sp : fs->stages[0].splits) {
            if (sp.inner_var == v1 && !sp.is_rvar) {
                sp.factor = (std::max)(sp.factor, cegar_lanes(node, hw_model));
                set_loop_annotation(fs->stages[0], v0, LoopAnnotation::Serial);
                set_loop_annotation(fs->stages[0], v1, LoopAnnotation::Vectorize);
                emit_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
                break;
            }
        }
    } else if (a0 != LoopAnnotation::Vectorize) {
        emit_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
    }
}

void propose_cegar_utilization_moves(const ScheduleTree &base_tree,
                                     const FuncNode &node,
                                     const FuncProfileMetrics &metrics,
                                     const HardwareModel &hw_model,
                                     const SearchTuningConfig &stune,
                                     std::vector<ScheduleMove> &out) {
    if (node.is_extern || hw_model.caps.is_gpu) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement != PlacementKind::ComputeRoot || orig->stages.empty()) {
        return;
    }

    const HardwareProfile &hw = hw_model.raw_profile;
    const int eff_threads = (std::max)(1, hw.core_topology.effective_threads());
    if (eff_threads <= 1) {
        return;
    }

    const double eta = metrics.avg_active_threads > 0.0 ?
                           (metrics.avg_active_threads / static_cast<double>(eff_threads)) :
                           1.0;
    const bool underutilized = (eta < stune.cegar_low_utilization_ratio) ||
                               (metrics.parallel_tasks > 0 &&
                                static_cast<int>(metrics.parallel_tasks) < 2 * eff_threads);
    if (!underutilized) {
        return;
    }

    const StageScheduleSpec &st0 = orig->stages[0];
    if (st0.fuses.empty() && st0.reorder_vars.size() >= 3) {
        const std::string &v_inner = st0.reorder_vars[st0.reorder_vars.size() - 2];
        const std::string &v_outer = st0.reorder_vars.back();
        const LoopAnnotation a_inner = get_loop_annotation(st0, v_inner);
        const LoopAnnotation a_outer = get_loop_annotation(st0, v_outer);
        if (a_inner == LoopAnnotation::Serial &&
            (a_outer == LoopAnnotation::Parallel || a_outer == LoopAnnotation::Serial) &&
            !is_var_referenced_externally(base_tree, node.name, v_inner) &&
            !is_var_referenced_externally(base_tree, node.name, v_outer)) {
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                StageScheduleSpec &mst = fs->stages[0];
                const std::string par_fused = v_outer + "_cegar_par";
                set_loop_annotation(mst, v_outer, LoopAnnotation::Serial);
                mst.fuses.push_back(FuseDirective{v_inner, v_outer, par_fused});
                mst.reorder_vars.pop_back();
                mst.reorder_vars.back() = par_fused;
                set_loop_annotation(mst, par_fused, LoopAnnotation::Parallel);
                emit_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
            }
        }
    }

    if (st0.stage_index == 0 && !hw_model.caps.sanitizer_active) {
        for (size_t sp_i = 0; sp_i < st0.splits.size(); ++sp_i) {
            const SplitDirective &sp = st0.splits[sp_i];
            if (sp.is_rvar || sp.tail != TailStrategy::GuardWithIf) {
                continue;
            }
            int64_t dim_ext = 0;
            for (const DimBound &db : node.root_bounds) {
                if (db.var == sp.old_var) {
                    dim_ext = db.extent_est;
                    break;
                }
            }
            if (dim_ext < 2 * static_cast<int64_t>(sp.factor)) {
                continue;
            }
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                fs->stages[0].splits[sp_i].tail = TailStrategy::ShiftInwards;
                emit_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
            }
        }
    }

    const int elem_bytes = (std::max)(1, !node.output_types.empty() ? node.output_types[0].bytes() : 4);
    const int natural_v = (std::max)(2, cegar_lanes(node, hw_model));
    const int cache_line_elems =
        (std::max)(natural_v,
                   (hw.cache_hierarchy.cache_line_bytes > 0 ?
                        hw.cache_hierarchy.cache_line_bytes :
                        64) /
                       elem_bytes);
    if (!node.is_output && !node.root_bounds.empty() && orig->align_modulus < cache_line_elems) {
        ScheduleTree cand = base_tree;
        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
            fs->align_dim_var =
                !fs->storage_order.empty() ? fs->storage_order[0] : node.root_bounds[0].var;
            fs->align_modulus = cache_line_elems;
            emit_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
        }
    }
}

void propose_cegar_vector_register_moves(const ScheduleTree &base_tree,
                                         const FuncNode &node,
                                         const FuncProfileMetrics &metrics,
                                         const HardwareModel &hw_model,
                                         const SearchTuningConfig &stune,
                                         double alu_per_byte,
                                         std::vector<ScheduleMove> &out) {
    if (node.is_extern) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement == PlacementKind::ComputeInline || orig->stages.empty()) {
        return;
    }

    const bool is_gpu = hw_model.caps.is_gpu;
    const bool is_scalarized =
        !is_gpu && (metrics.vector_loads == 0 && metrics.vector_stores == 0 && metrics.scalar_stores > 0);
    const bool high_alu = (metrics.bytes_loaded + metrics.bytes_stored > 0) &&
                          (alu_per_byte > stune.cegar_high_alu_per_byte);
    if (!is_scalarized && !high_alu) {
        return;
    }

    if (is_scalarized && !node.is_output &&
        orig->placement == PlacementKind::ComputeAt &&
        !orig->compute_at_func.empty() && !orig->compute_at_var.empty()) {
        const FuncScheduleSpec *cons = base_tree.find_func(orig->compute_at_func);
        if (cons != nullptr && !cons->stages.empty()) {
            const auto &rvars = cons->stages[0].reorder_vars;
            auto it = std::find(rvars.begin(), rvars.end(), orig->compute_at_var);
            if (it != rvars.end() && (it + 1) != rvars.end()) {
                const std::string outer_var = *(it + 1);
                if (!is_fused_source_var(cons->stages[0], outer_var)) {
                    ScheduleTree cand = base_tree;
                    clear_compute_with_links(cand, node.name);
                    if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                        fs->placement = PlacementKind::StoreAtComputeAt;
                        fs->store_at_func = orig->compute_at_func;
                        fs->store_at_var = rvars.back();
                        fs->compute_at_var = outer_var;
                        fs->hoist_storage = true;
                        fs->memory_type = MemoryType::Auto;
                        emit_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id,
                                  {node.name, orig->compute_at_func});
                    }
                }
            }
        }
    }

    if (is_gpu) {
        return;
    }

    const int natural_v = (std::max)(2, cegar_lanes(node, hw_model));
    const StageScheduleSpec &st0 = orig->stages[0];
    for (size_t sp_i = 0; sp_i < st0.splits.size(); ++sp_i) {
        const SplitDirective &sp = st0.splits[sp_i];
        if (sp.is_rvar || get_loop_annotation(st0, sp.inner_var) != LoopAnnotation::Vectorize ||
            sp.factor <= natural_v || min_downstream_split_factor(st0, sp.inner_var) != 1) {
            continue;
        }
        ScheduleTree cand = base_tree;
        clear_compute_with_links(cand, node.name);
        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
            fs->stages[0].splits[sp_i].factor = natural_v;
            if (fs->tile_x == sp.factor) {
                fs->tile_x = natural_v;
            }
            emit_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
        }
        break;
    }
}

void propose_cegar_locality_moves(const ScheduleTree &base_tree,
                                  const FuncNode &node,
                                  const FuncProfileMetrics &metrics,
                                  const HardwareModel &hw_model,
                                  const SearchTuningConfig &stune,
                                  double alu_per_byte,
                                  std::vector<ScheduleMove> &out) {
    if (node.is_extern || hw_model.caps.is_gpu) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement != PlacementKind::ComputeRoot || orig->stages.empty()) {
        return;
    }
    if (metrics.bytes_loaded + metrics.bytes_stored == 0 ||
        alu_per_byte >= stune.cegar_low_alu_per_byte) {
        return;
    }

    const int natural_v = (std::max)(2, cegar_lanes(node, hw_model));
    if (node.root_bounds.empty() || node.root_bounds[0].extent_est < natural_v * 32) {
        return;
    }

    const StageScheduleSpec &st0 = orig->stages[0];
    const std::string &x_var = node.root_bounds[0].var;
    for (size_t sp_i = 0; sp_i < st0.splits.size(); ++sp_i) {
        const SplitDirective &sp = st0.splits[sp_i];
        if (sp.is_rvar || sp.old_var != x_var ||
            get_loop_annotation(st0, sp.inner_var) != LoopAnnotation::Vectorize ||
            is_fused_source_var(st0, sp.outer_var) ||
            is_var_referenced_externally(base_tree, node.name, sp.outer_var)) {
            continue;
        }
        const int sub_factor = (std::max)(2, stune.cegar_l2_subtile_factor);
        if (node.root_bounds[0].extent_est >= static_cast<int64_t>(sp.factor * sub_factor * 2)) {
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                StageScheduleSpec &mst = fs->stages[0];
                const std::string x_out = sp.outer_var + "_l2o";
                split_loop_in_place(mst, sp.outer_var, x_out, sp.outer_var + "_l2i", sub_factor,
                                    st0.stage_index == 0 ? TailStrategy::ShiftInwards : TailStrategy::GuardWithIf,
                                    /*is_rvar=*/false);
                for (LoopBinding &lb : mst.bindings) {
                    if (lb.var == sp.outer_var && lb.annotation == LoopAnnotation::Parallel) {
                        lb.var = x_out;
                    }
                }
                fs->tile_x = sp.factor * sub_factor;
                emit_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
            }
        }
        break;
    }
}

// Loop levels the LCA ladder steps a ComputeAt Func outward / inward from its current anchor.
constexpr int kMaxLcaOutwardSteps = 3;
constexpr int kMaxLcaInwardSteps = 2;

// When profiling shows `node` recomputes too much, hoists it outward: stores it one loop out
// (`StoreAtComputeAt`, CPU) or moves it back to root using `baseline_tree`'s spec when possible.
void propose_outward_hoist(const ScheduleTree &base_tree,
                           const ScheduleTree *baseline_tree,
                           const FuncNode &node,
                           const FuncScheduleSpec &orig,
                           const FuncProfileMetrics &metrics,
                           bool is_gpu,
                           const SearchTuningConfig &stune,
                           std::vector<ScheduleMove> &out) {
    if (node.is_output || node.is_extern || metrics.points_required_at_root == 0 ||
        !(static_cast<double>(metrics.points_computed) >
          stune.cegar_recompute_ratio * static_cast<double>(metrics.points_required_at_root))) {
        return;
    }
    if (orig.placement == PlacementKind::ComputeAt &&
        !orig.compute_at_func.empty() && !orig.compute_at_var.empty() && !is_gpu) {
        const FuncScheduleSpec *cons = base_tree.find_func(orig.compute_at_func);
        if (cons != nullptr && !cons->stages.empty()) {
            const auto &rvars = cons->stages[0].reorder_vars;
            auto it = std::find(rvars.begin(), rvars.end(), orig.compute_at_var);
            if (it != rvars.end() && (it + 1) != rvars.end()) {
                const std::string outer_store_var = *(it + 1);
                if (!is_fused_source_var(cons->stages[0], outer_store_var)) {
                    ScheduleTree cand = base_tree;
                    clear_compute_with_links(cand, node.name);
                    if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                        fs->placement = PlacementKind::StoreAtComputeAt;
                        fs->store_at_func = orig.compute_at_func;
                        fs->store_at_var = outer_store_var;
                        fs->hoist_storage = true;
                        if (fs->memory_type == MemoryType::Stack ||
                            fs->memory_type == MemoryType::Register) {
                            fs->memory_type = MemoryType::Auto;
                        }
                        emit_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id,
                                  {node.name, orig.compute_at_func});
                    }
                }
            }
        }
    }
    if (orig.placement != PlacementKind::ComputeRoot && baseline_tree != nullptr) {
        if (const FuncScheduleSpec *root_tmpl = baseline_tree->find_func(node.name)) {
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            std::set<std::string> mutated = {node.name};
            if (!orig.compute_at_func.empty()) {
                mutated.insert(orig.compute_at_func);
            }
            if (!has_upstream_attached_producers(cand, node.name)) {
                if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                    *fs = *root_tmpl;
                    emit_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id,
                              std::move(mutated));
                }
            } else if (!is_gpu && !orig.stages.empty()) {
                if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                    clear_placement_anchors(*fs);
                    fs->memory_type = MemoryType::Auto;
                    if (!fs->stages[0].reorder_vars.empty()) {
                        const std::string &outermost = fs->stages[0].reorder_vars.back();
                        if (get_loop_annotation(fs->stages[0], outermost) == LoopAnnotation::Serial) {
                            set_loop_annotation(fs->stages[0], outermost, LoopAnnotation::Parallel);
                        }
                    }
                    emit_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id,
                              std::move(mutated));
                }
            }
        }
    }
}

// When profiling shows computing `node` one loop deeper grows its work only a little, moves its
// `compute_at` one legal loop inward (or fuses a single-consumer root Func at that consumer's
// outermost loop on CPU).
void propose_inward_fusion_step(const ScheduleTree &base_tree,
                                const FuncNode &node,
                                const FuncScheduleSpec &orig,
                                const FuncProfileMetrics &metrics,
                                bool is_gpu,
                                const SearchTuningConfig &stune,
                                std::vector<ScheduleMove> &out) {
    const uint64_t prod_req = (std::max)(uint64_t{1}, metrics.points_required_at_production);
    if (node.is_output || node.is_extern || metrics.points_required_inwards == 0 ||
        !(static_cast<double>(metrics.points_required_inwards) <=
          stune.cegar_inward_max_growth * static_cast<double>(prod_req))) {
        return;
    }
    if ((orig.placement == PlacementKind::ComputeAt ||
         orig.placement == PlacementKind::StoreAtComputeAt) &&
        !orig.compute_at_func.empty() && !orig.compute_at_var.empty()) {
        if (const FuncScheduleSpec *cons = base_tree.find_func(orig.compute_at_func)) {
            bool pushed_inward = false;
            for (const StageScheduleSpec &cst : cons->stages) {
                const auto &rvars = cst.reorder_vars;
                auto it = std::find(rvars.begin(), rvars.end(), orig.compute_at_var);
                if (it == rvars.end() || it == rvars.begin()) {
                    continue;
                }
                for (auto cand_it = it - 1;; --cand_it) {
                    const std::string &deeper_var = *cand_it;
                    const LoopAnnotation ann = get_loop_annotation(cst, deeper_var);
                    const bool legal_cpu =
                        (ann != LoopAnnotation::Vectorize && ann != LoopAnnotation::GPULane);
                    const bool legal_gpu =
                        !is_gpu || (ann != LoopAnnotation::GPUThread && ann != LoopAnnotation::GPULane);
                    if (legal_cpu && legal_gpu && !is_fused_source_var(cst, deeper_var)) {
                        ScheduleTree cand = base_tree;
                        clear_compute_with_links(cand, node.name);
                        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                            fs->compute_at_var = deeper_var;
                            emit_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id,
                                      {node.name, orig.compute_at_func});
                            pushed_inward = true;
                        }
                        break;
                    }
                    if (cand_it == rvars.begin()) {
                        break;
                    }
                }
                if (pushed_inward) {
                    break;
                }
            }
        }
    } else if (orig.placement == PlacementKind::ComputeRoot &&
               !is_hard_semantic_cut_node(node) && node.consumers.size() == 1 && !is_gpu) {
        const std::string &cons_name = node.consumers[0];
        const FuncScheduleSpec *cons = base_tree.find_func(cons_name);
        if (cons != nullptr && cons->placement != PlacementKind::ComputeInline &&
            !cons->stages.empty() && cons->stages[0].reorder_vars.size() >= 2) {
            const std::string &outer_var = cons->stages[0].reorder_vars.back();
            const LoopAnnotation ann = get_loop_annotation(cons->stages[0], outer_var);
            if (ann != LoopAnnotation::Vectorize && !is_fused_source_var(cons->stages[0], outer_var)) {
                ScheduleTree cand = base_tree;
                clear_compute_with_links(cand, node.name);
                if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                    fs->placement = PlacementKind::ComputeAt;
                    fs->compute_at_func = cons_name;
                    fs->compute_at_var = outer_var;
                    fs->hoist_storage = true;
                    if (ann == LoopAnnotation::Parallel) {
                        for (StageScheduleSpec &st : fs->stages) {
                            for (LoopBinding &lb : st.bindings) {
                                if (lb.annotation == LoopAnnotation::Parallel) {
                                    lb.annotation = LoopAnnotation::Serial;
                                }
                            }
                        }
                    }
                    emit_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id,
                              {node.name, cons_name});
                }
            }
        }
    }
}

// Steps a `compute_at` Func up to `kMaxLcaOutwardSteps` loops outward and `kMaxLcaInwardSteps`
// loops inward along its host's loop nest.
void propose_lca_ladder(const ScheduleTree &base_tree,
                        const FuncNode &node,
                        const FuncScheduleSpec &orig,
                        bool is_gpu,
                        std::vector<ScheduleMove> &out) {
    const FuncScheduleSpec *cons = base_tree.find_func(orig.compute_at_func);
    if (cons == nullptr) {
        return;
    }
    for (const StageScheduleSpec &cst : cons->stages) {
        const auto &rvars = cst.reorder_vars;
        auto it = std::find(rvars.begin(), rvars.end(), orig.compute_at_var);
        if (it == rvars.end()) {
            continue;
        }
        const int cur_pos = static_cast<int>(std::distance(rvars.begin(), it));
        int outward_added = 0;
        for (int k = cur_pos + 1; k < static_cast<int>(rvars.size()) && outward_added < kMaxLcaOutwardSteps; ++k) {
            const std::string &outer_v = rvars[static_cast<size_t>(k)];
            if (is_fused_source_var(cst, outer_v)) {
                continue;
            }
            const LoopAnnotation ann = get_loop_annotation(cst, outer_v);
            if (ann == LoopAnnotation::Vectorize || ann == LoopAnnotation::GPULane) {
                continue;
            }
            if (is_gpu && ann == LoopAnnotation::GPUBlock) {
                bool has_inner_gpu_block = false;
                for (int bk = 0; bk < k; ++bk) {
                    if (get_loop_annotation(cst, rvars[static_cast<size_t>(bk)]) ==
                        LoopAnnotation::GPUBlock) {
                        has_inner_gpu_block = true;
                        break;
                    }
                }
                if (has_inner_gpu_block) {
                    continue;
                }
            }
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                fs->placement = PlacementKind::ComputeAt;
                fs->compute_at_var = outer_v;
                fs->store_at_func.clear();
                fs->store_at_var.clear();
                fs->fold_storage.reset();
                fs->bound_extents.clear();
                fs->hoist_storage = !is_gpu;
                fs->memory_type = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
                emit_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id,
                          {node.name, orig.compute_at_func});
                ++outward_added;
            }
        }
        int inward_added = 0;
        for (int k = cur_pos - 1; k >= 0 && inward_added < kMaxLcaInwardSteps; --k) {
            const std::string &inner_v = rvars[static_cast<size_t>(k)];
            if (is_fused_source_var(cst, inner_v)) {
                continue;
            }
            const LoopAnnotation ann = get_loop_annotation(cst, inner_v);
            if (ann == LoopAnnotation::Vectorize || ann == LoopAnnotation::GPULane ||
                ann == LoopAnnotation::Unroll) {
                continue;
            }
            if (is_gpu && ann == LoopAnnotation::GPUThread &&
                (orig.memory_type == MemoryType::Register || node.stages.size() >= 2)) {
                continue;
            }
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                fs->compute_at_var = inner_v;
                fs->bound_extents.clear();
                if (is_gpu && ann == LoopAnnotation::GPUThread) {
                    fs->memory_type = MemoryType::Auto;
                } else if (fs->memory_type == MemoryType::Stack ||
                           fs->memory_type == MemoryType::Register) {
                    fs->memory_type = MemoryType::Auto;
                }
                emit_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id,
                          {node.name, orig.compute_at_func});
                ++inward_added;
            }
        }
        break;
    }
}

// Fuses a root Func read by a single consumer at that consumer's outermost parallel (CPU) or
// GPU block loop.
void propose_root_to_parallel_anchor(const ScheduleTree &base_tree,
                                     const FuncGraphInfo &dag,
                                     const FuncNode &node,
                                     bool is_gpu,
                                     std::vector<ScheduleMove> &out) {
    const auto sites = collect_effective_read_sites(dag, base_tree, node.topo_index);
    if (sites.empty()) {
        return;
    }
    const int first_cons_idx = sites[0].first;
    for (const auto &[c_idx, _] : sites) {
        if (c_idx != first_cons_idx) {
            return;
        }
    }
    const std::string &cons_name = dag.nodes[first_cons_idx].name;
    const FuncScheduleSpec *cons = base_tree.find_func(cons_name);
    if (cons == nullptr || cons->placement == PlacementKind::ComputeInline || cons->stages.empty()) {
        return;
    }
    for (int k = static_cast<int>(cons->stages[0].reorder_vars.size()) - 1; k >= 0; --k) {
        const std::string &cand_v = cons->stages[0].reorder_vars[static_cast<size_t>(k)];
        const LoopAnnotation ann = get_loop_annotation(cons->stages[0], cand_v);
        if ((!is_gpu && ann == LoopAnnotation::Parallel) ||
            (is_gpu && ann == LoopAnnotation::GPUBlock)) {
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                fs->placement = PlacementKind::ComputeAt;
                fs->compute_at_func = cons_name;
                fs->compute_at_var = cand_v;
                fs->hoist_storage = !is_gpu;
                fs->memory_type = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
                emit_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id,
                          {node.name, cons_name});
            }
            break;
        }
    }
}

void propose_placement_and_lca_moves(const ScheduleTree &base_tree,
                                     const ScheduleTree *baseline_tree,
                                     const FuncGraphInfo &dag,
                                     const FuncNode &node,
                                     const FuncProfileMetrics &metrics,
                                     const HardwareModel &hw_model,
                                     const SearchTuningConfig &stune,
                                     std::vector<ScheduleMove> &out) {
    const bool is_gpu = hw_model.caps.is_gpu;
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr) {
        return;
    }

    propose_outward_hoist(base_tree, baseline_tree, node, *orig, metrics, is_gpu, stune, out);
    propose_inward_fusion_step(base_tree, node, *orig, metrics, is_gpu, stune, out);

    const bool hard_cut = node.is_output || node.is_extern || node.pyramid_octave >= 1 ||
                          node.cut_reason == CutReason::MultiscaleBoundary ||
                          node.cut_reason == CutReason::HistogramScatter ||
                          node.cut_reason == CutReason::SequentialRecurrence ||
                          node.cut_reason == CutReason::DataDependentGather;
    if (hard_cut || orig->placement == PlacementKind::ComputeInline) {
        return;
    }

    if ((orig->placement == PlacementKind::ComputeAt ||
         orig->placement == PlacementKind::StoreAtComputeAt) &&
        !orig->compute_at_func.empty() && !orig->compute_at_var.empty()) {
        propose_lca_ladder(base_tree, node, *orig, is_gpu, out);
    } else if (orig->placement == PlacementKind::ComputeRoot) {
        propose_root_to_parallel_anchor(base_tree, dag, node, is_gpu, out);
    }
}

// GPU thread block of each `SplitCone` clone a soft-cut move adds.
constexpr int kCloneBlockX = 16;
constexpr int kCloneBlockY = 8;

// `focus_node`, then its producers and their producers (first-seen order, no duplicates).
std::vector<int> collect_clone_candidates(const FuncGraphInfo &dag, const FuncNode &focus_node) {
    std::vector<int> candidate_indices = {focus_node.topo_index};
    std::set<int> seen_cand = {focus_node.topo_index};
    for (const std::string &pname : focus_node.producers) {
        if (const FuncNode *pn = dag.find_node(pname)) {
            if (seen_cand.insert(pn->topo_index).second) {
                candidate_indices.push_back(pn->topo_index);
            }
            for (const std::string &gpname : pn->producers) {
                if (const FuncNode *gpn = dag.find_node(gpname)) {
                    if (seen_cand.insert(gpn->topo_index).second) {
                        candidate_indices.push_back(gpn->topo_index);
                    }
                }
            }
        }
    }
    return candidate_indices;
}

// The loop a `SplitCone` clone of `pnode` is computed at for one consumer branch: the root Func
// hosting `direct_caller` and its outermost parallel (CPU) or GPU block loop, plus the serial loop
// just inside it on CPU.
struct BranchTarget {
    std::string direct_caller;
    int host_idx = -1;
    std::string outer_var;
    std::string inner_var;
};

// Resolves one `BranchTarget` per consumer of `pnode`, sorted by descending host index. Fails
// unless every consumer resolves to a single root host and there are at least two hosts.
bool resolve_branch_targets(const ScheduleTree &base_tree,
                            const FuncGraphInfo &dag,
                            const FuncNode &pnode,
                            bool is_gpu,
                            std::vector<BranchTarget> &branches) {
    std::set<int> distinct_hosts;
    for (const std::string &dc_name : pnode.consumers) {
        const FuncNode *dc_node = dag.find_node(dc_name);
        if (!dc_node || is_extern_func(*dc_node)) {
            return false;
        }
        std::vector<int> q = {dc_node->topo_index};
        std::set<int> visited;
        std::set<int> root_hosts;
        while (!q.empty()) {
            const int cur = q.back();
            q.pop_back();
            if (!visited.insert(cur).second) {
                continue;
            }
            const FuncScheduleSpec &cs = base_tree.funcs[cur];
            if (cs.placement == PlacementKind::ComputeInline) {
                for (const std::string &nxt : dag.nodes[cur].consumers) {
                    if (const FuncNode *nn = dag.find_node(nxt)) {
                        q.push_back(nn->topo_index);
                    }
                }
            } else if ((cs.placement == PlacementKind::ComputeAt ||
                        cs.placement == PlacementKind::StoreAtComputeAt) &&
                       !cs.compute_at_func.empty()) {
                if (const FuncNode *an = dag.find_node(cs.compute_at_func)) {
                    q.push_back(an->topo_index);
                }
            } else if (cs.placement == PlacementKind::ComputeRoot) {
                root_hosts.insert(cur);
            }
        }
        if (root_hosts.size() != 1) {
            return false;
        }
        const int h_idx = *root_hosts.begin();
        const FuncScheduleSpec &h_spec = base_tree.funcs[h_idx];
        if (is_extern_func(dag.nodes[h_idx]) || h_spec.stages.empty() ||
            h_spec.placement != PlacementKind::ComputeRoot) {
            return false;
        }
        std::string outer_v;
        std::string inner_v;
        size_t host_stage_idx = 0;
        if (dc_name == dag.nodes[h_idx].name) {
            for (const EdgeFootprint &ef : dag.nodes[h_idx].incoming_edges) {
                if (ef.producer_name == pnode.name && ef.consumer_stage >= 0 &&
                    static_cast<size_t>(ef.consumer_stage) < h_spec.stages.size()) {
                    host_stage_idx = static_cast<size_t>(ef.consumer_stage);
                    break;
                }
            }
        }
        const StageScheduleSpec &hst0 = h_spec.stages[host_stage_idx];
        for (int k = static_cast<int>(hst0.reorder_vars.size()) - 1; k >= 0; --k) {
            const std::string &vn = hst0.reorder_vars[static_cast<size_t>(k)];
            const LoopAnnotation ann = get_loop_annotation(hst0, vn);
            if ((is_gpu && ann == LoopAnnotation::GPUBlock) ||
                (!is_gpu && ann == LoopAnnotation::Parallel)) {
                outer_v = vn;
                if (!is_gpu && k >= 1 &&
                    get_loop_annotation(hst0, hst0.reorder_vars[static_cast<size_t>(k - 1)]) ==
                        LoopAnnotation::Serial) {
                    inner_v = hst0.reorder_vars[static_cast<size_t>(k - 1)];
                }
                break;
            }
        }
        if (outer_v.empty()) {
            return false;
        }
        distinct_hosts.insert(h_idx);
        branches.push_back(BranchTarget{dc_name, h_idx, outer_v, inner_v});
    }
    if (distinct_hosts.size() < 2) {
        return false;
    }
    std::stable_sort(branches.begin(), branches.end(),
                     [](const BranchTarget &a, const BranchTarget &b) {
                         return a.host_idx > b.host_idx;
                     });
    return true;
}

// Copies `base_tree` with `pnode` prepared for cloning: Funcs computed inside `pnode` are inlined
// and every branch but the first (the primary, which keeps `pnode` itself) gets a `SplitCone`
// clone at its host loop. Adds the clone hosts to `mutated`.
ScheduleTree build_clone_cone_tree(const ScheduleTree &base_tree,
                                   const FuncGraphInfo &dag,
                                   const FuncNode &pnode,
                                   const std::vector<BranchTarget> &branches,
                                   bool is_gpu,
                                   int v_lanes,
                                   std::set<std::string> &mutated) {
    ScheduleTree cand = base_tree;
    clear_compute_with_links(cand, pnode.name);
    for (size_t ui = 0; ui < cand.funcs.size(); ++ui) {
        FuncScheduleSpec &ufs = cand.funcs[ui];
        if ((ufs.placement == PlacementKind::ComputeAt ||
             ufs.placement == PlacementKind::StoreAtComputeAt) &&
            (ufs.compute_at_func == pnode.name || ufs.store_at_func == pnode.name)) {
            clear_compute_with_links(cand, dag.nodes[ui].name);
            ufs.placement = PlacementKind::ComputeInline;
            ufs.stages.clear();
        }
    }
    FuncScheduleSpec *fs = cand.find_func(pnode.name);
    if (!fs) {
        return cand;
    }
    for (size_t bi = 1; bi < branches.size(); ++bi) {
        const BranchTarget &br = branches[bi];
        VirtualStageSpec ci;
        ci.kind = VirtualNodeKind::SplitCone;
        ci.consumer_funcs.push_back(br.direct_caller);
        ci.anchor_func = dag.nodes[br.host_idx].name;
        if (!is_gpu && !br.inner_var.empty()) {
            ci.store_at_var = br.outer_var;
            ci.compute_at_var = br.inner_var;
            ci.hoist_storage = true;
        } else {
            ci.compute_at_var = br.outer_var;
            ci.hoist_storage = !is_gpu;
        }
        ci.memory_type = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
        ci.vec_lanes = v_lanes;
        ci.bx = kCloneBlockX;
        ci.by = kCloneBlockY;
        fs->virtual_nodes.push_back(std::move(ci));
        mutated.insert(dag.nodes[br.host_idx].name);
    }
    return cand;
}

// Moves the primary branch's `pnode` (`fs`) into its host: next to the direct caller when that is
// already fused in the host, else at the host's parallel / block loop, with a fresh vectorized
// (CPU) or thread-mapped (GPU) stage-0 loop nest.
void place_primary_clone(FuncScheduleSpec &fs,
                         const ScheduleTree &base_tree,
                         const FuncGraphInfo &dag,
                         const FuncNode &pnode,
                         const BranchTarget &prim,
                         bool is_gpu,
                         int v_lanes) {
    const FuncScheduleSpec &prim_dc_spec = base_tree.funcs[dag.find_node(prim.direct_caller)->topo_index];
    const bool prim_dc_fused_in_host =
        ((prim_dc_spec.placement == PlacementKind::ComputeAt ||
          prim_dc_spec.placement == PlacementKind::StoreAtComputeAt) &&
         prim_dc_spec.compute_at_func == dag.nodes[prim.host_idx].name &&
         !prim_dc_spec.compute_at_var.empty());
    if (prim_dc_fused_in_host) {
        fs.placement = PlacementKind::ComputeAt;
        fs.compute_at_func = dag.nodes[prim.host_idx].name;
        fs.compute_at_var = prim_dc_spec.compute_at_var;
        fs.store_at_func.clear();
        fs.store_at_var.clear();
        fs.hoist_storage = !is_gpu;
        fs.memory_type = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
    } else if (!is_gpu && !prim.inner_var.empty()) {
        fs.placement = PlacementKind::StoreAtComputeAt;
        fs.store_at_func = dag.nodes[prim.host_idx].name;
        fs.store_at_var = prim.outer_var;
        fs.compute_at_func = dag.nodes[prim.host_idx].name;
        fs.compute_at_var = prim.inner_var;
        fs.hoist_storage = true;
        fs.memory_type = MemoryType::Auto;
    } else {
        fs.placement = PlacementKind::ComputeAt;
        fs.compute_at_func = dag.nodes[prim.host_idx].name;
        fs.compute_at_var = prim.outer_var;
        fs.hoist_storage = !is_gpu;
        fs.memory_type = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
    }

    const std::vector<std::string> p_vars = get_pure_storage_args(pnode);
    if (!p_vars.empty()) {
        StageScheduleSpec clean_st;
        clean_st.stage_index = 0;
        clean_st.reorder_vars = p_vars;
        if (!is_gpu && v_lanes > 1) {
            split_loop_in_place(clean_st, p_vars[0], "pg_vxo", "pg_vxi", v_lanes, TailStrategy::GuardWithIf,
                                /*is_rvar=*/false);
            set_loop_annotation(clean_st, "pg_vxi", LoopAnnotation::Vectorize);
        } else if (is_gpu) {
            for (size_t d = 0; d < (std::min)(size_t{2}, p_vars.size()); ++d) {
                set_loop_annotation(clean_st, p_vars[d], LoopAnnotation::GPUThread);
            }
        }
        fs.stages = {std::move(clean_st)};
        fs.tile_x = v_lanes;
        fs.tile_y = 1;
        fs.unroll_factor = 1;
    }
    fs.est_roofline_ns *= 0.25;
}

void propose_soft_cut_clone_in_moves(const ScheduleTree &base_tree,
                                     const FuncGraphInfo &dag,
                                     const FuncNode &focus_node,
                                     const HardwareModel &hw_model,
                                     const GrammarTuningConfig &gtune,
                                     std::vector<ScheduleMove> &out) {
    if (gtune.clone_in_max_consumers < 2) {
        return;
    }

    const std::vector<int> candidate_indices = collect_clone_candidates(dag, focus_node);

    const bool is_gpu = hw_model.caps.is_gpu;
    const HardwareProfile &hw = hw_model.raw_profile;
    const double ridge = (std::max)(1.0, hw.memory_system.ridge_point_flops_per_byte);

    for (int p_idx : candidate_indices) {
        if (p_idx < 0 || p_idx >= static_cast<int>(dag.nodes.size())) {
            continue;
        }
        const FuncNode &pnode = dag.nodes[p_idx];
        const FuncScheduleSpec *orig = base_tree.find_func(pnode.name);
        if (!orig || orig->placement != PlacementKind::ComputeRoot ||
            orig->has_lock(ScheduleLock::Placement) ||
            has_virtual_node(*orig, VirtualNodeKind::SplitCone) ||
            is_hard_semantic_cut_node(pnode) ||
            num_func_stages(pnode) != 1 ||
            any_outgoing_edge_has_gather(dag, pnode)) {
            continue;
        }
        bool non_inlineable_upstream = false;
        for (size_t ui = 0; ui < base_tree.funcs.size(); ++ui) {
            const FuncScheduleSpec &ufs = base_tree.funcs[ui];
            if ((ufs.placement == PlacementKind::ComputeAt ||
                 ufs.placement == PlacementKind::StoreAtComputeAt) &&
                (ufs.compute_at_func == pnode.name || ufs.store_at_func == pnode.name)) {
                if (!can_inline_func(dag.nodes[ui]) || ufs.has_lock(ScheduleLock::Placement)) {
                    non_inlineable_upstream = true;
                    break;
                }
            }
        }
        if (non_inlineable_upstream) {
            continue;
        }

        const size_t m = pnode.consumers.size();
        if (m < 2 || static_cast<int>(m) > gtune.clone_in_max_consumers) {
            continue;
        }
        const int64_t alu_ops = total_node_alu_ops(pnode);
        const double lhs_flops =
            static_cast<double>(m - 1) * static_cast<double>((std::max)(int64_t{1}, alu_ops));
        const double rhs_dram = ridge * static_cast<double>(m + 1) *
                                static_cast<double>((std::max)(1, pnode.bytes_per_point));
        if (lhs_flops >= rhs_dram) {
            continue;
        }

        std::vector<BranchTarget> branches;
        if (!resolve_branch_targets(base_tree, dag, pnode, is_gpu, branches)) {
            continue;
        }

        std::set<std::string> mutated = {pnode.name};
        const int v_lanes = is_gpu ? 1 : natural_vector_lanes(pnode, hw);
        ScheduleTree cand = build_clone_cone_tree(base_tree, dag, pnode, branches, is_gpu, v_lanes, mutated);
        FuncScheduleSpec *fs = cand.find_func(pnode.name);
        if (!fs) {
            continue;
        }

        const BranchTarget &prim = branches[0];
        const FuncNode &prim_dc = *dag.find_node(prim.direct_caller);
        const bool can_inline_prim = can_inline_func(pnode) && alu_ops <= gtune.max_inlined_ast_ops / 2;
        if (can_inline_prim) {
            int sites_in_dc = 0;
            for (const EdgeFootprint &ef : prim_dc.incoming_edges) {
                if (ef.producer_name == pnode.name) {
                    sites_in_dc += (std::max)(1, ef.call_site_count);
                }
            }
            const double inline_extra_flops =
                static_cast<double>((std::max)(0, sites_in_dc + static_cast<int>(m) - 2)) *
                static_cast<double>((std::max)(int64_t{1}, alu_ops));
            if (inline_extra_flops < rhs_dram) {
                ScheduleTree inline_cand = cand;
                if (FuncScheduleSpec *ifs = inline_cand.find_func(pnode.name)) {
                    ifs->placement = PlacementKind::ComputeInline;
                    ifs->stages.clear();
                    ifs->est_roofline_ns *= 0.1;
                    emit_move(out, "CloneSoftCutInline", pnode.name, std::move(inline_cand),
                              dag.nodes[prim.host_idx].subgraph_id, mutated, MovePriority::kSoftCutInline);
                }
            }
        }

        place_primary_clone(*fs, base_tree, dag, pnode, prim, is_gpu, v_lanes);
        mutated.insert(dag.nodes[prim.host_idx].name);
        emit_move(out, "CloneSoftCut", pnode.name, std::move(cand),
                  dag.nodes[prim.host_idx].subgraph_id, std::move(mutated), MovePriority::kSoftCutClone);
    }
}

void propose_never_partition_and_prefetch_moves(const ScheduleTree &base_tree,
                                                const FuncGraphInfo &dag,
                                                const TraceReport *trace,
                                                const FuncNode &node,
                                                const HardwareModel &hw_model,
                                                std::vector<ScheduleMove> &out) {
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (!orig || orig->placement == PlacementKind::ComputeInline || orig->stages.empty()) {
        return;
    }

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
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                fs->never_partition_all = true;
                emit_move(out, "ToggleNeverPartition", node.name, std::move(cand),
                          node.subgraph_id, {node.name});
            }
        }
    }

    if (!hw_model.caps.is_gpu && orig->placement == PlacementKind::ComputeRoot &&
        !orig->has_lock(ScheduleLock::Stages) && orig->stages[0].prefetches.empty()) {
        SimulatedStage sim = simulate_stage_loops(node, trace, orig->stages[0]);
        std::string scan_var;
        if (sim.valid && sim.inner_to_outer.size() >= 2) {
            for (const SimulatedLoop &sl : sim.inner_to_outer) {
                if (!sl.is_rvar && sl.annotation == LoopAnnotation::Serial && sl.total_extent_est >= 4) {
                    scan_var = sl.var;
                    break;
                }
            }
        }
        const uint64_t l1_bytes = hw_model.raw_profile.cache_hierarchy.l1d_bytes_per_core > 0 ?
                                      hw_model.raw_profile.cache_hierarchy.l1d_bytes_per_core :
                                      32768ULL;
        if (!scan_var.empty()) {
            for (const std::string &pname : node.producers) {
                const FuncNode *pn = dag.find_node(pname);
                const FuncScheduleSpec *ps = pn ? base_tree.find_func(pn->name) : nullptr;
                if (!pn || !ps || is_extern_func(*pn) || ps->placement != PlacementKind::ComputeRoot ||
                    static_cast<uint64_t>((std::max)(int64_t{0}, pn->estimated_root_bytes)) < l1_bytes) {
                    continue;
                }
                ScheduleTree cand = base_tree;
                if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                    fs->stages[0].prefetches.push_back(PrefetchSpec{pn->name, scan_var, scan_var, 2});
                    emit_move(out, "InjectPrefetch", node.name, std::move(cand),
                              node.subgraph_id, {node.name});
                }
                break;
            }
        }
    }
}

void propose_cross_cut_storage_order_moves(const ScheduleTree &base_tree,
                                           const FuncGraphInfo &dag,
                                           const FuncNode &node,
                                           std::vector<ScheduleMove> &out) {
    if (node.is_output || node.is_extern || node.root_bounds.size() < 2 || node.consumers.empty()) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (!orig || orig->placement != PlacementKind::ComputeRoot || orig->has_lock(ScheduleLock::Storage)) {
        return;
    }
    const std::vector<std::string> p_args = get_pure_storage_args(node);
    if (p_args.size() < 2) {
        return;
    }
    for (const std::string &cname : node.consumers) {
        const FuncNode *cn = dag.find_node(cname);
        if (!cn || cn->preferred_reuse_lane_dim < 1 ||
            static_cast<size_t>(cn->preferred_reuse_lane_dim) >= p_args.size()) {
            continue;
        }
        const int target_dim = cn->preferred_reuse_lane_dim;
        std::vector<std::string> new_order;
        new_order.reserve(p_args.size());
        new_order.push_back(p_args[static_cast<size_t>(target_dim)]);
        for (size_t d = 0; d < p_args.size(); ++d) {
            if (static_cast<int>(d) != target_dim) {
                new_order.push_back(p_args[d]);
            }
        }
        if (orig->storage_order == new_order) {
            continue;
        }
        ScheduleTree cand = base_tree;
        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
            fs->storage_order = std::move(new_order);
            fs->align_dim_var = fs->storage_order[0];
            emit_move(out, "AlignStorage", node.name, std::move(cand), node.subgraph_id, {node.name});
        }
        break;
    }
}

// One tiled pure axis of a Func's stage 0 that `propose_tile_axis_moves` halves and doubles.
struct TileAxis {
    std::string dim;
    // `tile_x` or `tile_y`, and the other one (for the GPU threads-per-block check).
    int FuncScheduleSpec::*tile;
    int FuncScheduleSpec::*cross_tile;
    // Split index the other axis already claimed (-1 for none).
    int skip_split;
    // Smallest factor when the split's inner loop is vectorized, and otherwise.
    int min_vectorized_factor;
    int min_factor;
    int max_factor;
    // Whether a new factor must stay a multiple of the splits nested inside this one.
    bool keep_inner_splits_divisible;
};

constexpr int kMaxTileXFactor = 1024;
constexpr int kMaxTileYFactor = 256;
// Lower bound on the GPU threads-per-block limit the tile moves respect.
constexpr int kMinGpuThreadsPerBlock = 64;

// Proposes halving and doubling the stage-0 split of `axis`. Returns the split's index, or -1.
int propose_tile_axis_moves(const ScheduleTree &base_tree,
                            const FuncScheduleSpec &orig,
                            const FuncNode &node,
                            const TileAxis &axis,
                            const HardwareModel &hw_model,
                            std::vector<ScheduleMove> &out) {
    const StageScheduleSpec &st0 = orig.stages[0];
    const int cur_tile = orig.*axis.tile;
    int split_idx = -1;
    for (size_t i = 0; i < st0.splits.size(); ++i) {
        if (static_cast<int>(i) == axis.skip_split) {
            continue;
        }
        const SplitDirective &sp = st0.splits[i];
        if (!sp.is_rvar && (sp.old_var == axis.dim || (cur_tile > 1 && sp.factor == cur_tile))) {
            split_idx = static_cast<int>(i);
            break;
        }
    }
    if (split_idx < 0) {
        return -1;
    }

    const SplitDirective &tile_sp = st0.splits[static_cast<size_t>(split_idx)];
    const int old_f = tile_sp.factor;
    const LoopAnnotation inner_ann = get_loop_annotation(st0, tile_sp.inner_var);
    const int inner_min = min_downstream_split_factor(st0, tile_sp.inner_var);
    const int min_f = (std::max)(inner_min, inner_ann == LoopAnnotation::Vectorize ?
                                                axis.min_vectorized_factor :
                                                axis.min_factor);

    for (int new_f : {(std::max)(1, old_f / 2), old_f * 2}) {
        if (new_f < min_f || new_f > axis.max_factor || new_f == old_f) {
            continue;
        }
        if (axis.keep_inner_splits_divisible && inner_min > 1 && (new_f % inner_min) != 0) {
            continue;
        }
        if (hw_model.caps.is_gpu && inner_ann == LoopAnnotation::GPUThread) {
            const int cross = (std::max)(1, orig.*axis.cross_tile);
            if (new_f * cross > (std::max)(kMinGpuThreadsPerBlock, hw_model.caps.max_gpu_workgroup_threads)) {
                continue;
            }
        }
        ScheduleTree cand = base_tree;
        clear_compute_with_links(cand, node.name);
        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
            fs->stages[0].splits[static_cast<size_t>(split_idx)].factor = new_f;
            fs->*axis.tile = new_f;
            if (new_f > old_f && fs->memory_type == MemoryType::Stack) {
                fs->memory_type = MemoryType::Auto;
            }
            if (fs->fold_storage.has_value() && fs->fold_storage->dim_var == axis.dim &&
                fs->fold_storage->factor > 0) {
                fs->fold_storage->factor = (std::max)(fs->fold_storage->factor, new_f * 2);
            }
            emit_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
        }
    }
    return split_idx;
}

void propose_active_stage_unroll_moves(const ScheduleTree &base_tree,
                                       const FuncScheduleSpec &orig,
                                       const FuncNode &node,
                                       bool only_rvar_splits,
                                       std::vector<ScheduleMove> &out) {
    const size_t target_stage_pos = orig.stages.size() > 1 ? (orig.stages.size() - 1) : 0;
    const StageScheduleSpec &active_st = orig.stages[target_stage_pos];

    int existing_unroll_split = -1;
    std::string existing_unroll_var;
    for (size_t i = 0; i < active_st.splits.size(); ++i) {
        const SplitDirective &sp = active_st.splits[i];
        if (only_rvar_splits && !sp.is_rvar) {
            continue;
        }
        if (get_loop_annotation(active_st, sp.inner_var) == LoopAnnotation::Unroll &&
            min_downstream_split_factor(active_st, sp.inner_var) == 1) {
            existing_unroll_split = static_cast<int>(i);
            existing_unroll_var = sp.inner_var;
            break;
        }
    }

    for (int u : {1, 2, 4}) {
        if (u == orig.unroll_factor) {
            continue;
        }
        if (existing_unroll_split >= 0) {
            ScheduleTree cand = base_tree;
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                StageScheduleSpec &st = fs->stages[target_stage_pos];
                if (u == 1) {
                    set_loop_annotation(st, existing_unroll_var, LoopAnnotation::Serial);
                } else {
                    st.splits[static_cast<size_t>(existing_unroll_split)].factor = u;
                    set_loop_annotation(st, existing_unroll_var, LoopAnnotation::Unroll);
                }
                fs->unroll_factor = u;
                emit_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
            }
            continue;
        }
        if (u <= 1) {
            continue;
        }
        for (const std::string &rv : active_st.reorder_vars) {
            if (get_loop_annotation(active_st, rv) != LoopAnnotation::Serial ||
                is_fused_source_var(active_st, rv) ||
                is_var_referenced_externally(base_tree, node.name, rv)) {
                continue;
            }
            bool is_rvar = false;
            bool is_seq_rvar = false;
            classify_stage_loop_rvar(node, active_st.stage_index, rv, is_rvar, is_seq_rvar);
            if (is_seq_rvar || (only_rvar_splits && !is_rvar)) {
                continue;
            }
            ScheduleTree cand = base_tree;
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                StageScheduleSpec &st = fs->stages[target_stage_pos];
                const std::string u_inner = rv + "_cd_ui";
                split_loop_in_place(st, rv, rv + "_cd_uo", u_inner, u, TailStrategy::GuardWithIf, is_rvar);
                set_loop_annotation(st, u_inner, LoopAnnotation::Unroll, is_rvar);
                fs->unroll_factor = u;
                emit_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
            }
            break;
        }
    }
}

void propose_tile_and_unroll_moves(const ScheduleTree &base_tree,
                                   const FuncNode &node,
                                   const HardwareModel &hw_model,
                                   std::vector<ScheduleMove> &out) {
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement == PlacementKind::ComputeInline || orig->stages.empty()) {
        return;
    }
    if (node.stages.empty() || node.stages[0].pure_dims.empty()) {
        return;
    }

    const int natural_v = cegar_lanes(node, hw_model);
    const bool is_gpu = hw_model.caps.is_gpu;
    bool has_gpu_block_reg_link = is_gpu && orig->memory_type == MemoryType::Register;
    if (is_gpu && !has_gpu_block_reg_link) {
        for (const FuncScheduleSpec &fs : base_tree.funcs) {
            if (fs.placement == PlacementKind::ComputeAt &&
                fs.compute_at_func == node.name &&
                fs.memory_type == MemoryType::Register) {
                has_gpu_block_reg_link = true;
                break;
            }
        }
    }
    if (!has_gpu_block_reg_link) {
        const TileAxis x_axis{node.stages[0].pure_dims[0].var, &FuncScheduleSpec::tile_x,
                              &FuncScheduleSpec::tile_y, /*skip_split=*/-1,
                              /*min_vectorized_factor=*/natural_v, /*min_factor=*/2, kMaxTileXFactor,
                              /*keep_inner_splits_divisible=*/true};
        const int tx_split_idx = propose_tile_axis_moves(base_tree, *orig, node, x_axis, hw_model, out);
        if (node.stages[0].pure_dims.size() >= 2) {
            const TileAxis y_axis{node.stages[0].pure_dims[1].var, &FuncScheduleSpec::tile_y,
                                  &FuncScheduleSpec::tile_x, tx_split_idx,
                                  /*min_vectorized_factor=*/1, /*min_factor=*/1, kMaxTileYFactor,
                                  /*keep_inner_splits_divisible=*/false};
            propose_tile_axis_moves(base_tree, *orig, node, y_axis, hw_model, out);
        }
    }
    propose_active_stage_unroll_moves(base_tree, *orig, node, has_gpu_block_reg_link, out);
}

class BottleneckRefinementTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "BottleneckRefinement";
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        std::vector<int> local_bottlenecks;
        const std::vector<int> *b_indices = ctx.bottleneck_indices;
        if (b_indices == nullptr) {
            if (ctx.telemetry == nullptr || ctx.telemetry->empty()) {
                return;
            }
            std::vector<std::pair<int, double>> ranked;
            for (const auto &[fname, m] : *ctx.telemetry) {
                if (const FuncNode *fn = ctx.dag.find_node(fname)) {
                    if (!fn->is_extern) {
                        ranked.emplace_back(fn->topo_index, m.time_ns + m.device_copy_time_ns);
                    }
                }
            }
            std::stable_sort(ranked.begin(), ranked.end(),
                             [](const auto &a, const auto &b) { return a.second > b.second; });
            const size_t keep = std::min<size_t>(
                static_cast<size_t>(std::max(1, ctx.tuning.search.nnls_top_bottlenecks)),
                ranked.size());
            for (size_t i = 0; i < keep; ++i) {
                local_bottlenecks.push_back(ranked[i].first);
            }
            b_indices = &local_bottlenecks;
        }

        const SearchTuningConfig &stune = ctx.tuning.search;
        for (size_t bi = 0; bi < b_indices->size(); ++bi) {
            const int b_idx = (*b_indices)[bi];
            if (b_idx < 0 || b_idx >= static_cast<int>(ctx.dag.nodes.size())) {
                continue;
            }
            const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(b_idx)];
            FuncProfileMetrics metrics;
            if (ctx.telemetry != nullptr) {
                auto mit = ctx.telemetry->find(node.name);
                if (mit != ctx.telemetry->end()) {
                    metrics = mit->second;
                }
            }

            aslog(2) << "ProfileGuided [Phase 4]: bottleneck #" << (bi + 1) << " '" << node.name
                     << "' (time=" << ((metrics.time_ns + metrics.device_copy_time_ns) * 1e-6)
                     << " ms)\n";

            const FuncScheduleSpec *cur_spec = base_tree.find_func(node.name);
            const bool lock_placement = cur_spec != nullptr && cur_spec->has_lock(ScheduleLock::Placement);
            const bool lock_stages = cur_spec != nullptr && cur_spec->has_lock(ScheduleLock::Stages);
            const bool lock_splits = cur_spec != nullptr && cur_spec->has_lock(ScheduleLock::SplitFactors);

            if (!lock_stages) {
                propose_gather_scatter_moves(base_tree, node, metrics, ctx.hw_model, out);
                const double alu_per_byte = estimate_func_alu_per_byte(node, metrics);
                propose_cegar_utilization_moves(base_tree, node, metrics, ctx.hw_model, stune, out);
                propose_cegar_vector_register_moves(
                    base_tree, node, metrics, ctx.hw_model, stune, alu_per_byte, out);
                propose_cegar_locality_moves(
                    base_tree, node, metrics, ctx.hw_model, stune, alu_per_byte, out);
            }
            if (!lock_placement) {
                propose_placement_and_lca_moves(
                    base_tree, ctx.baseline_tree, ctx.dag, node, metrics, ctx.hw_model, stune, out);
                propose_soft_cut_clone_in_moves(
                    base_tree, ctx.dag, node, ctx.hw_model, ctx.tuning.grammar, out);
            }
            propose_never_partition_and_prefetch_moves(
                base_tree, ctx.dag, ctx.trace, node, ctx.hw_model, out);
            propose_cross_cut_storage_order_moves(base_tree, ctx.dag, node, out);
            if (!lock_splits) {
                propose_tile_and_unroll_moves(base_tree, node, ctx.hw_model, out);
            }

            if (bi == 0 && ctx.hw_model.caps.supports_cuda_max_registers &&
                !ctx.tuning.grammar.gpu_max_registers_candidates.empty()) {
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
                        if (prim_bind_execution_unit(
                                reg_cand, root_k_idx, 0, {}, {},
                                {TargetDirective{TargetDirectiveKind::CUDAMaxRegisters, "", cap}})) {
                            emit_move(out, "MaxRegisters", ctx.dag.nodes[root_k_idx].name,
                                      std::move(reg_cand), ctx.dag.nodes[root_k_idx].subgraph_id,
                                      {ctx.dag.nodes[root_k_idx].name});
                        }
                    }
                }
            }
        }
    }
};

}  // namespace

void TacticRegistry::register_tactic(std::unique_ptr<ScheduleTactic> tactic) {
    if (tactic != nullptr) {
        tactics_.push_back(std::move(tactic));
    }
}

std::vector<ScheduleMove> TacticRegistry::propose_raw_moves(const TacticalContext &ctx,
                                                            const ScheduleTree &base_tree) const {
    std::vector<ScheduleMove> raw_moves;
    for (const auto &tactic : tactics_) {
        tactic->propose(ctx, base_tree, raw_moves);
    }
    return raw_moves;
}

std::vector<ScheduleMove> TacticRegistry::propose_moves(const TacticalContext &ctx,
                                                        const ScheduleTree &base_tree) const {
    std::vector<ScheduleMove> raw_moves = propose_raw_moves(ctx, base_tree);

    std::unordered_set<uint64_t> seen{base_tree.structural_hash()};
    std::vector<ScheduleMove> legal_moves;
    legal_moves.reserve(raw_moves.size());
    for (ScheduleMove &mv : raw_moves) {
        apply_hardware_binding_and_legality(
            mv.candidate, ctx.dag, ctx.trace, ctx.target, ctx.hw_model.raw_profile, ctx.tuning.grammar);
        if (seen.insert(mv.candidate.structural_hash()).second) {
            legal_moves.push_back(std::move(mv));
        }
    }

    std::stable_sort(legal_moves.begin(), legal_moves.end(),
                     [](const ScheduleMove &a, const ScheduleMove &b) {
                         return a.estimated_delta_ns < b.estimated_delta_ns;
                     });
    return legal_moves;
}

std::vector<ScheduleTree> TacticRegistry::propose_candidates(const TacticalContext &ctx,
                                                             const ScheduleTree &base_tree) const {
    std::vector<ScheduleMove> moves = propose_moves(ctx, base_tree);
    std::vector<ScheduleTree> out;
    out.reserve(moves.size());
    for (ScheduleMove &mv : moves) {
        out.push_back(std::move(mv.candidate));
    }
    return out;
}

const TacticRegistry &TacticRegistry::default_registry() {
    static const TacticRegistry reg = []() {
        TacticRegistry r;
        r.register_tactic(std::make_unique<GroupMergeTactic>());
        r.register_tactic(std::make_unique<GatherSplitConeTactic>());
        r.register_tactic(std::make_unique<SlicePyramidHoistTactic>());
        r.register_tactic(std::make_unique<ContractionMicroKernelTactic>());
        r.register_tactic(std::make_unique<ScatterPrivatizationTactic>());
        r.register_tactic(std::make_unique<BottleneckRefinementTactic>());
        return r;
    }();
    return reg;
}

const TacticRegistry &TacticRegistry::cegar_registry() {
    static const TacticRegistry reg = []() {
        TacticRegistry r;
        r.register_tactic(std::make_unique<SiblingFusionTactic>());
        r.register_tactic(std::make_unique<GuardSynthesisTactic>());
        r.register_tactic(std::make_unique<BottleneckRefinementTactic>());
        return r;
    }();
    return reg;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
