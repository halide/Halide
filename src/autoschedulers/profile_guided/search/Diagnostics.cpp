#include "search/Diagnostics.h"

#include "ASLog.h"
#include "analysis/Dataflow.h"
#include "estimates/Estimates.h"
#include "hardware/Calibration.h"
#include "runner/Dispatch.h"
#include "search/FusionGroups.h"
#include "synthesis/Legalize.h"
#include "util/Json.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <random>
#include <set>
#include <sstream>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

void DecisionLog::record_phase(const std::string &name,
                               double duration_sec,
                               const BudgetTimer &timer,
                               const std::string &note) {
    phases.push_back(PhaseTimingEntry{
        name, duration_sec, timer.elapsed_sec(), timer.remaining_sec(), note});
}

void DecisionLog::record_func_graph_cuts(const FuncGraphInfo &dag) {
    num_nodes = static_cast<int>(dag.nodes.size());
    num_subgraphs = static_cast<int>(dag.subgraphs.size());
    cuts.clear();
    for (const FuncNode &node : dag.nodes) {
        if (!node.is_structural_cut) {
            continue;
        }
        cuts.push_back(CutDecisionEntry{
            node.name,
            node.subgraph_id,
            to_string(node.cut_reason),
            is_hard_semantic_cut_node(node),
            node.pyramid_octave,
            static_cast<int>(node.consumers.size()),
            node.estimated_root_bytes});
    }
}

void DecisionLog::record_winner_tree(const FuncGraphInfo &dag,
                                     const ScheduleTree &winner,
                                     const ScheduleEstimate *estimate) {
    winner_funcs.clear();
    for (size_t i = 0; i < dag.nodes.size() && i < winner.funcs.size(); ++i) {
        const FuncNode &node = dag.nodes[i];
        const FuncScheduleSpec &fs = winner.funcs[i];
        if (node.is_wrapper && node.producers.empty() && fs.stagings.empty()) {
            continue;
        }
        WinnerFuncEntry e;
        e.func_name = node.name;
        e.subgraph_id = node.subgraph_id;
        e.placement = placement_name(fs.placement);
        if (!fs.compute_at_func.empty() && !fs.compute_at_var.empty()) {
            e.compute_at = fs.compute_at_func + "." + fs.compute_at_var;
        }
        if (!fs.store_at_func.empty() && !fs.store_at_var.empty()) {
            e.store_at = fs.store_at_func + "." + fs.store_at_var;
        }
        e.memory_type = memory_type_name(fs.memory_type);
        e.tile_x = fs.tile_x;
        e.tile_y = fs.tile_y;
        e.unroll_factor = fs.unroll_factor;
        e.fold_factor = fs.fold_storage.has_value() ? fs.fold_storage->factor : 0;
        e.async_producer = fs.async_producer;
        e.never_partition_all = fs.never_partition_all;
        e.gpu_max_registers = fs.max_registers();
        for (const StagingSpec &vn : fs.stagings) {
            if (vn.kind == StagingKind::WrapEdge && e.shared_stage_in.empty()) {
                const std::string anchor_name = vn.effective_anchor_func();
                e.shared_stage_in = std::string(memory_type_name(vn.memory_type)) + "@" +
                                    anchor_name + "." + vn.compute_at_var +
                                    "(v" + std::to_string(vn.vec_lanes) + ")";
                e.stage_loads_in_registers = vn.stage_loads_in_registers;
            } else if (vn.kind == StagingKind::SplitCone) {
                const std::string anchor_name = vn.effective_anchor_func();
                const std::string cons_name = !vn.consumer_funcs.empty() ? vn.consumer_funcs[0] : "";
                e.clone_in_targets.push_back(cons_name + "->" + anchor_name + "." + vn.compute_at_var);
            }
        }
        e.specializations_count = static_cast<int>(fs.stage_specializations.size());
        for (const StageScheduleSpec &st : fs.stages) {
            e.prefetches_count += static_cast<int>(st.prefetches.size());
        }
        if (!fs.compute_with_func.empty()) {
            e.compute_with = fs.compute_with_func + "." + fs.compute_with_var;
        }
        if (estimate != nullptr) {
            if (const FuncEstimate *fe = estimate->find(static_cast<int>(i)); fe != nullptr && fe->realized) {
                e.est_occupancy = fe->occupancy;
                e.est_efficiency = fe->combined_efficiency;
                e.est_arithmetic_intensity = fe->arithmetic_intensity;
                e.est_reuse_factor = fe->reuse_factor;
                e.est_register_pressure = fe->register_pressure;
            }
        }
        e.reason = fs.reason;
        winner_funcs.push_back(std::move(e));
    }
}

