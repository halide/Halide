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
#include <fstream>
#include <iostream>
#include <locale>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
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

std::string unescape_line(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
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
        } else {
            out.push_back(s[i]);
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
    std::string t = trim_ws(v);
    return t == "1" || t == "true" || t == "TRUE" || t == "True";
}

int parse_int_val(const std::string &v, int fallback = 0) {
    std::istringstream iss(trim_ws(v));
    iss.imbue(std::locale::classic());
    int out = fallback;
    if (!(iss >> out)) {
        return fallback;
    }
    return out;
}

int64_t parse_i64_val(const std::string &v, int64_t fallback = 0) {
    std::istringstream iss(trim_ws(v));
    iss.imbue(std::locale::classic());
    int64_t out = fallback;
    if (!(iss >> out)) {
        return fallback;
    }
    return out;
}

uint64_t parse_u64_val(const std::string &v, uint64_t fallback = 0) {
    std::istringstream iss(trim_ws(v));
    iss.imbue(std::locale::classic());
    uint64_t out = fallback;
    if (!(iss >> out)) {
        return fallback;
    }
    return out;
}

double parse_double_val(const std::string &v, double fallback = 0.0) {
    std::istringstream iss(trim_ws(v));
    iss.imbue(std::locale::classic());
    double out = fallback;
    if (!(iss >> out)) {
        return fallback;
    }
    return out;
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

Expr decode_const_expr_for_type(const Type &t, const std::string &encoded) {
    if (encoded.size() < 3 || encoded[1] != ':') {
        return Expr();
    }
    const char kind = encoded[0];
    const std::string payload = encoded.substr(2);
    if (kind == 'i') {
        const int64_t v = parse_i64_val(payload);
        if (t.is_int()) {
            return IntImm::make(t, v);
        } else if (t.is_uint()) {
            return UIntImm::make(t, static_cast<uint64_t>(v));
        } else if (t.is_float()) {
            return FloatImm::make(t, static_cast<double>(v));
        }
    } else if (kind == 'u') {
        const uint64_t v = parse_u64_val(payload);
        if (t.is_uint()) {
            return UIntImm::make(t, v);
        } else if (t.is_int()) {
            return IntImm::make(t, static_cast<int64_t>(v));
        } else if (t.is_float()) {
            return FloatImm::make(t, static_cast<double>(v));
        }
    } else if (kind == 'f') {
        const double v = parse_double_val(payload);
        if (t.is_float()) {
            return FloatImm::make(t, v);
        } else if (t.is_int()) {
            return IntImm::make(t, static_cast<int64_t>(v));
        } else if (t.is_uint()) {
            return UIntImm::make(t, static_cast<uint64_t>(v));
        }
    }
    return Expr();
}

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
    } else if (t.is_uint()) {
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
    } else if (t.is_float()) {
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

        if (key == "target") {
            target_str = unescape_line(val);
        } else if (key == "batch_mode") {
            req.batch_mode = parse_bool_val(val);
        } else if (key == "worker_deadline_sec") {
            req.worker_deadline_sec = parse_double_val(val, 3600.0);
        } else if (key == "collect_profile_counters") {
            req.collect_profile_counters = parse_bool_val(val);
        } else if (key == "isolated_subgraph_id") {
            req.isolated_subgraph_id = parse_int_val(val, -1);
        } else if (key == "opt.schedule_mode") {
            int sm = parse_int_val(val, 0);
            if (sm >= 0 && sm <= 4) {
                req.options.schedule_mode = static_cast<ScheduleMode>(sm);
            }
        } else if (key == "opt.hw_profile_path") {
            req.options.hw_profile_path = unescape_line(val);
        } else if (key == "opt.config_path") {
            req.options.config_path = unescape_line(val);
        } else if (key == "opt.tuning_json") {
            const std::string tj = unescape_line(val);
            if (!tj.empty()) {
                req.options.tuning = PGASTuningConfig::parse_json(tj);
            }
        } else if (key == "opt.budget_sec") {
            req.options.budget_sec = parse_double_val(val, 60.0);
        } else if (key == "opt.profile_runs") {
            req.options.profile_runs = parse_int_val(val, 5);
        } else if (key == "opt.warmup_runs") {
            req.options.warmup_runs = parse_int_val(val, 2);
        } else if (key == "opt.num_candidates") {
            req.options.num_candidates = parse_int_val(val, 24);
        } else if (key == "opt.input_spec") {
            req.options.input_spec = unescape_line(val);
        } else if (key == "opt.cache_dir") {
            req.options.cache_dir = unescape_line(val);
        } else if (key == "opt.strict_determinism") {
            req.options.strict_determinism = parse_bool_val(val);
        } else if (key == "opt.seed") {
            req.options.seed = parse_u64_val(val, 1337);
        } else if (key == "opt.memory_limit_bytes") {
            req.options.memory_limit_bytes = parse_u64_val(val, 0);
        } else if (key == "hw_json") {
            hw_json = unescape_line(val);
        } else if (key == "candidate_tree") {
            tree_strs.push_back(unescape_line(val));
        } else if (starts_with(key, "param.")) {
            req.param_records.emplace_back(key, val);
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

void apply_parameter_records(const std::vector<std::pair<std::string, std::string>> &records,
                             std::map<std::string, Parameter> &params) {
    for (const auto &[key, val] : records) {
        if (starts_with(key, "param.buf_align.")) {
            const std::string pname = unescape_line(key.substr(std::strlen("param.buf_align.")));
            auto it = params.find(pname);
            if (it != params.end() && it->second.defined() && it->second.is_buffer()) {
                it->second.set_host_alignment(parse_int_val(val, 0));
            }
        } else if (starts_with(key, "param.buf_dim.")) {
            const std::string rest = key.substr(std::strlen("param.buf_dim."));
            const size_t dot = rest.rfind('.');
            if (dot == std::string::npos) {
                continue;
            }
            const std::string pname = unescape_line(rest.substr(0, dot));
            const int dim = parse_int_val(rest.substr(dot + 1), -1);
            auto it = params.find(pname);
            if (it == params.end() || !it->second.defined() || !it->second.is_buffer() ||
                dim < 0 || dim >= it->second.dimensions()) {
                continue;
            }
            const std::vector<std::string> parts = split_string(val, ",");
            if (parts.size() != 10) {
                continue;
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
        } else if (starts_with(key, "param.scalar_val.")) {
            const std::string pname = unescape_line(key.substr(std::strlen("param.scalar_val.")));
            auto it = params.find(pname);
            if (it != params.end() && it->second.defined() && !it->second.is_buffer()) {
                bind_decoded_scalar_value(it->second, val);
            }
        } else if (starts_with(key, "param.scalar_est.")) {
            const std::string pname = unescape_line(key.substr(std::strlen("param.scalar_est.")));
            auto it = params.find(pname);
            if (it != params.end() && it->second.defined() && !it->second.is_buffer()) {
                Expr e = decode_const_expr_for_type(it->second.type(), val);
                if (e.defined()) {
                    it->second.set_estimate(e);
                }
            }
        } else if (starts_with(key, "param.scalar_min.")) {
            const std::string pname = unescape_line(key.substr(std::strlen("param.scalar_min.")));
            auto it = params.find(pname);
            if (it != params.end() && it->second.defined() && !it->second.is_buffer()) {
                Expr e = decode_const_expr_for_type(it->second.type(), val);
                if (e.defined()) {
                    it->second.set_min_value(e);
                }
            }
        } else if (starts_with(key, "param.scalar_max.")) {
            const std::string pname = unescape_line(key.substr(std::strlen("param.scalar_max.")));
            auto it = params.find(pname);
            if (it != params.end() && it->second.defined() && !it->second.is_buffer()) {
                Expr e = decode_const_expr_for_type(it->second.type(), val);
                if (e.defined()) {
                    it->second.set_max_value(e);
                }
            }
        }
    }
}

}  // namespace

int main(int argc, char **argv) {
#ifdef _WIN32
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
#ifdef _MSC_VER
    _CrtSetReportMode(_CRT_ASSERT, 0);
    _CrtSetReportMode(_CRT_ERROR, 0);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
#endif

    if (argc != 4) {
        std::cerr << "Usage: halide_pgas_worker <hlpipe_path> <request_path> <result_path>\n";
        return 2;
    }

    const std::string hlpipe_path = argv[1];
    const std::string request_path = argv[2];
    const std::string result_path = argv[3];

    CandidateRunResult result;
    try {
        std::string req_text;
        if (!read_text_file(request_path, &req_text)) {
            result.succeeded = false;
            result.error_message = "Failed to read worker request file: " + request_path;
            write_text_file(result_path, result.serialize_text());
            return 0;
        }

        WorkerRequest req = parse_worker_request(req_text);

        std::map<std::string, Parameter> params = deserialize_parameters(hlpipe_path);
        apply_parameter_records(req.param_records, params);
        Pipeline p = deserialize_pipeline(hlpipe_path, params);

        DAGInfo dag = analyze_dag(p, req.target, req.hw, req.options.tuning);

        if (req.batch_mode) {
            BudgetTimer deadline(req.worker_deadline_sec);
            ScopedParameterBindings shared_guard(p);

            std::ofstream out(result_path, std::ios::out | std::ios::binary | std::ios::trunc);
            if (!out.is_open()) {
                return 2;
            }

            // Pre-bind input buffers ONCE on a fast root-materialized clone before evaluating
            // candidates so none of the scheduled candidates pay a second LLVM compile for `infer_input_bounds`.
            if (req.isolated_subgraph_id < 0 && !req.candidates.empty()) {
                try {
                    Pipeline init_clone = clone_unscheduled_pipeline(p);
                    for (size_t fi = 0; fi < dag.nodes.size(); ++fi) {
                        const FuncNode &fn = dag.nodes[fi];
                        if (!fn.is_output && !fn.is_extern &&
                            !(fn.is_wrapper && fn.producers.empty()) &&
                            fn.estimated_root_bytes <= (int64_t{64} << 20) &&
                            (fn.is_structural_cut || fn.consumers.size() >= 2 || (fi % 6 == 0))) {
                            init_clone.get_func(fi).compute_root();
                        }
                    }
                    Target init_target = (req.target.has_unknowns() ? get_host_target() : req.target)
                                             .without_feature(Target::NoRuntime)
                                             .without_feature(Target::NoBoundsQuery)
                                             .without_feature(Target::Profile)
                                             .without_feature(Target::ProfileByTimer);
                    (void)prepare_pipeline_io(init_clone, dag, init_target, req.options, /*use_proxy_scale=*/false);
                } catch (...) {
                }
            }

            // Per-candidate watchdog prevents a single pathological schedule or slow LLVM
            // lowering pass from consuming the entire tournament budget.
            const SearchTuningConfig &stune = req.options.tuning.search;
            const double per_cand_limit_sec = std::clamp(
                req.worker_deadline_sec * stune.worker_per_cand_timeout_fraction,
                stune.worker_per_cand_min_sec,
                std::max(stune.worker_per_cand_min_sec, stune.worker_per_cand_max_sec));
            std::atomic<int64_t> active_start_ns{0};
            std::atomic<bool> stop_watchdog{false};
            std::thread watchdog([&]() {
                while (!stop_watchdog.load(std::memory_order_relaxed)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    const int64_t s_ns = active_start_ns.load(std::memory_order_relaxed);
                    if (s_ns > 0) {
                        const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                   std::chrono::steady_clock::now().time_since_epoch())
                                                   .count();
                        if (static_cast<double>(now_ns - s_ns) * 1e-9 > per_cand_limit_sec) {
                            std::_Exit(3);
                        }
                    }
                }
            });

            for (size_t c = 0; c < req.candidates.size(); ++c) {
                if (deadline.expired(0.1)) {
                    CandidateRunResult t_res;
                    t_res.succeeded = false;
                    t_res.timed_out = true;
                    t_res.error_message = "Worker batch deadline reached";
                    out << "===PGAS_BATCH_ITEM " << c << "===\n"
                        << t_res.serialize_text()
                        << "\n===PGAS_BATCH_END===\n";
                    out.flush();
                    continue;
                }
                active_start_ns.store(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count(),
                    std::memory_order_relaxed);
                CandidateRunResult c_res = evaluate_candidate_in_process(
                    p, req.candidates[c], dag, req.target, req.hw, req.options,
                    req.collect_profile_counters, req.isolated_subgraph_id,
                    /*reuse_bound_inputs=*/(req.isolated_subgraph_id < 0));
                if (!c_res.succeeded &&
                    (c_res.error_message.find("beyond the min") != std::string::npos ||
                     c_res.error_message.find("beyond the max") != std::string::npos) &&
                    req.isolated_subgraph_id < 0) {
                    shared_guard.restore();
                    shared_guard = ScopedParameterBindings(p);
                    c_res = evaluate_candidate_in_process(
                        p, req.candidates[c], dag, req.target, req.hw, req.options,
                        req.collect_profile_counters, req.isolated_subgraph_id,
                        /*reuse_bound_inputs=*/true);
                }
                active_start_ns.store(0, std::memory_order_relaxed);
                out << "===PGAS_BATCH_ITEM " << c << "===\n"
                    << c_res.serialize_text()
                    << "\n===PGAS_BATCH_END===\n";
                out.flush();
            }
            stop_watchdog.store(true, std::memory_order_relaxed);
            watchdog.join();
            return 0;
        }

        if (req.candidates.empty()) {
            result.succeeded = false;
            result.error_message = "No candidate_tree in worker request";
        } else {
            result = evaluate_candidate_in_process(
                p, req.candidates[0], dag, req.target, req.hw, req.options,
                req.collect_profile_counters, req.isolated_subgraph_id);
        }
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
