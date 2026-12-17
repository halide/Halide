#include "tactics/TacticSupport.h"

#include "analysis/Dataflow.h"
#include "estimates/Estimates.h"
#include "schedule/Simulation.h"
#include "synthesis/StorageGPU.h"
#include "synthesis/Tiling.h"
#include "util/Format.h"

#include <algorithm>
#include <set>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

void emit_move(std::vector<ScheduleMove> &out,
               std::string tactic_name,
               const std::string &target_func,
               ScheduleTree cand,
               int subgraph_id,
               std::set<std::string> mutated_funcs,
               double delta_ns,
               std::string rationale,
               uint32_t domains_mask,
               DecisionStage stage) {
    if (!rationale.empty()) {
        auto stamp = [&](const std::string &fname) {
            if (FuncScheduleSpec *fs = cand.find_func(fname)) {
                record_tactic_attribution(
                    *fs, TacticAttribution{tactic_name, rationale, domains_mask, -1.0, -1.0});
            }
        };
        if (!mutated_funcs.empty()) {
            for (const std::string &fn : mutated_funcs) {
                stamp(fn);
            }
        } else if (!target_func.empty()) {
            stamp(target_func);
        }
    }
    out.push_back(ScheduleMove{std::move(tactic_name), target_func, std::move(cand), delta_ns,
                               subgraph_id, std::move(mutated_funcs), std::move(rationale),
                               domains_mask, stage});
}

std::vector<int> root_host_indices(const FuncGraphInfo &dag, const ScheduleTree &tree) {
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

std::vector<int> resolve_cegar_bottlenecks(const TacticContext &ctx) {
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

FuncProfileMetrics lookup_func_metrics(const TacticContext &ctx, const std::string &name) {
    if (ctx.telemetry != nullptr) {
        if (auto it = ctx.telemetry->find(name); it != ctx.telemetry->end()) {
            return it->second;
        }
    }
    return {};
}

int natural_output_lanes(const FuncNode &node, const HardwareModel &hw_model) {
    return !node.output_types.empty() ? hw_model.raw_profile.simd.natural_lanes(node.output_types[0]) : 4;
}

void resync_gpu_shared_children(ScheduleTree &tree,
                                const FuncNode &host_node,
                                const TacticContext &ctx) {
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

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
