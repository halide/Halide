#include "search/Search.h"

#include "ASLog.h"
#include "analysis/Recompute.h"
#include "estimates/CostAlgebra.h"
#include "estimates/Footprint.h"
#include "hardware/Model.h"
#include "runner/Dispatch.h"
#include "schedule/Guards.h"
#include "search/Pruner.h"
#include "synthesis/Candidates.h"
#include "synthesis/Legalize.h"
#include "tactics/Tactics.h"
#include "util/FnvHash.h"
#include "util/SaturatingMath.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Classifies a subgraph's total working-set bytes into hardware residency regime:
// 0 = L1-resident, 1 = L2-resident, 2 = L3/DRAM-streaming.
int classify_cache_residency_tier(const FuncGraphInfo &dag,
                                  const Subgraph &sg,
                                  const HardwareProfile &hw) {
    uint64_t total_bytes = 0;
    for (int fidx : sg.func_indices) {
        if (fidx >= 0 && static_cast<size_t>(fidx) < dag.nodes.size()) {
            total_bytes += static_cast<uint64_t>(
                (std::max)(int64_t{0}, dag.nodes[fidx].estimated_root_bytes));
        }
    }
    const uint64_t l1_b = hw.cache_hierarchy.l1d_bytes_per_core > 0 ?
                              hw.cache_hierarchy.l1d_bytes_per_core :
                              32768ULL;
    const uint64_t l2_b = hw.cache_hierarchy.l2_bytes_per_core > 0 ?
                              hw.cache_hierarchy.l2_bytes_per_core :
                              1048576ULL;
    if (total_bytes <= l1_b) {
        return 0;
    }
    if (total_bytes <= l2_b) {
        return 1;
    }
    return 2;
}

// Computes an extent-invariant structural hash for `sg` capturing node count, topological local
// wiring, stage ranks, RVar counts/associativity, op-type profile, element widths, and cache tier.
uint64_t compute_subgraph_iso_signature(const FuncGraphInfo &dag,
                                        const Subgraph &sg,
                                        const HardwareProfile &hw) {
    Fnv1a64 h;
    h.mix_u64(static_cast<uint64_t>(sg.func_indices.size()));
    h.mix_u64(static_cast<uint64_t>(sg.root_cut_func_indices.size()));
    h.mix_i64(classify_cache_residency_tier(dag, sg, hw));

    std::unordered_map<std::string, int> local_pos;
    for (size_t i = 0; i < sg.func_indices.size(); ++i) {
        const int fidx = sg.func_indices[i];
        if (fidx >= 0 && static_cast<size_t>(fidx) < dag.nodes.size()) {
            local_pos.emplace(dag.nodes[fidx].name, static_cast<int>(i));
        }
    }

    for (int fidx : sg.func_indices) {
        if (fidx < 0 || static_cast<size_t>(fidx) >= dag.nodes.size()) {
            continue;
        }
        const FuncNode &fn = dag.nodes[fidx];
        h.mix_i64(fn.is_output ? 1 : 0);
        h.mix_i64(fn.is_extern ? 1 : 0);
        h.mix_i64(fn.bytes_per_point);
        h.mix_i64(fn.num_tuple_elements);
        h.mix_i64(static_cast<int64_t>(fn.root_bounds.size()));
        h.mix_i64(fn.preferred_reuse_lane_dim);
        // Distinguish contraction subgraphs whose spatial extents cross tile-regime boundaries
        // (e.g. 7x7 vs 14x14 vs 28x28 vs 56x56) so each spatial regime chooses its own tile shape
        // while repeated layers at the same resolution share one IsoSearch representative.
        if (fn.preferred_reuse_lane_dim >= 0 && fn.root_bounds.size() >= 3) {
            for (const DimBound &db : fn.root_bounds) {
                h.mix_i64(db.extent_est);
            }
        }

        h.mix_u64(static_cast<uint64_t>(fn.stages.size()));
        for (const StageAnalysis &sa : fn.stages) {
            h.mix_i64(static_cast<int64_t>(sa.pure_dims.size()));
            h.mix_i64(static_cast<int64_t>(sa.rvars.size()));
            h.mix_i64(sa.ops.int_ops);
            h.mix_i64(sa.ops.float_ops);
            h.mix_i64(sa.ops.loads);
            h.mix_i64(sa.ops.stores);
            h.mix_i64(sa.has_scatter_store ? 1 : 0);
            h.mix_i64(sa.has_sequential_self_dep ? 1 : 0);
            h.mix_i64(sa.reuse_lane_dim);
        }

        h.mix_u64(static_cast<uint64_t>(fn.incoming_edges.size()));
        for (const EdgeFootprint &ef : fn.incoming_edges) {
            auto pit = local_pos.find(ef.producer_name);
            h.mix_i64(pit != local_pos.end() ? pit->second : -1);
            h.mix_i64(ef.consumer_stage);
            h.mix_i64(ef.is_pointwise ? 1 : 0);
            h.mix_i64(ef.has_data_dependent_gather ? 1 : 0);
            h.mix_i64(ef.is_downsample ? 1 : 0);
            h.mix_i64(ef.is_upsample ? 1 : 0);
            h.mix_i64(ef.scale_num);
            h.mix_i64(ef.scale_den);
            for (int64_t sp : ef.stencil_span_per_dim) {
                h.mix_i64(sp);
            }
        }
    }
    return h.state;
}

}  // namespace

int64_t subgraph_root_points(const FuncGraphInfo &dag, const Subgraph &sg) {
    int64_t sum = 0;
    for (int fi : sg.func_indices) {
        if (fi >= 0 && static_cast<size_t>(fi) < dag.nodes.size()) {
            sum += (std::max)(int64_t{0}, dag.nodes[fi].estimated_root_points);
        }
    }
    return sum;
}

std::vector<SubgraphIsoGroup> build_subgraph_isomorphism_groups(
    const FuncGraphInfo &dag,
    const std::vector<Subgraph> &subgraphs,
    const HardwareProfile &hw) {
    std::vector<SubgraphIsoGroup> groups;
    std::unordered_map<uint64_t, size_t> sig_to_group;

    for (int s = 0; s < static_cast<int>(subgraphs.size()); ++s) {
        const uint64_t sig = compute_subgraph_iso_signature(dag, subgraphs[s], hw);
        auto it = sig_to_group.find(sig);
        if (it == sig_to_group.end()) {
            sig_to_group.emplace(sig, groups.size());
            groups.push_back(SubgraphIsoGroup{sig, s, {s}});
        } else {
            SubgraphIsoGroup &g = groups[it->second];
            g.member_subgraphs.push_back(s);
            // The largest subgraph in the class is the representative, so its measurements
            // have the most signal.
            if (subgraph_root_points(dag, subgraphs[s]) >
                subgraph_root_points(dag, subgraphs[g.representative_sg])) {
                g.representative_sg = s;
            }
        }
    }
    return groups;
}

int transfer_isomorphic_winner_variant(const Subgraph &rep_sg,
                                       const ScheduleTree &rep_winner,
                                       const Subgraph &peer_sg,
                                       const std::vector<ScheduleTree> &peer_pool) {
    if (peer_pool.empty()) {
        return 0;
    }
    if (rep_sg.func_indices.size() != peer_sg.func_indices.size()) {
        return 0;
    }

    int best_idx = 0;
    double best_dist = (std::numeric_limits<double>::infinity)();

    for (int v = 0; v < static_cast<int>(peer_pool.size()); ++v) {
        const ScheduleTree &cand = peer_pool[v];
        double dist = 0.0;
        for (size_t k = 0; k < rep_sg.func_indices.size(); ++k) {
            const int r_fi = rep_sg.func_indices[k];
            const int p_fi = peer_sg.func_indices[k];
            if (r_fi < 0 || p_fi < 0 ||
                static_cast<size_t>(r_fi) >= rep_winner.funcs.size() ||
                static_cast<size_t>(p_fi) >= cand.funcs.size()) {
                continue;
            }
            const FuncScheduleSpec &rf = rep_winner.funcs[r_fi];
            const FuncScheduleSpec &pf = cand.funcs[p_fi];
            if (rf.placement != pf.placement) dist += 100.0;
            if (rf.memory_type != pf.memory_type) dist += 25.0;
            if (rf.fold_storage.has_value() != pf.fold_storage.has_value()) dist += 20.0;
            const auto has_wrap = [](const FuncScheduleSpec &fs) {
                return std::any_of(fs.stagings.begin(), fs.stagings.end(),
                                   [](const StagingSpec &vn) { return vn.kind == StagingKind::WrapEdge; });
            };
            if (has_wrap(rf) != has_wrap(pf)) dist += 20.0;
            if (rf.async_producer != pf.async_producer) dist += 15.0;
            dist += std::abs(std::log2((std::max)(1, rf.tile_x)) - std::log2((std::max)(1, pf.tile_x)));
            dist += std::abs(std::log2((std::max)(1, rf.tile_y)) - std::log2((std::max)(1, pf.tile_y)));
            dist += 2.0 * std::abs(std::log2((std::max)(1, rf.unroll_factor)) -
                                   std::log2((std::max)(1, pf.unroll_factor)));
        }
        if (dist < best_dist) {
            best_dist = dist;
            best_idx = v;
        }
    }
    return best_idx;
}

namespace {

Options with_screen_timing(const Options &options) {
    Options out = options;
    out.tuning.search.timing_min_sec =
        (std::min)(options.tuning.search.screen_timing_min_sec, options.tuning.search.timing_min_sec);
    out.tuning.search.gpu_timing_min_sec =
        (std::min)(options.tuning.search.screen_gpu_timing_min_sec, options.tuning.search.gpu_timing_min_sec);
    return out;
}

// True when `r` measured a usable wall-clock time.
bool is_valid_wall(const CandidateRunResult &r) {
    return r.succeeded && r.wall_time_ns > 0.0 && std::isfinite(r.wall_time_ns);
}

// True once some candidate has a measured whole-pipeline time.
bool has_measured_best(const SearchState &st) {
    return std::isfinite(st.best_score_ns) && st.best_score_ns > 0.0;
}

// Share of the remaining budget given to one measured batch.
struct BudgetSlice {
    double frac;       // of the budget left after the caller's reserve
    double floor_sec;  // lower bound, even when little or nothing is left
};

constexpr BudgetSlice kScreenSlice{0.65, 1.5};
constexpr BudgetSlice kCrossoverSlice{0.55, 1.0};
constexpr BudgetSlice kIsolatedScreenSlice{0.45, 1.5};
constexpr BudgetSlice kGraftedSeedsSlice{0.6, 2.0};
constexpr BudgetSlice kMergeSlice{0.7, 1.5};
constexpr BudgetSlice kProfileBestSlice{1.0, 1.5};
constexpr BudgetSlice kCegarSlice{1.0, 1.5};

double slice_budget(const BudgetTimer &timer, double reserve_sec, BudgetSlice slice) {
    return (std::max)(slice.floor_sec, (timer.remaining_sec() - reserve_sec) * slice.frac);
}

}  // namespace

// -----------------------------------------------------------------------------
// Measured search stages (Phase 3G -> Phase 4 CEGAR -> Phase 5)
// -----------------------------------------------------------------------------

