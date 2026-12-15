#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "schedule/State.h"
#include "synthesis/Storage.h"
#include "synthesis/Tiling.h"
#include "util/Format.h"

#include <algorithm>
#include <set>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

uint64_t fallback_tier_budget(const TacticsConfig &ttune, MemoryTierId tier) {
    switch (tier) {
    case MemoryTierId::L1D:
        return ttune.fallback_l1d_budget_bytes;
    case MemoryTierId::L2:
        return ttune.fallback_l2_budget_bytes;
    case MemoryTierId::CPUStack:
        return ttune.fallback_stack_budget_bytes;
    case MemoryTierId::GPUShared:
        return ttune.fallback_gpu_shared_budget_bytes;
    case MemoryTierId::Register:
        return 256;
    default:
        return ttune.fallback_l2_budget_bytes;
    }
}

}  // namespace

uint64_t tier_budget_bytes(const TacticalContext &ctx, MemoryTierId tier) {
    return ctx.hw_model.memory.effective_budget(tier, fallback_tier_budget(ctx.tuning.tactics, tier));
}

uint64_t tier_budget_bytes(const ExplainContext &ctx, MemoryTierId tier) {
    return ctx.hw_model.memory.effective_budget(tier, fallback_tier_budget(ctx.tuning.tactics, tier));
}

bool is_zero_alu_alias(const FuncGraphInfo &dag,
                       const FuncNode &node,
                       bool allow_gpu_shared_hub_producer) {
    if (node.stages.size() != 1 || !node.stages[0].is_pure ||
        node.stages[0].ops.total_alu_ops() != 0 || node.stages[0].ops.loads != 1 ||
        node.producers.size() != 1 || node.incoming_edges.size() != 1) {
        return false;
    }
    const FuncNode *pnode = dag.find_node(node.producers[0]);
    if (!pnode) {
        return false;
    }
    const bool materialized_producer =
        (pnode->stages.size() >= 2 || pnode->is_structural_cut || !can_inline_func(*pnode) ||
         (allow_gpu_shared_hub_producer && pnode->consumers.size() >= 2));
    if (!materialized_producer) {
        return false;
    }
    const AccessRelation &rel = node.incoming_edges[0].relation;
    if (rel.call_site_count != 1 || rel.dims.empty()) {
        return false;
    }
    for (size_t d = 0; d < rel.dims.size(); ++d) {
        const DimRelation &dr = rel.dims[d];
        if (!dr.is_identity_on(static_cast<int>(d)) && dr.kind != CoordKind::Invariant) {
            return false;
        }
    }
    return true;
}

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
    if (outer_anchor != nullptr) {
        outer_anchor->clear();
    }
    if (inner_anchor != nullptr) {
        inner_anchor->clear();
    }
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
            if (outer_anchor != nullptr && outer_anchor->empty() &&
                sl.annotation == LoopAnnotation::GPUBlock) {
                *outer_anchor = sl.var;
            }
            if (inner_anchor != nullptr && inner_anchor->empty() &&
                (sl.annotation == LoopAnnotation::GPUThread ||
                 sl.annotation == LoopAnnotation::GPULane)) {
                *inner_anchor = sl.var;
            }
        }
        return outer_anchor != nullptr ? !outer_anchor->empty() : true;
    }
    int par_pos = -1;
    // Pick the innermost Parallel loop (matching `find_cpu_anchor_scopes`) so 3D+ hosts with
    // outer channel/batch parallelism fuse producers inside the tiled spatial strip rather than
    // duplicating the full 2D plane per outer channel.
    for (int k = 0; k < static_cast<int>(sim.inner_to_outer.size()); ++k) {
        if (sim.inner_to_outer[k].annotation == LoopAnnotation::Parallel) {
            par_pos = k;
            if (outer_anchor != nullptr) {
                *outer_anchor = sim.inner_to_outer[k].var;
            }
            break;
        }
    }
    if (par_pos < 0) {
        if (outer_anchor != nullptr) {
            *outer_anchor = sim.inner_to_outer.back().var;
        }
        par_pos = static_cast<int>(sim.inner_to_outer.size()) - 1;
    }
    for (int k = par_pos - 1; k >= 0; --k) {
        if (!sim.inner_to_outer[k].is_rvar &&
            sim.inner_to_outer[k].annotation == LoopAnnotation::Serial) {
            if (inner_anchor != nullptr) {
                *inner_anchor = sim.inner_to_outer[k].var;
            }
            break;
        }
    }
    return outer_anchor != nullptr ? !outer_anchor->empty() : true;
}

void retile_attached(FuncScheduleSpec &spec,
                     const FuncNode &node,
                     const TacticalContext &ctx,
                     DominanceLatticeLevel level,
                     const std::vector<int64_t> *compute_box) {
    CPUCandidateConfig ccfg;
    ccfg.lattice_level = level;
    apply_stage_schedules(spec, node, ctx.trace, ctx.target, ctx.hw_model.raw_profile, ccfg,
                          GPUCandidateConfig{}, ctx.tuning.grammar, compute_box);
}

