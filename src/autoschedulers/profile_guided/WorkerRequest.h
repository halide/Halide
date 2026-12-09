#ifndef HALIDE_PROFILE_GUIDED_WORKER_REQUEST_H
#define HALIDE_PROFILE_GUIDED_WORKER_REQUEST_H

#include "HardwareProfile.h"
#include "Options.h"
#include "ScheduleTree.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Line-oriented `key=value` text shared by worker requests and `CandidateRunResult`. Values are
// single-line: `escape_line` encodes `\`, newline, carriage return and tab as two-character escapes.
std::string escape_line(const std::string &s);
std::string unescape_line(const std::string &s);
std::string trim_ws(const std::string &s);
bool parse_bool_val(const std::string &v);
int parse_int_val(const std::string &v, int fallback = 0);
int64_t parse_i64_val(const std::string &v, int64_t fallback = 0);
uint64_t parse_u64_val(const std::string &v, uint64_t fallback = 0);
// Also accepts `inf`, `-inf` and `nan` as printed by `std::ostream`.
double parse_double_val(const std::string &v, double fallback = 0.0);

// One `pgas_worker_request_v1` message: everything `halide_profile_guided_worker` needs, besides
// the `.hlpipe` itself, to evaluate a candidate in process.
struct WorkerRequest {
    Target target;
    HardwareProfile hw;
    // Only the fields the worker reads are transmitted; parsing forces `SandboxMode::InProcess`.
    Options options;
    bool collect_profile_counters = false;
    int isolated_subgraph_id = -1;
    std::optional<ScheduleTree> candidate;
    // `param.*=...` lines (see `encode_parameter_records`), carried verbatim.
    std::string param_records;
};

// Encodes the constraints, estimates, alignment and bound scalar values of `ext_params` as
// `param.*` lines, because `.hlpipe` omits external Parameter metadata.
std::string encode_parameter_records(const std::map<std::string, Parameter> &ext_params);

// Restores `param.*` lines produced by `encode_parameter_records` onto the matching `params`.
void apply_parameter_records(const std::string &records, std::map<std::string, Parameter> &params);

// A target with unknowns is resolved to the host before encoding.
std::string encode_worker_request(const WorkerRequest &req);

// A missing target resolves to the host, a missing hardware profile is probed for the target.
WorkerRequest parse_worker_request(const std::string &text);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_WORKER_REQUEST_H
