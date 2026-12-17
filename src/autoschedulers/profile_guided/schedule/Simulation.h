#ifndef HALIDE_PROFILE_GUIDED_SCHEDULE_SIMULATION_H
#define HALIDE_PROFILE_GUIDED_SCHEDULE_SIMULATION_H

// Unified loop simulation, box footprint, shared-memory liveness, legality, and analytical
// Roofline cost oracle (Layer 3).

#include "analysis/Analyzer.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Model.h"
#include "schedule/Schedule.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Loop simulation: replays a stage's splits, fuses, reorders, and bindings to recover its loop
// nest, innermost first.

struct SimulatedLoop {
    std::string var;
    bool is_rvar = false;
    bool constant_extent = false;
    int origin_dim = -1;
    uint32_t origin_dim_mask = 0;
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
    int origin_dim = -1;
    uint32_t origin_dim_mask = 0;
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

// Evaluates the effective split factor of `sp` at static estimate `parent_extent_est`:
// `WaveBalanced` uses `parent_extent_est / sp.target_tasks` when evenly divisible above
// `min_work_units`, while `Constant` and `WorkGatedParallel` use `sp.factor`.
int64_t effective_split_factor_est(const SplitDirective &sp, int64_t parent_extent_est);

SimulatedStage simulate_stage_loops(const FuncNode &node,
                                    const TraceReport *trace,
                                    const StageScheduleSpec &spec);
bool is_parallel_like_annotation(LoopAnnotation a);
std::vector<std::pair<int, int>> collect_effective_read_sites(const FuncGraphInfo &dag,
                                                              const ScheduleTree &tree,
                                                              int func_idx);
std::vector<ScopeEntry> longest_common_scope_prefix(const std::vector<std::vector<ScopeEntry>> &paths);

// Per-iteration extent of every root pure dimension and RVar of `node`'s stage `st` inside one
// iteration of loop `at_var` (derived from `simulate_stage_loops` across splits and fuses).
struct LoopFootprint {
    std::vector<int64_t> pure_box;
    std::map<std::string, int64_t> rvar_slices;
};

std::optional<LoopFootprint> compute_loop_footprint(const FuncNode &node,
                                                    const TraceReport *trace,
                                                    const StageScheduleSpec &st,
                                                    const std::string &at_var);

// The schedule of stage `stage_index` in `spec`, or nullptr if `spec` leaves it unscheduled.
const StageScheduleSpec *find_stage_spec(const FuncScheduleSpec &spec, int stage_index);
StageScheduleSpec *find_stage_spec(FuncScheduleSpec &spec, int stage_index);

// Simulates stage `stage_index` of `node` under `spec` (an unscheduled stage uses the default
// `StageScheduleSpec`).
SimulatedStage simulate_func_stage(const FuncNode &node,
                                   const TraceReport *trace,
                                   const FuncScheduleSpec &spec,
                                   int stage_index);

// Outer-to-inner scope path of one simulated stage: `enclosing_prefix` followed by `sim`'s loops
// (just `enclosing_prefix` if `sim` is invalid).
std::vector<ScopeEntry> stage_scope_path(const FuncNode &node,
                                         const SimulatedStage &sim,
                                         const std::vector<ScopeEntry> &enclosing_prefix);

// `stage_scope_path` for every stage of `node` under `spec`. Always returns at least one path; a
// Func with no stages gets a single path equal to `enclosing_prefix`.
std::vector<std::vector<ScopeEntry>> build_stage_scope_paths(const FuncNode &node,
                                                             const FuncScheduleSpec &spec,
                                                             const TraceReport *trace,
                                                             const std::vector<ScopeEntry> &enclosing_prefix);

// Per-dimension max of `producer`'s required box over every stage of `anchor` (scheduled by
// `anchor_spec`) at one iteration of loop `at_var`; empty if no stage of `anchor` has that loop.
std::vector<int64_t> required_producer_box_at(const FuncGraphInfo &dag,
                                              const TraceReport *trace,
                                              const FuncNode &producer,
                                              const FuncNode &anchor,
                                              const FuncScheduleSpec &anchor_spec,
                                              const std::string &at_var);

// Removes every bound in `bounds` on a dimension of `node` whose extent is smaller than
// `required` along that dimension.
void drop_uncovering_bounds(std::vector<BoundExtentSpec> &bounds,
                            const FuncNode &node,
                            const std::vector<int64_t> &required);

// Unified loop-variable extent & origin-dimension propagation across `StageScheduleSpec` splits
// and fuses (shared by `Pruner` capacity checks and `ScheduleExplainer` annotations).
struct StageLoopMetadata {
    std::map<std::string, uint64_t> est_extent;
    std::map<std::string, int64_t> known_extent;
    std::map<std::string, std::string> origin_dim;
};

StageLoopMetadata compute_stage_loop_metadata(const FuncNode &node,
                                              const FuncScheduleSpec &spec,
                                              size_t stage_idx,
                                              bool root_extents_known = true);

// Computes the last block-level topological realization step inside `root_host`'s GPU kernel at
// which `read_sites` consume a `GPUShared` stage `idx`.
int compute_gpu_shared_death_step(const FuncGraphInfo &dag,
                                  const ScheduleTree &tree,
                                  int root_host,
                                  int idx,
                                  const std::vector<std::pair<int, int>> &read_sites);

// Tracks per-kernel topological `[birth_step, death_step]` shared-memory liveness intervals
// matching `FuseGPUThreadLoops.cpp` arena packing.
struct SharedMemoryLivenessArena {
    uint64_t budget_bytes = 0;
    std::vector<uint64_t> peak_per_root;
    std::vector<std::vector<uint64_t>> live_steps_per_root;

