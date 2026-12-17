#include "runner/Bindings.h"

#include "ASLog.h"
#include "util/ScalarType.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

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
        // Fallback when neither `input_spec`, `estimate()`, nor a nonzero `default_value()`
        // is provided: use 1 / 1.0, then clamp to `[min_value, max_value]` below.
        chosen_i = 1;
        chosen_d = 1.0;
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
    const uint64_t vu = static_cast<uint64_t>((std::max<int64_t>)(0, vi));
    bind_scalar_parameter(p, vi, vu, vd, /*clamp_to_range=*/true);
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
    bool bool_val = (((h ^ static_cast<uint64_t>(c0 + c1)) & 1ULL) != 0);

    store_halide_element(dst, ht, int_val, flt_val, bool_val);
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

bool can_use_interleaved_hwc_storage(const Parameter &p,
                                     int dims,
                                     const std::vector<int> &extents) {
    if (dims != 3 || extents.size() != 3 || extents[2] < 1 || extents[2] > 4) {
        return false;
    }
    if (!p.defined() || !p.is_buffer()) {
        return true;
    }
    if (p.stride_constraint(0).defined() || p.stride_constraint(1).defined()) {
        return false;
    }
    if (p.stride_constraint(2).defined()) {
        auto st2 = try_eval_const_int64(p.stride_constraint(2));
        return st2.has_value() && *st2 == 1;
    }
    return true;
}

