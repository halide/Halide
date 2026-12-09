#include "WorkerRequest.h"

#include <cctype>
#include <cstring>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

constexpr const char *kRequestHeader = "pgas_worker_request_v1";

template<typename T>
T parse_classic(const std::string &v, T fallback) {
    std::istringstream iss(trim_ws(v));
    iss.imbue(std::locale::classic());
    T out = fallback;
    return (iss >> out) ? out : fallback;
}

// Encodes a constant scalar `Expr` as `i:<int64>`, `u:<uint64>`, or `f:<double>`.
std::optional<std::string> encode_const_expr(const Expr &e) {
    if (!e.defined()) {
        return std::nullopt;
    }
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::setprecision(17);
    if (auto vi = as_const_int(e)) {
        oss << "i:" << *vi;
        return oss.str();
    }
    if (auto vu = as_const_uint(e)) {
        oss << "u:" << *vu;
        return oss.str();
    }
    if (auto vf = as_const_float(e)) {
        oss << "f:" << *vf;
        return oss.str();
    }
    return std::nullopt;
}

// Decodes an `encode_const_expr` literal into a constant `Expr` of type `t`.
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

// Decodes an `encode_const_expr` literal and binds it as the scalar value of `p`.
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

// Applies a `param.buf_dim.<escaped_name>.<dim>=<10_csv_fields>` record (`rest` is the key after
// `param.buf_dim.`).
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

// Applies a `param.scalar_<kind>.<escaped_name>=<encoded>` record (`subkey` is the key after
// `param.`).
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

// Applies a single `opt.<opt_key>=<val>` line onto `*options`.
void parse_worker_option_field(const std::string &opt_key,
                               const std::string &val,
                               Options *options) {
    if (opt_key == "tuning_json") {
        const std::string tj = unescape_line(val);
        if (!tj.empty()) {
            options->tuning = TuningConfig::parse_json(tj);
        }
    } else if (opt_key == "profile_runs") {
        options->profile_runs = parse_int_val(val, 5);
    } else if (opt_key == "warmup_runs") {
        options->warmup_runs = parse_int_val(val, 2);
    } else if (opt_key == "input_spec") {
        options->input_spec = unescape_line(val);
    } else if (opt_key == "seed") {
        options->seed = parse_u64_val(val, 1337);
    } else if (opt_key == "memory_limit_bytes") {
        options->memory_limit_bytes = parse_u64_val(val, 0);
    } else if (opt_key == "compile_specializations") {
        options->compile_specializations = parse_bool_val(val);
    }
}

// Calls `fn(key, val)` for every `key=val` line of `text`, skipping blank, `#` and `header` lines.
template<typename Fn>
void for_each_key_value_line(const std::string &text, const char *header, Fn fn) {
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty() || line[0] == '#' || (header != nullptr && line == header)) {
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        fn(line.substr(0, eq), line.substr(eq + 1));
    }
}

}  // namespace

std::string escape_line(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char ch : s) {
        switch (ch) {
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            out.push_back(static_cast<char>(ch));
            break;
        }
    }
    return out;
}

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

int parse_int_val(const std::string &v, int fallback) {
    return parse_classic<int>(v, fallback);
}

int64_t parse_i64_val(const std::string &v, int64_t fallback) {
    return parse_classic<int64_t>(v, fallback);
}

uint64_t parse_u64_val(const std::string &v, uint64_t fallback) {
    return parse_classic<uint64_t>(v, fallback);
}

double parse_double_val(const std::string &v, double fallback) {
    const std::string t = trim_ws(v);
    if (t == "inf" || t == "+inf" || t == "Infinity") {
        return (std::numeric_limits<double>::infinity)();
    }
    if (t == "-inf" || t == "-Infinity") {
        return -(std::numeric_limits<double>::infinity)();
    }
    if (t == "nan" || t == "NaN") {
        return std::numeric_limits<double>::quiet_NaN();
    }
    return parse_classic<double>(t, fallback);
}

