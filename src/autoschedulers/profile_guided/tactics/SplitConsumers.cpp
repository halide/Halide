#include "tactics/TacticSupport.h"

#include "analysis/Dataflow.h"
#include "schedule/Simulation.h"
#include "util/Format.h"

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

std::vector<const FuncNode *> find_gather_consumers(
    const FuncGraphInfo &dag,
    const FuncNode &pnode,
    const std::set<std::pair<std::string, std::string>> &sparse_gather_edges) {
    std::vector<int64_t> prod_exts;
    prod_exts.reserve(pnode.root_bounds.size());
    for (const DimBound &db : pnode.root_bounds) {
        prod_exts.push_back(db.extent_est);
    }

    std::vector<const FuncNode *> result;
    for (const std::string &cname : pnode.consumers) {
        const FuncNode *cn = dag.find_node(cname);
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
            result.push_back(cn);
        }
    }
    return result;
}

// Computes the buffer byte footprint of a `SplitCone` clone of `pnode` stored at `hnode.store_var`
// (or `comp_var` when `store_var` is empty). Returns 0 when the anchor footprint cannot be resolved.
uint64_t estimate_clone_footprint_bytes(const TacticContext &ctx,
                                        const FuncNode &pnode,
                                        const FuncNode &hnode,
                                        const FuncScheduleSpec &hspec,
                                        const std::string &store_var,
                                        const std::string &comp_var) {
    const StageScheduleSpec *hst0 = find_stage_spec(hspec, 0);
    if (hst0 == nullptr) {
        return 0;
    }
    const std::string &at_var = !store_var.empty() ? store_var : comp_var;
    const auto fp = compute_loop_footprint(hnode, ctx.trace, *hst0, at_var);
    if (!fp.has_value()) {
        return 0;
    }
    const std::vector<int64_t> pbox =
        compute_exact_producer_box_extents(ctx.dag, pnode, hnode, fp->pure_box);
    return compute_box_bytes(pnode, pbox);
}

// Tracks per-host `GPUShared` (GPU) or L2 (CPU) capacity across multiple `SplitCone` clones
// anchored to the same host so cone splitting both checks and reserves capacity.
struct SplitConeCapacityTracker {
    bool is_gpu = false;
    uint64_t host_budget = 0;
    std::map<int, uint64_t> used_bytes;

    SplitConeCapacityTracker(const TacticContext &ctx, const ScheduleTree &tree)
        : is_gpu(ctx.hw_model.caps.is_gpu),
          host_budget(tier_budget_bytes(ctx, is_gpu ? MemoryTierId::GPUShared : MemoryTierId::L2)) {
        for (size_t i = 0; i < tree.funcs.size() && i < ctx.dag.nodes.size(); ++i) {
            const FuncScheduleSpec &fs = tree.funcs[i];
            if ((fs.placement == PlacementKind::ComputeAt ||
                 fs.placement == PlacementKind::StoreAtComputeAt) &&
                !fs.compute_at_func.empty()) {
                if (const FuncNode *hn = ctx.dag.find_node(fs.compute_at_func)) {
                    const bool counts = is_gpu ? (fs.memory_type == MemoryType::GPUShared) :
                                                 (fs.memory_type != MemoryType::Register);
                    if (counts) {
                        used_bytes[hn->topo_index] += is_gpu ? fs.est_l1_bytes : fs.est_l2_bytes;
                    }
                }
            }
            for (const StagingSpec &vn : fs.stagings) {
                if ((vn.kind != StagingKind::WrapEdge && vn.kind != StagingKind::SplitCone) ||
                    vn.est_bytes == 0) {
                    continue;
                }
                const bool counts = is_gpu ?
                                        (vn.memory_type == MemoryType::GPUShared ||
                                         vn.memory_type == MemoryType::GPUSharedAsync) :
                                        (vn.memory_type != MemoryType::Register);
                if (!counts) {
                    continue;
                }
                if (const FuncNode *an = ctx.dag.find_node(vn.effective_anchor_func())) {
                    used_bytes[an->topo_index] += vn.est_bytes;
                }
            }
        }
    }

