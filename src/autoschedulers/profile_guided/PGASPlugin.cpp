#include "DAGAnalyzer.h"
#include "HardwareProfile.h"
#include "PGASOptions.h"
#include "ScheduleCache.h"
#include "ScheduleEmitter.h"
#include "ScheduleTree.h"
#include "TournamentSearch.h"
#include "TraceAnalyzer.h"

#include "ASLog.h"
#include "HalidePlugin.h"

#include <algorithm>
#include <string>
#include <utility>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {
namespace {

// Loads `HardwareProfile` from `options.hw_profile_path` when specified, or probes `target` (disabling host probes under `strict_determinism`).
HardwareProfile resolve_hardware_profile(const Target &target, const PGASOptions &options) {
    if (options.strict_determinism && options.hw_profile_path.empty()) {
        aslog(1) << "ProfileGuided: strict_determinism=1 without explicit hw_profile; "
                 << "using deterministic target-derived hardware profile.\n";
    }
    if (!options.hw_profile_path.empty()) {
        return HardwareProfile::load_from_json_file(options.hw_profile_path);
    }
    return HardwareProfile::probe_for_target(target, /*allow_host_probe=*/!options.strict_determinism);
}

// Computes `*cache_key_out` when `options.cache_dir` is set; on a cache hit, applies the cached schedule in place to `pipeline`, populates `*results`, and returns true.
bool try_apply_cached_schedule(const Pipeline &pipeline,
                               const Target &target,
                               const AutoschedulerParams &params_in,
                               const HardwareProfile &hw,
                               const PGASOptions &options,
                               std::string *cache_key_out,
                               AutoSchedulerResults *results) {
    if (options.cache_dir.empty()) {
        return false;
    }

    *cache_key_out = compute_cache_key(pipeline, target, hw, options);
    ScheduleTree cached_tree;
    std::string cached_source;
    if (!try_load_cached_schedule(options.cache_dir, *cache_key_out, &cached_tree, &cached_source)) {
        return false;
    }

    aslog(1) << "ProfileGuided: cache hit (" << cache_key_out->substr(0, 12) << ")\n";
    Pipeline mutable_pipe = pipeline;
    reset_pipeline_schedules_in_place(mutable_pipe);
    cached_tree.apply_to_pipeline(mutable_pipe, target);
    if (results) {
        results->target = target;
        results->autoscheduler_params = params_in;
        results->schedule_source = std::move(cached_source);
    }
    return true;
}

// Returns true when `dag` contains a `histogram_scatter` stage without explicit bounds/estimates whose root extent fell back to `default_spatial_extent`.
bool needs_dynamic_proxy_trace(const DAGInfo &dag, const DAGTuningConfig &dag_tuning) {
    for (const FuncNode &fn : dag.nodes) {
        if (fn.cut_reason != "histogram_scatter") {
            continue;
        }
        if (!fn.func.schedule().estimates().empty() || !fn.func.schedule().bounds().empty()) {
            continue;
        }
        for (const DimBound &db : fn.root_bounds) {
            if (!db.is_constant && db.extent_est == dag_tuning.default_spatial_extent) {
                return true;
            }
        }
    }
    return false;
}

struct ProfileGuided {
    void operator()(const Pipeline &pipeline,
                    const Target &target,
                    const AutoschedulerParams &params_in,
                    AutoSchedulerResults *results) const {
        user_assert(params_in.name == "ProfileGuided")
            << "Expected autoscheduler name 'ProfileGuided', got '" << params_in.name << "'\n";
        user_assert(pipeline.defined()) << "ProfileGuided: pipeline is undefined\n";

        const PGASOptions options = PGASOptions::parse(params_in);
        BudgetTimer timer(options.budget_sec);
        const HardwareProfile hw = resolve_hardware_profile(target, options);

        std::string cache_key;
        if (try_apply_cached_schedule(pipeline, target, params_in, hw, options, &cache_key, results)) {
            return;
        }

        const double t_dag_start = timer.elapsed_sec();
        DAGInfo dag = analyze_dag(pipeline, target, hw, options.tuning);
        int num_lifted_touched = 0;
        int num_nontrivial_funcs = 0;
        ScheduleTree lifted_schedule = ScheduleTree::lift_from_pipeline(
            pipeline, dag, &num_lifted_touched, &num_nontrivial_funcs);
        const double t_dag_done = timer.elapsed_sec();
        aslog(1) << "ProfileGuided [Timing]: analyze_dag=" << (t_dag_done - t_dag_start)
                 << "s, lifted_touched=" << num_lifted_touched << "/" << num_nontrivial_funcs
                 << " (total_elapsed=" << t_dag_done << "s)\n";

        TraceReport trace;
        if (needs_dynamic_proxy_trace(dag, options.tuning.dag) &&
            !timer.expired(std::max(2.0, options.budget_sec * 0.7))) {
            const double t_tr_start = timer.elapsed_sec();
            trace = run_proxy_trace(pipeline, target, options, dag);
            aslog(1) << "ProfileGuided [Timing]: run_proxy_trace="
                     << (timer.elapsed_sec() - t_tr_start)
                     << "s (total_elapsed=" << timer.elapsed_sec() << "s)\n";
        }

        std::string summary_comment;
        ScheduleTree winner = run_tournament_and_refinement(
            pipeline, dag, trace, target, hw, options, timer, &summary_comment,
            &lifted_schedule, num_lifted_touched, num_nontrivial_funcs);

        // Reset pre-existing partial/seed schedule state in place (preserving bounds, estimates,
        // and requirements) so repeated `apply_autoscheduler` calls remain idempotent.
        Pipeline mutable_pipe = pipeline;
        reset_pipeline_schedules_in_place(mutable_pipe);
        winner.apply_to_pipeline(mutable_pipe, target);

        std::string schedule_source = emit_schedule_source(winner, dag, target, summary_comment);
        if (!options.cache_dir.empty() && !cache_key.empty()) {
            store_cached_schedule(options.cache_dir, cache_key, winner, schedule_source);
        }

        if (results) {
            results->target = target;
            results->autoscheduler_params = params_in;
            results->schedule_source = std::move(schedule_source);
        }
    }
};

REGISTER_AUTOSCHEDULER(ProfileGuided)

}  // namespace
}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