    void reset(size_t num_funcs, uint64_t shared_budget_bytes);
    uint64_t peak_in_span(int root_host, int birth_step, int death_step) const;
    bool can_fit(int root_host, int birth_step, int death_step, uint64_t add_bytes) const;
    void reserve(int root_host, int birth_step, int death_step, uint64_t add_bytes);
};

struct AnalyticalFuncCost {
    double compute_ns = 0.0;
    double mem_transfer_ns = 0.0;
    double alloc_ns = 0.0;
    double launch_sync_ns = 0.0;
    double ast_compile_penalty_ns = 0.0;

    double runtime_ns() const {
        return std::max(compute_ns, mem_transfer_ns) + alloc_ns + launch_sync_ns;
    }

    double objective_ns() const {
        return runtime_ns() + ast_compile_penalty_ns;
    }
};

struct EvaluatedFuncState {
    int func_index = 0;
    int root_host_index = -1;
    std::vector<SimulatedStage> stages;
    std::vector<std::vector<ScopeEntry>> scope_paths;
    std::vector<int64_t> compute_box;
    uint64_t compute_box_bytes = 0;
    uint64_t store_box_bytes = 0;
    double evaluation_multiplier = 1.0;
    int64_t realized_ast_ops = 0;
    AnalyticalFuncCost cost;
};

struct ScheduleSimulation {
    bool legal = true;
    bool capacities_feasible = true;
    std::string reject_reason;
    double total_runtime_ns = 0.0;
    double total_objective_ns = 0.0;
    SharedMemoryLivenessArena gpu_shared_arena;
    std::vector<EvaluatedFuncState> funcs;
};

// Evaluates `tree` (optionally scoped to `subgraph_id`, or `-1` for the whole pipeline) against
// `dag` and `hw_model`, populating simulated loops, exact `box_required` footprints, liveness
// intervals, static legality/capacity status, and analytical Roofline costs.
ScheduleSimulation simulate_schedule(const FuncGraphInfo &dag,
                                     const TraceReport *trace,
                                     const ScheduleTree &tree,
                                     const HardwareModel &hw_model,
                                     int subgraph_id = -1);

// Convenience wrapper returning `diag.total_objective_ns` if legal and capacity-feasible, or
// `+infinity` otherwise. Used by tactics and analytical multi-step tactical beam search.
double simulated_objective_ns(const FuncGraphInfo &dag,
                              const TraceReport *trace,
                              const ScheduleTree &tree,
                              const HardwareModel &hw_model,
                              int subgraph_id = -1);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SCHEDULE_SIMULATION_H
