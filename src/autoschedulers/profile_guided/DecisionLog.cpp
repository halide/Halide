#include "DecisionLog.h"

#include "ASLog.h"
#include "JsonParser.h"
#include "Legality.h"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <locale>
#include <sstream>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

const char *placement_label(PlacementKind p) {
    switch (p) {
    case PlacementKind::ComputeInline:
        return "ComputeInline";
    case PlacementKind::ComputeRoot:
        return "ComputeRoot";
    case PlacementKind::ComputeAt:
        return "ComputeAt";
    case PlacementKind::StoreAtComputeAt:
        return "StoreAtComputeAt";
    }
    return "ComputeRoot";
}

const char *memory_label(MemoryType m) {
    switch (m) {
    case MemoryType::Auto:
        return "Auto";
    case MemoryType::Heap:
        return "Heap";
    case MemoryType::Stack:
        return "Stack";
    case MemoryType::Register:
        return "Register";
    case MemoryType::GPUShared:
        return "GPUShared";
    case MemoryType::GPUTexture:
        return "GPUTexture";
    case MemoryType::LockedCache:
        return "LockedCache";
    case MemoryType::VTCM:
        return "VTCM";
    case MemoryType::Tile:
        return "Tile";
    case MemoryType::GPUSharedAsync:
        return "GPUSharedAsync";
    }
    return "Auto";
}

void write_json_num_or_null(std::ostream &oss, double v) {
    if (std::isfinite(v)) {
        oss << format_json_double(v);
    } else {
        oss << "null";
    }
}