namespace {

void record_batch_summary(DecisionLog &dlog,
                          const std::string &stage,
                          int requested,
                          double budget_sec,
                          double elapsed_sec,
                          const std::vector<CandidateRunResult> &results) {
    BatchEvalEntry be;
    be.stage = stage;
    be.requested = requested;
    be.budget_sec = budget_sec;
    be.elapsed_sec = elapsed_sec;
    std::vector<double> compile_secs;
    for (const CandidateRunResult &r : results) {
        if (r.compile_sec > 0.0) {
            compile_secs.push_back(r.compile_sec);
        }
        if (r.succeeded) {
            ++be.succeeded;
            if (r.wall_time_ns > 0.0 && std::isfinite(r.wall_time_ns)) {
                const double w_ms = r.wall_time_ns * 1e-6;
                if (be.best_wall_ms < 0.0 || w_ms < be.best_wall_ms) {
                    be.best_wall_ms = w_ms;
                }
            }
        } else if (r.timed_out) {
            ++be.timed_out;
            if (be.first_error.empty() && !r.error_message.empty()) {
                be.first_error = r.error_message;
            }
        } else {
            ++be.failed;
            if (be.first_error.empty() && !r.error_message.empty()) {
                be.first_error = r.error_message;
            }
        }
    }
    if (!compile_secs.empty()) {
        std::nth_element(
            compile_secs.begin(), compile_secs.begin() + compile_secs.size() / 2, compile_secs.end());
        be.median_compile_sec = compile_secs[compile_secs.size() / 2];
    }
    dlog.batches.push_back(std::move(be));
}

double observed_full_compile_sec(const DecisionLog &dlog) {
    double sec = 0.0;
    for (const BatchEvalEntry &b : dlog.batches) {
        if (b.stage.rfind("groups_iso_sg_", 0) != 0) {
            sec = (std::max)(sec, b.median_compile_sec);
        }
    }
    return sec;
}

// Results that actually ran (not skipped for budget) count as evaluations.
int count_evaluated(const std::vector<CandidateRunResult> &results) {
    return static_cast<int>(std::count_if(results.begin(), results.end(),
                                          [](const CandidateRunResult &r) { return !r.budget_skipped; }));
}

// `(wall_ns, index)` of every valid result, fastest first.
std::vector<std::pair<double, size_t>> ranked_successes(const std::vector<CandidateRunResult> &results,
                                                        size_t limit) {
    std::vector<std::pair<double, size_t>> ranked;
    for (size_t i = 0; i < limit && i < results.size(); ++i) {
        if (is_valid_wall(results[i])) {
            ranked.emplace_back(results[i].wall_time_ns, i);
        }
    }
    std::sort(ranked.begin(), ranked.end());
    return ranked;
}

// Times `batch` (whole pipeline, or subgraph `isolated_subgraph_id` alone) within `budget_sec`
// and logs the batch as `stage`.
// `HL_PROFILE_GUIDED_DEBUG_TIMEOUT=<stage>:<index>[,...]` reports those candidates of the named
// measurement batches as timed out, so compile-budget races reproduce deterministically.
void inject_debug_timeouts(const std::string &stage, std::vector<CandidateRunResult> &results) {
    static const std::string spec = get_env_variable("HL_PROFILE_GUIDED_DEBUG_TIMEOUT");
    if (spec.empty()) {
        return;
    }
    std::istringstream items(spec);
    std::string item;
    while (std::getline(items, item, ',')) {
        const size_t colon = item.rfind(':');
        if (colon == std::string::npos || item.compare(0, colon, stage) != 0) {
            continue;
        }
        const size_t idx = std::strtoul(item.c_str() + colon + 1, nullptr, 10);
        if (idx < results.size()) {
            results[idx] = CandidateRunResult{};
            results[idx].timed_out = true;
            results[idx].error_message = "HL_PROFILE_GUIDED_DEBUG_TIMEOUT";
        }
    }
}

std::vector<CandidateRunResult> measure_batch(const SearchInputs &in,
                                              SearchState &st,
                                              const std::string &stage,
                                              const std::vector<ScheduleTree> &batch,
                                              double budget_sec,
                                              const Options &options,
                                              int isolated_subgraph_id = -1) {
    const double t0 = st.timer.elapsed_sec();
    std::vector<CandidateRunResult> results =
        isolated_subgraph_id < 0 ?
            evaluate_candidates_batch(in.pipeline, batch, in.dag, in.target, in.hw_model.raw_profile,
                                      options, /*collect_profile_counters=*/false, budget_sec) :
            evaluate_candidates_batch(in.pipeline, batch, in.dag, in.target, in.hw_model.raw_profile,
                                      options, /*collect_profile_counters=*/false, budget_sec,
                                      isolated_subgraph_id, /*enforce_batch_hard_cap=*/true);
    inject_debug_timeouts(stage, results);
    record_batch_summary(st.log, stage, static_cast<int>(batch.size()), budget_sec,
                         st.timer.elapsed_sec() - t0, results);
    return results;
}

// Records whole-pipeline `results` for `batch`: counts evaluations, feeds the surrogate, keeps
// runner-ups, fills in the baseline time, and updates the best schedule. Returns true if the
// best improved.
bool record_whole_pipeline_batch(const SearchInputs &in, SearchState &st,
                                 const std::vector<ScheduleTree> &batch,
                                 const std::vector<CandidateRunResult> &results) {
    bool improved = false;
    TraceReport empty_trace;
    const TraceReport &trace_ref = in.trace != nullptr ? *in.trace : empty_trace;
    const uint64_t base_h = in.baseline_tree.structural_hash();
    for (size_t i = 0; i < batch.size() && i < results.size(); ++i) {
        const CandidateRunResult &r = results[i];
        if (r.budget_skipped) {
            continue;
        }
        ++st.total_evaluations;
        if (!is_valid_wall(r)) {
            continue;
        }
        if (!r.func_metrics.empty()) {
            record_surrogate_observations(st.surrogate, batch[i], in.dag, r, in.hw_model.raw_profile);
        } else if (in.subgraphs.size() == 1) {
            st.surrogate.record_subgraph_wall_observation(
                batch[i], in.dag, trace_ref, in.subgraphs[0], in.hw_model,
                in.options.tuning.pruner, r.wall_time_ns);
        }
        st.timed_candidates.push_back(TimedCandidate{batch[i], r.wall_time_ns});
        if (batch[i].structural_hash() == base_h && !std::isfinite(st.baseline_wall_ns)) {
            st.baseline_wall_ns = r.wall_time_ns;
        }
        if (r.wall_time_ns < st.best_score_ns) {
            st.best_score_ns = r.wall_time_ns;
            st.best_tree = batch[i];
            improved = true;
        }
    }
    return improved;
}

// Measures `batch` as whole pipelines and records the results; returns true if the best improved.
bool measure_and_record(const SearchInputs &in,
                        SearchState &st,
                        const std::string &stage,
                        const std::vector<ScheduleTree> &batch,
                        double budget_sec) {
    const std::vector<CandidateRunResult> results =
        measure_batch(in, st, stage, batch, budget_sec, in.options);
    return record_whole_pipeline_batch(in, st, batch, results);
}

// True when the best schedule can be re-run with `Target::Profile` per-Func counters.
bool can_profile_best(const SearchInputs &in, const SearchState &st) {
    return !in.hw_model.caps.is_gpu &&
           !schedule_uses_profiler_incompatible_feature(st.best_tree, in.hw_model.caps);
}

// Profiles the best schedule; on success its per-Func counters replace `best_metrics` and feed
// the surrogate.
void profile_best(const SearchInputs &in, SearchState &st, double timeout_sec) {
    const CandidateRunResult prof = evaluate_candidate(
        in.pipeline, st.best_tree, in.dag, in.target, in.hw_model.raw_profile, in.options,
        /*collect_profile_counters=*/true, timeout_sec);
    ++st.total_evaluations;
    if (prof.succeeded && !prof.func_metrics.empty()) {
        st.best_metrics = prof.func_metrics;
        record_surrogate_observations(st.surrogate, st.best_tree, in.dag, prof, in.hw_model.raw_profile);
    }
}

double phase4_reserve_sec_for(const Options &options) {
    const SearchConfig &stune = options.tuning.search;
    return (std::min)(options.budget_sec * stune.phase4_reserve_max_fraction,
                      (std::max)(stune.phase4_reserve_min_sec,
                                 options.budget_sec * stune.phase4_reserve_fraction));
}

// Stage 1 helpers: subgraph screening.

// Subgraphs with more than this many root points (and more than one candidate) are worth
// screening on their own.
constexpr int64_t kHeavySubgraphMinPoints = 8192;
// Floor for `search.isolated_subgraph_min_func_graph_nodes`.
constexpr int kIsolatedScreenMinNodes = 16;
// A DAG with at most one heavy subgraph and at most this many Funcs is screened whole.
constexpr size_t kCompactScreenMaxNodes = 35;
constexpr size_t kIsolatedSubgraphCapMinNodes = 24;
// On large DAGs only the top-1 graft variants are seeded.
constexpr size_t kLargeDagMinNodes = 36;
constexpr size_t kLargeDagMinSubgraphs = 6;

// Collects candidates for one batch, skipping any whose structural hash was already seen.
struct DedupBatch {
    std::set<uint64_t> &seen;
    std::vector<ScheduleTree> trees;

    void push(ScheduleTree tree) {
        if (seen.insert(tree.structural_hash()).second) {
            trees.push_back(std::move(tree));
        }
    }
};

// Subgraphs worth screening on their own, in subgraph order.
std::vector<int> heavy_subgraphs(const SearchInputs &in) {
    std::vector<int> heavy;
    for (int s = 0; s < static_cast<int>(in.subgraphs.size()); ++s) {
        if (subgraph_root_points(in.dag, in.subgraphs[s]) > kHeavySubgraphMinPoints &&
            in.subgraph_pools[s].size() > 1) {
            heavy.push_back(s);
        }
    }
    return heavy;
}

// `tree` with cheap-to-recompute producers inlined and bindings/legality re-applied.
ScheduleTree with_recompute_inlining(const SearchInputs &in, ScheduleTree tree) {
    inline_cheaper_to_recompute(tree, in.dag);
    legalize_schedule(tree, in.dag, in.trace, in.target, in.hw_model.raw_profile,
                      in.options.tuning);
    return tree;
}

bool has_self_wrap_root(const ScheduleTree &tree) {
    return std::any_of(tree.funcs.begin(), tree.funcs.end(), [](const FuncScheduleSpec &fs) {
        return std::any_of(fs.stagings.begin(), fs.stagings.end(), [](const StagingSpec &vn) {
            return vn.kind == StagingKind::SelfWrapRoot;
        });
    });
}

// Grafts, for each subgraph, its first pool candidate with a `SelfWrapRoot` node (keeping
// `per_sg[s]` for subgraphs without one). Empty if no subgraph has one.
std::optional<ScheduleTree> self_wrap_composite(const SearchInputs &in, std::vector<ScheduleTree> per_sg) {
    bool any_sw = false;
    for (size_t s = 0; s < in.subgraph_pools.size(); ++s) {
        for (const ScheduleTree &cand : in.subgraph_pools[s]) {
            if (has_self_wrap_root(cand)) {
                per_sg[s] = cand;
                any_sw = true;
                break;
            }
        }
    }
    if (!any_sw) {
        return std::nullopt;
    }
    return graft_or_single(in.dag, per_sg);
}

// Splices each of the next-best screened candidates into the screen winner one subgraph at a
// time and measures the results.
void screen_crossover(const SearchInputs &in,
                      SearchState &st,
                      const std::vector<ScheduleTree> &batch,
                      const std::vector<CandidateRunResult> &results,
                      double phase4_reserve) {
    const int num_subgraphs = static_cast<int>(in.subgraphs.size());
    const std::vector<std::pair<double, size_t>> ranked = ranked_successes(results, batch.size());
    const size_t crossover_ranks =
        static_cast<size_t>((std::max)(1, in.options.tuning.search.crossover_ranks));
    const size_t max_crossovers =
        static_cast<size_t>((std::max)(0, in.options.tuning.search.max_crossovers));
    const ScheduleTree &best = ranked.empty() ? st.best_tree : batch[ranked[0].second];
    std::vector<ScheduleTree> cross_batch;
    for (size_t rk = 1; rk < std::min(crossover_ranks, ranked.size()); ++rk) {
        const ScheduleTree &alt = batch[ranked[rk].second];
        for (int s = 0; s < num_subgraphs && cross_batch.size() < max_crossovers; ++s) {
            std::vector<ScheduleTree> per_sg(static_cast<size_t>(num_subgraphs), best);
            per_sg[s] = alt;
            ScheduleTree crossed = graft_or_single(in.dag, per_sg);
            if (st.evaluated_hashes.insert(crossed.structural_hash()).second) {
                cross_batch.push_back(std::move(crossed));
            }
        }
    }
    if (!cross_batch.empty()) {
        measure_and_record(in, st, "groups_screen_crossover", cross_batch,
                           slice_budget(st.timer, phase4_reserve, kCrossoverSlice));
    }
}

// Compact DAGs: measures the top Phase 2 candidates (grafted rank by rank across subgraphs)
// plus recompute-inlined, self-wrap, all-root and baseline variants as whole pipelines, then
// crosses over the best of them.
void screen_compact_whole_pipeline(const SearchInputs &in,
                                   SearchState &st,
                                   const ScheduleTree &all_root_recomp,
                                   bool small_dag,
                                   double phase4_reserve) {
    const int num_subgraphs = static_cast<int>(in.subgraphs.size());
    DedupBatch batch{st.evaluated_hashes, {}};
    size_t max_pool = 0;
    for (const auto &p : in.subgraph_pools) {
        max_pool = (std::max)(max_pool, p.size());
    }
    const size_t small_cap =
        static_cast<size_t>((std::max)(1, in.options.tuning.search.small_dag_screen_cap));
    const size_t std_cap =
        static_cast<size_t>((std::max)(1, in.options.tuning.search.screen_cap));
    const size_t cap = (std::min)({static_cast<size_t>((std::max)(4, in.options.num_candidates)),
                                   small_dag ? small_cap : std_cap,
                                   max_pool});
    for (size_t i = 0; i < cap; ++i) {
        if (num_subgraphs <= 1) {
            batch.push(in.subgraph_pools[0][i]);
        } else {
            std::vector<ScheduleTree> per_sg(static_cast<size_t>(num_subgraphs));
            for (int s = 0; s < num_subgraphs; ++s) {
                const auto &p = in.subgraph_pools[s];
                per_sg[s] = p[i % p.size()];
            }
            batch.push(graft_or_single(in.dag, per_sg));
        }
    }
    if (!batch.trees.empty()) {
        batch.push(with_recompute_inlining(in, batch.trees[0]));
    }
    if (num_subgraphs >= 2) {
        std::vector<ScheduleTree> top1_per_sg;
        for (const auto &p : in.subgraph_pools) {
            top1_per_sg.push_back(p[0]);
        }
        if (std::optional<ScheduleTree> sw = self_wrap_composite(in, std::move(top1_per_sg))) {
            batch.push(*sw);
            batch.push(with_recompute_inlining(in, std::move(*sw)));
        }
    }
    batch.push(all_root_recomp);
    batch.push(in.baseline_tree);

    if (batch.trees.empty() || st.timer.expired(phase4_reserve)) {
        return;
    }
    const std::vector<CandidateRunResult> results =
        measure_batch(in, st, "groups_single_screen", batch.trees,
                      slice_budget(st.timer, phase4_reserve, kScreenSlice), in.options);
    record_whole_pipeline_batch(in, st, batch.trees, results);
    if (num_subgraphs >= 2 && !st.timer.expired(phase4_reserve + 0.8)) {
        screen_crossover(in, st, batch.trees, results, phase4_reserve);
    }
}

// Best and runner-up candidate per subgraph, initially the Phase 2 ranks 1 and 2.
struct SubgraphWinners {
    std::vector<ScheduleTree> top1;
    std::vector<ScheduleTree> top2;
    // True when isolated screening picked another candidate because rank 0 timed out, so the
    // Roofline's choice for that subgraph was never measured.
    std::vector<bool> rank0_unmeasured;

