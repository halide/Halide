#ifndef HALIDE_PROFILE_GUIDED_SCHEDULE_CACHE_H
#define HALIDE_PROFILE_GUIDED_SCHEDULE_CACHE_H

#include "Config.h"
#include "analysis/Analyzer.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"

#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Computes a deterministic SHA-256 cache key over the Halide version, the PGAS plugin binary's
// SHA-256, the normalized Target, the hardware profile (full JSON when loaded from
// `hw_profile_path`, else structural topology only), schedule-affecting Options, the `input_spec`
// file digest, and a canonical text fingerprint of the unscheduled pipeline IR (definitions,
// estimates, parameters, embedded buffers) with auto-generated names replaced by ordinals.
std::string compute_cache_key(const Pipeline &pipeline,
                              const Target &target,
                              const HardwareProfile &hw,
                              const Options &options);

// Loads `<cache_dir>/<cache_key>.pgas` (written by `store_cached_schedule`); returns false, logging
// why at aslog(1), when the entry is missing, corrupted, or written for a different key/format.
bool try_load_cached_schedule(const std::string &cache_dir,
                              const std::string &cache_key,
                              ScheduleTree *out_tree,
                              std::string *out_schedule_source);

// Atomically writes `tree` and `schedule_source` to `<cache_dir>/<cache_key>.pgas` with a SHA-256
// footer; failures are logged at aslog(1) and otherwise ignored.
void store_cached_schedule(const std::string &cache_dir,
                           const std::string &cache_key,
                           const ScheduleTree &tree,
                           const std::string &schedule_source);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SCHEDULE_CACHE_H
