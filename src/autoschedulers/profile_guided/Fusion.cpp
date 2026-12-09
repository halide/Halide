#include "Fusion.h"

#include "Helpers.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

int64_t sat_mul_i64(int64_t a, int64_t b) {
    if (a <= 0 || b <= 0) {
        return 0;
    }
    if (a > (std::numeric_limits<int64_t>::max)() / b) {
        return (std::numeric_limits<int64_t>::max)();
    }
    return a * b;
}

// Checks whether a pyramid node (`pyramid_octave >= 1`) has outer independent slice dimensions
// (`d >= 2`, e.g., `(z, c)` in a 4D cost volume) whose per-slice working set fits in per-core L2,
// allowing all octaves to fuse inside an unsplit spatial `(x, y)` loop without `TrimNoOps` blowup.
bool is_slice_parallel_pyramid_node(const FuncGraphInfo &dag,
                                    const FuncNode &node,
                                    int eff_threads,
                                    int64_t multiscale_l2_fit_bytes) {
    if (node.pyramid_octave < 1 || node.root_bounds.size() < 3) {
        return false;
    }
    int64_t slice_vol = 1;
    for (size_t d = 2; d < node.root_bounds.size(); ++d) {
        slice_vol = sat_mul_i64(slice_vol, (std::max)(int64_t{1}, node.root_bounds[d].extent_est));
    }
    if (slice_vol < (std::max)(4, eff_threads / 2)) {
        return false;
    }
    for (const EdgeFootprint &ef : node.incoming_edges) {
        if (ef.has_data_dependent_gather) {
            return false;
        }
        for (size_t d = 2; d < ef.stencil_span_per_dim.size(); ++d) {
            if (ef.stencil_span_per_dim[d] > 1) {
                return false;
            }
        }
    }
    for (const std::string &cname : node.consumers) {
        const FuncNode *cn = dag.find_node(cname);
        if (!cn || cn->root_bounds.size() < node.root_bounds.size()) {
            return false;
        }
        for (const EdgeFootprint &ef : cn->incoming_edges) {
            if (ef.producer_name != node.name) {
                continue;
            }
            if (ef.has_data_dependent_gather) {
                return false;
            }
            for (size_t d = 2; d < ef.stencil_span_per_dim.size(); ++d) {
                if (ef.stencil_span_per_dim[d] > 1) {
                    return false;
                }
            }
        }
    }
    const int64_t per_slice_bytes = (node.estimated_root_bytes + slice_vol - 1) / slice_vol;
    return per_slice_bytes * 2 <= multiscale_l2_fit_bytes;
}

// Estimates the DRAM round-trip + barrier/launch cost (in nanoseconds) saved by fusing `node`
// instead of materializing its full root domain to DRAM.
double estimate_saved_root_roundtrip_ns(const FuncNode &node,
                                        bool is_gpu,
                                        const HardwareProfile &hw,
                                        const PrunerTuningConfig &ptune) {
    const double dram_gbps = (std::max)(8.0, hw.memory_system.sustained_dram_bw_gbps);
    const double root_bytes = static_cast<double>((std::max)(int64_t{1}, node.estimated_root_bytes));
    const double sync_ns =
        is_gpu ? (hw.memory_system.gpu_launch_ns > 0.0 ? hw.memory_system.gpu_launch_ns : ptune.gpu_kernel_launch_ns) :
                 ptune.cpu_parallel_barrier_ns;
    const double alloc_ns = root_bytes * hw.memory_system.alloc_ns_per_byte;
    return (2.0 * root_bytes / dram_gbps) + alloc_ns + sync_ns;
}

// Estimates single-device compute rate in GFLOP/s (10^9 ops/s = ops/ns) from `hw`.
double effective_compute_ops_per_ns(bool is_gpu, const HardwareProfile &hw) {
    const double peak = (std::max)(32.0, hw.memory_system.peak_fp32_gflops);
    // Conservative 35% sustained scalar/vector FMA issue efficiency for halo overhead costing.
    return (is_gpu ? 0.35 : 0.40) * peak;
}

}  // namespace

