#include "RecomputeOrStore.h"
#include "RuleHelpers.h"

#include "ASLog.h"

#include <algorithm>
#include <set>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

double domain_points(const std::vector<DimBound> &dims) {
    double points = 1.0;
    for (const DimBound &d : dims) {
        points *= static_cast<double>((std::max)(int64_t{1}, d.extent_est));
    }
    return points;
}

// Points evaluated by one stage of a materialized Func.
double stage_points(const FuncNode &node, int stage_index) {
    if (stage_index <= 0 || stage_index >= static_cast<int>(node.stages.size())) {
        return static_cast<double>((std::max)(int64_t{1}, node.estimated_root_points));
    }
    const StageAnalysis &sa = node.stages[stage_index];
    return domain_points(sa.pure_dims) * domain_points(sa.rvars);
}

bool is_recompute_candidate(const FuncNode &node, const DAGInfo &dag) {
    // Structural cuts keep their placement rules. Inlining a gathered producer would also move its
    // producers into the gathering consumer, where bounds inference computes them over the whole
    // gathered range per tile.
    if (node.is_output || is_extern_func(node) || node.pyramid_octave >= 1 || node.is_structural_cut ||
        node.stages.size() != 1 || !node.stages[0].is_pure || !node.stages[0].rvars.empty() ||
        node.consumers.empty()) {
        return false;
    }
    if (node.func.get_contents().defined() && !node.func.can_be_inlined()) {
        return false;
    }
    for (const std::string &c : node.consumers) {
        const FuncNode *cn = dag.find_node(c);
        if (cn == nullptr || is_extern_func(*cn)) {
            return false;
        }
    }
    return true;
}

}  // namespace

void mark_cheaper_to_recompute(const Target &target, const HardwareProfile &hw, DAGInfo &dag) {
    const double ops_per_ns = (std::max)(1.0, hw.memory_system.sustained_gops > 0.0 ?
                                                  hw.memory_system.sustained_gops :
                                                  hw.memory_system.peak_fp32_gflops);
    const double dram_bytes_per_ns = (std::max)(1.0, hw.memory_system.sustained_dram_bw_gbps);
    // Device caches are not in the profile, so GPU intermediates are assumed to go through DRAM.
    // On CPU a materialized buffer is read back from cache only if the pipeline's intermediates
    // fit there together; otherwise later stages evict it before its consumers run.
    double intermediate_bytes = 0.0;
    for (const FuncNode &node : dag.nodes) {
        if (!node.is_output && !is_extern_func(node)) {
            intermediate_bytes += static_cast<double>(node.estimated_root_bytes);
        }
    }
    const bool spills_to_dram = target.has_gpu_feature() ||
                                intermediate_bytes > static_cast<double>(hw.cache_hierarchy.slc_or_l3_bytes);
    aslog(1) << "ProfileGuided [RecomputeOrStore]: " << ops_per_ns << " ops/ns, "
             << hw.memory_system.alloc_ns_per_byte << " ns/byte to allocate, " << dram_bytes_per_ns
             << " GB/s DRAM, intermediates " << intermediate_bytes / (1 << 20) << " MB"
             << (spills_to_dram ? " (spill to DRAM)" : "") << "\n";

    const int n = static_cast<int>(dag.nodes.size());
    // Points evaluated per Func once every `prefer_inline` Func is inlined into its consumers.
    std::vector<double> evals(n, 0.0);
    for (int i = n - 1; i >= 0; --i) {
        FuncNode &node = dag.nodes[i];
        node.prefer_inline = false;
        node.recompute_ns = 0.0;
        node.materialize_ns = 0.0;
        if (!is_recompute_candidate(node, dag)) {
            continue;
        }
        double inline_evals = 0.0;
        for (const std::string &cname : std::set<std::string>(node.consumers.begin(), node.consumers.end())) {
            const FuncNode *consumer = dag.find_node(cname);
            const int ci = dag.name_to_index.at(cname);
            for (const EdgeFootprint &edge : consumer->incoming_edges) {
                if (edge.producer_name == node.name) {
                    const double consumer_evals =
                        consumer->prefer_inline ? evals[ci] : stage_points(*consumer, edge.consumer_stage);
                    inline_evals += (std::max)(1, edge.call_site_count) * consumer_evals;
                }
            }
        }
        if (inline_evals <= 0.0) {
            continue;
        }
        const OpCounts &ops = node.stages[0].ops;
        const double ops_per_point = static_cast<double>((std::max)(int64_t{1}, ops.total_alu_ops() + ops.loads));
        const double points = static_cast<double>((std::max)(int64_t{1}, node.estimated_root_points));
        const double bytes = static_cast<double>((std::max)(int64_t{1}, node.estimated_root_bytes));
        node.recompute_ns = inline_evals * ops_per_point / ops_per_ns;
        node.materialize_ns = points * ops_per_point / ops_per_ns +
                              bytes * hw.memory_system.alloc_ns_per_byte +
                              (spills_to_dram ? 2.0 * bytes / dram_bytes_per_ns : 0.0);
        if (node.recompute_ns < node.materialize_ns) {
            node.prefer_inline = true;
            evals[i] = inline_evals;
            aslog(1) << "ProfileGuided [RecomputeOrStore]: inline " << node.name << " (recompute "
                     << node.recompute_ns * 1e-6 << " ms < materialize " << node.materialize_ns * 1e-6
                     << " ms)\n";
        }
    }
}

bool nothing_anchored_to(const ScheduleTree &tree, const std::string &func_name) {
    for (const FuncScheduleSpec &spec : tree.funcs) {
        if (spec.compute_at_func == func_name || spec.store_at_func == func_name ||
            spec.compute_with_func == func_name) {
            return false;
        }
        for (const VirtualStageSpec &vn : spec.virtual_nodes) {
            if (vn.anchor_func == func_name || vn.compute_with_peer_func == func_name) {
                return false;
            }
        }
        for (const StageScheduleSpec &st : spec.stages) {
            for (const PrefetchSpec &pf : st.prefetches) {
                if (pf.target_func == func_name) {
                    return false;
                }
            }
        }
    }
    return true;
}

int inline_cheaper_to_recompute(ScheduleTree &tree, const DAGInfo &dag) {
    int rewritten = 0;
    const size_t n = (std::min)(tree.funcs.size(), dag.nodes.size());
    for (size_t i = 0; i < n; ++i) {
        const FuncNode &node = dag.nodes[i];
        FuncScheduleSpec &spec = tree.funcs[i];
        if (node.prefer_inline && spec.placement == PlacementKind::ComputeRoot &&
            !spec.has_lock(ScheduleLock::Placement) && nothing_anchored_to(tree, node.name)) {
            spec.placement = PlacementKind::ComputeInline;
            ++rewritten;
        }
    }
    return rewritten;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
