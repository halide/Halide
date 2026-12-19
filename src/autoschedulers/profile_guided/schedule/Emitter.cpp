#include "schedule/Emitter.h"

#include "runner/Bindings.h"
#include "schedule/Directives.h"
#include "schedule/Guards.h"
#include "schedule/Schedule.h"
#include "schedule/Staging.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

bool is_cpp_reserved(const std::string &ident) {
    static const std::unordered_set<std::string> kReserved = {
        // Parameters and `using` declarations injected by Module::emit_schedule_file
        "pipeline", "target", "Func", "MemoryType", "RVar", "TailStrategy", "Var",
        "Halide", "std", "Stage", "LoopAlignStrategy", "VarOrRVar",
        "DeviceAPI", "PrefetchBoundStrategy", "Partition",
        // Block-local helper identifiers used by emitted blocks
        "pg_va", "pg_rva", "pg_swa", "pg_vw", "pg_vgr", "pg_sw", "pg_peer_vw", "pg_spec_st",
        "pg_guard_cond", "pg_add_cond", "pg_out_fns", "pg_of", "pg_inf_args", "pg_pmap",
        "pg_ia", "pg_it", "pg_p", "pg_obufs", "pg_of_bufs", "pg_v", "pg_r", "pg_mv", "pg_ev", "pg_sv",
        // C++ keywords and alternative operator tokens
        "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand", "bitor",
        "bool", "break", "case", "catch", "char", "char8_t", "char16_t", "char32_t",
        "class", "compl", "concept", "const", "consteval", "constexpr", "constinit",
        "const_cast", "continue", "co_await", "co_return", "co_yield", "decltype",
        "default", "delete", "do", "double", "dynamic_cast", "else", "enum",
        "explicit", "export", "extern", "false", "final", "float", "for", "friend",
        "goto", "if", "inline", "int", "long", "mutable", "namespace", "new",
        "noexcept", "not", "not_eq", "nullptr", "operator", "or", "or_eq",
        "override", "private", "protected", "public", "register", "reinterpret_cast",
        "requires", "return", "short", "signed", "sizeof", "static", "static_assert",
        "static_cast", "struct", "switch", "template", "this", "thread_local",
        "throw", "true", "try", "typedef", "typeid", "typename", "union",
        "unsigned", "using", "virtual", "void", "volatile", "wchar_t", "while",
        "xor", "xor_eq"};
    return kReserved.count(ident) > 0;
}

std::string sanitize_base_identifier(const std::string &raw, const char *fallback_prefix) {
    std::string out;
    out.reserve(raw.size() + 4);
    for (char ch : raw) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (std::isalnum(c) || ch == '_') {
            out.push_back(ch);
        } else {
            out.push_back('_');
        }
    }
    if (out.empty()) {
        out = fallback_prefix;
    } else if (std::isdigit(static_cast<unsigned char>(out[0]))) {
        out = std::string(fallback_prefix) + "_" + out;
    }
    // Avoid C++ reserved identifiers starting with `__` or `_` + uppercase.
    if (out.size() >= 2 && out[0] == '_' &&
        (out[1] == '_' || std::isupper(static_cast<unsigned char>(out[1])))) {
        out = std::string(fallback_prefix) + out;
    }
    if (is_cpp_reserved(out)) {
        out += "_";
    }
    return out;
}

std::string allocate_unique_identifier(const std::string &raw,
                                       const char *fallback_prefix,
                                       std::set<std::string> &used) {
    const std::string base = sanitize_base_identifier(raw, fallback_prefix);
    std::string cand = base;
    int suffix = 1;
    while (used.count(cand) > 0 || is_cpp_reserved(cand)) {
        cand = base + "_" + std::to_string(suffix++);
    }
    used.insert(cand);
    return cand;
}

std::string escape_cpp_string(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        switch (ch) {
        case '\\':
            out += "\\\\";
            break;
        case '"':
            out += "\\\"";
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
            out.push_back(ch);
            break;
        }
    }
    return out;
}

// Saves and restores output `Parameter` buffer constraints across a scratch `apply_to_pipeline`
// run (`Function::deep_copy` shares `output_buffers`, which `Func::bound_extent` mutates).
class ScopedOutputBufferConstraints {
public:
    explicit ScopedOutputBufferConstraints(const FuncGraphInfo &dag) {
        for (const FuncNode &node : dag.nodes) {
            if (!node.func.get_contents().defined()) {
                continue;
            }
            for (const Parameter &p : node.func.output_buffers()) {
                if (!p.defined() || !p.is_buffer()) {
                    continue;
                }
                SavedBuf sb;
                sb.param = p;
                sb.host_align = p.host_alignment();
                sb.dev_align = p.device_alignment();
                const int dims = p.dimensions();
                sb.mins.resize(dims);
                sb.extents.resize(dims);
                sb.strides.resize(dims);
                sb.min_ests.resize(dims);
                sb.ext_ests.resize(dims);
                for (int d = 0; d < dims; ++d) {
                    sb.mins[d] = p.min_constraint(d);
                    sb.extents[d] = p.extent_constraint(d);
                    sb.strides[d] = p.stride_constraint(d);
                    sb.min_ests[d] = p.min_constraint_estimate(d);
                    sb.ext_ests[d] = p.extent_constraint_estimate(d);
                }
                saved_.push_back(std::move(sb));
            }
        }
    }

    ~ScopedOutputBufferConstraints() {
        for (SavedBuf &sb : saved_) {
            sb.param.set_host_alignment(sb.host_align);
            sb.param.set_device_alignment(sb.dev_align);
            for (size_t d = 0; d < sb.mins.size(); ++d) {
                const int dim = static_cast<int>(d);
                sb.param.set_min_constraint(dim, sb.mins[d]);
                sb.param.set_extent_constraint(dim, sb.extents[d]);
                sb.param.set_stride_constraint(dim, sb.strides[d]);
                sb.param.set_min_constraint_estimate(dim, sb.min_ests[d]);
                sb.param.set_extent_constraint_estimate(dim, sb.ext_ests[d]);
            }
        }
    }

private:
    struct SavedBuf {
        Parameter param;
        int host_align = 0;
        int dev_align = 0;
        std::vector<Expr> mins;
        std::vector<Expr> extents;
        std::vector<Expr> strides;
        std::vector<Expr> min_ests;
        std::vector<Expr> ext_ests;
    };
    std::vector<SavedBuf> saved_;
};

// Builds an unscheduled deep-copied throwaway `Pipeline` from `dag` so `apply_to_pipeline` can
// record its exact `ScheduleExecutionLog` without mutating `dag.nodes[i].func`.
Pipeline build_scratch_pipeline(const FuncGraphInfo &dag) {
    std::vector<Func> out_funcs;
    for (const FuncNode &node : dag.nodes) {
        if (node.is_output && node.func.get_contents().defined()) {
            out_funcs.emplace_back(node.func);
        }
    }
    if (out_funcs.empty()) {
        return Pipeline();
    }
    return clone_unscheduled_pipeline(Pipeline(out_funcs));
}

