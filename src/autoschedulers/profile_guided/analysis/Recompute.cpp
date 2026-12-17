#include "analysis/Recompute.h"

#include "analysis/Dataflow.h"
#include "estimates/CostAlgebra.h"
#include "hardware/Model.h"

#include "ASLog.h"

#include <algorithm>
#include <string>
#include <vector>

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

bool edge_matches_producer(const EdgeFootprint &edge, const FuncNode &producer) {
    if (edge.producer_idx != kInvalidFuncId && producer.topo_index >= 0) {
        return edge.producer_idx == producer.topo_index;
    }
    return edge.producer_name == producer.name;
}

bool is_recompute_candidate(const FuncNode &node, const FuncGraphInfo &dag, bool is_gpu) {
    // Structural cuts keep their placement rules. Inlining a gathered producer would also move its
    // producers into the gathering consumer, where bounds inference computes them over the whole
    // gathered range per tile. Single-octave GPU sub-lattices (`max_pyramid_depth == 1`, e.g. Bayer
    // 2x2 deinterleave -> demosaic -> interleave) are eligible to save kernel launches, whereas CPU
    // sub-lattices and multi-octave pyramids keep `StoreAtComputeAt` ring / octave boundaries intact.
    const bool in_pyramid_sublattice =
        node.pyramid_octave >= 1 && (!is_gpu || dag.max_pyramid_depth >= 2);
    const size_t num_consumers = !node.consumer_indices.empty() ?
                                     node.consumer_indices.size() :
                                     node.consumers.size();
    if (node.is_output || is_extern_func(node) || in_pyramid_sublattice || node.is_structural_cut ||
        node.stages.size() != 1 || !node.stages[0].is_pure || !node.stages[0].rvars.empty() ||
        num_consumers == 0) {
        return false;
    }
    if (!can_inline_func(node)) {
        return false;
    }
    bool has_reduction_consumer = false;
    bool any_invalid_consumer = false;
    if (!node.consumer_indices.empty()) {
        for (FuncId cid : node.consumer_indices) {
            const FuncNode *cn = dag.node_at(cid);
            if (cn == nullptr || is_extern_func(*cn)) {
                return false;
            }
            if (cn->stages.size() >= 2) {
                has_reduction_consumer = true;
            }
        }
    } else {
        for (const std::string &c : node.consumers) {
            const FuncNode *cn = dag.node_at(dag.find_node_index(c));
            if (cn == nullptr || is_extern_func(*cn)) {
                any_invalid_consumer = true;
                break;
            }
            if (cn->stages.size() >= 2) {
                has_reduction_consumer = true;
            }
        }
        if (any_invalid_consumer) {
            return false;
        }
    }
    // A multi-consumer pure Func feeding at least one multi-stage reduction and reading a
    // non-extern, non-boundary-wrapper computed producer (e.g. `cost` reading `diff` and feeding
    // variance reductions plus the cost pyramid in `lens_blur`) should stay eligible for L1/L2
    // nested fusion rather than being unconditionally inlined.
    if (has_reduction_consumer && num_consumers >= 2) {
        bool has_computed_producer = false;
        detail::for_each_direct_producer_id(dag, node, [&](FuncId pid) {
            if (const FuncNode *pn = dag.node_at(pid)) {
                if (!is_extern_func(*pn) && !pn->is_structural_cut &&
                    !is_pure_input_boundary_wrapper(dag, *pn, total_node_alu_ops(*pn))) {
                    has_computed_producer = true;
                }
            }
        });
        if (has_computed_producer) {
            return false;
        }
    }
    return true;
}

}  // namespace

void mark_cheaper_to_recompute(const Target &target,
                               const HardwareProfile &hw,
                               FuncGraphInfo &dag,
                               const TuningConfig &tuning) {
    const HardwareModel hw_model = HardwareModel::from_profile(target, hw, tuning);
    const bool is_gpu = hw_model.caps.is_gpu;
    const double ops_per_ns = (std::max)(1.0, hw_model.costs.sustained_alu_ops_per_ns);
    const double dram_bytes_per_ns = (std::max)(1.0, hw_model.costs.structural_dram_bw_bytes_per_ns);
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
    const bool charge_mem_roundtrip = spills_to_dram || is_gpu;
    const double mem_roundtrip_bw =
        spills_to_dram ? dram_bytes_per_ns :
                         (std::max)(1.0, tuning.pruner.slc_over_dram_bw * dram_bytes_per_ns);
    aslog(1) << "ProfileGuided [RecomputeOrStore]: " << ops_per_ns << " ops/ns, "
             << hw_model.costs.alloc_ns_per_byte << " ns/byte to allocate, "
             << (is_gpu ? std::to_string(launch_ns * 1e-3) + " us launch, " : "")
             << dram_bytes_per_ns << " GB/s DRAM, intermediates " << intermediate_bytes / (1 << 20) << " MB"
             << (spills_to_dram ? " (spill to DRAM)" : " (SLC/LLC resident)") << "\n";

    const int n = static_cast<int>(dag.nodes.size());
    // Points evaluated per Func once every `prefer_inline` Func is inlined into its consumers.
    std::vector<double> evals(n, 0.0);
    FuncBitSet seen_consumers(static_cast<size_t>(n));
    for (int i = n - 1; i >= 0; --i) {
        FuncNode &node = dag.nodes[i];
        node.prefer_inline = false;
        node.recompute_ns = 0.0;
        node.materialize_ns = 0.0;
        if (!is_recompute_candidate(node, dag, is_gpu)) {
            continue;
        }
        double inline_evals = 0.0;
        seen_consumers.clear();
        detail::for_each_direct_consumer_id(dag, node, [&](FuncId ci) {
            if (seen_consumers.test(ci)) {
                return;
            }
            seen_consumers.set(ci);
            const FuncNode *consumer = dag.node_at(ci);
            if (consumer == nullptr) {
                return;
            }
            for (const EdgeFootprint &edge : consumer->incoming_edges) {
                const bool match = (edge.consumer_idx == kInvalidFuncId || edge.consumer_idx == ci) &&
                                   edge_matches_producer(edge, node);
                if (match) {
                    const double consumer_evals =
                        consumer->prefer_inline ? evals[ci] : stage_points(*consumer, edge.consumer_stage);
                    inline_evals += (std::max)(1, edge.call_site_count) * consumer_evals;
                }
            }
        });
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
            hw_model.costs.peak_compute_ops_per_ns > 0.0) {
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
                eff_ops_per_ns = (std::max)(eff_ops_per_ns,
                                            tuning.pruner.gpu_sustained_peak_fraction * hw_model.costs.peak_compute_ops_per_ns);
            }
        }
        InlineVsMaterializeComparison cmp = compare_inline_vs_materialize_ns(
            inline_evals,
            points,
            ops_per_point,
            charge_mem_roundtrip ? bytes : 0.0,
            eff_ops_per_ns,
            mem_roundtrip_bw,
            charge_mem_roundtrip ? hw_model.costs.alloc_ns_per_byte : 0.0,
            launch_ns);
        if (!charge_mem_roundtrip) {
            cmp.materialize_ns += bytes * (std::max)(0.0, hw_model.costs.alloc_ns_per_byte);
        }
        node.recompute_ns = cmp.recompute_ns;
        node.materialize_ns = cmp.materialize_ns;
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