    bool try_reserve(int host_idx, uint64_t add_bytes) {
        if (host_budget == 0 || add_bytes == 0) {
            return true;
        }
        uint64_t &cur = used_bytes[host_idx];
        if (cur + add_bytes > host_budget) {
            return false;
        }
        cur += add_bytes;
        return true;
    }
};

// Stages a local sliding-window `SplitCone` (`clone_in(focus_node)`) for a CPU multi-consumer
// producer (`gPyramid0`) that feeds a dense stencil/downsampling consumer (`f4`), while keeping
// `pnode` inlined for its remaining (e.g. sparse gather) consumers.
void propose_inlined_stencil_clone(const TacticContext &ctx,
                                   const ScheduleTree &base_tree,
                                   const FuncNode &focus_node,
                                   const FuncNode &pnode,
                                   const std::vector<int> &sink,
                                   double priority,
                                   std::vector<ScheduleMove> &out) {
    const FuncScheduleSpec *orig = base_tree.find_func(pnode.name);
    if (!orig ||
        (orig->placement != PlacementKind::ComputeInline && orig->placement != PlacementKind::ComputeRoot) ||
        orig->has_lock(ScheduleLock::Placement) ||
        has_staging(*orig, StagingKind::SplitCone) ||
        pnode.is_output || is_extern_func(pnode) || num_func_stages(pnode) != 1 ||
        pnode.consumers.size() < 2) {
        return;
    }
    bool stencil_or_downsample_edge = false;
    for (const EdgeFootprint &ef : focus_node.incoming_edges) {
        if (ef.producer_name != pnode.name) {
            continue;
        }
        const int64_t sx = ef.stencil_span_per_dim.size() >= 1 ? ef.stencil_span_per_dim[0] : 1;
        const int64_t sy = ef.stencil_span_per_dim.size() >= 2 ? ef.stencil_span_per_dim[1] : 1;
        if (ef.is_downsample || sx * sy >= ctx.tuning.tactics.multi_consumer_stencil_min_area) {
            stencil_or_downsample_edge = true;
            break;
        }
    }
    if (!stencil_or_downsample_edge) {
        return;
    }
    const int h_idx =
        (focus_node.topo_index >= 0 && focus_node.topo_index < static_cast<int>(sink.size())) ?
            sink[static_cast<size_t>(focus_node.topo_index)] :
            -1;
    if (h_idx < 0 || h_idx == pnode.topo_index) {
        return;
    }
    const FuncNode &hnode = ctx.dag.nodes[static_cast<size_t>(h_idx)];
    std::string outer_var;
    std::string inner_var;
    if (!find_root_host_anchors(hnode, ctx.trace, base_tree, /*is_gpu=*/false, &outer_var, &inner_var)) {
        return;
    }
    const std::string comp_v = !inner_var.empty() ? inner_var : outer_var;
    const std::string store_v = !inner_var.empty() ? outer_var : std::string{};
    const uint64_t clone_bytes = estimate_clone_footprint_bytes(
        ctx, pnode, hnode, base_tree.funcs[static_cast<size_t>(h_idx)], store_v, comp_v);
    SplitConeCapacityTracker cap(ctx, base_tree);
    if (!cap.try_reserve(h_idx, clone_bytes)) {
        return;
    }
    const int nat_v = natural_vector_lanes(pnode, ctx.hw_model.raw_profile);
    const int v_lanes = (std::min)(nat_v * ctx.tuning.grammar.max_vector_multiple, nat_v * 2);
    ScheduleTree cand = base_tree;
    if (orig->placement != PlacementKind::ComputeInline &&
        !place_inline(cand, ctx.dag, pnode.topo_index)) {
        return;
    }
    if (add_clone_in(cand, ctx.dag, pnode.topo_index, {focus_node.name},
                     hnode.name, comp_v, store_v, MemoryType::Auto, v_lanes,
                     /*hoist=*/true, clone_bytes)) {
        emit_move(out, "SplitConsumers:CloneInlinedStencil", pnode.name, std::move(cand),
                  hnode.subgraph_id, {pnode.name, focus_node.name, hnode.name},
                  priority,
                  "cloned multi-consumer producer into a local sliding window for stencil consumer " +
                      focus_node.name + " while keeping sparse consumers inlined",
                  ScheduleLock::Placement | ScheduleLock::Stages);
    }
}