const FuncNode *lookup_func_graph_node(const FuncGraphInfo &dag, const FuncScheduleSpec &spec) {
    if (!spec.func_name.empty()) {
        if (const FuncNode *n = dag.find_node(spec.func_name)) {
            return n;
        }
    }
    if (spec.func_index >= 0 && static_cast<size_t>(spec.func_index) < dag.nodes.size()) {
        const FuncNode &cand = dag.nodes[static_cast<size_t>(spec.func_index)];
        if (spec.func_name.empty() || cand.name == spec.func_name || cand.topo_index == spec.func_index) {
            return &cand;
        }
    }
    return nullptr;
}

struct VarDeclInfo {
    std::string cname;
    std::string raw_name;
    bool is_rvar = false;
};

struct VarSymbolTable {
    std::set<std::string> *used_identifiers = nullptr;
    std::map<std::pair<std::string, bool>, std::string> var_cnames;
    std::vector<VarDeclInfo> ordered_decls;

    std::string ref(const std::string &raw_name, bool is_rvar) {
        if (raw_name == "__outermost" || raw_name == Var::outermost().name()) {
            return "Var::outermost()";
        }
        const auto key = std::make_pair(raw_name, is_rvar);
        if (auto it = var_cnames.find(key); it != var_cnames.end()) {
            return it->second;
        }
        const std::string cname = allocate_unique_identifier(
            raw_name, is_rvar ? "rv" : "v", *used_identifiers);
        var_cnames.emplace(key, cname);
        ordered_decls.push_back(VarDeclInfo{cname, raw_name, is_rvar});
        return cname;
    }
};

// Formats multi-line summary comments as `//`-prefixed C++ header lines.
void emit_summary_header(std::ostringstream &out, const std::string &summary_comment) {
    if (summary_comment.empty()) {
        return;
    }
    std::istringstream css(summary_comment);
    std::string line;
    while (std::getline(css, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.rfind("//", 0) == 0) {
            out << line << "\n";
        } else if (line.empty()) {
            out << "//\n";
        } else {
            out << "// " << line << "\n";
        }
    }
}

// Writes `reason` as a `//` comment headed by `cname`, wrapped at 100 columns; returns whether
// anything was written.
bool emit_reason_comment(const std::string &cname, const std::string &reason, std::ostringstream &out) {
    if (reason.empty()) {
        return false;
    }
    constexpr size_t kWidth = 100;
    std::istringstream words(cname + ": " + reason);
    std::string word;
    std::string line = "//";
    while (words >> word) {
        if (line.size() + 1 + word.size() > kWidth && line.size() > 4) {
            out << line << "\n";
            line = "//  ";
        }
        line += " " + word;
    }
    out << line << "\n";
    return true;
}

// Emits `Var` and `RVar` C++ declarations in deterministic order (Vars first, RVars second).
void emit_var_and_rvar_declarations(std::ostringstream &out,
                                    const std::vector<VarDeclInfo> &ordered_decls,
                                    const std::map<std::string, std::string> &pure_var_accessors,
                                    const std::map<std::string, std::string> &rvar_accessors) {
    for (const auto &vd : ordered_decls) {
        if (vd.is_rvar) {
            continue;
        }
        if (auto acc_it = pure_var_accessors.find(vd.raw_name); acc_it != pure_var_accessors.end()) {
            out << "Var " << vd.cname << "(" << acc_it->second << ");\n";
        } else {
            out << "Var " << vd.cname << "(\"" << escape_cpp_string(vd.raw_name) << "\");\n";
        }
    }
    for (const auto &vd : ordered_decls) {
        if (!vd.is_rvar) {
            continue;
        }
        if (auto acc_it = rvar_accessors.find(vd.raw_name); acc_it != rvar_accessors.end()) {
            out << "RVar " << vd.cname << "(" << acc_it->second << ");\n";
        } else {
            out << "RVar " << vd.cname << "(\"" << escape_cpp_string(vd.raw_name) << "\");\n";
        }
    }
}

// Formats a runtime symbolic split factor expression matching `build_symbolic_split_factor_expr`.
std::string format_symbolic_split_expr(const LoggedSymbolicSplit &ss,
                                       int factor,
                                       const std::string &fc) {
    const std::string obuf = fc + ".output_buffers()[0]";
    const std::string raw_ext = obuf + ".dim(" + std::to_string(ss.dim_index) + ").extent()";
    const std::string dim_ext =
        (ss.cum_div > 1) ?
            ("::Halide::max((" + raw_ext + " + " + std::to_string(ss.cum_div - 1) + ") / " +
             std::to_string(ss.cum_div) + ", 1)") :
            ("::Halide::max(" + raw_ext + ", 1)");

    switch (ss.kind) {
    case SymbolicSplitKind::Constant:
        return std::to_string(factor);
    case SymbolicSplitKind::WorkGatedParallel: {
        std::string work = "::Halide::cast<int64_t>(" + obuf + ".dim(0).extent())";
        for (int d = 1; d < ss.num_output_dims; ++d) {
            work += " * ::Halide::cast<int64_t>(" + obuf + ".dim(" + std::to_string(d) + ").extent())";
        }
        return "::Halide::select((" + work + ") >= ::Halide::Expr(int64_t{" +
               std::to_string(ss.min_work_units) + "}), " + std::to_string(factor) + ", " +
               dim_ext + ")";
    }
    case SymbolicSplitKind::WaveBalanced: {
        const int64_t eff_min = (std::max<int64_t>)(ss.target_tasks, ss.min_work_units);
        const std::string tasks_s = std::to_string(ss.target_tasks);
        return "::Halide::select((::Halide::cast<int64_t>(" + dim_ext +
               ") >= ::Halide::Expr(int64_t{" + std::to_string(eff_min) + "})) && ((" + dim_ext +
               " / " + tasks_s + ") * " +
               tasks_s + " == " + dim_ext + "), " + dim_ext + " / " + tasks_s + ", " +
               std::to_string(factor) + ")";
    }
    }
    return std::to_string(factor);
}

std::string format_dim_guard_cond(GuardKind kind,
                                  const std::string &d_min,
                                  const std::string &d_ext,
                                  const std::string &d_str,
                                  int64_t min_val,
                                  int64_t val,
                                  bool need_min_mod) {
    const int m = static_cast<int>(val);
    const std::string ms = std::to_string(m);
    switch (kind) {
    case GuardKind::DimEq:
        return "(" + d_min + " == " + std::to_string(static_cast<int>(min_val)) +
               ") && (" + d_ext + " == " + ms + ")";
    case GuardKind::DimAtLeast:
        return d_ext + " >= " + ms;
    case GuardKind::DimModulus: {
        const std::string ext_c = "(" + d_ext + " >= " + ms + ") && ((" + d_ext + " / " + ms +
                                  ") * " + ms + " == " + d_ext + ")";
        if (need_min_mod) {
            return "((" + d_min + " / " + ms + ") * " + ms + " == " + d_min + ") && (" + ext_c + ")";
        }
        return ext_c;
    }
    case GuardKind::StrideEq:
        return d_str + " == " + ms;
    case GuardKind::ScalarEq:
    case GuardKind::ScalarLe:
        break;
    }
    return {};
}