void DecisionLog::emit_to_aslog() const {
    if (aslog::aslog_level() < 1) {
        return;
    }

    aslog(1) << "=== ProfileGuided Decision Summary (" << outcome_mode
             << ", elapsed=" << total_elapsed_sec << "s/" << budget_sec
             << "s, evals=" << total_candidates_evaluated << ") ===\n";

    for (const PhaseTimingEntry &p : phases) {
        aslog(1) << "  [Phase] " << p.phase << ": " << p.duration_sec
                 << "s (rem=" << p.remaining_sec << "s)"
                 << (p.note.empty() ? "" : (" -- " + p.note)) << "\n";
    }

    if (!cuts.empty()) {
        aslog(1) << "  [Cuts] " << cuts.size() << " structural cuts across " << num_subgraphs << " subgraphs:\n";
        for (const CutDecisionEntry &c : cuts) {
            aslog(1) << "    - " << c.func_name << " (sg=" << c.subgraph_id << ", "
                     << (c.is_hard_cut ? "HARD:" : "SOFT:") << c.cut_reason
                     << ", bytes=" << c.estimated_root_bytes
                     << ", consumers=" << c.num_consumers << ")\n";
        }
    }

    for (const SubgraphSearchEntry &sg : subgraphs) {
        aslog(1) << "  [Subgraph " << sg.subgraph_id << "] enum=" << sg.enumerated_count
                 << " -> feasible=" << sg.feasible_count
                 << " -> kept=" << sg.selected_count
                 << " | winner=#" << sg.winning_variant_idx
                 << " (" << sg.winning_archetype << ", " << sg.score_source
                 << "=" << sg.winning_score_ms << " ms)\n";
        if (aslog::aslog_level() >= 2 && !sg.reject_histogram.empty()) {
            std::ostringstream rline;
            bool first = true;
            for (const auto &[k, cnt] : sg.reject_histogram) {
                if (!first) {
                    rline << ", ";
                }
                rline << k << "=" << cnt;
                first = false;
            }
            aslog(2) << "    pruned: " << rline.str() << "\n";
        }
    }

    for (const BatchEvalEntry &b : batches) {
        aslog(1) << "  [Batch] " << b.stage << ": ok=" << b.succeeded << "/" << b.requested
                 << ", timeout=" << b.timed_out << ", fail=" << b.failed
                 << ", time=" << b.elapsed_sec << "s/" << b.budget_sec << "s"
                 << (b.best_wall_ms > 0.0 ? (", best=" + std::to_string(b.best_wall_ms) + " ms") : "")
                 << (b.median_compile_sec > 0.0 ? (", compile=" + std::to_string(b.median_compile_sec) + "s") : "")
                 << (b.first_error.empty() ? "" : (", err='" + b.first_error + "'")) << "\n";
    }

    if (!bottlenecks.empty()) {
        aslog(1) << "  [Bottlenecks] Top profiled stages:\n";
        for (const BottleneckFuncEntry &bn : bottlenecks) {
            aslog(1) << "    - " << bn.func_name << " (sg=" << bn.subgraph_id << ", " << bn.placement
                     << "): " << bn.profiled_ms << " ms (" << bn.share_pct << "%)\n";
        }
    }

    if (!rewrites.empty()) {
        int n_acc = 0;
        int n_hw = 0;
        for (const RewriteProposalEntry &rw : rewrites) {
            if (rw.evaluated_on_hw) {
                ++n_hw;
            }
            if (rw.accepted) {
                ++n_acc;
            }
        }
        aslog(1) << "  [Phase4 Rewrites] proposed=" << rewrites.size()
                 << ", hw_tested=" << n_hw << ", accepted=" << n_acc << "\n";
        for (const RewriteProposalEntry &rw : rewrites) {
            if (!rw.evaluated_on_hw && aslog::aslog_level() < 2) {
                continue;
            }
            aslog(1) << "    - " << rw.operator_name << " [";
            for (size_t ti = 0; ti < rw.target_funcs.size(); ++ti) {
                if (ti > 0) {
                    aslog(1) << ",";
                }
                aslog(1) << rw.target_funcs[ti];
            }
            aslog(1) << "]: pred=" << rw.predicted_ms << " ms, meas=" << rw.measured_ms
                     << " ms -> " << rw.status << "\n";
        }
    }

    for (const SurrogateRoundEntry &sr : surrogate_rounds) {
        aslog(1) << "  [Surrogate] round " << sr.round << ": observations=" << sr.num_observations
                 << ", gp_predictions=" << sr.gp_predictions << "/" << sr.predictions << "\n";
    }

    if (aslog::aslog_level() >= 2) {
        aslog(2) << "  [Winner Decisions] Per-Func schedule:\n";
        for (const WinnerFuncEntry &wf : winner_funcs) {
            aslog(2) << "    * " << wf.func_name << " [sg=" << wf.subgraph_id << "]: " << wf.placement;
            if (!wf.compute_at.empty()) {
                aslog(2) << " at=" << wf.compute_at;
            }
            if (!wf.store_at.empty()) {
                aslog(2) << " store=" << wf.store_at;
            }
            aslog(2) << " mem=" << wf.memory_type
                     << " tile=(" << wf.tile_x << "x" << wf.tile_y << ")"
                     << " unroll=" << wf.unroll_factor;
            if (wf.fold_factor > 0) {
                aslog(2) << " fold=" << wf.fold_factor;
            }
            if (!wf.shared_stage_in.empty()) {
                aslog(2) << " in=" << wf.shared_stage_in
                         << (wf.stage_loads_in_registers ? "+in_reg" : "");
            }
            if (!wf.clone_in_targets.empty()) {
                aslog(2) << " clone_in=" << wf.clone_in_targets.size();
            }
            if (!wf.compute_with.empty()) {
                aslog(2) << " cw=" << wf.compute_with;
            }
            if (wf.specializations_count > 0) {
                aslog(2) << " spec=" << wf.specializations_count;
            }
            if (wf.never_partition_all) {
                aslog(2) << " never_part";
            }
            if (wf.gpu_max_registers > 0) {
                aslog(2) << " max_reg=" << wf.gpu_max_registers;
            }
            aslog(2) << "\n";
        }
    }
}

