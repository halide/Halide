#include "PGASOptions.h"

#include "ParamParser.h"

#include <sstream>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

PGASOptions PGASOptions::parse(const AutoschedulerParams &params) {
    PGASOptions opts;
    ParamParser parser(params.extra);

    parser.parse("hw_profile", &opts.hw_profile_path);
    parser.parse("config", &opts.config_path);
    parser.parse("budget_sec", &opts.budget_sec);
    parser.parse("profile_runs", &opts.profile_runs);
    parser.parse("warmup_runs", &opts.warmup_runs);
    parser.parse("num_candidates", &opts.num_candidates);
    parser.parse("input_spec", &opts.input_spec);
    parser.parse("exec_hook", &opts.exec_hook);
    parser.parse("cache_dir", &opts.cache_dir);
    parser.parse("strict_determinism", &opts.strict_determinism);
    parser.parse("seed", &opts.seed);
    parser.parse("memory_limit", &opts.memory_limit_bytes);
    parser.parse("worker_path", &opts.worker_path);

    std::string mode_str;
    if (parser.parse("sandbox_mode", &mode_str)) {
        if (mode_str == "worker") {
            opts.sandbox_mode = SandboxMode::Worker;
        } else if (mode_str == "in_process") {
            opts.sandbox_mode = SandboxMode::InProcess;
        } else {
            user_error << "ProfileGuided: unknown sandbox_mode '" << mode_str
                       << "' (expected 'worker' or 'in_process')\n";
        }
    }

    std::string sched_mode_str;
    if (parser.parse("mode", &sched_mode_str)) {
        if (sched_mode_str == "auto") {
            opts.schedule_mode = ScheduleMode::Auto;
        } else if (sched_mode_str == "full") {
            opts.schedule_mode = ScheduleMode::Full;
        } else if (sched_mode_str == "partial") {
            opts.schedule_mode = ScheduleMode::Partial;
        } else if (sched_mode_str == "refine") {
            opts.schedule_mode = ScheduleMode::Refine;
        } else if (sched_mode_str == "retarget") {
            opts.schedule_mode = ScheduleMode::Retarget;
        } else {
            user_error << "ProfileGuided: unknown mode '" << sched_mode_str
                       << "' (expected 'auto', 'full', 'partial', 'refine', or 'retarget')\n";
        }
    }

    // Ignore standard MachineParams keys if forwarded by generic test harnesses.
    int dummy_parallelism = 0;
    uint64_t dummy_llc = 0;
    float dummy_balance = 0.0f;
    parser.parse("parallelism", &dummy_parallelism);
    parser.parse("last_level_cache_size", &dummy_llc);
    parser.parse("balance", &dummy_balance);

    parser.finish();

    if (!opts.config_path.empty()) {
        opts.tuning = PGASTuningConfig::load_from_json_file(opts.config_path);
    }

    user_assert(opts.budget_sec > 0.0) << "ProfileGuided: budget_sec must be > 0\n";
    user_assert(opts.profile_runs >= 1) << "ProfileGuided: profile_runs must be >= 1\n";
    user_assert(opts.warmup_runs >= 0) << "ProfileGuided: warmup_runs must be >= 0\n";
    user_assert(opts.num_candidates >= 1) << "ProfileGuided: num_candidates must be >= 1\n";

    return opts;
}

std::string PGASOptions::canonical_cache_string() const {
    std::ostringstream oss;
    oss << "mode=" << static_cast<int>(schedule_mode)
        << ";num_candidates=" << num_candidates
        << ";strict_determinism=" << (strict_determinism ? 1 : 0)
        << ";seed=" << seed
        << ";memory_limit=" << memory_limit_bytes
        << ";input_spec=" << input_spec
        << ";tuning=" << tuning.to_json();
    return oss.str();
}

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
