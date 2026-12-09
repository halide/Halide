#include "Analyzer.h"
#include "HardwareProfile.h"
#include "Options.h"
#include "SandboxedRunner.h"
#include "ScheduleTree.h"
#include "TraceAnalyzer.h"
#include "WorkerProtocol.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <locale>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#ifdef _MSC_VER
#include <crtdbg.h>
#endif
#else
#include <cerrno>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <sys/event.h>
#include <sys/time.h>
#endif
#endif

namespace {

using namespace Halide;
using namespace Halide::Internal;
using namespace Halide::Internal::Autoscheduler::ProfileGuided;

// Unescapes `\\`, `\n`, `\r`, and `\t` sequences encoded in single-line worker request fields.
std::string unescape_line(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '\\' || i + 1 >= s.size()) {
            out.push_back(s[i]);
            continue;
        }
        ++i;
        switch (s[i]) {
        case '\\':
            out.push_back('\\');
            break;
        case 'n':
            out.push_back('\n');
            break;
        case 'r':
            out.push_back('\r');
            break;
        case 't':
            out.push_back('\t');
            break;
        default:
            out.push_back(s[i]);
            break;
        }
    }
    return out;
}

std::string trim_ws(const std::string &s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) {
        ++b;
    }
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) {
        --e;
    }
    return s.substr(b, e - b);
}

bool parse_bool_val(const std::string &v) {
    const std::string t = trim_ws(v);
    return t == "1" || t == "true" || t == "TRUE" || t == "True";
}

int parse_int_val(const std::string &v, int fallback = 0) {
    std::istringstream iss(trim_ws(v));
    iss.imbue(std::locale::classic());
    int out = fallback;
    return (iss >> out) ? out : fallback;
}

int64_t parse_i64_val(const std::string &v, int64_t fallback = 0) {
    std::istringstream iss(trim_ws(v));
    iss.imbue(std::locale::classic());
    int64_t out = fallback;
    return (iss >> out) ? out : fallback;
}

uint64_t parse_u64_val(const std::string &v, uint64_t fallback = 0) {
    std::istringstream iss(trim_ws(v));
    iss.imbue(std::locale::classic());
    uint64_t out = fallback;
    return (iss >> out) ? out : fallback;
}

double parse_double_val(const std::string &v, double fallback = 0.0) {
    std::istringstream iss(trim_ws(v));
    iss.imbue(std::locale::classic());
    double out = fallback;
    return (iss >> out) ? out : fallback;
}

// Decodes an `i:<int64>`, `u:<uint64>`, or `f:<double>` wire literal into a typed constant `Expr` matching `t`.
Expr decode_const_expr_for_type(const Type &t, const std::string &encoded) {
    if (encoded.size() < 3 || encoded[1] != ':') {
        return Expr();
    }
    const char kind = encoded[0];
    const std::string payload = encoded.substr(2);
    if (kind == 'i') {
        const int64_t v = parse_i64_val(payload);
        if (t.is_int()) return IntImm::make(t, v);
        if (t.is_uint()) return UIntImm::make(t, static_cast<uint64_t>(v));
        if (t.is_float()) return FloatImm::make(t, static_cast<double>(v));
        return Expr();
    }
    if (kind == 'u') {
        const uint64_t v = parse_u64_val(payload);
        if (t.is_uint()) return UIntImm::make(t, v);
        if (t.is_int()) return IntImm::make(t, static_cast<int64_t>(v));
        if (t.is_float()) return FloatImm::make(t, static_cast<double>(v));
        return Expr();
    }
    if (kind == 'f') {
        const double v = parse_double_val(payload);
        if (t.is_float()) return FloatImm::make(t, v);
        if (t.is_int()) return IntImm::make(t, static_cast<int64_t>(v));
        if (t.is_uint()) return UIntImm::make(t, static_cast<uint64_t>(v));
        return Expr();
    }
    return Expr();
}

