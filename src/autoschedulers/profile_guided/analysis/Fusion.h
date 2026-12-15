#ifndef HALIDE_PROFILE_GUIDED_ANALYSIS_FUSION_H
#define HALIDE_PROFILE_GUIDED_ANALYSIS_FUSION_H

#include "Config.h"
#include "analysis/Analyzer.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"

#include <cstdint>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Chooses structural cuts (`FuncNode::is_structural_cut` / `cut_reason`) with a single
// reverse-topological pass of rules over `dag.nodes`, followed on GPU by splitting oversized
// subgraphs. Rules cover semantic boundaries Halide requires (outputs, extern stages, global
// scatters, pure-dim-free recurrences), data-dependent gathers, multi-scale pyramid boundaries,
// coarse upsample sources, tiny invariant tables, and a large-graph compile-budget cut.
void solve_fusion_cuts(const Target &target,
                       const HardwareProfile &hw,
                       const TuningConfig &tuning,
                       FuncGraphInfo &dag);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_ANALYSIS_FUSION_H
