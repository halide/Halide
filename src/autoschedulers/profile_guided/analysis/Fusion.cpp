#include "analysis/Fusion.h"

#include "analysis/Dataflow.h"
#include "hardware/Model.h"
#include "util/SaturatingMath.h"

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

// Floors applied to profiled DRAM bandwidth (GB/s) and peak FP32 rate (GFLOP/s).
constexpr double kMinDramGbps = 8.0;
constexpr double kMinPeakGflops = 32.0;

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
        slice_vol = saturating_mul_i64(slice_vol, (std::max)(int64_t{1}, node.root_bounds[d].extent_est));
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
                                        const PrunerConfig &ptune) {
    const double dram_gbps = (std::max)(kMinDramGbps, hw.memory_system.sustained_dram_bw_gbps);
    const double root_bytes = static_cast<double>((std::max)(int64_t{1}, node.estimated_root_bytes));
    const double sync_ns =
        is_gpu ? (hw.memory_system.gpu_launch_ns > 0.0 ? hw.memory_system.gpu_launch_ns : ptune.gpu_kernel_launch_ns) :
                 ptune.cpu_parallel_barrier_ns;
    const double alloc_ns = root_bytes * hw.memory_system.alloc_ns_per_byte;
    return (2.0 * root_bytes / dram_gbps) + alloc_ns + sync_ns;
}

// Estimates single-device compute rate in GFLOP/s (10^9 ops/s = ops/ns) from `hw`.
double effective_compute_ops_per_ns(bool is_gpu,
                                    const HardwareProfile &hw,
                                    const PrunerConfig &ptune = PrunerConfig{}) {
    const double peak = (std::max)(kMinPeakGflops, hw.memory_system.peak_fp32_gflops);
    return (is_gpu ? ptune.gpu_sustained_peak_fraction : ptune.cpu_sustained_peak_fraction) * peak;
}

// Fallback capacities when the hardware profile leaves a field unset.
constexpr uint64_t kFallbackL2BytesPerCore = 1048576ULL;
constexpr uint64_t kFallbackL3Bytes = 32ULL << 20;
constexpr uint64_t kFallbackGpuSharedCapBytes = 32768;
constexpr uint64_t kFallbackScatterSharedBudgetBytes = 49152;

// A spatially pure GPU histogram stays in `GPUShared` when one consumer can host this square tile.
constexpr int64_t kScatterTileSide = 8;

// Upsampling chains on GPU: per-octave `GPUShared` tile estimate (64x32 consumer tile divided by
// the upsample factor, plus a 4-point halo) and the most octaves fused into one kernel.
constexpr int64_t kUpsampleTileWidth = 64;
constexpr int64_t kUpsampleTileHeight = 32;
constexpr int64_t kUpsampleTileHalo = 4;

// CPU pyramid octaves at or above this level count as the coarse apex.
constexpr int kCoarseApexOctave = 5;

// The large-graph partition cut never applies to graphs with this many nodes or fewer.
constexpr int kMinLargeGraphNodes = 64;

// GPU subgraph splitting thresholds (combined with `func_graph.gpu_split_min_members` and
// `func_graph.gpu_split_passes`).
constexpr size_t kSlowCodegenSplitMembers = 18;
constexpr size_t kFastCodegenSplitMembers = 36;
constexpr int kMinSplitUpstream = 6;
constexpr int kMinSplitDownstream = 5;
// Canonical 32x16 CTA tile plus a 2-point halo on each side.
constexpr int64_t kCanonicalCtaTilePoints = 36 * 20;

void mark_cut(FuncNode &node, CutReason reason) {
    if (!node.is_structural_cut) {
        node.is_structural_cut = true;
        node.cut_reason = reason;
    }
}