std::string DecisionLog::to_json() const {
    using Layout = JsonWriter::Layout;
    JsonWriter w;
    w.begin_object()
        .field("schema_version", 1)
        .field("target", target)
        .field("schedule_mode", schedule_mode)
        .field("outcome_mode", outcome_mode)
        .field("budget_sec", budget_sec)
        .field("total_elapsed_sec", total_elapsed_sec)
        .field("num_nodes", num_nodes)
        .field("num_subgraphs", num_subgraphs)
        .field("total_candidates_evaluated", total_candidates_evaluated)
        .field("baseline_wall_ms", baseline_wall_ms)
        .field("best_wall_ms", best_wall_ms)
        .field("speedup_vs_baseline", speedup_vs_baseline)
        .field("equivalence_verified", equivalence_verified)
        .field("equivalence_note", equivalence_note);

    w.key("phases").begin_array();
    for (const PhaseTimingEntry &p : phases) {
        w.begin_object(Layout::Inline)
            .field("phase", p.phase)
            .field("duration_sec", p.duration_sec)
            .field("elapsed_sec", p.elapsed_sec)
            .field("remaining_sec", p.remaining_sec)
            .field("note", p.note)
            .end_object();
    }
    w.end_array();

    w.key("cuts").begin_array();
    for (const CutDecisionEntry &c : cuts) {
        w.begin_object(Layout::Inline)
            .field("func_name", c.func_name)
            .field("subgraph_id", c.subgraph_id)
            .field("cut_reason", c.cut_reason)
            .field("is_hard_cut", c.is_hard_cut)
            .field("pyramid_octave", c.pyramid_octave)
            .field("num_consumers", c.num_consumers)
            .field("estimated_root_bytes", c.estimated_root_bytes)
            .end_object();
    }
    w.end_array();

    w.key("subgraphs").begin_array();
    for (const SubgraphSearchEntry &sg : subgraphs) {
        w.begin_object()
            .field("subgraph_id", sg.subgraph_id)
            .string_array("func_names", sg.func_names)
            .field("enumerated_count", sg.enumerated_count)
            .field("unique_count", sg.unique_count)
            .field("feasible_count", sg.feasible_count)
            .field("selected_count", sg.selected_count)
            .field("soft_fallback_used", sg.soft_fallback_used);
        w.key("reject_histogram").begin_object(Layout::Inline);
        for (const auto &[reason, count] : sg.reject_histogram) {
            w.field(reason.c_str(), count);
        }
        w.end_object()
            .string_array("selected_archetypes", sg.selected_archetypes)
            .field("winning_variant_idx", sg.winning_variant_idx)
            .field("winning_archetype", sg.winning_archetype)
            .field("winning_score_ms", sg.winning_score_ms)
            .field("score_source", sg.score_source)
            .end_object();
    }
    w.end_array();

    w.key("batches").begin_array();
    for (const BatchEvalEntry &b : batches) {
        w.begin_object(Layout::Inline)
            .field("stage", b.stage)
            .field("requested", b.requested)
            .field("succeeded", b.succeeded)
            .field("timed_out", b.timed_out)
            .field("failed", b.failed)
            .field("budget_sec", b.budget_sec)
            .field("elapsed_sec", b.elapsed_sec)
            .field("best_wall_ms", b.best_wall_ms)
            .field("median_compile_sec", b.median_compile_sec)
            .field("first_error", b.first_error)
            .end_object();
    }
    w.end_array();

    w.key("bottlenecks").begin_array();
    for (const BottleneckFuncEntry &bn : bottlenecks) {
        w.begin_object(Layout::Inline)
            .field("func_name", bn.func_name)
            .field("subgraph_id", bn.subgraph_id)
            .field("placement", bn.placement)
            .field("profiled_ms", bn.profiled_ms)
            .field("share_pct", bn.share_pct)
            .field("est_roofline_ms", bn.est_roofline_ms)
            .end_object();
    }
    w.end_array();

    w.key("rewrites").begin_array();
    for (const RewriteProposalEntry &rw : rewrites) {
        w.begin_object(Layout::Inline)
            .field("operator_name", rw.operator_name)
            .string_array("target_funcs", rw.target_funcs)
            .field("predicted_ms", rw.predicted_ms)
            .field("evaluated_on_hw", rw.evaluated_on_hw)
            .field("measured_ms", rw.measured_ms)
            .field("accepted", rw.accepted)
            .field("status", rw.status)
            .end_object();
    }
    w.end_array();

    w.key("missed_tactics").begin_array();
    for (const MissedTacticEntry &mt : missed_tactics) {
        w.begin_object(Layout::Inline)
            .field("tactic_id", mt.tactic_id)
            .field("func_idx", mt.func_idx)
            .field("reason", mt.reason)
            .end_object();
    }
    w.end_array();

    w.key("surrogate_rounds").begin_array();
    for (const SurrogateRoundEntry &sr : surrogate_rounds) {
        w.begin_object(Layout::Inline)
            .field("round", sr.round)
            .field("num_observations", sr.num_observations)
            .field("predictions", sr.predictions)
            .field("gp_predictions", sr.gp_predictions)
            .end_object();
    }
    w.end_array();

    w.key("winner_funcs").begin_array();
    for (const WinnerFuncEntry &wf : winner_funcs) {
        w.begin_object(Layout::Inline)
            .field("func_name", wf.func_name)
            .field("subgraph_id", wf.subgraph_id)
            .field("placement", wf.placement)
            .field("compute_at", wf.compute_at)
            .field("store_at", wf.store_at)
            .field("memory_type", wf.memory_type)
            .field("tile_x", wf.tile_x)
            .field("tile_y", wf.tile_y)
            .field("unroll_factor", wf.unroll_factor)
            .field("fold_factor", wf.fold_factor)
            .field("async_producer", wf.async_producer)
            .field("never_partition_all", wf.never_partition_all)
            .field("gpu_max_registers", wf.gpu_max_registers)
            .field("shared_stage_in", wf.shared_stage_in)
            .field("stage_loads_in_registers", wf.stage_loads_in_registers)
            .string_array("clone_in_targets", wf.clone_in_targets)
            .field("specializations_count", wf.specializations_count)
            .field("prefetches_count", wf.prefetches_count)
            .field("compute_with", wf.compute_with);
        if (wf.est_occupancy >= 0.0) {
            w.field("est_occupancy", wf.est_occupancy)
                .field("est_efficiency", wf.est_efficiency)
                .field("est_arithmetic_intensity", wf.est_arithmetic_intensity)
                .field("est_reuse_factor", wf.est_reuse_factor)
                .field("est_register_pressure", wf.est_register_pressure);
        }
        w.field("reason", wf.reason)
            .end_object();
    }
    w.end_array();

    w.end_object();
    return w.str() + "\n";
}

