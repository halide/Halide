#include "DAGAnalyzer.h"
#include "HardwareProfile.h"
#include "PGASOptions.h"
#include "SandboxedRunner.h"
#include "ScheduleTree.h"
#include "TraceAnalyzer.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <locale>
#include <map>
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
#include <windows.h>
#ifdef _MSC_VER
#include <crtdbg.h>
#endif
#endif

namespace {

using namespace Halide;
using namespace Halide::Internal;
using namespace Halide::Internal::Autoscheduler::PGAS;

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

bool read_text_file(const std::string &path, std::string *out) {
    std::ifstream in(path, std::ios::in | std::ios::binary);
    if (!in.is_open()) {
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    if (in.bad()) {
        return false;
    }
    *out = ss.str();
    return true;
}

bool write_text_file(const std::string &path, const std::string &content) {
    std::ofstream out(path, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    return out.good();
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
    PGASOptions options;
    std::vector<ScheduleTree> candidates;
    bool batch_mode = false;
    double worker_deadline_sec = 3600.0;
    bool collect_profile_counters = false;
    int isolated_subgraph_id = -1;
    std::vector<std::pair<std::string, std::string>> param_records;
};

// Applies a single `opt.<opt_key>=<val>` line from the worker wire format into `*options`.
void parse_worker_option_field(const std::string &opt_key,
                               const std::string &val,
                               PGASOptions *options) {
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
            options->tuning = PGASTuningConfig::parse_json(tj);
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
        } else if (key == "batch_mode") {
            req.batch_mode = parse_bool_val(val);
        } else if (key == "worker_deadline_sec") {
            req.worker_deadline_sec = parse_double_val(val, 3600.0);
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
                                   const DAGInfo &dag,
                                   const Target &target,
                                   const PGASOptions &options) {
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

// Background watchdog thread that calls `std::_Exit(3)` if any single batch candidate exceeds `per_cand_limit_sec`.
class ScopedCandidateWatchdog {
    std::atomic<int64_t> active_start_ns_{0};
    std::atomic<bool> stop_{false};
    std::thread thread_;

    static int64_t now_steady_ns() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

public:
    explicit ScopedCandidateWatchdog(double per_cand_limit_sec)
        : thread_([this, per_cand_limit_sec]() {
              while (!stop_.load(std::memory_order_relaxed)) {
                  std::this_thread::sleep_for(std::chrono::milliseconds(100));
                  const int64_t s_ns = active_start_ns_.load(std::memory_order_relaxed);
                  if (s_ns > 0 &&
                      static_cast<double>(now_steady_ns() - s_ns) * 1e-9 > per_cand_limit_sec) {
                      // Use distinct exit code 77 (avoiding MSVC CRT `abort()` exit code 3).
                      std::_Exit(77);
                  }
              }
          }) {
    }

    ~ScopedCandidateWatchdog() {
        stop_.store(true, std::memory_order_relaxed);
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    void begin_candidate() {
        active_start_ns_.store(now_steady_ns(), std::memory_order_relaxed);
    }

    void end_candidate() {
        active_start_ns_.store(0, std::memory_order_relaxed);
    }

    ScopedCandidateWatchdog(const ScopedCandidateWatchdog &) = delete;
    ScopedCandidateWatchdog &operator=(const ScopedCandidateWatchdog &) = delete;
};

// Evaluates all batch candidates sequentially, flushing `===PGAS_BATCH_ITEM <i>===` blocks incrementally to `result_path`.
int run_worker_batch_evaluation(const Pipeline &p,
                                const DAGInfo &dag,
                                const WorkerRequest &req,
                                const std::string &result_path) {
    BudgetTimer deadline(req.worker_deadline_sec);
    ScopedParameterBindings shared_guard(p);

    std::ofstream out(result_path, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        return 2;
    }

    const bool share_full_pipeline_inputs = (req.isolated_subgraph_id < 0);
    if (share_full_pipeline_inputs && !req.candidates.empty()) {
        prebind_batch_pipeline_inputs(p, dag, req.target, req.options);
    }

    const SearchTuningConfig &stune = req.options.tuning.search;
    const double per_cand_limit_sec = std::clamp(
        req.worker_deadline_sec * 0.60,
        (std::min)(stune.worker_per_cand_min_sec, 7.5),
        10.5);
    ScopedCandidateWatchdog watchdog(per_cand_limit_sec);

    for (size_t c = 0; c < req.candidates.size(); ++c) {
        if (deadline.expired(0.1)) {
            CandidateRunResult t_res;
            t_res.timed_out = true;
            t_res.error_message = "Worker batch deadline reached";
            out << "===PGAS_BATCH_ITEM " << c << "===\n"
                << t_res.serialize_text()
                << "\n===PGAS_BATCH_END===\n";
            out.flush();
            continue;
        }

        watchdog.begin_candidate();
        CandidateRunResult c_res = evaluate_candidate_in_process(
            p, req.candidates[c], dag, req.target, req.hw, req.options,
            req.collect_profile_counters, req.isolated_subgraph_id,
            /*reuse_bound_inputs=*/share_full_pipeline_inputs);
        if (!c_res.succeeded && share_full_pipeline_inputs &&
            (c_res.error_message.find("before the min") != std::string::npos ||
             c_res.error_message.find("beyond the min") != std::string::npos ||
             c_res.error_message.find("beyond the max") != std::string::npos ||
             c_res.error_message.find("Constraint violated") != std::string::npos)) {
            shared_guard.restore();
            shared_guard = ScopedParameterBindings(p);
            prebind_batch_pipeline_inputs(p, dag, req.target, req.options);
            c_res = evaluate_candidate_in_process(
                p, req.candidates[c], dag, req.target, req.hw, req.options,
                req.collect_profile_counters, req.isolated_subgraph_id,
                /*reuse_bound_inputs=*/true);
        }
        watchdog.end_candidate();

        out << "===PGAS_BATCH_ITEM " << c << "===\n"
            << c_res.serialize_text()
            << "\n===PGAS_BATCH_END===\n";
        out.flush();
    }
    return 0;
}

// Evaluates a single-candidate worker request in process (optionally synchronizing at a two-phase
// wave barrier `<compiled_flag_path>` / `<go_flag_path>`) and returns its `CandidateRunResult`.
CandidateRunResult run_worker_single_evaluation(const Pipeline &p,
                                                const DAGInfo &dag,
                                                const WorkerRequest &req,
                                                const std::string &compiled_flag_path,
                                                const std::string &go_flag_path) {
    if (req.candidates.empty()) {
        CandidateRunResult err;
        err.error_message = "No candidate_tree in worker request";
        return err;
    }

    ScopedParameterBindings shared_guard(p);
    const bool share_full_inputs = (req.isolated_subgraph_id < 0);
    if (share_full_inputs) {
        prebind_batch_pipeline_inputs(p, dag, req.target, req.options);
    }

    if (compiled_flag_path.empty() || go_flag_path.empty()) {
        return evaluate_candidate_in_process(
            p, req.candidates[0], dag, req.target, req.hw, req.options,
            req.collect_profile_counters, req.isolated_subgraph_id, share_full_inputs);
    }

    BudgetTimer deadline(req.worker_deadline_sec);
    const double per_cand_limit_sec = (std::max)(2.0, req.worker_deadline_sec - 0.15);
    ScopedCandidateWatchdog watchdog(per_cand_limit_sec);
    watchdog.begin_candidate();

    auto on_compiled_wait = [&]() -> bool {
        watchdog.end_candidate();
        write_text_file(compiled_flag_path, "READY\n");
        while (!deadline.expired(0.05)) {
            std::string go_txt;
            if (read_text_file(go_flag_path, &go_txt) && go_txt.find("GO") != std::string::npos) {
                watchdog.begin_candidate();
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return false;
    };

    CandidateRunResult res = evaluate_candidate_in_process(
        p, req.candidates[0], dag, req.target, req.hw, req.options,
        req.collect_profile_counters, req.isolated_subgraph_id,
        /*reuse_bound_inputs=*/share_full_inputs, on_compiled_wait);
    watchdog.end_candidate();
    return res;
}

}  // namespace

int main(int argc, char **argv) {
    configure_platform_crash_suppression();

    if (argc != 4 && argc != 6) {
        std::cerr << "Usage: halide_pgas_worker <hlpipe_path> <request_path> <result_path> "
                     "[compiled_flag_path go_flag_path]\n";
        return 2;
    }

    const std::string hlpipe_path = argv[1];
    const std::string request_path = argv[2];
    const std::string result_path = argv[3];
    const std::string compiled_flag_path = (argc == 6) ? argv[4] : "";
    const std::string go_flag_path = (argc == 6) ? argv[5] : "";

    CandidateRunResult result;
    try {
        std::string req_text;
        if (!read_text_file(request_path, &req_text)) {
            result.error_message = "Failed to read worker request file: " + request_path;
            write_text_file(result_path, result.serialize_text());
            return 0;
        }

        const WorkerRequest req = parse_worker_request(req_text);
        std::map<std::string, Parameter> params = deserialize_parameters(hlpipe_path);
        apply_parameter_records(req.param_records, params);
        const Pipeline p = deserialize_pipeline(hlpipe_path, params);
        const DAGInfo dag = analyze_dag(p, req.target, req.hw, req.options.tuning);

        if (req.batch_mode) {
            return run_worker_batch_evaluation(p, dag, req, result_path);
        }

        result = run_worker_single_evaluation(p, dag, req, compiled_flag_path, go_flag_path);
    } catch (const Halide::Error &e) {
        result.succeeded = false;
        result.error_message = e.what();
    } catch (const std::bad_alloc &) {
        result.succeeded = false;
        result.out_of_memory = true;
        result.error_message = "std::bad_alloc in halide_pgas_worker";
    } catch (const std::exception &e) {
        result.succeeded = false;
        result.error_message = e.what();
    } catch (...) {
        result.succeeded = false;
        result.error_message = "Unknown unhandled exception in halide_pgas_worker";
    }

    if (!write_text_file(result_path, result.serialize_text())) {
        std::cerr << "halide_pgas_worker: failed to write result file: " << result_path << "\n";
        return 2;
    }
    return 0;
}