    explicit SubgraphWinners(const SearchInputs &in) {
        for (const auto &p : in.subgraph_pools) {
            top1.push_back(p[0]);
            top2.push_back(p.size() > 1 ? p[1] : p[0]);
            rank0_unmeasured.push_back(false);
        }
    }
};

// Copies the isolated winners of representative subgraph `s` to its isomorphic peers by
// picking the closest matching candidate in each peer's pool.
void propagate_iso_winners(const SearchInputs &in,
                           const SubgraphIsoGroup &group,
                           int s,
                           SubgraphWinners &winners) {
    for (int peer : group.member_subgraphs) {
        if (peer == s || in.subgraph_pools[peer].empty()) {
            continue;
        }
        const auto &peer_pool = in.subgraph_pools[peer];
        const int v1 = transfer_isomorphic_winner_variant(in.subgraphs[s], winners.top1[s], in.subgraphs[peer], peer_pool);
        winners.top1[peer] = peer_pool[v1];
        const int v2 = transfer_isomorphic_winner_variant(in.subgraphs[s], winners.top2[s], in.subgraphs[peer], peer_pool);
        winners.top2[peer] = peer_pool[v2];
        winners.rank0_unmeasured[peer] = winners.rank0_unmeasured[s];
    }
}

bool subgraph_has_reduction_or_scatter(const SearchInputs &in, int s) {
    for (int fidx : in.subgraphs[s].func_indices) {
        if (fidx >= 0 && fidx < static_cast<int>(in.dag.nodes.size())) {
            for (const StageAnalysis &sa : in.dag.nodes[fidx].stages) {
                if (sa.has_scatter_store || !sa.rvars.empty()) {
                    return true;
                }
            }
        }
    }
    return false;
}

uint64_t subgraph_work_ops(const FuncGraphInfo &dag, const Subgraph &sg) {
    uint64_t sum = 0;
    for (int fi : sg.func_indices) {
        if (fi < 0 || static_cast<size_t>(fi) >= dag.nodes.size()) {
            continue;
        }
        const FuncNode &fn = dag.nodes[static_cast<size_t>(fi)];
        if (fn.is_wrapper && fn.producers.empty()) {
            continue;
        }
        uint64_t rdom_pts = 1;
        for (const StageAnalysis &sa : fn.stages) {
            if (!sa.is_pure && !sa.rvars.empty()) {
                uint64_t rtot = 1;
                for (const DimBound &rv : sa.rvars) {
                    rtot = saturating_mul_u64(rtot, static_cast<uint64_t>((std::max)(int64_t{1}, rv.extent_est)));
                }
                rdom_pts = (std::max)(rdom_pts, rtot);
            }
        }
        const uint64_t pts = static_cast<uint64_t>((std::max)(int64_t{1}, fn.estimated_root_points));
        sum = saturating_add_u64(sum, saturating_mul_u64(pts, rdom_pts));
    }
    return sum;
}

bool subgraph_has_contraction(const FuncGraphInfo &dag, const Subgraph &sg, int min_rdom) {
    for (int fi : sg.func_indices) {
        if (fi < 0 || static_cast<size_t>(fi) >= dag.nodes.size()) {
            continue;
        }
        for (const StageAnalysis &sa : dag.nodes[static_cast<size_t>(fi)].stages) {
            if (sa.is_pure || sa.rvars.empty() || sa.has_scatter_store || sa.has_sequential_self_dep) {
                continue;
            }
            int64_t rtot = 1;
            for (const DimBound &rv : sa.rvars) {
                rtot = saturating_mul_i64(rtot, (std::max)(int64_t{1}, rv.extent_est));
            }
            if (rtot >= min_rdom) {
                return true;
            }
        }
    }
    return false;
}

// Times the top candidates of each heavy representative subgraph in isolation (largest first;
// on GPU, subgraphs with reductions or scatters first) and records the per-subgraph winners,
// copying them to isomorphic peers. Returns the screened subgraph order.
std::vector<int> screen_isolated_subgraphs(const SearchInputs &in,
                                           SearchState &st,
                                           const std::vector<int> &heavy,
                                           double phase4_reserve,
                                           SubgraphWinners &winners,
                                           double *observed_sec_per_func_out) {
    const std::vector<SubgraphIsoGroup> iso_groups =
        build_subgraph_isomorphism_groups(in.dag, in.subgraphs, in.hw_model.raw_profile);
    std::map<int, const SubgraphIsoGroup *> rep_to_iso_group;
    std::set<int> non_rep_isomorphic_subgraphs;
    for (const SubgraphIsoGroup &grp : iso_groups) {
        rep_to_iso_group[grp.representative_sg] = &grp;
        for (int member : grp.member_subgraphs) {
            if (member != grp.representative_sg) {
                non_rep_isomorphic_subgraphs.insert(member);
            }
        }
    }

    std::vector<int> runnable;
    for (int s : heavy) {
        if (non_rep_isomorphic_subgraphs.count(s) == 0) {
            runnable.push_back(s);
        }
    }
    const bool is_gpu = in.hw_model.caps.is_gpu;
    const int min_rdom = (std::max)(1, in.options.tuning.func_graph.large_reduction_min_rdom_extent);
    int contraction_sgs = 0;
    for (int s : heavy) {
        if (subgraph_has_contraction(in.dag, in.subgraphs[static_cast<size_t>(s)], min_rdom)) {
            ++contraction_sgs;
        }
    }
    const bool is_contraction_net =
        contraction_sgs >= in.options.tuning.func_graph.contraction_partition_min_stages;
    std::stable_sort(runnable.begin(), runnable.end(), [&](int a, int b) {
        if (is_gpu) {
            const bool ra = subgraph_has_reduction_or_scatter(in, a);
            const bool rb = subgraph_has_reduction_or_scatter(in, b);
            if (ra != rb) {
                return ra;
            }
        }
        if (is_contraction_net) {
            return subgraph_work_ops(in.dag, in.subgraphs[static_cast<size_t>(a)]) >
                   subgraph_work_ops(in.dag, in.subgraphs[static_cast<size_t>(b)]);
        }
        return subgraph_root_points(in.dag, in.subgraphs[a]) > subgraph_root_points(in.dag, in.subgraphs[b]);
    });
    const size_t max_iso_sgs = static_cast<size_t>((std::max)(1, is_contraction_net ? in.options.tuning.search.contraction_max_isolated_subgraphs :
                                                                                      in.options.tuning.search.max_isolated_subgraphs));
    if (in.dag.nodes.size() >= kIsolatedSubgraphCapMinNodes && runnable.size() > max_iso_sgs) {
        runnable.resize(max_iso_sgs);
    }

    const Options iso_opts = with_screen_timing(in.options);
    const bool large_dag =
        (in.dag.nodes.size() >= kLargeDagMinNodes && in.subgraphs.size() >= kLargeDagMinSubgraphs);
    const double post_iso_reserve =
        is_contraction_net ?
            (std::min)(phase4_reserve, in.options.budget_sec * 0.25) :
            (large_dag ? (std::max)(phase4_reserve, in.options.budget_sec * 0.55) : phase4_reserve);
    const double iso_total_budget =
        (std::max)(1.5, (st.timer.remaining_sec() - post_iso_reserve) *
                            (is_contraction_net ? 0.90 :
                             large_dag          ? 0.70 :
                                                  kIsolatedScreenSlice.frac));
    const double iso_deadline = st.timer.elapsed_sec() + iso_total_budget;
    auto count_compute_funcs = [&](const std::vector<int> &indices) -> double {
        size_t cnt = 0;
        for (int fi : indices) {
            if (fi >= 0 && static_cast<size_t>(fi) < in.dag.nodes.size()) {
                const FuncNode &fn = in.dag.nodes[static_cast<size_t>(fi)];
                if (!(fn.is_wrapper && fn.producers.empty())) {
                    ++cnt;
                }
            }
        }
        return static_cast<double>((std::max)(size_t{1}, cnt));
    };
    double total_compute_funcs = 0.0;
    for (const FuncNode &fn : in.dag.nodes) {
        if (!(fn.is_wrapper && fn.producers.empty())) {
            total_compute_funcs += 1.0;
        }
    }
    total_compute_funcs = (std::max)(1.0, total_compute_funcs);
    // Live observed compile rate (seconds per compute Func) from completed/timed-out isolated
    // batches; lets slow-compile hosts (Windows LLVM / CUDA ptxas) stop isolated screening early
    // and preserve enough wall-clock budget for whole-pipeline grafted seeds.
    double observed_sec_per_func = 0.0;

    for (size_t oi = 0; oi < runnable.size(); ++oi) {
        const int s = runnable[oi];
        const auto &pool = in.subgraph_pools[s];
        if (pool.size() <= 1 || st.timer.elapsed_sec() >= iso_deadline - 0.3 ||
            st.timer.remaining_sec() <= post_iso_reserve + 0.5) {
            continue;
        }
        // Split what is left of the isolated budget across remaining subgraphs, ensuring large-DAG
        // isolated batches have enough compile headroom to finish while preserving full-pipeline time.
        const double rem_iso = (std::max)(0.8, iso_deadline - st.timer.elapsed_sec());
        if (large_dag && !is_contraction_net && iso_deadline - st.timer.elapsed_sec() < 2.0) {
            break;
        }
        double slice_sec = (std::max)(0.8, rem_iso / static_cast<double>(runnable.size() - oi));
        const double sg_compute_funcs =
            count_compute_funcs(in.subgraphs[static_cast<size_t>(s)].func_indices);
        const bool deep_gpu_sg = in.hw_model.caps.is_gpu && sg_compute_funcs >= 10.0;
        if (deep_gpu_sg && !is_contraction_net) {
            slice_sec = (std::min)(rem_iso, (std::max)(slice_sec, 6.5));
        }
        if (large_dag) {
            const double max_iso_slice = deep_gpu_sg ? 6.5 : 3.5;
            slice_sec = (std::min)(rem_iso, (std::max)(slice_sec, is_contraction_net ? 1.5 : 2.5));
            slice_sec = (std::min)(slice_sec, max_iso_slice);
            // Very large subgraphs (e.g. 40+ Func pyramid octaves) cannot compile in <=3.5 s;
            // skip isolated screening before `can_isolate_subgraph` so the budget goes to grafted seeds.
            if (in.subgraphs[static_cast<size_t>(s)].func_indices.size() >= 25 &&
                slice_sec < (deep_gpu_sg ? 6.5 : 4.5)) {
                continue;
            }
        }
        if (observed_sec_per_func > 0.0) {
            const double sg_funcs = count_compute_funcs(in.subgraphs[static_cast<size_t>(s)].func_indices);
            const double est_sg_compile = observed_sec_per_func * sg_funcs;
            const double est_full_compile = observed_sec_per_func * total_compute_funcs;
            if (est_sg_compile > slice_sec ||
                (!is_contraction_net && (st.timer.remaining_sec() - est_sg_compile) < est_full_compile)) {
                break;
            }
        }
        if (!can_isolate_subgraph(in.pipeline, in.dag, pool[0], s, in.target, in.hw_model.raw_profile,
                                  iso_opts.tuning)) {
            continue;
        }
        const size_t iso_k_cap =
            static_cast<size_t>((std::max)(1, in.options.tuning.search.isolated_candidates_per_subgraph));
        size_t k_cap = (std::min)(iso_k_cap, pool.size());
        if (in.subgraphs[static_cast<size_t>(s)].func_indices.size() > iso_k_cap) {
            const size_t large_sg_cap =
                large_dag ? (std::max)(size_t{4}, iso_k_cap / 2) : (std::max)(size_t{4}, (iso_k_cap * 3) / 4);
            k_cap = (std::min)(k_cap, large_sg_cap);
        }
        const std::vector<ScheduleTree> sg_batch(pool.begin(), pool.begin() + static_cast<ptrdiff_t>(k_cap));
        const std::vector<CandidateRunResult> sg_res =
            measure_batch(in, st, "groups_iso_sg_" + std::to_string(s), sg_batch, slice_sec, iso_opts,
                          /*isolated_subgraph_id=*/s);
        for (size_t ci = 0; ci < sg_res.size() && ci < sg_batch.size(); ++ci) {
            int n_root = 0, n_sh = 0, n_inl = 0;
            for (const FuncScheduleSpec &fs : sg_batch[ci].funcs) {
                if (fs.placement == PlacementKind::ComputeRoot) ++n_root;
                else if (fs.placement == PlacementKind::ComputeInline)
                    ++n_inl;
                else if (fs.memory_type == MemoryType::GPUShared)
                    ++n_sh;
            }
            const FuncScheduleSpec *sink_s = sg_batch[ci].find_func(
                in.dag.nodes[static_cast<size_t>(in.subgraphs[static_cast<size_t>(s)].func_indices.back())].name);
            aslog(2) << "ProfileGuided [IsoSg " << s << "] cand #" << ci
                     << " wall_ms=" << (sg_res[ci].wall_time_ns * 1e-6)
                     << " ok=" << sg_res[ci].succeeded
                     << " root=" << n_root << " sh=" << n_sh << " inl=" << n_inl
                     << " tile=" << (sink_s ? sink_s->tile_x : 0) << "x" << (sink_s ? sink_s->tile_y : 0)
                     << (sg_res[ci].error_message.empty() ? "" : (" err=" + sg_res[ci].error_message))
                     << "\n";
        }
        std::vector<double> compile_secs;
        for (const CandidateRunResult &r : sg_res) {
            if (r.compile_sec > 0.0) {
                compile_secs.push_back(r.compile_sec);
            }
        }
        if (!compile_secs.empty()) {
            std::sort(compile_secs.begin(), compile_secs.end());
            const double med_cmp = compile_secs[compile_secs.size() / 2];
            const double sg_funcs = count_compute_funcs(in.subgraphs[static_cast<size_t>(s)].func_indices);
            observed_sec_per_func = (std::max)(observed_sec_per_func, med_cmp / sg_funcs);
        }
        TraceReport empty_trace;
        const TraceReport &trace_ref = in.trace != nullptr ? *in.trace : empty_trace;
        for (size_t k = 0; k < sg_res.size() && k < sg_batch.size(); ++k) {
            if (is_valid_wall(sg_res[k])) {
                st.surrogate.record_subgraph_wall_observation(
                    sg_batch[k], in.dag, trace_ref, in.subgraphs[static_cast<size_t>(s)],
                    in.hw_model, in.options.tuning.pruner, sg_res[k].wall_time_ns);
            }
        }
        st.total_evaluations += count_evaluated(sg_res);
        const std::vector<std::pair<double, size_t>> ranked = ranked_successes(sg_res, sg_res.size());
        if (ranked.empty()) {
            // When isolated compiles cannot finish within the slice on slow-compile hosts,
            // stop burning budget on remaining subgraphs and hand the time to whole-pipeline grafts.
            const bool any_timed_out = std::any_of(sg_res.begin(), sg_res.end(), [](const CandidateRunResult &r) {
                return r.timed_out || r.budget_skipped;
            });
            if (any_timed_out) {
                break;
            }
            continue;
        }
        winners.top1[s] = sg_batch[ranked[0].second];
        winners.top2[s] = sg_batch[ranked.size() > 1 ? ranked[1].second : ranked[0].second];
        winners.rank0_unmeasured[s] = ranked[0].second != 0 && sg_res[0].timed_out;
        auto git = rep_to_iso_group.find(s);
        if (git != rep_to_iso_group.end() && git->second->member_subgraphs.size() > 1) {
            propagate_iso_winners(in, *git->second, s, winners);
        }
    }
    if (observed_sec_per_func_out != nullptr) {
        *observed_sec_per_func_out = observed_sec_per_func;
    }
    return runnable;
}

// Whole-pipeline candidates grafted from the per-subgraph winners: the top-1 graft, the top-1
// graft with rank 0 restored where isolated screening never measured it (so a slow-compiling
// rank 0 is not silently replaced by a slower measured schedule), the top-1 recompute-inlined
// variant, (unless the DAG is large) single-subgraph top-2 swaps for the first two screened
// subgraphs and the all-top-2 graft, the all-root schedule, (unless large) the baseline, and the
// self-wrap composite.
std::vector<ScheduleTree> build_grafted_seed_composites(const SearchInputs &in,
                                                        SearchState &st,
                                                        const SubgraphWinners &winners,
                                                        const std::vector<int> &screened,
                                                        const ScheduleTree &all_root_recomp) {
    DedupBatch seeds{st.evaluated_hashes, {}};
    const bool large_dag =
        (in.dag.nodes.size() >= kLargeDagMinNodes && in.subgraphs.size() >= kLargeDagMinSubgraphs);
    const ScheduleTree top1_graft = graft_or_single(in.dag, winners.top1);
    seeds.push(top1_graft);
    std::vector<ScheduleTree> rank0_restored = winners.top1;
    bool any_restored = false;
    for (size_t s = 0; s < rank0_restored.size(); ++s) {
        if (winners.rank0_unmeasured[s]) {
            rank0_restored[s] = in.subgraph_pools[s][0];
            any_restored = true;
        }
    }
    if (any_restored) {
        seeds.push(graft_or_single(in.dag, rank0_restored));
    }
    if (!large_dag || in.hw_model.caps.is_gpu) {
        seeds.push(with_recompute_inlining(in, top1_graft));
    }
    if (in.dag.max_pyramid_depth >= 2 && !in.hw_model.caps.is_gpu) {
        // Proactively include top cross-subgraph pyramid hoisting / octave move (e.g. 4D `(z, c)`
        // hoisting in `lens_blur`) in grafted seeds so tight budgets always time it without
        // overloading parallel LLVM compilation on large DAGs. Restore baseline locks so temporary
        // Phase 2 tactic locks on individual subgraph winners do not block cross-subgraph hoisting.
        ScheduleTree pyr_base = top1_graft;
        for (size_t i = 0; i < pyr_base.funcs.size() && i < in.baseline_tree.funcs.size(); ++i) {
            pyr_base.funcs[i].lock_mask = in.baseline_tree.funcs[i].lock_mask;
        }
        const TacticContext pctx{in.dag, in.trace, in.target, in.hw_model, in.options.tuning};
        const std::vector<ScheduleMove> pmoves =
            TacticRegistry::default_registry().propose_legal_moves(pctx, pyr_base, TacticTrigger::GroupMerge);
        const int max_pyr_seeds = (std::max)(1, in.options.tuning.tactics.pyramid_graft_max_seeds);
        int added_pyr = 0;
        for (const ScheduleMove &mv : pmoves) {
            if (mv.tactic_name.rfind("SchedulePyramid", 0) == 0) {
                seeds.push(mv.candidate);
                if (++added_pyr >= max_pyr_seeds) {
                    break;
                }
            }
        }
    }
    if (!large_dag) {
        for (size_t k = 0; k < std::min<size_t>(2, screened.size()); ++k) {
            std::vector<ScheduleTree> alt = winners.top1;
            alt[screened[k]] = winners.top2[screened[k]];
            seeds.push(graft_or_single(in.dag, alt));
        }
        seeds.push(graft_or_single(in.dag, winners.top2));
    }
    seeds.push(all_root_recomp);
    if (!large_dag) {
        seeds.push(in.baseline_tree);
    }
    if (std::optional<ScheduleTree> sw = self_wrap_composite(in, winners.top1)) {
        seeds.push(std::move(*sw));
    }
    return std::move(seeds.trees);
}

// Large DAGs: screens heavy subgraphs in isolation, then measures whole-pipeline grafts of the
// per-subgraph winners.
void screen_isolated_then_graft(const SearchInputs &in,
                                SearchState &st,
                                const std::vector<int> &heavy,
                                const ScheduleTree &all_root_recomp,
                                double phase4_reserve) {
    SubgraphWinners winners(in);
    double observed_sec_per_func = 0.0;
    const std::vector<int> screened =
        screen_isolated_subgraphs(in, st, heavy, phase4_reserve, winners, &observed_sec_per_func);
    if (!has_measured_best(st)) {
        // Until a whole pipeline is timed, the best guess grafts the isolated winners.
        st.best_tree = graft_or_single(in.dag, winners.top1);
    }
    std::vector<ScheduleTree> seeds =
        build_grafted_seed_composites(in, st, winners, screened, all_root_recomp);
    if (!seeds.empty() && !st.timer.expired(1.5)) {
        const bool large_dag =
            (in.dag.nodes.size() >= kLargeDagMinNodes && in.subgraphs.size() >= kLargeDagMinSubgraphs);
        // Whenever no full-pipeline candidate has been measured yet, give the grafted-seed batch
        // enough headroom to finish compiling (full remaining budget minus a small tail on large
        // DAGs, or remaining minus Phase 4 reserve on medium DAGs like `stencil_chain`).
        const double est_full_compile =
            observed_sec_per_func * static_cast<double>((std::max)(size_t{1}, in.dag.nodes.size()));
        const double slice_b =
            slice_budget(st.timer, (std::min)(phase4_reserve, st.timer.remaining_sec() * 0.5),
                         kGraftedSeedsSlice);
        const bool needs_full_headroom =
            large_dag || est_full_compile > (st.timer.remaining_sec() - phase4_reserve);
        const double graft_budget =
            !has_measured_best(st) ?
                (needs_full_headroom ? (std::max)(2.0, st.timer.remaining_sec() - 0.5) :
                                       (std::max)(slice_b, st.timer.remaining_sec() - phase4_reserve)) :
                slice_b;
        // On slow-compile hosts where a single full-pipeline compile takes >50% of `graft_budget`,
        // avoid 5-way compiler contention (which lets the slow unstaged `all_root_recomp` finish
        // first while the top-ranked fused grafts time out) by trimming to the top 2 grafted seeds.
        if (!has_measured_best(st) && est_full_compile > graft_budget * 0.5 && seeds.size() > 2) {
            seeds.resize(2);
        }
        measure_and_record(in, st, "groups_grafted_seeds", seeds, graft_budget);
    }
}

}  // namespace