// Target-derived inputs and per-node GPU upsampling-chain state shared by the cut rules.
struct FusionCutContext {
    const TuningConfig &tuning;
    const HardwareProfile &hw;
    bool is_gpu = false;
    int num_nodes = 0;
    int eff_threads = 1;
    int64_t multiscale_l2_fit_bytes = 0;
    int64_t l3_cap_bytes = 0;
    uint64_t gpu_shared_cap = 0;
    // Distinct non-zero pyramid octaves: genuine multi-octave pyramids have several, while
    // single-scale decimated grids (e.g. bilateral grids) have one coarse octave.
    int distinct_nonzero_octaves = 0;
    // Cumulative `GPUShared` bytes and minimum octave along each node's non-cut upsampling chain.
    std::vector<uint64_t> gpu_upsample_chain_shared_bytes;
    std::vector<int> gpu_chain_min_octave;

    FusionCutContext(const TuningConfig &tuning, const HardwareProfile &hw)
        : tuning(tuning), hw(hw) {
    }

    bool is_multiscale_pyramid() const {
        return distinct_nonzero_octaves >= tuning.func_graph.multiscale_min_pyramid_depth;
    }
};

// Hard semantic boundaries required by Halide's execution model: outputs, extern stages, global
// scatters, and recurrences without pure dims.
void mark_semantic_cuts(FuncGraphInfo &dag, const FusionCutContext &ctx, FuncNode &node) {
    const bool is_gpu = ctx.is_gpu;
    if (node.is_output) {
        mark_cut(node, CutReason::PipelineOutput);
    }
    if (node.is_extern) {
        mark_cut(node, CutReason::ExternStage);
    }
    for (const StageAnalysis &sa : node.stages) {
        if (sa.has_scatter_store) {
            // If spatial dimensions 0 and 1 are pure un-scattered variables on all update stages
            // (e.g. `histogram(x, y, clamp(...), c)` in bilateral grids), each `(x, y)` tile
            // owns a disjoint sub-grid: on CPU it stays in L1/L2 without a DRAM cut; on GPU, if
            // a single pointwise-(x, y) consumer can host a square tile inside `GPUShared`, cut
            // that consumer instead (`scatter_consumer_root`) so the histogram stays in `GPUShared`.
            bool spatially_pure_scatter =
                node.root_bounds.size() >= 3 &&
                (!is_gpu ? node.estimated_root_bytes <= ctx.l3_cap_bytes :
                           (node.consumers.size() == 1 && node.root_bounds[0].extent_est >= kScatterTileSide &&
                            node.root_bounds[1].extent_est >= kScatterTileSide)) &&
                !node.stages.empty() && node.stages[0].is_pure;
            if (spatially_pure_scatter) {
                for (size_t si = 1; si < node.stages.size(); ++si) {
                    const auto &sc = node.stages[si].algebra.scatter;
                    if (!sc.has_value()) {
                        continue;
                    }
                    const auto &pt = sc->pure_tileable_dims;
                    if (std::find(pt.begin(), pt.end(), 0) == pt.end() ||
                        std::find(pt.begin(), pt.end(), 1) == pt.end()) {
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
                    ctx.hw.gpu.threadgroup_memory_bytes > 0 ?
                        ctx.hw.gpu.threadgroup_memory_bytes :
                        kFallbackScatterSharedBudgetBytes;
                bool cons_ok =
                    (cnode != nullptr && cnode->root_bounds.size() == node.root_bounds.size() &&
                     cell_bytes > 0 &&
                     cell_bytes * static_cast<uint64_t>(kScatterTileSide * kScatterTileSide) <= shared_budget);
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
                    mark_cut(*cnode, CutReason::ScatterConsumerRoot);
                } else {
                    spatially_pure_scatter = false;
                }
            }
            if (!spatially_pure_scatter) {
                mark_cut(node, CutReason::HistogramScatter);
            }
        } else if (sa.has_sequential_self_dep && sa.pure_dims.empty()) {
            mark_cut(node, CutReason::SequentialRecurrence);
        }
    }
}

// Geometry of the edges from `node` to its consumers (gathers, decimation, upsampling).
struct ConsumerEdgeSummary {
    bool has_gather_consumer = false;
    bool has_downsample_octave_change = false;
    bool has_upsample_octave_change = false;
    bool has_coarse_upsample_consumer = false;
    bool all_consumers_upsample = false;
    int max_upsample_decim = 1;
};

ConsumerEdgeSummary summarize_consumer_edges(const FuncGraphInfo &dag, const FuncNode &node) {
    ConsumerEdgeSummary out;
    out.all_consumers_upsample = !node.consumers.empty();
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
                out.has_gather_consumer = true;
            }
            if (cnode->pyramid_octave != node.pyramid_octave && ef.is_downsample) {
                out.has_downsample_octave_change = true;
            }
            if (ef.is_upsample) {
                c_upsamples = true;
                if (cnode->pyramid_octave != node.pyramid_octave) {
                    out.has_upsample_octave_change = true;
                }
                out.max_upsample_decim = (std::max)(out.max_upsample_decim, ef.decimation_factor);
                if (ef.decimation_factor >= 4) {
                    out.has_coarse_upsample_consumer = true;
                }
            }
        }
        if (!c_upsamples) {
            out.all_consumers_upsample = false;
        }
    }
    return out;
}