// Decodes an `i:`, `u:`, or `f:` wire value and binds it directly onto scalar `Parameter` `p`.
void bind_decoded_scalar_value(Parameter &p, const std::string &encoded) {
    if (!p.defined() || p.is_buffer() || encoded.size() < 3 || encoded[1] != ':') {
        return;
    }
    const Type t = p.type();
    const char kind = encoded[0];
    const std::string payload = encoded.substr(2);
    halide_scalar_value_t sv{};

    if (t.is_int()) {
        const int64_t v = (kind == 'f') ? static_cast<int64_t>(parse_double_val(payload)) :
                                          parse_i64_val(payload);
        switch (t.bits()) {
        case 8:
            sv.u.i8 = static_cast<int8_t>(v);
            break;
        case 16:
            sv.u.i16 = static_cast<int16_t>(v);
            break;
        case 32:
            sv.u.i32 = static_cast<int32_t>(v);
            break;
        case 64:
            sv.u.i64 = v;
            break;
        default:
            return;
        }
        p.set_scalar(t, sv);
        return;
    }

    if (t.is_uint()) {
        const uint64_t v = (kind == 'f') ? static_cast<uint64_t>(parse_double_val(payload)) :
                                           parse_u64_val(payload);
        switch (t.bits()) {
        case 1:
            sv.u.b = (v != 0);
            break;
        case 8:
            sv.u.u8 = static_cast<uint8_t>(v);
            break;
        case 16:
            sv.u.u16 = static_cast<uint16_t>(v);
            break;
        case 32:
            sv.u.u32 = static_cast<uint32_t>(v);
            break;
        case 64:
            sv.u.u64 = v;
            break;
        default:
            return;
        }
        p.set_scalar(t, sv);
        return;
    }

    if (t.is_float()) {
        const double v = parse_double_val(payload);
        if (t.bits() == 16) {
            sv.u.u16 = t.is_bfloat() ? bfloat16_t(static_cast<float>(v)).to_bits() :
                                       float16_t(static_cast<float>(v)).to_bits();
        } else if (t.bits() == 32) {
            sv.u.f32 = static_cast<float>(v);
        } else if (t.bits() == 64) {
            sv.u.f64 = v;
        } else {
            return;
        }
        p.set_scalar(t, sv);
    }
}

struct WorkerRequest {
    Target target;
    HardwareProfile hw;
    Options options;
    std::vector<ScheduleTree> candidates;
    bool collect_profile_counters = false;
    int isolated_subgraph_id = -1;
    std::vector<std::pair<std::string, std::string>> param_records;
};

// Applies a single `opt.<opt_key>=<val>` line from the worker wire format into `*options`.
void parse_worker_option_field(const std::string &opt_key,
                               const std::string &val,
                               Options *options) {
    if (opt_key == "schedule_mode") {
        const int sm = parse_int_val(val, 0);
        if (sm >= 0 && sm <= 4) {
            options->schedule_mode = static_cast<ScheduleMode>(sm);
        }
    } else if (opt_key == "hw_profile_path") {
        options->hw_profile_path = unescape_line(val);
    } else if (opt_key == "config_path") {
        options->config_path = unescape_line(val);
    } else if (opt_key == "tuning_json") {
        const std::string tj = unescape_line(val);
        if (!tj.empty()) {
            options->tuning = TuningConfig::parse_json(tj);
        }
    } else if (opt_key == "budget_sec") {
        options->budget_sec = parse_double_val(val, 60.0);
    } else if (opt_key == "profile_runs") {
        options->profile_runs = parse_int_val(val, 5);
    } else if (opt_key == "warmup_runs") {
        options->warmup_runs = parse_int_val(val, 2);
    } else if (opt_key == "num_candidates") {
        options->num_candidates = parse_int_val(val, 24);
    } else if (opt_key == "input_spec") {
        options->input_spec = unescape_line(val);
    } else if (opt_key == "cache_dir") {
        options->cache_dir = unescape_line(val);
    } else if (opt_key == "strict_determinism") {
        options->strict_determinism = parse_bool_val(val);
    } else if (opt_key == "seed") {
        options->seed = parse_u64_val(val, 1337);
    } else if (opt_key == "memory_limit_bytes") {
        options->memory_limit_bytes = parse_u64_val(val, 0);
    } else if (opt_key == "compile_specializations") {
        options->compile_specializations = parse_bool_val(val);
    }
}

