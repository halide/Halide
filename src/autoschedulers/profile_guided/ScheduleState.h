#ifndef HALIDE_PROFILE_GUIDED_SCHEDULE_STATE_H
#define HALIDE_PROFILE_GUIDED_SCHEDULE_STATE_H

// Unified loop simulation, box footprint, shared-memory liveness, legality, and analytical
// Roofline cost oracle (Layer 3).

#include "Analyzer.h"
#include "HardwareModel.h"
#include "Helpers.h"
#include "ScheduleTree.h"
#include "TraceAnalyzer.h"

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

struct ScheduleDiagnosis {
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
ScheduleDiagnosis analyze_schedule_state(const FuncGraphInfo &dag,
                                         const TraceReport *trace,
                                         const ScheduleTree &tree,
                                         const HardwareModel &hw_model,
                                         int subgraph_id = -1);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SCHEDULE_STATE_H