void write_json_str_array(std::ostream &oss, const std::vector<std::string> &items) {
    oss << "[";
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0) {
            oss << ", ";
        }
        oss << "\"" << json_escape(items[i]) << "\"";
    }
    oss << "]";
}

}  // namespace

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
            node.cut_reason,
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
        e.placement = placement_label(fs.placement);
        if (!fs.compute_at_func.empty() && !fs.compute_at_var.empty()) {
            e.compute_at = fs.compute_at_func + "." + fs.compute_at_var;
        }
        if (!fs.store_at_func.empty() && !fs.store_at_var.empty()) {
            e.store_at = fs.store_at_func + "." + fs.store_at_var;
        }
        e.memory_type = memory_label(fs.memory_type);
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
                e.shared_stage_in = std::string(memory_label(vn.memory_type)) + "@" +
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
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << "{\n"
        << "  \"schema_version\": 1,\n"
        << "  \"target\": \"" << json_escape(target) << "\",\n"
        << "  \"schedule_mode\": \"" << json_escape(schedule_mode) << "\",\n"
        << "  \"outcome_mode\": \"" << json_escape(outcome_mode) << "\",\n"
        << "  \"budget_sec\": ";
    write_json_num_or_null(oss, budget_sec);
    oss << ",\n  \"total_elapsed_sec\": ";
    write_json_num_or_null(oss, total_elapsed_sec);
    oss << ",\n  \"num_nodes\": " << num_nodes
        << ",\n  \"num_subgraphs\": " << num_subgraphs
        << ",\n  \"total_candidates_evaluated\": " << total_candidates_evaluated
        << ",\n  \"baseline_wall_ms\": ";
    write_json_num_or_null(oss, baseline_wall_ms);
    oss << ",\n  \"best_wall_ms\": ";
    write_json_num_or_null(oss, best_wall_ms);
    oss << ",\n  \"speedup_vs_baseline\": ";
    write_json_num_or_null(oss, speedup_vs_baseline);
    oss << ",\n  \"equivalence_verified\": " << (equivalence_verified ? "true" : "false")
        << ",\n  \"equivalence_note\": \"" << json_escape(equivalence_note) << "\",\n";

    oss << "  \"phases\": [";
    for (size_t i = 0; i < phases.size(); ++i) {
        const auto &p = phases[i];
        oss << (i == 0 ? "\n" : ",\n")
            << "    { \"phase\": \"" << json_escape(p.phase) << "\", \"duration_sec\": ";
        write_json_num_or_null(oss, p.duration_sec);
        oss << ", \"elapsed_sec\": ";
        write_json_num_or_null(oss, p.elapsed_sec);
        oss << ", \"remaining_sec\": ";
        write_json_num_or_null(oss, p.remaining_sec);
        oss << ", \"note\": \"" << json_escape(p.note) << "\" }";
    }
    oss << (phases.empty() ? "],\n" : "\n  ],\n");

    oss << "  \"cuts\": [";
    for (size_t i = 0; i < cuts.size(); ++i) {
        const auto &c = cuts[i];
        oss << (i == 0 ? "\n" : ",\n")
            << "    { \"func_name\": \"" << json_escape(c.func_name)
            << "\", \"subgraph_id\": " << c.subgraph_id
            << ", \"cut_reason\": \"" << json_escape(c.cut_reason)
            << "\", \"is_hard_cut\": " << (c.is_hard_cut ? "true" : "false")
            << ", \"pyramid_octave\": " << c.pyramid_octave
            << ", \"num_consumers\": " << c.num_consumers
            << ", \"estimated_root_bytes\": " << c.estimated_root_bytes << " }";
    }
    oss << (cuts.empty() ? "],\n" : "\n  ],\n");

    oss << "  \"subgraphs\": [";
    for (size_t i = 0; i < subgraphs.size(); ++i) {
        const auto &s = subgraphs[i];
        oss << (i == 0 ? "\n" : ",\n")
            << "    {\n"
            << "      \"subgraph_id\": " << s.subgraph_id << ",\n"
            << "      \"func_names\": ";
        write_json_str_array(oss, s.func_names);
        oss << ",\n      \"enumerated_count\": " << s.enumerated_count
            << ",\n      \"unique_count\": " << s.unique_count
            << ",\n      \"feasible_count\": " << s.feasible_count
            << ",\n      \"selected_count\": " << s.selected_count
            << ",\n      \"soft_fallback_used\": " << (s.soft_fallback_used ? "true" : "false")
            << ",\n      \"reject_histogram\": {";
        bool first_r = true;
        for (const auto &[rk, rv] : s.reject_histogram) {
            oss << (first_r ? " " : ", ") << "\"" << json_escape(rk) << "\": " << rv;
            first_r = false;
        }
        oss << (first_r ? "},\n" : " },\n")
            << "      \"selected_archetypes\": ";
        write_json_str_array(oss, s.selected_archetypes);
        oss << ",\n      \"winning_variant_idx\": " << s.winning_variant_idx
            << ",\n      \"winning_archetype\": \"" << json_escape(s.winning_archetype)
            << "\",\n      \"winning_score_ms\": ";
        write_json_num_or_null(oss, s.winning_score_ms);
        oss << ",\n      \"score_source\": \"" << json_escape(s.score_source) << "\"\n"
            << "    }";
    }
    oss << (subgraphs.empty() ? "],\n" : "\n  ],\n");

    oss << "  \"batches\": [";
    for (size_t i = 0; i < batches.size(); ++i) {
        const auto &b = batches[i];
        oss << (i == 0 ? "\n" : ",\n")
            << "    { \"stage\": \"" << json_escape(b.stage)
            << "\", \"requested\": " << b.requested
            << ", \"succeeded\": " << b.succeeded
            << ", \"timed_out\": " << b.timed_out
            << ", \"failed\": " << b.failed
            << ", \"budget_sec\": ";
        write_json_num_or_null(oss, b.budget_sec);
        oss << ", \"elapsed_sec\": ";
        write_json_num_or_null(oss, b.elapsed_sec);
        oss << ", \"best_wall_ms\": ";
        write_json_num_or_null(oss, b.best_wall_ms);
        oss << ", \"median_compile_sec\": ";
        write_json_num_or_null(oss, b.median_compile_sec);
        oss << ", \"first_error\": \"" << json_escape(b.first_error) << "\" }";
    }
    oss << (batches.empty() ? "],\n" : "\n  ],\n");

    oss << "  \"bottlenecks\": [";
    for (size_t i = 0; i < bottlenecks.size(); ++i) {
        const auto &bn = bottlenecks[i];
        oss << (i == 0 ? "\n" : ",\n")
            << "    { \"func_name\": \"" << json_escape(bn.func_name)
            << "\", \"subgraph_id\": " << bn.subgraph_id
            << ", \"placement\": \"" << json_escape(bn.placement)
            << "\", \"profiled_ms\": ";
        write_json_num_or_null(oss, bn.profiled_ms);
        oss << ", \"share_pct\": ";
        write_json_num_or_null(oss, bn.share_pct);
        oss << ", \"est_roofline_ms\": ";
        write_json_num_or_null(oss, bn.est_roofline_ms);
        oss << " }";
    }
    oss << (bottlenecks.empty() ? "],\n" : "\n  ],\n");

    oss << "  \"rewrites\": [";
    for (size_t i = 0; i < rewrites.size(); ++i) {
        const auto &rw = rewrites[i];
        oss << (i == 0 ? "\n" : ",\n")
            << "    { \"operator_name\": \"" << json_escape(rw.operator_name)
            << "\", \"target_funcs\": ";
        write_json_str_array(oss, rw.target_funcs);
        oss << ", \"predicted_ms\": ";
        write_json_num_or_null(oss, rw.predicted_ms);
        oss << ", \"evaluated_on_hw\": " << (rw.evaluated_on_hw ? "true" : "false")
            << ", \"measured_ms\": ";
        write_json_num_or_null(oss, rw.measured_ms);
        oss << ", \"accepted\": " << (rw.accepted ? "true" : "false")
            << ", \"status\": \"" << json_escape(rw.status) << "\" }";
    }
    oss << (rewrites.empty() ? "],\n" : "\n  ],\n");

    oss << "  \"winner_funcs\": [";
    for (size_t i = 0; i < winner_funcs.size(); ++i) {
        const auto &w = winner_funcs[i];
        oss << (i == 0 ? "\n" : ",\n")
            << "    { \"func_name\": \"" << json_escape(w.func_name)
            << "\", \"subgraph_id\": " << w.subgraph_id
            << ", \"placement\": \"" << json_escape(w.placement)
            << "\", \"compute_at\": \"" << json_escape(w.compute_at)
            << "\", \"store_at\": \"" << json_escape(w.store_at)
            << "\", \"memory_type\": \"" << json_escape(w.memory_type)
            << "\", \"tile_x\": " << w.tile_x
            << ", \"tile_y\": " << w.tile_y
            << ", \"unroll_factor\": " << w.unroll_factor
            << ", \"fold_factor\": " << w.fold_factor
            << ", \"async_producer\": " << (w.async_producer ? "true" : "false")
            << ", \"never_partition_all\": " << (w.never_partition_all ? "true" : "false")
            << ", \"gpu_max_registers\": " << w.gpu_max_registers
            << ", \"shared_stage_in\": \"" << json_escape(w.shared_stage_in)
            << "\", \"stage_loads_in_registers\": " << (w.stage_loads_in_registers ? "true" : "false")
            << ", \"clone_in_targets\": ";
        write_json_str_array(oss, w.clone_in_targets);
        oss << ", \"specializations_count\": " << w.specializations_count
            << ", \"prefetches_count\": " << w.prefetches_count
            << ", \"compute_with\": \"" << json_escape(w.compute_with) << "\""
            << ", \"reason\": \"" << json_escape(w.reason) << "\" }";
    }
    oss << (winner_funcs.empty() ? "]\n" : "\n  ]\n")
        << "}\n";
    return oss.str();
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