// Slice-independent 4D+ pyramids (e.g. `(x, y, z, c)` cost volumes) fuse across octaves inside
// unsplit outer `(z, c)` slice loops. The sink octave whose consumer collapses the slice dims
// becomes a `ComputeRoot` cut so clamped octaves never inline into a spatially split reduction.
// Large octave-0 sources of a downsampling fan-out become multiscale boundaries.
void mark_slice_pyramid_cuts(const FuncGraphInfo &dag,
                             const FusionCutContext &ctx,
                             const ConsumerEdgeSummary &edges,
                             const std::vector<bool> &has_pyramid_ancestor,
                             FuncNode &node) {
    const bool cpu_multiscale = !ctx.is_gpu && ctx.is_multiscale_pyramid();
    const bool from_pyramid =
        (node.topo_index >= 0 &&
         static_cast<size_t>(node.topo_index) < has_pyramid_ancestor.size() &&
         has_pyramid_ancestor[static_cast<size_t>(node.topo_index)]);
    bool slice_dims_collapsed_downstream = false;
    if (cpu_multiscale && from_pyramid && node.root_bounds.size() >= 4) {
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
        cpu_multiscale &&
        is_slice_parallel_pyramid_node(dag, node, ctx.eff_threads, ctx.multiscale_l2_fit_bytes);
    if (slice_dims_collapsed_downstream) {
        node.has_slice_independent_pyramid = true;
        mark_cut(node, CutReason::SlicePyramidSink);
    } else if (cpu_multiscale && node.pyramid_octave == 0 && node.root_bounds.size() >= 4 &&
               edges.has_downsample_octave_change && node.consumers.size() >= 2 &&
               node.estimated_root_bytes > ctx.multiscale_l2_fit_bytes) {
        mark_cut(node, CutReason::MultiscaleBoundary);
    }
}

// Coarse sublinear brick sources (`decimation >= 4`, e.g. a bilateral-grid affine solver) are
// materialized when they head a multi-stage cone, or on GPU when large.
void mark_coarse_upsample_source(const FuncGraphInfo &dag,
                                 const FusionCutContext &ctx,
                                 const ConsumerEdgeSummary &edges,
                                 FuncNode &node) {
    if (!edges.has_coarse_upsample_consumer) {
        return;
    }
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
        (ctx.is_gpu && node.estimated_root_bytes >= ctx.tuning.func_graph.multiscale_min_cut_bytes)) {
        mark_cut(node, CutReason::CoarseUpsampleSource);
    }
}