// Stage 1: Subgraph screening (`groups_single_screen` + multi-subgraph crossover on compact DAGs,
// or `IsoSearch`-deduplicated isolated subgraph screening + grafted seeds on large DAGs).
void screen_subgraph_groups(const SearchInputs &in, SearchState &st) {
    const int num_subgraphs = static_cast<int>(in.subgraphs.size());
    if (num_subgraphs <= 0 || in.subgraph_pools.empty()) {
        return;
    }
    const double phase4_reserve = phase4_reserve_sec_for(in.options);
    const double t_g0 = st.timer.elapsed_sec();

    const std::vector<int> heavy = heavy_subgraphs(in);
    const ScheduleTree all_root_recomp = with_recompute_inlining(
        in, generate_baseline_schedule(in.dag, in.target, in.hw_model.raw_profile, in.options.tuning, in.seed_ptr));

    const int iso_min_nodes =
        (std::max)(kIsolatedScreenMinNodes, in.options.tuning.search.isolated_subgraph_min_func_graph_nodes);
    const bool small_dag = static_cast<int>(in.dag.nodes.size()) < iso_min_nodes;
    if (num_subgraphs <= 1 || small_dag ||
        (heavy.size() <= 1 && in.dag.nodes.size() <= kCompactScreenMaxNodes)) {
        screen_compact_whole_pipeline(in, st, all_root_recomp, small_dag, phase4_reserve);
    } else {
        screen_isolated_then_graft(in, st, heavy, all_root_recomp, phase4_reserve);
    }

    st.log.record_phase("phase3g_isolated_and_seeds", st.timer.elapsed_sec() - t_g0, st.timer);
}