void DecisionLog::save_to_json_file(const std::string &path) const {
    if (path.empty()) {
        return;
    }
    std::error_code ec;
    const std::filesystem::path fpath(path);
    if (fpath.has_parent_path()) {
        std::filesystem::create_directories(fpath.parent_path(), ec);
    }
    std::ofstream ofs(fpath, std::ios::binary | std::ios::trunc);
    user_assert(ofs.is_open()) << "ProfileGuided: failed to open report_out '" << path << "' for writing\n";
    const std::string payload = to_json();
    ofs.write(payload.data(), static_cast<std::streamsize>(payload.size()));
}

namespace {

// Gives a Func its own group: computed at root with default storage and a legal standalone loop
// nest on CPU (vectorized + parallel) or GPU (`.gpu_tile(...)` over blocks and threads).
void promote_to_root(FuncScheduleSpec &spec,
                     const FuncNode &node,
                     const Target &target,
                     const HardwareProfile &hw,
                     const GrammarConfig &gtune) {
    const int orig_idx = spec.func_index;
    const std::string orig_name = spec.func_name;
    spec = build_safe_root_func_spec(node, nullptr, target, hw, gtune);
    spec.func_index = orig_idx;
    if (!orig_name.empty()) {
        spec.func_name = orig_name;
    }
}

}  // namespace

