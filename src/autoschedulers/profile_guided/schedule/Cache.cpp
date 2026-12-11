#include "schedule/Cache.h"

#include "ASLog.h"
#include "runner/Bindings.h"
#include "util/Sha256.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <locale>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <process.h>
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {
namespace {

namespace fs = std::filesystem;

constexpr const char *kCacheKeyFormatTag = "PGAS_CACHE_V2";
constexpr const char *kCacheEntryMagic = "PGAS_CACHE_ENTRY_V2";
constexpr size_t kMaxCacheEntryBytes = 64u * 1024u * 1024u;
constexpr size_t kMaxHashedInputBytes = 1024u * 1024u;
constexpr size_t kMaxHashedEmbeddedBufferBytes = 64u * 1024u;

// -----------------------------------------------------------------------------
// Canonical Pipeline IR & Estimates Fingerprinting Helpers
// -----------------------------------------------------------------------------

void append_expr(std::ostringstream &os, const Expr &e) {
    if (!e.defined()) {
        os << "<undef>";
    } else {
        os << e;
        os.unsetf(std::ios::floatfield);
    }
}

void append_stmt(std::ostringstream &os, const Stmt &s) {
    if (!s.defined()) {
        os << "<undef>";
    } else {
        os << s;
        os.unsetf(std::ios::floatfield);
    }
}

void append_definition(std::ostringstream &os, const Definition &def, int depth = 0) {
    if (!def.defined()) {
        os << "def=<undef>\n";
        return;
    }
    os << "def(init=" << (def.is_init() ? 1 : 0) << ",depth=" << depth << "):\n";
    os << "  pred=";
    append_expr(os, def.predicate());
    os << "\n";

    const auto &args = def.args();
    os << "  lhs(" << args.size() << ")=";
    for (size_t i = 0; i < args.size(); ++i) {
        if (i > 0) {
            os << ",";
        }
        append_expr(os, args[i]);
    }
    os << "\n";

    const auto &vals = def.values();
    os << "  rhs(" << vals.size() << ")=";
    for (size_t i = 0; i < vals.size(); ++i) {
        if (i > 0) {
            os << ",";
        }
        append_expr(os, vals[i]);
    }
    os << "\n";

    const auto &rvars = def.schedule().rvars();
    if (!rvars.empty()) {
        os << "  rvars(" << rvars.size() << "):\n";
        for (const ReductionVariable &rv : rvars) {
            os << "    rv=" << rv.var << "[min=";
            append_expr(os, rv.min);
            os << ",ext=";
            append_expr(os, rv.extent);
            os << "]\n";
        }
    }

    const auto &specs = def.specializations();
    if (!specs.empty()) {
        os << "  specs(" << specs.size() << "):\n";
        for (const Specialization &spec : specs) {
            os << "    cond=";
            append_expr(os, spec.condition);
            os << ";fail=" << spec.failure_message << "\n";
            append_definition(os, spec.definition, depth + 1);
        }
    }
}

class ParameterAndBufferCollector : public IRGraphVisitor {
    using IRGraphVisitor::visit;

    std::set<std::string> visited_funcs_;
    std::set<std::string> seen_params_;
    std::set<std::string> seen_buffers_;

    void record_param(const Parameter &p) {
        if (p.defined() && p.name() != "__user_context") {
            if (seen_params_.insert(p.name()).second) {
                params.emplace_back(p.name(), p);
            }
        }
    }

    void record_buffer(const Buffer<> &b) {
        if (b.defined()) {
            if (seen_buffers_.insert(b.name()).second) {
                buffers.emplace_back(b.name(), b);
            }
        }
    }

    void visit(const Load *op) override {
        IRGraphVisitor::visit(op);
        record_param(op->param);
        record_buffer(op->image);
    }

    void visit(const Variable *op) override {
        IRGraphVisitor::visit(op);
        record_param(op->param);
        record_buffer(op->image);
    }

    void visit(const Call *op) override {
        IRGraphVisitor::visit(op);
        if (op->func.defined()) {
            visit_function(Function(op->func));
        }
        record_param(op->param);
        record_buffer(op->image);
    }

public:
    std::vector<std::pair<std::string, Parameter>> params;
    std::vector<std::pair<std::string, Buffer<>>> buffers;

    void visit_function(const Function &fn) {
        if (!visited_funcs_.insert(fn.name()).second) {
            return;
        }
        fn.accept(this);
        if (fn.has_extern_definition()) {
            for (const ExternFuncArgument &arg : fn.extern_arguments()) {
                if (arg.is_func() && arg.func.defined()) {
                    visit_function(Function(arg.func));
                } else if (arg.is_buffer()) {
                    record_buffer(arg.buffer);
                } else if (arg.is_image_param()) {
                    record_param(arg.image_param);
                } else if (arg.is_expr() && arg.expr.defined()) {
                    include(arg.expr);
                }
            }
        }
    }

    void visit_stmt(const Stmt &s) {
        if (s.defined()) {
            include(s);
        }
    }
};

void append_parameter_metadata(std::ostringstream &os, const Parameter &p) {
    if (!p.defined()) {
        os << "param=<undef>\n";
        return;
    }
    os << "param=" << p.name() << ";type=" << p.type()
       << ";is_buf=" << (p.is_buffer() ? 1 : 0)
       << ";dims=" << p.dimensions();
    if (p.is_buffer()) {
        os << ";align=" << p.host_alignment()
           << ";mem=" << static_cast<int>(p.memory_type()) << "\n";
        for (int d = 0; d < p.dimensions(); ++d) {
            os << "  dim[" << d << "]:min_c=";
            append_expr(os, p.min_constraint(d));
            os << ",ext_c=";
            append_expr(os, p.extent_constraint(d));
            os << ",stride_c=";
            append_expr(os, p.stride_constraint(d));
            os << ",min_est=";
            append_expr(os, p.min_constraint_estimate(d));
            os << ",ext_est=";
            append_expr(os, p.extent_constraint_estimate(d));
            os << "\n";
        }
        const Buffer<void> bound = p.buffer();
        if (bound.defined()) {
            os << "  bound_shape:";
            for (int d = 0; d < bound.dimensions(); ++d) {
                os << "[" << bound.dim(d).min() << ","
                   << bound.dim(d).extent() << ","
                   << bound.dim(d).stride() << "]";
            }
            os << "\n";
        }
    } else {
        os << ";def=";
        append_expr(os, p.default_value());
        os << ";min=";
        append_expr(os, p.min_value());
        os << ";max=";
        append_expr(os, p.max_value());
        os << ";est=";
        append_expr(os, p.estimate());
        if (p.has_scalar_value() && !p.type().is_handle()) {
            os << ";val=";
            append_expr(os, p.scalar_expr());
        }
        os << "\n";
    }
}

void append_optional_file_digest(std::ostringstream &os, const std::string &path_str) {
    if (path_str.empty()) {
        return;
    }
    std::error_code ec;
    const fs::path p(path_str);
    if (!fs::is_regular_file(p, ec) || ec) {
        return;
    }
    const uintmax_t fsize = fs::file_size(p, ec);
    if (ec) {
        return;
    }
    std::ifstream in(p, std::ios::in | std::ios::binary);
    if (!in.is_open()) {
        return;
    }
    Sha256Hasher hasher;
    size_t remaining = static_cast<size_t>(std::min<uintmax_t>(fsize, kMaxHashedInputBytes));
    char chunk[4096];
    while (remaining > 0 && in.good()) {
        const size_t to_read = std::min<size_t>(remaining, sizeof(chunk));
        in.read(chunk, static_cast<std::streamsize>(to_read));
        const std::streamsize got = in.gcount();
        if (got <= 0) {
            break;
        }
        hasher.update(chunk, static_cast<size_t>(got));
        remaining -= static_cast<size_t>(got);
    }
    os << "input_spec_file_bytes=" << fsize << ";head_sha256=" << hasher.finalize_hex() << "\n";
}

// -----------------------------------------------------------------------------
// Disk Cache Parsing & Atomic Persistence Helpers
// -----------------------------------------------------------------------------

bool is_valid_cache_key(std::string_view key) {
    if (key.empty() || key.size() > 256u) {
        return false;
    }
    for (char ch : key) {
        const auto c = static_cast<unsigned char>(ch);
        const bool ok = (c >= '0' && c <= '9') ||
                        (c >= 'a' && c <= 'z') ||
                        (c >= 'A' && c <= 'Z') ||
                        c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool read_header_line(std::string_view payload, size_t &pos, std::string_view *out_line) {
    if (pos >= payload.size()) {
        return false;
    }
    const size_t nl = payload.find('\n', pos);
    if (nl == std::string_view::npos) {
        return false;
    }
    *out_line = payload.substr(pos, nl - pos);
    pos = nl + 1;
    return true;
}

bool parse_sized_block(std::string_view payload,
                       size_t &pos,
                       std::string_view expected_prefix,
                       std::string *out_block) {
    std::string_view header;
    if (!read_header_line(payload, pos, &header)) {
        return false;
    }
    if (header.size() <= expected_prefix.size() ||
        header.substr(0, expected_prefix.size()) != expected_prefix) {
        return false;
    }
    const std::string_view len_str = header.substr(expected_prefix.size());
    size_t block_len = 0;
    const char *begin = len_str.data();
    const char *end = begin + len_str.size();
    const auto [ptr, ec] = std::from_chars(begin, end, block_len);
    if (ec != std::errc() || ptr != end) {
        return false;
    }
    if (block_len >= payload.size() - pos) {
        return false;
    }
    if (payload[pos + block_len] != '\n') {
        return false;
    }
    *out_block = std::string(payload.substr(pos, block_len));
    pos += block_len + 1;
    return true;
}

std::string make_temp_suffix() {
    static std::atomic<uint64_t> counter{1};
    const uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
    const uint64_t ticks = static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
#ifdef _WIN32
    const uint64_t pid = static_cast<uint64_t>(_getpid());
#else
    const uint64_t pid = static_cast<uint64_t>(getpid());
#endif
    uint64_t mix = ticks ^ (seq * 0x9e3779b97f4a7c15ULL) ^ (pid << 32u);
    mix ^= (mix >> 30u);
    mix *= 0xbf58476d1ce4e5b9ULL;
    mix ^= (mix >> 27u);

    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << pid << "." << std::hex << mix;
    return oss.str();
}

// SHA-256 of the binary containing this code (normally the plugin), computed once per process, so
// schedules cached by a different PGAS build are never replayed (e.g. in before/after A/B runs).
const std::string &plugin_build_identity() {
    static const std::string identity = []() -> std::string {
        std::string path;
#ifdef _WIN32
        HMODULE hm = nullptr;
        char buf[4096];
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(&plugin_build_identity), &hm) &&
            hm != nullptr) {
            const DWORD len = GetModuleFileNameA(hm, buf, static_cast<DWORD>(sizeof(buf)));
            if (len > 0 && len < sizeof(buf)) {
                path.assign(buf, len);
            }
        }
#else
        Dl_info info{};
        if (dladdr(reinterpret_cast<const void *>(&plugin_build_identity), &info) != 0 &&
            info.dli_fname != nullptr) {
            path = info.dli_fname;
        }
#endif
        std::ifstream in(path, std::ios::in | std::ios::binary);
        if (path.empty() || !in.is_open()) {
            return "unknown";
        }
        Sha256Hasher hasher;
        char chunk[1 << 16];
        while (in.read(chunk, sizeof(chunk)) || in.gcount() > 0) {
            hasher.update(chunk, static_cast<size_t>(in.gcount()));
        }
        return hasher.finalize_hex();
    }();
    return identity;
}

// Appends target, hardware topology/profile, options, and input_spec digest header.
void append_cache_environment_header(std::ostringstream &oss,
                                     const Target &target,
                                     const HardwareProfile &hw,
                                     const Options &options) {
    // Implied features are normalized in so that equivalent spellings of a target (e.g. `host`
    // and the expanded string a `.schedule.h` header records) share cache entries.
    const Target normalized_target = target
                                         .with_implied_features()
                                         .without_feature(Target::NoRuntime)
                                         .without_feature(Target::UserContext);

    oss << kCacheKeyFormatTag << "\n"
        << "halide_version=" << HALIDE_VERSION_MAJOR << "."
        << HALIDE_VERSION_MINOR << "." << HALIDE_VERSION_PATCH << "\n"
        << "plugin_build=" << plugin_build_identity() << "\n"
        << "target=" << normalized_target.to_string() << "\n";
    if (!options.hw_profile_path.empty()) {
        oss << "hw_profile=" << hw.to_json() << "\n";
    } else {
        // Hash structural hardware topology rather than empirical microbenchmark floats
        // so auto-probed warm-cache lookups remain invariant to run-to-run bandwidth jitter.
        oss << "hw_topology=" << hw.arch_family << "|"
            << hw.core_topology.performance_cores << "|"
            << hw.core_topology.efficiency_cores << "|"
            << hw.core_topology.smt_threads_per_core << "|"
            << hw.simd.vector_bits << "|"
            << hw.simd.num_vector_registers << "|"
            << hw.cache_hierarchy.cache_line_bytes << "|"
            << hw.cache_hierarchy.l1d_bytes_per_core << "|"
            << hw.cache_hierarchy.l2_bytes_per_core << "|"
            << hw.cache_hierarchy.slc_or_l3_bytes << "|"
            << (hw.gpu.present ? 1 : 0) << "|"
            << hw.gpu.compute_units << "|"
            << hw.gpu.warp_or_simdgroup_width << "|"
            << hw.gpu.threadgroup_memory_bytes << "|"
            << hw.gpu.max_threads_per_threadgroup << "\n";
    }
    oss << "options=" << options.canonical_cache_string() << "\n";
    append_optional_file_digest(oss, options.input_spec);
}

// Appends pre-existing user schedule state on `ofn` when partial/refine/retarget mode is active.
void append_partial_schedule_fingerprint(std::ostringstream &oss, const Function &ofn) {
    const FuncSchedule &ofs = ofn.schedule();
    const std::string undef_var = LoopLevel().var_name();
    const std::string inline_var = LoopLevel::inlined().var_name();
    const std::string root_var = LoopLevel::root().var_name();

    const LoopLevel &ocl = ofs.compute_level();
    const LoopLevel &osl = ofs.store_level();
    const bool has_out_buf = !ofn.output_buffers().empty();
    if (ocl.var_name() != undef_var && ocl.var_name() != inline_var &&
        !(has_out_buf && ocl.var_name() == root_var)) {
        oss << "  in_comp_lvl=" << ocl.func_name() << "." << ocl.var_name() << "\n";
    }
    if (osl.var_name() != undef_var && osl.var_name() != inline_var &&
        !(has_out_buf && osl.var_name() == root_var)) {
        oss << "  in_store_lvl=" << osl.func_name() << "." << osl.var_name() << "\n";
    }
    if (ofs.memory_type() != MemoryType::Auto) {
        oss << "  in_mem=" << static_cast<int>(ofs.memory_type()) << "\n";
    }

    const auto &sdims = ofs.storage_dims();
    const auto &pargs = ofn.args();
    bool sdim_modified = false;
    for (size_t di = 0; di < sdims.size(); ++di) {
        if (sdims[di].alignment.defined() || sdims[di].fold_factor.defined() ||
            (di < pargs.size() && sdims[di].var != pargs[di])) {
            sdim_modified = true;
            break;
        }
    }
    if (sdim_modified) {
        for (size_t di = 0; di < sdims.size(); ++di) {
            int arg_pos = -1;
            for (size_t pi = 0; pi < pargs.size(); ++pi) {
                if (pargs[pi] == sdims[di].var) {
                    arg_pos = static_cast<int>(pi);
                    break;
                }
            }
            oss << "  in_sdim[" << di << "]=arg" << arg_pos << ";align=";
            append_expr(oss, sdims[di].alignment);
            oss << ";fold=";
            append_expr(oss, sdims[di].fold_factor);
            oss << ":" << (sdims[di].fold_forward ? 1 : 0) << "\n";
        }
    }

    auto append_stage_sched = [&](int sidx, const StageSchedule &ss) {
        if (!ss.touched() && ss.splits().empty() && !ss.atomic() && !ss.allow_race_conditions()) {
            return;
        }
        oss << "  in_stage[" << sidx << "]:touched=" << (ss.touched() ? 1 : 0)
            << ";atomic=" << (ss.atomic() ? 1 : 0) << ";dims=";
        for (const Dim &d : ss.dims()) {
            oss << static_cast<int>(d.for_type) << ":" << static_cast<int>(d.dim_type) << ",";
        }
        oss << ";splits=";
        for (const Split &sp : ss.splits()) {
            oss << static_cast<int>(sp.split_type) << "(";
            append_expr(oss, sp.factor);
            oss << "),";
        }
        oss << "\n";
    };
    if (ofn.has_pure_definition()) {
        append_stage_sched(0, ofn.definition().schedule());
    }
    for (size_t u = 0; u < ofn.updates().size(); ++u) {
        append_stage_sched(static_cast<int>(u + 1), ofn.updates()[u].schedule());
    }
}

// Appends IR definitions, extern signature, output buffers, estimates, and partial schedule state.
void append_function_fingerprint(std::ostringstream &oss,
                                 const Function &fn,
                                 const std::map<std::string, Function> &orig_env,
                                 const Options &options,
                                 std::set<std::string> &output_buffer_names) {
    oss << "func=" << fn.name()
        << ";origin=" << fn.origin_name()
        << ";dims=" << fn.dimensions()
        << ";req_dims=" << fn.required_dimensions()
        << ";outputs=" << fn.outputs() << "\n";

    oss << "  out_types:";
    for (const Type &t : fn.output_types()) {
        oss << " " << t;
    }
    oss << "\n";

    if (!fn.required_types().empty()) {
        oss << "  req_types:";
        for (const Type &t : fn.required_types()) {
            oss << " " << t;
        }
        oss << "\n";
    }

    oss << "  pure_args:";
    for (const std::string &a : fn.args()) {
        oss << " " << a;
    }
    oss << "\n";

    if (fn.has_pure_definition()) {
        append_definition(oss, fn.definition());
    }

    const auto &updates = fn.updates();
    if (!updates.empty()) {
        oss << "  updates(" << updates.size() << "):\n";
        for (const Definition &upd : updates) {
            append_definition(oss, upd);
        }
    }

    if (fn.has_extern_definition()) {
        oss << "  extern=" << fn.extern_function_name()
            << ";mangling=" << static_cast<int>(fn.extern_definition_name_mangling())
            << ";dev=" << static_cast<int>(fn.extern_function_device_api())
            << ";proxy=";
        append_expr(oss, fn.extern_definition_proxy_expr());
        oss << "\n";
        const auto &ext_args = fn.extern_arguments();
        oss << "  extern_args(" << ext_args.size() << "):\n";
        for (const ExternFuncArgument &ea : ext_args) {
            oss << "    type=" << static_cast<int>(ea.arg_type) << ";val=";
            if (ea.is_func() && ea.func.defined()) {
                oss << Function(ea.func).name();
            } else if (ea.is_buffer() && ea.buffer.defined()) {
                oss << ea.buffer.name();
            } else if (ea.is_image_param() && ea.image_param.defined()) {
                oss << ea.image_param.name();
            } else if (ea.is_expr()) {
                append_expr(oss, ea.expr);
            }
            oss << "\n";
        }
    }

    const auto &out_bufs = fn.output_buffers();
    for (size_t i = 0; i < out_bufs.size(); ++i) {
        if (out_bufs[i].defined()) {
            output_buffer_names.insert(out_bufs[i].name());
            oss << "  out_buf[" << i << "]:";
            append_parameter_metadata(oss, out_bufs[i]);
        }
    }

    const auto *estimates_ptr = &fn.schedule().estimates();
    const auto orig_it = orig_env.find(fn.name());
    if (estimates_ptr->empty() && orig_it != orig_env.end()) {
        estimates_ptr = &orig_it->second.schedule().estimates();
    }
    if (!estimates_ptr->empty()) {
        oss << "  func_estimates(" << estimates_ptr->size() << "):\n";
        for (const Bound &b : *estimates_ptr) {
            oss << "    var=" << b.var << ";min=";
            append_expr(oss, b.min);
            oss << ";ext=";
            append_expr(oss, b.extent);
            oss << "\n";
        }
    }

    if (options.schedule_mode != ScheduleMode::Full && orig_it != orig_env.end()) {
        append_partial_schedule_fingerprint(oss, orig_it->second);
    }
}

// Appends the inferred pipeline arguments with their argument estimates.
void append_inferred_args(std::ostringstream &oss, const std::vector<Argument> &inferred_args) {
    oss << "inferred_args(" << inferred_args.size() << "):\n";
    for (const Argument &arg : inferred_args) {
        oss << "  arg=" << arg.name
            << ";kind=" << static_cast<int>(arg.kind)
            << ";dims=" << static_cast<int>(arg.dimensions)
            << ";type=" << arg.type;
        if (arg.is_scalar()) {
            if (!arg.type.is_handle()) {
                oss << ";def=";
                append_expr(oss, arg.argument_estimates.scalar_def);
            }
            oss << ";min=";
            append_expr(oss, arg.argument_estimates.scalar_min);
            oss << ";max=";
            append_expr(oss, arg.argument_estimates.scalar_max);
            oss << ";est=";
            append_expr(oss, arg.argument_estimates.scalar_estimate);
        } else {
            oss << ";buf_ests(" << arg.argument_estimates.buffer_estimates.size() << ")=";
            for (const Range &r : arg.argument_estimates.buffer_estimates) {
                oss << "[";
                append_expr(oss, r.min);
                oss << ",";
                append_expr(oss, r.extent);
                oss << "]";
            }
        }
        oss << "\n";
    }
}

// Appends metadata of every referenced Parameter except output buffers; returns the names of the
// buffers bound to those Parameters.
std::set<std::string> append_parameters(std::ostringstream &oss,
                                        const ParameterAndBufferCollector &collector,
                                        const std::set<std::string> &output_buffer_names) {
    std::set<std::string> param_bound_buffer_names;
    oss << "parameters(" << collector.params.size() << "):\n";
    for (const auto &[pname, param] : collector.params) {
        if (output_buffer_names.count(pname) > 0) {
            continue;
        }
        if (param.is_buffer() && param.buffer().defined()) {
            param_bound_buffer_names.insert(param.buffer().name());
        }
        oss << "  ";
        append_parameter_metadata(oss, param);
    }
    return param_bound_buffer_names;
}

// Appends the shape of each Buffer embedded in the IR (and a content digest for small host
// buffers), skipping output buffers and buffers bound to Parameters.
void append_embedded_buffers(std::ostringstream &oss,
                             const ParameterAndBufferCollector &collector,
                             const std::set<std::string> &output_buffer_names,
                             const std::set<std::string> &param_bound_buffer_names) {
    oss << "embedded_buffers:\n";
    for (const auto &[bname, buf] : collector.buffers) {
        if (output_buffer_names.count(bname) > 0 ||
            param_bound_buffer_names.count(bname) > 0) {
            continue;
        }
        oss << "  buf=" << bname << ";type=" << buf.type() << ";dims=" << buf.dimensions();
        for (int d = 0; d < buf.dimensions(); ++d) {
            oss << "[" << buf.dim(d).min() << ","
                << buf.dim(d).extent() << ","
                << buf.dim(d).stride() << "]";
        }
        if (!buf.device_dirty() && buf.data() != nullptr &&
            buf.size_in_bytes() > 0 && buf.size_in_bytes() <= kMaxHashedEmbeddedBufferBytes) {
            Buffer<> compact = buf.copy();
            oss << ";sha256=" << sha256_hex(compact.data(), compact.size_in_bytes());
        } else {
            oss << ";bytes=" << buf.size_in_bytes();
        }
        oss << "\n";
    }
}

// Rewrites Function, Parameter, Buffer, and Halide `unique_name` counters (`f0`, `_0`, `foo$0`)
// to deterministic structural ordinals (`F#i`, `P#i`, `B#i`, `U#i`).
std::string canonicalize_fingerprint_symbols(const std::string &raw,
                                             const std::vector<std::string> &topo,
                                             const ParameterAndBufferCollector &collector) {
    std::map<std::string, std::string> sym_remap;
    for (size_t idx = 0; idx < topo.size(); ++idx) {
        sym_remap.emplace(topo[idx], "F#" + std::to_string(idx));
    }
    for (size_t idx = 0; idx < collector.params.size(); ++idx) {
        sym_remap.emplace(collector.params[idx].first, "P#" + std::to_string(idx));
    }
    for (size_t idx = 0; idx < collector.buffers.size(); ++idx) {
        sym_remap.emplace(collector.buffers[idx].first, "B#" + std::to_string(idx));
    }

    auto is_halide_ident_start = [](char ch) {
        const auto c = static_cast<unsigned char>(ch);
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || ch == '_';
    };
    auto is_halide_ident_cont = [](char ch) {
        const auto c = static_cast<unsigned char>(ch);
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || ch == '_' || ch == '$';
    };
    auto is_all_digits = [](std::string_view sv) {
        if (sv.empty()) {
            return false;
        }
        for (char c : sv) {
            if (c < '0' || c > '9') {
                return false;
            }
        }
        return true;
    };
    auto is_anon_unique_name = [&](const std::string &tok) {
        const size_t dollar = tok.rfind('$');
        if (dollar != std::string::npos && dollar > 0 &&
            is_all_digits(std::string_view(tok).substr(dollar + 1))) {
            return true;
        }
        return tok.size() >= 2 &&
               (tok[0] == '_' || tok[0] == 'f' || tok[0] == 'v' || tok[0] == 'r' || tok[0] == 'b') &&
               is_all_digits(std::string_view(tok).substr(1));
    };

    std::string canonical;
    canonical.reserve(raw.size());
    std::map<std::string, size_t> anon_ordinals;

    size_t i = 0;
    while (i < raw.size()) {
        if (!is_halide_ident_start(raw[i])) {
            canonical.push_back(raw[i]);
            ++i;
            continue;
        }
        const size_t start = i++;
        while (i < raw.size() && is_halide_ident_cont(raw[i])) {
            ++i;
        }
        const std::string tok = raw.substr(start, i - start);
        if (const auto sit = sym_remap.find(tok); sit != sym_remap.end()) {
            canonical += sit->second;
        } else if (is_anon_unique_name(tok)) {
            const auto [ait, _] = anon_ordinals.emplace(tok, anon_ordinals.size());
            canonical += "U#" + std::to_string(ait->second);
        } else {
            canonical += tok;
        }
    }
    return canonical;
}

}  // namespace

std::string compute_cache_key(const Pipeline &pipeline,
                              const Target &target,
                              const HardwareProfile &hw,
                              const Options &options) {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss.precision(17);

    append_cache_environment_header(oss, target, hw, options);
    if (!pipeline.defined()) {
        oss << "pipeline=<undefined>\n";
        return sha256_hex(oss.str());
    }

    std::vector<Function> orig_output_funcs;
    for (const Func &f : pipeline.outputs()) {
        orig_output_funcs.push_back(f.function());
    }
    const std::map<std::string, Function> orig_env = build_environment(orig_output_funcs);

    Pipeline unscheduled = clone_unscheduled_pipeline(pipeline);

    std::vector<Function> output_funcs;
    for (const Func &f : unscheduled.outputs()) {
        output_funcs.push_back(f.function());
    }
    const std::map<std::string, Function> env = build_environment(output_funcs);
    const std::vector<std::string> topo = topological_order(output_funcs, env);

    oss << "outputs(" << output_funcs.size() << "):";
    for (const Function &f : output_funcs) {
        oss << " " << f.name();
    }
    oss << "\n";

    const std::vector<Stmt> reqs = unscheduled.requirements();
    oss << "requirements(" << reqs.size() << "):\n";
    for (const Stmt &req : reqs) {
        oss << "  ";
        append_stmt(oss, req);
        oss << "\n";
    }

    ParameterAndBufferCollector collector;
    for (const Function &f : output_funcs) {
        collector.visit_function(f);
    }
    for (const Stmt &req : reqs) {
        collector.visit_stmt(req);
    }

    std::set<std::string> output_buffer_names;
    oss << "functions(" << topo.size() << "):\n";
    for (const std::string &fname : topo) {
        append_function_fingerprint(oss, env.at(fname), orig_env, options, output_buffer_names);
    }

    append_inferred_args(oss, unscheduled.infer_arguments());
    const std::set<std::string> param_bound_buffer_names =
        append_parameters(oss, collector, output_buffer_names);
    append_embedded_buffers(oss, collector, output_buffer_names, param_bound_buffer_names);

    return sha256_hex(canonicalize_fingerprint_symbols(oss.str(), topo, collector));
}

bool try_load_cached_schedule(const std::string &cache_dir,
                              const std::string &cache_key,
                              ScheduleTree *out_tree,
                              std::string *out_schedule_source) {
    if (cache_dir.empty() || !is_valid_cache_key(cache_key)) {
        return false;
    }

    const fs::path entry_path = fs::path(cache_dir) / (cache_key + ".pgas");
    std::ifstream in(entry_path, std::ios::in | std::ios::binary | std::ios::ate);
    if (!in.is_open()) {
        return false;
    }
    auto reject = [&](const char *what, const char *detail = "") {
        aslog(1) << "ProfileGuided: " << what << " '" << entry_path.string() << "'" << detail << "\n";
        return false;
    };

    const std::streamoff end_pos = in.tellg();
    constexpr size_t kFooterLen = 7u + 64u + 1u;  // "SHA256 " + <64-hex> + "\n"
    if (end_pos <= static_cast<std::streamoff>(kFooterLen) ||
        static_cast<uint64_t>(end_pos) > kMaxCacheEntryBytes) {
        return reject("ignoring invalid-size cache entry");
    }

    const size_t total_len = static_cast<size_t>(end_pos);
    std::string content(total_len, '\0');
    in.seekg(0, std::ios::beg);
    if (!in.read(&content[0], end_pos) ||
        static_cast<size_t>(in.gcount()) != total_len) {
        return reject("failed reading cache entry");
    }

    const size_t payload_len = total_len - kFooterLen;
    if (content.back() != '\n' || content.compare(payload_len, 7u, "SHA256 ") != 0) {
        return reject("ignoring malformed cache entry");
    }

    const std::string_view expected_sha(content.data() + payload_len + 7u, 64u);
    const std::string actual_sha = sha256_hex(content.data(), payload_len);
    if (actual_sha != expected_sha) {
        return reject("ignoring corrupted cache entry", " (SHA-256 mismatch)");
    }

    const std::string_view payload(content.data(), payload_len);
    size_t pos = 0;

    std::string_view magic_line;
    if (!read_header_line(payload, pos, &magic_line) || magic_line != kCacheEntryMagic) {
        return reject("ignoring incompatible cache entry");
    }

    std::string_view key_line;
    if (!read_header_line(payload, pos, &key_line) ||
        key_line.size() != 4u + cache_key.size() ||
        key_line.substr(0, 4u) != "KEY " ||
        key_line.substr(4u) != cache_key) {
        return reject("ignoring mismatched key in cache entry");
    }

    std::string tree_text;
    if (!parse_sized_block(payload, pos, "TREE ", &tree_text)) {
        return reject("ignoring malformed TREE block in cache entry");
    }

    std::string source_text;
    if (!parse_sized_block(payload, pos, "SOURCE ", &source_text) || pos != payload.size()) {
        return reject("ignoring malformed SOURCE block in cache entry");
    }

    ScheduleTree parsed_tree = ScheduleTree::parse_json(tree_text);
    if (out_tree != nullptr) {
        *out_tree = std::move(parsed_tree);
    }
    if (out_schedule_source != nullptr) {
        *out_schedule_source = std::move(source_text);
    }
    return true;
}

void store_cached_schedule(const std::string &cache_dir,
                           const std::string &cache_key,
                           const ScheduleTree &tree,
                           const std::string &schedule_source) {
    if (cache_dir.empty()) {
        return;
    }
    if (!is_valid_cache_key(cache_key)) {
        aslog(1) << "ProfileGuided: refusing to store invalid cache key\n";
        return;
    }

    const fs::path dir_path(cache_dir);
    std::error_code create_ec;
    fs::create_directories(dir_path, create_ec);
    std::error_code dir_ec;
    if (!fs::is_directory(dir_path, dir_ec) || dir_ec) {
        aslog(1) << "ProfileGuided: unable to create cache directory '"
                 << cache_dir << "': " << create_ec.message() << "\n";
        return;
    }

    const std::string tree_text = tree.to_json();

    std::string payload;
    payload.reserve(tree_text.size() + schedule_source.size() + cache_key.size() + 128u);
    payload += kCacheEntryMagic;
    payload += '\n';
    payload += "KEY ";
    payload += cache_key;
    payload += '\n';
    payload += "TREE ";
    payload += std::to_string(tree_text.size());
    payload += '\n';
    payload.append(tree_text.data(), tree_text.size());
    payload += '\n';
    payload += "SOURCE ";
    payload += std::to_string(schedule_source.size());
    payload += '\n';
    payload.append(schedule_source.data(), schedule_source.size());
    payload += '\n';

    const std::string checksum = sha256_hex(payload);

    const fs::path final_path = dir_path / (cache_key + ".pgas");
    const fs::path temp_path = dir_path / (cache_key + ".pgas.tmp." + make_temp_suffix());

    {
        std::ofstream out(temp_path, std::ios::out | std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            aslog(1) << "ProfileGuided: unable to open temp cache file '"
                     << temp_path.string() << "' for writing\n";
            return;
        }
        out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        const std::string footer = "SHA256 " + checksum + "\n";
        out.write(footer.data(), static_cast<std::streamsize>(footer.size()));
        out.flush();
        if (!out.good()) {
            out.close();
            std::error_code rm_ec;
            fs::remove(temp_path, rm_ec);
            aslog(1) << "ProfileGuided: failed writing temp cache file '"
                     << temp_path.string() << "'\n";
            return;
        }
    }

    std::error_code rename_ec;
    fs::rename(temp_path, final_path, rename_ec);
    if (rename_ec) {
        std::error_code copy_ec;
        fs::copy_file(temp_path, final_path, fs::copy_options::overwrite_existing, copy_ec);
        std::error_code rm_ec;
        fs::remove(temp_path, rm_ec);
        if (copy_ec) {
            aslog(1) << "ProfileGuided: failed committing cache entry '"
                     << final_path.string() << "': " << copy_ec.message() << "\n";
        }
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