void retile_attached_gpu_shared(FuncScheduleSpec &spec,
                                const FuncNode &node,
                                const TacticalContext &ctx,
                                const std::vector<int64_t> &compute_box,
                                const FuncScheduleSpec *host_spec) {
    GPUCandidateConfig gcfg;
    gcfg.bx = ctx.tuning.tactics.shared_merge_block_x;
    gcfg.by = ctx.tuning.tactics.shared_merge_block_y;
    if (host_spec != nullptr) {
        const auto [hbx, hby] = extract_effective_gpu_threads(*host_spec, gcfg);
        gcfg.bx = hbx;
        gcfg.by = hby;
        for (const StageScheduleSpec &hst : host_spec->stages) {
            for (const LoopBinding &lb : hst.bindings) {
                if (lb.annotation == LoopAnnotation::GPULane) {
                    gcfg.use_gpu_lanes = true;
                    break;
                }
            }
            if (gcfg.use_gpu_lanes) {
                break;
            }
        }
    }
    apply_stage_schedules(spec, node, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                          CPUCandidateConfig{}, gcfg, ctx.tuning.grammar, &compute_box);
}

void resync_gpu_shared_children(ScheduleTree &tree,
                                const FuncNode &host_node,
                                const TacticalContext &ctx) {
    if (!ctx.hw_model.caps.is_gpu) {
        return;
    }
    const FuncScheduleSpec *hspec = tree.find_func(host_node.name);
    if (!hspec || hspec->placement != PlacementKind::ComputeRoot || hspec->stages.empty()) {
        return;
    }
    std::string outer_var;
    if (!find_root_host_anchors(host_node, ctx.trace, tree, /*is_gpu=*/true, &outer_var, nullptr)) {
        return;
    }
    const auto hfp = compute_loop_footprint(host_node, ctx.trace, hspec->stages[0], outer_var);
    if (!hfp.has_value()) {
        return;
    }
    for (size_t fi = 0; fi < tree.funcs.size() && fi < ctx.dag.nodes.size(); ++fi) {
        FuncScheduleSpec &ps = tree.funcs[fi];
        if (ps.placement != PlacementKind::ComputeAt ||
            ps.memory_type != MemoryType::GPUShared ||
            ps.compute_at_func != host_node.name ||
            ps.has_lock(ScheduleLock::Stages)) {
            continue;
        }
        const FuncNode &pnode = ctx.dag.nodes[fi];
        const std::vector<int64_t> pbox =
            compute_exact_producer_box_extents(ctx.dag, pnode, host_node, hfp->pure_box);
        retile_attached_gpu_shared(ps, pnode, ctx, pbox, hspec);
    }
}

double effective_root_buffer_bytes(const FuncNode &node, const FuncScheduleSpec &spec) {
    std::vector<int64_t> required;
    required.reserve(node.root_bounds.size());
    for (const DimBound &db : node.root_bounds) {
        required.push_back(db.extent_est);
    }
    double buffer_bytes = static_cast<double>(node.bytes_per_point);
    for (int64_t e : round_up_computed_extents(spec, get_pure_storage_args(node), required)) {
        buffer_bytes *= static_cast<double>(e);
    }
    return buffer_bytes;
}

std::string sparse_gather_diagnostic(const ExplainContext &ctx, int func_idx) {
    if (func_idx < 0 || static_cast<size_t>(func_idx) >= ctx.dag.nodes.size() ||
        static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
        return {};
    }
    const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(func_idx)];
    const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
    if (node.is_output || spec.placement != PlacementKind::ComputeRoot) {
        return {};
    }
    const double buffer_bytes = effective_root_buffer_bytes(node, spec);
    const double producer_points = static_cast<double>((std::max<int64_t>)(1, node.estimated_root_points));
    std::set<std::string> visited;
    std::vector<std::string> frontier{node.name};
    while (!frontier.empty()) {
        const std::string via = frontier.back();
        frontier.pop_back();
        const FuncNode *via_node = ctx.dag.find_node(via);
        if (via_node == nullptr || !visited.insert(via).second) {
            continue;
        }
        for (const std::string &cname : via_node->consumers) {
            const FuncNode *consumer = ctx.dag.find_node(cname);
            if (consumer == nullptr) {
                continue;
            }
            for (const EdgeFootprint &e : consumer->incoming_edges) {
                if (e.producer_name != via) {
                    continue;
                }
                double per_point = 1.0;
                std::vector<std::string> dims;
                for (size_t d = 0; d < e.data_dependent_dims.size() && d < via_node->root_bounds.size(); ++d) {
                    if (e.data_dependent_dims[d]) {
                        const int k = (std::max)(1, e.distinct_index_exprs_per_dim[d]);
                        per_point *= k;
                        dims.push_back(std::to_string(k) + " of " +
                                       std::to_string(via_node->root_bounds[d].extent_est) + " along " +
                                       via_node->root_bounds[d].var);
                    }
                }
                if (!dims.empty()) {
                    const double recomputed =
                        static_cast<double>((std::max<int64_t>)(1, consumer->estimated_root_points)) * per_point;
                    const double ratio = producer_points / recomputed;
                    if (ratio >= 2.0) {
                        std::string s = cname + " reads " +
                                        (via == node.name ? "this " + format_bytes(buffer_bytes) + " buffer" :
                                                            "it (via inlined " + via + ")") +
                                        " with a data-dependent index, needing " + join_strings(dims, ", ") +
                                        " per point; computing ";
                        s += node.consumers.size() > 1 ? "a copy inside " + cname + " (clone_in)" :
                                                         "it inside " + cname;
                        return s + " would evaluate about " + format_ratio(ratio) + "x fewer points.";
                    }
                    continue;
                }
                const FuncScheduleSpec *cspec = ctx.tree.find_func(cname);
                const bool inlined = cspec != nullptr && cspec->placement == PlacementKind::ComputeInline &&
                                     !consumer->is_output;
                if (inlined && e.is_pointwise && !e.is_upsample && !e.is_downsample) {
                    frontier.push_back(cname);
                }
            }
        }
    }
    return {};
}

