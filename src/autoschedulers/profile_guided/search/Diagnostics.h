#ifndef HALIDE_PROFILE_GUIDED_SEARCH_DIAGNOSTICS_H
#define HALIDE_PROFILE_GUIDED_SEARCH_DIAGNOSTICS_H

// Structured decision-report logging (`report_out`) and offline timing/work experiments
// (`autoscheduler.experiment=work|time|group_additivity`).

#include "Config.h"
#include "analysis/Analyzer.h"
#include "analysis/Dataflow.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"
#include "util/BudgetTimer.h"

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct ScheduleEstimate;

struct PhaseTimingEntry {
    std::string phase;
    double duration_sec = 0.0;
    double elapsed_sec = 0.0;
    double remaining_sec = 0.0;
    std::string note;
};

struct CutDecisionEntry {
    std::string func_name;
    int subgraph_id = 0;
    std::string cut_reason;
    bool is_hard_cut = false;
    int pyramid_octave = 0;
    int num_consumers = 0;
    int64_t estimated_root_bytes = 0;
};

struct SubgraphSearchEntry {
    int subgraph_id = 0;
    std::vector<std::string> func_names;
    int enumerated_count = 0;
    int unique_count = 0;
    int feasible_count = 0;
    int selected_count = 0;
    bool soft_fallback_used = false;
    std::map<std::string, int> reject_histogram;
    std::vector<std::string> selected_archetypes;
    int winning_variant_idx = 0;
    std::string winning_archetype;
    double winning_score_ms = -1.0;
    std::string score_source;  // "standalone", "composite", "roofline"
};

struct BatchEvalEntry {
    std::string stage;
    int requested = 0;
    int succeeded = 0;
    int timed_out = 0;
    int failed = 0;
    double budget_sec = 0.0;
    double elapsed_sec = 0.0;
    double best_wall_ms = -1.0;
    double median_compile_sec = -1.0;  // over candidates that finished compiling
    std::string first_error;
};

struct BottleneckFuncEntry {
    std::string func_name;
    int subgraph_id = 0;
    std::string placement;
    double profiled_ms = 0.0;
    double share_pct = 0.0;
    double est_roofline_ms = 0.0;
};

struct RewriteProposalEntry {
    std::string operator_name;
    std::vector<std::string> target_funcs;
    double predicted_ms = -1.0;
    bool evaluated_on_hw = false;
    double measured_ms = -1.0;
    bool accepted = false;
    std::string status;  // "accepted", "slower", "failed", "timed_out", "batch_budget_expired", "skipped_budget"
};

// Surrogate state for one Phase 4 CEGAR round.
struct SurrogateRoundEntry {
    int round = 0;
    int num_observations = 0;
    int predictions = 0;     // mutated-Func predictions used to rank the round's neighbors
    int gp_predictions = 0;  // of those, scored by the per-Func Gaussian Process
};

struct WinnerFuncEntry {
    std::string func_name;
    int subgraph_id = 0;
    std::string placement;
    std::string compute_at;
    std::string store_at;
    std::string memory_type;
    int tile_x = 1;
    int tile_y = 1;
    int unroll_factor = 1;
    int fold_factor = 0;
    bool async_producer = false;
    bool never_partition_all = false;
    int gpu_max_registers = 0;
    std::string shared_stage_in;
    bool stage_loads_in_registers = false;
    std::vector<std::string> clone_in_targets;
    int specializations_count = 0;
    int prefetches_count = 0;
    std::string compute_with;
    double est_occupancy = -1.0;
    double est_efficiency = -1.0;
    double est_arithmetic_intensity = -1.0;
    double est_reuse_factor = -1.0;
    double est_register_pressure = -1.0;
    std::string reason;
};

struct MissedTacticEntry {
    std::string tactic_id;
    int func_idx = -1;
    std::string reason;
};

struct DecisionLog {
    std::string target;
    std::string schedule_mode;
    std::string outcome_mode = "profile_guided";
    double budget_sec = 0.0;
    double total_elapsed_sec = 0.0;
    int num_nodes = 0;
    int num_subgraphs = 0;
    int total_candidates_evaluated = 0;
    double baseline_wall_ms = -1.0;
    double best_wall_ms = -1.0;
    double speedup_vs_baseline = -1.0;
    bool equivalence_verified = false;
    std::string equivalence_note;