// Parses a `pgas_worker_request_v1` payload into a resolved `WorkerRequest` forced to `SandboxMode::InProcess`.
WorkerRequest parse_worker_request(const std::string &req_text) {
    WorkerRequest req;
    req.options.sandbox_mode = SandboxMode::InProcess;

    std::string target_str;
    std::string hw_json;
    std::vector<std::string> tree_strs;

    std::istringstream iss(req_text);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty() || line[0] == '#' || line == "pgas_worker_request_v1") {
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string key = line.substr(0, eq);
        const std::string val = line.substr(eq + 1);

        if (starts_with(key, "opt.")) {
            parse_worker_option_field(key.substr(4), val, &req.options);
        } else if (starts_with(key, "param.")) {
            req.param_records.emplace_back(key, val);
        } else if (key == "target") {
            target_str = unescape_line(val);
        } else if (key == "collect_profile_counters") {
            req.collect_profile_counters = parse_bool_val(val);
        } else if (key == "isolated_subgraph_id") {
            req.isolated_subgraph_id = parse_int_val(val, -1);
        } else if (key == "hw_json") {
            hw_json = unescape_line(val);
        } else if (key == "candidate_tree") {
            tree_strs.push_back(unescape_line(val));
        }
    }

    req.target = target_str.empty() ? get_host_target() : Target(target_str);
    req.hw = hw_json.empty() ? HardwareProfile::probe_for_target(req.target) :
                               HardwareProfile::parse_json(hw_json);
    req.candidates.reserve(tree_strs.size());
    for (const std::string &ts : tree_strs) {
        req.candidates.push_back(ScheduleTree::deserialize_text(ts));
    }
    return req;
}

// Applies a `param.buf_dim.<escaped_name>.<dim>=<10_csv_fields>` constraint/estimate record onto `params`.
void apply_buffer_dim_record(const std::string &rest,
                             const std::string &val,
                             std::map<std::string, Parameter> &params) {
    const size_t dot = rest.rfind('.');
    if (dot == std::string::npos) {
        return;
    }
    const std::string pname = unescape_line(rest.substr(0, dot));
    const int dim = parse_int_val(rest.substr(dot + 1), -1);
    auto it = params.find(pname);
    if (it == params.end() || !it->second.defined() || !it->second.is_buffer() ||
        dim < 0 || dim >= it->second.dimensions()) {
        return;
    }
    const std::vector<std::string> parts = split_string(val, ",");
    if (parts.size() != 10) {
        return;
    }

    Parameter &p = it->second;
    if (parse_int_val(parts[0]) != 0) {
        p.set_min_constraint(dim, Expr(static_cast<int32_t>(parse_i64_val(parts[1]))));
    }
    if (parse_int_val(parts[2]) != 0) {
        p.set_extent_constraint(dim, Expr(static_cast<int32_t>(parse_i64_val(parts[3]))));
    }
    if (parse_int_val(parts[4]) != 0) {
        p.set_stride_constraint(dim, Expr(static_cast<int32_t>(parse_i64_val(parts[5]))));
    }
    if (parse_int_val(parts[6]) != 0) {
        p.set_min_constraint_estimate(dim, Expr(static_cast<int32_t>(parse_i64_val(parts[7]))));
    }
    if (parse_int_val(parts[8]) != 0) {
        p.set_extent_constraint_estimate(dim, Expr(static_cast<int32_t>(parse_i64_val(parts[9]))));
    }
}