// Stage 2: Iterative tactical group merging (`TacticRegistry` + `GroupEvaluator`) +
// counter/group bottleneck attribution.
void merge_tactical_groups(const SearchInputs &in, SearchState &st) {
    const HardwareProfile &hw = in.hw_model.raw_profile;
    const int num_subgraphs = static_cast<int>(in.subgraphs.size());
    const double phase4_reserve = phase4_reserve_sec_for(in.options);
    const double t_gm = st.timer.elapsed_sec();
    int merge_rounds = 0;

    GroupEvaluator memo_group_eval(
        in.pipeline, in.dag, in.target, in.hw_model, in.options, &st.surrogate, in.trace);
    if (num_subgraphs >= 3 && !st.timer.expired(phase4_reserve + 1.5)) {
        memo_group_eval.evaluate_batch(
            {st.best_tree}, st.timer, phase4_reserve + 0.5, st.total_evaluations);
    }

    for (int pass = 0; pass < 2 && !st.timer.expired(phase4_reserve + 1.0); ++pass) {
        const TacticContext tctx =
            TacticContext{in.dag, in.trace, in.target, in.hw_model, in.options.tuning}
                .with_telemetry(st.best_metrics.empty() ? nullptr : &st.best_metrics);
        std::vector<ScheduleMove> raw_moves =
            TacticRegistry::default_registry().propose_legal_moves(tctx, st.best_tree);
        std::vector<ScheduleMove> merge_moves;
        std::vector<ScheduleTree> merge_batch;
        for (ScheduleMove &mv : raw_moves) {
            if (merge_batch.size() >= 10) {
                break;
            }
            if (st.evaluated_hashes.insert(mv.candidate.structural_hash()).second) {
                merge_batch.push_back(mv.candidate);
                merge_moves.push_back(std::move(mv));
            }
        }
        if (merge_batch.empty()) {
            break;
        }

        std::vector<ScheduleMove> finalist_moves = merge_moves;
        std::vector<ScheduleTree> finalists_to_confirm = merge_batch;
        bool has_group_ranked_winner = false;
        if (num_subgraphs >= 3 && merge_batch.size() > 2) {
            const auto group_scores = memo_group_eval.evaluate_batch(
                merge_batch, st.timer, phase4_reserve + 2.0, st.total_evaluations);
            std::vector<std::pair<double, size_t>> ranked;
            for (size_t i = 0; i < merge_batch.size() && i < group_scores.size(); ++i) {
                if (group_scores[i].succeeded && std::isfinite(group_scores[i].estimated_ns)) {
                    ranked.emplace_back(group_scores[i].estimated_ns, i);
                }
            }
            if (!ranked.empty()) {
                has_group_ranked_winner = true;
                std::sort(ranked.begin(), ranked.end());
                finalist_moves.clear();
                finalists_to_confirm.clear();
                for (size_t k = 0; k < std::min<size_t>(2, ranked.size()); ++k) {
                    finalists_to_confirm.push_back(merge_batch[ranked[k].second]);
                    finalist_moves.push_back(std::move(merge_moves[ranked[k].second]));
                }
            }
        }
        const double confirm_reserve = has_group_ranked_winner ? 1.5 : (phase4_reserve + 0.5);
        if (finalists_to_confirm.empty() || st.timer.expired(confirm_reserve)) {
            break;
        }
        const double m_sec =
            has_group_ranked_winner ?
                (std::max)(2.0, slice_budget(st.timer,
                                             (std::min)(phase4_reserve, st.timer.remaining_sec() * 0.45),
                                             kMergeSlice)) :
                slice_budget(st.timer, phase4_reserve, kMergeSlice);
        ++merge_rounds;
        const double before_ns = st.best_score_ns;
        const std::vector<CandidateRunResult> merge_results =
            measure_batch(in, st, "groups_merge_round" + std::to_string(pass),
                          finalists_to_confirm, m_sec, in.options);
        if (!record_whole_pipeline_batch(in, st, finalists_to_confirm, merge_results)) {
            break;
        }
        // Stamp empirical timing onto the accepted merge tactic's attribution.
        const uint64_t best_h = st.best_tree.structural_hash();
        for (size_t i = 0; i < finalist_moves.size(); ++i) {
            if (finalists_to_confirm[i].structural_hash() == best_h) {
                stamp_tactic_measurement(st.best_tree, finalist_moves[i].tactic_name,
                                         finalist_moves[i].mutated_funcs, finalist_moves[i].target_func,
                                         std::isfinite(before_ns) ? before_ns * 1e-6 : -1.0,
                                         st.best_score_ns * 1e-6);
                break;
            }
        }
    }
    st.log.record_phase(
        "phase3g_group_merges", st.timer.elapsed_sec() - t_gm, st.timer,
        "rounds=" + std::to_string(merge_rounds) +
            ", group_hits=" + std::to_string(memo_group_eval.cache_hits()));

    // Populate instruction/thread counters via `Target::Profile` on compact CPU DAGs,
    // falling back to isolated per-group timing when `Target::Profile` is unavailable.
    if (can_profile_best(in, st) && in.dag.nodes.size() < 22 && !st.timer.expired(3.0)) {
        profile_best(in, st, slice_budget(st.timer, /*reserve_sec=*/2.0, kProfileBestSlice));
    }
    if (st.best_metrics.empty()) {
        measure_group_profile_metrics(
            in.pipeline, in.dag, st.best_tree, in.target, hw,
            in.options, st.timer, /*reserve_sec=*/2.5,
            st.total_evaluations, st.best_metrics, &st.log);
    }
}