    std::vector<PhaseTimingEntry> phases;
    std::vector<CutDecisionEntry> cuts;
    std::vector<SubgraphSearchEntry> subgraphs;
    std::vector<BatchEvalEntry> batches;
    std::vector<BottleneckFuncEntry> bottlenecks;
    std::vector<RewriteProposalEntry> rewrites;
    std::vector<MissedTacticEntry> missed_tactics;
    std::vector<SurrogateRoundEntry> surrogate_rounds;
    std::vector<WinnerFuncEntry> winner_funcs;

    void record_skip(std::string_view tactic_id, int func_idx, std::string_view reason) {
        missed_tactics.push_back(
            MissedTacticEntry{std::string(tactic_id), func_idx, std::string(reason)});
    }

    void record_phase(const std::string &name,
                      double duration_sec,
                      const BudgetTimer &timer,
                      const std::string &note = "");

    void record_func_graph_cuts(const FuncGraphInfo &dag);

    void record_winner_tree(const FuncGraphInfo &dag,
                            const ScheduleTree &winner,
                            const ScheduleEstimate *estimate = nullptr);

    // Emits concise phase/cut/bottleneck/rewrite summaries to `aslog(1)` and detailed
    // pruner rejection histograms + per-Func Law 1-5 schedule choices to `aslog(2)`.
    void emit_to_aslog() const;

    // Serializes the complete structured decision log to formatted RFC 8259 JSON.
    std::string to_json() const;

    // Writes `to_json()` to `path` (creating parent directories if needed).
    void save_to_json_file(const std::string &path) const;
};

struct GroupMeasurement {
    std::vector<std::string> sinks;
    int num_funcs = 0;
    bool succeeded = false;
    double wall_ms = 0.0;
    double compile_sec = 0.0;
    // Bytes of sinks that are intermediates of the full pipeline, which allocates them on every
    // call (isolated timing writes them into a preallocated buffer instead).
    int64_t intermediate_bytes = 0;
    std::string error;
};

struct GroupingMeasurement {
    std::string label;
    bool whole_succeeded = false;
    double whole_ms = 0.0;
    double whole_compile_sec = 0.0;
    std::string whole_error;
    double alloc_ns_per_byte = 0.0;
    double gpu_launch_ns = 0.0;
    std::vector<GroupMeasurement> groups;
    double sum_group_ms() const;
    // Sum of group times plus per-call intermediate allocation and extra GPU launch costs.
    double predicted_whole_ms() const;
    bool all_groups_succeeded() const;
};

// Times `tree` on the whole pipeline and each of its groups in isolation (in-process, RunGen
// protocol, no profiler), keeping the fastest of `rounds` interleaved measurements of each.
GroupingMeasurement measure_grouping(const Pipeline &pipeline,
                                     const FuncGraphInfo &dag,
                                     const ScheduleTree &tree,
                                     const Target &target,
                                     const HardwareProfile &hw,
                                     const Options &options,
                                     const std::string &label,
                                     int rounds = 1);

// Group additivity: does the sum of isolated group times predict whole-pipeline time? Measures `tree`
// and `num_variants` regroupings of it (random non-root Funcs promoted to root on CPU or GPU),
// and writes all measurements as JSON to `out_path`.
void run_group_additivity_experiment(const Pipeline &pipeline,
                                     const FuncGraphInfo &dag,
                                     const ScheduleTree &tree,
                                     const Target &target,
                                     const HardwareProfile &hw,
                                     const Options &options,
                                     int num_variants,
                                     const std::string &out_path);

// Times `tree` on the whole pipeline (fastest of `rounds`) and writes the time, compile time and
// the intermediate bytes it allocates per call as JSON to `out_path` (`experiment=time`).
void run_time_experiment(const Pipeline &pipeline,
                         const FuncGraphInfo &dag,
                         const ScheduleTree &tree,
                         const Target &target,
                         const HardwareProfile &hw,
                         const Options &options,
                         int rounds,
                         const std::string &out_path);

// Writes schedule-independent pipeline work bounds as JSON to `path` (`experiment=work`).
void save_pipeline_work_json(const PipelineWork &work, const std::string &path);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SEARCH_DIAGNOSTICS_H