void solve_fusion_cuts(const Target &target,
                       const HardwareProfile &hw,
                       const TuningConfig &tuning,
                       FuncGraphInfo &dag) {
    const int num_nodes = static_cast<int>(dag.nodes.size());
    const bool is_gpu = target.has_gpu_feature();
    const int eff_threads = (std::max)(1, hw.core_topology.effective_threads());
    const uint64_t l2_bytes = hw.cache_hierarchy.l2_bytes_per_core > 0 ?
                                  hw.cache_hierarchy.l2_bytes_per_core :
                                  1048576ULL;
    const int64_t multiscale_l2_fit_bytes = static_cast<int64_t>(
        tuning.func_graph.multiscale_l2_fit_fraction * static_cast<double>(l2_bytes));
    const int64_t l3_cap_bytes = static_cast<int64_t>(
        hw.cache_hierarchy.slc_or_l3_bytes > 0 ? hw.cache_hierarchy.slc_or_l3_bytes : (32ULL << 20));
    const uint64_t gpu_shared_cap = static_cast<uint64_t>(
        tuning.grammar.gpu_shared_utilization_cap *
        static_cast<double>(hw.gpu.threadgroup_memory_bytes > 0 ? hw.gpu.threadgroup_memory_bytes : 32768));

    // Count distinct non-zero pyramid octaves across `dag` to distinguish genuine multi-octave
    // pyramids (`lens_blur`, `local_laplacian`, `interpolate` with >=3 octaves) from single-scale
    // decimated bilateral grids (`bilateral_grid`, `bgu` with 1 coarse octave).
    std::set<int> nonzero_octaves;
    for (const FuncNode &fn : dag.nodes) {
        if (fn.pyramid_octave > 0) {
            nonzero_octaves.insert(fn.pyramid_octave);
        }
    }
    const int distinct_nonzero_octaves = static_cast<int>(nonzero_octaves.size());

    // Track cumulative shared-memory bytes and minimum octave along non-cut upsampling chains on
    // GPU so <= 2 octaves fuse per kernel rather than building a 48-node mega-kernel.
    std::vector<uint64_t> gpu_upsample_chain_shared_bytes(static_cast<size_t>(num_nodes), 0);
    std::vector<int> gpu_chain_min_octave(static_cast<size_t>(num_nodes), 0);
    for (int i = 0; i < num_nodes; ++i) {
        gpu_chain_min_octave[static_cast<size_t>(i)] = dag.nodes[static_cast<size_t>(i)].pyramid_octave;
    }

    for (int i = num_nodes - 1; i >= 0; --i) {
        FuncNode &node = dag.nodes[i];
        auto mark_cut = [&](const std::string &reason) {
            if (!node.is_structural_cut) {
                node.is_structural_cut = true;
                node.cut_reason = reason;
            }
        };

        // 1. Hard semantic boundaries required by Halide's execution model.
        if (node.is_output) {
            mark_cut("pipeline_output");
        }
        if (node.is_extern) {
            mark_cut("extern_stage");
        }
        for (const StageAnalysis &sa : node.stages) {
            if (sa.has_scatter_store) {
                // If spatial dimensions 0 and 1 are pure un-scattered variables on all update stages
                // (e.g. `histogram(x, y, clamp(...), c)` in bilateral grids), each `(x, y)` tile
                // owns a disjoint sub-grid: on CPU it stays in L1/L2 without a DRAM cut; on GPU, if
                // a single pointwise-(x, y) consumer can host an `8x8` tile inside `GPUShared`, cut
                // that consumer instead (`scatter_consumer_root`) so the histogram stays in `GPUShared`.
                bool spatially_pure_scatter =
                    node.root_bounds.size() >= 3 &&
                    (!is_gpu ? node.estimated_root_bytes <= l3_cap_bytes :
                               (node.consumers.size() == 1 && node.root_bounds[0].extent_est >= 8 &&
                                node.root_bounds[1].extent_est >= 8)) &&
                    node.func.get_contents().defined() && node.func.has_pure_definition() &&
                    node.func.args().size() >= 3;
                if (spatially_pure_scatter) {
                    const std::string &v0 = node.func.args()[0];
                    const std::string &v1 = node.func.args()[1];
                    for (const Definition &udef : node.func.updates()) {
                        if (udef.args().size() < 2) {
                            spatially_pure_scatter = false;
                            break;
                        }
                        const Variable *a0 = udef.args()[0].as<Variable>();
                        const Variable *a1 = udef.args()[1].as<Variable>();
                        if (!a0 || !a1 || a0->name != v0 || a1->name != v1 ||
                            a0->reduction_domain.defined() || a1->reduction_domain.defined()) {
                            spatially_pure_scatter = false;
                            break;
                        }
                    }
                }
                if (spatially_pure_scatter && is_gpu) {
                    FuncNode *cnode = dag.find_node(node.consumers[0]);
                    const int64_t b0 = (std::max)(int64_t{1}, node.root_bounds[0].extent_est);
                    const int64_t b1 = (std::max)(int64_t{1}, node.root_bounds[1].extent_est);
                    const uint64_t cell_bytes = static_cast<uint64_t>(
                        (node.estimated_root_bytes + b0 * b1 - 1) / (b0 * b1));
                    const uint64_t shared_budget =
                        hw.gpu.threadgroup_memory_bytes > 0 ?
                            hw.gpu.threadgroup_memory_bytes :
                            uint64_t{49152};
                    bool cons_ok =
                        (cnode != nullptr && cnode->root_bounds.size() == node.root_bounds.size() &&
                         cell_bytes > 0 && cell_bytes * 64ULL <= shared_budget);
                    if (cons_ok) {
                        for (const EdgeFootprint &ef : cnode->incoming_edges) {
                            if (ef.producer_name == node.name &&
                                (ef.is_downsample || ef.is_upsample || ef.has_data_dependent_gather)) {
                                cons_ok = false;
                                break;
                            }
                        }
                    }
                    if (cons_ok) {
                        if (!cnode->is_structural_cut) {
                            cnode->is_structural_cut = true;
                            cnode->cut_reason = "scatter_consumer_root";
                        }
                    } else {
                        spatially_pure_scatter = false;
                    }
                }
                if (!spatially_pure_scatter) {
                    mark_cut("histogram_scatter");
                }
            } else if (sa.has_sequential_self_dep && sa.pure_dims.empty()) {
                mark_cut("sequential_recurrence");
            }
        }

        // 2. Inspect outgoing edge geometry (gathers, decimation, upsampling).
        bool has_gather_consumer = false;
        bool has_downsample_octave_change = false;
        bool has_upsample_octave_change = false;
        bool has_coarse_upsample_consumer = false;
        bool all_consumers_upsample = !node.consumers.empty();
        int max_upsample_decim = 1;

        for (const std::string &cname : node.consumers) {
            const FuncNode *cnode = dag.find_node(cname);
            if (!cnode) {
                continue;
            }
            bool c_upsamples = false;
            for (const EdgeFootprint &ef : cnode->incoming_edges) {
                if (ef.producer_name != node.name) {
                    continue;
                }
                if (ef.has_data_dependent_gather) {
                    has_gather_consumer = true;
                }
                if (cnode->pyramid_octave != node.pyramid_octave && ef.is_downsample) {
                    has_downsample_octave_change = true;
                }
                if (ef.is_upsample) {
                    c_upsamples = true;
                    if (cnode->pyramid_octave != node.pyramid_octave) {
                        has_upsample_octave_change = true;
                    }
                    max_upsample_decim = (std::max)(max_upsample_decim, ef.decimation_factor);
                    if (ef.decimation_factor >= 4) {
                        has_coarse_upsample_consumer = true;
                    }
                }
            }
            if (!c_upsamples) {
                all_consumers_upsample = false;
            }
        }

        // 3. Slice-independent 4D+ pyramids (e.g., `(x, y, z, c)` cost volumes where `max_pyramid_depth >= 3`)
        //    fuse across octaves `1..J-1` inside unsplit outer `(z, c)` slice loops; mark the sink octave
        //    whose consumer collapses slice dimensions (`cn->root_bounds.size() < node.root_bounds.size()`)
        //    as a `ComputeRoot` cut so clamped octaves never inline into a spatially split reduction.
        bool slice_dims_collapsed_downstream = false;
        if (!is_gpu &&
            distinct_nonzero_octaves >= tuning.func_graph.multiscale_min_pyramid_depth &&
            node.root_bounds.size() >= 4) {
            for (const std::string &cname : node.consumers) {
                if (const FuncNode *cn = dag.find_node(cname)) {
                    if (cn->root_bounds.size() < node.root_bounds.size()) {
                        slice_dims_collapsed_downstream = true;
                        break;
                    }
                }
            }
        }
        node.has_slice_independent_pyramid =
            (!is_gpu &&
             distinct_nonzero_octaves >= tuning.func_graph.multiscale_min_pyramid_depth &&
             is_slice_parallel_pyramid_node(dag, node, eff_threads, multiscale_l2_fit_bytes));
        if (slice_dims_collapsed_downstream) {
            node.has_slice_independent_pyramid = true;
            mark_cut("slice_pyramid_sink");
        } else if (!is_gpu &&
                   distinct_nonzero_octaves >= tuning.func_graph.multiscale_min_pyramid_depth &&
                   node.pyramid_octave == 0 && node.root_bounds.size() >= 4 &&
                   has_downsample_octave_change && node.consumers.size() >= 2 &&
                   node.estimated_root_bytes > multiscale_l2_fit_bytes) {
            mark_cut("multiscale_boundary");
        }

        if (has_gather_consumer) {
            mark_cut("data_dependent_gather");
        }

        // 4. Coarse sublinear brick sources (`decimation >= 4`, e.g., bilateral affine solver `line`).
        if (has_coarse_upsample_consumer) {
            bool has_multistage_coarse_cone = (node.stages.size() >= 2);
            if (!has_multistage_coarse_cone) {
                for (const std::string &pname : node.producers) {
                    const FuncNode *pnode = dag.find_node(pname);
                    if (pnode && !pnode->is_structural_cut && pnode->stages.size() >= 2) {
                        has_multistage_coarse_cone = true;
                        break;
                    }
                }
            }
            if (has_multistage_coarse_cone ||
                (is_gpu && node.estimated_root_bytes >= tuning.func_graph.multiscale_min_cut_bytes)) {
                mark_cut("coarse_upsample_source");
            }
        }

        // 5. Roofline DP over multi-scale pyramid boundaries:
        //    - Single-consumer upsampling chains on CPU (`interpolated[1..8]`, `outGPyramid[1..4]`)
        //      use monotonically folded 4-row strip buffers (< 16 KB/octave in L1/L2) -> keep FUSED
        //      for octaves whose full domain exceeds `tiny_coarse_octave_bytes` (8 KB), cutting only
        //      tiny coarse tail octaves (`j >= 5`) so parallel strips never redundantly recompute the apex.
        //    - On GPU, fuse consecutive upsampling octaves into `GPUShared` up to 2 octaves and
        //      `gpu_shared_cap`, eliminating redundant launches without creating 48-node kernels.
        if (is_gpu && !node.is_structural_cut) {
            int min_oct = node.pyramid_octave;
            uint64_t max_sh = 0;
            for (const std::string &cname : node.consumers) {
                if (const FuncNode *cn = dag.find_node(cname)) {
                    if (!cn->is_structural_cut) {
                        min_oct = (std::min)(min_oct, gpu_chain_min_octave[cn->topo_index]);
                        max_sh = (std::max)(max_sh, gpu_upsample_chain_shared_bytes[cn->topo_index]);
                    }
                }
            }
            gpu_chain_min_octave[i] = min_oct;
            gpu_upsample_chain_shared_bytes[i] = max_sh;
        }
        if (!node.is_structural_cut && dag.max_pyramid_depth >= tuning.func_graph.multiscale_min_pyramid_depth &&
            !node.has_slice_independent_pyramid) {
            const bool is_upsample_half_step_or_wrap =
                (node.consumers.size() == 1 && node.stages.size() == 1 && !has_gather_consumer &&
                 (node.is_wrapper ||
                  (node.incoming_edges.size() == 1 && node.incoming_edges[0].is_upsample)));
            if (is_gpu && has_upsample_octave_change && all_consumers_upsample &&
                node.consumers.size() <= 2 && !is_upsample_half_step_or_wrap) {
                uint64_t downstream_sh = 0;
                int downstream_min_oct = node.pyramid_octave;
                for (const std::string &cname : node.consumers) {
                    if (const FuncNode *cn = dag.find_node(cname)) {
                        if (!cn->is_structural_cut) {
                            downstream_sh = (std::max)(downstream_sh,
                                                       gpu_upsample_chain_shared_bytes[cn->topo_index]);
                            downstream_min_oct = (std::min)(downstream_min_oct,
                                                            gpu_chain_min_octave[cn->topo_index]);
                        }
                    }
                }
                const int64_t tile_w = (64 + max_upsample_decim - 1) / (std::max)(1, max_upsample_decim) + 4;
                const int64_t tile_h = (32 + max_upsample_decim - 1) / (std::max)(1, max_upsample_decim) + 4;
                int64_t extra_planes = 1;
                for (size_t d = 2; d < node.root_bounds.size(); ++d) {
                    extra_planes = sat_mul_i64(extra_planes, (std::max)(int64_t{1}, node.root_bounds[d].extent_est));
                }
                const uint64_t my_sh_bytes = static_cast<uint64_t>(
                    sat_mul_i64(sat_mul_i64(tile_w, tile_h),
                                sat_mul_i64(extra_planes, (std::max)(1, node.bytes_per_point))));
                if ((node.pyramid_octave - downstream_min_oct) < 2 &&
                    downstream_sh + my_sh_bytes <= gpu_shared_cap &&
                    node.estimated_root_bytes >= tuning.func_graph.multiscale_min_cut_bytes) {
                    gpu_upsample_chain_shared_bytes[i] = downstream_sh + my_sh_bytes;
                } else {
                    mark_cut("multiscale_boundary");
                    gpu_chain_min_octave[i] = node.pyramid_octave;
                }
            } else if (!is_gpu && node.pyramid_octave >= 5 &&
                       node.estimated_root_bytes <= tuning.func_graph.multiscale_min_cut_bytes &&
                       (has_downsample_octave_change || has_upsample_octave_change ||
                        node.consumers.size() >= 2)) {
                // Coarse pyramid apex (< 16 KB) at a scale boundary or fanout >= 2: compute once
                // at root rather than per parallel strip, while keeping single-consumer same-octave
                // helpers fused/inlined into their consumer's subgraph.
                mark_cut("multiscale_boundary");
            } else if (has_downsample_octave_change &&
                       node.consumers.size() >= 2 &&
                       node.pyramid_octave >= 1 &&
                       node.estimated_root_bytes >= tuning.func_graph.multiscale_min_cut_bytes &&
                       node.estimated_root_bytes <= l3_cap_bytes) {
                // Multi-consumer downsampled pyramid level (`gPyramid[1..4]`, `downsampled[1..8]`):
                // cut at root when reused by both finer Laplacian/alpha blend and coarser decimation,
                // while leaving octave 0 (`gPyramid[0]`, `downsampled[0]`, `gray`) open for `clone_in`
                // so 60-125 MB full-resolution buffers never hit DRAM.
                mark_cut("multiscale_boundary");
            }
        }

        // 6. Zero-growth invariant small tables (`remap`, `curve`, `matrix` <= 256 pts):
        //    $\Delta\text{box} = 0$ hoists them to `ComputeRoot` once in < 5 us.
        if (!node.is_output && !node.is_extern && !node.consumers.empty() &&
            node.estimated_root_points <= tuning.func_graph.tiny_invariant_table_max_points &&
            node.func.dimensions() <= 2 &&
            !node.stages.empty() && node.stages[0].ops.total_alu_ops() >= 3) {
            const int64_t ratio_min = (std::max)(1, tuning.func_graph.tiny_table_consumer_ratio);
            for (const std::string &cname : node.consumers) {
                if (const FuncNode *cnode = dag.find_node(cname)) {
                    if (cnode->estimated_root_points >=
                        ratio_min * (std::max)(int64_t{1}, node.estimated_root_points)) {
                        mark_cut("tiny_invariant_table");
                        break;
                    }
                }
            }
        }

        // 7. Large-DAG compile-budget safety cut ONLY on heavy multi-stage reductions (`rdom > 64`)
        //    inside >60-node DAGs when Roofline shows low DRAM penalty relative to recomputation.
        if (!node.is_structural_cut && !node.has_slice_independent_pyramid &&
            num_nodes > (std::max)(64, tuning.func_graph.large_func_graph_node_threshold)) {
            int64_t max_rdom = 1;
            for (const StageAnalysis &sa : node.stages) {
                if (!sa.is_pure && !sa.rvars.empty()) {
                    int64_t rtot = 1;
                    for (const DimBound &rv : sa.rvars) {
                        rtot = sat_mul_i64(rtot, (std::max)(int64_t{1}, rv.extent_est));
                    }
                    max_rdom = (std::max)(max_rdom, rtot);
                }
            }
            if (max_rdom > tuning.func_graph.large_reduction_min_rdom_extent * 2 &&
                node.consumers.size() >= 2) {
                mark_cut("large_func_graph_partition");
            }
        }
    }

    // 8. Split giant non-pyramid GPU stencil subgraphs only when peak simultaneously-live
    //    `GPUShared` tile working set (on a canonical 32x16 CTA) overflows `gpu_shared_cap` or
    //    when slow PTX backend compilation (`!Metal && !dynamic_caching`) requires a size cap.
    if (is_gpu) {
        const bool fast_shader_codegen =
            target.has_feature(Target::Metal) || hw.gpu.dynamic_caching;
        const size_t min_split_members = fast_shader_codegen ? size_t{36} : size_t{18};
        for (int pass = 0; pass < 2; ++pass) {
            bool any_split = false;
            std::vector<int> sg_of(static_cast<size_t>(num_nodes), -1);
            std::vector<int> sg_nontrivial_count(static_cast<size_t>(num_nodes), 0);
            for (int i = num_nodes - 1; i >= 0; --i) {
                const FuncNode &fn = dag.nodes[i];
                if (fn.is_structural_cut) {
                    sg_of[i] = i;
                } else if (!fn.consumers.empty()) {
                    for (const std::string &cname : fn.consumers) {
                        if (const FuncNode *cn = dag.find_node(cname)) {
                            if (sg_of[cn->topo_index] >= 0) {
                                sg_of[i] = sg_of[cn->topo_index];
                                break;
                            }
                        }
                    }
                }
                if (sg_of[i] >= 0 && !fn.is_wrapper && !fn.producers.empty()) {
                    ++sg_nontrivial_count[sg_of[i]];
                }
            }
            for (int cut_idx = 0; cut_idx < num_nodes; ++cut_idx) {
                if (sg_nontrivial_count[cut_idx] < 18) {
                    continue;
                }
                std::vector<int> members;
                for (int i = 0; i < num_nodes; ++i) {
                    if (sg_of[i] == cut_idx && !dag.nodes[i].is_wrapper && !dag.nodes[i].producers.empty()) {
                        members.push_back(i);
                    }
                }
                if (members.size() < 18) {
                    continue;
                }
                std::set<int> member_set(members.begin(), members.end());

                // Estimate peak simultaneously-live `GPUShared` tile bytes across topological steps
                // `[m_idx, last_in_sg_consumer]` for non-trivially-inlined stages on a 32x16 CTA.
                std::vector<uint64_t> live_sh(static_cast<size_t>(num_nodes), 0);
                for (int m_idx : members) {
                    const FuncNode &mn = dag.nodes[m_idx];
                    if (mn.is_structural_cut || mn.prefer_inline) {
                        continue;
                    }
                    // Single-consumer 1:1 pointwise pure helpers inline on GPU without shared memory.
                    if (mn.consumers.size() == 1 && mn.stages.size() == 1 &&
                        all_outgoing_edges_pointwise(dag, mn) &&
                        total_node_alu_ops(mn) <= tuning.grammar.max_inlined_ast_ops) {
                        continue;
                    }
                    int death = m_idx;
                    for (const std::string &cn_name : mn.consumers) {
                        if (const FuncNode *cn = dag.find_node(cn_name)) {
                            if (member_set.count(cn->topo_index) > 0 || cn->topo_index == cut_idx) {
                                death = (std::max)(death, cn->topo_index);
                            }
                        }
                    }
                    int64_t extra = 1;
                    for (size_t d = 2; d < mn.root_bounds.size(); ++d) {
                        extra = sat_mul_i64(extra, (std::max)(int64_t{1}, mn.root_bounds[d].extent_est));
                    }
                    const uint64_t est_tile_bytes = static_cast<uint64_t>(
                        sat_mul_i64(36 * 20, sat_mul_i64(extra, (std::max)(1, mn.bytes_per_point))));
                    for (int s = m_idx; s <= death && s < num_nodes; ++s) {
                        live_sh[static_cast<size_t>(s)] += est_tile_bytes;
                    }
                }
                uint64_t peak_live_sh = 0;
                for (uint64_t v : live_sh) {
                    peak_live_sh = (std::max)(peak_live_sh, v);
                }
                if (members.size() < min_split_members && peak_live_sh <= gpu_shared_cap) {
                    continue;
                }
                int best_mid = -1;
                int best_dist = static_cast<int>(members.size());
                const int target_up = static_cast<int>(members.size() / 2);
                for (int cand_idx : members) {
                    const FuncNode &cand = dag.nodes[cand_idx];
                    if (cand.is_structural_cut || cand.stages.size() != 1 ||
                        cand.consumers.size() != 1 || cand.root_bounds.size() < 2) {
                        continue;
                    }
                    std::set<int> visited;
                    std::vector<int> stack = {cand_idx};
                    while (!stack.empty()) {
                        const int cur = stack.back();
                        stack.pop_back();
                        if (!visited.insert(cur).second) {
                            continue;
                        }
                        for (const std::string &pname : dag.nodes[cur].producers) {
                            if (const FuncNode *pn = dag.find_node(pname)) {
                                if (member_set.count(pn->topo_index) > 0) {
                                    stack.push_back(pn->topo_index);
                                }
                            }
                        }
                    }
                    const int up_cnt = static_cast<int>(visited.size());
                    const int down_cnt = static_cast<int>(members.size()) - up_cnt;
                    if (up_cnt < 6 || down_cnt < 5) {
                        continue;
                    }
                    const int dist = std::abs(up_cnt - target_up);
                    if (dist < best_dist) {
                        best_dist = dist;
                        best_mid = cand_idx;
                    }
                }
                if (best_mid >= 0) {
                    dag.nodes[best_mid].is_structural_cut = true;
                    dag.nodes[best_mid].cut_reason = "gpu_subgraph_partition";
                    any_split = true;
                }
            }
            if (!any_split) {
                break;
            }
        }
    }
}