std::string encode_parameter_records(const std::map<std::string, Parameter> &ext_params) {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::setprecision(17);
    for (const auto &[pname, param] : ext_params) {
        if (!param.defined()) {
            continue;
        }
        const std::string ep = escape_line(pname);
        if (param.is_buffer()) {
            if (param.host_alignment() > 0) {
                oss << "param.buf_align." << ep << "=" << param.host_alignment() << "\n";
            }
            const Buffer<void> bound_buf = param.buffer();
            for (int d = 0; d < param.dimensions(); ++d) {
                auto mc = as_const_int(param.min_constraint(d));
                auto ec = as_const_int(param.extent_constraint(d));
                auto sc = as_const_int(param.stride_constraint(d));
                auto me = as_const_int(param.min_constraint_estimate(d));
                auto ee = as_const_int(param.extent_constraint_estimate(d));
                if (!me && bound_buf.defined() && d < bound_buf.dimensions()) {
                    me = bound_buf.dim(d).min();
                }
                if (!ee && bound_buf.defined() && d < bound_buf.dimensions()) {
                    ee = bound_buf.dim(d).extent();
                }
                if (mc || ec || sc || me || ee) {
                    oss << "param.buf_dim." << ep << "." << d << "="
                        << (mc ? 1 : 0) << "," << (mc ? *mc : 0) << ","
                        << (ec ? 1 : 0) << "," << (ec ? *ec : 0) << ","
                        << (sc ? 1 : 0) << "," << (sc ? *sc : 0) << ","
                        << (me ? 1 : 0) << "," << (me ? *me : 0) << ","
                        << (ee ? 1 : 0) << "," << (ee ? *ee : 0) << "\n";
                }
            }
            continue;
        }

        if (param.has_scalar_value()) {
            if (auto enc = encode_const_expr(param.scalar_expr())) {
                oss << "param.scalar_val." << ep << "=" << *enc << "\n";
            }
        }
        if (auto enc = encode_const_expr(param.estimate())) {
            oss << "param.scalar_est." << ep << "=" << *enc << "\n";
        }
        if (auto enc = encode_const_expr(param.min_value())) {
            oss << "param.scalar_min." << ep << "=" << *enc << "\n";
        }
        if (auto enc = encode_const_expr(param.max_value())) {
            oss << "param.scalar_max." << ep << "=" << *enc << "\n";
        }
    }
    return oss.str();
}

void apply_parameter_records(const std::string &records, std::map<std::string, Parameter> &params) {
    constexpr const char *kBufAlignPrefix = "param.buf_align.";
    constexpr const char *kBufDimPrefix = "param.buf_dim.";
    constexpr const char *kScalarPrefix = "param.scalar_";

    for_each_key_value_line(records, nullptr, [&](const std::string &key, const std::string &val) {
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
    });
}

std::string encode_worker_request(const WorkerRequest &req) {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::setprecision(17);

    const Target resolved_target = req.target.has_unknowns() ? get_host_target() : req.target;
    oss << kRequestHeader << "\n";
    oss << "target=" << escape_line(resolved_target.to_string()) << "\n";
    oss << "collect_profile_counters=" << (req.collect_profile_counters ? 1 : 0) << "\n";
    oss << "isolated_subgraph_id=" << req.isolated_subgraph_id << "\n";

    const Options &options = req.options;
    oss << "opt.tuning_json=" << escape_line(options.tuning.to_json()) << "\n";
    oss << "opt.profile_runs=" << options.profile_runs << "\n";
    oss << "opt.warmup_runs=" << options.warmup_runs << "\n";
    oss << "opt.input_spec=" << escape_line(options.input_spec) << "\n";
    oss << "opt.seed=" << options.seed << "\n";
    oss << "opt.memory_limit_bytes=" << options.memory_limit_bytes << "\n";
    oss << "opt.compile_specializations=" << (options.compile_specializations ? 1 : 0) << "\n";

    oss << "hw_json=" << escape_line(req.hw.to_json()) << "\n";
    if (req.candidate.has_value()) {
        oss << "candidate_tree=" << escape_line(req.candidate->to_json()) << "\n";
    }
    oss << req.param_records;
    return oss.str();
}

WorkerRequest parse_worker_request(const std::string &text) {
    WorkerRequest req;
    req.options.sandbox_mode = SandboxMode::InProcess;

    std::string target_str;
    std::string hw_json;
    for_each_key_value_line(text, kRequestHeader, [&](const std::string &key, const std::string &val) {
        if (starts_with(key, "opt.")) {
            parse_worker_option_field(key.substr(4), val, &req.options);
        } else if (starts_with(key, "param.")) {
            req.param_records += key + "=" + val + "\n";
        } else if (key == "target") {
            target_str = unescape_line(val);
        } else if (key == "collect_profile_counters") {
            req.collect_profile_counters = parse_bool_val(val);
        } else if (key == "isolated_subgraph_id") {
            req.isolated_subgraph_id = parse_int_val(val, -1);
        } else if (key == "hw_json") {
            hw_json = unescape_line(val);
        } else if (key == "candidate_tree" && !req.candidate.has_value()) {
            req.candidate = ScheduleTree::parse_json(unescape_line(val));
        }
    });

    req.target = target_str.empty() ? get_host_target() : Target(target_str);
    req.hw = hw_json.empty() ? HardwareProfile::probe_for_target(req.target) :
                               HardwareProfile::parse_json(hw_json);
    return req;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
