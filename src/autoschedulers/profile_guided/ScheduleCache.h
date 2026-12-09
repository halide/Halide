#ifndef HALIDE_PROFILE_GUIDED_SCHEDULE_CACHE_H
#define HALIDE_PROFILE_GUIDED_SCHEDULE_CACHE_H

#include "Analyzer.h"
#include "HardwareProfile.h"
#include "Options.h"
#include "ScheduleTree.h"
#include "Sha256Hasher.h"

#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Computes deterministic content-addressed key over Halide version, the PGAS plugin binary's
// SHA-256, Target, HardwareProfile JSON, serialized pipeline IR (or structural fallback),
// ArgumentEstimates, and schedule-affecting Options.
std::string compute_cache_key(const Pipeline &pipeline,
                              const Target &target,
                              const HardwareProfile &hw,
                              const Options &options);

bool try_load_cached_schedule(const std::string &cache_dir,
                              const std::string &cache_key,
                              ScheduleTree *out_tree,
                              std::string *out_schedule_source);

void store_cached_schedule(const std::string &cache_dir,
                           const std::string &cache_key,
                           const ScheduleTree &tree,
                           const std::string &schedule_source);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SCHEDULE_CACHE_H