Buffer<> allocate_shaped_buffer(Type t,
                                const std::vector<int> &mins,
                                const std::vector<int> &extents,
                                const Parameter &constraint_param,
                                const std::string &name,
                                bool prefer_interleaved_hwc = false) {
    const int dims = static_cast<int>(extents.size());
    if (dims == 0) {
        return Buffer<>::make_scalar(t, name);
    }
    std::vector<int> storage_order =
        (prefer_interleaved_hwc && can_use_interleaved_hwc_storage(constraint_param, dims, extents)) ?
            std::vector<int>{2, 0, 1} :
            choose_storage_order_from_constraints(constraint_param, dims);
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

void reset_stage_schedule_to_default(const Function &fn,
                                     Definition &def,
                                     bool is_update,
                                     bool preserve_specializations) {
    if (!def.defined()) {
        return;
    }
    if (!preserve_specializations) {
        def.specializations().clear();
    } else {
        for (Specialization &sp : def.specializations()) {
            if (sp.failure_message.empty() && sp.definition.defined()) {
                reset_stage_schedule_to_default(fn, sp.definition, is_update, true);
            }
        }
    }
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

// Resets `fn`'s FuncSchedule and stage schedules to Halide defaults, computed and stored inline
// or (`at_root`) at root.
void reset_function_schedule(Function &fn, bool at_root, bool preserve_specializations = true) {
    FuncSchedule &fs = fn.schedule();
    fs.store_level() = at_root ? LoopLevel::root() : LoopLevel::inlined();
    fs.compute_level() = at_root ? LoopLevel::root() : LoopLevel::inlined();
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
        reset_stage_schedule_to_default(fn, fn.definition(), /*is_update=*/false,
                                        preserve_specializations);
    }
    const int num_updates = static_cast<int>(fn.updates().size());
    for (int u = 0; u < num_updates; ++u) {
        reset_stage_schedule_to_default(fn, fn.update(u), /*is_update=*/true,
                                        preserve_specializations);
    }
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
        reset_function_schedule(kv.second, /*at_root=*/false);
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

void reset_pipeline_schedules_in_place(Pipeline &pipeline, bool preserve_specializations) {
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

    // Undo any eager `in(...)` / `clone_in(...)` call substitutions before clearing `wrappers()`
    // so repeated in-place applications do not leave orphaned `$N` wrapper functions in the AST.
    for (int pass = 0; pass < 3; ++pass) {
        std::map<FunctionPtr, FunctionPtr> unwrap_subs;
        for (const auto &kv : env) {
            const Function &fn = kv.second;
            for (const auto &w : fn.schedule().wrappers()) {
                if (w.second.defined()) {
                    FunctionPtr orig = fn.get_contents();
                    orig.follow_global_wrappers = true;
                    unwrap_subs[w.second] = orig;
                }
            }
            const Function gw = fn.global_wrapper();
            if (gw.get_contents().defined()) {
                FunctionPtr orig = fn.get_contents();
                orig.follow_global_wrappers = false;
                unwrap_subs[gw.get_contents()] = orig;
            }
        }
        if (unwrap_subs.empty()) {
            break;
        }
        for (auto &kv : env) {
            Function &fn = kv.second;
            std::map<FunctionPtr, FunctionPtr> local_subs;
            for (const auto &s : unwrap_subs) {
                if (s.first.same_as(fn.get_contents())) {
                    continue;
                }
                FunctionPtr repl = s.second;
                if (fn.get_contents().group() == repl.group()) {
                    repl.weaken();
                }
                local_subs[s.first] = repl;
            }
            if (!local_subs.empty()) {
                fn.substitute_calls(local_subs);
            }
        }
    }

    env = build_environment(out_funcs);
    for (auto &kv : env) {
        Function &fn = kv.second;
        if (fn.global_wrapper().get_contents().defined()) {
            std::vector<Definition> upds = fn.updates();
            fn.update_with_deserialization(
                fn.name(), fn.origin_name(), fn.output_types(), fn.required_types(),
                fn.required_dimensions(), fn.args(), fn.schedule(), fn.definition(), upds,
                fn.debug_file(), fn.output_buffers(), fn.extern_arguments(),
                fn.extern_function_name(), fn.extern_definition_name_mangling(),
                fn.extern_function_device_api(), fn.extern_definition_proxy_expr(),
                fn.is_tracing_loads(), fn.is_tracing_stores(), fn.is_tracing_realizations(),
                fn.is_tracing_bounds_required(), fn.get_trace_tags(), fn.should_not_profile(),
                fn.profiler_display_name(), fn.frozen(), FunctionPtr());
        }
        reset_function_schedule(fn, /*at_root=*/out_names.count(fn.name()) > 0,
                                preserve_specializations);
    }
}

namespace {

// Allocates zero-initialized output realization buffers sized from `dag` estimates or `spec`.
void allocate_pipeline_output_buffers(const Pipeline &pipeline,
                                      const FuncGraphInfo &dag,
                                      const ParsedInputSpec &spec,
                                      int64_t min_spatial,
                                      bool use_proxy_scale,
                                      std::vector<Buffer<>> &output_buffers,
                                      bool interleaved_hwc = false,
                                      const std::vector<int> *spatial_override = nullptr,
                                      int64_t max_regime_spatial = 0) {
    const bool apply_spatial_override =
        spatial_override != nullptr && !spatial_override->empty() &&
        dag.max_pyramid_depth <= 1 && pipeline.requirements().empty();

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
                const bool is_spatial_dim = !(dims >= 3 && d >= 2);
                if (apply_spatial_override && is_spatial_dim &&
                    d < static_cast<int>(spatial_override->size())) {
                    ext_v = std::max<int64_t>(1, (*spatial_override)[static_cast<size_t>(d)]);
                } else if (use_proxy_scale) {
                    if (ext_v > min_spatial && ext_v > 64) {
                        ext_v = min_spatial;
                    }
                } else {
                    if (d < static_cast<int>(spec.output_extents.size())) {
                        ext_v = std::max<int64_t>(1, spec.output_extents[d]);
                    }
                    if (max_regime_spatial > 0 && is_spatial_dim &&
                        ext_v > max_regime_spatial && ext_v > min_spatial) {
                        ext_v = std::max<int64_t>(min_spatial, max_regime_spatial);
                    }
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
            Buffer<> out_buf = allocate_shaped_buffer(
                out_types[t_idx], mins, extents, out_p, bname, interleaved_hwc);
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
            clean_handlers.custom_print = &quiet_jit_print;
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

    pad_and_populate_input_buffers(inferred, newly_allocated_inputs, options.seed, io);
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

PreparedPipelineIO prepare_regime_pipeline_io(Pipeline &pipeline,
                                              const FuncGraphInfo &dag,
                                              const Target &target,
                                              const Options &options,
                                              bool interleaved_hwc,
                                              const std::vector<int> &spatial_override) {
    user_assert(pipeline.defined()) << "prepare_regime_pipeline_io: pipeline is undefined\n";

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
    const int64_t min_spatial =
        !spatial_override.empty() ? int64_t{1} : (((raw_min_spatial + 31) / 32) * 32);
    constexpr int64_t kMaxRegimeSpatial = 512;
    allocate_pipeline_output_buffers(
        pipeline, dag, spec, min_spatial, /*use_proxy_scale=*/false, io.output_buffers,
        interleaved_hwc, &spatial_override,
        spatial_override.empty() ? kMaxRegimeSpatial : int64_t{0});

    std::set<std::string> newly_allocated_inputs;
    for (InferredArgument &ia : inferred) {
        if (!ia.param.defined() || !ia.param.is_buffer()) {
            continue;
        }
        ia.param.set_buffer(Buffer<>());
        newly_allocated_inputs.insert(ia.param.name());
    }

    if (!newly_allocated_inputs.empty()) {
        Target jit_target = host_can_jit_target(target) ?
                                target.without_feature(Target::NoBoundsQuery)
                                    .without_feature(Target::NoRuntime) :
                                get_host_target()
                                    .without_feature(Target::NoBoundsQuery)
                                    .without_feature(Target::NoRuntime);

        bool inferred_ok = false;
        if (!jit_target.has_unknowns() && jit_target.supported()) {
            JITHandlers clean_handlers;
            clean_handlers.custom_print = &quiet_jit_print;
            clean_handlers.custom_error = &BoundsQueryJITContext::error_cb;

            BoundsQueryJITContext bctx;
            bctx.handlers = clean_handlers;
            try {
                pipeline.infer_input_bounds(&bctx, Realization(io.output_buffers), jit_target);
                inferred_ok = !bctx.had_error;
            } catch (...) {
                inferred_ok = false;
            }
        }

        if (!inferred_ok) {
            allocate_static_fallback_inputs(
                inferred, io.output_buffers, min_spatial, !spatial_override.empty());
        }

        for (InferredArgument &ia : inferred) {
            if (!ia.param.defined() || !ia.param.is_buffer() ||
                !newly_allocated_inputs.count(ia.param.name())) {
                continue;
            }
            const Buffer<> cur = ia.param.buffer();
            if (!cur.defined()) {
                continue;
            }
            const int dims = cur.dimensions();
            std::vector<int> mins(static_cast<size_t>(dims), 0);
            std::vector<int> extents(static_cast<size_t>(dims), 1);
            bool need_realloc = false;
            for (int d = 0; d < dims; ++d) {
                int64_t lo = cur.dim(d).min();
                int64_t hi = static_cast<int64_t>(cur.dim(d).max()) + 1;
                if (spatial_override.empty()) {
                    const auto est_min = try_eval_const_int64(ia.param.min_constraint_estimate(d));
                    const auto est_ext = try_eval_const_int64(ia.param.extent_constraint_estimate(d));
                    if (est_min.has_value() && est_ext.has_value() && *est_ext > 0 &&
                        *est_ext <= kMaxRegimeSpatial) {
                        const int64_t nlo = (std::min)(lo, *est_min);
                        const int64_t nhi = (std::max)(hi, *est_min + *est_ext);
                        if (nlo < lo || nhi > hi) {
                            lo = nlo;
                            hi = nhi;
                            need_realloc = true;
                        }
                    }
                }
                mins[static_cast<size_t>(d)] = static_cast<int>(lo);
                extents[static_cast<size_t>(d)] = static_cast<int>((std::max<int64_t>)(1, hi - lo));
            }
            if (interleaved_hwc && can_use_interleaved_hwc_storage(ia.param, dims, extents)) {
                need_realloc = true;
            }
            if (need_realloc) {
                ia.param.set_buffer(allocate_shaped_buffer(
                    ia.param.type(), mins, extents, ia.param, ia.param.name(), interleaved_hwc));
            }
        }
    }

    pad_and_populate_input_buffers(inferred, newly_allocated_inputs, options.seed, io);
    return io;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
