#ifndef HALIDE_PGAS_REMOTE_HOOK_H
#define HALIDE_PGAS_REMOTE_HOOK_H

#include "DAGAnalyzer.h"
#include "HardwareProfile.h"
#include "PGASOptions.h"
#include "SandboxedRunner.h"
#include "ScheduleTree.h"

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

// Cross-compiles a candidate schedule to a static object/header bundle in a temporary
// directory and invokes `options.exec_hook <bundle_dir> <result_file> <timeout_sec>`,
// parsing the returned JSON/key-value CandidateRunResult telemetry.
CandidateRunResult evaluate_candidate_via_remote_hook(const Pipeline &pipeline,
                                                      const ScheduleTree &candidate,
                                                      const DAGInfo &dag,
                                                      const Target &target,
                                                      const HardwareProfile &hw,
                                                      const PGASOptions &options,
                                                      bool collect_profile_counters,
                                                      double timeout_sec);

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PGAS_REMOTE_HOOK_H