// Multi-scale pyramid boundaries:
//   - On CPU, single-consumer upsampling chains use folded strip buffers and stay fused; only tiny
//     coarse octaves at a scale boundary or fan-out are cut, so parallel strips never redundantly
//     recompute the apex. Multi-consumer downsampled levels are cut at root, while octave 0 stays
//     open for `clone_in` so full-resolution buffers never hit DRAM.
//   - On GPU, consecutive upsampling octaves fuse into `GPUShared` up to `kMaxFusedGpuOctaves`
//     octaves and `gpu_shared_cap`, saving launches without building one huge kernel.
void mark_multiscale_cuts(const FuncGraphInfo &dag,
                          FusionCutContext &ctx,
                          const ConsumerEdgeSummary &edges,
                          int i,
                          FuncNode &node) {
    const FuncGraphConfig &ftune = ctx.tuning.func_graph;
    if (ctx.is_gpu && !node.is_structural_cut) {
        int min_oct = node.pyramid_octave;
        uint64_t max_sh = 0;
        for (const std::string &cname : node.consumers) {
            if (const FuncNode *cn = dag.find_node(cname)) {
                if (!cn->is_structural_cut) {
                    min_oct = (std::min)(min_oct, ctx.gpu_chain_min_octave[cn->topo_index]);
                    max_sh = (std::max)(max_sh, ctx.gpu_upsample_chain_shared_bytes[cn->topo_index]);
                }
            }
        }
        ctx.gpu_chain_min_octave[i] = min_oct;
        ctx.gpu_upsample_chain_shared_bytes[i] = max_sh;
    }
    if (node.is_structural_cut || dag.max_pyramid_depth < ftune.multiscale_min_pyramid_depth ||
        node.has_slice_independent_pyramid) {
        return;
    }
    const bool is_upsample_half_step_or_wrap =
        (node.consumers.size() == 1 && node.stages.size() == 1 && !edges.has_gather_consumer &&
         (node.is_wrapper ||
          (node.incoming_edges.size() == 1 && node.incoming_edges[0].is_upsample)));
    if (ctx.is_gpu && edges.has_upsample_octave_change && edges.all_consumers_upsample &&
        node.consumers.size() <= 2 && !is_upsample_half_step_or_wrap) {
        uint64_t downstream_sh = 0;
        int downstream_min_oct = node.pyramid_octave;
        for (const std::string &cname : node.consumers) {
            if (const FuncNode *cn = dag.find_node(cname)) {
                if (!cn->is_structural_cut) {
                    downstream_sh = (std::max)(downstream_sh,
                                               ctx.gpu_upsample_chain_shared_bytes[cn->topo_index]);
                    downstream_min_oct = (std::min)(downstream_min_oct,
                                                    ctx.gpu_chain_min_octave[cn->topo_index]);
                }
            }
        }
        const int64_t decim = (std::max)(1, edges.max_upsample_decim);
        const int64_t tile_w = (kUpsampleTileWidth + edges.max_upsample_decim - 1) / decim + kUpsampleTileHalo;
        const int64_t tile_h = (kUpsampleTileHeight + edges.max_upsample_decim - 1) / decim + kUpsampleTileHalo;
        int64_t extra_planes = 1;
        for (size_t d = 2; d < node.root_bounds.size(); ++d) {
            extra_planes = saturating_mul_i64(extra_planes, (std::max)(int64_t{1}, node.root_bounds[d].extent_est));
        }
        const uint64_t my_sh_bytes = static_cast<uint64_t>(
            saturating_mul_i64(saturating_mul_i64(tile_w, tile_h),
                               saturating_mul_i64(extra_planes, (std::max)(1, node.bytes_per_point))));
        if ((node.pyramid_octave - downstream_min_oct) < ftune.max_fused_gpu_octaves &&
            downstream_sh + my_sh_bytes <= ctx.gpu_shared_cap &&
            node.estimated_root_bytes >= ftune.multiscale_min_cut_bytes) {
            ctx.gpu_upsample_chain_shared_bytes[i] = downstream_sh + my_sh_bytes;
        } else {
            mark_cut(node, CutReason::MultiscaleBoundary);
            ctx.gpu_chain_min_octave[i] = node.pyramid_octave;
        }
    } else if (!ctx.is_gpu && node.pyramid_octave >= kCoarseApexOctave &&
               node.estimated_root_bytes <= ftune.multiscale_min_cut_bytes &&
               (edges.has_downsample_octave_change || edges.has_upsample_octave_change ||
                node.consumers.size() >= 2)) {
        // Small coarse pyramid apex at a scale boundary or fan-out: compute once at root rather
        // than per parallel strip, while keeping single-consumer same-octave helpers fused.
        mark_cut(node, CutReason::MultiscaleBoundary);
    } else if (edges.has_downsample_octave_change &&
               node.consumers.size() >= 2 &&
               node.pyramid_octave >= 1 &&
               node.estimated_root_bytes >= ftune.multiscale_min_cut_bytes &&
               node.estimated_root_bytes <= ctx.l3_cap_bytes) {
        // Multi-consumer downsampled pyramid level reused by both the finer level and the next
        // decimation: cut at root, leaving octave 0 open for `clone_in`.
        mark_cut(node, CutReason::MultiscaleBoundary);
    }
}

