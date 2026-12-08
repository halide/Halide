#ifndef HALIDE_PROFILE_GUIDED_RULE_LEGALITY_H
#define HALIDE_PROFILE_GUIDED_RULE_LEGALITY_H

#include "RuleHelpers.h"

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Returns true when `node` requires a mandatory `ComputeRoot` buffer boundary under Halide semantics
// (`pipeline_output`, `extern_stage`, `pyramid_octave >= 1`, `multiscale_boundary`, `histogram_scatter`,
// 0D `sequential_recurrence`, or `data_dependent_gather`). Soft multi-consumer / large-DAG cuts return false.
bool is_hard_semantic_cut_node(const FuncNode &node);

// Pairs independent sibling stages sharing common producers via compute_with.
void try_apply_sibling_compute_with(ScheduleTree &tree,
                                    const DAGInfo &dag,
                                    const TraceReport *trace,
                                    const Subgraph &sg);

// Builds a guaranteed-legal standalone ComputeRoot schedule for a single FuncNode.
FuncScheduleSpec build_safe_root_func_spec(const FuncNode &node,
                                           const TraceReport *trace,
                                           const Target &target,
                                           const HardwareProfile &hw,
                                           const GrammarTuningConfig &gtune = GrammarTuningConfig{});

// Rule 4: Hardware Binding & Legality Validator/Repairer across the full ScheduleTree.
void apply_rule4_hardware_binding_and_legality(ScheduleTree &tree,
                                               const DAGInfo &dag,
                                               const TraceReport *trace,
                                               const Target &target,
                                               const HardwareProfile &hw,
                                               const GrammarTuningConfig &gtune = GrammarTuningConfig{});

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_RULE_LEGALITY_H