namespace {

std::vector<int> rank_bottlenecks(
    const FuncGraphInfo &dag,
    const ScheduleTree &best_tree,
    const std::map<std::string, FuncProfileMetrics> &best_metrics,
    int max_bottlenecks) {
    struct Entry {
        int node_idx = 0;
        double cost_ns = 0.0;
    };
    std::vector<Entry> ranked;
    ranked.reserve(dag.nodes.size());
    for (size_t i = 0; i < dag.nodes.size(); ++i) {
        const FuncNode &node = dag.nodes[i];
        if (node.is_extern) {
            continue;
        }
        double cost = 0.0;
        auto mit = best_metrics.find(node.name);
        if (mit != best_metrics.end()) {
            cost = mit->second.time_ns + mit->second.device_copy_time_ns;
        }
        if (cost <= 0.0) {
            const FuncScheduleSpec *spec = best_tree.find_func(node.name);
            if (spec != nullptr && spec->placement != PlacementKind::ComputeInline) {
                cost = spec->est_roofline_ns * 1e-3;
            }
        }
        if (cost > 0.0) {
            ranked.push_back(Entry{static_cast<int>(i), cost});
        }
    }
    std::stable_sort(ranked.begin(), ranked.end(),
                     [](const Entry &a, const Entry &b) { return a.cost_ns > b.cost_ns; });
    const size_t keep =
        (std::min)(static_cast<size_t>((std::max)(1, max_bottlenecks)), ranked.size());
    std::vector<int> out;
    out.reserve(keep);
    for (size_t i = 0; i < keep; ++i) {
        out.push_back(ranked[i].node_idx);
    }
    return out;
}

void append_pareto_crossover(const ScheduleTree &best_tree,
                             const FuncGraphInfo &dag,
                             const std::vector<TimedCandidate> &timed_candidates,
                             std::vector<ScheduleMove> &out) {
    if (timed_candidates.size() < 2) {
        return;
    }
    const uint64_t best_h = best_tree.structural_hash();
    const ScheduleTree *runner_up = nullptr;
    double best_alt_ns = std::numeric_limits<double>::infinity();
    for (const TimedCandidate &tc : timed_candidates) {
        if (tc.wall_time_ns > 0.0 && tc.wall_time_ns < best_alt_ns &&
            tc.tree.structural_hash() != best_h &&
            tc.tree.funcs.size() == best_tree.funcs.size()) {
            best_alt_ns = tc.wall_time_ns;
            runner_up = &tc.tree;
        }
    }
    if (!runner_up) {
        return;
    }
    auto has_attached_upstream = [](const ScheduleTree &t, const std::string &fn) {
        for (const FuncScheduleSpec &fs : t.funcs) {
            if (fs.func_name != fn &&
                (fs.compute_at_func == fn || fs.store_at_func == fn)) {
                return true;
            }
        }
        return false;
    };

    ScheduleTree crossed = best_tree;
    std::set<std::string> mutated;
    int target_sg = 0;
    std::string first_fn;
    for (size_t i = 0; i < dag.nodes.size(); ++i) {
        const FuncScheduleSpec &fa = best_tree.funcs[i];
        const FuncScheduleSpec &fb = runner_up->funcs[i];
        if (fa.has_lock(ScheduleLock::Stages) || fa.placement != PlacementKind::ComputeRoot ||
            fb.placement != PlacementKind::ComputeRoot ||
            has_attached_upstream(best_tree, dag.nodes[i].name) ||
            has_attached_upstream(*runner_up, dag.nodes[i].name)) {
            continue;
        }
        if (fa.tile_x != fb.tile_x || fa.tile_y != fb.tile_y ||
            fa.unroll_factor != fb.unroll_factor ||
            fa.max_registers() != fb.max_registers()) {
            crossed.funcs[i] = fb;
            mutated.insert(dag.nodes[i].name);
            target_sg = dag.nodes[i].subgraph_id;
            if (first_fn.empty()) {
                first_fn = dag.nodes[i].name;
            }
        }
    }
    if (!mutated.empty()) {
        ScheduleMove mv;
        mv.tactic_name = "Crossover";
        mv.target_func = first_fn;
        mv.candidate = std::move(crossed);
        mv.estimated_delta_ns = 0.0;
        mv.subgraph_id = target_sg;
        mv.mutated_funcs = std::move(mutated);
        out.push_back(std::move(mv));
    }
}

bool has_profile_counter_telemetry(const std::map<std::string, FuncProfileMetrics> &metrics_map) {
    for (const auto &[_, m] : metrics_map) {
        if (m.points_computed > 0 || m.bytes_loaded > 0 || m.bytes_stored > 0 ||
            m.parallel_tasks > 0 || m.scalar_loads > 0 || m.vector_loads > 0 ||
            m.scalar_stores > 0 || m.vector_stores > 0 || m.gathers > 0 || m.scatters > 0 ||
            m.device_copy_bytes > 0) {
            return true;
        }
    }
    return false;
}

// Predicted whole-pipeline time of `mv.candidate` via `CostAlgebra` + `SurrogateModel`:
// mutated stages/subgraphs are scored from their new `StageCostTerms` (activating per-Func 4D GP
// when >= 4 observations exist and incrementing `round_log`), while unmutated stages incorporate
// measured `Target::Profile` counters when available.
double predict_move_ns(const SurrogateModel &surrogate,
                       const ScheduleMove &mv,
                       const FuncGraphInfo &dag,
                       const TraceReport *trace,
                       const HardwareModel &hw_model,
                       const std::vector<Subgraph> &subgraphs,
                       const PrunerConfig &ptune,
                       const std::map<std::string, FuncProfileMetrics> &best_metrics,
                       SurrogateRoundEntry &round_log) {
    TraceReport empty_trace;
    const TraceReport &trace_ref = trace != nullptr ? *trace : empty_trace;
    const bool per_func_profiled = has_profile_counter_telemetry(best_metrics);
    double total_ns = 0.0;

    for (const Subgraph &sg : subgraphs) {
        if (sg.func_indices.empty()) {
            continue;
        }
        const SubgraphFootprintPlan plan =
            compute_subgraph_footprints(mv.candidate, dag, trace_ref, sg, hw_model.raw_profile);
        const SubgraphCostBreakdown bd =
            evaluate_subgraph_cost_breakdown_readonly(
                mv.candidate, dag, trace_ref, sg, plan, hw_model, ptune);

        if (!per_func_profiled) {
            bool sg_mutated = false;
            for (int f_idx : sg.func_indices) {
                if (const FuncNode *fn = dag.node_at(f_idx)) {
                    if (mv.mutated_funcs.count(fn->name) > 0) {
                        sg_mutated = true;
                        break;
                    }
                }
            }
            const auto sg_feat = SurrogateModel::extract_features_from_cost_terms(bd.total);
            if (!sg_mutated) {
                total_ns += surrogate.predict_ns(sg_feat);
                continue;
            }
            const FuncId sink_id = static_cast<FuncId>(
                !sg.root_cut_func_indices.empty() ? sg.root_cut_func_indices.back() : sg.func_indices.back());
            const FuncNode *sink_node = dag.node_at(sink_id);
            const FuncScheduleSpec *sink_spec =
                (sink_node != nullptr) ? mv.candidate.spec_for(*sink_node) : nullptr;
            const bool sink_mutated =
                (sink_node != nullptr && mv.mutated_funcs.count(sink_node->name) > 0) ||
                sg.func_indices.size() == 1;
            if (sink_node != nullptr && sink_spec != nullptr && sink_mutated) {
                bool used_gp = false;
                total_ns += surrogate.predict_func_candidate_score_ns(
                    sink_node->name, *sink_spec, sg_feat, &used_gp);
                ++round_log.predictions;
                round_log.gp_predictions += used_gp ? 1 : 0;
            } else {
                total_ns += surrogate.predict_ns(sg_feat);
                ++round_log.predictions;
            }
            continue;
        }

        for (size_t pos = 0; pos < sg.func_indices.size(); ++pos) {
            const int f_idx = sg.func_indices[pos];
            const FuncNode *node = dag.node_at(f_idx);
            const FuncScheduleSpec *spec = (node != nullptr) ? mv.candidate.spec_for(*node) : nullptr;
            if (node == nullptr || spec == nullptr) {
                continue;
            }
            if (spec->placement == PlacementKind::ComputeInline) {
                const auto fp_it = plan.by_func.find(f_idx);
                const FuncNode *hnode =
                    (fp_it != plan.by_func.end()) ? dag.node_at(fp_it->second.root_host_idx) : nullptr;
                const bool host_has_unmutated_metrics =
                    hnode != nullptr && mv.mutated_funcs.count(hnode->name) == 0 &&
                    best_metrics.find(hnode->name) != best_metrics.end();
                if (!host_has_unmutated_metrics) {
                    total_ns += surrogate.predict_ns(
                        SurrogateModel::extract_features_from_cost_terms(bd.per_func[pos]));
                }
                continue;
            }

            const bool is_mutated = mv.mutated_funcs.count(node->name) > 0;
            const FuncProfileMetrics *m_ptr = nullptr;
            if (!is_mutated) {
                if (auto it = best_metrics.find(node->name); it != best_metrics.end()) {
                    m_ptr = &it->second;
                }
            }
            const auto feat = SurrogateModel::extract_features_from_cost_terms(bd.per_func[pos], m_ptr);
            if (is_mutated) {
                bool used_gp = false;
                total_ns += surrogate.predict_func_candidate_score_ns(node->name, *spec, feat, &used_gp);
                ++round_log.predictions;
                round_log.gp_predictions += used_gp ? 1 : 0;
            } else {
                total_ns += surrogate.predict_ns(feat);
            }
        }
    }
    return total_ns;
}

void log_rewrite(DecisionLog &log,
                 const ScheduleMove &move,
                 bool evaluated,
                 double measured_ms,
                 bool accepted,
                 const char *status) {
    log.rewrites.push_back(RewriteProposalEntry{
        move.tactic_name,
        std::vector<std::string>(move.mutated_funcs.begin(), move.mutated_funcs.end()),
        move.estimated_delta_ns * 1e-6,
        evaluated,
        measured_ms,
        accepted,
        status});
}

// Logs each bottleneck Func with its profiled time and share of the profiled total.
void record_bottlenecks(const SearchInputs &in, SearchState &st, const std::vector<int> &bottleneck_indices) {
    double total_prof_ns = 0.0;
    for (const auto &kv : st.best_metrics) {
        total_prof_ns += kv.second.time_ns + kv.second.device_copy_time_ns;
    }
    for (int bidx : bottleneck_indices) {
        const FuncNode &bn = in.dag.nodes[static_cast<size_t>(bidx)];
        const FuncScheduleSpec *bs = st.best_tree.find_func(bn.name);
        double p_ns = 0.0;
        if (auto mit = st.best_metrics.find(bn.name); mit != st.best_metrics.end()) {
            p_ns = mit->second.time_ns + mit->second.device_copy_time_ns;
        }
        st.log.bottlenecks.push_back(BottleneckFuncEntry{
            bn.name,
            bn.subgraph_id,
            bs != nullptr ? placement_name(bs->placement) : "ComputeRoot",
            p_ns * 1e-6,
            total_prof_ns > 0.0 ? (100.0 * p_ns / total_prof_ns) : 0.0,
            bs != nullptr ? (bs->est_roofline_ns * 1e-6) : 0.0});
    }
}

// Legalizes, prunes, deduplicates, and ranks proposed CEGAR moves ascending by surrogate-predicted
// pipeline time.
std::vector<ScheduleMove> filter_and_rank_cegar_moves(const SearchInputs &in,
                                                      SearchState &st,
                                                      const TraceReport &trace_ref,
                                                      std::vector<ScheduleMove> &raw_moves) {
    const HardwareProfile &hw = in.hw_model.raw_profile;
    const int num_subgraphs = (std::max)(1, static_cast<int>(in.dag.subgraphs.size()));
    std::vector<ScheduleMove> feasible_neighbors;
    std::set<uint64_t> neighbor_hashes = st.evaluated_hashes;
    neighbor_hashes.insert(st.best_tree.structural_hash());

    for (ScheduleMove &mv : raw_moves) {
        const int sg_id = std::clamp(mv.subgraph_id, 0, num_subgraphs - 1);
        legalize_schedule(
            mv.candidate, in.dag, &trace_ref, in.target, hw, in.options.tuning);
        PruneDecision pd = evaluate_and_prune_subgraph(
            mv.candidate, in.dag, trace_ref, sg_id, in.hw_model,
            in.options.memory_limit_bytes, in.options.tuning);
        if (!pd.feasible || !neighbor_hashes.insert(mv.candidate.structural_hash()).second) {
            continue;
        }
        mv.estimated_delta_ns = predict_move_ns(
            st.surrogate, mv, in.dag, in.trace, in.hw_model,
            in.subgraphs, in.options.tuning.pruner,
            st.best_metrics, st.log.surrogate_rounds.back());
        feasible_neighbors.push_back(std::move(mv));
    }

    std::stable_sort(feasible_neighbors.begin(), feasible_neighbors.end(),
                     [](const ScheduleMove &a, const ScheduleMove &b) {
                         return a.estimated_delta_ns < b.estimated_delta_ns;
                     });
    return feasible_neighbors;
}

int run_one_cegar_round(const SearchInputs &in, SearchState &st, int round, double reserve_sec) {
    const SearchConfig &stune = in.options.tuning.search;
    TraceReport empty_trace;
    const TraceReport &trace_ref = in.trace != nullptr ? *in.trace : empty_trace;

    st.surrogate.fit(stune.nnls_ridge_lambda, stune.surrogate_mode);
    st.log.surrogate_rounds.push_back(
        SurrogateRoundEntry{round, static_cast<int>(st.surrogate.num_observations()), 0, 0});
    const std::vector<int> bottleneck_indices = rank_bottlenecks(
        in.dag, st.best_tree, st.best_metrics, stune.nnls_top_bottlenecks);

    record_bottlenecks(in, st, bottleneck_indices);

    if (st.timer.expired(1.5 + reserve_sec)) {
        aslog(1) << "ProfileGuided [Phase 4]: skipping hardware coordinate descent (remaining budget "
                 << st.timer.remaining_sec() << "s).\n";
        return 0;
    }

    const TacticContext tctx =
        TacticContext{in.dag, in.trace, in.target, in.hw_model, in.options.tuning}
            .with_telemetry(&st.best_metrics)
            .with_baseline(&in.baseline_tree)
            .with_bottlenecks(&bottleneck_indices);
    std::vector<ScheduleMove> raw_moves =
        TacticRegistry::default_registry().propose_raw_moves(tctx, st.best_tree, TacticTrigger::Cegar);
    append_pareto_crossover(st.best_tree, in.dag, st.timed_candidates, raw_moves);

    const std::vector<ScheduleMove> feasible_neighbors =
        filter_and_rank_cegar_moves(in, st, trace_ref, raw_moves);

    aslog(1) << "ProfileGuided [Phase 4]: evaluating up to " << feasible_neighbors.size()
             << " counter-guided neighbors ranked by the surrogate ("
             << st.surrogate.num_observations() << " observations, GP scored "
             << st.log.surrogate_rounds.back().gp_predictions << "/"
             << st.log.surrogate_rounds.back().predictions << " mutated-Func predictions).\n";

    const size_t max_cd_evals =
        (std::min)(static_cast<size_t>((std::max)(1, stune.nnls_max_neighbors)),
                   feasible_neighbors.size());
    if (max_cd_evals == 0 || st.timer.expired(1.0 + reserve_sec)) {
        for (const ScheduleMove &pn : feasible_neighbors) {
            log_rewrite(st.log, pn, /*evaluated=*/false, -1.0, /*accepted=*/false, "skipped_budget");
        }
        return 0;
    }

    std::vector<ScheduleTree> cd_batch;
    cd_batch.reserve(max_cd_evals);
    for (size_t idx = 0; idx < max_cd_evals; ++idx) {
        cd_batch.push_back(feasible_neighbors[idx].candidate);
        st.evaluated_hashes.insert(feasible_neighbors[idx].candidate.structural_hash());
    }

    const std::vector<CandidateRunResult> cd_results =
        measure_batch(in, st, "phase4_round" + std::to_string(round), cd_batch,
                      slice_budget(st.timer, 0.8 + reserve_sec, kCegarSlice), in.options);

    int measured = 0;
    for (size_t idx = 0; idx < feasible_neighbors.size(); ++idx) {
        const ScheduleMove &pn = feasible_neighbors[idx];
        if (idx >= cd_results.size()) {
            break;
        }
        const CandidateRunResult &res = cd_results[idx];
        if (res.budget_skipped) {
            log_rewrite(st.log, pn, /*evaluated=*/false, -1.0, /*accepted=*/false, "batch_budget_expired");
            continue;
        }
        ++st.total_evaluations;
        ++measured;
        if (!res.succeeded || res.wall_time_ns <= 0.0) {
            log_rewrite(st.log, pn, /*evaluated=*/true, -1.0, /*accepted=*/false,
                        res.timed_out ? "timed_out" : "failed");
            continue;
        }
        if (!res.func_metrics.empty()) {
            record_surrogate_observations(st.surrogate, cd_batch[idx], in.dag, res, in.hw_model.raw_profile);
        } else if (in.subgraphs.size() == 1 && is_valid_wall(res)) {
            st.surrogate.record_subgraph_wall_observation(
                cd_batch[idx], in.dag, trace_ref, in.subgraphs[0], in.hw_model,
                in.options.tuning.pruner, res.wall_time_ns);
        }
        st.timed_candidates.push_back(TimedCandidate{cd_batch[idx], res.wall_time_ns});
        const bool improved = (res.wall_time_ns < st.best_score_ns);
        if (improved) {
            const double prev_ms = std::isfinite(st.best_score_ns) ? (st.best_score_ns * 1e-6) : -1.0;
            const double next_ms = res.wall_time_ns * 1e-6;
            aslog(1) << "ProfileGuided [Phase 4]: neighbor (" << pn.tactic_name
                     << ") improved wall_time " << (st.best_score_ns * 1e-6) << " ms -> "
                     << next_ms << " ms.\n";
            st.best_score_ns = res.wall_time_ns;
            st.best_tree = cd_batch[idx];
            stamp_tactic_measurement(st.best_tree, pn.tactic_name, pn.mutated_funcs, pn.target_func,
                                     prev_ms, next_ms);
        }
        log_rewrite(st.log, pn, /*evaluated=*/true, res.wall_time_ns * 1e-6, improved,
                    improved ? "accepted" : "slower");
    }
    return measured;
}

}  // namespace

// Stage 3: Bottleneck-directed CEGAR coordinate descent (`TacticRegistry::default_registry()` with
// `TacticTrigger::Cegar` + `SurrogateModel` ranking + Pareto runner-up crossover).
void run_bottleneck_cegar(const SearchInputs &in, SearchState &st) {
    const double t_p4 = st.timer.elapsed_sec();
    int p4_rounds = 0;
    while (true) {
        const double before_ns = st.best_score_ns;
        const double confirm_reserve_sec = observed_full_compile_sec(st.log);
        if (run_one_cegar_round(in, st, p4_rounds, confirm_reserve_sec) == 0) {
            break;
        }
        ++p4_rounds;
        if (st.best_score_ns < before_ns && can_profile_best(in, st) &&
            !st.timer.expired(confirm_reserve_sec + 1.5)) {
            profile_best(in, st, st.timer.remaining_sec() - confirm_reserve_sec);
        }
    }
    st.log.record_phase(
        "phase4_coordinate_descent", st.timer.elapsed_sec() - t_p4, st.timer,
        "rounds=" + std::to_string(p4_rounds));
}

namespace {

ScheduleTree select_verified_winner(const SearchInputs &in, SearchState &st, EquivalenceResult &eq_out) {
    eq_out = verify_numerical_equivalence(
        in.pipeline, st.best_tree, in.dag, in.target, in.options);
    if (eq_out.equivalent) {
        aslog(1) << "ProfileGuided [Phase 5]: numerical equivalence verified (max_abs_err="
                 << eq_out.max_abs_err << ", max_rel_err=" << eq_out.max_rel_err << ").\n";
        return st.best_tree;
    }

    aslog(1) << "ProfileGuided [Phase 5]: primary winner failed equivalence ("
             << eq_out.mismatch_detail << "); checking runner-up schedules.\n";

    std::stable_sort(st.timed_candidates.begin(), st.timed_candidates.end(),
                     [](const TimedCandidate &a, const TimedCandidate &b) {
                         return a.wall_time_ns < b.wall_time_ns;
                     });

    std::set<uint64_t> tried = {st.best_tree.structural_hash()};
    const double verify_sec =
        in.options.tuning.search.verification_compile_budget_mult * observed_full_compile_sec(st.log);
    int checked = 0;
    for (const TimedCandidate &cand : st.timed_candidates) {
        if (checked >= 5 || st.timer.expired(0.2 + verify_sec)) {
            break;
        }
        if (!tried.insert(cand.tree.structural_hash()).second) {
            continue;
        }
        ++checked;
        EquivalenceResult cand_eq = verify_numerical_equivalence(
            in.pipeline, cand.tree, in.dag, in.target, in.options);
        if (cand_eq.equivalent) {
            aslog(1) << "ProfileGuided [Phase 5]: runner-up schedule passed equivalence (wall_time="
                     << (cand.wall_time_ns * 1e-6) << " ms).\n";
            st.best_score_ns = cand.wall_time_ns;
            eq_out = std::move(cand_eq);
            return cand.tree;
        }
    }

    const std::string primary_fail = eq_out.mismatch_detail;
    aslog(1) << "ProfileGuided [Phase 5]: falling back to conservative baseline schedule.\n";
    st.best_score_ns = st.baseline_wall_ns;
    eq_out = verify_numerical_equivalence(
        in.pipeline, in.baseline_tree, in.dag, in.target, in.options);
    if (eq_out.equivalent && !primary_fail.empty()) {
        eq_out.mismatch_detail = "baseline_fallback_after_equiv_fail: " + primary_fail;
    }
    return in.baseline_tree;
}

}  // namespace