// Emits C++ statements evaluating `atoms` into `pg_guard_cond` inside an open `{ ... }` scope.
void emit_guard_atoms_setup_cpp(const std::vector<GuardAtom> &atoms,
                                const std::string &fc,
                                bool has_override,
                                const std::string &indent,
                                std::ostringstream &out) {
    out << indent << "::Halide::Expr pg_guard_cond;\n"
        << indent << "auto pg_add_cond = [&](const ::Halide::Expr &pg_c) {\n"
        << indent << "    if (pg_c.defined()) {\n"
        << indent << "        pg_guard_cond = pg_guard_cond.defined() ? (pg_guard_cond && pg_c) : pg_c;\n"
        << indent << "    }\n"
        << indent << "};\n";

    const bool any_param = std::any_of(atoms.begin(), atoms.end(),
                                       [](const GuardAtom &a) { return !a.param_name.empty(); });
    const bool any_out = std::any_of(atoms.begin(), atoms.end(),
                                     [](const GuardAtom &a) { return a.param_name.empty(); });
    const bool any_out_stride = std::any_of(atoms.begin(), atoms.end(), [](const GuardAtom &a) {
        return a.param_name.empty() && a.kind == GuardKind::StrideEq;
    });

    if (any_param) {
        out << indent << "std::vector<::Halide::Internal::Function> pg_out_fns;\n"
            << indent << "for (const ::Halide::Func &pg_of : pipeline.outputs()) { pg_out_fns.push_back(pg_of.function()); }\n"
            << indent << "const auto pg_inf_args = ::Halide::Internal::infer_arguments(::Halide::Internal::Stmt(), pg_out_fns);\n"
            << indent << "std::map<std::string, ::Halide::Internal::Parameter> pg_pmap;\n"
            << indent << "for (const auto &pg_ia : pg_inf_args) { if (pg_ia.param.defined()) { pg_pmap.emplace(pg_ia.arg.name, pg_ia.param); } }\n";
    }
    if (any_out) {
        out << indent << "const auto pg_obufs = " << fc << ".output_buffers();\n";
    }
    if (any_out_stride) {
        out << indent << "const auto pg_of_bufs = " << fc << ".function().output_buffers();\n";
    }

    auto param_var_cpp = [](const char *field, const std::string &ds) {
        return "::Halide::Internal::Variable::make(::Halide::Int(32), pg_p.name() + \"." +
               std::string(field) + "." + ds + "\", pg_p)";
    };

    for (const GuardAtom &atom : atoms) {
        const std::string ds = std::to_string(atom.dim_index);
        if (!atom.param_name.empty()) {
            out << indent << "if (auto pg_it = pg_pmap.find(\"" << escape_cpp_string(atom.param_name)
                << "\"); pg_it != pg_pmap.end()) {\n"
                << indent << "    const auto &pg_p = pg_it->second;\n";
            if (atom.kind == GuardKind::ScalarEq || atom.kind == GuardKind::ScalarLe) {
                const char *cmp = (atom.kind == GuardKind::ScalarEq) ? " == " : " <= ";
                out << indent << "    if (!pg_p.is_buffer() && (pg_p.type().is_int() || pg_p.type().is_uint())) {\n"
                    << indent << "        ::Halide::Expr pg_v = ::Halide::Internal::Variable::make(pg_p.type(), pg_p.name(), pg_p);\n"
                    << indent << "        ::Halide::Expr pg_r = pg_p.type().is_uint() ? ::Halide::Expr(::Halide::Internal::UIntImm::make(pg_p.type(), static_cast<uint64_t>(" << atom.value << "))) : ::Halide::Expr(::Halide::Internal::IntImm::make(pg_p.type(), static_cast<int64_t>(" << atom.value << ")));\n"
                    << indent << "        pg_add_cond(pg_v" << cmp << "pg_r);\n"
                    << indent << "    }\n";
            } else {
                std::string extra_chk;
                if (!has_override) {
                    if (atom.kind == GuardKind::DimEq) {
                        extra_chk = " && !pg_p.min_constraint(" + ds + ").defined() && !pg_p.extent_constraint(" + ds + ").defined()";
                    } else if (atom.kind == GuardKind::StrideEq) {
                        extra_chk = " && !pg_p.stride_constraint(" + ds + ").defined()";
                    } else {
                        extra_chk = " && !pg_p.extent_constraint(" + ds + ").defined()";
                    }
                }
                const std::string cond_s = format_dim_guard_cond(
                    atom.kind, param_var_cpp("min", ds), param_var_cpp("extent", ds),
                    param_var_cpp("stride", ds), atom.min_val, atom.value, atom.check_min_modulus);
                out << indent << "    if (pg_p.is_buffer() && " << ds << " < pg_p.dimensions()" << extra_chk << ") {\n"
                    << indent << "        pg_add_cond(" << cond_s << ");\n"
                    << indent << "    }\n";
            }
            out << indent << "}\n";
            continue;
        }

        if (atom.kind == GuardKind::ScalarEq || atom.kind == GuardKind::ScalarLe) {
            continue;
        }
        if (atom.kind == GuardKind::StrideEq) {
            out << indent << "if (!pg_of_bufs.empty() && " << ds << " < pg_of_bufs[0].dimensions()) {\n"
                << indent << "    pg_add_cond(::Halide::Internal::Variable::make(::Halide::Int(32), pg_of_bufs[0].name() + \".stride." << ds << "\", pg_of_bufs[0]) == " << static_cast<int>(atom.value) << ");\n"
                << indent << "}\n";
        } else {
            const std::string cond_s = format_dim_guard_cond(
                atom.kind, "pg_obufs[0].dim(" + ds + ").min()",
                "pg_obufs[0].dim(" + ds + ").extent()", "", atom.min_val, atom.value,
                atom.check_min_modulus || (atom.min_val != 0));
            out << indent << "if (!pg_obufs.empty() && " << ds << " < pg_obufs[0].dimensions()) {\n"
                << indent << "    pg_add_cond(" << cond_s << ");\n"
                << indent << "}\n";
        }
    }
}

struct LogFormatter {
    const ScheduleExecutionLog &log;
    std::set<std::string> used_identifiers;
    std::vector<std::string> handle_cnames;
    std::vector<std::string> handle_args_cnames;
    VarSymbolTable vars;

    explicit LogFormatter(const ScheduleExecutionLog &log)
        : log(log),
          handle_cnames(log.handles.size()),
          handle_args_cnames(log.handles.size()) {
        vars.used_identifiers = &used_identifiers;
    }

    std::string stage_target_expr(int handle_id, int stage_index) const {
        if (handle_id < 0 || static_cast<size_t>(handle_id) >= handle_cnames.size()) {
            return {};
        }
        const std::string &hc = handle_cnames[static_cast<size_t>(handle_id)];
        if (hc.empty()) {
            return {};
        }
        if (stage_index >= 1 &&
            log.handles[static_cast<size_t>(handle_id)].kind != LoggedHandleKind::SpecializeStage) {
            return hc + ".update(" + std::to_string(stage_index - 1) + ")";
        }
        return hc;
    }