// Zero-growth invariant small tables (lookup curves, small matrices) are hoisted to `ComputeRoot`
// once when a consumer evaluates far more points than the table holds.
void mark_tiny_table_cut(const FuncGraphInfo &dag, const FusionCutContext &ctx, FuncNode &node) {
    const FuncGraphConfig &ftune = ctx.tuning.func_graph;
    if (node.is_output || node.is_extern || node.consumers.empty() ||
        node.estimated_root_points > ftune.tiny_invariant_table_max_points ||
        node.root_bounds.size() > 2 ||
        node.stages.empty() || node.stages[0].ops.total_alu_ops() < 3) {
        return;
    }
    const int64_t ratio_min = (std::max)(1, ftune.tiny_table_consumer_ratio);
    for (const std::string &cname : node.consumers) {
        if (const FuncNode *cnode = dag.find_node(cname)) {
            if (cnode->estimated_root_points >=
                ratio_min * (std::max)(int64_t{1}, node.estimated_root_points)) {
                mark_cut(node, CutReason::TinyInvariantTable);
                break;
            }
        }
    }
}

// Compile-budget safety cut in very large graphs, only on heavy multi-consumer reductions.
void mark_large_graph_cut(const FusionCutContext &ctx, FuncNode &node) {
    const FuncGraphConfig &ftune = ctx.tuning.func_graph;
    if (node.is_structural_cut || node.has_slice_independent_pyramid ||
        ctx.num_nodes <= (std::max)(kMinLargeGraphNodes, ftune.large_func_graph_node_threshold)) {
        return;
    }
    int64_t max_rdom = 1;
    for (const StageAnalysis &sa : node.stages) {
        if (!sa.is_pure && !sa.rvars.empty()) {
            int64_t rtot = 1;
            for (const DimBound &rv : sa.rvars) {
                rtot = saturating_mul_i64(rtot, (std::max)(int64_t{1}, rv.extent_est));
            }
            max_rdom = (std::max)(max_rdom, rtot);
        }
    }
    if (max_rdom > ftune.large_reduction_min_rdom_extent * 2 && node.consumers.size() >= 2) {
        mark_cut(node, CutReason::LargeFuncGraphPartition);
    }
}

// Peak simultaneously-live `GPUShared` tile bytes across the topological steps of `members`
// (non-trivially-inlined stages only) on the canonical CTA.
uint64_t peak_live_gpu_shared_bytes(const FuncGraphInfo &dag,
                                    const FusionCutContext &ctx,
                                    const std::vector<int> &members,
                                    const std::set<int> &member_set,
                                    int cut_idx) {
    std::vector<uint64_t> live_sh(static_cast<size_t>(ctx.num_nodes), 0);
    for (int m_idx : members) {
        const FuncNode &mn = dag.nodes[m_idx];
        if (mn.is_structural_cut) {
            continue;
        }
        // Single-consumer 1:1 pointwise pure helpers inline on GPU without shared memory.
        if (mn.consumers.size() == 1 && mn.stages.size() == 1 &&
            all_outgoing_edges_pointwise(dag, mn) &&
            total_node_alu_ops(mn) <= ctx.tuning.grammar.max_inlined_ast_ops) {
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
            extra = saturating_mul_i64(extra, (std::max)(int64_t{1}, mn.root_bounds[d].extent_est));
        }
        const uint64_t est_tile_bytes = static_cast<uint64_t>(
            saturating_mul_i64(kCanonicalCtaTilePoints, saturating_mul_i64(extra, (std::max)(1, mn.bytes_per_point))));
        for (int s = m_idx; s <= death && s < ctx.num_nodes; ++s) {
            live_sh[static_cast<size_t>(s)] += est_tile_bytes;
        }
    }
    uint64_t peak_live_sh = 0;
    for (uint64_t v : live_sh) {
        peak_live_sh = (std::max)(peak_live_sh, v);
    }
    return peak_live_sh;
}

