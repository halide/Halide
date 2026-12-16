#include "Config.h"
#include "analysis/Analyzer.h"
#include "analysis/Dataflow.h"
#include "analysis/ProxyTrace.h"
#include "estimates/Estimates.h"
#include "hardware/Calibration.h"
#include "hardware/Model.h"
#include "hardware/Profile.h"
#include "runner/Bindings.h"
#include "runner/Runner.h"
#include "runner/WorkerPool.h"
#include "schedule/Cache.h"
#include "schedule/Emitter.h"
#include "schedule/Explainer.h"
#include "schedule/Schedule.h"
#include "search/Diagnostics.h"
#include "search/Search.h"
#include "util/BudgetTimer.h"

#include "ASLog.h"
#include "HalidePlugin.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {
namespace {

// Loads `HardwareProfile` from `options.hw_profile_path` when specified, or probes `target` (disabling host probes under `strict_determinism`).
HardwareProfile resolve_hardware_profile(const Target &target, const Options &options) {
    if (options.strict_determinism && options.hw_profile_path.empty()) {
        aslog(1) << "ProfileGuided: strict_determinism=1 without explicit hw_profile; "
                 << "using deterministic target-derived hardware profile.\n";
    }
    if (!options.hw_profile_path.empty()) {
        return HardwareProfile::load_from_json_file(options.hw_profile_path);
    }
    return HardwareProfile::probe_for_target(target, /*allow_host_probe=*/!options.strict_determinism);
}

// Measures per-byte intermediate allocation cost, kernel launch overhead (on GPU), and sustained
// stencil throughput on host-JIT targets when the profile was probed; values are rounded to
// quarter-octave steps (2^(k/4)) so run-to-run noise rarely changes a decision.
void measure_host_costs(const Target &target, const Options &options, HardwareProfile *hw) {
    if (!options.hw_profile_path.empty() || options.strict_determinism ||
        !can_host_jit_execute(target)) {
        return;
    }
    auto quantize = [](double v, double floor) {
        return v < floor ? 0.0 : std::exp2(std::round(4.0 * std::log2(v)) / 4.0);
    };
    MemorySystem &mem = hw->memory_system;
    const double ns_per_byte = intermediate_alloc_ns_per_byte(target);
    const double gops = sustained_stencil_gops(target);
    const double dram_gbps =
        sustained_dram_bandwidth_gbps(target, hw->cache_hierarchy.slc_or_l3_bytes);
    const bool is_gpu = HardwareCapabilities::from_target(target).is_gpu;
    mem.alloc_ns_per_byte = quantize(ns_per_byte, is_gpu ? (1.0 / 256.0) : (1.0 / 64.0));
    mem.sustained_gops = quantize(gops, 1.0);
    mem.measured_dram_bw_gbps = quantize(dram_gbps, 1.0);
    if (is_gpu) {
        const double launch_ns = gpu_kernel_launch_ns(target);
        mem.gpu_launch_ns = quantize(launch_ns, 500.0);
        aslog(1) << "ProfileGuided: measured GPU launch " << launch_ns << " ns, intermediate allocation "
                 << ns_per_byte << " ns/byte, stencil " << gops << " ops/ns, DRAM " << dram_gbps
                 << " GB/s (using " << mem.gpu_launch_ns << " ns, " << mem.alloc_ns_per_byte << ", "
                 << mem.sustained_gops << ", " << mem.measured_dram_bw_gbps << " GB/s)\n";
    } else {
        aslog(1) << "ProfileGuided: measured intermediate allocation " << ns_per_byte
                 << " ns/byte, stencil " << gops << " ops/ns, DRAM " << dram_gbps
                 << " GB/s (using " << mem.alloc_ns_per_byte << ", " << mem.sustained_gops
                 << ", " << mem.measured_dram_bw_gbps << " GB/s)\n";
    }
}

// Clears any existing schedule on `pipeline` (keeping bounds, estimates and requirements, so
// repeated `apply_autoscheduler` calls are idempotent) and applies `tree`.
void apply_schedule(const Pipeline &pipeline,
                    const Target &target,
                    const ScheduleTree &tree,
                    ScheduleExecutionLog *exec_log = nullptr) {
    Pipeline mutable_pipe = pipeline;
    reset_pipeline_schedules_in_place(mutable_pipe);
    tree.apply_to_pipeline(mutable_pipe, target, exec_log);
}

void fill_results(AutoSchedulerResults *results,
                  const Target &target,
                  const AutoschedulerParams &params,
                  std::string schedule_source) {
    if (results) {
        results->target = target;
        results->autoscheduler_params = params;
        results->schedule_source = std::move(schedule_source);
    }
}

// Computes `*cache_key_out` when `options.cache_dir` is set; on a cache hit, applies the cached schedule in place to `pipeline`, populates `*results`, and returns true.
bool try_apply_cached_schedule(const Pipeline &pipeline,
                               const Target &target,
                               const AutoschedulerParams &params_in,
                               const HardwareProfile &hw,
                               const Options &options,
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
    apply_schedule(pipeline, target, cached_tree);
    if (!options.schedule_out_path.empty()) {
        cached_tree.save_to_json_file(options.schedule_out_path);
    }
    fill_results(results, target, params_in, std::move(cached_source));
    return true;
}

// Loads `options.schedule_in_path` into `*out_tree` (aligning `func_index` against `dag`
// and marking `ScheduleLock` bits for `Partial`/`Refine`/`Retarget` modes).
// Inputs: `path`, `dag`. Side effects: populates `*out_tree` and `*touched_out`.
void load_and_bind_input_schedule_json(const std::string &path,
                                       const FuncGraphInfo &dag,
                                       ScheduleTree *out_tree,
                                       int *touched_out) {
    ScheduleTree loaded = ScheduleTree::load_from_json_file(path);
    ScheduleTree bound;
    bound.funcs.resize(dag.nodes.size());
    int touched = 0;

    for (size_t i = 0; i < dag.nodes.size(); ++i) {
        const FuncNode &node = dag.nodes[i];
        FuncScheduleSpec &dst = bound.funcs[i];
        dst.func_index = static_cast<int>(i);
        dst.func_name = node.name;
        if (const FuncScheduleSpec *src = loaded.find_func(node.name)) {
            dst = *src;
            dst.func_index = static_cast<int>(i);
            dst.func_name = node.name;
            dst.lock_mask = ScheduleLock::All;
            if (!(node.is_wrapper && node.producers.empty()) && !node.is_extern) {
                ++touched;
            }
        } else if (i < loaded.funcs.size() && loaded.funcs[i].func_name.empty()) {
            dst = loaded.funcs[i];
            dst.func_index = static_cast<int>(i);
            dst.func_name = node.name;
            dst.lock_mask = ScheduleLock::All;
            ++touched;
        }
    }

    *out_tree = std::move(bound);
    if (touched_out != nullptr) {
        *touched_out = touched;
    }
}

// Returns true when `dag` contains a `histogram_scatter` stage without explicit bounds/estimates whose root extent fell back to `default_spatial_extent`.
bool needs_dynamic_proxy_trace(const FuncGraphInfo &dag, const FuncGraphConfig &dag_tuning) {
    for (const FuncNode &fn : dag.nodes) {
        if (fn.cut_reason != CutReason::HistogramScatter) {
            continue;
        }
        if (fn.has_explicit_bounds_or_estimates) {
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

void record_cache_hit_report(const Options &options, const Target &target, const BudgetTimer &timer) {
    if (options.report_out_path.empty()) {
        return;
    }
    DecisionLog hit_log;
    hit_log.target = target.to_string();
    hit_log.schedule_mode = "cache";
    hit_log.outcome_mode = "cache_hit";
    hit_log.budget_sec = options.budget_sec;
    hit_log.total_elapsed_sec = timer.elapsed_sec();
    hit_log.equivalence_verified = true;
    hit_log.save_to_json_file(options.report_out_path);
}

// `experiment=work`: writes the pipeline work model and leaves every Func at root so GenGen's
// lowering stays cheap (an unscheduled pyramid inlines exponentially).
void run_work_experiment(const Pipeline &pipeline,
                         const FuncGraphInfo &dag,
                         const Target &target,
                         const AutoschedulerParams &params,
                         const Options &options,
                         AutoSchedulerResults *results) {
    save_pipeline_work_json(compute_pipeline_work(dag), options.experiment_out);
    ScheduleTree all_root;
    for (const FuncNode &node : dag.nodes) {
        FuncScheduleSpec spec;
        spec.func_index = node.topo_index;
        spec.func_name = node.name;
        all_root.funcs.push_back(std::move(spec));
    }
    apply_schedule(pipeline, target, all_root);
    fill_results(results, target, params, std::string{});
}

// `schedule_in` with mode auto/full: runs any requested timing experiment on the input schedule,
// then applies and emits it unchanged.
void replay_input_schedule(const Pipeline &pipeline,
                           const FuncGraphInfo &dag,
                           ScheduleTree &input_schedule,
                           const Target &target,
                           const HardwareProfile &hw,
                           const AutoschedulerParams &params,
                           const Options &options,
                           const BudgetTimer &timer,
                           DecisionLog &dlog,
                           AutoSchedulerResults *results) {
    if (options.experiment == "group_additivity") {
        run_group_additivity_experiment(pipeline, dag, input_schedule, target, hw, options,
                                        options.experiment_variants, options.experiment_out);
    } else if (options.experiment == "time") {
        run_time_experiment(pipeline, dag, input_schedule, target, hw, options,
                            options.experiment_rounds, options.experiment_out);
    }
    ScheduleExecutionLog exec_log;
    apply_schedule(pipeline, target, input_schedule, &exec_log);
    if (options.explain) {
        explain_schedule(input_schedule, dag, target, hw, nullptr, options.tuning);
    }
    if (!options.schedule_out_path.empty()) {
        input_schedule.save_to_json_file(options.schedule_out_path);
    }
    if (!options.report_out_path.empty()) {
        dlog.schedule_mode = "schedule_in";
        dlog.outcome_mode = "schedule_in_json_replay";
        dlog.total_elapsed_sec = timer.elapsed_sec();
        dlog.record_winner_tree(dag, input_schedule);
        dlog.save_to_json_file(options.report_out_path);
    }
    fill_results(results, target, params,
                 emit_schedule_source(input_schedule, dag, target,
                                      "// PGAS Summary: mode=schedule_in_json_replay", &exec_log));
}

struct ProfileGuided {
    void operator()(const Pipeline &pipeline,
                    const Target &target,
                    const AutoschedulerParams &params_in,
                    AutoSchedulerResults *results) const {
        user_assert(params_in.name == "ProfileGuided")
            << "Expected autoscheduler name 'ProfileGuided', got '" << params_in.name << "'\n";
        user_assert(pipeline.defined()) << "ProfileGuided: pipeline is undefined\n";

        const Options options = Options::parse(params_in);
        BudgetTimer timer(options.budget_sec);
        HardwareProfile hw = resolve_hardware_profile(target, options);
        // Persistent candidate workers live only for this autoscheduling run (also on exceptions).
        struct PoolShutdown {
            ~PoolShutdown() {
                shutdown_worker_pool();
            }
        } pool_shutdown;
        begin_worker_pool_run(options.budget_sec);

        std::string cache_key;
        if (options.schedule_in_path.empty() &&
            try_apply_cached_schedule(pipeline, target, params_in, hw, options, &cache_key, results)) {
            record_cache_hit_report(options, target, timer);
            return;
        }

        DecisionLog dlog;
        dlog.target = target.to_string();
        dlog.budget_sec = options.budget_sec;

        const double t_dag_start = timer.elapsed_sec();
        measure_host_costs(target, options, &hw);
        aslog(1) << "ProfileGuided: hardware profile for " << target.to_string() << ":\n"
                 << hw.to_json() << "\n";
        FuncGraphInfo dag = analyze_func_graph(pipeline, target, hw, options.tuning);
        if (options.experiment == "work") {
            run_work_experiment(pipeline, dag, target, params_in, options, results);
            return;
        }
        dlog.record_func_graph_cuts(dag);
        int num_lifted_touched = 0;
        int num_nontrivial_funcs = 0;
        ScheduleTree lifted_schedule = ScheduleTree::lift_from_pipeline(dag, &num_lifted_touched, &num_nontrivial_funcs);

        if (!options.schedule_in_path.empty()) {
            load_and_bind_input_schedule_json(
                options.schedule_in_path, dag, &lifted_schedule, &num_lifted_touched);
            if (options.schedule_mode == ScheduleMode::Auto ||
                options.schedule_mode == ScheduleMode::Full) {
                replay_input_schedule(pipeline, dag, lifted_schedule, target, hw, params_in, options,
                                      timer, dlog, results);
                return;
            }
        }
        const double t_dag_done = timer.elapsed_sec();
        dlog.record_phase("phase1_analyze_func_graph", t_dag_done - t_dag_start, timer,
                          "nodes=" + std::to_string(dag.nodes.size()) +
                              ", subgraphs=" + std::to_string(dag.subgraphs.size()));
        aslog(1) << "ProfileGuided [Timing]: analyze_func_graph=" << (t_dag_done - t_dag_start)
                 << "s, lifted_touched=" << num_lifted_touched << "/" << num_nontrivial_funcs
                 << " (total_elapsed=" << t_dag_done << "s)\n";

        TraceReport trace;
        if (needs_dynamic_proxy_trace(dag, options.tuning.func_graph) &&
            !timer.expired(std::max(2.0, options.budget_sec * 0.7))) {
            const double t_tr_start = timer.elapsed_sec();
            trace = run_proxy_trace(pipeline, options, dag);
            const double tr_dur = timer.elapsed_sec() - t_tr_start;
            dlog.record_phase("phase1_proxy_trace", tr_dur, timer,
                              trace.trace_succeeded ? "trace_ok" : "trace_skipped_or_failed");
            aslog(1) << "ProfileGuided [Timing]: run_proxy_trace="
                     << tr_dur << "s (total_elapsed=" << timer.elapsed_sec() << "s)\n";
        }

        std::string summary_comment;
        ScheduleTree winner = run_search(
            pipeline, dag, trace, target, hw, options, timer, &summary_comment,
            &lifted_schedule, num_lifted_touched, num_nontrivial_funcs, &dlog);
        // Emit the tails every candidate measurement was compiled with.
        promote_round_up_tails(winner, dag);
        if (options.explain) {
            explain_schedule(winner, dag, target, hw, &dlog, options.tuning);
        }

        ScheduleExecutionLog exec_log;
        apply_schedule(pipeline, target, winner, &exec_log);

        dlog.total_elapsed_sec = timer.elapsed_sec();
        const HardwareModel winner_hm = HardwareModel::from_profile(target, hw, options.tuning);
        const ScheduleEstimate winner_est =
            estimate_schedule(dag, trace.trace_succeeded ? &trace : nullptr, winner, winner_hm, options.tuning);
        dlog.record_winner_tree(dag, winner, &winner_est);
        dlog.emit_to_aslog();
        if (!options.report_out_path.empty()) {
            dlog.save_to_json_file(options.report_out_path);
        }

        std::string schedule_source =
            emit_schedule_source(winner, dag, target, summary_comment, &exec_log);
        if (!options.schedule_out_path.empty()) {
            winner.save_to_json_file(options.schedule_out_path);
        }
        if (!options.cache_dir.empty() && !cache_key.empty()) {
            store_cached_schedule(options.cache_dir, cache_key, winner, schedule_source);
        }

        fill_results(results, target, params_in, std::move(schedule_source));
    }
};

REGISTER_AUTOSCHEDULER(ProfileGuided)

}  // namespace
}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
