#ifndef HALIDE_PROFILE_GUIDED_OPTIONS_H
#define HALIDE_PROFILE_GUIDED_OPTIONS_H

#include "HalidePlugin.h"
#include "TuningConfig.h"

#include <chrono>
#include <cstdint>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

enum class SandboxMode {
    Worker,
    InProcess,
};

enum class ScheduleMode {
    Auto = 0,      // Detect unscheduled -> Full, partially scheduled -> Partial, fully scheduled -> Refine
    Full = 1,      // Ignore/reset existing schedule state and synthesize from scratch
    Partial = 2,   // Lock user-scheduled stages as anchors; span unlocked stages
    Refine = 3,    // Monotonic recursive refinement: profile lifted seed, freeze cold stages, refine hot stages
    Retarget = 4,  // Lock placement skeleton; re-synthesize hardware-specific split/vector/unroll factors
};

struct Options {
    ScheduleMode schedule_mode = ScheduleMode::Auto;
    std::string hw_profile_path;
    std::string config_path;
    std::string schedule_in_path;
    std::string schedule_out_path;
    std::string report_out_path;
    TuningConfig tuning;
    double budget_sec = 60.0;
    int profile_runs = 5;
    int warmup_runs = 2;
    int num_candidates = 24;
    std::string input_spec;
    SandboxMode sandbox_mode = SandboxMode::Worker;
    std::string exec_hook;
    std::string cache_dir;
    bool strict_determinism = false;
    uint64_t seed = 1337;
    uint64_t memory_limit_bytes = 0;
    std::string worker_path;
    // Screening strips `.specialize()` fast paths on GPU and >= 10-stage CPU pipelines to halve
    // compile time; the final confirmation measurement sets this so the emitted code is what runs.
    bool compile_specializations = false;
    // Annotate the emitted schedule with a comment per Func explaining its directives
    // (`ScheduleExplainer`), and the ScheduleTree JSON / decision report with the same text.
    bool explain = true;
    // Diagnostic experiment run instead of searching: "group_additivity" (spike G1 on the
    // `schedule_in` tree, see `GroupEval.h`), "time" (whole-pipeline time of the `schedule_in`
    // tree) or "work" (schedule-independent work and I/O bytes, see `WorkModel.h`), with its
    // variant and round counts and JSON output.
    std::string experiment;
    int experiment_variants = 0;
    int experiment_rounds = 3;
    std::string experiment_out;

    static Options parse(const AutoschedulerParams &params);
    std::string canonical_cache_string() const;
};

class BudgetTimer {
    std::chrono::steady_clock::time_point start_time_;
    double budget_sec_;

public:
    explicit BudgetTimer(double budget_sec)
        : start_time_(std::chrono::steady_clock::now()),
          budget_sec_(budget_sec) {
    }

    double elapsed_sec() const {
        auto now = std::chrono::steady_clock::now();
        return std::chrono::duration<double>(now - start_time_).count();
    }

    double remaining_sec() const {
        double rem = budget_sec_ - elapsed_sec();
        return rem > 0.0 ? rem : 0.0;
    }

    bool expired(double reserve_sec = 0.0) const {
        return elapsed_sec() + reserve_sec >= budget_sec_;
    }
};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_OPTIONS_H
