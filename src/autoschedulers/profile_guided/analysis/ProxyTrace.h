#ifndef HALIDE_PROFILE_GUIDED_ANALYSIS_PROXY_TRACE_H
#define HALIDE_PROFILE_GUIDED_ANALYSIS_PROXY_TRACE_H

#include "Config.h"
#include "analysis/Analyzer.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct FuncTraceSummary {
    std::vector<int64_t> observed_min;
    std::vector<int64_t> observed_extent;
    double empirical_reuse_per_store = 1.0;
    int inner_load_stride_abs = 1;
    bool has_non_monotonic_access = false;
};

struct TraceReport {
    bool trace_succeeded = false;
    std::vector<int32_t> proxy_output_extents;
    std::map<std::string, FuncTraceSummary> func_summaries;
};

// Runs Phase 1 single-pass proxy tracing and refines dynamic bounds/reuse in `dag`.
TraceReport run_proxy_trace(const Pipeline &pipeline,
                            const Options &options,
                            FuncGraphInfo &dag);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_ANALYSIS_PROXY_TRACE_H