// The single-stage, single-consumer member whose upstream cone is closest to half of `members`
// (with enough members on both sides), or -1.
int find_balanced_split_point(const FuncGraphInfo &dag,
                              const std::vector<int> &members,
                              const std::set<int> &member_set) {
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
        if (up_cnt < kMinSplitUpstream || down_cnt < kMinSplitDownstream) {
            continue;
        }
        const int dist = std::abs(up_cnt - target_up);
        if (dist < best_dist) {
            best_dist = dist;
            best_mid = cand_idx;
        }
    }
    return best_mid;
}

// Splits giant non-pyramid GPU stencil subgraphs only when the peak live `GPUShared` working set
// overflows `gpu_shared_cap`, or when slow shader compilation requires a size cap.
void split_large_gpu_subgraphs(FuncGraphInfo &dag, const FusionCutContext &ctx, bool fast_shader_codegen) {
    const int num_nodes = ctx.num_nodes;
    const size_t min_gpu_split_members = static_cast<size_t>((std::max)(2, ctx.tuning.func_graph.gpu_split_min_members));
    const int gpu_split_passes = (std::max)(0, ctx.tuning.func_graph.gpu_split_passes);
    const size_t min_split_members = fast_shader_codegen ? kFastCodegenSplitMembers : kSlowCodegenSplitMembers;
    for (int pass = 0; pass < gpu_split_passes; ++pass) {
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
            if (sg_nontrivial_count[cut_idx] < static_cast<int>(min_gpu_split_members)) {
                continue;
            }
            std::vector<int> members;
            for (int i = 0; i < num_nodes; ++i) {
                if (sg_of[i] == cut_idx && !dag.nodes[i].is_wrapper && !dag.nodes[i].producers.empty()) {
                    members.push_back(i);
                }
            }
            if (members.size() < min_gpu_split_members) {
                continue;
            }
            std::set<int> member_set(members.begin(), members.end());
            const uint64_t peak_live_sh = peak_live_gpu_shared_bytes(dag, ctx, members, member_set, cut_idx);
            if (members.size() < min_split_members && peak_live_sh <= ctx.gpu_shared_cap) {
                continue;
            }
            const int best_mid = find_balanced_split_point(dag, members, member_set);
            if (best_mid >= 0) {
                dag.nodes[best_mid].is_structural_cut = true;
                dag.nodes[best_mid].cut_reason = CutReason::GpuSubgraphPartition;
                any_split = true;
            }
        }
        if (!any_split) {
            break;
        }
    }
}

}  // namespace

