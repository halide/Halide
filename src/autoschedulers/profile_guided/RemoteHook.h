#ifndef HALIDE_PROFILE_GUIDED_REMOTE_HOOK_H
#define HALIDE_PROFILE_GUIDED_REMOTE_HOOK_H

#include "Analyzer.h"
#include "HardwareProfile.h"
#include "Options.h"
#include "SandboxedRunner.h"
#include "ScheduleTree.h"

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Cross-compiles a candidate schedule to a static object/header bundle in a temporary
// directory and invokes `options.exec_hook <bundle_dir> <result_file> <timeout_sec>`,
// parsing the returned JSON/key-value CandidateRunResult telemetry.
CandidateRunResult evaluate_candidate_via_remote_hook(const Pipeline &pipeline,
                                                      const ScheduleTree &candidate,
                                                      const FuncGraphInfo &dag,
                                                      const Target &target,
                                                      const HardwareProfile &hw,
                                                      const Options &options,
                                                      bool collect_profile_counters,
                                                      double timeout_sec);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_REMOTE_HOOK_H
