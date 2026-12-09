#include "TraceAnalyzer.h"

#include "ASLog.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

constexpr uint64_t kMaxProxyTraceEvents = 5000000;
constexpr int64_t kDefaultSpatialExtent = 1024;
constexpr int64_t kMaxAllocBytesPerBuffer = (int64_t(256) << 20);

uint64_t splitmix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

uint64_t hash_string_fnv1a(const std::string &s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

std::string to_lower_ascii(const std::string &s) {
    std::string out = s;
    for (char &c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::vector<InferredArgument> collect_pipeline_inferred_args(const Pipeline &p) {
    if (!p.defined()) {
        return {};
    }
    std::vector<Function> out_funcs;
    for (const Func &f : p.outputs()) {
        out_funcs.push_back(f.function());
    }
    std::vector<Stmt> reqs = p.requirements();
    Stmt req_stmt = reqs.empty() ? Stmt() : Block::make(reqs);
    return Halide::Internal::infer_arguments(req_stmt, out_funcs);
}

halide_scalar_value_t extract_scalar_value(const Parameter &p) {
    halide_scalar_value_t sv{};
    Type t = p.type();
    if (t.is_bool()) {
        sv.u.b = p.scalar<bool>();
    } else if (t.is_int()) {
        switch (t.bits()) {
        case 8:
            sv.u.i8 = p.scalar<int8_t>();
            break;
        case 16:
            sv.u.i16 = p.scalar<int16_t>();
            break;
        case 32:
            sv.u.i32 = p.scalar<int32_t>();
            break;
        case 64:
            sv.u.i64 = p.scalar<int64_t>();
            break;
        default:
            break;
        }
    } else if (t.is_uint()) {
        switch (t.bits()) {
        case 8:
            sv.u.u8 = p.scalar<uint8_t>();
            break;
        case 16:
            sv.u.u16 = p.scalar<uint16_t>();
            break;
        case 32:
            sv.u.u32 = p.scalar<uint32_t>();
            break;
        case 64:
            sv.u.u64 = p.scalar<uint64_t>();
            break;
        default:
            break;
        }
    } else if (t.is_bfloat()) {
        sv.u.u16 = p.scalar<bfloat16_t>().to_bits();
    } else if (t.is_float()) {
        switch (t.bits()) {
        case 16:
            sv.u.u16 = p.scalar<float16_t>().to_bits();
            break;
        case 32:
            sv.u.f32 = p.scalar<float>();
            break;
        case 64:
            sv.u.f64 = p.scalar<double>();
            break;
        default:
            break;
        }
    } else if (t.is_handle()) {
        sv.u.u64 = p.scalar<uint64_t>();
    }
    return sv;
}

std::optional<double> try_eval_const_double(const Expr &e) {
    if (!e.defined()) {
        return std::nullopt;
    }
    Expr s = simplify(substitute_var_estimates(e));
    if (auto ci = as_const_int(s)) {
        return static_cast<double>(*ci);
    }
    if (auto cu = as_const_uint(s)) {
        return static_cast<double>(*cu);
    }
    if (auto cf = as_const_float(s)) {
        return *cf;
    }
    return std::nullopt;
}

std::optional<int64_t> try_eval_const_int64(const Expr &e) {
    if (!e.defined()) {
        return std::nullopt;
    }
    Expr s = simplify(substitute_var_estimates(e));
    if (auto ci = as_const_int(s)) {
        return *ci;
    }
    if (auto cu = as_const_uint(s)) {
        uint64_t max_i64 = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
        return static_cast<int64_t>(std::min(*cu, max_i64));
    }
    return std::nullopt;
}

struct ParsedInputSpec {
    std::vector<int> output_extents;
    std::map<std::string, double> scalar_overrides;
};

ParsedInputSpec try_load_input_spec(const std::string &path) {
    ParsedInputSpec spec;
    if (path.empty()) {
        return spec;
    }
    std::ifstream in(path, std::ios::in | std::ios::binary);
    if (!in.is_open()) {
        return spec;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string text = ss.str();

    // Parse optional "output_extents": [w, h, ...]
    auto ext_pos = text.find("\"output_extents\"");
    if (ext_pos != std::string::npos) {
        auto lb = text.find('[', ext_pos);
        auto rb = (lb != std::string::npos) ? text.find(']', lb) : std::string::npos;
        if (lb != std::string::npos && rb != std::string::npos && rb > lb) {
            std::string arr = text.substr(lb + 1, rb - lb - 1);
            std::stringstream as(arr);
            std::string tok;
            while (std::getline(as, tok, ',')) {
                try {
                    size_t idx = 0;
                    long long v = std::stoll(tok, &idx);
                    if (idx > 0 && v > 0 && v <= (1LL << 24)) {
                        spec.output_extents.push_back(static_cast<int>(v));
                    }
                } catch (...) {
                }
            }
        }
    }

    // Parse optional "scalars": { "name": number, ... }
    auto sc_pos = text.find("\"scalars\"");
    if (sc_pos != std::string::npos) {
        auto lb = text.find('{', sc_pos);
        auto rb = (lb != std::string::npos) ? text.find('}', lb) : std::string::npos;
        if (lb != std::string::npos && rb != std::string::npos && rb > lb) {
            std::string body = text.substr(lb + 1, rb - lb - 1);
            size_t pos = 0;
            while (pos < body.size()) {
                auto q1 = body.find('"', pos);
                if (q1 == std::string::npos) {
                    break;
                }
                auto q2 = body.find('"', q1 + 1);
                if (q2 == std::string::npos) {
                    break;
                }
                std::string key = body.substr(q1 + 1, q2 - q1 - 1);
                auto colon = body.find(':', q2 + 1);
                if (colon == std::string::npos) {
                    break;
                }
                auto comma = body.find(',', colon + 1);
                std::string val_str = (comma == std::string::npos) ?
                                          body.substr(colon + 1) :
                                          body.substr(colon + 1, comma - colon - 1);
                try {
                    double v = std::stod(val_str);
                    if (std::isfinite(v)) {
                        spec.scalar_overrides[key] = v;
                    }
                } catch (...) {
                }
                if (comma == std::string::npos) {
                    break;
                }
                pos = comma + 1;
            }
        }
    }
    return spec;
}

void bind_default_scalar_parameter(Parameter &p, const ParsedInputSpec &spec) {
    const std::string &pname = p.name();
    auto ov_it = spec.scalar_overrides.find(pname);
    const bool has_override = (ov_it != spec.scalar_overrides.end());

    if (p.has_scalar_value() && !has_override) {
        return;
    }

    Type t = p.type();
    std::optional<double> chosen_d;
    std::optional<int64_t> chosen_i;

    if (has_override) {
        chosen_d = ov_it->second;
        chosen_i = static_cast<int64_t>(std::llround(ov_it->second));
    } else if (p.estimate().defined()) {
        chosen_d = try_eval_const_double(p.estimate());
        chosen_i = try_eval_const_int64(p.estimate());
    } else if (p.default_value().defined()) {
        auto def_d = try_eval_const_double(p.default_value());
        if (def_d && *def_d != 0.0) {
            chosen_d = def_d;
            chosen_i = try_eval_const_int64(p.default_value());
        }
    }

    if (!chosen_d) {
        std::string low = to_lower_ascii(pname);
        if (low.find("white") != std::string::npos) {
            chosen_i = (t.bits() <= 8) ? 250 : 1023;
            chosen_d = static_cast<double>(*chosen_i);
        } else if (low.find("black") != std::string::npos) {
            chosen_i = 16;
            chosen_d = 16.0;
        } else if (low.find("level") != std::string::npos) {
            chosen_i = 8;
            chosen_d = 8.0;
        } else if (low.find("color_temp") != std::string::npos || low.find("kelvin") != std::string::npos) {
            chosen_i = 3700;
            chosen_d = 3700.0;
        } else if (low.find("contrast") != std::string::npos) {
            chosen_i = 50;
            chosen_d = 50.0;
        } else if (low.find("sigma") != std::string::npos) {
            chosen_i = 4;
            chosen_d = 0.1;
        } else if (low.find("alpha") != std::string::npos) {
            chosen_i = 1;
            chosen_d = 0.5;
        } else {
            chosen_i = 1;
            chosen_d = 1.0;
        }
    }

    // Clamp to [min_value, max_value] constraints if specified on the Parameter.
    if (auto mn_d = try_eval_const_double(p.min_value())) {
        if (chosen_d && *chosen_d < *mn_d) {
            chosen_d = *mn_d;
        }
    }
    if (auto mx_d = try_eval_const_double(p.max_value())) {
        if (chosen_d && *chosen_d > *mx_d) {
            chosen_d = *mx_d;
        }
    }
    if (auto mn_i = try_eval_const_int64(p.min_value())) {
        if (chosen_i && *chosen_i < *mn_i) {
            chosen_i = *mn_i;
        }
    }
    if (auto mx_i = try_eval_const_int64(p.max_value())) {
        if (chosen_i && *chosen_i > *mx_i) {
            chosen_i = *mx_i;
        }
    }

    const double vd = chosen_d.value_or(1.0);
    const int64_t vi = chosen_i.value_or(static_cast<int64_t>(std::llround(vd)));

    if (t.is_bool()) {
        p.set_scalar<bool>(vi != 0);
    } else if (t.is_int()) {
        switch (t.bits()) {
        case 8:
            p.set_scalar<int8_t>(static_cast<int8_t>(std::clamp<int64_t>(vi, -128, 127)));
            break;
        case 16:
            p.set_scalar<int16_t>(static_cast<int16_t>(std::clamp<int64_t>(vi, -32768, 32767)));
            break;
        case 32:
            p.set_scalar<int32_t>(static_cast<int32_t>(
                std::clamp<int64_t>(vi, std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max())));
            break;
        case 64:
            p.set_scalar<int64_t>(vi);
            break;
        default:
            break;
        }
    } else if (t.is_uint()) {
        uint64_t vu = static_cast<uint64_t>(std::max<int64_t>(0, vi));
        switch (t.bits()) {
        case 8:
            p.set_scalar<uint8_t>(static_cast<uint8_t>(std::min<uint64_t>(vu, 255)));
            break;
        case 16:
            p.set_scalar<uint16_t>(static_cast<uint16_t>(std::min<uint64_t>(vu, 65535)));
            break;
        case 32:
            p.set_scalar<uint32_t>(static_cast<uint32_t>(std::min<uint64_t>(vu, 0xffffffffULL)));
            break;
        case 64:
            p.set_scalar<uint64_t>(vu);
            break;
        default:
            break;
        }
    } else if (t.is_bfloat()) {
        p.set_scalar<bfloat16_t>(bfloat16_t(static_cast<float>(vd)));
    } else if (t.is_float()) {
        switch (t.bits()) {
        case 16:
            p.set_scalar<float16_t>(float16_t(static_cast<float>(vd)));
            break;
        case 32:
            p.set_scalar<float>(static_cast<float>(vd));
            break;
        case 64:
            p.set_scalar<double>(vd);
            break;
        default:
            break;
        }
    } else if (t.is_handle()) {
        p.set_scalar<uint64_t>(0);
    }
}

void write_synthetic_element(uint8_t *dst,
                             const halide_type_t &ht,
                             int64_t c0,
                             int64_t c1,
                             uint64_t h) {
    int64_t ramp = ((c0 * 3 + c1 * 5) & 31);
    int64_t step = (c0 >= 64) ? 16 : 0;
    int64_t jitter = static_cast<int64_t>(h & 15ULL);
    int64_t int_val = 1 + ((ramp + step + jitter) % 64);  // Strictly in [1, 64]

    double ramp_f = static_cast<double>((c0 * 7 + c1 * 13) & 63) / 63.0;
    double step_f = (c0 >= 64) ? 0.25 : 0.0;
    double jitter_f = static_cast<double>((h >> 8) & 255ULL) / 255.0;
    double flt_val = 0.1 + 0.8 * (0.55 * ramp_f + 0.25 * step_f + 0.20 * jitter_f);  // In [0.1, 0.9]

    if (ht.code == halide_type_uint && ht.bits == 1) {
        uint8_t b = static_cast<uint8_t>((h ^ static_cast<uint64_t>(c0 + c1)) & 1ULL);
        std::memcpy(dst, &b, 1);
        return;
    }

    if (ht.code == halide_type_uint) {
        switch (ht.bits) {
        case 8: {
            uint8_t v = static_cast<uint8_t>(int_val);
            std::memcpy(dst, &v, sizeof(v));
            return;
        }
        case 16: {
            uint16_t v = static_cast<uint16_t>(int_val);
            std::memcpy(dst, &v, sizeof(v));
            return;
        }
        case 32: {
            uint32_t v = static_cast<uint32_t>(int_val);
            std::memcpy(dst, &v, sizeof(v));
            return;
        }
        case 64: {
            uint64_t v = static_cast<uint64_t>(int_val);
            std::memcpy(dst, &v, sizeof(v));
            return;
        }
        default:
            break;
        }
    } else if (ht.code == halide_type_int) {
        switch (ht.bits) {
        case 8: {
            int8_t v = static_cast<int8_t>(int_val);
            std::memcpy(dst, &v, sizeof(v));
            return;
        }
        case 16: {
            int16_t v = static_cast<int16_t>(int_val);
            std::memcpy(dst, &v, sizeof(v));
            return;
        }
        case 32: {
            int32_t v = static_cast<int32_t>(int_val);
            std::memcpy(dst, &v, sizeof(v));
            return;
        }
        case 64: {
            int64_t v = int_val;
            std::memcpy(dst, &v, sizeof(v));
            return;
        }
        default:
            break;
        }
    } else if (ht.code == halide_type_bfloat && ht.bits == 16) {
        uint16_t bits = bfloat16_t(static_cast<float>(flt_val)).to_bits();
        std::memcpy(dst, &bits, sizeof(bits));
        return;
    } else if (ht.code == halide_type_float) {
        switch (ht.bits) {
        case 16: {
            uint16_t bits = float16_t(static_cast<float>(flt_val)).to_bits();
            std::memcpy(dst, &bits, sizeof(bits));
            return;
        }
        case 32: {
            float v = static_cast<float>(flt_val);
            std::memcpy(dst, &v, sizeof(v));
            return;
        }
        case 64: {
            double v = flt_val;
            std::memcpy(dst, &v, sizeof(v));
            return;
        }
        default:
            break;
        }
    }

    std::memset(dst, 0, std::max(1, ht.bytes()));
}

void populate_synthetic_buffer(Buffer<> &buf, const std::string &name, uint64_t seed) {
    if (!buf.defined()) {
        return;
    }
    halide_buffer_t *raw = buf.raw_buffer();
    if (!raw || !raw->host) {
        return;
    }

    const int dims = raw->dimensions;
    const halide_type_t ht = raw->type;
    const int elem_bytes = std::max(1, ht.bytes());
    const uint64_t base_seed = seed ^ hash_string_fnv1a(name);

    if (dims == 0) {
        write_synthetic_element(raw->host, ht, 0, 0, splitmix64(base_seed));
        buf.set_host_dirty(true);
        return;
    }

    for (int d = 0; d < dims; ++d) {
        if (raw->dim[d].extent <= 0) {
            return;
        }
    }

    std::vector<int> idx(dims, 0);
    while (true) {
        int64_t elem_offset = 0;
        uint64_t coord_mix = base_seed;
        for (int d = 0; d < dims; ++d) {
            int64_t coord = static_cast<int64_t>(raw->dim[d].min) + idx[d];
            elem_offset += static_cast<int64_t>(idx[d]) * static_cast<int64_t>(raw->dim[d].stride);
            coord_mix = splitmix64(coord_mix ^ static_cast<uint64_t>(coord + 0x9e3779b9LL * (d + 1)));
        }
        int64_t c0 = static_cast<int64_t>(raw->dim[0].min) + idx[0];
        int64_t c1 = (dims >= 2) ? (static_cast<int64_t>(raw->dim[1].min) + idx[1]) : 0;
        write_synthetic_element(raw->host + elem_offset * elem_bytes, ht, c0, c1, coord_mix);

        int carry = 0;
        while (carry < dims) {
            ++idx[carry];
            if (idx[carry] < raw->dim[carry].extent) {
                break;
            }
            idx[carry] = 0;
            ++carry;
        }
        if (carry == dims) {
            break;
        }
    }

    buf.set_host_dirty(true);
}

std::vector<int> choose_storage_order_from_constraints(const Parameter &p, int dims) {
    std::vector<int> order(dims);
    for (int d = 0; d < dims; ++d) {
        order[d] = d;
    }
    if (!p.defined() || !p.is_buffer() || dims <= 1) {
        return order;
    }
    int unit_stride_dim = -1;
    for (int d = 1; d < dims; ++d) {
        if (auto st = try_eval_const_int64(p.stride_constraint(d))) {
            if (*st == 1) {
                unit_stride_dim = d;
                break;
            }
        }
    }
    if (unit_stride_dim > 0) {
        order.clear();
        order.push_back(unit_stride_dim);
        for (int d = 0; d < dims; ++d) {
            if (d != unit_stride_dim) {
                order.push_back(d);
            }
        }
    }
    return order;
}

Buffer<> allocate_shaped_buffer(Type t,
                                const std::vector<int> &mins,
                                const std::vector<int> &extents,
                                const Parameter &constraint_param,
                                const std::string &name) {
    const int dims = static_cast<int>(extents.size());
    if (dims == 0) {
        return Buffer<>::make_scalar(t, name);
    }
    std::vector<int> storage_order = choose_storage_order_from_constraints(constraint_param, dims);
    Buffer<> buf(t, extents, storage_order, name);
    bool any_nonzero_min = false;
    for (int m : mins) {
        if (m != 0) {
            any_nonzero_min = true;
            break;
        }
    }
    if (any_nonzero_min) {
        buf.set_min(mins);
    }
    return buf;
}

void reset_stage_schedule_to_default(const Function &fn, Definition &def, bool is_update) {
    if (!def.defined()) {
        return;
    }
    def.specializations().clear();
    StageSchedule &ss = def.schedule();
    ss.splits().clear();
    ss.prefetches().clear();
    ss.fuse_level() = FuseLoopLevel();
    ss.fused_pairs().clear();
    ss.touched() = false;
    ss.allow_race_conditions() = false;
    ss.atomic() = false;
    ss.override_atomic_associativity_test() = false;
    ss.stream_stores() = false;
    ss.stream_loads_names() = std::vector<std::string>{};

    ss.dims().clear();
    const auto &pure_args = fn.args();
    if (!is_update) {
        ForType ft = fn.has_extern_definition() ? ForType::Extern : ForType::Serial;
        for (const std::string &arg : pure_args) {
            ss.dims().push_back(Dim{arg, ft, DeviceAPI::None, DimType::PureVar, Partition::Auto});
        }
    } else {
        for (const ReductionVariable &rv : ss.rvars()) {
            bool pure_rv = can_parallelize_rvar(rv.var, fn.name(), def);
            ss.dims().push_back(Dim{rv.var,
                                    ForType::Serial,
                                    DeviceAPI::None,
                                    pure_rv ? DimType::PureRVar : DimType::ImpureRVar,
                                    Partition::Auto});
        }
        const auto &upd_args = def.args();
        for (size_t i = 0; i < upd_args.size() && i < pure_args.size(); ++i) {
            const Variable *v = upd_args[i].as<Variable>();
            if (v && !v->param.defined() && !v->reduction_domain.defined() && v->name == pure_args[i]) {
                ss.dims().push_back(Dim{v->name, ForType::Serial, DeviceAPI::None, DimType::PureVar, Partition::Auto});
            }
        }
    }
    ss.dims().push_back(Dim{Var::outermost().name(), ForType::Serial, DeviceAPI::None, DimType::PureVar, Partition::Auto});
}

bool host_can_jit_target(const Target &target) {
    if (target.has_unknowns()) {
        return false;
    }
    Target host = get_host_target();
    if (host.has_unknowns() || !host.supported()) {
        return false;
    }
    return target.os == host.os && target.arch == host.arch && target.bits == host.bits;
}

struct BoundsQueryJITContext : JITUserContext {
    bool had_error = false;
    std::string error_msg;

    static void quiet_print_cb(JITUserContext *, const char *) {
    }

    static void error_cb(JITUserContext *ucon, const char *msg) {
        if (ucon) {
            auto *self = static_cast<BoundsQueryJITContext *>(ucon);
            self->had_error = true;
            if (msg) {
                self->error_msg += msg;
            }
        }
    }
};

struct FuncTraceAccumulator {
    uint64_t loads = 0;
    uint64_t stores = 0;
    uint64_t realizations = 0;
    std::vector<int64_t> min_coord;
    std::vector<int64_t> max_coord;
    bool has_prev_load = false;
    std::vector<int32_t> prev_load_coord;
    uint64_t stride_sum = 0;
    uint64_t stride_samples = 0;
    uint64_t non_monotonic_steps = 0;
    uint64_t same_outer_steps = 0;

    void expand_coords(int dims, int d, int64_t cmin, int64_t cmax) {
        if (static_cast<int>(min_coord.size()) < dims) {
            min_coord.resize(dims, std::numeric_limits<int64_t>::max());
            max_coord.resize(dims, std::numeric_limits<int64_t>::min());
        }
        min_coord[d] = std::min(min_coord[d], cmin);
        max_coord[d] = std::max(max_coord[d], cmax);
    }
};

struct ProxyTraceJITContext : JITUserContext {
    std::mutex mutex;
    std::atomic<uint64_t> event_count{0};
    std::atomic<int32_t> next_id{1};
    std::atomic<bool> hit_event_cap{false};
    std::atomic<bool> had_runtime_error{false};
    std::string error_message;
    std::unordered_map<std::string, FuncTraceAccumulator> accumulators;

    static void quiet_print_cb(JITUserContext *, const char *) {
    }

    static void error_cb(JITUserContext *ucon, const char *msg) {
        if (!ucon) {
            return;
        }
        auto *self = static_cast<ProxyTraceJITContext *>(ucon);
        if (self->hit_event_cap.load(std::memory_order_relaxed)) {
            return;  // Expected termination triggered by event cap.
        }
        self->had_runtime_error.store(true, std::memory_order_relaxed);
        if (msg) {
            std::scoped_lock<std::mutex> lock(self->mutex);
            self->error_message += msg;
        }
    }

    static int32_t trace_cb(JITUserContext *ucon, const halide_trace_event_t *ev) {
        if (!ucon || !ev) {
            return 0;
        }
        auto *self = static_cast<ProxyTraceJITContext *>(ucon);
        uint64_t cur = self->event_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (cur > kMaxProxyTraceEvents) {
            self->hit_event_cap.store(true, std::memory_order_relaxed);
            return halide_error_code_trace_failed;
        }

        int32_t id = self->next_id.fetch_add(1, std::memory_order_relaxed);
        if (id <= 0) {
            id = 1;
        }

        if (!ev->func || ev->func[0] == '\0') {
            return id;
        }

        if (ev->event != halide_trace_load &&
            ev->event != halide_trace_store &&
            ev->event != halide_trace_begin_realization &&
            ev->event != halide_trace_bounds_required) {
            return id;
        }

        std::scoped_lock<std::mutex> lock(self->mutex);
        FuncTraceAccumulator &acc = self->accumulators[ev->func];

        if (ev->event == halide_trace_begin_realization ||
            ev->event == halide_trace_bounds_required) {
            if (ev->event == halide_trace_begin_realization) {
                acc.realizations += 1;
            }
            if (ev->coordinates && ev->dimensions >= 2) {
                int spatial_dims = ev->dimensions / 2;
                for (int d = 0; d < spatial_dims; ++d) {
                    int64_t rmin = ev->coordinates[2 * d];
                    int64_t rext = ev->coordinates[2 * d + 1];
                    if (rext > 0) {
                        acc.expand_coords(spatial_dims, d, rmin, rmin + rext - 1);
                    }
                }
            }
            return id;
        }

        const int lanes = std::max<int32_t>(1, ev->lanes);
        const int spatial_dims = (ev->coordinates && ev->dimensions > 0) ? (ev->dimensions / lanes) : 0;

        if (ev->event == halide_trace_store) {
            acc.stores += static_cast<uint64_t>(lanes);
            for (int d = 0; d < spatial_dims; ++d) {
                for (int l = 0; l < lanes; ++l) {
                    int64_t c = ev->coordinates[d * lanes + l];
                    acc.expand_coords(spatial_dims, d, c, c);
                }
            }
        } else if (ev->event == halide_trace_load) {
            acc.loads += static_cast<uint64_t>(lanes);
            for (int d = 0; d < spatial_dims; ++d) {
                for (int l = 0; l < lanes; ++l) {
                    int64_t c = ev->coordinates[d * lanes + l];
                    acc.expand_coords(spatial_dims, d, c, c);
                }
            }
            if (spatial_dims >= 1) {
                if (lanes > 1) {
                    int64_t lane_delta = std::abs(static_cast<int64_t>(ev->coordinates[1]) -
                                                  static_cast<int64_t>(ev->coordinates[0]));
                    if (lane_delta > 0 && lane_delta <= 4096) {
                        acc.stride_sum += static_cast<uint64_t>(lane_delta);
                        acc.stride_samples += 1;
                    }
                } else {
                    if (acc.has_prev_load && static_cast<int>(acc.prev_load_coord.size()) == spatial_dims) {
                        bool same_outer = true;
                        for (int d = 1; d < spatial_dims; ++d) {
                            if (ev->coordinates[d] != acc.prev_load_coord[d]) {
                                same_outer = false;
                                break;
                            }
                        }
                        if (same_outer) {
                            int64_t delta0 = static_cast<int64_t>(ev->coordinates[0]) -
                                             static_cast<int64_t>(acc.prev_load_coord[0]);
                            acc.same_outer_steps += 1;
                            if (delta0 != 0 && std::abs(delta0) <= 4096) {
                                acc.stride_sum += static_cast<uint64_t>(std::abs(delta0));
                                acc.stride_samples += 1;
                            }
                            if (delta0 < -8 || std::abs(delta0) > 32) {
                                acc.non_monotonic_steps += 1;
                            }
                        }
                    } else {
                        acc.prev_load_coord.resize(spatial_dims);
                        acc.has_prev_load = true;
                    }
                    for (int d = 0; d < spatial_dims; ++d) {
                        acc.prev_load_coord[d] = ev->coordinates[d];
                    }
                }
            }
        }

        return id;
    }
};

bool has_unbounded_gather_consumer(const FuncGraphInfo &dag, int node_idx) {
    const FuncNode &node = dag.nodes[node_idx];
    if (!node.func.schedule().bounds().empty()) {
        return false;
    }
    for (const std::string &cname : node.consumers) {
        const FuncNode *cnode = dag.find_node(cname);
        if (!cnode) {
            continue;
        }
        for (const EdgeFootprint &ef : cnode->incoming_edges) {
            if (ef.producer_name == node.name && ef.has_data_dependent_gather) {
                return true;
            }
        }
    }
    return false;
}

}  // namespace

ScopedParameterBindings::ScopedParameterBindings(const Pipeline &p) {
    std::vector<InferredArgument> inferred = collect_pipeline_inferred_args(p);
    saved_.reserve(inferred.size());
    for (const InferredArgument &ia : inferred) {
        if (!ia.param.defined() || ia.arg.name == "__user_context") {
            continue;
        }
        SavedParam sp;
        sp.param = ia.param;
        if (ia.param.is_buffer()) {
            sp.old_buffer = ia.param.buffer();
        } else {
            sp.had_scalar = ia.param.has_scalar_value();
            if (sp.had_scalar) {
                sp.old_scalar = extract_scalar_value(ia.param);
            }
        }
        saved_.push_back(std::move(sp));
    }
}

ScopedParameterBindings::~ScopedParameterBindings() {
    restore();
}

ScopedParameterBindings::ScopedParameterBindings(ScopedParameterBindings &&other) noexcept
    : saved_(std::move(other.saved_)) {
    other.saved_.clear();
}

ScopedParameterBindings &ScopedParameterBindings::operator=(ScopedParameterBindings &&other) noexcept {
    if (this != &other) {
        restore();
        saved_ = std::move(other.saved_);
        other.saved_.clear();
    }
    return *this;
}

void ScopedParameterBindings::restore() {
    for (SavedParam &sp : saved_) {
        if (!sp.param.defined()) {
            continue;
        }
        try {
            if (sp.param.is_buffer()) {
                sp.param.set_buffer(sp.old_buffer);
            } else if (sp.had_scalar) {
                Type t = sp.param.type();
                Type scalar_t = t.is_handle() ? UInt(64) : t;
                sp.param.set_scalar(scalar_t, sp.old_scalar);
            }
        } catch (...) {
        }
    }
    saved_.clear();
}

Pipeline clone_unscheduled_pipeline(const Pipeline &src) {
    if (!src.defined()) {
        return Pipeline();
    }

    std::vector<Function> src_outputs;
    for (const Func &f : src.outputs()) {
        src_outputs.push_back(f.function());
    }

    std::map<std::string, Function> env = build_environment(src_outputs);
    auto [copy_outputs, copy_env] = Halide::Internal::deep_copy(src_outputs, env);

    for (auto &kv : copy_env) {
        Function &fn = kv.second;
        FuncSchedule &fs = fn.schedule();

        fs.store_level() = LoopLevel::inlined();
        fs.compute_level() = LoopLevel::inlined();
        fs.hoist_storage_level() = LoopLevel::inlined();
        fs.storage_splits().clear();
        fs.storage_dims().clear();
        for (const std::string &arg : fn.args()) {
            fs.storage_dims().push_back(StorageDim{arg, Expr(), Expr(), Expr(), true});
        }
        fs.wrappers().clear();
        fs.memory_type() = MemoryType::Auto;
        fs.gpu_max_registers() = 0;
        fs.memoized() = false;
        fs.memoize_eviction_key() = Expr();
        fs.async() = false;
        fs.ring_buffer() = Expr();

        if (fn.has_pure_definition() || fn.has_extern_definition()) {
            reset_stage_schedule_to_default(fn, fn.definition(), /*is_update=*/false);
        }
        const int num_updates = static_cast<int>(fn.updates().size());
        for (int u = 0; u < num_updates; ++u) {
            reset_stage_schedule_to_default(fn, fn.update(u), /*is_update=*/true);
        }
    }

    std::vector<Func> out_funcs;
    out_funcs.reserve(copy_outputs.size());
    for (Function &out_fn : copy_outputs) {
        out_fn.schedule().compute_level() = LoopLevel::root();
        out_fn.schedule().store_level() = LoopLevel::root();
        out_funcs.emplace_back(out_fn);
    }

    Pipeline cloned(out_funcs, src.requirements());
    Pipeline mutable_src = src;
    const auto &jit_externs = mutable_src.get_jit_externs();
    if (!jit_externs.empty()) {
        cloned.set_jit_externs(jit_externs);
    }
    return cloned;
}

void reset_pipeline_schedules_in_place(Pipeline &pipeline) {
    if (!pipeline.defined()) {
        return;
    }

    std::vector<Function> out_funcs;
    std::set<std::string> out_names;
    for (const Func &f : pipeline.outputs()) {
        out_funcs.push_back(f.function());
        out_names.insert(f.name());
    }

    std::map<std::string, Function> env = build_environment(out_funcs);
    for (auto &kv : env) {
        Function &fn = kv.second;
        FuncSchedule &fs = fn.schedule();

        const bool is_out = out_names.count(fn.name()) > 0;
        fs.store_level() = is_out ? LoopLevel::root() : LoopLevel::inlined();
        fs.compute_level() = is_out ? LoopLevel::root() : LoopLevel::inlined();
        fs.hoist_storage_level() = LoopLevel::inlined();
        fs.storage_splits().clear();
        fs.storage_dims().clear();
        for (const std::string &arg : fn.args()) {
            fs.storage_dims().push_back(StorageDim{arg, Expr(), Expr(), Expr(), true});
        }
        fs.wrappers().clear();
        fs.memory_type() = MemoryType::Auto;
        fs.gpu_max_registers() = 0;
        fs.memoized() = false;
        fs.memoize_eviction_key() = Expr();
        fs.async() = false;
        fs.ring_buffer() = Expr();

        if (fn.has_pure_definition() || fn.has_extern_definition()) {
            reset_stage_schedule_to_default(fn, fn.definition(), /*is_update=*/false);
        }
        const int num_updates = static_cast<int>(fn.updates().size());
        for (int u = 0; u < num_updates; ++u) {
            reset_stage_schedule_to_default(fn, fn.update(u), /*is_update=*/true);
        }
    }
}

namespace {

// Allocates zero-initialized output realization buffers sized from `dag` estimates or `spec`.
void allocate_pipeline_output_buffers(const Pipeline &pipeline,
                                      const FuncGraphInfo &dag,
                                      const ParsedInputSpec &spec,
                                      int64_t min_spatial,
                                      bool use_proxy_scale,
                                      std::vector<Buffer<>> &output_buffers) {
    for (const Func &out_func : pipeline.outputs()) {
        const Function &fn = out_func.function();
        const FuncNode *node = dag.find_node(fn.name());
        const int dims = fn.dimensions();
        const auto &out_params = fn.output_buffers();
        Parameter first_out_param = out_params.empty() ? Parameter() : out_params[0];

        std::vector<int> mins(dims, 0);
        std::vector<int> extents(dims, static_cast<int>(kDefaultSpatialExtent));

        int64_t running_bytes = std::max<int64_t>(1, node ? node->bytes_per_point : 4);
        for (int d = 0; d < dims; ++d) {
            int64_t min_v = (node && d < static_cast<int>(node->root_bounds.size())) ?
                                node->root_bounds[d].min_est :
                                0;
            int64_t ext_v = (node && d < static_cast<int>(node->root_bounds.size())) ?
                                node->root_bounds[d].extent_est :
                                (d == 2 && dims == 3 ? 3 : kDefaultSpatialExtent);
            bool is_hard_const = (node && d < static_cast<int>(node->root_bounds.size())) ?
                                     node->root_bounds[d].is_constant :
                                     false;

            if (first_out_param.defined()) {
                if (auto cm = try_eval_const_int64(first_out_param.min_constraint(d))) {
                    min_v = *cm;
                    is_hard_const = true;
                }
                if (auto ce = try_eval_const_int64(first_out_param.extent_constraint(d))) {
                    ext_v = std::max<int64_t>(1, *ce);
                    is_hard_const = true;
                }
            }

            if (!is_hard_const) {
                if (use_proxy_scale) {
                    if (ext_v > min_spatial && ext_v > 64) {
                        ext_v = min_spatial;
                    }
                } else if (d < static_cast<int>(spec.output_extents.size())) {
                    ext_v = std::max<int64_t>(1, spec.output_extents[d]);
                }
                if (running_bytes * ext_v > kMaxAllocBytesPerBuffer && ext_v > min_spatial) {
                    ext_v = std::max<int64_t>(min_spatial, kMaxAllocBytesPerBuffer / std::max<int64_t>(1, running_bytes));
                }
            }

            ext_v = std::clamp<int64_t>(ext_v, 1, (1LL << 24));
            mins[d] = static_cast<int>(std::clamp<int64_t>(min_v, -(1LL << 24), (1LL << 24)));
            extents[d] = static_cast<int>(ext_v);
            running_bytes *= ext_v;
        }

        const auto &out_types = fn.output_types();
        for (size_t t_idx = 0; t_idx < out_types.size(); ++t_idx) {
            Parameter out_p = (t_idx < out_params.size()) ? out_params[t_idx] : first_out_param;
            std::string bname = out_types.size() > 1 ?
                                    (fn.name() + "." + std::to_string(t_idx)) :
                                    fn.name();
            Buffer<> out_buf = allocate_shaped_buffer(out_types[t_idx], mins, extents, out_p, bname);
            if (out_buf.raw_buffer() && out_buf.raw_buffer()->host) {
                std::memset(out_buf.raw_buffer()->host, 0, out_buf.size_in_bytes());
                out_buf.set_host_dirty(true);
            }
            output_buffers.push_back(std::move(out_buf));
        }
    }
}

// Allocates fallback input buffers statically when JIT `infer_input_bounds` cannot run.
void allocate_static_fallback_inputs(std::vector<InferredArgument> &inferred,
                                     const std::vector<Buffer<>> &output_buffers,
                                     int64_t min_spatial,
                                     bool use_proxy_scale) {
    const int ref_spatial = (!output_buffers.empty() && output_buffers[0].dimensions() >= 1) ?
                                output_buffers[0].dim(0).extent() + 64 :
                                static_cast<int>(min_spatial + 64);
    for (InferredArgument &ia : inferred) {
        if (!ia.param.defined() || !ia.param.is_buffer() || ia.param.buffer().defined()) {
            continue;
        }
        Parameter &p = ia.param;
        const int pdims = p.dimensions();
        std::vector<int> mins(pdims, 0);
        std::vector<int> extents(pdims, ref_spatial);
        for (int d = 0; d < pdims; ++d) {
            if (auto cm = try_eval_const_int64(p.min_constraint(d))) {
                mins[d] = static_cast<int>(*cm);
            } else if (auto em = try_eval_const_int64(p.min_constraint_estimate(d))) {
                mins[d] = static_cast<int>(*em) - (use_proxy_scale ? 16 : 0);
            } else {
                mins[d] = -16;
            }

            if (auto ce = try_eval_const_int64(p.extent_constraint(d))) {
                extents[d] = std::max(1, static_cast<int>(*ce));
            } else if (auto ee = try_eval_const_int64(p.extent_constraint_estimate(d))) {
                const int est_e = std::max(1, static_cast<int>(*ee));
                extents[d] = (use_proxy_scale && est_e > 64 && est_e > ref_spatial) ?
                                 ref_spatial :
                                 (est_e + (est_e > 64 ? 32 : 0));
            } else if (d == 2 && pdims == 3) {
                extents[d] = 4;
            }
        }
        p.set_buffer(allocate_shaped_buffer(p.type(), mins, extents, p, p.name()));
    }
}

// Grows every newly allocated input that declares estimates for all dimensions to cover the
// union of its estimate box and its inferred bounds, matching RunGen's `estimate_then_auto`.
// A bounds query alone under-sizes inputs whose required region depends on their own extent
// (e.g. a reduction over the whole input, as in a bilateral-grid splat), which would make the
// harness time a much smaller problem than the one users run.
void widen_inputs_to_estimates(std::vector<InferredArgument> &inferred,
                               const std::set<std::string> &newly_allocated_inputs) {
    for (InferredArgument &ia : inferred) {
        if (!ia.param.defined() || !ia.param.is_buffer() || !newly_allocated_inputs.count(ia.param.name())) {
            continue;
        }
        const Buffer<> cur = ia.param.buffer();
        const int dims = ia.param.dimensions();
        std::vector<int> mins(dims), extents(dims);
        bool all_estimated = dims > 0;
        bool grows = !cur.defined();
        for (int d = 0; d < dims && all_estimated; ++d) {
            const std::optional<int64_t> est_min = try_eval_const_int64(ia.param.min_constraint_estimate(d));
            const std::optional<int64_t> est_ext = try_eval_const_int64(ia.param.extent_constraint_estimate(d));
            all_estimated = est_min.has_value() && est_ext.has_value() && *est_ext > 0;
            if (!all_estimated) {
                break;
            }
            int64_t lo = *est_min, hi = *est_min + *est_ext;
            if (cur.defined() && d < cur.dimensions()) {
                lo = (std::min)(lo, static_cast<int64_t>(cur.dim(d).min()));
                hi = (std::max)(hi, static_cast<int64_t>(cur.dim(d).max()) + 1);
                grows = grows || lo < cur.dim(d).min() || hi > cur.dim(d).max() + 1;
            }
            mins[d] = static_cast<int>(lo);
            extents[d] = static_cast<int>(hi - lo);
        }
        if (all_estimated && grows) {
            ia.param.set_buffer(allocate_shaped_buffer(ia.param.type(), mins, extents, ia.param, ia.param.name()));
        }
    }
}

// Pads unconstrained spatial input buffers by +-32 elements to absorb candidate vector tails,
// fills newly allocated buffers with deterministic synthetic data, and records `io.input_buffers`.
void pad_and_populate_input_buffers(std::vector<InferredArgument> &inferred,
                                    const std::set<std::string> &newly_allocated_inputs,
                                    bool use_proxy_scale,
                                    uint64_t seed,
                                    PreparedPipelineIO &io) {
    for (InferredArgument &ia : inferred) {
        if (!ia.param.defined() || !ia.param.is_buffer()) {
            if (ia.buffer.defined()) {
                io.input_buffers[ia.arg.name] = ia.buffer;
            }
            continue;
        }
        Buffer<> b = ia.param.buffer();
        if (!b.defined()) {
            continue;
        }
        if (newly_allocated_inputs.count(ia.param.name()) > 0) {
            populate_synthetic_buffer(b, ia.param.name(), seed);
        }
        io.input_buffers[ia.param.name()] = b;
    }
}

// Summarizes raw per-Func trace accumulators into `report` and refines dynamic LUT/histogram
// root bounds in `dag`.
void finalize_proxy_trace_summaries(const Pipeline &pipeline,
                                    const ProxyTraceJITContext &ctx,
                                    FuncGraphInfo &dag,
                                    TraceReport &report) {
    report.trace_succeeded = true;
    for (const auto &[fname, acc] : ctx.accumulators) {
        FuncTraceSummary summary;
        summary.func_name = fname;
        summary.loads = acc.loads;
        summary.stores = acc.stores;
        summary.realizations = acc.realizations;

        const size_t num_dims = acc.min_coord.size();
        summary.observed_min.resize(num_dims, 0);
        summary.observed_extent.resize(num_dims, 1);
        for (size_t d = 0; d < num_dims; ++d) {
            if (acc.max_coord[d] >= acc.min_coord[d]) {
                summary.observed_min[d] = acc.min_coord[d];
                summary.observed_extent[d] = acc.max_coord[d] - acc.min_coord[d] + 1;
            }
        }

        summary.empirical_reuse_per_store =
            (acc.stores > 0) ? (static_cast<double>(acc.loads) / static_cast<double>(acc.stores)) : 1.0;
        summary.inner_load_stride_abs =
            (acc.stride_samples > 0) ?
                std::max(1, static_cast<int>((acc.stride_sum + acc.stride_samples / 2) / acc.stride_samples)) :
                1;
        summary.has_non_monotonic_access =
            (acc.non_monotonic_steps > 0 &&
             acc.non_monotonic_steps * 8 >= std::max<uint64_t>(1, acc.same_outer_steps));

        report.func_summaries[fname] = summary;
    }

    bool proxy_matches_full_scale = false;
    if (!pipeline.outputs().empty()) {
        const FuncNode *out0 = dag.find_node(pipeline.outputs()[0].name());
        if (out0 && out0->root_bounds.size() == report.proxy_output_extents.size()) {
            proxy_matches_full_scale = true;
            for (size_t d = 0; d < out0->root_bounds.size(); ++d) {
                if (out0->root_bounds[d].extent_est != report.proxy_output_extents[d]) {
                    proxy_matches_full_scale = false;
                    break;
                }
            }
        }
    }

    for (FuncNode &node : dag.nodes) {
        auto sit = report.func_summaries.find(node.name);
        if (sit == report.func_summaries.end()) {
            continue;
        }
        const FuncTraceSummary &sum = sit->second;
        const bool is_gather_lut = (node.cut_reason == "data_dependent_gather" ||
                                    node.cut_reason == "histogram_scatter");
        if ((!proxy_matches_full_scale && !is_gather_lut) ||
            sum.observed_extent.size() != node.root_bounds.size()) {
            continue;
        }

        bool updated = false;
        for (size_t d = 0; d < node.root_bounds.size(); ++d) {
            if (!node.root_bounds[d].is_constant && sum.observed_extent[d] > 0) {
                node.root_bounds[d].min_est = sum.observed_min[d];
                node.root_bounds[d].extent_est = sum.observed_extent[d];
                updated = true;
            }
        }
        if (updated) {
            int64_t pts = 1;
            for (const DimBound &db : node.root_bounds) {
                pts *= std::max<int64_t>(1, db.extent_est);
            }
            node.estimated_root_points = std::max<int64_t>(1, pts);
            node.estimated_root_bytes = std::max<int64_t>(
                node.bytes_per_point, node.estimated_root_points * node.bytes_per_point);
        }
    }
}

}  // namespace

PreparedPipelineIO prepare_pipeline_io(Pipeline &pipeline,
                                       const FuncGraphInfo &dag,
                                       const Target &target,
                                       const Options &options,
                                       bool use_proxy_scale) {
    user_assert(pipeline.defined()) << "prepare_pipeline_io: pipeline is undefined\n";

    PreparedPipelineIO io;
    ParsedInputSpec spec = try_load_input_spec(options.input_spec);
    std::vector<InferredArgument> inferred = collect_pipeline_inferred_args(pipeline);

    for (InferredArgument &ia : inferred) {
        if (ia.param.defined() && !ia.param.is_buffer() && ia.arg.name != "__user_context") {
            bind_default_scalar_parameter(ia.param, spec);
        }
    }

    const int64_t raw_min_spatial = std::max<int64_t>(
        128, (int64_t(1) << std::min(dag.max_pyramid_depth + 2, 10)) + 32);
    const int64_t min_spatial = ((raw_min_spatial + 31) / 32) * 32;
    allocate_pipeline_output_buffers(pipeline, dag, spec, min_spatial, use_proxy_scale, io.output_buffers);

    std::set<std::string> newly_allocated_inputs;
    bool any_unbound_input = false;
    for (InferredArgument &ia : inferred) {
        if (!ia.param.defined() || !ia.param.is_buffer()) {
            continue;
        }
        if (use_proxy_scale || !ia.param.buffer().defined()) {
            ia.param.set_buffer(Buffer<>());
            newly_allocated_inputs.insert(ia.param.name());
            any_unbound_input = true;
        }
    }

    if (any_unbound_input) {
        Target jit_target = host_can_jit_target(target) ?
                                target.without_feature(Target::NoBoundsQuery)
                                    .without_feature(Target::NoRuntime) :
                                get_host_target()
                                    .without_feature(Target::NoBoundsQuery)
                                    .without_feature(Target::NoRuntime);

        bool inferred_ok = false;
        if (!jit_target.has_unknowns() && jit_target.supported()) {
            // Pass per-call handlers via JITUserContext (`&bctx`) so `pipeline`'s compiled JIT cache stays warm.
            JITHandlers clean_handlers;
            clean_handlers.custom_print = &BoundsQueryJITContext::quiet_print_cb;
            clean_handlers.custom_error = &BoundsQueryJITContext::error_cb;

            BoundsQueryJITContext bctx;
            bctx.handlers = clean_handlers;
            try {
                pipeline.infer_input_bounds(&bctx, Realization(io.output_buffers), jit_target);
                inferred_ok = !bctx.had_error;
            } catch (const std::exception &e) {
                aslog(1) << "ProfileGuided: infer_input_bounds fallback (" << e.what() << ")\n";
                inferred_ok = false;
            } catch (...) {
                inferred_ok = false;
            }
        }

        if (!inferred_ok) {
            allocate_static_fallback_inputs(inferred, io.output_buffers, min_spatial, use_proxy_scale);
        }
        if (!use_proxy_scale) {
            widen_inputs_to_estimates(inferred, newly_allocated_inputs);
        }
    }

    pad_and_populate_input_buffers(inferred, newly_allocated_inputs, use_proxy_scale, options.seed, io);
    if (aslog::aslog_level() >= 2) {
        auto shape = [](const Buffer<> &b) {
            std::string s;
            for (int d = 0; d < b.dimensions(); ++d) {
                s += (d ? "x" : "") + std::to_string(b.dim(d).extent());
            }
            return s;
        };
        for (const Buffer<> &b : io.output_buffers) {
            aslog(2) << "ProfileGuided [IO]: output " << b.name() << " " << shape(b) << "\n";
        }
        for (const auto &[name, b] : io.input_buffers) {
            aslog(2) << "ProfileGuided [IO]: input " << name << " " << shape(b) << "\n";
        }
    }
    return io;
}

TraceReport run_proxy_trace(const Pipeline &pipeline,
                            const Target &target,
                            const Options &options,
                            FuncGraphInfo &dag) {
    (void)target;
    TraceReport report;
    if (!pipeline.defined() || dag.nodes.empty()) {
        return report;
    }

    Target host = get_host_target();
    if (host.has_unknowns() || !host.supported()) {
        aslog(1) << "ProfileGuided: host target does not support JIT proxy tracing; skipping Phase 1 trace.\n";
        return report;
    }

    host = host.without_feature(Target::NoBoundsQuery)
               .without_feature(Target::NoRuntime)
               .without_feature(Target::Profile)
               .without_feature(Target::ProfileByTimer);

    Target trace_target = host.with_feature(Target::TraceRealizations)
                              .with_feature(Target::TraceBoundsRequired);

    auto execute_trace_attempt = [&](bool materialize_all_safe_funcs, ProxyTraceJITContext &ctx) -> bool {
        ScopedParameterBindings param_guard(pipeline);
        Pipeline cloned = clone_unscheduled_pipeline(pipeline);

        const int num_nodes = static_cast<int>(dag.nodes.size());
        for (int i = 0; i < num_nodes; ++i) {
            const FuncNode &node = dag.nodes[i];
            if (node.is_output || node.is_extern) {
                continue;
            }
            const bool should_root = materialize_all_safe_funcs ?
                                         (node.estimated_root_bytes <= (int64_t(64) << 20) &&
                                          !has_unbounded_gather_consumer(dag, i) &&
                                          (node.is_structural_cut || node.consumers.size() >= 2 || (i % 6 == 0))) :
                                         (node.is_structural_cut && !has_unbounded_gather_consumer(dag, i));
            if (should_root) {
                cloned.get_func(static_cast<size_t>(i)).compute_root();
            }
        }

        PreparedPipelineIO io = prepare_pipeline_io(cloned, dag, host, options, /*use_proxy_scale=*/true);
        if (io.output_buffers.empty()) {
            return false;
        }

        report.proxy_output_extents.clear();
        const Buffer<> &primary_out = io.output_buffers.front();
        for (int d = 0; d < primary_out.dimensions(); ++d) {
            report.proxy_output_extents.push_back(primary_out.dim(d).extent());
        }

        cloned.trace_pipeline();

        JITHandlers handlers;
        handlers.custom_print = &ProxyTraceJITContext::quiet_print_cb;
        handlers.custom_error = &ProxyTraceJITContext::error_cb;
        handlers.custom_trace = &ProxyTraceJITContext::trace_cb;
        cloned.jit_handlers() = handlers;
        ctx.handlers = handlers;

        cloned.realize(&ctx, Realization(io.output_buffers), trace_target);
        return !ctx.had_runtime_error.load(std::memory_order_relaxed);
    };

    ProxyTraceJITContext ctx;
    bool ok = false;
    try {
        ok = execute_trace_attempt(/*materialize_all_safe_funcs=*/true, ctx);
    } catch (const std::exception &e) {
        aslog(1) << "ProfileGuided: full-materialized proxy trace retrying (" << e.what() << ")\n";
    } catch (...) {
    }

    if (!ok) {
        ProxyTraceJITContext retry_ctx;
        try {
            ok = execute_trace_attempt(/*materialize_all_safe_funcs=*/false, retry_ctx);
            if (ok) {
                ctx.accumulators = std::move(retry_ctx.accumulators);
                ctx.hit_event_cap.store(retry_ctx.hit_event_cap.load());
            } else {
                aslog(1) << "ProfileGuided: proxy trace failed (" << retry_ctx.error_message << ")\n";
            }
        } catch (const std::exception &e) {
            aslog(1) << "ProfileGuided: proxy trace skipped (" << e.what() << ")\n";
        } catch (...) {
            aslog(1) << "ProfileGuided: proxy trace skipped (unknown exception)\n";
        }
    }

    if (!ok) {
        report.trace_succeeded = false;
        return report;
    }

    finalize_proxy_trace_summaries(pipeline, ctx, dag, report);
    aslog(1) << "ProfileGuided: proxy trace succeeded (" << report.func_summaries.size()
             << " funcs traced" << (ctx.hit_event_cap.load() ? ", capped at 5M events" : "")
             << ")\n";
    return report;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
