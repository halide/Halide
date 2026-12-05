#include "AnalyticalPruner.h"
#include "DAGAnalyzer.h"
#include "HardwareProfile.h"
#include "PGASOptions.h"
#include "RuleGenerator.h"
#include "ScheduleCache.h"
#include "ScheduleEmitter.h"
#include "ScheduleTree.h"
#include "TournamentSearch.h"
#include "TraceAnalyzer.h"

#include "ASLog.h"
#include "HalidePlugin.h"

#include <sstream>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {
namespace {

struct ProfileGuided {
    void operator()(const Pipeline &pipeline,
                    const Target &target,
                    const AutoschedulerParams &params_in,
                    AutoSchedulerResults *results) const {
        user_assert(params_in.name == "ProfileGuided")
            << "Expected autoscheduler name 'ProfileGuided', got '" << params_in.name << "'\n";
        user_assert(pipeline.defined()) << "ProfileGuided: pipeline is undefined\n";

        PGASOptions options = PGASOptions::parse(params_in);
        BudgetTimer timer(options.budget_sec);

        if (options.strict_determinism && options.hw_profile_path.empty()) {
            aslog(1) << "ProfileGuided: strict_determinism=1 without explicit hw_profile; "
                     << "using deterministic target-derived hardware profile.\n";
        }

        // Phase 0: Resolve HardwareProfile and check content-addressed disk cache.
        HardwareProfile hw = !options.hw_profile_path.empty() ?
                                 HardwareProfile::load_from_json_file(options.hw_profile_path) :
                                 HardwareProfile::probe_for_target(target, /*allow_host_probe=*/!options.strict_determinism);

        std::string cache_key;
        if (!options.cache_dir.empty()) {
            cache_key = compute_cache_key(pipeline, target, hw, options);
            ScheduleTree cached_tree;
            std::string cached_source;
            if (try_load_cached_schedule(options.cache_dir, cache_key, &cached_tree, &cached_source)) {
                aslog(1) << "ProfileGuided: cache hit (" << cache_key.substr(0, 12) << ")\n";
                Pipeline mutable_pipe = pipeline;
                reset_pipeline_schedules_in_place(mutable_pipe);
                cached_tree.apply_to_pipeline(mutable_pipe, target);
                if (results) {
                    results->target = target;
                    results->autoscheduler_params = params_in;
                    results->schedule_source = cached_source;
                }
                return;
            }
        }

        // Phase 1: Static DAG/bounds analysis, optional schedule lifting (`partial`/`refine`/`retarget`),
        // and single-pass proxy tracing.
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
        bool need_dynamic_trace = false;
        for (const FuncNode &fn : dag.nodes) {
            if (fn.cut_reason == "histogram_scatter") {
                if (fn.func.schedule().estimates().empty() && fn.func.schedule().bounds().empty()) {
                    for (const DimBound &db : fn.root_bounds) {
                        if (!db.is_constant && db.extent_est == options.tuning.dag.default_spatial_extent) {
                            need_dynamic_trace = true;
                        }
                    }
                }
            }
        }
        if (need_dynamic_trace && !timer.expired(std::max(2.0, options.budget_sec * 0.7))) {
            const double t_tr_start = timer.elapsed_sec();
            trace = run_proxy_trace(pipeline, target, options, dag);
            aslog(1) << "ProfileGuided [Timing]: run_proxy_trace="
                     << (timer.elapsed_sec() - t_tr_start)
                     << "s (total_elapsed=" << timer.elapsed_sec() << "s)\n";
        }

        // Phases 2-5: Algebraic Spanning Grammar, CSP pruning, empirical subgraph
        // tournament, Hybrid Online Surrogate + CEGAR refinement, and equivalence verification.
        std::string summary_comment;
        ScheduleTree winner = run_tournament_and_refinement(
            pipeline, dag, trace, target, hw, options, timer, &summary_comment,
            &lifted_schedule, num_lifted_touched, num_nontrivial_funcs);

        // Reset any pre-existing partial/seed schedule state in-place (preserving bounds,
        // estimates, and requirements) before replaying the winning ScheduleTree so repeated
        // recursive `apply_autoscheduler` invocations are idempotent.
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
