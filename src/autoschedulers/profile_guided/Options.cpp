#include "Options.h"

#include "ASLog.h"
#include "ParamParser.h"

#include <sstream>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {
namespace {

// Parses `sandbox_mode` parameter text into `SandboxMode`, raising `user_error` on invalid values.
SandboxMode parse_sandbox_mode(const std::string &mode_str) {
    if (mode_str == "worker") {
        return SandboxMode::Worker;
    }
    if (mode_str == "in_process") {
        return SandboxMode::InProcess;
    }
    user_error << "ProfileGuided: unknown sandbox_mode '" << mode_str
               << "' (expected 'worker' or 'in_process')\n";
    return SandboxMode::Worker;
}

// Parses `mode` parameter text into `ScheduleMode`, raising `user_error` on invalid values.
ScheduleMode parse_schedule_mode(const std::string &sched_mode_str) {
    if (sched_mode_str == "auto") {
        return ScheduleMode::Auto;
    }
    if (sched_mode_str == "full") {
        return ScheduleMode::Full;
    }
    if (sched_mode_str == "partial") {
        return ScheduleMode::Partial;
    }
    if (sched_mode_str == "refine") {
        return ScheduleMode::Refine;
    }
    if (sched_mode_str == "retarget") {
        return ScheduleMode::Retarget;
    }
    user_error << "ProfileGuided: unknown mode '" << sched_mode_str
               << "' (expected 'auto', 'full', 'partial', 'refine', or 'retarget')\n";
    return ScheduleMode::Auto;
}

// Consumes legacy `MachineParams` keys forwarded by generic autoscheduler harnesses so `parser.finish()` succeeds.
void consume_legacy_machine_params(ParamParser &parser) {
    int dummy_parallelism = 0;
    uint64_t dummy_llc = 0;
    float dummy_balance = 0.0f;
    parser.parse("parallelism", &dummy_parallelism);
    parser.parse("last_level_cache_size", &dummy_llc);
    parser.parse("balance", &dummy_balance);
}

}  // namespace

Options Options::parse(const AutoschedulerParams &params) {
    Options opts;
    ParamParser parser(params.extra);

    parser.parse("hw_profile", &opts.hw_profile_path);
    parser.parse("config", &opts.config_path);
    parser.parse("schedule_in", &opts.schedule_in_path);
    parser.parse("schedule_out", &opts.schedule_out_path);
    parser.parse("report_out", &opts.report_out_path);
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
    parser.parse("explain", &opts.explain);
    parser.parse("experiment", &opts.experiment);
    parser.parse("experiment_variants", &opts.experiment_variants);
    parser.parse("experiment_rounds", &opts.experiment_rounds);
    parser.parse("experiment_out", &opts.experiment_out);

    std::string mode_str;
    if (parser.parse("sandbox_mode", &mode_str)) {
        opts.sandbox_mode = parse_sandbox_mode(mode_str);
    }

    std::string sched_mode_str;
    if (parser.parse("mode", &sched_mode_str)) {
        opts.schedule_mode = parse_schedule_mode(sched_mode_str);
    }

    std::string engine_str;
    const bool has_engine_param =
        parser.parse("engine", &engine_str) || parser.parse("search_engine", &engine_str);

    consume_legacy_machine_params(parser);
    parser.finish();

    if (!opts.config_path.empty()) {
        opts.tuning = TuningConfig::load_from_json_file(opts.config_path);
    }
    if (has_engine_param) {
        if (engine_str == "groups") {
            opts.tuning.search.engine = SearchEngine::Groups;
        } else if (engine_str == "legacy") {
            aslog(1) << "ProfileGuided: engine='legacy' has been retired; using 'groups'.\n";
            opts.tuning.search.engine = SearchEngine::Groups;
        } else {
            user_error << "ProfileGuided: unknown engine '" << engine_str
                       << "' (expected 'groups')\n";
        }
    }

    user_assert(opts.budget_sec > 0.0) << "ProfileGuided: budget_sec must be > 0\n";
    user_assert(opts.profile_runs >= 1) << "ProfileGuided: profile_runs must be >= 1\n";
    user_assert(opts.warmup_runs >= 0) << "ProfileGuided: warmup_runs must be >= 0\n";
    user_assert(opts.num_candidates >= 1) << "ProfileGuided: num_candidates must be >= 1\n";
    user_assert(opts.experiment.empty() || opts.experiment == "group_additivity" ||
                opts.experiment == "time" || opts.experiment == "work")
        << "ProfileGuided: unknown experiment '" << opts.experiment
        << "' (expected 'group_additivity', 'time' or 'work')\n";
    user_assert(opts.experiment.empty() || !opts.experiment_out.empty())
        << "ProfileGuided: experiment requires experiment_out\n";
    user_assert(opts.experiment == "work" || opts.experiment.empty() || !opts.schedule_in_path.empty())
        << "ProfileGuided: experiment=" << opts.experiment << " requires schedule_in\n";

    return opts;
}

std::string Options::canonical_cache_string() const {
    std::ostringstream oss;
    oss << "mode=" << static_cast<int>(schedule_mode)
        << ";num_candidates=" << num_candidates
        << ";strict_determinism=" << (strict_determinism ? 1 : 0)
        << ";seed=" << seed
        << ";memory_limit=" << memory_limit_bytes
        << ";input_spec=" << input_spec
        << ";explain=" << (explain ? 1 : 0)
        << ";tuning=" << tuning.to_json();
    return oss.str();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
