#ifndef HALIDE_PROFILE_GUIDED_SEARCH_HELPERS_H
#define HALIDE_PROFILE_GUIDED_SEARCH_HELPERS_H

// Small helpers shared by SearchDriver and SearchPipeline.

#include "Analyzer.h"
#include "Candidates.h"
#include "HardwareProfile.h"
#include "SandboxedRunner.h"
#include "ScheduleTree.h"
#include "SurrogateModel.h"

#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Combines one schedule per subgraph into a whole-pipeline tree; with no subgraph partition,
// the single entry already covers the whole pipeline.
inline ScheduleTree graft_or_single(const FuncGraphInfo &dag,
                                    const std::vector<ScheduleTree> &per_sg) {
    if (per_sg.empty()) {
        return ScheduleTree{};
    }
    if (dag.subgraphs.empty()) {
        return per_sg[0];
    }
    return graft_subgraph_schedules(dag, per_sg);
}

// The analytical Roofline pick: each subgraph's Phase 2 rank-0 candidate, grafted together.
inline ScheduleTree rank0_composite(const FuncGraphInfo &dag,
                                    const std::vector<std::vector<ScheduleTree>> &subgraph_pools) {
    std::vector<ScheduleTree> per_sg;
    per_sg.reserve(subgraph_pools.size());
    for (const std::vector<ScheduleTree> &pool : subgraph_pools) {
        per_sg.push_back(pool[0]);
    }
    return graft_or_single(dag, per_sg);
}

// Adds one surrogate observation per Func with profiled time in `res`.
inline void record_surrogate_observations(SurrogateModel &surrogate,
                                          const ScheduleTree &candidate,
                                          const FuncGraphInfo &dag,
                                          const CandidateRunResult &res,
                                          const HardwareProfile &hw) {
    for (const FuncNode &node : dag.nodes) {
        const FuncScheduleSpec *spec = candidate.find_func(node.name);
        auto mit = res.func_metrics.find(node.name);
        if (spec != nullptr && mit != res.func_metrics.end() && mit->second.time_ns > 0.0) {
            const double y_ns = mit->second.time_ns + mit->second.device_copy_time_ns;
            const auto coords = SurrogateModel::extract_numeric_coords(*spec);
            surrogate.add_observation(
                SurrogateModel::extract_features(*spec, node, &mit->second, hw),
                y_ns,
                node.name,
                &coords);
        }
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SEARCH_HELPERS_H
