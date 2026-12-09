#include "IsoSearch.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <unordered_map>
#include <utility>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

struct IsoHash64 {
    uint64_t state = 14695981039346656037ULL;

    void mix_u64(uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            state ^= static_cast<uint64_t>((v >> (i * 8)) & 0xffU);
            state *= 1099511628211ULL;
        }
    }

    void mix_i64(int64_t v) {
        mix_u64(static_cast<uint64_t>(v));
    }
};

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
    IsoHash64 h;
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
            // Choose the largest-domain subgraph in the class as canonical representative so
            // profiler sample signal is maximized during empirical evaluation.
            auto sg_pts = [&](int idx) -> int64_t {
                int64_t sum = 0;
                for (int fi : subgraphs[idx].func_indices) {
                    if (fi >= 0 && static_cast<size_t>(fi) < dag.nodes.size()) {
                        sum += (std::max)(int64_t{0}, dag.nodes[fi].estimated_root_points);
                    }
                }
                return sum;
            };
            if (sg_pts(s) > sg_pts(g.representative_sg)) {
                g.representative_sg = s;
            }
        }
    }
    return groups;
}

int transfer_isomorphic_winner_variant(const FuncGraphInfo &dag,
                                       const Subgraph &rep_sg,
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
            (void)dag;
            const FuncScheduleSpec &rf = rep_winner.funcs[r_fi];
            const FuncScheduleSpec &pf = cand.funcs[p_fi];
            if (rf.placement != pf.placement) dist += 100.0;
            if (rf.memory_type != pf.memory_type) dist += 25.0;
            if (rf.fold_storage.has_value() != pf.fold_storage.has_value()) dist += 20.0;
            const auto has_wrap = [](const FuncScheduleSpec &fs) {
                return std::any_of(fs.virtual_nodes.begin(), fs.virtual_nodes.end(),
                                   [](const VirtualStageSpec &vn) { return vn.kind == VirtualNodeKind::WrapEdge; });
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

ASHABudgetPlan plan_asha_rungs(int pool_size,
                               int requested_candidates,
                               int base_profile_runs,
                               int base_warmup_runs,
                               double available_sec) {
    ASHABudgetPlan plan;
    const int cap = (std::max)(1, (std::min)(pool_size, requested_candidates));
    plan.rung1_candidates = cap;
    plan.rung2_survivors = (std::max)(2, (std::min)(cap, (cap + 2) / 3));
    plan.rung1_profile_runs = (available_sec < 18.0) ? 1 : (std::min)(2, (std::max)(1, base_profile_runs));
    plan.rung1_warmup_runs = (std::min)(1, (std::max)(0, base_warmup_runs));
    plan.rung1_budget_fraction = (available_sec >= 14.0) ? 0.65 : 0.85;
    return plan;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
