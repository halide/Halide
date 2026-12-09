#ifndef HALIDE_PROFILE_GUIDED_HELPERS_H
#define HALIDE_PROFILE_GUIDED_HELPERS_H

#include "Analyzer.h"
#include "HardwareProfile.h"
#include "ScheduleTree.h"
#include "TraceAnalyzer.h"
#include "TuningConfig.h"

#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

enum class DominanceLatticeLevel {
    AllRoot = 0,                // Top of lattice: materialize non-inline producers at ComputeRoot
    OuterTileComputeAt = 1,     // ComputeAt(l_outer): per-task tile/block buffer within L2 / GPUShared
    SlidingRing = 2,            // StoreAt(l_outer) + ComputeAt(l_inner): folded ring buffer within L2
    InnerSubtileComputeAt = 3,  // ComputeAt(l_inner): L1D / register sub-tile buffer
};

enum class RDomStrategy {
    RegisterAccum = 0,
    RFactorParallel = 1,
    AtomicParallel = 2,
};

struct CPUCandidateConfig {
    DominanceLatticeLevel lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
    bool allow_inline = true;
    int vec_width_mult = 1;  // Multiplier k in k * natural_vector_size(T_stage)
    int tile_x = 0;          // 0 = 1D scanline; >0 = outer X-tile synthesized from F_outer(x)
    int tile_y = 32;         // Outer Y-strip/tile synthesized from F_outer(y)
    int unroll_x = 1;        // Bounded by Live-SSA / accumulator register cap
    int unroll_y = 1;        // Bounded by Live-SSA / accumulator register cap
    int unroll_c = 1;        // Third-axis register accumulator tile factor
    int rvar_chunk = 0;      // >0 splits dominant RVar into (ro, ri, rvar_chunk) for tile staging
    bool inner_permute_non_stride1 = false;
    bool transpose_tile_l1 = false;
    bool fuse_outer_parallel = true;
    bool enable_explicit_fold = false;
    bool enable_async_ring = false;
    bool enable_prefetch = false;
    bool prefer_reuse_axis = false;
    bool enable_compute_with = false;
    bool self_wrap_scatter = false;
    RDomStrategy rdom_strategy = RDomStrategy::RegisterAccum;
    int rfactor_split = 4;
};

struct GPUCandidateConfig {
    int bx = 16;
    int by = 16;
    int coarsen_x = 1;
    int coarsen_y = 1;
    int rvar_chunk = 0;
    bool stage_rvar_in_shared = false;
    bool use_async_shared_copy = false;
    bool prefer_reuse_axis = false;
    bool use_gpu_lanes = false;
    bool enable_compute_with = false;
    bool self_wrap_scatter = false;
    DominanceLatticeLevel lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
    bool allow_inline = true;
    RDomStrategy rdom_strategy = RDomStrategy::RegisterAccum;
    int rfactor_split = 8;
};

struct StageDimsInfo {
    std::vector<DimBound> pure_dims;
    std::vector<DimBound> rvars;
};

struct AssocCheckInfo {
    bool associative = false;
    bool commutative = false;
    bool all_binary_self_update = false;
    bool lhs_self_referential = false;
};

struct SimulatedLoop {
    std::string var;
    bool is_rvar = false;
    bool constant_extent = false;
    int rvar_ordinal = -1;
    std::string origin_rvar;
    int64_t step_extent = 1;
    int64_t total_extent_est = 1;
    LoopAnnotation annotation = LoopAnnotation::Serial;
};

struct SimulatedStage {
    bool valid = true;
    std::vector<SimulatedLoop> inner_to_outer;
};

struct ScopeEntry {
    std::string func_name;
    std::string var_name;
    LoopAnnotation annotation = LoopAnnotation::Serial;
    bool is_rvar = false;
    std::string origin_rvar;
    int64_t step_extent = 1;
    int64_t trip_count_est = 1;

    bool operator==(const ScopeEntry &other) const {
        return func_name == other.func_name &&
               var_name == other.var_name &&
               annotation == other.annotation &&
               is_rvar == other.is_rvar;
    }
};

int next_power_of_two_int(int64_t v);
int clamp_int(int v, int lo, int hi);
Type widest_output_type(const FuncNode &node);
int natural_vector_lanes(const FuncNode &node, const Target &target, const HardwareProfile &hw);
int effective_vector_lanes(int natural_v, int64_t dim_extent);

bool is_extern_func(const FuncNode &node);
bool can_inline_func(const FuncNode &node);
// Returns true when `node` requires a mandatory `ComputeRoot` buffer boundary under Halide semantics
// (`pipeline_output`, `extern_stage`, `pyramid_octave >= 1`, `multiscale_boundary`, `histogram_scatter`,
// 0D `sequential_recurrence`, or `data_dependent_gather`). Soft multi-consumer / large-DAG cuts return false.
bool is_hard_semantic_cut_node(const FuncNode &node);
bool is_pure_undef_stage(const FuncNode &node, int stage_index);
int num_func_stages(const FuncNode &node);

const StageAnalysis *find_stage_analysis(const FuncNode &node, int stage_index);
const FuncTraceSummary *find_trace_summary(const TraceReport *trace, const std::string &func_name);
std::vector<std::string> get_pure_storage_args(const FuncNode &node);
StageDimsInfo extract_stage_dims(const FuncNode &node, const TraceReport *trace, int stage_index);
int64_t min_safe_extent_for_dim(const FuncNode &node, const TraceReport *trace, const DimBound &dim);

TailStrategy select_tail_strategy(int stage_index,
                                  bool is_rvar,
                                  int64_t safe_extent,
                                  int factor,
                                  const Target &target,
                                  bool outer_is_parallel,
                                  bool is_internal_alloc = false);

