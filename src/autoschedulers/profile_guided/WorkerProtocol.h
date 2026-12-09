#ifndef HALIDE_PROFILE_GUIDED_WORKER_PROTOCOL_H
#define HALIDE_PROFILE_GUIDED_WORKER_PROTOCOL_H

#include <cstddef>
#include <cstdint>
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

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_WORKER_PROTOCOL_H