// Applies a `param.scalar_<kind>.<escaped_name>=<encoded>` value/estimate/range record onto `params`.
void apply_scalar_parameter_record(const std::string &subkey,
                                   const std::string &val,
                                   std::map<std::string, Parameter> &params) {
    const size_t dot = subkey.find('.');
    if (dot == std::string::npos) {
        return;
    }
    const std::string kind = subkey.substr(0, dot);
    const std::string pname = unescape_line(subkey.substr(dot + 1));
    auto it = params.find(pname);
    if (it == params.end() || !it->second.defined() || it->second.is_buffer()) {
        return;
    }

    Parameter &p = it->second;
    if (kind == "scalar_val") {
        bind_decoded_scalar_value(p, val);
        return;
    }

    const Expr e = decode_const_expr_for_type(p.type(), val);
    if (!e.defined()) {
        return;
    }
    if (kind == "scalar_est") {
        p.set_estimate(e);
    } else if (kind == "scalar_min") {
        p.set_min_value(e);
    } else if (kind == "scalar_max") {
        p.set_max_value(e);
    }
}

// Restores external `Parameter` alignment, bounds constraints, estimates, and bound scalar values omitted by `.hlpipe`.
void apply_parameter_records(const std::vector<std::pair<std::string, std::string>> &records,
                             std::map<std::string, Parameter> &params) {
    constexpr const char *kBufAlignPrefix = "param.buf_align.";
    constexpr const char *kBufDimPrefix = "param.buf_dim.";
    constexpr const char *kScalarPrefix = "param.scalar_";

    for (const auto &[key, val] : records) {
        if (starts_with(key, kBufAlignPrefix)) {
            const std::string pname = unescape_line(key.substr(std::strlen(kBufAlignPrefix)));
            auto it = params.find(pname);
            if (it != params.end() && it->second.defined() && it->second.is_buffer()) {
                it->second.set_host_alignment(parse_int_val(val, 0));
            }
        } else if (starts_with(key, kBufDimPrefix)) {
            apply_buffer_dim_record(key.substr(std::strlen(kBufDimPrefix)), val, params);
        } else if (starts_with(key, kScalarPrefix)) {
            apply_scalar_parameter_record(key.substr(std::strlen("param.")), val, params);
        }
    }
}

// Disables OS/CRT modal crash and assertion dialogs so faulted worker subprocesses exit immediately.
void configure_platform_crash_suppression() {
#ifdef _WIN32
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
#ifdef _MSC_VER
    _CrtSetReportMode(_CRT_ASSERT, 0);
    _CrtSetReportMode(_CRT_ERROR, 0);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
#endif
}

// Pre-binds input buffers once on a fully-materialized host clone (`0.05s` bounds query without
// device `ptxas` codegen or multi-stage stencil inlining) so batch candidates skip `infer_input_bounds`.
void prebind_batch_pipeline_inputs(const Pipeline &p,
                                   const FuncGraphInfo &dag,
                                   const Target &target,
                                   const Options &options) {
    (void)target;
    try {
        Pipeline init_clone = clone_unscheduled_pipeline(p);
        for (size_t fi = 0; fi < dag.nodes.size(); ++fi) {
            const FuncNode &fn = dag.nodes[fi];
            bool has_gather_out = false;
            for (const std::string &cname : fn.consumers) {
                if (const FuncNode *cn = dag.find_node(cname)) {
                    for (const EdgeFootprint &ef : cn->incoming_edges) {
                        if (ef.producer_name == fn.name && ef.has_data_dependent_gather) {
                            has_gather_out = true;
                            break;
                        }
                    }
                }
                if (has_gather_out) break;
            }
            if (!fn.is_output && !fn.is_extern && !has_gather_out &&
                !(fn.is_wrapper && fn.producers.empty()) &&
                fn.estimated_root_bytes <= (int64_t{64} << 20)) {
                init_clone.get_func(fi).compute_root();
            }
        }
        const Target init_target = get_host_target()
                                       .without_feature(Target::NoRuntime)
                                       .without_feature(Target::NoBoundsQuery)
                                       .without_feature(Target::Profile)
                                       .without_feature(Target::ProfileByTimer);
        (void)prepare_pipeline_io(init_clone, dag, init_target, options, /*use_proxy_scale=*/false);
    } catch (...) {
    }
}