    std::string format_var(const LoggedVarRef &v) {
        if (v.wrapper_handle >= 0 &&
            static_cast<size_t>(v.wrapper_handle) < log.handles.size()) {
            if (v.stage_index >= 0) {
                const std::string stg_e = stage_target_expr(v.wrapper_handle, v.stage_index);
                const std::string dim_v =
                    stg_e + ".get_schedule().dims()[" + std::to_string(v.arg_index) + "].var";
                return v.is_rvar ? ("RVar(" + dim_v + ")") : ("Var(" + dim_v + ")");
            }
            const std::string &arr = handle_args_cnames[static_cast<size_t>(v.wrapper_handle)];
            if (!arr.empty()) {
                return arr + "[" + std::to_string(v.arg_index) + "]";
            }
            return handle_cnames[static_cast<size_t>(v.wrapper_handle)] +
                   ".args()[" + std::to_string(v.arg_index) + "]";
        }
        return vars.ref(v.name, v.is_rvar);
    }

    std::string format_chain_call(const RecordedScheduleOp &op) {
        switch (op.kind) {
        case ScheduleOpKind::BeginBlock:
        case ScheduleOpKind::EndBlock:
        case ScheduleOpKind::DeclareCloneIn:
        case ScheduleOpKind::DeclareInWrapper:
        case ScheduleOpKind::DeclareRFactor:
        case ScheduleOpKind::Specialize:
        case ScheduleOpKind::ComputeInline:
        case ScheduleOpKind::Unscheduled:
            return {};

        case ScheduleOpKind::StoreIn:
            return ".store_in(" + memory_type_cpp(op.mem_type) + ")";

        case ScheduleOpKind::ReorderStorage: {
            std::ostringstream s;
            s << ".reorder_storage(";
            for (size_t i = 0; i < op.vars.size(); ++i) {
                if (i > 0) s << ", ";
                s << format_var(op.vars[i]);
            }
            s << ")";
            return s.str();
        }

        case ScheduleOpKind::SplitStorage: {
            const std::string v0 = format_var(op.vars[0]);
            const std::string v1 = format_var(op.vars[1]);
            const std::string v2 = format_var(op.vars[2]);
            return ".split_storage(" + v0 + ", " + v1 + ", " + v2 + ", " +
                   std::to_string(op.int_val) + ")";
        }

        case ScheduleOpKind::AlignStorage:
            return ".align_storage(" + format_var(op.vars[0]) + ", " + std::to_string(op.int_val) + ")";

        case ScheduleOpKind::BoundExtent:
            return ".bound_extent(" + format_var(op.vars[0]) + ", " + std::to_string(op.int_val) + ")";

        case ScheduleOpKind::BoundStorage:
            return ".bound_storage(" + format_var(op.vars[0]) + ", " + std::to_string(op.int_val) + ")";

        case ScheduleOpKind::FoldStorage: {
            std::ostringstream s;
            s << ".fold_storage(" << format_var(op.vars[0]) << ", " << op.int_val;
            if (!op.bool_val) {
                s << ", false";
            }
            s << ")";
            return s.str();
        }

        case ScheduleOpKind::GPUMaxRegisters:
            return ".gpu_max_registers(::Halide::DeviceAPI::CUDA, " + std::to_string(op.int_val) + ")";

        case ScheduleOpKind::ComputeRoot:
            return ".compute_root()";

        case ScheduleOpKind::ComputeAt:
            return ".compute_at(" + handle_cnames[static_cast<size_t>(op.ref_handle)] + ", " +
                   format_var(op.vars[0]) + ")";

        case ScheduleOpKind::StoreAt:
            if (op.vars[0].name == "__root") {
                return ".store_root()";
            }
            return ".store_at(" + handle_cnames[static_cast<size_t>(op.ref_handle)] + ", " +
                   format_var(op.vars[0]) + ")";

        case ScheduleOpKind::HoistStorage:
            return ".hoist_storage(" + handle_cnames[static_cast<size_t>(op.ref_handle)] + ", " +
                   format_var(op.vars[0]) + ")";

        case ScheduleOpKind::Async:
            return ".async()";

        case ScheduleOpKind::Split: {
            std::string factor_cpp = std::to_string(op.int_val);
            if (op.symbolic_split.kind != SymbolicSplitKind::Constant &&
                op.symbolic_split.func_handle >= 0 &&
                static_cast<size_t>(op.symbolic_split.func_handle) < handle_cnames.size()) {
                factor_cpp = format_symbolic_split_expr(
                    op.symbolic_split, op.int_val,
                    handle_cnames[static_cast<size_t>(op.symbolic_split.func_handle)]);
            }
            const std::string v0 = format_var(op.vars[0]);
            const std::string v1 = format_var(op.vars[1]);
            const std::string v2 = format_var(op.vars[2]);
            return ".split(" + v0 + ", " + v1 + ", " + v2 + ", " + factor_cpp + ", " +
                   tail_strategy_cpp(op.tail) + ")";
        }

        case ScheduleOpKind::Fuse: {
            const std::string v0 = format_var(op.vars[0]);
            const std::string v1 = format_var(op.vars[1]);
            const std::string v2 = format_var(op.vars[2]);
            return ".fuse(" + v0 + ", " + v1 + ", " + v2 + ")";
        }

        case ScheduleOpKind::Reorder: {
            std::ostringstream s;
            s << ".reorder(";
            for (size_t i = 0; i < op.vars.size(); ++i) {
                if (i > 0) s << ", ";
                s << format_var(op.vars[i]);
            }
            s << ")";
            return s.str();
        }

        case ScheduleOpKind::LoopBind: {
            const std::string v = format_var(op.vars[0]);
            switch (op.annotation) {
            case LoopAnnotation::Serial:
                return {};
            case LoopAnnotation::Vectorize:
                return ".vectorize(" + v + ")";
            case LoopAnnotation::Parallel:
                return ".parallel(" + v + ")";
            case LoopAnnotation::Unroll:
                return ".unroll(" + v + ")";
            case LoopAnnotation::GPUBlock:
                return ".gpu_blocks(" + v + ")";
            case LoopAnnotation::GPUThread:
                return ".gpu_threads(" + v + ")";
            case LoopAnnotation::GPULane:
                return ".gpu_lanes(" + v + ")";
            }
            return {};
        }

        case ScheduleOpKind::VectorizeFactored:
            return ".vectorize(" + format_var(op.vars[0]) + ", " + std::to_string(op.int_val) +
                   ", " + tail_strategy_cpp(op.tail) + ")";

        case ScheduleOpKind::UnrollFactored:
            return ".unroll(" + format_var(op.vars[0]) + ", " + std::to_string(op.int_val) +
                   ", " + tail_strategy_cpp(op.tail) + ")";

        case ScheduleOpKind::PartitionLoop:
            return ".partition(" + format_var(op.vars[0]) + ", " + partition_cpp(op.partition) + ")";

        case ScheduleOpKind::NeverPartitionAll:
            return ".never_partition_all()";

        case ScheduleOpKind::AllowRaceConditions:
            return ".allow_race_conditions()";

        case ScheduleOpKind::Atomic:
            return ".atomic()";

        case ScheduleOpKind::SMEStreaming:
            if (op.vars.empty()) {
                return ".sme_streaming()";
            }
            return ".sme_streaming(" + format_var(op.vars[0]) + ")";

        case ScheduleOpKind::Prefetch: {
            const std::string v0 = format_var(op.vars[0]);
            const std::string v1 = format_var(op.vars[1]);
            return ".prefetch(" + handle_cnames[static_cast<size_t>(op.ref_handle)] + ", " +
                   v0 + ", " + v1 + ", " + std::to_string(op.int_val) +
                   ", ::Halide::PrefetchBoundStrategy::NonFaulting)";
        }

        case ScheduleOpKind::ComputeWith: {
            std::ostringstream s;
            s << ".compute_with(" << handle_cnames[static_cast<size_t>(op.ref_handle)] << ", "
              << format_var(op.vars[0]);
            if (op.loop_align != LoopAlignStrategy::Auto) {
                s << ", " << loop_align_cpp(op.loop_align);
            }
            s << ")";
            return s.str();
        }
        }
        return {};
    }