// Rewrites compute-neutral `ShiftInwards` tails to `RoundUp` on Funcs whose over-compute cannot
// widen any pipeline input/output region. Apply only to trees about to be compiled (see definition).
void promote_round_up_tails(ScheduleTree &tree, const FuncGraphInfo &dag);

AssocCheckInfo check_update_associativity(const FuncNode &node, int stage_index);
std::set<std::string> collect_all_func_var_names(const FuncNode &node, const TraceReport *trace);
std::string make_unique_var(const std::string &base, std::set<std::string> &used);

int64_t total_node_alu_ops(const FuncNode &node);
int64_t total_node_work_ops(const FuncNode &node);
bool is_pure_input_boundary_wrapper(const FuncGraphInfo &dag,
                                    const FuncNode &node,
                                    int64_t alu_ops,
                                    int max_ops = 16);
bool all_outgoing_edges_pointwise(const FuncGraphInfo &dag, const FuncNode &producer);
bool any_outgoing_edge_has_gather(const FuncGraphInfo &dag, const FuncNode &producer);
int64_t max_outgoing_stencil_span(const FuncGraphInfo &dag, const FuncNode &producer, int dim_index);

SimulatedStage simulate_stage_loops(const FuncNode &node,
                                    const TraceReport *trace,
                                    const StageScheduleSpec &spec);
bool is_parallel_like_annotation(LoopAnnotation a);
std::vector<std::pair<int, int>> collect_effective_read_sites(const FuncGraphInfo &dag,
                                                              const ScheduleTree &tree,
                                                              int func_idx);
std::vector<ScopeEntry> longest_common_scope_prefix(const std::vector<std::vector<ScopeEntry>> &paths);
const Subgraph *resolve_subgraph(const FuncGraphInfo &dag, int subgraph_id, Subgraph *fallback_storage);

// Algebraic Spanning Grammar helpers:
// 1. Live-SSA vector register unroll bound: max(1, floor(reg_cap * num_vec_regs / live_ssa)).
int max_live_ssa_unroll(const FuncNode &node,
                        int stage_index,
                        const HardwareProfile &hw,
                        bool is_gpu,
                        double reg_utilization_cap = 0.75);

// 2. Inner vector/cache-line split synthesis: {k * V} U {cache_line_bytes / sizeof(T)} U exact divisors.
std::vector<int> synthesize_inner_vector_factors(int64_t extent,
                                                 int elem_bytes,
                                                 int natural_v,
                                                 int cache_line_bytes,
                                                 int max_vec_mult);

// 3. Outer tile/strip split synthesis from hardware cache/page/thread boundaries, IR divisors,
//    bracketing powers of two, and rational Jacobian denominator q-alignment.
std::vector<int> synthesize_outer_tile_factors(int64_t extent,
                                               int align_quantum,
                                               int64_t row_stride_bytes,
                                               int active_buffers,
                                               const HardwareProfile &hw,
                                               const GrammarTuningConfig &gtune);

// 4. Parallelism-deficit .rfactor() split synthesis from RVar divisors & missing parallel work.
std::vector<int> synthesize_rfactor_splits(int64_t rvar_extent,
                                           int64_t pure_parallelism,
                                           int64_t target_parallelism,
                                           int natural_v);

// 5. BoundsOracle: encapsulates Halide's `Internal::box_required` queries over consumer loop
//    intervals behind a clean service interface so downstream scheduling/tactic passes never
//    touch raw `Halide::Internal::Function` ASTs directly.
struct BoundsOracle {
    static std::vector<int64_t> query_direct_box(
        const FuncGraphInfo &dag,
        const FuncNode &producer,
        const FuncNode &consumer,
        const std::vector<int64_t> &consumer_box_extents,
        const std::map<std::string, int64_t> *fixed_rvar_extents = nullptr,
        bool *matched_out = nullptr);

    static std::vector<int64_t> query_exact_box(
        const FuncGraphInfo &dag,
        const FuncNode &producer,
        const FuncNode &consumer,
        const std::vector<int64_t> &consumer_box_extents,
        const std::map<std::string, int64_t> *fixed_rvar_extents = nullptr);
};

std::vector<int64_t> compute_direct_producer_box_extents(
    const FuncGraphInfo &dag,
    const FuncNode &producer,
    const FuncNode &consumer,
    const std::vector<int64_t> &consumer_box_extents,
    const std::map<std::string, int64_t> *fixed_rvar_extents = nullptr,
    bool *matched_out = nullptr);
std::vector<int64_t> compute_exact_producer_box_extents(
    const FuncGraphInfo &dag,
    const FuncNode &producer,
    const FuncNode &consumer,
    const std::vector<int64_t> &consumer_box_extents,
    const std::map<std::string, int64_t> *fixed_rvar_extents = nullptr);
uint64_t compute_box_bytes(const FuncNode &producer, const std::vector<int64_t> &box_extents);

// 6. Hardware-parametric GPU warp-lane & coalesced vector-load transaction helpers (Invariant 8).
bool target_supports_gpu_lanes(const Target &target, const HardwareProfile &hw);
int compute_gpu_vector_load_lanes(const FuncNode &node,
                                  const Target &target,
                                  const HardwareProfile &hw,
                                  int64_t dim0_extent,
                                  int threads_x);

// 7. Number-theoretic coprime stride padding modulus (Invariant 7) avoiding GPU shared-memory
//    bank conflicts and CPU L1D power-of-two cache-set aliasing.
int compute_coprime_stride_modulus(const FuncNode &node,
                                   const std::vector<int64_t> &box_extents,
                                   bool is_gpu_shared,
                                   int base_align_elems,
                                   const HardwareProfile &hw,
                                   const GrammarTuningConfig &gtune);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_HELPERS_H