bool should_checkpoint_trapezoid_by_roofline(const FuncGraphInfo &dag,
                                             const FuncNode &node,
                                             uint64_t outer_box_bytes,
                                             uint64_t base_box_bytes,
                                             uint64_t n_host_tasks,
                                             const Target &target,
                                             const HardwareProfile &hw,
                                             const GrammarTuningConfig &gtune) {
    (void)dag;
    if (node.estimated_root_points < gtune.apron_checkpoint_min_points ||
        outer_box_bytes <= base_box_bytes) {
        return false;
    }

    const double apron_ratio =
        static_cast<double>(outer_box_bytes) /
        static_cast<double>((std::max)(uint64_t{1}, base_box_bytes));

    // Hard safety cap against degenerate exponential expansion (e.g. >6x tile bloat).
    const double hard_cap = (std::max)(4.5, gtune.apron_checkpoint_max_ratio * 2.5);
    if (apron_ratio > hard_cap) {
        return true;
    }

    // Physical Roofline test: compare extra halo ALU nanoseconds against saved DRAM read+write
    // plus kernel/barrier launch overhead.
    const bool is_gpu = target.has_gpu_feature();
    const uint64_t bpp = static_cast<uint64_t>((std::max)(1, node.bytes_per_point));
    const uint64_t box_pts = (std::max)(uint64_t{1}, outer_box_bytes / bpp);
    const uint64_t root_pts = static_cast<uint64_t>((std::max)(int64_t{1}, node.estimated_root_points));
    const double total_tiled_pts =
        static_cast<double>((std::max)(uint64_t{1}, n_host_tasks)) * static_cast<double>(box_pts);
    const double extra_pts = (std::max)(0.0, total_tiled_pts - static_cast<double>(root_pts));

    const double alu_ops = static_cast<double>((std::max)(int64_t{2}, total_node_alu_ops(node)));
    const double ops_per_ns = effective_compute_ops_per_ns(is_gpu, hw);
    const double extra_compute_ns = (extra_pts * alu_ops) / ops_per_ns;

    PrunerTuningConfig default_ptune;
    const double saved_dram_ns = estimate_saved_root_roundtrip_ns(node, is_gpu, hw, default_ptune);

    // Keep fused inside L2 / GPUShared trapezoid whenever saved DRAM + launch exceeds extra halo compute!
    return extra_compute_ns > saved_dram_ns;
}