    void emit_op_slice(const std::vector<const RecordedScheduleOp *> &slice,
                       int base_depth,
                       std::ostringstream &out) {
        int depth = base_depth;
        std::vector<bool> guard_if_stack;
        std::string cur_target;
        std::vector<std::string> cur_chain;

        auto indent_str = [&](int d) { return std::string(4 * static_cast<size_t>(d), ' '); };

        auto flush_chain = [&]() {
            if (cur_chain.empty()) {
                return;
            }
            const std::string ind = indent_str(depth);
            out << ind << cur_target;
            for (const std::string &c : cur_chain) {
                out << "\n"
                    << ind << "    " << c;
            }
            out << ";\n";
            cur_target.clear();
            cur_chain.clear();
        };

        auto handle_args_used_in_block = [&](size_t start_pos, int h) -> bool {
            int rel_depth = 0;
            for (size_t k = start_pos; k < slice.size(); ++k) {
                const RecordedScheduleOp &kop = *slice[k];
                if (kop.kind == ScheduleOpKind::BeginBlock) {
                    ++rel_depth;
                } else if (kop.kind == ScheduleOpKind::EndBlock) {
                    if (rel_depth == 0) {
                        break;
                    }
                    --rel_depth;
                }
                for (const LoggedVarRef &vr : kop.vars) {
                    if (vr.wrapper_handle == h && vr.stage_index < 0) {
                        return true;
                    }
                }
            }
            return false;
        };

        for (size_t i = 0; i < slice.size(); ++i) {
            const RecordedScheduleOp &op = *slice[i];
            if (op.kind == ScheduleOpKind::ComputeInline) {
                continue;
            }

            const std::string call = format_chain_call(op);
            if (!call.empty()) {
                const std::string tgt = stage_target_expr(op.target_handle, op.stage_index);
                if (tgt.empty()) {
                    continue;
                }
                if (cur_target != tgt) {
                    flush_chain();
                    cur_target = tgt;
                }
                cur_chain.push_back(call);
                continue;
            }

            flush_chain();
            const std::string ind = indent_str(depth);

            switch (op.kind) {
            case ScheduleOpKind::BeginBlock:
                out << ind << "{\n";
                ++depth;
                guard_if_stack.push_back(false);
                break;

            case ScheduleOpKind::EndBlock:
                if (!guard_if_stack.empty() && guard_if_stack.back()) {
                    --depth;
                    out << indent_str(depth) << "}\n";
                }
                if (!guard_if_stack.empty()) {
                    guard_if_stack.pop_back();
                }
                --depth;
                out << indent_str(depth) << "}\n";
                break;

            case ScheduleOpKind::DeclareCloneIn: {
                const std::string &cl_c = handle_cnames[static_cast<size_t>(op.result_handle)];
                const std::string &src_c = handle_cnames[static_cast<size_t>(op.target_handle)];
                if (!log.handles[static_cast<size_t>(op.result_handle)].args_array_name.empty()) {
                    handle_args_cnames[static_cast<size_t>(op.result_handle)] =
                        log.handles[static_cast<size_t>(op.result_handle)].args_array_name;
                }
                out << ind << "Func " << cl_c << " = " << src_c << ".clone_in(";
                if (op.handle_list.size() == 1) {
                    out << handle_cnames[static_cast<size_t>(op.handle_list[0])];
                } else {
                    out << "{";
                    for (size_t k = 0; k < op.handle_list.size(); ++k) {
                        if (k > 0) out << ", ";
                        out << handle_cnames[static_cast<size_t>(op.handle_list[k])];
                    }
                    out << "}";
                }
                out << ");\n";
                break;
            }

            case ScheduleOpKind::DeclareInWrapper: {
                const LoggedHandle &lh = log.handles[static_cast<size_t>(op.result_handle)];
                const std::string &w_c =
                    handle_cnames[static_cast<size_t>(op.result_handle)].empty() ?
                        (handle_cnames[static_cast<size_t>(op.result_handle)] = lh.preferred_name) :
                        handle_cnames[static_cast<size_t>(op.result_handle)];
                const std::string &src_c = handle_cnames[static_cast<size_t>(op.target_handle)];
                out << ind << "Func " << w_c << " = " << src_c << ".in(";
                if (op.handle_list.size() == 1) {
                    out << handle_cnames[static_cast<size_t>(op.handle_list[0])];
                } else if (op.handle_list.size() >= 2) {
                    out << "{";
                    for (size_t k = 0; k < op.handle_list.size(); ++k) {
                        if (k > 0) out << ", ";
                        out << handle_cnames[static_cast<size_t>(op.handle_list[k])];
                    }
                    out << "}";
                }
                out << ");\n";
                if (!lh.args_array_name.empty() && handle_args_used_in_block(i + 1, op.result_handle)) {
                    handle_args_cnames[static_cast<size_t>(op.result_handle)] = lh.args_array_name;
                    out << ind << "const auto " << lh.args_array_name << " = " << w_c << ".args();\n";
                }
                break;
            }

            case ScheduleOpKind::DeclareRFactor: {
                const std::string &intm_c = handle_cnames[static_cast<size_t>(op.result_handle)];
                const std::string stg_e = stage_target_expr(op.target_handle, op.stage_index);
                out << ind << "Func " << intm_c << " = " << stg_e << ".rfactor("
                    << format_var(op.vars[0]) << ", " << format_var(op.vars[1]) << ");\n";
                break;
            }

            case ScheduleOpKind::Specialize: {
                const std::string &fc = handle_cnames[static_cast<size_t>(op.target_handle)];
                const std::string stg_e = stage_target_expr(op.target_handle, op.stage_index);
                if (op.result_handle >= 0) {
                    const LoggedHandle &lh = log.handles[static_cast<size_t>(op.result_handle)];
                    handle_cnames[static_cast<size_t>(op.result_handle)] = lh.preferred_name;
                    emit_guard_atoms_setup_cpp(op.guard_atoms, fc, /*has_override=*/true, ind, out);
                    out << ind << "if (pg_guard_cond.defined()) {\n"
                        << ind << "    ::Halide::Stage " << lh.preferred_name << " = " << stg_e
                        << ".specialize(pg_guard_cond);\n";
                    ++depth;
                    if (!guard_if_stack.empty()) {
                        guard_if_stack.back() = true;
                    }
                } else {
                    out << ind << "{\n";
                    emit_guard_atoms_setup_cpp(
                        op.guard_atoms, fc, /*has_override=*/false, ind + "    ", out);
                    out << ind << "    if (pg_guard_cond.defined()) {\n"
                        << ind << "        " << stg_e << ".specialize(pg_guard_cond);\n"
                        << ind << "    }\n"
                        << ind << "}\n";
                }
                break;
            }

            case ScheduleOpKind::Unscheduled: {
                const std::string stg_e = stage_target_expr(op.target_handle, op.stage_index);
                out << ind << stg_e << ".unscheduled();\n";
                break;
            }

            default:
                break;
            }

            if (op.kind == ScheduleOpKind::BeginBlock && i + 1 < slice.size()) {
                std::set<int> declared_clone_args;
                for (size_t k = i + 1; k < slice.size(); ++k) {
                    if (slice[k]->kind == ScheduleOpKind::EndBlock ||
                        slice[k]->kind == ScheduleOpKind::BeginBlock) {
                        break;
                    }
                    for (const LoggedVarRef &vr : slice[k]->vars) {
                        if (vr.wrapper_handle >= 0 && vr.stage_index < 0 &&
                            static_cast<size_t>(vr.wrapper_handle) < log.handles.size()) {
                            const LoggedHandle &lh = log.handles[static_cast<size_t>(vr.wrapper_handle)];
                            if (lh.kind == LoggedHandleKind::CloneFunc &&
                                !lh.args_array_name.empty() &&
                                declared_clone_args.insert(vr.wrapper_handle).second) {
                                handle_args_cnames[static_cast<size_t>(vr.wrapper_handle)] = lh.args_array_name;
                                out << indent_str(depth) << "const auto " << lh.args_array_name << " = "
                                    << handle_cnames[static_cast<size_t>(vr.wrapper_handle)] << ".args();\n";
                            }
                        }
                    }
                }
            }
        }
        flush_chain();
    }
};