void solve_fusion_cuts(const Target &target,
                       const HardwareProfile &hw,
                       const TuningConfig &tuning,
                       FuncGraphInfo &dag) {
    const HardwareModel hw_model = HardwareModel::from_profile(target, hw, tuning);
    FusionCutContext ctx(tuning, hw);
    ctx.num_nodes = static_cast<int>(dag.nodes.size());
    ctx.is_gpu = hw_model.caps.is_gpu;
    ctx.eff_threads = (std::max)(1, hw.core_topology.effective_threads());
    const uint64_t l2_bytes = hw.cache_hierarchy.l2_bytes_per_core > 0 ?
                                  hw.cache_hierarchy.l2_bytes_per_core :
                                  kFallbackL2BytesPerCore;
    ctx.multiscale_l2_fit_bytes = static_cast<int64_t>(
        tuning.func_graph.multiscale_l2_fit_fraction * static_cast<double>(l2_bytes));
    ctx.l3_cap_bytes = static_cast<int64_t>(
        hw.cache_hierarchy.slc_or_l3_bytes > 0 ? hw.cache_hierarchy.slc_or_l3_bytes : kFallbackL3Bytes);
    ctx.gpu_shared_cap = static_cast<uint64_t>(
        tuning.grammar.gpu_shared_utilization_cap *
        static_cast<double>(hw.gpu.threadgroup_memory_bytes > 0 ? hw.gpu.threadgroup_memory_bytes : kFallbackGpuSharedCapBytes));

    std::set<int> nonzero_octaves;
    for (const FuncNode &fn : dag.nodes) {
        if (fn.pyramid_octave > 0) {
            nonzero_octaves.insert(fn.pyramid_octave);
        }
    }
    ctx.distinct_nonzero_octaves = static_cast<int>(nonzero_octaves.size());

    ctx.gpu_upsample_chain_shared_bytes.assign(static_cast<size_t>(ctx.num_nodes), 0);
    ctx.gpu_chain_min_octave.assign(static_cast<size_t>(ctx.num_nodes), 0);
    std::vector<bool> has_pyramid_ancestor(static_cast<size_t>(ctx.num_nodes), false);
    for (int i = 0; i < ctx.num_nodes; ++i) {
        const FuncNode &fn = dag.nodes[static_cast<size_t>(i)];
        ctx.gpu_chain_min_octave[static_cast<size_t>(i)] = fn.pyramid_octave;
        bool from_pyr = (fn.pyramid_octave >= 1);
        if (!from_pyr) {
            for (const EdgeFootprint &ef : fn.incoming_edges) {
                if (const FuncNode *pn = dag.find_node(ef.producer_name);
                    pn != nullptr && pn->topo_index >= 0 && pn->topo_index < i &&
                    has_pyramid_ancestor[static_cast<size_t>(pn->topo_index)]) {
                    from_pyr = true;
                    break;
                }
            }
        }
        has_pyramid_ancestor[static_cast<size_t>(i)] = from_pyr;
    }

    // Consumers before producers, so each rule sees its consumers' final cut state.
    for (int i = ctx.num_nodes - 1; i >= 0; --i) {
        FuncNode &node = dag.nodes[i];
        mark_semantic_cuts(dag, ctx, node);
        const ConsumerEdgeSummary edges = summarize_consumer_edges(dag, node);
        mark_slice_pyramid_cuts(dag, ctx, edges, has_pyramid_ancestor, node);
        if (edges.has_gather_consumer) {
            mark_cut(node, CutReason::DataDependentGather);
        }
        mark_coarse_upsample_source(dag, ctx, edges, node);
        mark_multiscale_cuts(dag, ctx, edges, i, node);
        mark_tiny_table_cut(dag, ctx, node);
        mark_large_graph_cut(ctx, node);
    }

    if (ctx.is_gpu) {
        split_large_gpu_subgraphs(dag, ctx, hw_model.caps.prefers_capacity_driven_gpu_fusion);
    }
}

bool should_checkpoint_trapezoid_by_roofline(const FuncNode &node,
                                             uint64_t outer_box_bytes,
                                             uint64_t base_box_bytes,
                                             uint64_t n_host_tasks,
                                             const Target &target,
                                             const HardwareProfile &hw,
                                             const GrammarConfig &gtune) {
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
    const HardwareCapabilities target_caps = HardwareCapabilities::from_target(target);
    const bool is_gpu = target_caps.is_gpu;
    const uint64_t bpp = static_cast<uint64_t>((std::max)(1, node.bytes_per_point));
    const uint64_t box_pts = (std::max)(uint64_t{1}, outer_box_bytes / bpp);
    const uint64_t root_pts = static_cast<uint64_t>((std::max)(int64_t{1}, node.estimated_root_points));
    const double total_tiled_pts =
        static_cast<double>((std::max)(uint64_t{1}, n_host_tasks)) * static_cast<double>(box_pts);
    const double extra_pts = (std::max)(0.0, total_tiled_pts - static_cast<double>(root_pts));

    const double alu_ops = static_cast<double>((std::max)(int64_t{2}, total_node_alu_ops(node)));
    const double ops_per_ns = effective_compute_ops_per_ns(is_gpu, hw);
    const double extra_compute_ns = (extra_pts * alu_ops) / ops_per_ns;

    PrunerConfig default_ptune;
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
