#ifndef HALIDE_PROFILE_GUIDED_DECISION_LOG_H
#define HALIDE_PROFILE_GUIDED_DECISION_LOG_H

#include "Analyzer.h"
#include "Options.h"
#include "ScheduleTree.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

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
    std::vector<SurrogateRoundEntry> surrogate_rounds;
    std::vector<WinnerFuncEntry> winner_funcs;

    void record_phase(const std::string &name,
                      double duration_sec,
                      const BudgetTimer &timer,
                      const std::string &note = "");

    void record_func_graph_cuts(const FuncGraphInfo &dag);

    void record_winner_tree(const FuncGraphInfo &dag, const ScheduleTree &winner);

    // Emits concise phase/cut/bottleneck/rewrite summaries to `aslog(1)` and detailed
    // pruner rejection histograms + per-Func Law 1-5 schedule choices to `aslog(2)`.
    void emit_to_aslog() const;

    // Serializes the complete structured decision log to formatted RFC 8259 JSON.
    std::string to_json() const;

    // Writes `to_json()` to `path` (creating parent directories if needed).
    void save_to_json_file(const std::string &path) const;
};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_DECISION_LOG_H