// A pipeline loaded once per persistent worker, with its inputs bound for every candidate.
struct LoadedPipeline {
    Pipeline pipeline;
    FuncGraphInfo dag;
    ScopedParameterBindings bindings;  // destroyed first, restoring the Parameters it bound
    bool inputs_prebound = false;
};

// Persistent-worker byte channel over the process's stdin/stdout. Stray prints from Halide or user
// code are redirected to stderr so they can never corrupt the protocol stream.
class ServeChannel {
public:
    ServeChannel() {
#ifdef _WIN32
        _setmode(_fileno(stdin), _O_BINARY);
        out_fd_ = _dup(_fileno(stdout));
        _setmode(out_fd_, _O_BINARY);
        _dup2(_fileno(stderr), _fileno(stdout));
#else
        out_fd_ = dup(STDOUT_FILENO);
        dup2(STDERR_FILENO, STDOUT_FILENO);
#endif
    }

    bool send(const std::string &command, uint64_t id, const std::string &payload = std::string()) {
        const std::string bytes = encode_worker_frame(command, id, payload);
        size_t off = 0;
        while (off < bytes.size()) {
#ifdef _WIN32
            const int n = _write(out_fd_, bytes.data() + off, static_cast<unsigned>(bytes.size() - off));
#else
            const ssize_t n = write(out_fd_, bytes.data() + off, bytes.size() - off);
            if (n < 0 && errno == EINTR) {
                continue;
            }
#endif
            if (n <= 0) {
                return false;
            }
            off += static_cast<size_t>(n);
        }
        return true;
    }

    // Blocks for the next frame; returns false when the pool closed the stream.
    bool recv(WorkerFrame *frame) {
        char buf[1 << 16];
        while (!decoder_.pop(frame)) {
#ifdef _WIN32
            const int n = _read(0, buf, sizeof(buf));
#else
            const ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
            if (n < 0 && errno == EINTR) {
                continue;
            }
#endif
            if (n <= 0) {
                return false;
            }
            decoder_.append(buf, static_cast<size_t>(n));
        }
        return true;
    }

private:
    int out_fd_ = -1;
    WorkerFrameDecoder decoder_;
};

bool is_input_bounds_error(const std::string &msg) {
    for (const char *needle : {"before the min", "beyond the min", "beyond the max", "Constraint violated"}) {
        if (msg.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

// `LOAD <key>`: deserializes the pipeline named in `payload` and analyzes its DAG.
std::unique_ptr<LoadedPipeline> load_pipeline(const std::string &payload) {
    const size_t nl = payload.find('\n');
    const std::string hlpipe_path = payload.substr(0, nl);
    const WorkerRequest req = parse_worker_request(nl == std::string::npos ? std::string() : payload.substr(nl + 1));
    std::map<std::string, Parameter> params = deserialize_parameters(hlpipe_path);
    apply_parameter_records(req.param_records, params);
    auto loaded = std::make_unique<LoadedPipeline>();
    loaded->pipeline = deserialize_pipeline(hlpipe_path, params);
    loaded->dag = analyze_func_graph(loaded->pipeline, req.target, req.hw, req.options.tuning);
    loaded->bindings = ScopedParameterBindings(loaded->pipeline);
    return loaded;
}

#ifdef __APPLE__
uint64_t query_darwin_phys_footprint_bytes() {
    task_vm_info_data_t vm_info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vm_info), &count) == KERN_SUCCESS) {
        return static_cast<uint64_t>(vm_info.phys_footprint);
    }
    return 0;
}

struct ActiveMacOSMemoryLimit {
    std::atomic<uint64_t> limit_bytes{0};
    std::atomic<uint64_t> baseline_bytes{0};
};

ActiveMacOSMemoryLimit &macos_memory_watchdog_state() {
    static ActiveMacOSMemoryLimit state;
    return state;
}