double GroupingMeasurement::sum_group_ms() const {
    double total = 0.0;
    for (const GroupMeasurement &g : groups) {
        total += g.wall_ms;
    }
    return total;
}

double GroupingMeasurement::predicted_whole_ms() const {
    double total = sum_group_ms();
    for (const GroupMeasurement &g : groups) {
        total += alloc_ns_per_byte * static_cast<double>(g.intermediate_bytes) * 1e-6;
        if (g.intermediate_bytes > 0) {
            total += gpu_launch_ns * 1e-6;
        }
    }
    return total;
}

bool GroupingMeasurement::all_groups_succeeded() const {
    return std::all_of(groups.begin(), groups.end(),
                       [](const GroupMeasurement &g) { return g.succeeded; });
}

void run_time_experiment(const Pipeline &pipeline,
                         const FuncGraphInfo &dag,
                         const ScheduleTree &tree,
                         const Target &target,
                         const HardwareProfile &hw,
                         const Options &options,
                         int rounds,
                         const std::string &out_path) {
    bool ok = false;
    double best_ms = 0.0;
    double compile_sec = 0.0;
    std::string error;
    for (int r = 0; r < (std::max)(1, rounds); ++r) {
        const CandidateRunResult res = evaluate_candidate_in_process(
            pipeline, tree, dag, target, hw, options, /*collect_profile_counters=*/false);
        if (!res.succeeded) {
            error = res.error_message;
            continue;
        }
        const double ms = res.wall_time_ns * 1e-6;
        best_ms = ok ? (std::min)(best_ms, ms) : ms;
        compile_sec = ok ? (std::min)(compile_sec, res.compile_sec) : res.compile_sec;
        ok = true;
    }
    int64_t bytes = 0;
    int groups = 0;
    for (const Subgraph &g : partition_into_groups(dag, tree)) {
        ++groups;
        for (int s : g.root_cut_func_indices) {
            bytes += intermediate_sink_bytes(dag, tree, s);
        }
    }
    const double alloc_ms = intermediate_alloc_ns_per_byte(target) * static_cast<double>(bytes) * 1e-6;
    aslog(1) << "ProfileGuided [time]: " << (ok ? std::to_string(best_ms) + " ms" : "FAILED: " + error)
             << ", compile " << compile_sec << " s, " << groups << " groups, intermediates "
             << bytes / (1024 * 1024) << " MB (~" << alloc_ms << " ms to allocate)\n";
    std::ofstream ofs(out_path, std::ios::out | std::ios::trunc);
    user_assert(ofs.good()) << "ProfileGuided: cannot write experiment output '" << out_path << "'\n";
    ofs << "{\"ok\": " << (ok ? "true" : "false") << ", \"wall_ms\": " << best_ms
        << ", \"compile_sec\": " << compile_sec << ", \"groups\": " << groups
        << ", \"intermediate_bytes\": " << bytes << ", \"alloc_ms\": " << alloc_ms
        << ", \"error\": \"" << json_escape(error.substr(0, 300)) << "\"}\n";
}