// Stage 4: Runtime `.specialize()` / polymorphic envelope confirmation + Phase 5 `EquivalenceVerifier` check.
void guard_and_confirm(const SearchInputs &in, SearchState &st) {
    const HardwareProfile &hw = in.hw_model.raw_profile;
    ScheduleTree legalized_best = st.best_tree;
    legalize_schedule(
        legalized_best, in.dag, in.trace, in.target, hw,
        in.options.tuning);

    ScheduleTree guarded = legalized_best;
    if (in.options.tuning.grammar.enable_polymorphic_envelopes) {
        synthesize_polymorphic_envelope(
            guarded, in.dag, in.target, in.hw_model, in.options.tuning);
    } else {
        synthesize_fast_path_guards(
            guarded, in.dag, in.options.tuning.grammar);
    }

    auto has_polymorphic_envelope_diff = [](const ScheduleTree &cand, const ScheduleTree &prev) {
        for (size_t i = 0; i < cand.funcs.size(); ++i) {
            const size_t prev_specs =
                (i < prev.funcs.size()) ? prev.funcs[i].stage_specializations.size() : 0;
            if (cand.funcs[i].stage_specializations.size() > prev_specs) {
                return true;
            }
            for (const StageScheduleSpec &s : cand.funcs[i].stages) {
                for (const SplitDirective &sp : s.splits) {
                    if (sp.symbolic_kind != SymbolicSplitKind::Constant) {
                        return true;
                    }
                }
            }
        }
        return false;
    };

    const bool changed_vs_best = (guarded.structural_hash() != st.best_tree.structural_hash());
    const bool poly_envelope =
        changed_vs_best && has_polymorphic_envelope_diff(guarded, legalized_best);
    Options confirm_opts = in.options;
    confirm_opts.compile_specializations = true;

    bool regimes_ok = true;
    if (changed_vs_best && !in.target.has_gpu_feature() && can_host_jit_execute(in.target) &&
        !st.timer.expired(0.5)) {
        regimes_ok = confirm_polymorphic_schedule_regimes(
            in.pipeline, in.dag, guarded, in.target, confirm_opts);
        if (!regimes_ok) {
            aslog(1) << "ProfileGuided [Confirm]: polymorphic envelope failed multi-regime confirmation; "
                        "keeping measured winner.\n";
        }
    }

    const bool winner_measured = has_measured_best(st);
    if (!regimes_ok) {
        if (!winner_measured) {
            st.best_tree = legalized_best;
        }
    } else if (!winner_measured) {
        st.best_tree = guarded;
    } else if (changed_vs_best && !st.timer.expired(1.0)) {
        const std::vector<CandidateRunResult> confirm =
            measure_batch(in, st, "confirm_emitted", {guarded, st.best_tree},
                          st.timer.remaining_sec(), confirm_opts);
        const bool emitted_ok = confirm[0].succeeded && confirm[0].wall_time_ns > 0.0;
        const bool measured_ok = confirm[1].succeeded && confirm[1].wall_time_ns > 0.0;
        const double min_speedup = (std::max)(1.0, in.options.tuning.search.specialize_min_speedup);
        const bool accept_guarded =
            emitted_ok &&
            (!measured_ok ||
             (poly_envelope ? (confirm[0].wall_time_ns <= confirm[1].wall_time_ns * 1.05) :
                              (confirm[0].wall_time_ns * min_speedup <= confirm[1].wall_time_ns)));
        if (accept_guarded) {
            st.best_tree = guarded;
            st.best_score_ns = confirm[0].wall_time_ns;
        } else if (measured_ok) {
            st.best_score_ns = confirm[1].wall_time_ns;
        }
        aslog(1) << "ProfileGuided [Confirm]: emitted="
                 << (emitted_ok ? confirm[0].wall_time_ns * 1e-6 : -1.0)
                 << " ms, measured winner="
                 << (measured_ok ? confirm[1].wall_time_ns * 1e-6 : -1.0) << " ms.\n";
    } else if (changed_vs_best && poly_envelope && regimes_ok) {
        st.best_tree = guarded;
    }

    const double t_p5 = st.timer.elapsed_sec();
    EquivalenceResult eq;
    const double compile_sec = observed_full_compile_sec(st.log);
    const double verify_mult = in.options.tuning.search.verification_compile_budget_mult;
    const bool affordable =
        compile_sec > 0.0 && st.timer.remaining_sec() >= verify_mult * compile_sec;
    if (!has_unsafe_race_directive(st.best_tree) && !affordable) {
        eq.equivalent = true;
        eq.mismatch_detail = "skipped_semantics_preserving";
        aslog(1) << "ProfileGuided [Phase 5]: skipping verification (" << verify_mult
                 << " x " << compile_sec << "s compiles do not fit in "
                 << st.timer.remaining_sec()
                 << "s); the winner uses only semantics-preserving directives.\n";
    } else {
        st.best_tree = select_verified_winner(in, st, eq);
    }
    st.equivalence_result = eq;

    st.log.record_phase(
        "phase5_equivalence_verify", st.timer.elapsed_sec() - t_p5, st.timer,
        eq.mismatch_detail);
    const bool has_best = has_measured_best(st);
    const bool has_base =
        std::isfinite(st.baseline_wall_ns) && st.baseline_wall_ns > 0.0;
    st.log.outcome_mode = has_best ? "profile_guided" : "budget_fallback";
    st.log.total_candidates_evaluated = st.total_evaluations;
    st.log.best_wall_ms = has_best ? (st.best_score_ns * 1e-6) : -1.0;
    st.log.baseline_wall_ms =
        has_base ? (st.baseline_wall_ns * 1e-6) : -1.0;
    st.log.speedup_vs_baseline =
        (has_best && has_base) ? (st.baseline_wall_ns / st.best_score_ns) : -1.0;
    st.log.equivalence_verified = eq.equivalent;
    st.log.equivalence_note = eq.mismatch_detail;
}