void propose_gather_split_cones(const TacticContext &ctx,
                                const ScheduleTree &base_tree,
                                std::vector<ScheduleMove> &out) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const std::vector<int> sink = root_host_indices(ctx.dag, base_tree);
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
        if (!orig_ps || orig_ps->has_lock(ScheduleLock::Placement) ||
            has_staging(*orig_ps, StagingKind::SplitCone)) {
            continue;
        }

        const std::vector<const FuncNode *> gather_direct_consumers =
            find_gather_consumers(ctx.dag, pnode, sparse_gather_edges);
        // On CPU, when a multi-consumer producer is already inlined (e.g. 192 MB `gPyramid0`
        // feeding both `f4` downsample and `lPyramid0 -> outLPyramid0` sparse gather) or spills
        // out of SLC/LLC with a direct sparse-gather consumer, propose keeping it inlined for its
        // other consumers while cloning a local sliding window for any dense stencil/downsampling
        // consumer in the active subgraph.
        const uint64_t slc_cap = tier_budget_bytes(ctx, MemoryTierId::SLCOrLLC);
        const bool spills_slc =
            (slc_cap > 0 && static_cast<uint64_t>((std::max<int64_t>)(0, pnode.estimated_root_bytes)) > slc_cap);
        const bool inline_multi_hub =
            (orig_ps->placement == PlacementKind::ComputeInline && pnode.consumers.size() >= 2 &&
             (spills_slc || pnode.estimated_root_bytes > static_cast<int64_t>(tier_budget_bytes(ctx, MemoryTierId::L2))));
        const bool root_gather_hub =
            (!gather_direct_consumers.empty() &&
             gather_direct_consumers.size() < pnode.consumers.size() && spills_slc);
        if (!is_gpu && (inline_multi_hub || root_gather_hub)) {
            std::set<std::string> gather_names;
            for (const FuncNode *gc : gather_direct_consumers) {
                gather_names.insert(gc->name);
            }
            for (const std::string &cname : pnode.consumers) {
                if (gather_names.count(cname) > 0) {
                    continue;
                }
                const FuncNode *cn = ctx.dag.find_node(cname);
                if (!cn) {
                    continue;
                }
                if (ctx.target_subgraph_id >= 0 && cn->subgraph_id != ctx.target_subgraph_id) {
                    continue;
                }
                propose_inlined_stencil_clone(ctx, base_tree, *cn, pnode, sink,
                                              ctx.tuning.tactics.gather_split_cone_priority, out);
            }
        }
        if (orig_ps->placement != PlacementKind::ComputeRoot) {
            continue;
        }
        if (!gather_direct_consumers.empty()) {
            if (gather_direct_consumers.size() == pnode.consumers.size()) {
                ScheduleTree inl_g = base_tree;
                if (place_inline(inl_g, ctx.dag, pnode.topo_index)) {
                    emit_move(out, "SplitConsumers:GatherSplitCone", pnode.name, std::move(inl_g), pnode.subgraph_id,
                              {pnode.name}, ctx.tuning.tactics.gather_inline_priority,
                              "inlined sparsely gathered producer so only indexed points are evaluated",
                              ScheduleLock::Placement | ScheduleLock::Stages);
                }
                continue;
            }

            if (pnode.consumers.size() >= 2) {
                ScheduleTree clone_cand = base_tree;
                SplitConeCapacityTracker cap(ctx, base_tree);
                bool added_clone = false;
                std::vector<std::string> cloned_for;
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
                    const uint64_t clone_bytes = estimate_clone_footprint_bytes(
                        ctx, pnode, hnode, base_tree.funcs[static_cast<size_t>(h_idx)], store_v, comp_v);
                    if (!cap.try_reserve(h_idx, clone_bytes)) {
                        continue;
                    }
                    if (add_clone_in(clone_cand, ctx.dag, pnode.topo_index,
                                     {gcons->name}, hnode.name, comp_v, store_v,
                                     mem, vlanes, /*hoist=*/!is_gpu, clone_bytes)) {
                        added_clone = true;
                        cloned_for.push_back(gcons->name);
                    }
                }
                if (added_clone) {
                    emit_move(out, "SplitConsumers:GatherSplitCone", pnode.name, std::move(clone_cand), pnode.subgraph_id,
                              {pnode.name}, ctx.tuning.tactics.gather_split_cone_priority,
                              "cloned sparse-gather consumer path (" + join_strings(cloned_for, ", ") +
                                  ") via clone_in to avoid evaluating unused producer points",
                              ScheduleLock::Placement);
                }
                // On GPU, when a sparsely gathered multi-consumer hub spills out of SLC/LLC into
                // DRAM (e.g. a 200 MB LUT-remapped pyramid level `gPyramid0`), also propose full
                // inlining so hardware timing can compare zero-DRAM recomputation against root storage.
                const uint64_t slc_cap = tier_budget_bytes(ctx, MemoryTierId::SLCOrLLC);
                if (is_gpu && can_inline_func(pnode) && slc_cap > 0 &&
                    static_cast<uint64_t>((std::max<int64_t>)(0, pnode.estimated_root_bytes)) > slc_cap) {
                    ScheduleTree inl_all = base_tree;
                    if (place_inline(inl_all, ctx.dag, pnode.topo_index)) {
                        emit_move(out, "SplitConsumers:GatherInlineLargeHub", pnode.name, std::move(inl_all),
                                  pnode.subgraph_id, {pnode.name},
                                  ctx.tuning.tactics.gather_split_cone_priority - 1.0,
                                  "inlined DRAM-spilling sparse-gather hub to eliminate full-volume root traffic",
                                  ScheduleLock::Placement | ScheduleLock::Stages);
                    }
                }
            }
            continue;
        }

        // Disjoint-consumer cheap producer cone split: when a cheap 1-stage producer feeds
        // multiple consumers in distinct subgraphs (e.g. shared luma feeding both a scatter
        // histogram and the final output), stage a per-scanline Stack/GPUShared clone for
        // each scatter/reduction consumer and inline the base producer for remaining consumers.
        const int64_t alu = total_node_alu_ops(pnode);
        if (!is_gpu && pnode.consumers.size() >= 2 && alu <= ctx.tuning.grammar.max_inlined_ast_ops) {
            std::vector<const FuncNode *> scatter_or_red;
            std::set<int> consumer_sgs;
            for (const std::string &cname : pnode.consumers) {
                const FuncNode *cn = ctx.dag.find_node(cname);
                if (!cn) {
                    continue;
                }
                consumer_sgs.insert(cn->subgraph_id);
                const bool is_sc_or_red = any_stage(*cn, [](const StageAnalysis &sa) {
                    return sa.has_scatter_store || !sa.rvars.empty();
                });
                if (is_sc_or_red) {
                    scatter_or_red.push_back(cn);
                }
            }
            if (consumer_sgs.size() >= 2 && !scatter_or_red.empty()) {
                const uint64_t stack_budget = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
                const int vlanes = (std::max)(8, natural_vector_lanes(pnode, ctx.hw_model.raw_profile));
                ScheduleTree cone_cand = base_tree;
                bool added = false;
                std::set<std::string> mutated = {pnode.name};
                for (const FuncNode *sc : scatter_or_red) {
                    const int h_idx =
                        (sc->topo_index >= 0 && sc->topo_index < static_cast<int>(sink.size())) ?
                            sink[static_cast<size_t>(sc->topo_index)] :
                            -1;
                    if (h_idx < 0 || h_idx == pnode.topo_index) {
                        continue;
                    }
                    const FuncNode &hnode = ctx.dag.nodes[static_cast<size_t>(h_idx)];
                    std::string outer_var;
                    std::string inner_var;
                    if (!find_root_host_anchors(hnode, ctx.trace, base_tree, /*is_gpu=*/false, &outer_var, &inner_var)) {
                        continue;
                    }
                    std::string comp_v = !inner_var.empty() ? inner_var : outer_var;
                    const bool host_is_scatter = any_stage(hnode, [](const StageAnalysis &sa) {
                        return sa.has_scatter_store;
                    });
                    if (host_is_scatter && hnode.root_bounds.size() >= 2) {
                        const FuncScheduleSpec &hspec = base_tree.funcs[static_cast<size_t>(h_idx)];
                        if (const StageScheduleSpec *st1 = find_stage_spec(hspec, 1)) {
                            const SimulatedStage usim =
                                simulate_stage_loops(hnode, ctx.trace, *st1);
                            if (usim.valid && !usim.inner_to_outer.empty()) {
                                for (int k = static_cast<int>(usim.inner_to_outer.size()) - 1; k >= 0; --k) {
                                    if (!usim.inner_to_outer[static_cast<size_t>(k)].is_rvar) {
                                        comp_v = usim.inner_to_outer[static_cast<size_t>(k)].var;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    const FuncScheduleSpec &hspec = base_tree.funcs[static_cast<size_t>(h_idx)];
                    const StageScheduleSpec *anchor_stage =
                        host_is_scatter ? find_stage_spec(hspec, 1) : nullptr;
                    if (anchor_stage == nullptr) {
                        anchor_stage = find_stage_spec(hspec, 0);
                    }
                    if (anchor_stage == nullptr) {
                        continue;
                    }
                    const auto fp = compute_loop_footprint(hnode, ctx.trace, *anchor_stage, comp_v);
                    if (!fp.has_value()) {
                        continue;
                    }
                    const std::vector<int64_t> pbox =
                        compute_exact_producer_box_extents(ctx.dag, pnode, hnode, fp->pure_box);
                    const uint64_t b = compute_box_bytes(pnode, pbox);
                    const MemoryType mem = (b > 0 && b <= stack_budget) ? MemoryType::Stack : MemoryType::Auto;
                    if (add_clone_in(cone_cand, ctx.dag, pnode.topo_index, {sc->name},
                                     hnode.name, comp_v, /*store_var=*/{}, mem, vlanes,
                                     /*hoist=*/mem != MemoryType::Stack, b)) {
                        added = true;
                        mutated.insert(hnode.name);
                    }
                }
                if (added && place_inline(cone_cand, ctx.dag, pnode.topo_index)) {
                    emit_move(out, "SplitConsumers:GatherSplitCone", pnode.name, std::move(cone_cand), pnode.subgraph_id,
                              std::move(mutated), ctx.tuning.tactics.gather_split_cone_priority,
                              "split disjoint consumer cones via clone_in into local Stack buffers and inlined base producer",
                              ScheduleLock::Placement | ScheduleLock::Storage);
                }
            }
        }
    }
}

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

struct BranchTarget {
    std::string direct_caller;
    int host_idx = -1;
    std::string outer_var;
    std::string inner_var;
};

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
        int host_stage_idx = 0;
        if (dc_name == dag.nodes[h_idx].name) {
            for (const EdgeFootprint &ef : dag.nodes[h_idx].incoming_edges) {
                if (ef.producer_name == pnode.name && ef.consumer_stage >= 0 &&
                    find_stage_spec(h_spec, ef.consumer_stage) != nullptr) {
                    host_stage_idx = ef.consumer_stage;
                    break;
                }
            }
        }
        const StageScheduleSpec *hst0_ptr = find_stage_spec(h_spec, host_stage_idx);
        if (hst0_ptr == nullptr) {
            return false;
        }
        const StageScheduleSpec &hst0 = *hst0_ptr;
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

ScheduleTree build_clone_cone_tree(const TacticContext &ctx,
                                   const ScheduleTree &base_tree,
                                   const FuncGraphInfo &dag,
                                   const FuncNode &pnode,
                                   const std::vector<BranchTarget> &branches,
                                   bool is_gpu,
                                   int v_lanes,
                                   const TacticsConfig &ttune,
                                   std::set<std::string> &mutated) {
    ScheduleTree cand = base_tree;
    SplitConeCapacityTracker cap(ctx, base_tree);
    clear_compute_with_links(cand, pnode.name);
    for (size_t ui = 0; ui < cand.funcs.size(); ++ui) {
        FuncScheduleSpec &ufs = cand.funcs[ui];
        if ((ufs.placement == PlacementKind::ComputeAt ||
             ufs.placement == PlacementKind::StoreAtComputeAt) &&
            (ufs.compute_at_func == pnode.name || ufs.store_at_func == pnode.name)) {
            clear_compute_with_links(cand, dag.nodes[ui].name);
            place_inline(cand, dag, static_cast<int>(ui));
        }
    }
    for (size_t bi = 1; bi < branches.size(); ++bi) {
        const BranchTarget &br = branches[bi];
        const std::string comp_v = (!is_gpu && !br.inner_var.empty()) ? br.inner_var : br.outer_var;
        const std::string store_v = (!is_gpu && !br.inner_var.empty()) ? br.outer_var : std::string{};
        const MemoryType mem = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
        const uint64_t clone_bytes = estimate_clone_footprint_bytes(
            ctx, pnode, dag.nodes[br.host_idx], base_tree.funcs[br.host_idx], store_v, comp_v);
        if (!cap.try_reserve(br.host_idx, clone_bytes)) {
            continue;
        }
        if (add_clone_in(cand, dag, pnode.topo_index, {br.direct_caller},
                         dag.nodes[br.host_idx].name, comp_v, store_v,
                         mem, v_lanes, /*hoist=*/!is_gpu || !br.inner_var.empty(), clone_bytes)) {
            if (FuncScheduleSpec *fs = cand.find_func(pnode.name); fs != nullptr && !fs->stagings.empty()) {
                fs->stagings.back().bx = ttune.clone_block_x;
                fs->stagings.back().by = ttune.clone_block_y;
            }
            mutated.insert(dag.nodes[br.host_idx].name);
        }
    }
    return cand;
}

void place_primary_clone(ScheduleTree &cand,
                         const ScheduleTree &base_tree,
                         const FuncGraphInfo &dag,
                         const FuncNode &pnode,
                         const BranchTarget &prim,
                         bool is_gpu,
                         int v_lanes,
                         const TacticsConfig &ttune) {
    const FuncScheduleSpec &prim_dc_spec = base_tree.funcs[dag.find_node(prim.direct_caller)->topo_index];
    const bool prim_dc_fused_in_host =
        ((prim_dc_spec.placement == PlacementKind::ComputeAt ||
          prim_dc_spec.placement == PlacementKind::StoreAtComputeAt) &&
         prim_dc_spec.compute_at_func == dag.nodes[prim.host_idx].name &&
         !prim_dc_spec.compute_at_var.empty());
    const MemoryType mem = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
    if (prim_dc_fused_in_host) {
        place_compute_at(cand, dag, pnode.topo_index, dag.nodes[prim.host_idx].name,
                         prim_dc_spec.compute_at_var, mem, /*hoist=*/!is_gpu);
    } else if (!is_gpu && !prim.inner_var.empty()) {
        place_sliding_window(cand, dag, pnode.topo_index, dag.nodes[prim.host_idx].name,
                             prim.outer_var, prim.inner_var, "", 0);
    } else {
        place_compute_at(cand, dag, pnode.topo_index, dag.nodes[prim.host_idx].name,
                         prim.outer_var, mem, /*hoist=*/!is_gpu);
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
        if (set_stage_loops(cand, dag, pnode.topo_index, std::move(clean_st))) {
            if (FuncScheduleSpec *fs = cand.find_func(pnode.name)) {
                fs->tile_x = v_lanes;
                fs->tile_y = 1;
                fs->unroll_factor = 1;
            }
        }
    }
    if (FuncScheduleSpec *fs = cand.find_func(pnode.name)) {
        fs->est_roofline_ns *= ttune.soft_cut_clone_roofline_scale;
    }
}

bool is_soft_cut_eligible_for_cloning(const ScheduleTree &base_tree,
                                      const FuncGraphInfo &dag,
                                      const FuncNode &pnode,
                                      const GrammarConfig &gtune,
                                      double ridge,
                                      int64_t &alu_ops_out,
                                      double &rhs_dram_out) {
    const FuncScheduleSpec *orig = base_tree.find_func(pnode.name);
    if (!orig || orig->placement != PlacementKind::ComputeRoot ||
        orig->has_lock(ScheduleLock::Placement) ||
        has_staging(*orig, StagingKind::SplitCone) ||
        is_hard_semantic_cut_node(pnode) ||
        num_func_stages(pnode) != 1 ||
        any_outgoing_edge_has_gather(dag, pnode)) {
        return false;
    }
    for (size_t ui = 0; ui < base_tree.funcs.size(); ++ui) {
        const FuncScheduleSpec &ufs = base_tree.funcs[ui];
        if ((ufs.placement == PlacementKind::ComputeAt ||
             ufs.placement == PlacementKind::StoreAtComputeAt) &&
            (ufs.compute_at_func == pnode.name || ufs.store_at_func == pnode.name)) {
            if (!can_inline_func(dag.nodes[ui]) || ufs.has_lock(ScheduleLock::Placement)) {
                return false;
            }
        }
    }
    const size_t m = pnode.consumers.size();
    if (m < 2 || static_cast<int>(m) > gtune.clone_in_max_consumers) {
        return false;
    }
    alu_ops_out = total_node_alu_ops(pnode);
    const double lhs_flops =
        static_cast<double>(m - 1) * static_cast<double>((std::max)(int64_t{1}, alu_ops_out));
    rhs_dram_out = ridge * static_cast<double>(m + 1) *
                   static_cast<double>((std::max)(1, pnode.bytes_per_point));
    return lhs_flops < rhs_dram_out;
}

void propose_soft_cut_clones(const TacticContext &ctx,
                             const ScheduleTree &base_tree,
                             std::vector<ScheduleMove> &out) {
    const GrammarConfig &gtune = ctx.tuning.grammar;
    const TacticsConfig &ttune = ctx.tuning.tactics;
    if (gtune.clone_in_max_consumers < 2) {
        return;
    }
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const double ridge = (std::max)(1.0, hw.memory_system.ridge_point_flops_per_byte);
    const std::vector<int> sink = root_host_indices(ctx.dag, base_tree);

    for (int b_idx : resolve_cegar_bottlenecks(ctx)) {
        if (b_idx < 0 || b_idx >= static_cast<int>(ctx.dag.nodes.size())) {
            continue;
        }
        const FuncNode &focus_node = ctx.dag.nodes[static_cast<size_t>(b_idx)];
        const FuncScheduleSpec *cur_spec = base_tree.find_func(focus_node.name);
        if (cur_spec != nullptr && cur_spec->has_lock(ScheduleLock::Placement)) {
            continue;
        }

        for (int p_idx : collect_clone_candidates(ctx.dag, focus_node)) {
            if (p_idx < 0 || p_idx >= static_cast<int>(ctx.dag.nodes.size())) {
                continue;
            }
            const FuncNode &pnode = ctx.dag.nodes[p_idx];
            if (!is_gpu && p_idx != focus_node.topo_index) {
                propose_inlined_stencil_clone(ctx, base_tree, focus_node, pnode, sink,
                                              ttune.soft_cut_clone_priority, out);
            }
            int64_t alu_ops = 0;
            double rhs_dram = 0.0;
            if (!is_soft_cut_eligible_for_cloning(base_tree, ctx.dag, pnode, gtune, ridge, alu_ops, rhs_dram)) {
                continue;
            }
            std::vector<BranchTarget> branches;
            if (!resolve_branch_targets(base_tree, ctx.dag, pnode, is_gpu, branches)) {
                continue;
            }

            std::set<std::string> mutated = {pnode.name};
            const int v_lanes = is_gpu ? 1 : natural_vector_lanes(pnode, hw);
            ScheduleTree cand =
                build_clone_cone_tree(ctx, base_tree, ctx.dag, pnode, branches, is_gpu, v_lanes, ttune, mutated);
            const BranchTarget &prim = branches[0];
            const FuncNode &prim_dc = *ctx.dag.find_node(prim.direct_caller);
            const bool can_inline_prim = can_inline_func(pnode) && alu_ops <= gtune.max_inlined_ast_ops / 2;
            if (can_inline_prim) {
                int sites_in_dc = 0;
                for (const EdgeFootprint &ef : prim_dc.incoming_edges) {
                    if (ef.producer_name == pnode.name) {
                        sites_in_dc += (std::max)(1, ef.call_site_count);
                    }
                }
                const double inline_extra_flops =
                    static_cast<double>((std::max)(0, sites_in_dc + static_cast<int>(pnode.consumers.size()) - 2)) *
                    static_cast<double>((std::max)(int64_t{1}, alu_ops));
                if (inline_extra_flops < rhs_dram) {
                    ScheduleTree inline_cand = cand;
                    if (place_inline(inline_cand, ctx.dag, pnode.topo_index)) {
                        if (FuncScheduleSpec *ifs = inline_cand.find_func(pnode.name)) {
                            ifs->est_roofline_ns *= ttune.soft_cut_inline_roofline_scale;
                        }
                        emit_move(out, "SplitConsumers:CloneSoftCutInline", pnode.name, std::move(inline_cand),
                                  ctx.dag.nodes[prim.host_idx].subgraph_id, mutated,
                                  ttune.soft_cut_inline_priority,
                                  "cloned secondary consumer branches and inlined primary branch to eliminate root buffer",
                                  ScheduleLock::Placement | ScheduleLock::Stages);
                    }
                }
            }

            place_primary_clone(cand, base_tree, ctx.dag, pnode, prim, is_gpu, v_lanes, ttune);
            mutated.insert(ctx.dag.nodes[prim.host_idx].name);
            emit_move(out, "SplitConsumers:CloneSoftCut", pnode.name, std::move(cand),
                      ctx.dag.nodes[prim.host_idx].subgraph_id, std::move(mutated),
                      ttune.soft_cut_clone_priority,
                      "dissolved multi-consumer soft cut via clone_in so each branch computes locally",
                      ScheduleLock::Placement | ScheduleLock::Stages);
        }
    }
}

// Unified `clone_in` consumer-cone splitter covering Phase 2/3 sparse-gather & disjoint-consumer
// cone splits and Phase 4 CEGAR multi-consumer soft-cut cloning.
std::string diagnose_missed(const ExplainContext &ctx, int func_idx) {
    return sparse_gather_diagnostic(ctx, func_idx);
}

void propose(const TacticContext &ctx,
             const ScheduleTree &base_tree,
             std::vector<ScheduleMove> &out) {
    if (ctx.wants_seed()) {
        propose_gather_split_cones(ctx, base_tree, out);
    }
    if (ctx.wants_cegar()) {
        propose_soft_cut_clones(ctx, base_tree, out);
    }
}

}  // namespace

const TacticDef split_consumers_tactic{"SplitConsumers",
                                       TacticTrigger::Seed | TacticTrigger::GroupMerge | TacticTrigger::CegarPhase | TacticTrigger::GatherScatter | TacticTrigger::MemoryBound | TacticTrigger::LaunchBound,
                                       propose,
                                       nullptr,
                                       diagnose_missed};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