GroupingMeasurement measure_grouping(const Pipeline &pipeline,
                                     const FuncGraphInfo &dag,
                                     const ScheduleTree &tree,
                                     const Target &target,
                                     const HardwareProfile &hw,
                                     const Options &options,
                                     const std::string &label,
                                     int rounds) {
    GroupingMeasurement m;
    m.label = label;
    m.alloc_ns_per_byte = intermediate_alloc_ns_per_byte(target);
    m.gpu_launch_ns = gpu_kernel_launch_ns(target);
    FuncGraphInfo gdag = dag;
    gdag.subgraphs = partition_into_groups(dag, tree);
    for (const Subgraph &g : gdag.subgraphs) {
        GroupMeasurement gm;
        for (int s : g.root_cut_func_indices) {
            gm.sinks.push_back(dag.nodes[s].name);
            gm.intermediate_bytes += intermediate_sink_bytes(dag, tree, s);
        }
        gm.num_funcs = static_cast<int>(g.func_indices.size());
        if (!can_isolate_subgraph(pipeline, gdag, tree, g.id, target, hw, options.tuning)) {
            gm.error = "not isolatable";
        }
        m.groups.push_back(std::move(gm));
    }

    // Keeps the fastest of `rounds` measurements; interleaving the whole pipeline with its groups
    // in every round keeps load from other processes from biasing whole against sum-of-groups.
    auto record = [](const CandidateRunResult &r, bool first, bool *ok, double *ms, double *compile,
                     std::string *error) {
        if (!r.succeeded) {
            if (first) {
                *error = r.error_message;
            }
            return;
        }
        const double t = r.wall_time_ns * 1e-6;
        *ms = *ok ? (std::min)(*ms, t) : t;
        *compile = *ok ? (std::min)(*compile, r.compile_sec) : r.compile_sec;
        *ok = true;
        error->clear();
    };
    for (int round = 0; round < (std::max)(1, rounds); ++round) {
        record(evaluate_candidate_in_process(pipeline, tree, dag, target, hw, options,
                                             /*collect_profile_counters=*/false),
               round == 0, &m.whole_succeeded, &m.whole_ms, &m.whole_compile_sec, &m.whole_error);
        for (size_t gi = 0; gi < gdag.subgraphs.size(); ++gi) {
            GroupMeasurement &gm = m.groups[gi];
            if (gm.error == "not isolatable") {
                continue;
            }
            record(evaluate_candidate_in_process(pipeline, tree, gdag, target, hw, options,
                                                 /*collect_profile_counters=*/false,
                                                 static_cast<int>(gi)),
                   round == 0, &gm.succeeded, &gm.wall_ms, &gm.compile_sec, &gm.error);
        }
    }
    return m;
}

