#ifndef HALIDE_PROFILE_GUIDED_RUNNER_PROTOCOL_H
#define HALIDE_PROFILE_GUIDED_RUNNER_PROTOCOL_H

// Wire protocol (length-prefixed frames) and candidate request encoding shared between
// `WorkerPool` and `halide_profile_guided_worker --serve`.

#include "Config.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <sstream>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Wire protocol between the plugin's `WorkerPool` and a persistent `halide_profile_guided_worker --serve`
// process, carried over the worker's stdin/stdout. Every message is a header line
// `<command> <id> <payload_bytes>\n` followed by exactly `payload_bytes` raw bytes.
//
//   pool -> worker   LOAD <key>    payload: "<hlpipe_path>\n<pgas_worker_request_v1 text>"
//                    EVAL <id>     payload: pgas_worker_request_v1 text with one candidate_tree
//                    GO <id>       time the compiled candidate now (the machine is quiet)
//                    SKIP <id>     discard the compiled candidate (budget expired)
//                    QUIT 0
//   worker -> pool   LOADED <key> / LOADFAIL <key> (payload: error)
//                    READY <id>    compiled; blocked until GO or SKIP
//                    RESULT <id>   payload: CandidateRunResult::serialize_text()
// Exit status of a worker whose memory watchdog tripped; the pool reports it as out of memory.
constexpr int kWorkerOomExitStatus = 78;

// Memory a worker may use beyond `memory_limit_bytes` for JIT compilation and runtime state.
constexpr uint64_t kJitHeadroomBytes = 512ULL << 20;

struct WorkerFrame {
    std::string command;
    uint64_t id = 0;
    std::string payload;
};

inline std::string encode_worker_frame(const std::string &command, uint64_t id,
                                       const std::string &payload = std::string()) {
    return command + " " + std::to_string(id) + " " + std::to_string(payload.size()) + "\n" + payload;
}

// Incremental decoder: append raw bytes as they arrive, then pop complete frames.
class WorkerFrameDecoder {
public:
    void append(const char *data, size_t n) {
        buf_.append(data, n);
    }

    // Returns false until a whole frame is buffered. A malformed header yields command "BAD".
    bool pop(WorkerFrame *out) {
        const size_t nl = buf_.find('\n');
        if (nl == std::string::npos) {
            return false;
        }
        std::istringstream header(buf_.substr(0, nl));
        std::string command;
        uint64_t id = 0;
        size_t bytes = 0;
        if (!(header >> command >> id >> bytes)) {
            buf_.clear();
            *out = WorkerFrame{"BAD", 0, std::string()};
            return true;
        }
        if (buf_.size() < nl + 1 + bytes) {
            return false;
        }
        *out = WorkerFrame{command, id, buf_.substr(nl + 1, bytes)};
        buf_.erase(0, nl + 1 + bytes);
        return true;
    }

private:
    std::string buf_;
};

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

#endif  // HALIDE_PROFILE_GUIDED_RUNNER_PROTOCOL_H