std::vector<std::string> resolve_consumer_cnames(const StagingSpec &vn,
                                                 const std::string &self_name,
                                                 const std::map<std::string, size_t> &name_to_pos,
                                                 const std::vector<std::string> &func_cnames) {
    std::vector<std::string> cnames;
    for (const std::string &cn : vn.consumer_funcs) {
        if (cn == self_name) {
            continue;
        }
        auto it = name_to_pos.find(cn);
        if (it != name_to_pos.end() && !func_cnames[it->second].empty()) {
            cnames.push_back(func_cnames[it->second]);
        }
    }
    return cnames;
}

}  // namespace

std::vector<std::string> emit_clone_decls_cpp(
    const FuncScheduleSpec &spec,
    const std::string &fc,
    bool is_extern,
    const std::map<std::string, size_t> &name_to_pos,
    const std::vector<std::string> &func_cnames,
    std::set<std::string> &used_identifiers,
    std::ostringstream &body_out) {
    std::vector<std::string> cnames(spec.stagings.size());
    if (is_extern || fc.empty()) {
        return cnames;
    }
    for (size_t i = 0; i < spec.stagings.size(); ++i) {
        const StagingSpec &vn = spec.stagings[i];
        if (vn.kind != StagingKind::SplitCone || vn.compute_at_var.empty()) {
            continue;
        }
        const std::vector<std::string> target_cnames =
            resolve_consumer_cnames(vn, spec.func_name, name_to_pos, func_cnames);
        if (target_cnames.empty()) {
            continue;
        }
        const std::string cl_c =
            allocate_unique_identifier(fc + "_vclone", "pg_vcl", used_identifiers);
        if (target_cnames.size() == 1) {
            body_out << "Func " << cl_c << " = " << fc << ".clone_in(" << target_cnames[0] << ");\n";
        } else {
            body_out << "Func " << cl_c << " = " << fc << ".clone_in({";
            for (size_t k = 0; k < target_cnames.size(); ++k) {
                if (k > 0) body_out << ", ";
                body_out << target_cnames[k];
            }
            body_out << "});\n";
        }
        cnames[i] = cl_c;
    }
    return cnames;
}

void emit_staging_cpp(
    const FuncScheduleSpec &spec,
    const std::string &fc,
    bool is_extern,
    const std::vector<std::string> &clone_cnames,
    const std::map<std::string, size_t> &name_to_pos,
    const std::vector<std::string> &func_cnames,
    const Target &target,
    std::ostringstream &body_out,
    const HoistVarResolver &resolve_hoist_var) {
    if (spec.stagings.empty() || is_extern || fc.empty()) {
        return;
    }

    size_t n_dims = 3;
    for (const StagingSpec &vn : spec.stagings) {
        n_dims = (std::max)(n_dims, vn.bound_extents.size());
        if (vn.scatter_dim >= 0) {
            n_dims = (std::max)(n_dims, static_cast<size_t>(vn.scatter_dim + 1));
        }
    }
    std::vector<Var> d_vars;
    d_vars.reserve(n_dims);
    for (size_t d = 0; d < n_dims; ++d) {
        std::string vname = "_d" + std::to_string(d);
        for (const StagingSpec &vn : spec.stagings) {
            if (d < vn.bound_extents.size() && !vn.bound_extents[d].dim_var.empty()) {
                vname = vn.bound_extents[d].dim_var;
                break;
            }
        }
        d_vars.emplace_back(vname);
    }

    const std::string src_name = spec.func_name.empty() ? "pg_src" : spec.func_name;
    Func f_src(src_name);
    f_src(d_vars) = 0;

    ScheduleExecutionLog local_log;
    std::map<std::string, Func> name_to_func;
    std::map<std::string, int> name_to_handle;
    const int src_h =
        local_log.add_handle(LoggedHandle{LoggedHandleKind::PipelineFunc, 0, 0, fc, ""});
    name_to_func.emplace(src_name, f_src);
    name_to_handle.emplace(src_name, src_h);

    for (const auto &[name, pos] : name_to_pos) {
        if (name == src_name || pos >= func_cnames.size() || func_cnames[pos].empty()) {
            continue;
        }
        Func c_fn(name);
        c_fn(d_vars) = f_src(d_vars) + 1;
        const int c_h = local_log.add_handle(
            LoggedHandle{LoggedHandleKind::PipelineFunc, static_cast<int>(pos + 1), -1, func_cnames[pos], ""});
        name_to_func.emplace(name, c_fn);
        name_to_handle.emplace(name, c_h);
    }

    std::vector<Func> clone_handles(spec.stagings.size());
    std::vector<int> clone_h_ids(spec.stagings.size(), -1);
    for (size_t i = 0; i < spec.stagings.size() && i < clone_cnames.size(); ++i) {
        if (spec.stagings[i].kind == StagingKind::SplitCone && !clone_cnames[i].empty()) {
            Func cl_fn("pg_cl_" + std::to_string(i));
            cl_fn(d_vars) = f_src(d_vars);
            clone_handles[i] = cl_fn;
            clone_h_ids[i] = local_log.add_handle(
                LoggedHandle{LoggedHandleKind::CloneFunc, -1, 0, clone_cnames[i], "pg_va"});
        }
    }

    std::map<int, Func> empty_rf_funcs;
    apply_staging_to_pipeline(
        f_src, spec, clone_handles, empty_rf_funcs, name_to_func, target,
        src_h, &clone_h_ids, nullptr, &name_to_handle, &local_log, resolve_hoist_var);

    LogFormatter fmt(local_log);
    for (size_t h = 0; h < local_log.handles.size(); ++h) {
        const LoggedHandle &lh = local_log.handles[h];
        if (lh.kind == LoggedHandleKind::PipelineFunc || lh.kind == LoggedHandleKind::CloneFunc) {
            fmt.handle_cnames[h] = lh.preferred_name;
            fmt.used_identifiers.insert(lh.preferred_name);
        }
    }
    std::vector<const RecordedScheduleOp *> slice;
    slice.reserve(local_log.ops.size());
    for (const RecordedScheduleOp &op : local_log.ops) {
        slice.push_back(&op);
    }
    std::ostringstream stg_body;
    fmt.emit_op_slice(slice, /*base_depth=*/0, stg_body);

    std::ostringstream var_decls;
    emit_var_and_rvar_declarations(var_decls, fmt.vars.ordered_decls, {}, {});
    body_out << var_decls.str() << stg_body.str();
}