// Watches parent process exit via `kqueue(EVFILT_PROC, NOTE_EXIT)` so workers exit immediately if
// `GenGen` crashes during an LLVM/Metal compile, and enforces `memory_limit_bytes` against XNU
// `phys_footprint` (which includes unified-memory `MTLBuffer` GPU allocations; `RLIMIT_AS` is a no-op on macOS).
void start_macos_parent_and_footprint_watchdog() {
    pid_t expected_ppid = getppid();
    if (const char *env_ppid = std::getenv("PGAS_PARENT_PID")) {
        const long parsed = std::strtol(env_ppid, nullptr, 10);
        if (parsed > 1) {
            expected_ppid = static_cast<pid_t>(parsed);
        }
    }
    if (expected_ppid <= 1) {
        return;
    }

    std::thread([expected_ppid]() {
        const int kq = kqueue();
        if (kq < 0) {
            return;
        }
        struct kevent change{};
        EV_SET(&change, static_cast<uintptr_t>(expected_ppid), EVFILT_PROC, EV_ADD | EV_ENABLE | EV_ONESHOT,
               NOTE_EXIT, 0, nullptr);
        if (kevent(kq, &change, 1, nullptr, 0, nullptr) < 0) {
            if (errno == ESRCH || getppid() != expected_ppid) {
                close(kq);
                std::_Exit(0);
            }
            close(kq);
            return;
        }
        if (getppid() != expected_ppid) {
            close(kq);
            std::_Exit(0);
        }

        constexpr uint64_t kJitHeadroomBytes = 512ULL << 20;
        while (true) {
            struct timespec ts{0, 250000000L};  // 250 ms
            struct kevent event{};
            const int n = kevent(kq, nullptr, 0, &event, 1, &ts);
            if (n > 0 && (event.fflags & NOTE_EXIT) != 0) {
                close(kq);
                std::_Exit(0);
            }
            if (getppid() != expected_ppid) {
                close(kq);
                std::_Exit(0);
            }
            const uint64_t lim = macos_memory_watchdog_state().limit_bytes.load(std::memory_order_relaxed);
            if (lim > 0) {
                const uint64_t base = macos_memory_watchdog_state().baseline_bytes.load(std::memory_order_relaxed);
                const uint64_t cur = query_darwin_phys_footprint_bytes();
                if (cur > base && (cur - base) > lim + kJitHeadroomBytes) {
                    close(kq);
                    std::_Exit(78);  // Dedicated OOM status recognized by `ChildProcess::exit_result()`
                }
            }
        }
    }).detach();
}
#endif

// `EVAL <id>`: compiles the candidate, reports READY, waits for GO (or SKIP), then times it.
CandidateRunResult evaluate_request(LoadedPipeline &lp, const std::string &payload,
                                    uint64_t id, ServeChannel &channel) {
    const WorkerRequest req = parse_worker_request(payload);
    if (req.candidates.empty()) {
        CandidateRunResult err;
        err.error_message = "No candidate_tree in worker request";
        return err;
    }
    const bool share_inputs = (req.isolated_subgraph_id < 0);
    if (share_inputs && !lp.inputs_prebound) {
        prebind_batch_pipeline_inputs(lp.pipeline, lp.dag, req.target, req.options);
        lp.inputs_prebound = true;
    }
#ifdef __APPLE__
    struct ScopedMacOSFootprintLimit {
        explicit ScopedMacOSFootprintLimit(uint64_t limit_bytes) {
            if (limit_bytes > 0) {
                macos_memory_watchdog_state().baseline_bytes.store(
                    query_darwin_phys_footprint_bytes(), std::memory_order_relaxed);
                macos_memory_watchdog_state().limit_bytes.store(limit_bytes, std::memory_order_relaxed);
            }
        }
        ~ScopedMacOSFootprintLimit() {
            macos_memory_watchdog_state().limit_bytes.store(0, std::memory_order_relaxed);
        }
    } macos_limit_guard(req.options.memory_limit_bytes);
#endif
    auto wait_for_go = [&]() {
        WorkerFrame frame;
        if (!channel.send("READY", id) || !channel.recv(&frame)) {
            std::_Exit(0);  // the pool went away
        }
        return frame.command == "GO";
    };
    CandidateRunResult res = evaluate_candidate_in_process(
        lp.pipeline, req.candidates[0], lp.dag, req.target, req.hw, req.options,
        req.collect_profile_counters, req.isolated_subgraph_id, share_inputs, wait_for_go);
    if (!res.succeeded && !res.timed_out && share_inputs && is_input_bounds_error(res.error_message)) {
        // This candidate needs larger inputs than the shared binding: re-infer them and retry. The
        // pool already released this worker to run, so no second READY/GO handshake is needed.
        lp.bindings.restore();
        lp.bindings = ScopedParameterBindings(lp.pipeline);
        prebind_batch_pipeline_inputs(lp.pipeline, lp.dag, req.target, req.options);
        res = evaluate_candidate_in_process(
            lp.pipeline, req.candidates[0], lp.dag, req.target, req.hw, req.options,
            req.collect_profile_counters, req.isolated_subgraph_id, /*reuse_bound_inputs=*/true);
    }
    return res;
}