std::vector<int> resolve_cegar_bottlenecks(const TacticalContext &ctx) {
    if (ctx.bottleneck_indices != nullptr) {
        return *ctx.bottleneck_indices;
    }
    std::vector<int> out;
    if (ctx.telemetry == nullptr || ctx.telemetry->empty()) {
        return out;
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
    out.reserve(keep);
    for (size_t i = 0; i < keep; ++i) {
        out.push_back(ranked[i].first);
    }
    return out;
}

FuncProfileMetrics lookup_func_metrics(const TacticalContext &ctx, const std::string &name) {
    if (ctx.telemetry != nullptr) {
        if (auto it = ctx.telemetry->find(name); it != ctx.telemetry->end()) {
            return it->second;
        }
    }
    return {};
}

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
                         bool is_rvar) {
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

int cegar_lanes(const FuncNode &node, const HardwareModel &hw_model) {
    return !node.output_types.empty() ? hw_model.raw_profile.simd.natural_lanes(node.output_types[0]) : 4;
}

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

StagingSpec build_edge_staging_spec(const TacticalContext &ctx,
                                    const FuncNode &pnode,
                                    PlacementKind prod_placement,
                                    const FuncNode &anchor_node,
                                    const FuncScheduleSpec &anchor_spec,
                                    std::vector<std::string> consumer_funcs,
                                    const std::string &at_var,
                                    const std::vector<int64_t> &pbox,
                                    uint64_t est_bytes,
                                    MemoryType mem_type,
                                    bool adapt_gpu_threads,
                                    int override_gpu_bx,
                                    int override_gpu_by) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    StagingSpec wrap;
    wrap.kind = StagingKind::WrapEdge;
    wrap.consumer_funcs = std::move(consumer_funcs);
    wrap.anchor_func = anchor_node.name;
    wrap.compute_at_var = at_var;
    wrap.memory_type = mem_type;
    wrap.hoist_storage = false;
    wrap.vec_lanes = is_gpu ? 1 : natural_vector_lanes(pnode, ctx.hw_model.raw_profile);
    if (is_gpu && adapt_gpu_threads) {
        GPUCandidateConfig fb;
        fb.bx = ctx.tuning.tactics.shared_merge_block_x;
        fb.by = ctx.tuning.tactics.shared_merge_block_y;
        const auto [raw_hbx, raw_hby] = extract_effective_gpu_threads(anchor_spec, fb);
        const int hbx = (override_gpu_bx > 0) ? override_gpu_bx : raw_hbx;
        const int hby = (override_gpu_by > 0) ? override_gpu_by : raw_hby;
        const int64_t e0 = !pbox.empty() ? pbox[0] : 1;
        adapt_gpu_shared_in_threads(
            pnode, ctx.target, ctx.hw_model.raw_profile, e0, hbx, hby,
            wrap.bx, wrap.by, wrap.vec_lanes);
        const int raw_align = compute_coprime_stride_modulus(
            pnode, pbox, /*is_gpu_shared=*/true, wrap.vec_lanes,
            ctx.hw_model.raw_profile, ctx.tuning.grammar);
        // Preserve coprime bank-conflict padding on vectorized matrix/async operand panels, but
        // avoid non-power-of-two `align_storage` on scalar stencil wrappers (which lowers to
        // runtime 32-bit integer divisions on symbolic GPU block offsets).
        wrap.align_modulus =
            (wrap.vec_lanes >= 2 || (raw_align > 1 && (raw_align & (raw_align - 1)) == 0)) ?
                raw_align :
                0;
        if (ctx.tuning.grammar.enable_gpu_shared_async &&
            !ctx.hw_model.caps.async_copy_units.empty()) {
            GPUCandidateConfig ag;
            ag.use_async_shared_copy = true;
            try_upgrade_to_gpu_shared_async(
                pnode, anchor_node, prod_placement, pbox, ctx.target, ag,
                ctx.tuning.grammar, wrap);
        }
    } else {
        wrap.bx = ctx.tuning.tactics.shared_merge_block_x;
        wrap.by = ctx.tuning.tactics.shared_merge_block_y;
    }
    wrap.est_bytes = est_bytes;
    return wrap;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
