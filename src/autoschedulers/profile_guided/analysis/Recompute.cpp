#include "analysis/Recompute.h"

#include "analysis/Dataflow.h"
#include "hardware/Model.h"

#include "ASLog.h"

#include <algorithm>
#include <set>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// GPU kernel launch latency fallback is now owned by `HardwareModel::costs`.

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

bool is_recompute_candidate(const FuncNode &node, const FuncGraphInfo &dag, bool is_gpu) {
    // Structural cuts keep their placement rules. Inlining a gathered producer would also move its
    // producers into the gathering consumer, where bounds inference computes them over the whole
    // gathered range per tile. Single-octave GPU sub-lattices (`max_pyramid_depth == 1`, e.g. Bayer
    // 2x2 deinterleave -> demosaic -> interleave) are eligible to save kernel launches, whereas CPU
    // sub-lattices and multi-octave pyramids keep `StoreAtComputeAt` ring / octave boundaries intact.
    const bool in_pyramid_sublattice =
        node.pyramid_octave >= 1 && (!is_gpu || dag.max_pyramid_depth >= 2);
    if (node.is_output || is_extern_func(node) || in_pyramid_sublattice || node.is_structural_cut ||
        node.stages.size() != 1 || !node.stages[0].is_pure || !node.stages[0].rvars.empty() ||
        node.consumers.empty()) {
        return false;
    }
    if (!can_inline_func(node)) {
        return false;
    }
    bool has_reduction_consumer = false;
    for (const std::string &c : node.consumers) {
        const FuncNode *cn = dag.find_node(c);
        if (cn == nullptr || is_extern_func(*cn)) {
            return false;
        }
        if (cn->stages.size() >= 2) {
            has_reduction_consumer = true;
        }
    }
    // A multi-consumer pure Func feeding at least one multi-stage reduction and reading a
    // non-extern, non-boundary-wrapper computed producer (e.g. `cost` reading `diff` and feeding
    // variance reductions plus the cost pyramid in `lens_blur`) should stay eligible for L1/L2
    // nested fusion rather than being unconditionally inlined.
    if (has_reduction_consumer && node.consumers.size() >= 2) {
        for (const std::string &p : node.producers) {
            if (const FuncNode *pn = dag.find_node(p);
                pn != nullptr && !is_extern_func(*pn) && !pn->is_structural_cut &&
                !is_pure_input_boundary_wrapper(dag, *pn, total_node_alu_ops(*pn))) {
                return false;
            }
        }
    }
    return true;
}

}  // namespace