void run_group_additivity_experiment(const Pipeline &pipeline,
                                     const FuncGraphInfo &dag,
                                     const ScheduleTree &tree,
                                     const Target &target,
                                     const HardwareProfile &hw,
                                     const Options &options,
                                     int num_variants,
                                     const std::string &out_path) {
    std::vector<std::pair<std::string, ScheduleTree>> groupings{{"base", tree}};
    if (num_variants > 0) {
        const std::vector<int> sink = group_sinks(dag, tree);
        std::set<std::string> hosts;
        for (const FuncScheduleSpec &spec : tree.funcs) {
            hosts.insert(spec.compute_at_func);
            hosts.insert(spec.store_at_func);
            for (const StagingSpec &vn : spec.stagings) {
                hosts.insert(vn.effective_anchor_func());
            }
        }
        std::vector<int> promotable;
        for (const FuncNode &node : dag.nodes) {
            const int i = node.topo_index;
            // A Func can leave its group only if none of its producers, looking through inlined
            // ones, is computed inside the group's loops (it could no longer be placed around it).
            std::function<bool(const FuncNode &)> producers_outside = [&](const FuncNode &n) {
                return std::all_of(n.producers.begin(), n.producers.end(), [&](const std::string &pname) {
                    const FuncNode *p = dag.find_node(pname);
                    if (p == nullptr || sink[p->topo_index] == p->topo_index) {
                        return true;
                    }
                    return sink[p->topo_index] == kInlinedIntoGroups && producers_outside(*p);
                });
            };
            if (sink[i] != i && producers_outside(node) && !node.is_extern && !node.is_wrapper &&
                !hosts.count(node.name) &&
                !node.stages.empty() && node.stages[0].is_pure &&
                tree.find_func(node.name) != nullptr) {
                promotable.push_back(i);
            }
        }
        std::mt19937_64 rng(options.seed);
        std::set<uint64_t> seen{tree.structural_hash()};
        for (int attempt = 0; attempt < num_variants * 4 &&
                              static_cast<int>(groupings.size()) <= num_variants &&
                              !promotable.empty();
             ++attempt) {
            ScheduleTree variant = tree;
            const int k = 1 + static_cast<int>(rng() % 3);
            std::string label = "promote";
            for (int j = 0; j < k; ++j) {
                const FuncNode &node = dag.nodes[promotable[rng() % promotable.size()]];
                promote_to_root(*variant.find_func(node.name), node, target, hw, options.tuning.grammar);
                label += ":" + node.name;
            }
            legalize_schedule(variant, dag, nullptr, target, hw, options.tuning);
            if (seen.insert(variant.structural_hash()).second) {
                groupings.emplace_back(label, std::move(variant));
            }
        }
    }

    std::ostringstream os;
    os << "{\n  \"target\": \"" << json_escape(target.to_string()) << "\",\n  \"groupings\": [\n";
    for (size_t gi = 0; gi < groupings.size(); ++gi) {
        const GroupingMeasurement m = measure_grouping(
            pipeline, dag, groupings[gi].second, target, hw, options, groupings[gi].first,
            options.experiment_rounds);
        aslog(1) << "ProfileGuided [G1]: " << m.label << " whole="
                 << (m.whole_succeeded ? std::to_string(m.whole_ms) + " ms" : "FAILED")
                 << ", sum(groups)="
                 << (m.all_groups_succeeded() ? std::to_string(m.sum_group_ms()) + " ms" : "FAILED")
                 << ", predicted=" << m.predicted_whole_ms() << " ms over " << m.groups.size()
                 << " groups\n";
        os << "    {\"label\": \"" << json_escape(m.label) << "\", \"whole_ok\": "
           << (m.whole_succeeded ? "true" : "false") << ", \"whole_ms\": " << m.whole_ms
           << ", \"whole_compile_sec\": " << m.whole_compile_sec
           << ", \"alloc_ns_per_byte\": " << m.alloc_ns_per_byte
           << ", \"gpu_launch_ns\": " << m.gpu_launch_ns
           << ", \"predicted_ms\": " << m.predicted_whole_ms()
           << ", \"whole_error\": \"" << json_escape(m.whole_error.substr(0, 200)) << "\""
           << ", \"groups\": [\n";
        for (size_t k = 0; k < m.groups.size(); ++k) {
            const GroupMeasurement &g = m.groups[k];
            os << "      {\"sinks\": [";
            for (size_t s = 0; s < g.sinks.size(); ++s) {
                os << (s ? ", " : "") << "\"" << json_escape(g.sinks[s]) << "\"";
            }
            os << "], \"num_funcs\": " << g.num_funcs << ", \"ok\": " << (g.succeeded ? "true" : "false")
               << ", \"wall_ms\": " << g.wall_ms << ", \"compile_sec\": " << g.compile_sec
               << ", \"intermediate_bytes\": " << g.intermediate_bytes
               << ", \"error\": \"" << json_escape(g.error.substr(0, 200)) << "\"}"
               << (k + 1 < m.groups.size() ? "," : "") << "\n";
        }
        os << "    ]}" << (gi + 1 < groupings.size() ? "," : "") << "\n";
    }
    os << "  ]\n}\n";
    std::ofstream ofs(out_path, std::ios::out | std::ios::trunc);
    user_assert(ofs.good()) << "ProfileGuided: cannot write experiment output '" << out_path << "'\n";
    ofs << os.str();
}