std::string emit_schedule_source(const ScheduleTree &tree,
                                 const FuncGraphInfo &dag,
                                 const Target &target,
                                 const std::string &summary_comment,
                                 const ScheduleExecutionLog *exec_log) {
    std::ostringstream header_out;
    emit_summary_header(header_out, summary_comment);

    if (tree.funcs.empty()) {
        header_out << "(void)pipeline;\n(void)target;\n";
        return header_out.str();
    }

    ScheduleExecutionLog owned_log;
    if (exec_log == nullptr || exec_log->handles.empty()) {
        ScopedOutputBufferConstraints guard_out_constraints(dag);
        Pipeline scratch = build_scratch_pipeline(dag);
        if (!scratch.defined()) {
            header_out << "(void)pipeline;\n(void)target;\n";
            return header_out.str();
        }
        tree.apply_to_pipeline(scratch, target, &owned_log);
        exec_log = &owned_log;
    }

    const size_t n_funcs = tree.funcs.size();
    std::vector<size_t> rev_order(n_funcs);
    for (size_t i = 0; i < n_funcs; ++i) {
        rev_order[i] = i;
    }
    std::stable_sort(rev_order.begin(), rev_order.end(), [&](size_t a, size_t b) {
        return tree.funcs[a].func_index > tree.funcs[b].func_index;
    });

    std::vector<const FuncNode *> dag_nodes(n_funcs, nullptr);
    for (size_t i = 0; i < n_funcs; ++i) {
        dag_nodes[i] = lookup_func_graph_node(dag, tree.funcs[i]);
    }

    // Mark every handle referenced by an emitted (non-inline) operation.
    std::vector<bool> need_handle(exec_log->handles.size(), false);
    auto mark_h = [&](int h) {
        if (h >= 0 && static_cast<size_t>(h) < need_handle.size()) {
            need_handle[static_cast<size_t>(h)] = true;
        }
    };
    for (const RecordedScheduleOp &op : exec_log->ops) {
        if (op.kind == ScheduleOpKind::ComputeInline) {
            continue;
        }
        mark_h(op.target_handle);
        mark_h(op.result_handle);
        mark_h(op.ref_handle);
        mark_h(op.symbolic_split.func_handle);
        for (int h : op.handle_list) {
            mark_h(h);
        }
        for (const LoggedVarRef &vr : op.vars) {
            mark_h(vr.wrapper_handle);
        }
    }

    LogFormatter fmt(*exec_log);
    std::ostringstream func_decls_out;
    bool any_func_declared = false;
    std::vector<int> pos_to_handle(n_funcs, -1);
    for (size_t h = 0; h < exec_log->handles.size(); ++h) {
        const LoggedHandle &lh = exec_log->handles[h];
        if (lh.kind == LoggedHandleKind::PipelineFunc &&
            lh.owner_func_pos >= 0 && static_cast<size_t>(lh.owner_func_pos) < n_funcs) {
            pos_to_handle[static_cast<size_t>(lh.owner_func_pos)] = static_cast<int>(h);
        }
    }
    for (size_t idx : rev_order) {
        const int h = pos_to_handle[idx];
        if (h < 0 || !need_handle[static_cast<size_t>(h)]) {
            continue;
        }
        const LoggedHandle &lh = exec_log->handles[static_cast<size_t>(h)];
        fmt.handle_cnames[static_cast<size_t>(h)] =
            allocate_unique_identifier(lh.preferred_name, "f", fmt.used_identifiers);
        func_decls_out << "Func " << fmt.handle_cnames[static_cast<size_t>(h)]
                       << " = pipeline.get_func(" << lh.pipeline_func_index << ");\n";
        any_func_declared = true;
    }

    if (!any_func_declared) {
        header_out << "(void)pipeline;\n(void)target;\n";
        return header_out.str();
    }

    // Allocate unique top-level identifiers for `CloneFunc` and `RFactorFunc` handles.
    for (size_t h = 0; h < exec_log->handles.size(); ++h) {
        if (!need_handle[h]) {
            continue;
        }
        const LoggedHandle &lh = exec_log->handles[h];
        if (lh.kind == LoggedHandleKind::CloneFunc) {
            fmt.handle_cnames[h] =
                allocate_unique_identifier(lh.preferred_name, "pg_vcl", fmt.used_identifiers);
        } else if (lh.kind == LoggedHandleKind::RFactorFunc) {
            fmt.handle_cnames[h] =
                allocate_unique_identifier(lh.preferred_name, "f_intm", fmt.used_identifiers);
        }
    }

    // Build initial `Var` / `RVar` accessors against declared pipeline Func handles.
    std::map<std::string, std::string> pure_var_accessors;
    std::map<std::string, std::string> rvar_accessors;
    for (const LoggedInitialVar &iv : exec_log->initial_vars) {
        if (iv.func_handle < 0 || static_cast<size_t>(iv.func_handle) >= fmt.handle_cnames.size()) {
            continue;
        }
        const std::string &fc = fmt.handle_cnames[static_cast<size_t>(iv.func_handle)];
        if (fc.empty()) {
            continue;
        }
        if (!iv.is_rvar) {
            pure_var_accessors.emplace(
                iv.raw_name,
                fc + ".get_schedule().dims()[" + std::to_string(iv.dim_pos) + "].var");
        } else if (iv.stage_index >= 1) {
            rvar_accessors.emplace(
                iv.raw_name,
                fc + ".update(" + std::to_string(iv.stage_index - 1) + ").get_schedule().dims()[" +
                    std::to_string(iv.dim_pos) + "].var");
        }
    }

    // Map executed Pass-2 `HoistStorage` ops for explanation comments (`explainer_test.cpp`).
    std::map<int, std::pair<int, std::string>> hoist_by_handle;
    for (const RecordedScheduleOp &op : exec_log->ops) {
        if (op.pass == ScheduleOpPass::Placement && op.kind == ScheduleOpKind::HoistStorage &&
            op.target_handle >= 0 && op.ref_handle >= 0 && !op.vars.empty()) {
            hoist_by_handle[op.target_handle] = {op.ref_handle, op.vars[0].name};
        }
    }
    auto reason_for_func = [&](size_t idx) -> std::string {
        std::string reason = tree.funcs[idx].reason;
        const int h = pos_to_handle[idx];
        if (!reason.empty() && h >= 0) {
            auto hit = hoist_by_handle.find(h);
            if (hit != hoist_by_handle.end() &&
                static_cast<size_t>(hit->second.first) < fmt.handle_cnames.size()) {
                const std::string &anc_c = fmt.handle_cnames[static_cast<size_t>(hit->second.first)];
                if (!anc_c.empty()) {
                    reason += " Its buffer is allocated once per " + anc_c + "." +
                              hit->second.second + " iteration and reused.";
                }
            }
        }
        return reason;
    };

    // Bucket ops by pass (and by owning `tree.funcs` index for Pass 1 & Pass 2).
    std::vector<const RecordedScheduleOp *> pass0_ops;
    std::vector<std::vector<const RecordedScheduleOp *>> pass1_by_func(n_funcs);
    std::vector<std::vector<const RecordedScheduleOp *>> pass2_by_func(n_funcs);
    std::vector<const RecordedScheduleOp *> cw_ops;
    std::vector<const RecordedScheduleOp *> staging_ops;

    auto owner_pos_of = [&](const RecordedScheduleOp &op) -> int {
        if (op.target_handle >= 0 &&
            static_cast<size_t>(op.target_handle) < exec_log->handles.size()) {
            return exec_log->handles[static_cast<size_t>(op.target_handle)].owner_func_pos;
        }
        return -1;
    };

    for (const RecordedScheduleOp &op : exec_log->ops) {
        switch (op.pass) {
        case ScheduleOpPass::CloneDecls:
            pass0_ops.push_back(&op);
            break;
        case ScheduleOpPass::StageAndGuard: {
            const int pos = owner_pos_of(op);
            if (pos >= 0 && static_cast<size_t>(pos) < n_funcs) {
                pass1_by_func[static_cast<size_t>(pos)].push_back(&op);
            }
            break;
        }
        case ScheduleOpPass::Placement: {
            const int pos = owner_pos_of(op);
            if (pos >= 0 && static_cast<size_t>(pos) < n_funcs &&
                op.kind != ScheduleOpKind::ComputeInline) {
                pass2_by_func[static_cast<size_t>(pos)].push_back(&op);
            }
            break;
        }
        case ScheduleOpPass::ComputeWith:
            cw_ops.push_back(&op);
            break;
        case ScheduleOpPass::Staging:
            staging_ops.push_back(&op);
            break;
        }
    }

    std::ostringstream body_out;

    // Inlined Func explanation summary.
    std::vector<std::string> inlined_explained;
    std::ostringstream costed_inline_out;
    for (size_t idx : rev_order) {
        const FuncScheduleSpec &spec = tree.funcs[idx];
        const bool is_out = dag_nodes[idx] != nullptr && dag_nodes[idx]->is_output;
        if (spec.placement == PlacementKind::ComputeInline && !spec.reason.empty() &&
            !is_out && spec.stagings.empty()) {
            if (dag_nodes[idx] != nullptr && dag_nodes[idx]->prefer_inline) {
                emit_reason_comment(spec.func_name, spec.reason, costed_inline_out);
            } else {
                inlined_explained.push_back(spec.func_name);
            }
        }
    }
    if (!inlined_explained.empty()) {
        std::string list;
        for (size_t i = 0; i < inlined_explained.size(); ++i) {
            list += (i ? ", " : "") + inlined_explained[i];
        }
        emit_reason_comment(
            "Inlined", "recomputed inside their consumers where used, with no buffer: " + list + ".",
            body_out);
    }
    body_out << costed_inline_out.str();

    // Pass 0: `clone_in` declarations.
    fmt.emit_op_slice(pass0_ops, /*base_depth=*/0, body_out);

    // Pass 1: per-Func storage, stage reshaping/bindings, rfactors, and specializations.
    std::vector<bool> commented(n_funcs, false);
    for (size_t idx : rev_order) {
        if (pass1_by_func[idx].empty()) {
            continue;
        }
        std::ostringstream func_out;
        fmt.emit_op_slice(pass1_by_func[idx], /*base_depth=*/0, func_out);
        if (!func_out.str().empty()) {
            const int h = pos_to_handle[idx];
            if (h >= 0 && !fmt.handle_cnames[static_cast<size_t>(h)].empty()) {
                commented[idx] = emit_reason_comment(
                    fmt.handle_cnames[static_cast<size_t>(h)], reason_for_func(idx), body_out);
            }
            body_out << func_out.str();
        }
    }

    // Pass 2: per-Func placements (`compute_root`, `store_at`, `compute_at`, `hoist_storage`, `async`).
    for (size_t idx : rev_order) {
        if (pass2_by_func[idx].empty()) {
            continue;
        }
        std::ostringstream func_out;
        fmt.emit_op_slice(pass2_by_func[idx], /*base_depth=*/0, func_out);
        if (!func_out.str().empty()) {
            const int h = pos_to_handle[idx];
            if (!commented[idx] && h >= 0 && !fmt.handle_cnames[static_cast<size_t>(h)].empty()) {
                commented[idx] = emit_reason_comment(
                    fmt.handle_cnames[static_cast<size_t>(h)], reason_for_func(idx), body_out);
            }
            body_out << func_out.str();
        }
    }

    // Pass 3: sibling `compute_with`.
    fmt.emit_op_slice(cw_ops, /*base_depth=*/0, body_out);

    // Pass 4: `.in()` / `clone_in()` / `SelfWrapRoot` / `FactorReduction` stagings.
    fmt.emit_op_slice(staging_ops, /*base_depth=*/0, body_out);

    std::ostringstream var_decls_out;
    emit_var_and_rvar_declarations(
        var_decls_out, fmt.vars.ordered_decls, pure_var_accessors, rvar_accessors);

    std::ostringstream final_out;
    final_out << header_out.str() << "(void)target;\n"
              << func_decls_out.str() << var_decls_out.str() << body_out.str();
    return final_out.str();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
