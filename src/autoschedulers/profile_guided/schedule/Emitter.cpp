#include "schedule/Emitter.h"

#include "schedule/Directives.h"
#include "schedule/Guards.h"
#include "schedule/Schedule.h"
#include "schedule/Staging.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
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
        "DeviceAPI", "PrefetchBoundStrategy",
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

struct SimDim {
    std::string var;
    bool is_rvar = false;
    bool is_parallel = false;
};

struct SimStage {
    int stage_index = 0;
    std::vector<SimDim> dims;  // Innermost to outermost, ending in "__outermost"
    bool touched = false;

    const SimDim *find_dim(const std::string &name) const {
        for (const auto &d : dims) {
            if (d.var == name) {
                return &d;
            }
        }
        return nullptr;
    }

    int find_index(const std::string &name) const {
        for (size_t i = 0; i < dims.size(); ++i) {
            if (dims[i].var == name) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    void apply_split(const std::string &old_v, const std::string &outer_v, const std::string &inner_v) {
        const int idx = find_index(old_v);
        if (idx < 0) {
            return;
        }
        touched = true;
        SimDim base = dims[static_cast<size_t>(idx)];
        SimDim inner_d{inner_v, base.is_rvar, base.is_parallel};
        SimDim outer_d{outer_v, base.is_rvar, base.is_parallel};
        dims[static_cast<size_t>(idx)] = inner_d;
        dims.insert(dims.begin() + idx + 1, outer_d);
    }

    void apply_rfactor(const std::string &preserved_rvar, const std::vector<std::string> &all_pure_args) {
        touched = true;
        std::vector<SimDim> kept;
        for (const auto &d : dims) {
            if (!d.is_rvar || d.var == preserved_rvar) {
                kept.push_back(d);
            }
        }
        for (const auto &pa : all_pure_args) {
            bool exists = false;
            for (const auto &d : kept) {
                if (d.var == pa) {
                    exists = true;
                    break;
                }
            }
            if (!exists && !kept.empty()) {
                kept.insert(kept.end() - 1, SimDim{pa, false, false});
            }
        }
        dims = std::move(kept);
    }

    void apply_reorder(const std::vector<std::string> &vars) {
        if (vars.size() < 2) {
            return;
        }
        std::vector<size_t> idx;
        idx.reserve(vars.size());
        for (const auto &v : vars) {
            const int found = find_index(v);
            if (found >= 0) {
                idx.push_back(static_cast<size_t>(found));
            }
        }
        if (idx.size() < 2) {
            return;
        }
        touched = true;
        std::vector<size_t> sorted = idx;
        std::sort(sorted.begin(), sorted.end());
        std::vector<SimDim> updated = dims;
        for (size_t i = 0; i < idx.size(); ++i) {
            updated[sorted[i]] = dims[idx[i]];
        }
        dims = std::move(updated);
    }

    void apply_fuse(const std::string &inner_v, const std::string &outer_v, const std::string &fused_v) {
        int inner_pos = find_index(inner_v);
        int outer_pos = find_index(outer_v);
        if (inner_pos < 0 || outer_pos < 0 || inner_pos == outer_pos) {
            return;
        }
        touched = true;
        if (outer_pos != inner_pos + 1) {
            SimDim moved = dims[static_cast<size_t>(outer_pos)];
            dims.erase(dims.begin() + outer_pos);
            inner_pos = find_index(inner_v);
            dims.insert(dims.begin() + inner_pos + 1, moved);
            outer_pos = inner_pos + 1;
        }
        dims[static_cast<size_t>(inner_pos)].is_rvar =
            dims[static_cast<size_t>(inner_pos)].is_rvar || dims[static_cast<size_t>(outer_pos)].is_rvar;
        dims[static_cast<size_t>(inner_pos)].var = fused_v;
        dims.erase(dims.begin() + outer_pos);
    }

    void mark_parallel(const std::string &v) {
        touched = true;
        const int idx = find_index(v);
        if (idx >= 0) {
            dims[static_cast<size_t>(idx)].is_parallel = true;
        }
    }
};

struct SimFunc {
    bool is_output = false;
    bool is_extern = false;
    bool can_be_inlined = true;
    Type primary_type = Float(32);
    std::vector<std::string> pure_args;
    std::vector<SimStage> stages;  // stage 0 + update stages
    std::map<std::pair<int, std::string>, std::optional<int64_t>> const_rvar_extents;

    SimStage *find_stage(int stage_index) {
        for (auto &st : stages) {
            if (st.stage_index == stage_index) {
                return &st;
            }
        }
        return nullptr;
    }

    const SimStage *find_stage(int stage_index) const {
        for (const auto &st : stages) {
            if (st.stage_index == stage_index) {
                return &st;
            }
        }
        return nullptr;
    }

    bool has_storage_dim(const std::string &v) const {
        if (pure_args.empty()) {
            return true;
        }
        return std::find(pure_args.begin(), pure_args.end(), v) != pure_args.end();
    }

    bool is_rvar_anywhere(const std::string &v) const {
        for (const auto &st : stages) {
            if (const SimDim *d = st.find_dim(v)) {
                return d->is_rvar;
            }
        }
        return false;
    }

    // The free `resolve_legal_hoist_var`, applied to the simulated loop nests.
    std::string resolve_legal_hoist_var(const std::string &anchor_var) const {
        if (is_hoist_sentinel(anchor_var)) {
            return anchor_var;
        }
        std::vector<std::vector<std::string>> chains;
        for (const auto &st : stages) {
            const int pos = st.find_index(anchor_var);
            if (pos < 0) {
                continue;
            }
            std::vector<std::string> ch;
            for (size_t p = static_cast<size_t>(pos); p < st.dims.size(); ++p) {
                ch.push_back(st.dims[p].var);
                if (st.dims[p].is_parallel) {
                    break;
                }
            }
            chains.push_back(std::move(ch));
        }
        return select_legal_hoist_var(chains, anchor_var);
    }
};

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

SimFunc build_initial_sim_func(const FuncScheduleSpec &spec,
                               const FuncNode *node,
                               const std::string &func_cname,
                               std::map<std::string, std::string> &pure_var_accessors,
                               std::map<std::string, std::string> &rvar_accessors) {
    SimFunc sf;
    if (node) {
        const bool has_func = node->func.get_contents().defined();
        sf.is_output = node->is_output;
        sf.is_extern = node->is_extern || (has_func && node->func.has_extern_definition());
        sf.can_be_inlined = has_func ? node->func.can_be_inlined() : (!sf.is_extern && node->stages.size() <= 1);
        if (!node->output_types.empty()) {
            sf.primary_type = node->output_types[0];
        } else if (has_func && !node->func.output_types().empty()) {
            sf.primary_type = node->func.output_types()[0];
        }

        if (has_func && node->func.has_pure_definition()) {
            sf.pure_args = node->func.args();
        } else if (!node->stages.empty() && node->stages[0].stage_index == 0) {
            for (const auto &db : node->stages[0].pure_dims) {
                sf.pure_args.push_back(db.var);
            }
        } else {
            for (const auto &db : node->root_bounds) {
                sf.pure_args.push_back(db.var);
            }
        }

        if (!sf.is_extern) {
            if (!func_cname.empty()) {
                for (size_t d = 0; d < sf.pure_args.size(); ++d) {
                    pure_var_accessors.emplace(
                        sf.pure_args[d],
                        func_cname + ".get_schedule().dims()[" + std::to_string(d) + "].var");
                }
            }

            // Stage 0
            SimStage s0;
            s0.stage_index = 0;
            for (const auto &pa : sf.pure_args) {
                s0.dims.push_back(SimDim{pa, false, false});
            }
            s0.dims.push_back(SimDim{"__outermost", false, false});
            sf.stages.push_back(std::move(s0));

            // Update stages from FuncGraphInfo::StageAnalysis (captured prior to any in-memory scheduling).
            int max_update_stage = 0;
            for (const auto &sa : node->stages) {
                max_update_stage = std::max(max_update_stage, sa.stage_index);
            }
            if (has_func) {
                max_update_stage = std::max(max_update_stage, static_cast<int>(node->func.updates().size()));
            }
            for (int st_idx = 1; st_idx <= max_update_stage; ++st_idx) {
                const int u = st_idx - 1;
                SimStage su;
                su.stage_index = st_idx;

                const StageAnalysis *matched_sa = nullptr;
                for (const auto &sa : node->stages) {
                    if (sa.stage_index == st_idx) {
                        matched_sa = &sa;
                        break;
                    }
                }

                if (matched_sa) {
                    for (size_t r = 0; r < matched_sa->rvars.size(); ++r) {
                        const auto &rv = matched_sa->rvars[r];
                        su.dims.push_back(SimDim{rv.var, true, false});
                        if (rv.is_constant) {
                            sf.const_rvar_extents[{st_idx, rv.var}] = rv.extent_est;
                        }
                        if (!func_cname.empty()) {
                            rvar_accessors.emplace(
                                rv.var,
                                func_cname + ".update(" + std::to_string(u) + ").get_schedule().dims()[" + std::to_string(r) + "].var");
                        }
                    }
                    for (const auto &pd : matched_sa->pure_dims) {
                        su.dims.push_back(SimDim{pd.var, false, false});
                    }
                } else if (has_func && static_cast<size_t>(u) < node->func.updates().size()) {
                    const auto &rdom_vars = node->func.updates()[static_cast<size_t>(u)].schedule().rvars();
                    for (size_t r = 0; r < rdom_vars.size(); ++r) {
                        su.dims.push_back(SimDim{rdom_vars[r].var, true, false});
                        sf.const_rvar_extents[{st_idx, rdom_vars[r].var}] = as_const_int(simplify(rdom_vars[r].extent));
                        if (!func_cname.empty()) {
                            rvar_accessors.emplace(
                                rdom_vars[r].var,
                                func_cname + ".update(" + std::to_string(u) + ").get_schedule().dims()[" + std::to_string(r) + "].var");
                        }
                    }
                    for (const auto &pa : sf.pure_args) {
                        su.dims.push_back(SimDim{pa, false, false});
                    }
                }

                su.dims.push_back(SimDim{"__outermost", false, false});
                sf.stages.push_back(std::move(su));
            }
        }
        return sf;
    }

    // Fallback when `FuncGraphInfo` does not contain a matching node (e.g. standalone unit tests):
    // infer initial pure and reduction dimensions directly from the ScheduleTree spec.
    for (const auto &so : spec.storage_order) {
        if (!so.empty() && std::find(sf.pure_args.begin(), sf.pure_args.end(), so) == sf.pure_args.end()) {
            sf.pure_args.push_back(so);
        }
    }
    for (const auto &st : spec.stages) {
        SimStage sim_st;
        sim_st.stage_index = st.stage_index;
        std::set<std::string> created;
        std::set<std::string> seen;

        auto add_initial = [&](const std::string &v, bool is_rv) {
            if (v.empty() || v == "__outermost" || created.count(v) || seen.count(v)) {
                return;
            }
            seen.insert(v);
            sim_st.dims.push_back(SimDim{v, is_rv, false});
            if (!is_rv && std::find(sf.pure_args.begin(), sf.pure_args.end(), v) == sf.pure_args.end()) {
                sf.pure_args.push_back(v);
            }
        };

        if (st.rfactor.enabled && st.stage_index >= 1 && !st.rfactor.rvar_name.empty()) {
            add_initial(st.rfactor.rvar_name, true);
            created.insert(st.rfactor.outer_rvar_name);
            created.insert(st.rfactor.inner_rvar_name);
        }
        for (const auto &sp : st.splits) {
            add_initial(sp.old_var, sp.is_rvar);
            if (sp.outer_var != sp.old_var) {
                created.insert(sp.outer_var);
            }
            if (sp.inner_var != sp.old_var) {
                created.insert(sp.inner_var);
            }
        }
        for (const auto &fu : st.fuses) {
            add_initial(fu.var1, false);
            add_initial(fu.var2, false);
            if (fu.fused_var != fu.var1 && fu.fused_var != fu.var2) {
                created.insert(fu.fused_var);
            }
        }
        for (const auto &rv : st.reorder_vars) {
            add_initial(rv, false);
        }
        for (const auto &b : st.bindings) {
            add_initial(b.var, b.is_rvar);
        }
        for (const auto &pf : st.prefetches) {
            add_initial(pf.at_var, false);
            add_initial(pf.from_var, false);
        }
        sim_st.dims.push_back(SimDim{"__outermost", false, false});
        sf.stages.push_back(std::move(sim_st));
    }
    if (sf.find_stage(0) == nullptr) {
        SimStage s0;
        s0.stage_index = 0;
        for (const auto &pa : sf.pure_args) {
            s0.dims.push_back(SimDim{pa, false, false});
        }
        s0.dims.push_back(SimDim{"__outermost", false, false});
        sf.stages.insert(sf.stages.begin(), std::move(s0));
    }
    return sf;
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
        if (raw_name == "__outermost") {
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

// Builds the Func-level `.gpu_max_registers` / `.reorder_storage` / `.store_in` /
// `.align_storage` / `.fold_storage` method chain for `spec`.
std::vector<std::string> build_func_storage_chain_cpp(const FuncScheduleSpec &spec,
                                                      const SimFunc &sf,
                                                      const Target &target,
                                                      VarSymbolTable &vars) {
    std::vector<std::string> chain;
    const FuncDirectiveEmitContext emit_ctx{
        sf.is_output,
        sf.pure_args,
        target,
        [&](const std::string &v) { return sf.has_storage_dim(v); },
        [&](const std::string &v, bool is_rv) { return vars.ref(v, is_rv); },
    };
    TargetDirectiveRegistry::instance().emit_func_directives_cpp(spec, emit_ctx, chain);
    if (spec.storage_order.size() >= 2) {
        std::vector<std::string> s_vars;
        std::set<std::string> seen;
        for (const auto &vname : spec.storage_order) {
            if (!vname.empty() && !seen.count(vname) && sf.has_storage_dim(vname)) {
                seen.insert(vname);
                s_vars.push_back(vars.ref(vname, false));
            }
        }
        if (s_vars.size() >= 2) {
            std::ostringstream call;
            call << ".reorder_storage(";
            for (size_t i = 0; i < s_vars.size(); ++i) {
                if (i > 0) {
                    call << ", ";
                }
                call << s_vars[i];
            }
            call << ")";
            chain.push_back(call.str());
        }
    }

    if (sf.is_output) {
        return chain;
    }
    if (spec.memory_type != MemoryType::Auto) {
        chain.push_back(std::string(".store_in(") + memory_type_cpp(spec.memory_type) + ")");
    }
    if (!spec.align_dim_var.empty() && spec.align_modulus > 0 && sf.has_storage_dim(spec.align_dim_var)) {
        chain.push_back(
            ".align_storage(" + vars.ref(spec.align_dim_var, false) + ", " +
            std::to_string(spec.align_modulus) + ")");
    }
    for (const BoundExtentSpec &be : spec.bound_extents) {
        if (!be.dim_var.empty() && be.extent > 0 && sf.has_storage_dim(be.dim_var)) {
            chain.push_back(
                ".bound_extent(" + vars.ref(be.dim_var, false) + ", " +
                std::to_string(be.extent) + ")");
        }
    }
    if (spec.fold_storage.has_value() &&
        !spec.fold_storage->dim_var.empty() &&
        spec.fold_storage->factor > 0 &&
        sf.has_storage_dim(spec.fold_storage->dim_var)) {
        std::ostringstream call;
        call << ".fold_storage(" << vars.ref(spec.fold_storage->dim_var, false)
             << ", " << spec.fold_storage->factor;
        if (!spec.fold_storage->fold_forward) {
            call << ", false";
        }
        call << ")";
        chain.push_back(call.str());
    }
    return chain;
}

// Emits `.split` + `.rfactor(...)` and intermediate Func scheduling on an update stage.
// Inputs: `spec`, `st`, `fc`, `stage_expr`, `target`. Mutates `sf`, `sim_st`, `vars`, `body_out`.
void emit_stage_rfactor_cpp(const FuncScheduleSpec &spec,
                            const StageScheduleSpec &st,
                            SimFunc &sf,
                            SimStage &sim_st,
                            const std::string &fc,
                            const std::string &stage_expr,
                            const Target &target,
                            VarSymbolTable &vars,
                            std::ostringstream &body_out) {
    if (!st.rfactor.enabled || st.stage_index < 1) {
        return;
    }
    const auto &rf = st.rfactor;
    const SimDim *rdim = rf.rvar_name.empty() ? nullptr : sim_st.find_dim(rf.rvar_name);
    if (!rdim || !rdim->is_rvar ||
        rf.outer_rvar_name.empty() ||
        rf.inner_rvar_name.empty() ||
        rf.outer_rvar_name == rf.inner_rvar_name ||
        rf.helper_var_name.empty() ||
        rf.factor <= 0) {
        return;
    }

    std::optional<int64_t> orig_ext;
    if (auto ext_it = sf.const_rvar_extents.find({st.stage_index, rf.rvar_name});
        ext_it != sf.const_rvar_extents.end()) {
        orig_ext = ext_it->second;
    }

    const std::string rv_c = vars.ref(rf.rvar_name, true);
    const std::string ro_c = vars.ref(rf.outer_rvar_name, true);
    const std::string ri_c = vars.ref(rf.inner_rvar_name, true);
    const std::string u_c = vars.ref(rf.helper_var_name, false);
    const std::string inter_c = allocate_unique_identifier(
        fc + "_intm", "f_intm", *vars.used_identifiers);

    sim_st.apply_split(rf.rvar_name, rf.outer_rvar_name, rf.inner_rvar_name);
    sim_st.apply_rfactor(rf.outer_rvar_name, sf.pure_args);

    body_out << stage_expr << "\n"
             << "    .split(" << rv_c << ", " << ro_c << ", " << ri_c
             << ", " << rf.factor << ", TailStrategy::GuardWithIf);\n"
             << "Func " << inter_c << " = " << stage_expr
             << ".rfactor(" << ro_c << ", " << u_c << ");\n"
             << inter_c << "\n";
    if (spec.placement == PlacementKind::ComputeRoot || sf.is_output) {
        body_out << "    .compute_root()";
    } else {
        body_out << "    .compute_at(" << fc << ", Var::outermost())";
    }

    if (rf.vectorize_intermediate) {
        const int vec_w = std::max(2, target.natural_vector_size(sf.primary_type));
        if (orig_ext.has_value() && *orig_ext > 0) {
            const int64_t outer_ext = (*orig_ext + rf.factor - 1) / rf.factor;
            if (outer_ext >= kRFactorMinVectorSlices && outer_ext <= kRFactorMaxWholeVectorSlices) {
                body_out << "\n    .vectorize(" << u_c << ");\n"
                         << inter_c << ".update(0)\n    .vectorize(" << u_c << ");\n";
            } else if (outer_ext > kRFactorMaxWholeVectorSlices) {
                body_out << "\n    .vectorize(" << u_c << ", " << vec_w << ", TailStrategy::GuardWithIf);\n"
                         << inter_c << ".update(0)\n    .vectorize(" << u_c << ", " << vec_w << ", TailStrategy::GuardWithIf);\n";
            } else {
                body_out << ";\n";
            }
        } else {
            body_out << "\n    .vectorize(" << u_c << ", " << vec_w << ", TailStrategy::GuardWithIf);\n"
                     << inter_c << ".update(0)\n    .vectorize(" << u_c << ", " << vec_w << ", TailStrategy::GuardWithIf);\n";
        }
        return;
    }

    if ((spec.placement == PlacementKind::ComputeRoot || sf.is_output) && !target.has_gpu_feature()) {
        const int line_bytes =
            (target.arch == Target::ARM && (target.os == Target::MacOS || target.os == Target::IOS)) ? 128 : 64;
        const int cl_elems = std::max(2, line_bytes / std::max(1, sf.primary_type.bytes()));
        if (!sf.pure_args.empty()) {
            body_out << "\n    .align_storage(" << inter_c << ".args()[0], " << cl_elems << ")";
        }
        body_out << "\n    .parallel(" << u_c << ");\n"
                 << "{\n"
                 << "    std::vector<::Halide::VarOrRVar> pg_rf_order;\n"
                 << "    for (const auto &pg_d : " << inter_c << ".update(0).get_schedule().dims()) {\n"
                 << "        if (pg_d.var != Var::outermost().name() && pg_d.var != " << u_c << ".name()) {\n"
                 << "            pg_rf_order.push_back(pg_d.is_rvar() ? ::Halide::VarOrRVar(RVar(pg_d.var)) : ::Halide::VarOrRVar(Var(pg_d.var)));\n"
                 << "        }\n"
                 << "    }\n"
                 << "    pg_rf_order.push_back(" << u_c << ");\n"
                 << "    if (pg_rf_order.size() >= 2) {\n"
                 << "        " << inter_c << ".update(0).reorder(pg_rf_order);\n"
                 << "    }\n"
                 << "    " << inter_c << ".update(0).parallel(" << u_c << ");\n"
                 << "}\n";
    } else {
        body_out << ";\n";
    }
}

// Appends stage `.split`, `.fuse`, `.reorder`, atomicity, loop-binding, and CPU `.prefetch` calls to `chain`.
// Inputs: `spec`, `st`. Mutates `sim_st`, `vars`, `chain`.
void append_stage_reshaping_and_bindings_cpp(const FuncScheduleSpec &spec,
                                             const StageScheduleSpec &st,
                                             SimStage &sim_st,
                                             const std::map<std::string, size_t> &name_to_pos,
                                             const std::vector<std::string> &func_cnames,
                                             const std::vector<FuncScheduleSpec> &all_specs,
                                             const std::vector<SimFunc> &sim_funcs,
                                             const Target &target,
                                             VarSymbolTable &vars,
                                             std::vector<std::string> &chain) {
    for (const auto &sp : st.splits) {
        if (sp.factor <= 0 || sp.old_var.empty() || sp.outer_var.empty() ||
            sp.inner_var.empty() || sp.outer_var == sp.inner_var) {
            continue;
        }
        if (st.rfactor.enabled && st.stage_index >= 1 && sp.is_rvar && sp.old_var == st.rfactor.rvar_name) {
            continue;
        }
        const SimDim *d = sim_st.find_dim(sp.old_var);
        if (!d) {
            continue;
        }
        const bool is_rv = d->is_rvar;
        const TailStrategy tail = sanitize_tail_strategy(sp.tail, is_rv, st.stage_index);
        const std::string old_c = vars.ref(sp.old_var, is_rv);
        const std::string out_c = vars.ref(sp.outer_var, is_rv);
        const std::string in_c = vars.ref(sp.inner_var, is_rv);
        sim_st.apply_split(sp.old_var, sp.outer_var, sp.inner_var);

        std::ostringstream call;
        call << ".split(" << old_c << ", " << out_c << ", " << in_c
             << ", " << sp.factor << ", " << tail_strategy_cpp(tail) << ")";
        chain.push_back(call.str());
    }

    auto emit_fuses = [&]() {
        for (const auto &fu : st.fuses) {
            if (fu.var1.empty() || fu.var2.empty() || fu.fused_var.empty() || fu.var1 == fu.var2) {
                continue;
            }
            const SimDim *d1 = sim_st.find_dim(fu.var1);
            const SimDim *d2 = sim_st.find_dim(fu.var2);
            if (!d1 || !d2 || d1->is_rvar != d2->is_rvar) {
                continue;
            }
            const bool is_rv = d1->is_rvar;
            const std::string v1_c = vars.ref(fu.var1, is_rv);
            const std::string v2_c = vars.ref(fu.var2, is_rv);
            const std::string vf_c = vars.ref(fu.fused_var, is_rv);
            sim_st.apply_fuse(fu.var1, fu.var2, fu.fused_var);
            chain.push_back(".fuse(" + v1_c + ", " + v2_c + ", " + vf_c + ")");
        }
    };

    auto emit_reorder = [&]() {
        if (st.reorder_vars.size() < 2) {
            return;
        }
        std::vector<std::string> raw_order;
        std::vector<std::string> cpp_order;
        std::set<std::string> seen;
        for (size_t ri = 0; ri < st.reorder_vars.size(); ++ri) {
            std::string vname = st.reorder_vars[ri];
            if (st.rfactor.enabled && st.stage_index >= 1 && vname == st.rfactor.rvar_name) {
                vname = st.rfactor.outer_rvar_name;
            }
            if (vname == "__outermost") {
                if (ri + 1 == st.reorder_vars.size() && !seen.count("__outermost")) {
                    seen.insert("__outermost");
                    raw_order.push_back("__outermost");
                    cpp_order.emplace_back("Var::outermost()");
                }
                continue;
            }
            const SimDim *d = sim_st.find_dim(vname);
            if (!d || seen.count(d->var)) {
                continue;
            }
            seen.insert(d->var);
            raw_order.push_back(vname);
            cpp_order.push_back(vars.ref(vname, d->is_rvar));
        }
        if (cpp_order.size() < 2) {
            return;
        }
        sim_st.apply_reorder(raw_order);
        std::ostringstream call;
        call << ".reorder(";
        for (size_t i = 0; i < cpp_order.size(); ++i) {
            if (i > 0) {
                call << ", ";
            }
            call << cpp_order[i];
        }
        call << ")";
        chain.push_back(call.str());
    };

    if (should_reorder_before_fuse(st, [&](const std::string &v) { return sim_st.find_dim(v) != nullptr; })) {
        emit_reorder();
        emit_fuses();
    } else {
        emit_fuses();
        emit_reorder();
    }

    if (st.allow_race_conditions) {
        sim_st.touched = true;
        chain.emplace_back(".allow_race_conditions()");
    }
    if (st.use_atomic) {
        sim_st.touched = true;
        chain.emplace_back(".atomic()");
    }
    if (spec.never_partition_all) {
        sim_st.touched = true;
        chain.emplace_back(".never_partition_all()");
    }

    // A `SelfWrapRoot` computes this Func inside its wrapper's parallel (CPU) or block (GPU) loop,
    // so those loops of its own become serial (`make_loops_serial` on the apply path).
    const bool self_wrapped =
        std::any_of(spec.stagings.begin(), spec.stagings.end(),
                    [](const StagingSpec &vn) { return vn.kind == StagingKind::SelfWrapRoot; });
    int gpu_block_count = 0;
    int gpu_thread_count = 0;
    for (const auto &b : st.bindings) {
        if (b.annotation == LoopAnnotation::Serial || b.var.empty()) {
            continue;
        }
        bool is_rv = b.is_rvar;
        if (b.var != "__outermost") {
            const SimDim *d = sim_st.find_dim(b.var);
            if (!d) {
                continue;
            }
            is_rv = d->is_rvar;
        }
        switch (b.annotation) {
        case LoopAnnotation::Serial:
            break;
        case LoopAnnotation::Vectorize:
            sim_st.mark_parallel(b.var);
            chain.push_back(".vectorize(" + vars.ref(b.var, is_rv) + ")");
            break;
        case LoopAnnotation::Parallel: {
            if (!(self_wrapped && !target.has_gpu_feature())) {
                sim_st.mark_parallel(b.var);
                chain.push_back(".parallel(" + vars.ref(b.var, is_rv) + ")");
            }
            break;
        }
        case LoopAnnotation::Unroll:
            sim_st.touched = true;
            chain.push_back(".unroll(" + vars.ref(b.var, is_rv) + ")");
            break;
        case LoopAnnotation::GPUBlock:
            if (!self_wrapped && gpu_block_count < kMaxGpuLoopDims) {
                sim_st.mark_parallel(b.var);
                chain.push_back(".gpu_blocks(" + vars.ref(b.var, is_rv) + ")");
                ++gpu_block_count;
            }
            break;
        case LoopAnnotation::GPUThread:
            if (gpu_thread_count < kMaxGpuLoopDims) {
                sim_st.mark_parallel(b.var);
                chain.push_back(".gpu_threads(" + vars.ref(b.var, is_rv) + ")");
                ++gpu_thread_count;
            }
            break;
        case LoopAnnotation::GPULane:
            sim_st.mark_parallel(b.var);
            chain.push_back(".gpu_lanes(" + vars.ref(b.var, is_rv) + ")");
            break;
        }
    }

    const StageDirectiveEmitContext stage_emit_ctx{
        target,
        [&](const std::string &v) -> std::pair<bool, bool> {
            const SimDim *sd = sim_st.find_dim(v);
            return sd != nullptr ? std::make_pair(true, sd->is_rvar) : std::make_pair(false, false);
        },
        [&](const std::string &v, bool is_rv) { return vars.ref(v, is_rv); },
    };
    if (TargetDirectiveRegistry::instance().emit_stage_directives_cpp(st, stage_emit_ctx, chain)) {
        sim_st.touched = true;
    }

    if (!target.has_gpu_feature()) {
        for (const PrefetchSpec &pf : st.prefetches) {
            if (pf.target_func.empty() || pf.at_var.empty() || pf.from_var.empty() || pf.offset < 1) {
                continue;
            }
            auto p_it = name_to_pos.find(pf.target_func);
            if (p_it == name_to_pos.end() || func_cnames[p_it->second].empty()) {
                continue;
            }
            const bool target_is_root =
                sim_funcs[p_it->second].is_output ||
                all_specs[p_it->second].placement == PlacementKind::ComputeRoot;
            if (!target_is_root) {
                continue;
            }
            const SimDim *at_d = sim_st.find_dim(pf.at_var);
            const SimDim *from_d = sim_st.find_dim(pf.from_var);
            if (!at_d || !from_d) {
                continue;
            }
            sim_st.touched = true;
            chain.push_back(".prefetch(" + func_cnames[p_it->second] + ", " +
                            vars.ref(pf.at_var, at_d->is_rvar) + ", " +
                            vars.ref(pf.from_var, from_d->is_rvar) + ", " +
                            std::to_string(pf.offset) + ", ::Halide::PrefetchBoundStrategy::NonFaulting)");
        }
    }
}

// Emits Pass 2 placement calls (`.compute_root`, `.compute_at`, `.store_at`, `.hoist_storage`, `.async`)
// for a single non-inlined `Func`. Mutates `vars` and `body_out`.
// Where `.hoist_storage(...)` is emitted for `spec` (Func position and loop var), or an empty
// var when it is not: the requested hoist must reach a loop outside the storage site.
struct EmittedHoist {
    size_t func_pos = 0;
    std::string var;
};

EmittedHoist emitted_hoist(const FuncScheduleSpec &spec,
                           const SimFunc &sf,
                           const std::map<std::string, size_t> &name_to_pos,
                           const std::vector<std::string> &func_cnames,
                           const std::vector<SimFunc> &sim_funcs,
                           const ScheduleExecutionLog *exec_log) {
    EmittedHoist h;
    if (sf.is_output || sf.is_extern || !spec.hoist_storage || spec.compute_at_var.empty()) {
        return h;
    }
    auto comp_it = name_to_pos.find(spec.compute_at_func);
    if (comp_it == name_to_pos.end() || func_cnames[comp_it->second].empty()) {
        return h;
    }
    size_t anchor_pos = comp_it->second;
    std::string anchor_name = spec.compute_at_func;
    std::string anchor_var = spec.compute_at_var;
    if (spec.placement == PlacementKind::StoreAtComputeAt) {
        if (spec.store_at_var == "__root") {
            return h;
        }
        const std::string &store_fn = spec.store_at_func.empty() ? spec.compute_at_func : spec.store_at_func;
        auto store_it = name_to_pos.find(store_fn);
        if (store_it != name_to_pos.end() && !spec.store_at_var.empty() && !func_cnames[store_it->second].empty()) {
            anchor_pos = store_it->second;
            anchor_name = store_fn;
            anchor_var = spec.store_at_var;
        }
    } else if (spec.placement != PlacementKind::ComputeAt) {
        return h;
    }
    const std::string hoist_v =
        (exec_log != nullptr &&
         exec_log->resolved_hoist_vars.count({anchor_name, anchor_var}) > 0) ?
            exec_log->resolved_hoist_vars.at({anchor_name, anchor_var}) :
            sim_funcs[anchor_pos].resolve_legal_hoist_var(anchor_var);
    if (!hoist_v.empty() && hoist_v != anchor_var) {
        h.func_pos = anchor_pos;
        h.var = hoist_v;
    }
    return h;
}

bool lookup_is_rvar(const std::string &func_name,
                    const std::string &var_name,
                    const SimFunc &sf,
                    const ScheduleExecutionLog *exec_log) {
    if (exec_log != nullptr) {
        auto it = exec_log->resolved_rvar_vars.find({func_name, var_name});
        if (it != exec_log->resolved_rvar_vars.end()) {
            return it->second;
        }
    }
    return sf.is_rvar_anywhere(var_name);
}

void emit_func_placement_cpp(const FuncScheduleSpec &spec,
                             const SimFunc &sf,
                             const std::string &fc,
                             const std::map<std::string, size_t> &name_to_pos,
                             const std::vector<std::string> &func_cnames,
                             const std::vector<SimFunc> &sim_funcs,
                             const Target &target,
                             VarSymbolTable &vars,
                             const ScheduleExecutionLog *exec_log,
                             std::ostringstream &body_out) {
    std::vector<std::string> pchain;
    if (sf.is_output) {
        pchain.emplace_back(".compute_root()");
    } else {
        switch (spec.placement) {
        case PlacementKind::ComputeInline:
            break;

        case PlacementKind::ComputeRoot:
            pchain.emplace_back(".compute_root()");
            break;

        case PlacementKind::ComputeAt: {
            auto cons_it = name_to_pos.find(spec.compute_at_func);
            if (cons_it == name_to_pos.end() || spec.compute_at_var.empty() ||
                func_cnames[cons_it->second].empty()) {
                pchain.emplace_back(".compute_root()");
                break;
            }
            const size_t cons_idx = cons_it->second;
            const std::string &cons_c = func_cnames[cons_idx];
            const SimFunc &cons_sf = sim_funcs[cons_idx];
            pchain.push_back(".compute_at(" + cons_c + ", " +
                             vars.ref(spec.compute_at_var,
                                      lookup_is_rvar(spec.compute_at_func, spec.compute_at_var, cons_sf, exec_log)) +
                             ")");
            const EmittedHoist h = emitted_hoist(spec, sf, name_to_pos, func_cnames, sim_funcs, exec_log);
            if (!h.var.empty()) {
                pchain.push_back(".hoist_storage(" + func_cnames[h.func_pos] + ", " +
                                 vars.ref(h.var,
                                          lookup_is_rvar(spec.compute_at_func, h.var, sim_funcs[h.func_pos], exec_log)) +
                                 ")");
            }
            break;
        }

        case PlacementKind::StoreAtComputeAt: {
            auto comp_it = name_to_pos.find(spec.compute_at_func);
            const std::string &store_fn = spec.store_at_func.empty() ? spec.compute_at_func : spec.store_at_func;
            auto store_it = name_to_pos.find(store_fn);
            if (comp_it == name_to_pos.end() || spec.compute_at_var.empty() ||
                func_cnames[comp_it->second].empty()) {
                pchain.emplace_back(".compute_root()");
                break;
            }
            const size_t comp_idx = comp_it->second;
            const std::string &comp_c = func_cnames[comp_idx];
            const SimFunc &comp_sf = sim_funcs[comp_idx];
            const bool has_distinct_store =
                (store_it != name_to_pos.end() && !spec.store_at_var.empty() && !func_cnames[store_it->second].empty());
            if (has_distinct_store) {
                if (spec.store_at_var == "__root") {
                    pchain.emplace_back(".store_root()");
                } else {
                    const size_t st_idx = store_it->second;
                    pchain.push_back(".store_at(" + func_cnames[st_idx] + ", " +
                                     vars.ref(spec.store_at_var,
                                              lookup_is_rvar(store_fn, spec.store_at_var, sim_funcs[st_idx], exec_log)) +
                                     ")");
                }
            }
            pchain.push_back(".compute_at(" + comp_c + ", " +
                             vars.ref(spec.compute_at_var,
                                      lookup_is_rvar(spec.compute_at_func, spec.compute_at_var, comp_sf, exec_log)) +
                             ")");

            const EmittedHoist h = emitted_hoist(spec, sf, name_to_pos, func_cnames, sim_funcs, exec_log);
            if (!h.var.empty()) {
                const std::string &anc_name = has_distinct_store ? store_fn : spec.compute_at_func;
                pchain.push_back(".hoist_storage(" + func_cnames[h.func_pos] + ", " +
                                 vars.ref(h.var,
                                          lookup_is_rvar(anc_name, h.var, sim_funcs[h.func_pos], exec_log)) +
                                 ")");
            } else if (spec.async_producer && !spec.hoist_storage && !target.has_gpu_feature() &&
                       has_distinct_store && spec.fold_storage.has_value() && !sf.is_extern) {
                pchain.emplace_back(".async()");
            }
            break;
        }
        }
    }

    if (!pchain.empty()) {
        body_out << fc;
        for (const auto &c : pchain) {
            body_out << "\n    " << c;
        }
        body_out << ";\n";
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

// Per-tree state shared by the stages of `emit_schedule_source`. Funcs are indexed by their
// position in `tree.funcs`.
struct EmitContext {
    const ScheduleTree &tree;
    const Target &target;
    const ScheduleExecutionLog *exec_log = nullptr;
    std::vector<size_t> rev_order;  // Reverse topological order (descending `func_index`)
    std::vector<const FuncNode *> dag_nodes;
    std::map<std::string, size_t> name_to_pos;
    std::vector<bool> need_func;  // Funcs that need a `Func` handle in the emitted source
    std::set<std::string> used_identifiers;
    std::vector<std::string> func_cnames;
    std::vector<SimFunc> sim_funcs;
    std::map<std::string, std::string> pure_var_accessors;
    std::map<std::string, std::string> rvar_accessors;
    VarSymbolTable vars;

    EmitContext(const ScheduleTree &tree,
                const FuncGraphInfo &dag,
                const Target &target,
                const ScheduleExecutionLog *exec_log)
        : tree(tree), target(target), exec_log(exec_log) {
        const size_t n = tree.funcs.size();
        rev_order.resize(n);
        for (size_t i = 0; i < n; ++i) {
            rev_order[i] = i;
        }
        std::stable_sort(rev_order.begin(), rev_order.end(), [&](size_t a, size_t b) {
            return tree.funcs[a].func_index > tree.funcs[b].func_index;
        });
        dag_nodes.resize(n, nullptr);
        for (size_t i = 0; i < n; ++i) {
            dag_nodes[i] = lookup_func_graph_node(dag, tree.funcs[i]);
            if (!tree.funcs[i].func_name.empty()) {
                name_to_pos.emplace(tree.funcs[i].func_name, i);
            }
        }
        need_func.resize(n, false);
        func_cnames.resize(n);
        sim_funcs.resize(n);
        vars.used_identifiers = &used_identifiers;
    }

    bool is_output(size_t idx) const {
        return dag_nodes[idx] && dag_nodes[idx]->is_output;
    }

    void mark_needed(const std::string &name) {
        if (!name.empty()) {
            if (auto it = name_to_pos.find(name); it != name_to_pos.end()) {
                need_func[it->second] = true;
            }
        }
    }
};

// Marks every Func that is scheduled (not inlined), an output, or owns virtual nodes, plus every
// Func those refer to (placement anchors, `compute_with` peers, virtual-node anchors and
// consumers, prefetch targets).
void collect_needed_funcs(EmitContext &ctx) {
    const auto &funcs = ctx.tree.funcs;
    for (size_t i = 0; i < funcs.size(); ++i) {
        if (funcs[i].placement != PlacementKind::ComputeInline || ctx.is_output(i) ||
            !funcs[i].stagings.empty()) {
            ctx.need_func[i] = true;
        }
    }
    for (size_t i = 0; i < funcs.size(); ++i) {
        if (!ctx.need_func[i]) {
            continue;
        }
        const auto &spec = funcs[i];
        for (const std::string *ref_name :
             {&spec.compute_at_func, &spec.store_at_func, &spec.compute_with_func}) {
            ctx.mark_needed(*ref_name);
        }
        for (const StagingSpec &vn : spec.stagings) {
            ctx.mark_needed(vn.anchor_func);
            ctx.mark_needed(vn.compute_with_peer_func);
            for (const std::string &cn : vn.consumer_funcs) {
                ctx.mark_needed(cn);
            }
        }
        for (const StageScheduleSpec &st : spec.stages) {
            for (const PrefetchSpec &pf : st.prefetches) {
                ctx.mark_needed(pf.target_func);
            }
        }
    }
}

// Writes `Func <name> = pipeline.get_func(i);` for every needed Func, allocating its C++ name.
// Returns false when no Func is needed.
bool declare_funcs(EmitContext &ctx, std::ostringstream &func_decls_out) {
    bool any_func_declared = false;
    for (size_t idx : ctx.rev_order) {
        if (!ctx.need_func[idx]) {
            continue;
        }
        const auto &spec = ctx.tree.funcs[idx];
        const std::string raw_name = !spec.func_name.empty() ?
                                         spec.func_name :
                                         (ctx.dag_nodes[idx] ? ctx.dag_nodes[idx]->name : ("func_" + std::to_string(spec.func_index)));
        ctx.func_cnames[idx] = allocate_unique_identifier(raw_name, "f", ctx.used_identifiers);
        func_decls_out << "Func " << ctx.func_cnames[idx] << " = pipeline.get_func(" << spec.func_index << ");\n";
        any_func_declared = true;
    }
    return any_func_declared;
}

// Writes the explanation comments for inlined Funcs: one shared line listing the plainly inlined
// ones, then one comment per Func inlined by the recompute-or-store cost model.
void emit_inline_summary(const EmitContext &ctx, std::ostringstream &body_out) {
    std::vector<std::string> inlined_explained;
    std::ostringstream costed_inline_out;
    for (size_t idx : ctx.rev_order) {
        const FuncScheduleSpec &spec = ctx.tree.funcs[idx];
        if (spec.placement == PlacementKind::ComputeInline && !spec.reason.empty() &&
            !ctx.is_output(idx) && spec.stagings.empty()) {
            // Funcs inlined by the recompute-or-store cost model get their own cost comparison.
            if (ctx.dag_nodes[idx] && ctx.dag_nodes[idx]->prefer_inline) {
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
        emit_reason_comment("Inlined", "recomputed inside their consumers where used, with no buffer: " + list + ".",
                            body_out);
    }
    body_out << costed_inline_out.str();
}

// Pass 0: Emit clean unsplit `Func::clone_in` declarations before Pass 1 mutates producer stage
// splits. Returns the clone C++ names per Func, aligned with its `stagings`.
std::vector<std::vector<std::string>> emit_virtual_clone_decls(EmitContext &ctx, std::ostringstream &body_out) {
    std::vector<std::vector<std::string>> clone_cnames(ctx.tree.funcs.size());
    for (size_t idx : ctx.rev_order) {
        if (!ctx.need_func[idx] || ctx.sim_funcs[idx].is_extern) {
            continue;
        }
        clone_cnames[idx] = emit_clone_decls_cpp(
            ctx.tree.funcs[idx], ctx.func_cnames[idx], ctx.sim_funcs[idx].is_extern,
            ctx.name_to_pos, ctx.func_cnames, ctx.used_identifiers, body_out);
    }
    return clone_cnames;
}

// Pass 1 for one Func: storage layout, rfactor, loop reshaping, bindings, and guards.
std::string emit_pass1_func(EmitContext &ctx, size_t idx) {
    const FuncScheduleSpec &spec = ctx.tree.funcs[idx];
    SimFunc &sf = ctx.sim_funcs[idx];
    const std::string &fc = ctx.func_cnames[idx];
    std::ostringstream func_out;

    const std::vector<std::string> func_storage_chain =
        build_func_storage_chain_cpp(spec, sf, ctx.target, ctx.vars);
    bool stage0_merged_storage = false;

    if (!sf.is_extern) {
        for (const auto &st : spec.stages) {
            SimStage *sim_st = sf.find_stage(st.stage_index);
            if (!sim_st) {
                continue;
            }
            const std::string stage_expr = (st.stage_index == 0) ?
                                               fc :
                                               (fc + ".update(" + std::to_string(st.stage_index - 1) + ")");
            emit_stage_rfactor_cpp(spec, st, sf, *sim_st, fc, stage_expr, ctx.target, ctx.vars, func_out);

            std::vector<std::string> chain;
            if (st.stage_index == 0 && !stage0_merged_storage) {
                chain = func_storage_chain;
                stage0_merged_storage = true;
            }
            append_stage_reshaping_and_bindings_cpp(
                spec, st, *sim_st, ctx.name_to_pos, ctx.func_cnames, ctx.tree.funcs, ctx.sim_funcs, ctx.target,
                ctx.vars, chain);
            if (!chain.empty()) {
                func_out << stage_expr;
                for (const auto &c : chain) {
                    func_out << "\n    " << c;
                }
                func_out << ";\n";
            }
        }

        bool any_touched = false;
        for (const auto &sim_st : sf.stages) {
            any_touched = any_touched || sim_st.touched;
        }
        if (any_touched) {
            for (auto &sim_st : sf.stages) {
                if (sim_st.stage_index >= 1 && !sim_st.touched) {
                    sim_st.touched = true;
                    func_out << fc << ".update(" << (sim_st.stage_index - 1) << ").unscheduled();\n";
                }
            }
        }
    }

    if (!stage0_merged_storage && !func_storage_chain.empty()) {
        func_out << fc;
        for (const auto &c : func_storage_chain) {
            func_out << "\n    " << c;
        }
        func_out << ";\n";
    }
    emit_synthesized_guards_cpp(spec, fc, sf.is_output, sf.is_extern, func_out);
    return func_out.str();
}

// `spec.reason`, extended with where its buffer is hoisted when Pass 2 emits `.hoist_storage`.
std::string reason_with_hoist(const EmitContext &ctx, size_t idx) {
    std::string reason = ctx.tree.funcs[idx].reason;
    const EmittedHoist h = emitted_hoist(
        ctx.tree.funcs[idx], ctx.sim_funcs[idx], ctx.name_to_pos, ctx.func_cnames, ctx.sim_funcs, ctx.exec_log);
    if (!reason.empty() && !h.var.empty()) {
        reason += " Its buffer is allocated once per " + ctx.func_cnames[h.func_pos] + "." + h.var +
                  " iteration and reused.";
    }
    return reason;
}

// Pass 1: storage layout, rfactor, loop reshaping, and bindings (reverse topological order).
// Each Func's reason comment is written once every Func's loop structure is final, so the
// hoisting it describes is exactly what Pass 2 emits. Returns which Funcs got a comment.
std::vector<bool> emit_pass1(EmitContext &ctx, std::ostringstream &body_out) {
    std::vector<std::pair<size_t, std::string>> pass1_out;
    for (size_t idx : ctx.rev_order) {
        if (!ctx.need_func[idx]) {
            continue;
        }
        if (ctx.tree.funcs[idx].placement == PlacementKind::ComputeInline && !ctx.sim_funcs[idx].is_output) {
            continue;
        }
        std::string text = emit_pass1_func(ctx, idx);
        if (!text.empty()) {
            pass1_out.emplace_back(idx, std::move(text));
        }
    }

    std::vector<bool> commented(ctx.tree.funcs.size(), false);
    for (const auto &[idx, text] : pass1_out) {
        commented[idx] = emit_reason_comment(ctx.func_cnames[idx], reason_with_hoist(ctx, idx), body_out);
        body_out << text;
    }
    return commented;
}

// Pass 2: placement, hoist_storage, and async (reverse topological order).
void emit_pass2(EmitContext &ctx, std::vector<bool> &commented, std::ostringstream &body_out) {
    for (size_t idx : ctx.rev_order) {
        if (!ctx.need_func[idx]) {
            continue;
        }
        std::ostringstream func_out;
        emit_func_placement_cpp(
            ctx.tree.funcs[idx], ctx.sim_funcs[idx], ctx.func_cnames[idx],
            ctx.name_to_pos, ctx.func_cnames, ctx.sim_funcs, ctx.target, ctx.vars, ctx.exec_log, func_out);
        if (!func_out.str().empty() && !commented[idx]) {
            commented[idx] = emit_reason_comment(ctx.func_cnames[idx], reason_with_hoist(ctx, idx), body_out);
        }
        body_out << func_out.str();
    }
}

// Sibling `compute_with` directives (reverse topological order).
void emit_compute_with(EmitContext &ctx, std::ostringstream &body_out) {
    for (size_t idx : ctx.rev_order) {
        if (!ctx.need_func[idx]) {
            continue;
        }
        const FuncScheduleSpec &spec = ctx.tree.funcs[idx];
        const SimFunc &sf = ctx.sim_funcs[idx];
        if (spec.placement == PlacementKind::ComputeInline ||
            spec.compute_with_func.empty() ||
            spec.compute_with_var.empty() ||
            spec.compute_with_func == spec.func_name ||
            sf.is_extern) {
            continue;
        }
        auto peer_it = ctx.name_to_pos.find(spec.compute_with_func);
        if (peer_it == ctx.name_to_pos.end() ||
            ctx.func_cnames[peer_it->second].empty() ||
            ctx.sim_funcs[peer_it->second].is_extern) {
            continue;
        }
        const SimStage *s0 = sf.find_stage(0);
        const bool is_rv = s0 && s0->find_dim(spec.compute_with_var) && s0->find_dim(spec.compute_with_var)->is_rvar;
        body_out << ctx.func_cnames[idx] << "\n    .compute_with(" << ctx.func_cnames[peer_it->second]
                 << ", " << ctx.vars.ref(spec.compute_with_var, is_rv);
        if (spec.compute_with_align != LoopAlignStrategy::Auto) {
            body_out << ", " << loop_align_cpp(spec.compute_with_align);
        }
        body_out << ");\n";
    }
}

// Virtual nodes (`.in()` wrappers and `clone_in` clones), after all base directives.
void emit_stagings(EmitContext &ctx,
                   const std::vector<std::vector<std::string>> &clone_cnames,
                   std::ostringstream &body_out) {
    auto resolve_hoist_var = [&](const std::string &anc_name, const std::string &anchor_var) -> std::string {
        if (ctx.exec_log != nullptr) {
            auto hit = ctx.exec_log->resolved_hoist_vars.find({anc_name, anchor_var});
            if (hit != ctx.exec_log->resolved_hoist_vars.end()) {
                return hit->second;
            }
        }
        auto it = ctx.name_to_pos.find(anc_name);
        if (it == ctx.name_to_pos.end()) {
            return anchor_var;
        }
        return ctx.sim_funcs[it->second].resolve_legal_hoist_var(anchor_var);
    };
    for (size_t idx : ctx.rev_order) {
        if (!ctx.need_func[idx]) {
            continue;
        }
        emit_staging_cpp(
            ctx.tree.funcs[idx], ctx.func_cnames[idx], ctx.sim_funcs[idx].is_extern,
            clone_cnames[idx], ctx.name_to_pos, ctx.func_cnames, ctx.target, body_out, resolve_hoist_var);
    }
}

// Resolves `vn.consumer_funcs` (other than `self_name`) to declared `.schedule.h` Func names.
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

std::string sanitize_ident(const std::string &raw,
                           const char *prefix,
                           std::set<std::string> &used) {
    std::string base;
    for (char ch : raw) {
        const unsigned char c = static_cast<unsigned char>(ch);
        base.push_back((std::isalnum(c) || ch == '_') ? ch : '_');
    }
    if (base.empty() || std::isdigit(static_cast<unsigned char>(base[0])) || base[0] == '_') {
        base = std::string(prefix) + "_" + base;
    }
    std::string cand = base;
    int suffix = 1;
    while (used.count(cand) > 0) {
        cand = base + "_" + std::to_string(suffix++);
    }
    used.insert(cand);
    return cand;
}

// Schedules a cooperative GPU or vectorized CPU wrapper `wrap` using `(bx, by, vec_lanes, align_modulus)`.
// Objective: Coalesces 128-bit/256-bit global->shared/L1 loads across all active threads/lanes.

// `.schedule.h` text of `schedule_wrapper_tiling` applied to the wrapper or clone `wname`.
void emit_wrapper_tiling_cpp(const std::string &wname,
                             const StagingSpec &vn,
                             const Target &target,
                             std::ostringstream &body_out) {
    body_out << "    const auto pg_va = " << wname << ".args();\n";
    if (vn.align_modulus > 0) {
        body_out << "    if (!pg_va.empty()) { " << wname << ".align_storage(pg_va[0], "
                 << vn.align_modulus << "); }\n";
    }
    const int vec_w = (std::max)(1, vn.vec_lanes);
    if (!target.has_gpu_feature()) {
        if (vec_w >= 2) {
            body_out << "    if (!pg_va.empty()) {\n"
                     << "        Var pg_vg_xo(\"pg_vg_xo\"), pg_vg_xi(\"pg_vg_xi\");\n"
                     << "        " << wname << ".split(pg_va[0], pg_vg_xo, pg_vg_xi, " << vec_w
                     << ", TailStrategy::GuardWithIf).vectorize(pg_vg_xi);\n"
                     << "    }\n";
        }
        return;
    }
    const int bx = (std::max)(2, vn.bx);
    const int by = (std::max)(1, vn.by);
    body_out << "    if (pg_va.size() >= 3) {\n"
             << "        Var pg_vg_cur = pg_va[0];\n";
    if (vec_w >= 2) {
        body_out << "        Var pg_vg_xo(\"pg_vg_xo\"), pg_vg_xv(\"pg_vg_xv\");\n"
                 << "        " << wname << ".split(pg_va[0], pg_vg_xo, pg_vg_xv, " << vec_w
                 << ", TailStrategy::GuardWithIf);\n"
                 << "        pg_vg_cur = pg_vg_xo;\n";
    }
    body_out << "        for (size_t pg_d = 1; pg_d < pg_va.size(); ++pg_d) {\n"
             << "            Var pg_vg_nf(\"pg_vg_f\" + std::to_string(pg_d));\n"
             << "            " << wname << ".fuse(pg_vg_cur, pg_va[pg_d], pg_vg_nf);\n"
             << "            pg_vg_cur = pg_vg_nf;\n"
             << "        }\n"
             << "        Var pg_vg_fo(\"pg_vg_fo\"), pg_vg_xi(\"pg_vg_xi\");\n"
             << "        " << wname << ".split(pg_vg_cur, pg_vg_fo, pg_vg_xi, " << bx
             << ", TailStrategy::GuardWithIf);\n";
    if (by >= 2) {
        body_out << "        Var pg_vg_fo2(\"pg_vg_fo2\"), pg_vg_yi(\"pg_vg_yi\");\n"
                 << "        " << wname << ".split(pg_vg_fo, pg_vg_fo2, pg_vg_yi, " << by
                 << ", TailStrategy::GuardWithIf);\n";
        if (vec_w >= 2) {
            body_out << "        " << wname
                     << ".reorder(pg_vg_xv, pg_vg_fo2, pg_vg_xi, pg_vg_yi).vectorize(pg_vg_xv).gpu_threads(pg_vg_xi).gpu_threads(pg_vg_yi);\n";
        } else {
            body_out << "        " << wname
                     << ".reorder(pg_vg_fo2, pg_vg_xi, pg_vg_yi).gpu_threads(pg_vg_xi).gpu_threads(pg_vg_yi);\n";
        }
    } else {
        if (vec_w >= 2) {
            body_out << "        " << wname
                     << ".reorder(pg_vg_xv, pg_vg_fo, pg_vg_xi).vectorize(pg_vg_xv).gpu_threads(pg_vg_xi);\n";
        } else {
            body_out << "        " << wname
                     << ".reorder(pg_vg_fo, pg_vg_xi).gpu_threads(pg_vg_xi);\n";
        }
    }
    if (vec_w >= 2) {
        body_out << "    } else if (pg_va.size() == 1) {\n"
                 << "        Var pg_vg_xo(\"pg_vg_xo\"), pg_vg_xvec(\"pg_vg_xvec\"), pg_vg_xi(\"pg_vg_xi\"), pg_vg_xv(\"pg_vg_xv\");\n"
                 << "        " << wname << ".split(pg_va[0], pg_vg_xo, pg_vg_xvec, " << (bx * vec_w)
                 << ", TailStrategy::GuardWithIf).split(pg_vg_xvec, pg_vg_xi, pg_vg_xv, " << vec_w
                 << ", TailStrategy::GuardWithIf).reorder(pg_vg_xv, pg_vg_xo, pg_vg_xi).vectorize(pg_vg_xv).gpu_threads(pg_vg_xi);\n";
        if (vn.unroll_outer >= 2) {
            body_out << "        " << wname << ".unroll(pg_vg_xo, " << vn.unroll_outer << ", TailStrategy::GuardWithIf);\n";
        }
        body_out << "    } else if (pg_va.size() == 2) {\n"
                 << "        Var pg_vg_xo(\"pg_vg_xo\"), pg_vg_xvec(\"pg_vg_xvec\"), pg_vg_xi(\"pg_vg_xi\"), pg_vg_xv(\"pg_vg_xv\");\n"
                 << "        " << wname << ".split(pg_va[0], pg_vg_xo, pg_vg_xvec, " << (bx * vec_w)
                 << ", TailStrategy::GuardWithIf).split(pg_vg_xvec, pg_vg_xi, pg_vg_xv, " << vec_w
                 << ", TailStrategy::ShiftInwards);\n";
        if (by >= 2) {
            body_out << "        Var pg_vg_yo(\"pg_vg_yo\"), pg_vg_yi(\"pg_vg_yi\");\n"
                     << "        " << wname << ".split(pg_va[1], pg_vg_yo, pg_vg_yi, " << by
                     << ", TailStrategy::GuardWithIf);\n";
        }
        body_out << "        std::vector<::Halide::VarOrRVar> pg_vo = {pg_vg_xv};\n"
                 << "        for (size_t pg_d = 2; pg_d < pg_va.size(); ++pg_d) { pg_vo.emplace_back(pg_va[pg_d]); }\n"
                 << "        pg_vo.emplace_back(pg_vg_xo);\n";
        if (by >= 2) {
            body_out << "        pg_vo.emplace_back(pg_vg_yo);\n"
                     << "        pg_vo.emplace_back(pg_vg_xi); pg_vo.emplace_back(pg_vg_yi);\n"
                     << "        " << wname << ".reorder(pg_vo).vectorize(pg_vg_xv).gpu_threads(pg_vg_xi).gpu_threads(pg_vg_yi);\n";
            if (vn.unroll_outer >= 2) {
                body_out << "        " << wname << ".unroll(pg_vg_yo, " << vn.unroll_outer << ", TailStrategy::GuardWithIf);\n";
            }
        } else {
            body_out << "        pg_vo.emplace_back(pg_vg_xi); pg_vo.emplace_back(pg_va[1]);\n"
                     << "        " << wname << ".reorder(pg_vo).vectorize(pg_vg_xv).gpu_threads(pg_vg_xi).gpu_threads(pg_va[1]);\n";
        }
        body_out << "    }\n";
    } else {
        body_out << "    } else if (pg_va.size() == 1) {\n"
                 << "        Var pg_vg_xo(\"pg_vg_xo\"), pg_vg_xi(\"pg_vg_xi\");\n"
                 << "        " << wname << ".split(pg_va[0], pg_vg_xo, pg_vg_xi, " << bx
                 << ", TailStrategy::GuardWithIf).reorder(pg_vg_xo, pg_vg_xi).gpu_threads(pg_vg_xi);\n"
                 << "    } else if (pg_va.size() == 2) {\n"
                 << "        Var pg_vg_xo(\"pg_vg_xo\"), pg_vg_xi(\"pg_vg_xi\");\n"
                 << "        " << wname << ".split(pg_va[0], pg_vg_xo, pg_vg_xi, " << bx
                 << ", TailStrategy::GuardWithIf);\n";
        if (by >= 2) {
            body_out << "        Var pg_vg_yo(\"pg_vg_yo\"), pg_vg_yi(\"pg_vg_yi\");\n"
                     << "        " << wname << ".split(pg_va[1], pg_vg_yo, pg_vg_yi, " << by
                     << ", TailStrategy::GuardWithIf);\n";
        }
        body_out << "        std::vector<::Halide::VarOrRVar> pg_vo;\n"
                 << "        for (size_t pg_d = 2; pg_d < pg_va.size(); ++pg_d) { pg_vo.emplace_back(pg_va[pg_d]); }\n"
                 << "        pg_vo.emplace_back(pg_vg_xo);\n";
        if (by >= 2) {
            body_out << "        pg_vo.emplace_back(pg_vg_yo);\n"
                     << "        pg_vo.emplace_back(pg_vg_xi); pg_vo.emplace_back(pg_vg_yi);\n"
                     << "        " << wname << ".reorder(pg_vo).gpu_threads(pg_vg_xi).gpu_threads(pg_vg_yi);\n";
        } else {
            body_out << "        pg_vo.emplace_back(pg_vg_xi); pg_vo.emplace_back(pg_va[1]);\n"
                     << "        " << wname << ".reorder(pg_vo).gpu_threads(pg_vg_xi).gpu_threads(pg_va[1]);\n";
        }
        body_out << "    }\n";
    }
}

// `.schedule.h` text for `wname.compute_at(anc_c, var)` that decides at schedule-application
// time whether `var` is a Var or an RVar of `anc_c`'s update stages.
void emit_compute_at_rvar_probe_cpp(const std::string &wname,
                                    const std::string &anc_c,
                                    const std::string &var,
                                    std::ostringstream &body_out) {
    body_out << "    {\n"
             << "        bool pg_is_rv = false;\n"
             << "        for (int pg_u = 0; pg_u < " << anc_c << ".num_update_definitions(); ++pg_u) {\n"
             << "            for (const auto &pg_d : " << anc_c << ".update(pg_u).get_schedule().dims()) {\n"
             << "                if (pg_d.var == \"" << var << "\" || "
             << "(pg_d.var.size() > " << (var.size() + 1)
             << " && pg_d.var.substr(pg_d.var.size() - " << (var.size() + 1)
             << ") == \"." << var << "\")) { pg_is_rv = pg_d.is_rvar(); }\n"
             << "            }\n"
             << "        }\n"
             << "        if (pg_is_rv) { " << wname << ".compute_at(" << anc_c << ", RVar(\"" << var << "\")); }\n"
             << "        else { " << wname << ".compute_at(" << anc_c << ", Var(\"" << var << "\")); }\n"
             << "    }\n";
}

// `.schedule.h` text of the `store_in` / `store_at` part of `place_wrapper`.
void emit_wrapper_storage_cpp(const std::string &wname,
                              const std::string &anc_c,
                              const StagingSpec &vn,
                              std::ostringstream &body_out) {
    if (vn.memory_type != MemoryType::Auto) {
        body_out << "    " << wname << ".store_in(" << memory_type_cpp(vn.memory_type) << ");\n";
    }
    if (!vn.store_at_var.empty()) {
        if (vn.store_at_var == "__root") {
            body_out << "    " << wname << ".store_root();\n";
        } else {
            body_out << "    " << wname << ".store_at(" << anc_c << ", Var(\"" << vn.store_at_var << "\"));\n";
        }
    }
}

// `.schedule.h` text of the `hoist_storage` part of `place_wrapper`.
void emit_wrapper_hoist_cpp(const std::string &wname,
                            const std::string &anc_c,
                            const std::string &anchor_func,
                            const StagingSpec &vn,
                            const HoistVarResolver &resolve_hoist_var,
                            std::ostringstream &body_out) {
    if (!vn.hoist_storage || vn.memory_type == MemoryType::Stack ||
        vn.memory_type == MemoryType::Register || !resolve_hoist_var) {
        return;
    }
    const std::string &hoist_base = vn.store_at_var.empty() ? vn.compute_at_var : vn.store_at_var;
    const std::string hoist_v = resolve_hoist_var(anchor_func, hoist_base);
    if (!hoist_v.empty() && hoist_v != vn.compute_at_var) {
        body_out << "    " << wname << ".hoist_storage(" << anc_c << ", Var(\"" << hoist_v << "\"));\n";
    }
}

// `.schedule.h` text of `apply_self_wrap_root_gpu_scatter`, inside `if (!pg_swa.empty()) {`.
void emit_self_wrap_root_gpu_scatter_cpp(const std::string &fc, const StagingSpec &vn, std::ostringstream &body_out) {
    const int x_tile = (std::max)(1, vn.scatter_x_tile);
    const int s_dim = vn.scatter_dim;
    const int z_thr = (std::max)(kSelfWrapMinScatterThreads, vn.bx);
    const std::string mt = memory_type_cpp(
        vn.memory_type != MemoryType::Auto ? vn.memory_type : MemoryType::GPUShared);
    body_out << "        if (pg_swa.size() >= 3 && " << s_dim << " < static_cast<int>(pg_swa.size())) {\n"
             << "            Var pg_sw_xo(\"pg_sw_xo\"), pg_sw_xi(\"pg_sw_xi\"), pg_sw_zo(\"pg_sw_zo\"), pg_sw_zi(\"pg_sw_zi\");\n"
             << "            pg_sw.split(pg_swa[0], pg_sw_xo, pg_sw_xi, " << x_tile << ", TailStrategy::GuardWithIf)\n"
             << "                 .split(pg_swa[" << s_dim << "], pg_sw_zo, pg_sw_zi, " << z_thr << ", TailStrategy::GuardWithIf);\n"
             << "            Var pg_cur = pg_sw_xo;\n"
             << "            for (size_t pg_d = 1; pg_d < pg_swa.size(); ++pg_d) {\n"
             << "                if (static_cast<int>(pg_d) == " << s_dim << " || (pg_d + 1 == pg_swa.size() && pg_swa.size() >= 4)) { continue; }\n"
             << "                Var pg_nxt(\"pg_sw_bz_\" + std::to_string(pg_d));\n"
             << "                pg_sw.fuse(pg_cur, pg_swa[pg_d], pg_nxt);\n"
             << "                pg_cur = pg_nxt;\n"
             << "            }\n"
             << "            std::vector<::Halide::VarOrRVar> pg_swo = {pg_sw_xi, pg_sw_zi, pg_sw_zo};\n"
             << "            if (pg_swa.size() >= 4 && " << s_dim << " != static_cast<int>(pg_swa.size()) - 1) { pg_swo.emplace_back(pg_swa.back()); }\n"
             << "            pg_swo.push_back(pg_cur);\n"
             << "            pg_sw.reorder(pg_swo).gpu_threads(pg_sw_xi).gpu_threads(pg_sw_zi).gpu_blocks(pg_cur);\n"
             << "            " << fc << ".store_in(" << mt << ").compute_at(pg_sw, pg_cur);\n"
             << "        }\n";
}

// `.schedule.h` text of `apply_self_wrap_root_gpu`, inside `if (!pg_swa.empty()) {`.
void emit_self_wrap_root_gpu_cpp(const std::string &fc, const StagingSpec &vn, std::ostringstream &body_out) {
    const int vec_w = (std::max)(1, vn.vec_lanes);
    const int threads = (std::max)(kSelfWrapMinGpuThreads, vn.bx);
    const std::string mt = memory_type_cpp(
        vn.memory_type != MemoryType::Auto ? vn.memory_type : MemoryType::GPUShared);
    if (vec_w >= 2) {
        body_out << "        Var pg_sw_xo(\"pg_sw_xo\"), pg_sw_xvec(\"pg_sw_xvec\"), pg_sw_xi(\"pg_sw_xi\"), pg_sw_xv(\"pg_sw_xv\");\n"
                 << "        pg_sw.split(pg_swa[0], pg_sw_xo, pg_sw_xvec, " << (threads * vec_w)
                 << ", TailStrategy::GuardWithIf).split(pg_sw_xvec, pg_sw_xi, pg_sw_xv, " << vec_w
                 << ", TailStrategy::GuardWithIf);\n"
                 << "        std::vector<::Halide::VarOrRVar> pg_swo = {pg_sw_xv, pg_sw_xo, pg_sw_xi};\n"
                 << "        if (pg_swa.size() == 1) { pg_swo = {pg_sw_xv, pg_sw_xi, pg_sw_xo}; }\n"
                 << "        for (size_t pg_d = 1; pg_d < pg_swa.size(); ++pg_d) { pg_swo.emplace_back(pg_swa[pg_d]); }\n"
                 << "        pg_sw.reorder(pg_swo).vectorize(pg_sw_xv).gpu_threads(pg_sw_xi);\n";
    } else {
        body_out << "        Var pg_sw_xo(\"pg_sw_xo\"), pg_sw_xi(\"pg_sw_xi\");\n"
                 << "        pg_sw.split(pg_swa[0], pg_sw_xo, pg_sw_xi, " << threads
                 << ", TailStrategy::GuardWithIf);\n"
                 << "        std::vector<::Halide::VarOrRVar> pg_swo = {pg_sw_xo, pg_sw_xi};\n"
                 << "        if (pg_swa.size() == 1) { pg_swo = {pg_sw_xi, pg_sw_xo}; }\n"
                 << "        for (size_t pg_d = 1; pg_d < pg_swa.size(); ++pg_d) { pg_swo.emplace_back(pg_swa[pg_d]); }\n"
                 << "        pg_sw.reorder(pg_swo).gpu_threads(pg_sw_xi);\n";
    }
    body_out << "        if (pg_swa.size() == 1) {\n"
             << "            pg_sw.gpu_blocks(pg_sw_xo);\n"
             << "            " << fc << ".store_in(" << mt << ").compute_at(pg_sw, pg_sw_xo);\n"
             << "        } else if (pg_swa.size() == 2) {\n"
             << "            pg_sw.gpu_blocks(pg_swa[1]);\n"
             << "            " << fc << ".store_in(" << mt << ").compute_at(pg_sw, pg_swa[1]);\n"
             << "        } else {\n"
             << "            Var pg_cur = pg_swa[1];\n"
             << "            for (size_t pg_d = 2; pg_d < pg_swa.size(); ++pg_d) {\n"
             << "                Var pg_nxt(\"pg_sw_bz_\" + std::to_string(pg_d));\n"
             << "                pg_sw.fuse(pg_cur, pg_swa[pg_d], pg_nxt);\n"
             << "                pg_cur = pg_nxt;\n"
             << "            }\n"
             << "            pg_sw.gpu_blocks(pg_cur);\n"
             << "            " << fc << ".store_in(" << mt << ").compute_at(pg_sw, pg_cur);\n"
             << "        }\n";
}

// `.schedule.h` text of `apply_self_wrap_root_cpu`, inside `if (!pg_swa.empty()) {`.
void emit_self_wrap_root_cpu_cpp(const std::string &fc, const StagingSpec &vn, std::ostringstream &body_out) {
    const int vec_w = (std::max)(1, vn.vec_lanes);
    const std::string mt = memory_type_cpp(
        vn.memory_type != MemoryType::Auto ? vn.memory_type : MemoryType::Stack);
    body_out << "        Var pg_sw_xo(\"pg_sw_xo\"), pg_sw_xi(\"pg_sw_xi\");\n";
    if (vec_w >= 2) {
        body_out << "        pg_sw.split(pg_swa[0], pg_sw_xo, pg_sw_xi, " << vec_w
                 << ", TailStrategy::GuardWithIf).vectorize(pg_sw_xi);\n";
    }
    body_out << "        if (pg_swa.size() >= 2) {\n";
    if (vn.by >= 2) {
        body_out << "            Var pg_sw_yo(\"pg_sw_yo\"), pg_sw_yi(\"pg_sw_yi\");\n"
                 << "            pg_sw.split(pg_swa.back(), pg_sw_yo, pg_sw_yi, " << vn.by
                 << ", TailStrategy::GuardWithIf).parallel(pg_sw_yo);\n"
                 << "            " << fc << ".store_in(" << mt << ").compute_at(pg_sw, pg_sw_yi);\n";
    } else {
        body_out << "            pg_sw.parallel(pg_swa.back());\n"
                 << "            " << fc << ".store_in(" << mt << ").compute_at(pg_sw, pg_swa.back());\n";
    }
    body_out << "        } else {\n"
             << "            Var pg_pv = " << (vec_w >= 2 ? "pg_sw_xo" : "pg_swa[0]") << ";\n"
             << "            pg_sw.parallel(pg_pv);\n"
             << "            " << fc << ".store_in(" << mt << ").compute_at(pg_sw, pg_pv);\n"
             << "        }\n";
}

// `.schedule.h` text of `apply_self_wrap_root`.
void emit_self_wrap_root_cpp(const FuncScheduleSpec &spec,
                             const std::string &fc,
                             const StagingSpec &vn,
                             const std::map<std::string, size_t> &name_to_pos,
                             const std::vector<std::string> &func_cnames,
                             const Target &target,
                             std::ostringstream &body_out) {
    const std::vector<std::string> sw_targets =
        resolve_consumer_cnames(vn, spec.func_name, name_to_pos, func_cnames);
    std::string in_call = ".in()";
    if (sw_targets.size() == 1) {
        in_call = ".in(" + sw_targets[0] + ")";
    } else if (sw_targets.size() > 1) {
        in_call = ".in({";
        for (size_t ti = 0; ti < sw_targets.size(); ++ti) {
            if (ti > 0) in_call += ", ";
            in_call += sw_targets[ti];
        }
        in_call += "})";
    }
    if (target.has_gpu_feature() && vn.memory_type == MemoryType::Tile &&
        !vn.anchor_func.empty() && !vn.compute_at_var.empty()) {
        auto ait = name_to_pos.find(vn.anchor_func);
        if (ait != name_to_pos.end()) {
            const std::string &anc_c = func_cnames[ait->second];
            const int tn = (std::max)(1, vn.bx);
            const int tm = (std::max)(1, vn.by);
            const int tiles_n = (std::max)(1, vn.reg_unroll_x);
            const int warps = (std::max)(1, vn.unroll_outer);
            body_out << "{\n"
                     << "    Func pg_sw = " << fc << in_call << ";\n"
                     << "    const auto pg_swa = pg_sw.args();\n"
                     << "    if (pg_swa.size() >= 2) {\n"
                     << "        pg_sw.compute_at(" << anc_c << ", Var(\"" << vn.compute_at_var
                     << "\")).store_in(MemoryType::GPUShared);\n"
                     << "        Var pg_tw_xt(\"pg_tw_xt\"), pg_tw_xi(\"pg_tw_xi\"), "
                     << "pg_tw_rxo(\"pg_tw_rxo\"), pg_tw_mmxi(\"pg_tw_mmxi\"), "
                     << "pg_tw_ryo(\"pg_tw_ryo\"), pg_tw_mmyi(\"pg_tw_mmyi\");\n"
                     << "        pg_sw.split(pg_swa[0], pg_tw_xt, pg_tw_xi, " << (tn * tiles_n)
                     << ", TailStrategy::ShiftInwards)\n"
                     << "            .split(pg_tw_xi, pg_tw_rxo, pg_tw_mmxi, " << tn
                     << ", TailStrategy::ShiftInwards)\n"
                     << "            .split(pg_swa[1], pg_tw_ryo, pg_tw_mmyi, " << tm
                     << ", TailStrategy::ShiftInwards);\n"
                     << "        std::vector<::Halide::VarOrRVar> pg_two = {pg_tw_mmxi, pg_tw_mmyi, pg_tw_rxo, pg_tw_ryo, pg_tw_xt};\n"
                     << "        for (size_t pg_d = 2; pg_d < pg_swa.size(); ++pg_d) { pg_two.emplace_back(pg_swa[pg_d]); }\n"
                     << "        pg_sw.reorder(pg_two).unroll(pg_tw_rxo).unroll(pg_tw_ryo).vectorize(pg_tw_mmxi).vectorize(pg_tw_mmyi);\n";
            if (warps > 1) {
                body_out << "        pg_sw.gpu_threads(pg_tw_xt);\n";
            }
            body_out << "        " << fc << ".store_in(MemoryType::Tile).compute_at(pg_sw, pg_tw_xt);\n"
                     << "        " << fc << ".unroll(Var(\"pg_rxo\")).unroll(Var(\"pg_ryo\"));\n"
                     << "        if (" << fc << ".num_update_definitions() > 0) { " << fc
                     << ".update(0).unroll(Var(\"pg_uxo\")).unroll(Var(\"pg_uyo\")); }\n"
                     << "    }\n"
                     << "}\n";
            return;
        }
    }
    body_out << "{\n"
             << "    Func pg_sw = " << fc << in_call << ";\n"
             << "    pg_sw.compute_root();\n"
             << "    const auto pg_swa = pg_sw.args();\n"
             << "    if (!pg_swa.empty()) {\n";
    if (!target.has_gpu_feature()) {
        emit_self_wrap_root_cpu_cpp(fc, vn, body_out);
    } else if (vn.scatter_dim >= 2) {
        emit_self_wrap_root_gpu_scatter_cpp(fc, vn, body_out);
    } else {
        emit_self_wrap_root_gpu_cpp(fc, vn, body_out);
    }
    body_out << "    }\n}\n";
}

// `.schedule.h` text of `apply_register_wrapper`.
void emit_register_wrapper_cpp(const std::string &fc,
                               const StagingSpec &vn,
                               const std::vector<std::string> &target_cnames,
                               const std::string &anc_c,
                               const Target &target,
                               std::ostringstream &body_out) {
    const std::string &reg_var =
        vn.reg_compute_at_var.empty() ? vn.compute_at_var : vn.reg_compute_at_var;
    const int rvec = (std::max)(1, vn.reg_vec_lanes);
    body_out << "{\n"
             << "    Func pg_vgr = " << fc << ".in("
             << (target_cnames.size() == 1 ? target_cnames[0] : "") << ");\n";
    emit_compute_at_rvar_probe_cpp("pg_vgr", anc_c, reg_var, body_out);
    body_out << "    const auto pg_rva = pg_vgr.args();\n";
    if (target.has_gpu_feature()) {
        body_out << "    pg_vgr.store_in(MemoryType::Register);\n";
        int dim0_bound = 0;
        for (size_t d = 0; d < vn.bound_extents.size(); ++d) {
            if (vn.bound_extents[d].extent >= 1) {
                body_out << "    if (pg_rva.size() > " << d << ") { pg_vgr.bound_extent(pg_rva[" << d << "], "
                         << vn.bound_extents[d].extent << "); }\n";
                if (d == 0) {
                    dim0_bound = vn.bound_extents[d].extent;
                }
            }
        }
        if (rvec >= 2 && (dim0_bound == 0 || dim0_bound >= rvec)) {
            const char *tail_str =
                (dim0_bound > 0 && (dim0_bound % rvec) != 0) ? "TailStrategy::ShiftInwards" : "TailStrategy::RoundUp";
            body_out << "    if (!pg_rva.empty()) {\n"
                     << "        Var pg_vgr_xo(\"pg_vgr_xo\"), pg_vgr_xi(\"pg_vgr_xi\");\n"
                     << "        pg_vgr.split(pg_rva[0], pg_vgr_xo, pg_vgr_xi, " << rvec
                     << ", " << tail_str << ").vectorize(pg_vgr_xi).unroll(pg_vgr_xo);\n"
                     << "    }\n";
        } else if (!vn.bound_extents.empty() && vn.bound_extents[0].extent >= 2) {
            body_out << "    if (!pg_rva.empty()) { pg_vgr.unroll(pg_rva[0]); }\n";
        }
        for (size_t d = 1; d < vn.bound_extents.size() || (d == 1 && vn.reg_unroll_y >= 2); ++d) {
            const bool has_be_unroll =
                (d < vn.bound_extents.size() && vn.bound_extents[d].extent >= 2);
            const bool has_y_unroll = (d == 1 && vn.reg_unroll_y >= 2);
            if (has_be_unroll || has_y_unroll) {
                body_out << "    if (pg_rva.size() > " << d << ") { pg_vgr.unroll(pg_rva[" << d << "]); }\n";
            }
        }
    }
    body_out << "}\n";
}

// `.schedule.h` text of `apply_wrap_edge_register_stage`.
void emit_wrap_edge_register_stage_cpp(const StagingSpec &vn,
                                       const std::string &consumer_c,
                                       const Target &target,
                                       std::ostringstream &body_out) {
    const int rvec = (std::max)(1, vn.reg_vec_lanes);
    body_out << "    {\n"
             << "        Func pg_vgr = pg_vw.in(" << consumer_c << ");\n"
             << "        pg_vgr.compute_at(" << consumer_c << ", Var(\"" << vn.reg_compute_at_var << "\"));\n"
             << "        const auto pg_rva = pg_vgr.args();\n";
    if (!target.has_gpu_feature()) {
        body_out << "        pg_vgr.store_in(MemoryType::Stack);\n";
        if (rvec >= 2) {
            body_out << "        if (!pg_rva.empty()) { Var pg_vgr_xo(\"pg_vgr_xo\"), pg_vgr_xi(\"pg_vgr_xi\"); pg_vgr.split(pg_rva[0], pg_vgr_xo, pg_vgr_xi, "
                     << rvec << ", TailStrategy::RoundUp).vectorize(pg_vgr_xi); }\n";
        }
        if (vn.reg_unroll_y >= 2) {
            body_out << "        if (pg_rva.size() >= 2) { pg_vgr.unroll(pg_rva[1], " << vn.reg_unroll_y << ", TailStrategy::GuardWithIf); }\n";
        }
    } else if (rvec >= 2 || !vn.bound_extents.empty()) {
        body_out << "        pg_vgr.store_in(MemoryType::Register);\n";
        auto reg_bound_for_dim = [&](size_t d) -> int {
            if (d < vn.bound_extents.size() && vn.bound_extents[d].extent >= 1) {
                return vn.bound_extents[d].extent;
            }
            if (d == 0) {
                return rvec * (std::max)(1, vn.reg_unroll_x);
            }
            if (d == 1) {
                return (std::max)(1, vn.reg_unroll_y);
            }
            return 1;
        };
        for (size_t d = 0; d < vn.bound_extents.size() || d < 2; ++d) {
            const int ext = reg_bound_for_dim(d);
            if (!vn.bound_extents.empty() || d == 0 || (d == 1 && ext >= 2)) {
                body_out << "        if (pg_rva.size() > " << d << ") { pg_vgr.bound_extent(pg_rva[" << d << "], " << ext << "); }\n";
            }
        }
        const int dim0_bound = reg_bound_for_dim(0);
        if (rvec >= 2 && dim0_bound >= rvec) {
            const char *tail_str =
                (dim0_bound % rvec != 0) ? "TailStrategy::ShiftInwards" : "TailStrategy::RoundUp";
            body_out << "        if (!pg_rva.empty()) {\n"
                     << "            Var pg_vgr_xo(\"pg_vgr_xo\"), pg_vgr_xi(\"pg_vgr_xi\");\n"
                     << "            pg_vgr.split(pg_rva[0], pg_vgr_xo, pg_vgr_xi, " << rvec
                     << ", " << tail_str << ").vectorize(pg_vgr_xi).unroll(pg_vgr_xo);\n"
                     << "        }\n";
        } else if (dim0_bound >= 2) {
            body_out << "        if (!pg_rva.empty()) { pg_vgr.unroll(pg_rva[0]); }\n";
        }
        const size_t max_d = (std::max)(size_t{2}, vn.bound_extents.size());
        for (size_t d = 1; d < max_d; ++d) {
            if (reg_bound_for_dim(d) >= 2) {
                body_out << "        if (pg_rva.size() > " << d << ") { pg_vgr.unroll(pg_rva[" << d << "]); }\n";
            }
        }
    }
    body_out << "    }\n";
}

// `.schedule.h` text of `apply_wrap_edge`.
void emit_wrap_edge_cpp(const FuncScheduleSpec &spec,
                        const std::string &fc,
                        const StagingSpec &vn,
                        const std::map<std::string, size_t> &name_to_pos,
                        const std::vector<std::string> &func_cnames,
                        const Target &target,
                        const HoistVarResolver &resolve_hoist_var,
                        std::ostringstream &body_out) {
    const std::string eff_anchor = vn.effective_anchor_func();
    auto anc_it = name_to_pos.find(eff_anchor);
    if (anc_it == name_to_pos.end() || func_cnames[anc_it->second].empty() ||
        vn.compute_at_var.empty()) {
        return;
    }
    const std::vector<std::string> target_cnames =
        resolve_consumer_cnames(vn, spec.func_name, name_to_pos, func_cnames);
    if (!vn.consumer_funcs.empty() && target_cnames.empty()) {
        return;
    }
    const std::string &anc_c = func_cnames[anc_it->second];
    if (vn.memory_type == MemoryType::Register && vn.stage_loads_in_registers &&
        (target_cnames.size() == 1 || vn.consumer_funcs.empty())) {
        emit_register_wrapper_cpp(fc, vn, target_cnames, anc_c, target, body_out);
        return;
    }
    body_out << "{\n    Func pg_vw = " << fc << ".in(";
    if (target_cnames.size() == 1) {
        body_out << target_cnames[0];
    } else if (target_cnames.size() >= 2) {
        body_out << "{";
        for (size_t k = 0; k < target_cnames.size(); ++k) {
            if (k > 0) body_out << ", ";
            body_out << target_cnames[k];
        }
        body_out << "}";
    }
    body_out << ");\n";
    emit_wrapper_storage_cpp("pg_vw", anc_c, vn, body_out);
    emit_compute_at_rvar_probe_cpp("pg_vw", anc_c, vn.compute_at_var, body_out);
    if (!target.has_gpu_feature()) {
        emit_wrapper_hoist_cpp("pg_vw", anc_c, eff_anchor, vn, resolve_hoist_var, body_out);
    }
    emit_wrapper_tiling_cpp("pg_vw", vn, target, body_out);
    if (!vn.compute_with_peer_func.empty() && vn.compute_with_peer_func != spec.func_name &&
        target_cnames.size() == 1) {
        auto peer_it = name_to_pos.find(vn.compute_with_peer_func);
        if (peer_it != name_to_pos.end() && !func_cnames[peer_it->second].empty()) {
            body_out << "    {\n"
                     << "        Func pg_peer_vw = " << func_cnames[peer_it->second] << ".in(" << target_cnames[0] << ");\n"
                     << "        pg_vw.compute_with(pg_peer_vw, Var(\"pg_vg_xi\"));\n"
                     << "    }\n";
        }
    }
    if (vn.stage_loads_in_registers && !vn.reg_compute_at_var.empty() && target_cnames.size() == 1) {
        emit_wrap_edge_register_stage_cpp(vn, target_cnames[0], target, body_out);
    }
    body_out << "}\n";
}

// `.schedule.h` text of `apply_split_cone` for the clone declared as `cl_c`.
void emit_split_cone_cpp(const std::string &cl_c,
                         const StagingSpec &vn,
                         const std::map<std::string, size_t> &name_to_pos,
                         const std::vector<std::string> &func_cnames,
                         const Target &target,
                         const HoistVarResolver &resolve_hoist_var,
                         std::ostringstream &body_out) {
    const std::string eff_anchor = vn.effective_anchor_func();
    auto anc_it = name_to_pos.find(eff_anchor);
    if (anc_it == name_to_pos.end() || func_cnames[anc_it->second].empty() ||
        vn.compute_at_var.empty()) {
        return;
    }
    const std::string &anc_c = func_cnames[anc_it->second];
    body_out << "{\n";
    emit_wrapper_storage_cpp(cl_c, anc_c, vn, body_out);
    body_out << "    " << cl_c << ".compute_at(" << anc_c << ", Var(\"" << vn.compute_at_var << "\"));\n";
    emit_wrapper_hoist_cpp(cl_c, anc_c, eff_anchor, vn, resolve_hoist_var, body_out);
    emit_wrapper_tiling_cpp(cl_c, vn, target, body_out);
    body_out << "}\n";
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
        const std::string cl_c = sanitize_ident(fc + "_vclone", "pg_vcl", used_identifiers);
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

    for (size_t vi = 0; vi < spec.stagings.size(); ++vi) {
        const StagingSpec &vn = spec.stagings[vi];
        if (!staging_applies_to_target(vn, target)) {
            continue;
        }
        switch (vn.kind) {
        case StagingKind::SelfWrapRoot:
            emit_self_wrap_root_cpp(spec, fc, vn, name_to_pos, func_cnames, target, body_out);
            break;
        case StagingKind::WrapEdge:
            emit_wrap_edge_cpp(spec, fc, vn, name_to_pos, func_cnames, target, resolve_hoist_var, body_out);
            break;
        case StagingKind::SplitCone:
            if (vi < clone_cnames.size() && !clone_cnames[vi].empty()) {
                emit_split_cone_cpp(clone_cnames[vi], vn, name_to_pos, func_cnames, target,
                                    resolve_hoist_var, body_out);
            }
            break;
        case StagingKind::FactorReduction:
            break;
        }
    }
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

    EmitContext ctx(tree, dag, target, exec_log);
    collect_needed_funcs(ctx);

    std::ostringstream func_decls_out;
    if (!declare_funcs(ctx, func_decls_out)) {
        header_out << "(void)pipeline;\n(void)target;\n";
        return header_out.str();
    }

    for (size_t idx : ctx.rev_order) {
        ctx.sim_funcs[idx] = build_initial_sim_func(
            tree.funcs[idx], ctx.dag_nodes[idx], ctx.func_cnames[idx], ctx.pure_var_accessors, ctx.rvar_accessors);
    }

    std::ostringstream body_out;
    emit_inline_summary(ctx, body_out);
    const std::vector<std::vector<std::string>> clone_cnames = emit_virtual_clone_decls(ctx, body_out);
    std::vector<bool> commented = emit_pass1(ctx, body_out);
    emit_pass2(ctx, commented, body_out);
    emit_compute_with(ctx, body_out);
    emit_stagings(ctx, clone_cnames, body_out);

    std::ostringstream var_decls_out;
    emit_var_and_rvar_declarations(var_decls_out, ctx.vars.ordered_decls, ctx.pure_var_accessors,
                                   ctx.rvar_accessors);

    std::ostringstream final_out;
    final_out << header_out.str() << "(void)target;\n"
              << func_decls_out.str() << var_decls_out.str() << body_out.str();
    return final_out.str();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