void save_pipeline_work_json(const PipelineWork &work, const std::string &path) {
    using Layout = JsonWriter::Layout;
    JsonWriter w;
    w.begin_object()
        .field("input_bytes", work.input_bytes)
        .field("output_bytes", work.output_bytes)
        .field("float_ops", work.float_ops)
        .field("int_ops", work.int_ops)
        .field("narrow_ops", work.narrow_ops)
        .field("transcendental_ops", work.transcendental_ops);
    w.key("stages").begin_array();
    for (const StageWork &s : work.stages) {
        w.begin_object(Layout::Inline)
            .field("func", s.func_name)
            .field("stage", s.stage_index)
            .field("points", s.points)
            .field("float_ops", s.ops_per_point.float_ops)
            .field("int_ops", s.ops_per_point.int_ops)
            .field("narrow_ops", s.ops_per_point.narrow_ops)
            .field("transcendental_ops", s.ops_per_point.transcendental_ops)
            .end_object();
    }
    w.end_array();
    w.key("gathers").begin_array();
    for (const GatherWork &g : work.gathers) {
        w.begin_object(Layout::Inline)
            .field("producer", g.producer)
            .field("consumer", g.consumer)
            .field("points_at_root", g.points_at_root)
            .field("points_if_recomputed", g.points_if_recomputed)
            .end_object();
    }
    w.end_array();
    w.end_object();

    std::ofstream os(path, std::ios::out | std::ios::trunc);
    user_assert(os.good()) << "ProfileGuided: cannot write work report '" << path << "'\n";
    os << w.str() << "\n";
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