void mark_cheaper_to_recompute(const Target &target,
                               const HardwareProfile &hw,
                               FuncGraphInfo &dag,
                               const PrunerConfig &prune_cfg) {
    TuningConfig cfg;
    cfg.pruner = prune_cfg;
    const HardwareModel hw_model = HardwareModel::from_profile(target, hw, cfg);
    const bool is_gpu = hw_model.caps.is_gpu;
    const double ops_per_ns = (std::max)(1.0, hw_model.costs.sustained_alu_ops_per_ns);
    const double dram_bytes_per_ns = (std::max)(1.0, hw.memory_system.sustained_dram_bw_gbps);
    const double launch_ns = is_gpu ? hw_model.costs.launch_or_barrier_ns : 0.0;
    // Discrete GPUs lack a profiled LLC, so intermediates go through VRAM. On unified-memory GPUs
    // (Apple Silicon SLC) and CPUs, intermediates stay in SLC/LLC only if their total fits there.
    double intermediate_bytes = 0.0;
    for (const FuncNode &node : dag.nodes) {
        if (!node.is_output && !is_extern_func(node)) {
            intermediate_bytes += static_cast<double>(node.estimated_root_bytes);
        }
    }
    const MemoryTierSpec *slc_tier = hw_model.memory.find_tier(MemoryTierId::SLCOrLLC);
    const double slc_cap = slc_tier != nullptr ? static_cast<double>(slc_tier->capacity_bytes) : 0.0;
    const bool fits_in_slc = slc_cap > 0.0 && intermediate_bytes <= slc_cap;
    const bool spills_to_dram = !fits_in_slc;
    // Unified-memory GPU kernels still write and read back global buffers through the GPU L2 / SLC
    // hierarchy even when avoiding off-package DRAM.
    const double mem_roundtrip_bw =
        spills_to_dram ? dram_bytes_per_ns :
                         (is_gpu ? (prune_cfg.slc_over_dram_bw * dram_bytes_per_ns) : 0.0);
    aslog(1) << "ProfileGuided [RecomputeOrStore]: " << ops_per_ns << " ops/ns, "
             << hw_model.costs.alloc_ns_per_byte << " ns/byte to allocate, "
             << (is_gpu ? std::to_string(launch_ns * 1e-3) + " us launch, " : "")
             << dram_bytes_per_ns << " GB/s DRAM, intermediates " << intermediate_bytes / (1 << 20) << " MB"
             << (spills_to_dram ? " (spill to DRAM)" : " (SLC/LLC resident)") << "\n";

    const int n = static_cast<int>(dag.nodes.size());
    // Points evaluated per Func once every `prefer_inline` Func is inlined into its consumers.
    std::vector<double> evals(n, 0.0);
    for (int i = n - 1; i >= 0; --i) {
        FuncNode &node = dag.nodes[i];
        node.prefer_inline = false;
        node.recompute_ns = 0.0;
        node.materialize_ns = 0.0;
        if (!is_recompute_candidate(node, dag, is_gpu)) {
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
        // On GPU, a DRAM-spilling Func (`bytes > slc_cap`) with no incoming spatial stencil halo
        // (e.g. a pointwise LUT-remapped volume broadcast across a channel axis) recomputes out of
        // registers/L1 rather than at the DRAM-bound 2D-stencil probe rate.
        double eff_ops_per_ns = ops_per_ns;
        if (is_gpu && spills_to_dram && slc_cap > 0.0 && bytes > slc_cap &&
            hw.memory_system.peak_fp32_gflops > 0.0) {
            bool has_spatial_halo_in = false;
            for (const EdgeFootprint &ef : node.incoming_edges) {
                if (ef.is_downsample || ef.is_upsample) {
                    has_spatial_halo_in = true;
                    break;
                }
                for (int64_t sp : ef.stencil_span_per_dim) {
                    if (sp > 1) {
                        has_spatial_halo_in = true;
                        break;
                    }
                }
                if (has_spatial_halo_in) {
                    break;
                }
            }
            if (!has_spatial_halo_in) {
                eff_ops_per_ns = (std::max)(
                    eff_ops_per_ns,
                    prune_cfg.gpu_sustained_peak_fraction * hw.memory_system.peak_fp32_gflops);
            }
        }
        node.recompute_ns = inline_evals * ops_per_point / eff_ops_per_ns;
        node.materialize_ns = points * ops_per_point / eff_ops_per_ns +
                              launch_ns +
                              bytes * hw.memory_system.alloc_ns_per_byte +
                              (mem_roundtrip_bw > 0.0 ? 2.0 * bytes / mem_roundtrip_bw : 0.0);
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
        for (const StagingSpec &vn : spec.stagings) {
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

int inline_cheaper_to_recompute(ScheduleTree &tree, const FuncGraphInfo &dag) {
    int rewritten = 0;
    const size_t n = (std::min)(tree.funcs.size(), dag.nodes.size());
    for (size_t i = 0; i < n; ++i) {
        const FuncNode &node = dag.nodes[i];
        FuncScheduleSpec &spec = tree.funcs[i];
        const bool has_split_cone = std::any_of(
            spec.stagings.begin(), spec.stagings.end(),
            [](const StagingSpec &vn) { return vn.kind == StagingKind::SplitCone; });
        if (node.prefer_inline && spec.placement == PlacementKind::ComputeRoot &&
            !has_split_cone &&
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
