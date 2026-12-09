#include "DecisionLog.h"

#include "ASLog.h"
#include "FuncQueries.h"
#include "JsonParser.h"
#include "Legality.h"
#include "ScheduleNames.h"

#include <filesystem>
#include <fstream>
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

void DecisionLog::record_winner_tree(const FuncGraphInfo &dag, const ScheduleTree &winner) {
    winner_funcs.clear();
    for (size_t i = 0; i < dag.nodes.size() && i < winner.funcs.size(); ++i) {
        const FuncNode &node = dag.nodes[i];
        const FuncScheduleSpec &fs = winner.funcs[i];
        if (node.is_wrapper && node.producers.empty() && fs.virtual_nodes.empty()) {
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
        e.gpu_max_registers = fs.gpu_max_registers;
        for (const VirtualStageSpec &vn : fs.virtual_nodes) {
            if (vn.kind == VirtualNodeKind::WrapEdge && e.shared_stage_in.empty()) {
                const std::string anchor_name = vn.effective_anchor_func();
                e.shared_stage_in = std::string(memory_type_name(vn.memory_type)) + "@" +
                                    anchor_name + "." + vn.compute_at_var +
                                    "(v" + std::to_string(vn.vec_lanes) + ")";
                e.stage_loads_in_registers = vn.stage_loads_in_registers;
            } else if (vn.kind == VirtualNodeKind::SplitCone) {
                const std::string anchor_name = vn.effective_anchor_func();
                const std::string cons_name = !vn.consumer_funcs.empty() ? vn.consumer_funcs[0] : "";
                e.clone_in_targets.push_back(cons_name + "->" + anchor_name + "." + vn.compute_at_var);
            }
        }
        e.specializations_count = static_cast<int>(fs.specializations.size());
        for (const StageScheduleSpec &st : fs.stages) {
            e.prefetches_count += static_cast<int>(st.prefetches.size());
        }
        if (!fs.compute_with_func.empty()) {
            e.compute_with = fs.compute_with_func + "." + fs.compute_with_var;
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
            .field("compute_with", wf.compute_with)
            .field("reason", wf.reason)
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

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