bool can_stage_bounded_gather_halo(const FuncGraphInfo &dag,
                                   const FuncNode &producer,
                                   const FuncNode &consumer,
                                   const std::vector<int64_t> &consumer_tile_box,
                                   uint64_t shared_or_l1_budget,
                                   double min_reuse,
                                   std::vector<int64_t> *halo_box_out,
                                   uint64_t *halo_bytes_out) {
    if (is_extern_func(producer) || is_extern_func(consumer) ||
        producer.num_tuple_elements != 1 || producer.root_bounds.empty() ||
        shared_or_l1_budget == 0) {
        return false;
    }

    const std::vector<int64_t> p_box =
        compute_exact_producer_box_extents(dag, producer, consumer, consumer_tile_box);
    if (p_box.empty()) {
        return false;
    }

    // Verify that `box_required` actually shrank at least one spatial dimension relative to root
    // (confirming the gather offset is clamped/bounded to a local halo, e.g. `[-R, R]`).
    bool shrank_spatial = false;
    for (size_t d = 0; d < p_box.size() && d < producer.root_bounds.size(); ++d) {
        if (p_box[d] < producer.root_bounds[d].extent_est) {
            shrank_spatial = true;
            break;
        }
    }
    if (!shrank_spatial) {
        return false;
    }

    const uint64_t h_bytes = compute_box_bytes(producer, p_box);
    if (h_bytes == 0 || h_bytes > shared_or_l1_budget) {
        return false;
    }

    // Estimate gather load demand across all stages of `consumer` over `consumer_tile_box`.
    uint64_t cons_pts = 1;
    for (int64_t ce : consumer_tile_box) {
        cons_pts *= static_cast<uint64_t>((std::max)(int64_t{1}, ce));
    }
    uint64_t gather_reads = 0;
    for (const EdgeFootprint &ef : consumer.incoming_edges) {
        if (ef.producer_name != producer.name) {
            continue;
        }
        uint64_t rvar_mult = 1;
        if (const StageAnalysis *sa = find_stage_analysis(consumer, ef.consumer_stage)) {
            for (const DimBound &rv : sa->rvars) {
                rvar_mult *= static_cast<uint64_t>((std::max)(int64_t{1}, rv.extent_est));
            }
        }
        gather_reads += cons_pts * rvar_mult * static_cast<uint64_t>((std::max)(1, ef.call_site_count));
    }

    const uint64_t halo_pts = (std::max)(uint64_t{1}, h_bytes / (std::max)(1, producer.bytes_per_point));
    if (static_cast<double>(gather_reads) < min_reuse * static_cast<double>(halo_pts)) {
        return false;
    }

    if (halo_box_out != nullptr) {
        *halo_box_out = p_box;
    }
    if (halo_bytes_out != nullptr) {
        *halo_bytes_out = h_bytes;
    }
    return true;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