// `halide_profile_guided_worker --serve`: evaluates candidates sent by the plugin's `WorkerPool` until QUIT
// or end of input. Loaded pipelines are cached by key (a few, LRU) so alternating between the full
// pipeline and isolated sub-pipelines does not repeat deserialization and input-bounds inference.
int run_serve_loop() {
#ifdef __APPLE__
    start_macos_parent_and_footprint_watchdog();
#endif
    constexpr size_t kMaxLoadedPipelines = 3;
    ServeChannel channel;
    std::deque<std::pair<uint64_t, std::unique_ptr<LoadedPipeline>>> loaded;  // most recent first
    std::string load_error;

    WorkerFrame frame;
    while (channel.recv(&frame)) {
        if (frame.command == "QUIT") {
            return 0;
        }
        if (frame.command == "LOAD") {
            auto it = std::find_if(loaded.begin(), loaded.end(),
                                   [&](const auto &e) { return e.first == frame.id; });
            if (it != loaded.end()) {
                auto entry = std::move(*it);
                loaded.erase(it);
                loaded.push_front(std::move(entry));
                load_error.clear();
                channel.send("LOADED", frame.id);
                continue;
            }
            try {
                loaded.emplace_front(frame.id, load_pipeline(frame.payload));
                while (loaded.size() > kMaxLoadedPipelines) {
                    loaded.pop_back();
                }
                load_error.clear();
                channel.send("LOADED", frame.id);
            } catch (const Halide::Error &e) {
                load_error = e.what();
                channel.send("LOADFAIL", frame.id, load_error);
            } catch (const std::exception &e) {
                load_error = e.what();
                channel.send("LOADFAIL", frame.id, load_error);
            } catch (...) {
                load_error = "Unknown exception while loading pipeline";
                channel.send("LOADFAIL", frame.id, load_error);
            }
            continue;
        }
        if (frame.command != "EVAL") {
            continue;
        }

        CandidateRunResult res;
        if (loaded.empty() || !load_error.empty()) {
            res.error_message = "No pipeline loaded: " + load_error;
        } else {
            try {
                res = evaluate_request(*loaded.front().second, frame.payload, frame.id, channel);
            } catch (const std::bad_alloc &) {
                res.out_of_memory = true;
                res.error_message = "std::bad_alloc in halide_profile_guided_worker";
            } catch (const Halide::Error &e) {
                res.error_message = e.what();
            } catch (const std::exception &e) {
                res.error_message = e.what();
            } catch (...) {
                res.error_message = "Unknown exception in halide_profile_guided_worker";
            }
        }
        if (!channel.send("RESULT", frame.id, res.serialize_text())) {
            return 0;
        }
    }
    return 0;
}

}  // namespace

int main(int argc, char **argv) {
    configure_platform_crash_suppression();
    if (argc != 2 || std::string(argv[1]) != "--serve") {
        std::cerr << "Usage: halide_profile_guided_worker --serve\n"
                     "Evaluates PGAS schedule candidates sent by the ProfileGuided plugin over stdin/stdout.\n";
        return 2;
    }
    return run_serve_loop();
}
