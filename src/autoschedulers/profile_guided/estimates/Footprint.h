#ifndef HALIDE_PROFILE_GUIDED_ESTIMATES_FOOTPRINT_H
#define HALIDE_PROFILE_GUIDED_ESTIMATES_FOOTPRINT_H

// Subgraph tile-halo footprint propagation, recompute multipliers, parallel trip estimation,
// and shared Func-size estimation helpers.

#include "analysis/Analyzer.h"
#include "analysis/Dataflow.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Model.h"
#include "schedule/Schedule.h"

#include <cstdint>
#include <map>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Fallback for a profile that leaves `page_size_bytes` unset (<= 0).
constexpr uint64_t kDefaultPageSizeBytes = 4096;

// `tree`'s spec for `node`, found by topological index when it lines up and by name otherwise.
template<typename Tree>
auto *find_spec(Tree &tree, const FuncNode &node) {
    if (node.topo_index >= 0 &&
        static_cast<size_t>(node.topo_index) < tree.funcs.size() &&
        tree.funcs[node.topo_index].func_name == node.name) {
        return &tree.funcs[node.topo_index];
    }
    return tree.find_func(node.name);
}

Type primary_type(const FuncNode &node);

uint64_t bytes_per_point_u64(const FuncNode &node);

uint64_t dim_extent_u64(const FuncNode &node, size_t dim_idx);

uint64_t extra_dims_extent_u64(const FuncNode &node);

uint64_t estimated_root_points_u64(const FuncNode &node);

uint64_t estimated_root_bytes_u64(const FuncNode &node);

// Returns true when `hw_model` targets GPU or any Func in `sg` binds GPU loops/shared memory.
bool candidate_uses_gpu(const ScheduleTree &candidate,
                        const Subgraph &sg,
                        const FuncGraphInfo &dag,
                        const HardwareModel &hw_model);

// Propagates pure and reduction loop extents via `ScheduleState::compute_stage_loop_metadata`.
std::map<std::string, uint64_t> compute_stage_var_extents(const FuncNode &node,
                                                          const FuncScheduleSpec &spec,
                                                          size_t stage_idx);

// Infers effective spatial tile `(tx, ty)` in elements along dimensions 0 and 1, clamped
// to `node` root extents. Pure function.
std::pair<uint64_t, uint64_t> infer_tile_xy(const FuncNode &node, const FuncScheduleSpec &spec);

// Returns true when planar dimension `dim_var` (`d >= 2`) sits outside all spatial (`x`/`y`)
// tile loops in `host_spec.stages[0].reorder_vars`, keeping only 1 plane active per tile.
bool is_channel_hoisted_outside_spatial_tile(const FuncNode &host_node,
                                             const FuncScheduleSpec &host_spec,
                                             const std::string &dim_var);

struct EdgeSpanInfo {
    uint64_t span_x = 1;
    uint64_t span_y = 1;
    uint64_t decim = 1;
    uint64_t call_site_count = 1;
    bool is_downsample = false;
    bool is_upsample = false;
    bool has_gather = false;
    bool is_pointwise = true;
    bool is_separable = false;
};

// Summarizes stencil spans, resampling ratios, and gather flags across all DAG edges
// from `producer` into `consumer`. Pure function.
EdgeSpanInfo summarize_edge(const FuncNode &producer, const FuncNode &consumer);

struct PerFuncFootprint {
    int func_idx = -1;
    int root_host_idx = -1;  // Enclosing ComputeRoot Func index (self if ComputeRoot)
    uint64_t tile_x = 1;
    uint64_t tile_y = 1;
    uint64_t req_tx = 1;           // Required producer tile width per host tile
    uint64_t req_ty = 1;           // Required producer tile height per host tile
    std::vector<int64_t> req_box;  // Full-dimensional required box (reflecting RVar slicing)
    uint64_t max_cons_span_y = 1;  // Immediate stencil height demanded by consumers
    uint64_t alloc_bytes = 0;      // Per-thread allocated tile/ring-buffer bytes (ComputeAt/StoreAt)
    uint64_t active_l1_bytes = 0;  // Active inner-site bytes for this Func
    double recompute_rho = 1.0;    // Dynamic recompute multiplier (>= 1.0)
};

struct SubgraphFootprintPlan {
    std::map<int, PerFuncFootprint> by_func;
    std::vector<int> root_funcs;
};

// Walks `compute_at` / `store_at` parent links from `start_idx` up to its enclosing
// `ComputeRoot` host Func index in `dag`. Pure function.
int resolve_root_host_index(int start_idx,
                            const ScheduleTree &candidate,
                            const FuncGraphInfo &dag);

// Propagates tile halos, sliding-window ring buffer sizes, and recompute multipliers in
// reverse topological order (consumers -> producers) across `sg`. Pure function.
SubgraphFootprintPlan compute_subgraph_footprints(const ScheduleTree &candidate,
                                                  const FuncGraphInfo &dag,
                                                  const TraceReport &trace,
                                                  const Subgraph &sg,
                                                  const HardwareProfile &hw);

// Collects non-inlined leaf producer boxes `(need_x, need_y)` and external input bytes
// read at `consumer_idx`'s inner loop, walking transitively through `ComputeInline` producers.
void collect_active_read_leaves(int consumer_idx,
                                uint64_t curr_tx,
                                uint64_t curr_ty,
                                const ScheduleTree &candidate,
                                const FuncGraphInfo &dag,
                                std::map<int, std::pair<uint64_t, uint64_t>> *leaf_boxes,
                                uint64_t *external_input_tile_bytes,
                                std::unordered_set<int> *visited);

// Estimates the product of outer parallel (CPU) or `GPUBlock` (GPU) loop trip counts on
// stage 0 of `node`. Pure function.
uint64_t estimate_parallel_trips(const FuncNode &node,
                                 const FuncScheduleSpec &spec,
                                 uint64_t tx,
                                 uint64_t ty,
                                 bool is_gpu);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_ESTIMATES_FOOTPRINT_H