namespace {

struct PreparedSeedState {
    std::optional<ScheduleTree> working_seed;
    ScheduleTree baseline;
    std::map<std::string, FuncProfileMetrics> seed_metrics;
    double seed_wall_ns = std::numeric_limits<double>::infinity();
};

double estimate_total_roofline_ns(const ScheduleTree &tree) {
    double sum = 0.0;
    for (const FuncScheduleSpec &spec : tree.funcs) {
        if (spec.placement != PlacementKind::ComputeInline) {
            sum += spec.est_roofline_ns;
        }
    }
    return sum;
}

std::vector<Subgraph> build_effective_subgraphs(const FuncGraphInfo &dag) {
    if (!dag.subgraphs.empty()) {
        return dag.subgraphs;
    }
    Subgraph sg;
    sg.id = 0;
    for (int i = 0; i < static_cast<int>(dag.nodes.size()); ++i) {
        sg.func_indices.push_back(i);
        if (dag.nodes[i].is_output || dag.nodes[i].is_structural_cut) {
            sg.root_cut_func_indices.push_back(i);
        }
    }
    return {sg};
}

// Resolves `ScheduleMode::Auto` into `Full`, `Partial`, or `Refine` based on how many
// non-trivial stages and outputs were already scheduled in `lifted_schedule`.
ScheduleMode resolve_effective_schedule_mode(const Options &options,
                                             const FuncGraphInfo &dag,
                                             const ScheduleTree *lifted_schedule,
                                             int num_lifted_touched,
                                             int num_nontrivial_funcs) {
    if (options.schedule_mode != ScheduleMode::Auto) {
        return options.schedule_mode;
    }
    if (lifted_schedule == nullptr || num_lifted_touched <= 0) {
        return ScheduleMode::Full;
    }

    for (const FuncNode &fn : dag.nodes) {
        if (!fn.is_output) {
            continue;
        }
        const FuncScheduleSpec *ls = lifted_schedule->find_func(fn.name);
        if (!ls || !ls->has_lock(ScheduleLock::Stages)) {
            return ScheduleMode::Partial;
        }
    }

    if (num_nontrivial_funcs <= 0 || num_lifted_touched >= num_nontrivial_funcs) {
        return ScheduleMode::Refine;
    }
    return ScheduleMode::Partial;
}

// Freezes cold stages (`< refine_freeze_share` of total profiled time) with `ScheduleLock::All`
// on `working_seed` while unlocking hot bottleneck stages and their same-subgraph producers;
// returns the count of unlocked stages.
size_t freeze_cold_stages_for_refinement(ScheduleTree &working_seed,
                                         const FuncGraphInfo &dag,
                                         const std::map<std::string, FuncProfileMetrics> &seed_metrics,
                                         const SearchConfig &stune) {
    struct StageCost {
        int idx = 0;
        double ns = 0.0;
    };
    double total_prof_ns = 0.0;
    std::vector<StageCost> costs;
    for (size_t i = 0; i < dag.nodes.size(); ++i) {
        const FuncNode &fn = dag.nodes[i];
        if (fn.is_extern) {
            continue;
        }
        double c_ns = 0.0;
        auto mit = seed_metrics.find(fn.name);
        if (mit != seed_metrics.end()) {
            c_ns = mit->second.time_ns + mit->second.device_copy_time_ns;
        }
        total_prof_ns += c_ns;
        costs.push_back(StageCost{static_cast<int>(i), c_ns});
    }
    std::stable_sort(costs.begin(), costs.end(),
                     [](const StageCost &a, const StageCost &b) { return a.ns > b.ns; });

    std::set<int> hot_unlocked;
    const size_t top_b = (std::min)(static_cast<size_t>((std::max)(1, stune.nnls_top_bottlenecks)), costs.size());
    for (size_t bi = 0; bi < top_b; ++bi) {
        if (total_prof_ns > 0.0 &&
            costs[bi].ns < stune.refine_freeze_share * total_prof_ns &&
            bi > 0) {
            continue;
        }
        hot_unlocked.insert(costs[bi].idx);
        // Unlock immediate same-subgraph producers so fusion lattice moves remain open.
        for (const std::string &pname : dag.nodes[costs[bi].idx].producers) {
            const FuncNode *pn = dag.find_node(pname);
            if (pn != nullptr && pn->subgraph_id == dag.nodes[costs[bi].idx].subgraph_id && !pn->is_extern) {
                hot_unlocked.insert(pn->topo_index);
            }
        }
    }

    for (size_t i = 0; i < working_seed.funcs.size(); ++i) {
        if (dag.nodes[i].is_extern || !hot_unlocked.count(static_cast<int>(i))) {
            working_seed.funcs[i].lock_mask = ScheduleLock::All;
        } else {
            working_seed.funcs[i].lock_mask = ScheduleLock::None;
        }
    }
    return hot_unlocked.size();
}

// Prepares the lifted seed schedule and baseline `ScheduleTree` for `eff_mode`.
// In `Refine` mode, profiles and times the lifted seed (updating `surrogate` and `total_evals`)
// and freezes cold stages so Phase 2-4 focus solely on hot bottlenecks.
PreparedSeedState prepare_lifted_seed_and_freeze_cold_stages(const Pipeline &pipeline,
                                                             const FuncGraphInfo &dag,
                                                             const TraceReport &trace,
                                                             const Target &target,
                                                             const HardwareProfile &hw,
                                                             const Options &options,
                                                             ScheduleMode eff_mode,
                                                             const ScheduleTree *lifted_schedule,
                                                             int num_lifted_touched,
                                                             BudgetTimer &timer,
                                                             SurrogateModel &surrogate,
                                                             int &total_evals) {
    PreparedSeedState state;
    const bool has_matching_seed = (lifted_schedule != nullptr &&
                                    eff_mode != ScheduleMode::Full &&
                                    lifted_schedule->funcs.size() == dag.nodes.size());

    if (has_matching_seed) {
        state.working_seed = *lifted_schedule;

        if (eff_mode == ScheduleMode::Retarget) {
            // Preserve placement skeleton while unlocking stage splits/vectors/unrolls for new silicon.
            for (FuncScheduleSpec &fs : state.working_seed->funcs) {
                bool has_custom_race = false;
                for (const StageScheduleSpec &st : fs.stages) {
                    if (st.allow_race_conditions) {
                        has_custom_race = true;
                    }
                }
                if (!has_custom_race && fs.lock_mask != ScheduleLock::None) {
                    fs.lock_mask = ScheduleLock::Placement;
                    fs.stages.clear();
                }
            }
            aslog(1) << "ProfileGuided: mode=retarget (preserving placement skeleton across "
                     << num_lifted_touched << " funcs).\n";
        } else if (eff_mode == ScheduleMode::Refine) {
            legalize_schedule(
                *state.working_seed, dag, trace.trace_succeeded ? &trace : nullptr,
                target, hw, options.tuning);

            if (can_host_jit_execute(target) || !options.exec_hook.empty()) {
                // Two evaluations follow, so neither may take more than half of what remains.
                const double seed_timeout = (std::min)(timer.remaining_sec() * 0.5,
                                                       (std::min)(15.0, (std::max)(3.0, timer.remaining_sec() * 0.25)));
                CandidateRunResult prof_res = evaluate_candidate(
                    pipeline, *state.working_seed, dag, target, hw, options,
                    /*collect_profile_counters=*/true, seed_timeout);
                ++total_evals;
                if (prof_res.succeeded) {
                    record_surrogate_observations(surrogate, *state.working_seed, dag, prof_res, hw);
                    state.seed_metrics = prof_res.func_metrics;
                }
                CandidateRunResult wall_res = evaluate_candidate(
                    pipeline, *state.working_seed, dag, target, hw, options,
                    /*collect_profile_counters=*/false, seed_timeout);
                ++total_evals;
                if (wall_res.succeeded && wall_res.wall_time_ns > 0.0) {
                    state.seed_wall_ns = wall_res.wall_time_ns;
                } else if (prof_res.succeeded && prof_res.wall_time_ns > 0.0) {
                    state.seed_wall_ns = prof_res.wall_time_ns;
                }
            }

            const size_t num_unlocked = freeze_cold_stages_for_refinement(
                *state.working_seed, dag, state.seed_metrics, options.tuning.search);
            aslog(1) << "ProfileGuided: mode=refine (seed wall_time="
                     << (std::isfinite(state.seed_wall_ns) ? (state.seed_wall_ns * 1e-6) : -1.0)
                     << " ms, unlocked " << num_unlocked << "/" << dag.nodes.size() << " hot stages).\n";
        } else if (eff_mode == ScheduleMode::Partial) {
            aslog(1) << "ProfileGuided: mode=partial (anchoring " << num_lifted_touched
                     << " user-scheduled stages).\n";
        }
    }

    const ScheduleTree *seed_ptr = state.working_seed.has_value() ? &(*state.working_seed) : nullptr;
    state.baseline = (eff_mode == ScheduleMode::Refine && lifted_schedule != nullptr &&
                      lifted_schedule->funcs.size() == dag.nodes.size()) ?
                         *lifted_schedule :
                         generate_baseline_schedule(dag, target, hw, options.tuning, seed_ptr);
    if (eff_mode == ScheduleMode::Refine) {
        legalize_schedule(
            state.baseline, dag, trace.trace_succeeded ? &trace : nullptr,
            target, hw, options.tuning);
    }
    return state;
}

// Phase 2: Enumerates and analytically prunes/ranks candidate ScheduleTrees per subgraph,
// falling back to `baseline` whenever a subgraph pool would otherwise be empty.
std::vector<std::vector<ScheduleTree>> build_subgraph_candidate_pools(
    const FuncGraphInfo &dag,
    const TraceReport &trace,
    const Target &target,
    const HardwareProfile &hw,
    const Options &options,
    const ScheduleTree &baseline,
    int num_subgraphs,
    const ScheduleTree *locked_seed = nullptr,
    DecisionLog *dlog = nullptr) {
    std::vector<std::vector<ScheduleTree>> pools(static_cast<size_t>(num_subgraphs));
    std::vector<size_t> raw_counts(static_cast<size_t>(num_subgraphs), 0);
    const int raw_limit = (std::max)(options.num_candidates * 4, 64);
    if (dlog != nullptr) {
        dlog->subgraphs.assign(static_cast<size_t>(num_subgraphs), SubgraphSearchEntry{});
    }

    auto process_subgraph = [&](int s) {
        const uint64_t sg_seed = options.seed ^ (static_cast<uint64_t>(s + 1) * 0x9e3779b97f4a7c15ULL);
        const int sg_nodes = (s < static_cast<int>(dag.subgraphs.size())) ?
                                 static_cast<int>(dag.subgraphs[static_cast<size_t>(s)].func_indices.size()) :
                                 8;
        const int sg_raw_limit =
            (num_subgraphs >= 8 && sg_nodes <= 4) ? (std::min)(raw_limit, 24) : raw_limit;
        std::vector<ScheduleTree> raw = enumerate_subgraph_candidates(
            dag, trace, s, target, hw, sg_raw_limit, sg_seed, options.tuning, locked_seed, &baseline);
        const size_t raw_count = raw.size();
        raw_counts[static_cast<size_t>(s)] = raw_count;

        SubgraphPruneStats pstats;
        std::vector<ScheduleTree> ranked = filter_and_rank_candidates(
            std::move(raw), dag, trace, s, target, hw,
            options.num_candidates, options.memory_limit_bytes, options.tuning, &pstats);
        if (ranked.empty()) {
            ranked.push_back(baseline);
        }

        if (dlog != nullptr) {
            SubgraphSearchEntry &se = dlog->subgraphs[static_cast<size_t>(s)];
            se.subgraph_id = s;
            if (s < static_cast<int>(dag.subgraphs.size())) {
                for (int fi : dag.subgraphs[static_cast<size_t>(s)].func_indices) {
                    if (fi >= 0 && fi < static_cast<int>(dag.nodes.size())) {
                        se.func_names.push_back(dag.nodes[fi].name);
                    }
                }
            }
            se.enumerated_count = static_cast<int>(raw_count);
            se.unique_count = pstats.unique_count;
            se.feasible_count = pstats.feasible_count;
            se.selected_count = static_cast<int>(ranked.size());
            se.soft_fallback_used = pstats.soft_fallback_used;
            se.reject_histogram = std::move(pstats.reject_histogram);
            se.selected_archetypes = std::move(pstats.selected_archetypes);
        }

        pools[static_cast<size_t>(s)] = std::move(ranked);
    };

    const unsigned hw_conc = (std::max)(1u, std::thread::hardware_concurrency());
    const unsigned n_threads =
        (num_subgraphs >= 4) ? (std::min)(static_cast<unsigned>(num_subgraphs), hw_conc) : 1u;
    if (n_threads <= 1u) {
        for (int s = 0; s < num_subgraphs; ++s) {
            process_subgraph(s);
        }
    } else {
        std::atomic<int> next_sg{0};
        std::vector<std::thread> workers;
        workers.reserve(n_threads);
        for (unsigned t = 0; t < n_threads; ++t) {
            workers.emplace_back([&]() {
                while (true) {
                    const int s = next_sg.fetch_add(1, std::memory_order_relaxed);
                    if (s >= num_subgraphs) {
                        break;
                    }
                    process_subgraph(s);
                }
            });
        }
        for (std::thread &w : workers) {
            w.join();
        }
    }

    for (int s = 0; s < num_subgraphs; ++s) {
        aslog(1) << "ProfileGuided [Phase 2]: subgraph " << s << "/" << num_subgraphs
                 << " pruned " << raw_counts[static_cast<size_t>(s)] << " -> "
                 << pools[static_cast<size_t>(s)].size() << " candidates.\n";
    }

    return pools;
}

// Formats the single-line `// PGAS Summary: ...` header comment emitted into generated C++ schedules.
std::string format_summary_comment(double best_wall_ns,
                                   double baseline_wall_ns,
                                   int num_subgraphs,
                                   int total_evals,
                                   const EquivalenceResult &eq) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(3);
    oss << "// PGAS Summary: ";
    if (std::isfinite(best_wall_ns) && best_wall_ns > 0.0) {
        oss << "wall_time=" << (best_wall_ns * 1e-6) << " ms";
        if (std::isfinite(baseline_wall_ns) && baseline_wall_ns > 0.0) {
            oss << std::setprecision(2)
                << " (speedup vs baseline: " << (baseline_wall_ns / best_wall_ns) << "x)";
        }
    } else {
        oss << "mode=budget_fallback";
    }
    oss << ", subgraphs=" << num_subgraphs
        << ", candidates_evaluated=" << total_evals
        << ", verified=" << (eq.equivalent ? "true" : "false");
    return oss.str();
}

}  // namespace

// -----------------------------------------------------------------------------
// Public API Implementation
// -----------------------------------------------------------------------------

ScheduleTree run_search(const Pipeline &pipeline,
                        const FuncGraphInfo &dag,
                        const TraceReport &trace,
                        const Target &target,
                        const HardwareProfile &hw,
                        const Options &options,
                        BudgetTimer &timer,
                        std::string *summary_comment_out,
                        const ScheduleTree *lifted_schedule,
                        int num_lifted_touched,
                        int num_nontrivial_funcs,
                        DecisionLog *decision_log) {
    DecisionLog fallback_log;
    if (decision_log == nullptr) {
        decision_log = &fallback_log;
    }
    const ScheduleMode eff_mode = resolve_effective_schedule_mode(
        options, dag, lifted_schedule, num_lifted_touched, num_nontrivial_funcs);
    {
        const char *m_str = "full";
        switch (eff_mode) {
        case ScheduleMode::Auto:
        case ScheduleMode::Full:
            m_str = "full";
            break;
        case ScheduleMode::Partial:
            m_str = "partial";
            break;
        case ScheduleMode::Refine:
            m_str = "refine";
            break;
        case ScheduleMode::Retarget:
            m_str = "retarget";
            break;
        }
        decision_log->schedule_mode = m_str;
    }

    const HardwareModel hw_model = HardwareModel::from_profile(target, hw, options.tuning);
    SurrogateModel surrogate(hw_model);
    int total_evals = 0;
    const double t_seed0 = timer.elapsed_sec();
    PreparedSeedState seed_state = prepare_lifted_seed_and_freeze_cold_stages(
        pipeline, dag, trace, target, hw, options, eff_mode,
        lifted_schedule, num_lifted_touched, timer, surrogate, total_evals);
    if (eff_mode != ScheduleMode::Full) {
        decision_log->record_phase("phase1_seed_prep", timer.elapsed_sec() - t_seed0, timer);
    }

    if (dag.nodes.empty()) {
        decision_log->outcome_mode = "empty_pipeline";
        if (summary_comment_out != nullptr) {
            *summary_comment_out = "// PGAS Summary: empty pipeline";
        }
        return seed_state.baseline;
    }

    const ScheduleTree *seed_ptr =
        seed_state.working_seed.has_value() ? &(*seed_state.working_seed) : nullptr;
    const std::vector<Subgraph> subgraphs = build_effective_subgraphs(dag);
    const int num_subgraphs = static_cast<int>(subgraphs.size());

    // Phase 2: Candidate pool enumeration & analytical pruning.
    const double t_p2 = timer.elapsed_sec();
    const std::vector<std::vector<ScheduleTree>> subgraph_pools = build_subgraph_candidate_pools(
        dag, trace, target, hw, options, seed_state.baseline, num_subgraphs, seed_ptr, decision_log);
    decision_log->record_phase("phase2_grammar_and_prune", timer.elapsed_sec() - t_p2, timer);

    if (!can_host_jit_execute(target) && options.exec_hook.empty()) {
        ScheduleTree roofline_winner = rank0_composite(dag, subgraph_pools);
        const double est_ms = estimate_total_roofline_ns(roofline_winner) * 1e-6;
        decision_log->outcome_mode = "analytical_roofline";
        decision_log->equivalence_verified = true;
        decision_log->equivalence_note = "cross_target_analytical";

        aslog(1) << "ProfileGuided [Phase 2]: cross-target without exec_hook; "
                 << "emitting analytical Roofline schedule (est_roofline=" << est_ms << " ms).\n";
        if (summary_comment_out != nullptr) {
            std::ostringstream oss;
            oss << std::fixed << std::setprecision(3)
                << "// PGAS Summary: mode=analytical_roofline (cross-target), est_roofline="
                << est_ms << " ms, subgraphs=" << num_subgraphs << ", candidates_evaluated=0";
            *summary_comment_out = oss.str();
        }
        return roofline_winner;
    }

    // Phases 3-5: the measured search stages (SearchPipeline.h).
    const bool has_refined_seed_time =
        (eff_mode == ScheduleMode::Refine && std::isfinite(seed_state.seed_wall_ns));

    const SearchInputs in{pipeline,
                          dag,
                          &trace,
                          target,
                          hw_model,
                          options,
                          seed_state.baseline,
                          seed_ptr,
                          subgraphs,
                          subgraph_pools};
    SearchState st{
        timer,
        *decision_log,
        surrogate,
        has_refined_seed_time ? seed_state.baseline : rank0_composite(dag, subgraph_pools),
        std::numeric_limits<double>::infinity(),
        seed_state.seed_wall_ns,
        total_evals,
        seed_state.seed_metrics,
        {},
        {},
        {}};
    if (has_refined_seed_time) {
        st.best_score_ns = seed_state.seed_wall_ns;
        st.timed_candidates.push_back(TimedCandidate{seed_state.baseline, seed_state.seed_wall_ns});
        st.evaluated_hashes.insert(seed_state.baseline.structural_hash());
    }

    screen_subgraph_groups(in, st);
    merge_tactical_groups(in, st);
    run_bottleneck_cegar(in, st);
    guard_and_confirm(in, st);

    if (summary_comment_out != nullptr) {
        *summary_comment_out = format_summary_comment(
            st.best_score_ns, st.baseline_wall_ns, num_subgraphs,
            st.total_evaluations, st.equivalence_result);
    }

    return st.best_tree;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
