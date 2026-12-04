#ifndef HALIDE_PGAS_SCHEDULE_CACHE_H
#define HALIDE_PGAS_SCHEDULE_CACHE_H

#include "DAGAnalyzer.h"
#include "HardwareProfile.h"
#include "PGASOptions.h"
#include "ScheduleTree.h"
#include "Sha256Hasher.h"

#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

// Computes deterministic content-addressed key over Halide version, Target,
// HardwareProfile JSON, serialized pipeline IR (or structural fallback),
// ArgumentEstimates, and schedule-affecting PGASOptions.
std::string compute_cache_key(const Pipeline &pipeline,
                              const Target &target,
                              const HardwareProfile &hw,
                              const PGASOptions &options);

bool try_load_cached_schedule(const std::string &cache_dir,
                              const std::string &cache_key,
                              ScheduleTree *out_tree,
                              std::string *out_schedule_source);

void store_cached_schedule(const std::string &cache_dir,
                           const std::string &cache_key,
                           const ScheduleTree &tree,
                           const std::string &schedule_source);

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PGAS_SCHEDULE_CACHE_H
