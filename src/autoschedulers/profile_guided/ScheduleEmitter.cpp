#include "ScheduleEmitter.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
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
namespace PGAS {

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

const char *tail_strategy_cpp(TailStrategy t) {
    switch (t) {
    case TailStrategy::RoundUp:
        return "TailStrategy::RoundUp";
    case TailStrategy::GuardWithIf:
        return "TailStrategy::GuardWithIf";
    case TailStrategy::PredicateLoads:
        return "TailStrategy::PredicateLoads";
    case TailStrategy::PredicateStores:
        return "TailStrategy::PredicateStores";
    case TailStrategy::ShiftInwards:
        return "TailStrategy::ShiftInwards";
    case TailStrategy::ShiftInwardsAndBlend:
        return "TailStrategy::ShiftInwardsAndBlend";
    case TailStrategy::RoundUpAndBlend:
        return "TailStrategy::RoundUpAndBlend";
    case TailStrategy::Auto:
        return "TailStrategy::Auto";
    }
    return "TailStrategy::Auto";
}

const char *memory_type_cpp(MemoryType m) {
    switch (m) {
    case MemoryType::Auto:
        return "MemoryType::Auto";
    case MemoryType::Heap:
        return "MemoryType::Heap";
    case MemoryType::Stack:
        return "MemoryType::Stack";
    case MemoryType::Register:
        return "MemoryType::Register";
    case MemoryType::GPUShared:
        return "MemoryType::GPUShared";
    case MemoryType::GPUTexture:
        return "MemoryType::GPUTexture";
    case MemoryType::LockedCache:
        return "MemoryType::LockedCache";
    case MemoryType::VTCM:
        return "MemoryType::VTCM";
    case MemoryType::Tile:
        return "MemoryType::Tile";
    case MemoryType::GPUSharedAsync:
        return "MemoryType::GPUSharedAsync";
    }
    return "MemoryType::Auto";
}

const char *align_strategy_cpp(LoopAlignStrategy a) {
    switch (a) {
    case LoopAlignStrategy::AlignStart:
        return "::Halide::LoopAlignStrategy::AlignStart";
    case LoopAlignStrategy::AlignEnd:
        return "::Halide::LoopAlignStrategy::AlignEnd";
    case LoopAlignStrategy::NoAlign:
        return "::Halide::LoopAlignStrategy::NoAlign";
    case LoopAlignStrategy::Auto:
        return "::Halide::LoopAlignStrategy::Auto";
    }
    return "::Halide::LoopAlignStrategy::Auto";
}

TailStrategy sanitize_tail_strategy(TailStrategy tail, bool is_rvar, int stage_index) {
    if (is_rvar) {
        if (tail != TailStrategy::GuardWithIf && tail != TailStrategy::Auto) {
            return TailStrategy::GuardWithIf;
        }
        return tail;
    }
    if (stage_index >= 1 && tail == TailStrategy::ShiftInwards) {
        return TailStrategy::GuardWithIf;
    }
    return tail;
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

    std::string resolve_legal_hoist_var(const std::string &anchor_var) const {
        if (anchor_var.empty() || anchor_var == "__outermost" || anchor_var == "__root") {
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
        if (chains.empty()) {
            return anchor_var;
        }
        const auto &primary = chains.front();
        for (size_t idx = primary.size(); idx > 0; --idx) {
            const std::string &cand = primary[idx - 1];
            bool in_all = true;
            for (size_t k = 1; k < chains.size(); ++k) {
                if (std::find(chains[k].begin(), chains[k].end(), cand) == chains[k].end()) {
                    in_all = false;
                    break;
                }
            }
            if (in_all) {
                return cand;
            }
        }
        return anchor_var;
    }
};

bool should_reorder_before_fuse_sim(const SimStage &stage, const StageScheduleSpec &st) {
    if (st.fuses.empty() || st.reorder_vars.size() < 2) {
        return false;
    }
    for (const auto &rv : st.reorder_vars) {
        if (rv != "__outermost" && stage.find_dim(rv) == nullptr) {
            for (const auto &fu : st.fuses) {
                if (fu.fused_var == rv) {
                    return false;
                }
            }
        }
    }
    for (const auto &fu : st.fuses) {
        for (const auto &rv : st.reorder_vars) {
            if ((fu.var1 != fu.fused_var && rv == fu.var1) ||
                (fu.var2 != fu.fused_var && rv == fu.var2)) {
                return true;
            }
        }
    }
    return false;
}

const FuncNode *lookup_dag_node(const DAGInfo &dag, const FuncScheduleSpec &spec) {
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

            // Update stages from DAGInfo::StageAnalysis (captured prior to any in-memory scheduling).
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

    // Fallback when `DAGInfo` does not contain a matching node (e.g. standalone unit tests):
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
    if (spec.gpu_max_registers > 0 && target.has_feature(Target::CUDA)) {
        chain.push_back(".gpu_max_registers(::Halide::DeviceAPI::CUDA, " +
                        std::to_string(spec.gpu_max_registers) + ")");
    }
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
            if (outer_ext >= 2 && outer_ext <= 16) {
                body_out << "\n    .vectorize(" << u_c << ");\n"
                         << inter_c << ".update(0)\n    .vectorize(" << u_c << ");\n";
            } else if (outer_ext > 16) {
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
        const int cl_elems = std::max(2, 64 / std::max(1, sf.primary_type.bytes()));
        if (!sf.pure_args.empty()) {
            body_out << "\n    .align_storage(" << inter_c << ".args()[0], " << cl_elems << ")";
        }
        body_out << "\n    .parallel(" << u_c << ");\n"
                 << "{\n"
                 << "    std::vector<VarOrRVar> pg_rf_order;\n"
                 << "    for (const auto &pg_d : " << inter_c << ".update(0).get_schedule().dims()) {\n"
                 << "        if (pg_d.var != Var::outermost().name() && pg_d.var != " << u_c << ".name()) {\n"
                 << "            pg_rf_order.push_back(pg_d.is_rvar() ? VarOrRVar(RVar(pg_d.var)) : VarOrRVar(Var(pg_d.var)));\n"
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

    if (should_reorder_before_fuse_sim(sim_st, st)) {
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
        case LoopAnnotation::Parallel:
            sim_st.mark_parallel(b.var);
            chain.push_back(".parallel(" + vars.ref(b.var, is_rv) + ")");
            break;
        case LoopAnnotation::Unroll:
            sim_st.touched = true;
            chain.push_back(".unroll(" + vars.ref(b.var, is_rv) + ")");
            break;
        case LoopAnnotation::GPUBlock:
            if (gpu_block_count < 3) {
                sim_st.mark_parallel(b.var);
                chain.push_back(".gpu_blocks(" + vars.ref(b.var, is_rv) + ")");
                ++gpu_block_count;
            }
            break;
        case LoopAnnotation::GPUThread:
            if (gpu_thread_count < 3) {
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
void emit_func_placement_cpp(const FuncScheduleSpec &spec,
                             const SimFunc &sf,
                             const std::string &fc,
                             const std::map<std::string, size_t> &name_to_pos,
                             const std::vector<std::string> &func_cnames,
                             const std::vector<SimFunc> &sim_funcs,
                             const Target &target,
                             VarSymbolTable &vars,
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
                             vars.ref(spec.compute_at_var, cons_sf.is_rvar_anywhere(spec.compute_at_var)) + ")");
            if (spec.hoist_storage && !sf.is_extern) {
                const std::string hoist_v = cons_sf.resolve_legal_hoist_var(spec.compute_at_var);
                if (!hoist_v.empty() && hoist_v != spec.compute_at_var) {
                    pchain.push_back(".hoist_storage(" + cons_c + ", " +
                                     vars.ref(hoist_v, cons_sf.is_rvar_anywhere(hoist_v)) + ")");
                }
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
                                     vars.ref(spec.store_at_var, sim_funcs[st_idx].is_rvar_anywhere(spec.store_at_var)) + ")");
                }
            }
            pchain.push_back(".compute_at(" + comp_c + ", " +
                             vars.ref(spec.compute_at_var, comp_sf.is_rvar_anywhere(spec.compute_at_var)) + ")");

            if (spec.hoist_storage && !sf.is_extern && spec.store_at_var != "__root") {
                const size_t anchor_idx = has_distinct_store ? store_it->second : comp_idx;
                const std::string &anchor_var = has_distinct_store ? spec.store_at_var : spec.compute_at_var;
                const std::string hoist_v = sim_funcs[anchor_idx].resolve_legal_hoist_var(anchor_var);
                if (!hoist_v.empty() && hoist_v != anchor_var) {
                    pchain.push_back(".hoist_storage(" + func_cnames[anchor_idx] + ", " +
                                     vars.ref(hoist_v, sim_funcs[anchor_idx].is_rvar_anywhere(hoist_v)) + ")");
                }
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

// Emits chained `.specialize(...)` C++ statements (exact small-extent equality and/or
// vector-multiple divisibility) on an output `Func` after its Stage 0 schedule directives.
void emit_func_specializations_cpp(const FuncScheduleSpec &spec,
                                   const SimFunc &sf,
                                   const std::string &fc,
                                   std::ostringstream &body_out) {
    if (!sf.is_output || spec.specializations.empty() ||
        !spec.compute_with_func.empty() || sf.is_extern) {
        return;
    }
    body_out << "{\n"
             << "    const auto pg_obufs = " << fc << ".output_buffers();\n"
             << "    if (!pg_obufs.empty()) {\n";
    bool first = true;
    for (const DimSpecializationSpec &ds : spec.specializations) {
        if (ds.dim_index < 0) {
            continue;
        }
        if (ds.modulus_val >= 2) {
            const std::string d_ext = "pg_obufs[0].dim(" + std::to_string(ds.dim_index) + ").extent()";
            const std::string cond = "(" + d_ext + " >= " + std::to_string(ds.modulus_val) + ") && ((" +
                                     d_ext + " / " + std::to_string(ds.modulus_val) + ") * " +
                                     std::to_string(ds.modulus_val) + " == " + d_ext + ")";
            if (first) {
                body_out << "        ::Halide::Stage pg_sp = " << fc << ".specialize(" << cond << ");\n";
                first = false;
            } else {
                body_out << "        pg_sp = pg_sp.specialize(" << cond << ");\n";
            }
            continue;
        }
        if (ds.extent_val <= 0) {
            continue;
        }
        if (first) {
            body_out << "        ::Halide::Stage pg_sp = " << fc
                     << ".specialize(pg_obufs[0].dim(" << ds.dim_index << ").min() == " << ds.min_val << ")\n"
                     << "            .specialize(pg_obufs[0].dim(" << ds.dim_index << ").extent() == " << ds.extent_val << ");\n";
            first = false;
        } else {
            body_out << "        pg_sp = pg_sp.specialize(pg_obufs[0].dim(" << ds.dim_index << ").min() == " << ds.min_val << ")\n"
                     << "            .specialize(pg_obufs[0].dim(" << ds.dim_index << ").extent() == " << ds.extent_val << ");\n";
        }
    }
    if (!first) {
        body_out << "        (void)pg_sp;\n";
    }
    body_out << "    }\n"
             << "}\n";
}

// Emits Pass 2 scheduling statements for a `Func::clone_in(consumer)` handle declared in Pass 0.
void emit_func_clone_in_cpp(const FuncScheduleSpec &spec,
                            const SimFunc &sf,
                            const std::vector<std::pair<const CloneInSpec *, std::string>> &clone_cnames,
                            const std::map<std::string, size_t> &name_to_pos,
                            const std::vector<std::string> &func_cnames,
                            const std::vector<SimFunc> &sim_funcs,
                            const Target &target,
                            VarSymbolTable &vars,
                            std::ostringstream &body_out) {
    (void)spec;
    if (clone_cnames.empty() || sf.is_extern) {
        return;
    }
    for (const auto &[ci_ptr, cl_c] : clone_cnames) {
        const CloneInSpec &ci = *ci_ptr;
        const std::string &anc_name = ci.anchor_func.empty() ? ci.consumer_func : ci.anchor_func;
        auto cons_it = name_to_pos.find(anc_name);
        if (cons_it == name_to_pos.end() ||
            func_cnames[cons_it->second].empty() ||
            sim_funcs[cons_it->second].is_extern) {
            continue;
        }
        const size_t cons_idx = cons_it->second;
        const std::string &cons_c = func_cnames[cons_idx];
        const SimFunc &cons_sf = sim_funcs[cons_idx];
        const std::string cat_var =
            vars.ref(ci.compute_at_var, cons_sf.is_rvar_anywhere(ci.compute_at_var));

        body_out << "{\n";
        if (ci.memory_type != MemoryType::Auto &&
            (target.has_gpu_feature() ||
             (ci.memory_type != MemoryType::GPUShared && ci.memory_type != MemoryType::GPUSharedAsync))) {
            body_out << "    " << cl_c << ".store_in(" << memory_type_cpp(ci.memory_type) << ");\n";
        }
        if (!ci.store_at_var.empty()) {
            if (ci.store_at_var == "__root") {
                body_out << "    " << cl_c << ".store_root();\n";
            } else {
                const std::string sat_var =
                    vars.ref(ci.store_at_var, cons_sf.is_rvar_anywhere(ci.store_at_var));
                body_out << "    " << cl_c << ".store_at(" << cons_c << ", " << sat_var << ");\n";
            }
        }
        body_out << "    " << cl_c << ".compute_at(" << cons_c << ", " << cat_var << ");\n";
        if (ci.hoist_storage) {
            const std::string anchor = !ci.store_at_var.empty() ? ci.store_at_var : ci.compute_at_var;
            const std::string hoist_v = cons_sf.resolve_legal_hoist_var(anchor);
            if (!hoist_v.empty() && hoist_v != anchor) {
                body_out << "    " << cl_c << ".hoist_storage(" << cons_c << ", "
                         << vars.ref(hoist_v, cons_sf.is_rvar_anywhere(hoist_v)) << ");\n";
            }
        }
        body_out << "    const auto pg_cl_args = " << cl_c << ".args();\n";
        if (target.has_gpu_feature()) {
            const int bx = (std::max)(2, ci.bx);
            const int by = (std::max)(2, ci.by);
            body_out << "    if (pg_cl_args.size() == 1) {\n"
                     << "        Var pg_cl_xo(\"pg_cl_xo\"), pg_cl_xi(\"pg_cl_xi\");\n"
                     << "        " << cl_c << ".split(pg_cl_args[0], pg_cl_xo, pg_cl_xi, " << (bx * by)
                     << ", TailStrategy::GuardWithIf).reorder(pg_cl_xo, pg_cl_xi).gpu_threads(pg_cl_xi);\n"
                     << "    } else if (pg_cl_args.size() >= 2) {\n"
                     << "        Var pg_cl_xo(\"pg_cl_xo\"), pg_cl_xi(\"pg_cl_xi\"), pg_cl_yo(\"pg_cl_yo\"), pg_cl_yi(\"pg_cl_yi\");\n"
                     << "        " << cl_c << ".split(pg_cl_args[0], pg_cl_xo, pg_cl_xi, " << bx
                     << ", TailStrategy::GuardWithIf).split(pg_cl_args[1], pg_cl_yo, pg_cl_yi, " << by
                     << ", TailStrategy::GuardWithIf);\n"
                     << "        std::vector<VarOrRVar> pg_cl_ord;\n"
                     << "        for (size_t pg_d = 2; pg_d < pg_cl_args.size(); ++pg_d) { pg_cl_ord.emplace_back(pg_cl_args[pg_d]); }\n"
                     << "        pg_cl_ord.emplace_back(pg_cl_xo); pg_cl_ord.emplace_back(pg_cl_yo);\n"
                     << "        pg_cl_ord.emplace_back(pg_cl_xi); pg_cl_ord.emplace_back(pg_cl_yi);\n"
                     << "        " << cl_c << ".reorder(pg_cl_ord).gpu_threads(pg_cl_xi).gpu_threads(pg_cl_yi);\n"
                     << "    }\n";
        } else if (ci.vec_lanes >= 2) {
            body_out << "    if (!pg_cl_args.empty()) {\n"
                     << "        Var pg_cl_xo(\"pg_cl_xo\"), pg_cl_xi(\"pg_cl_xi\");\n"
                     << "        " << cl_c << ".split(pg_cl_args[0], pg_cl_xo, pg_cl_xi, " << ci.vec_lanes
                     << ", TailStrategy::GuardWithIf).vectorize(pg_cl_xi);\n"
                     << "    }\n";
        }
        body_out << "}\n";
    }
}

// Emits uniform `Func::in(consumer)` edge-staging C++ statements (`GPUShared` vectorized loads on GPU
// or L1 `Stack`/`Auto` packing on CPU) with optional coprime row-stride padding.
// Inputs: `spec`, `sf`, `fc`, `name_to_pos`, `func_cnames`, `sim_funcs`, `target`.
// Mutates: `vars`, `body_out`.
void emit_func_shared_stage_in_cpp(const FuncScheduleSpec &spec,
                                   const SimFunc &sf,
                                   const std::string &fc,
                                   const std::map<std::string, size_t> &name_to_pos,
                                   const std::vector<std::string> &func_cnames,
                                   const std::vector<SimFunc> &sim_funcs,
                                   const Target &target,
                                   VarSymbolTable &vars,
                                   std::ostringstream &body_out) {
    const SharedStageInSpec &si = spec.shared_stage_in;
    if (!si.enabled || sf.is_extern ||
        si.consumer_func.empty() || si.compute_at_var.empty() ||
        si.consumer_func == spec.func_name) {
        return;
    }
    const bool is_gpu_mem = (si.memory_type == MemoryType::GPUShared ||
                             si.memory_type == MemoryType::GPUSharedAsync);
    if ((is_gpu_mem && !target.has_gpu_feature()) ||
        (!is_gpu_mem && target.has_gpu_feature())) {
        return;
    }
    auto cons_it = name_to_pos.find(si.consumer_func);
    if (cons_it == name_to_pos.end() ||
        func_cnames[cons_it->second].empty() ||
        sim_funcs[cons_it->second].is_extern) {
        return;
    }
    const size_t cons_idx = cons_it->second;
    const std::string &cons_c = func_cnames[cons_idx];
    const SimFunc &cons_sf = sim_funcs[cons_idx];
    const std::string &anchor_fn = si.compute_at_func.empty() ? si.consumer_func : si.compute_at_func;
    auto anchor_it = name_to_pos.find(anchor_fn);
    if (anchor_it == name_to_pos.end() ||
        func_cnames[anchor_it->second].empty() ||
        sim_funcs[anchor_it->second].is_extern) {
        return;
    }
    const std::string &anchor_c = func_cnames[anchor_it->second];
    const SimFunc &anchor_sf = sim_funcs[anchor_it->second];
    const std::string cat_var =
        vars.ref(si.compute_at_var, anchor_sf.is_rvar_anywhere(si.compute_at_var));
    const int bx = (std::max)(2, si.bx);
    const int by = (std::max)(2, si.by);
    const int vec_w = (std::max)(1, si.vec_lanes);

    body_out << "{\n"
             << "    Func pg_in = " << fc << ".in(" << cons_c << ");\n";
    if (si.memory_type != MemoryType::Auto) {
        body_out << "    pg_in.store_in(" << memory_type_cpp(si.memory_type) << ");\n";
    }
    body_out << "    pg_in.compute_at(" << anchor_c << ", " << cat_var << ");\n"
             << "    const auto pg_in_args = pg_in.args();\n";
    if (si.align_modulus > 0) {
        body_out << "    if (!pg_in_args.empty()) { pg_in.align_storage(pg_in_args[0], " << si.align_modulus << "); }\n";
    }
    auto emit_reg_stage_in = [&]() {
        if (!si.stage_loads_in_registers || si.reg_compute_at_var.empty()) {
            return;
        }
        const std::string rcat_var =
            vars.ref(si.reg_compute_at_var, cons_sf.is_rvar_anywhere(si.reg_compute_at_var));
        const int rvec = (std::max)(1, si.reg_vec_lanes);
        body_out << "    Func pg_rin = pg_in.in(" << cons_c << ");\n"
                 << "    pg_rin.compute_at(" << cons_c << ", " << rcat_var << ");\n"
                 << "    const auto pg_rin_args = pg_rin.args();\n";
        if (!target.has_gpu_feature()) {
            body_out << "    pg_rin.store_in(MemoryType::Stack);\n";
            if (rvec >= 2) {
                body_out << "    if (!pg_rin_args.empty()) {\n"
                         << "        Var pg_rin_xo(\"pg_rin_xo\"), pg_rin_xi(\"pg_rin_xi\");\n"
                         << "        pg_rin.split(pg_rin_args[0], pg_rin_xo, pg_rin_xi, " << rvec
                         << ", TailStrategy::RoundUp).vectorize(pg_rin_xi);\n"
                         << "    }\n";
            }
            return;
        }
        if (rvec >= 2) {
            const int ext0 = rvec * (std::max)(1, si.reg_unroll_x);
            body_out << "    if (!pg_rin_args.empty()) {\n"
                     << "        Var pg_rin_xo(\"pg_rin_xo\"), pg_rin_xi(\"pg_rin_xi\");\n"
                     << "        pg_rin.bound_extent(pg_rin_args[0], " << ext0 << ")\n"
                     << "            .split(pg_rin_args[0], pg_rin_xo, pg_rin_xi, " << rvec
                     << ", TailStrategy::RoundUp)\n"
                     << "            .vectorize(pg_rin_xi)\n"
                     << "            .unroll(pg_rin_xo);\n"
                     << "    }\n";
        } else if (si.reg_unroll_x >= 2) {
            body_out << "    if (!pg_rin_args.empty()) {\n"
                     << "        Var pg_rin_xo(\"pg_rin_xo\"), pg_rin_xi(\"pg_rin_xi\");\n"
                     << "        pg_rin.bound_extent(pg_rin_args[0], " << si.reg_unroll_x << ")\n"
                     << "            .split(pg_rin_args[0], pg_rin_xo, pg_rin_xi, " << si.reg_unroll_x
                     << ", TailStrategy::GuardWithIf)\n"
                     << "            .unroll(pg_rin_xi);\n"
                     << "    }\n";
        }
        if (si.reg_unroll_y >= 2) {
            body_out << "    if (pg_rin_args.size() >= 2) {\n"
                     << "        Var pg_rin_yo(\"pg_rin_yo\"), pg_rin_yi(\"pg_rin_yi\");\n"
                     << "        pg_rin.bound_extent(pg_rin_args[1], " << si.reg_unroll_y << ")\n"
                     << "            .split(pg_rin_args[1], pg_rin_yo, pg_rin_yi, " << si.reg_unroll_y
                     << ", TailStrategy::GuardWithIf)\n"
                     << "            .unroll(pg_rin_yi);\n"
                     << "    }\n";
        }
    };

    if (!target.has_gpu_feature()) {
        if (si.memory_type != MemoryType::Stack && si.memory_type != MemoryType::Register) {
            const std::string hoist_v = anchor_sf.resolve_legal_hoist_var(si.compute_at_var);
            if (!hoist_v.empty() && hoist_v != si.compute_at_var) {
                body_out << "    pg_in.hoist_storage(" << anchor_c << ", "
                         << vars.ref(hoist_v, anchor_sf.is_rvar_anywhere(hoist_v)) << ");\n";
            }
        }
        if (vec_w >= 2) {
            body_out << "    if (!pg_in_args.empty()) {\n"
                     << "        Var pg_in_xo(\"pg_in_xo\"), pg_in_xi(\"pg_in_xi\");\n"
                     << "        pg_in.split(pg_in_args[0], pg_in_xo, pg_in_xi, " << vec_w
                     << ", TailStrategy::GuardWithIf).vectorize(pg_in_xi);\n"
                     << "    }\n";
        }
        emit_reg_stage_in();
        body_out << "}\n";
        return;
    }

    if (vec_w >= 2) {
        body_out << "    if (pg_in_args.size() == 1) {\n"
                 << "        Var pg_in_xo(\"pg_in_xo\"), pg_in_xvec(\"pg_in_xvec\"), pg_in_xi(\"pg_in_xi\"), pg_in_xv(\"pg_in_xv\");\n"
                 << "        pg_in.split(pg_in_args[0], pg_in_xo, pg_in_xvec, " << (bx * by * vec_w)
                 << ", TailStrategy::GuardWithIf)\n"
                 << "            .split(pg_in_xvec, pg_in_xi, pg_in_xv, " << vec_w
                 << ", TailStrategy::GuardWithIf)\n"
                 << "            .reorder(pg_in_xv, pg_in_xo, pg_in_xi)\n"
                 << "            .vectorize(pg_in_xv)\n"
                 << "            .gpu_threads(pg_in_xi);\n"
                 << "    } else if (pg_in_args.size() >= 2) {\n"
                 << "        Var pg_in_xo(\"pg_in_xo\"), pg_in_xvec(\"pg_in_xvec\"), pg_in_xi(\"pg_in_xi\"), pg_in_xv(\"pg_in_xv\");\n"
                 << "        Var pg_in_yo(\"pg_in_yo\"), pg_in_yi(\"pg_in_yi\");\n"
                 << "        pg_in.split(pg_in_args[0], pg_in_xo, pg_in_xvec, " << (bx * vec_w)
                 << ", TailStrategy::GuardWithIf)\n"
                 << "            .split(pg_in_xvec, pg_in_xi, pg_in_xv, " << vec_w
                 << ", TailStrategy::GuardWithIf)\n"
                 << "            .split(pg_in_args[1], pg_in_yo, pg_in_yi, " << by
                 << ", TailStrategy::GuardWithIf);\n"
                 << "        std::vector<VarOrRVar> pg_in_ord;\n"
                 << "        pg_in_ord.emplace_back(pg_in_xv);\n"
                 << "        for (size_t pg_d = 2; pg_d < pg_in_args.size(); ++pg_d) { pg_in_ord.emplace_back(pg_in_args[pg_d]); }\n"
                 << "        pg_in_ord.emplace_back(pg_in_xo); pg_in_ord.emplace_back(pg_in_yo);\n"
                 << "        pg_in_ord.emplace_back(pg_in_xi); pg_in_ord.emplace_back(pg_in_yi);\n"
                 << "        pg_in.reorder(pg_in_ord).vectorize(pg_in_xv).gpu_threads(pg_in_xi).gpu_threads(pg_in_yi);\n"
                 << "    }\n";
    } else {
        body_out << "    if (pg_in_args.size() == 1) {\n"
                 << "        Var pg_in_xo(\"pg_in_xo\"), pg_in_xi(\"pg_in_xi\");\n"
                 << "        pg_in.split(pg_in_args[0], pg_in_xo, pg_in_xi, " << (bx * by)
                 << ", TailStrategy::GuardWithIf)\n"
                 << "            .reorder(pg_in_xo, pg_in_xi)\n"
                 << "            .gpu_threads(pg_in_xi);\n"
                 << "    } else if (pg_in_args.size() >= 2) {\n"
                 << "        Var pg_in_xo(\"pg_in_xo\"), pg_in_xi(\"pg_in_xi\");\n"
                 << "        Var pg_in_yo(\"pg_in_yo\"), pg_in_yi(\"pg_in_yi\");\n"
                 << "        pg_in.split(pg_in_args[0], pg_in_xo, pg_in_xi, " << bx
                 << ", TailStrategy::GuardWithIf)\n"
                 << "            .split(pg_in_args[1], pg_in_yo, pg_in_yi, " << by
                 << ", TailStrategy::GuardWithIf);\n"
                 << "        std::vector<VarOrRVar> pg_in_ord;\n"
                 << "        for (size_t pg_d = 2; pg_d < pg_in_args.size(); ++pg_d) {\n"
                 << "            pg_in_ord.emplace_back(pg_in_args[pg_d]);\n"
                 << "        }\n"
                 << "        pg_in_ord.emplace_back(pg_in_xo);\n"
                 << "        pg_in_ord.emplace_back(pg_in_yo);\n"
                 << "        pg_in_ord.emplace_back(pg_in_xi);\n"
                 << "        pg_in_ord.emplace_back(pg_in_yi);\n"
                 << "        pg_in.reorder(pg_in_ord)\n"
                 << "            .gpu_threads(pg_in_xi)\n"
                 << "            .gpu_threads(pg_in_yi);\n"
                 << "    }\n";
    }
    if (!si.compute_with_peer_func.empty() && si.compute_with_peer_func != spec.func_name) {
        auto peer_it = name_to_pos.find(si.compute_with_peer_func);
        if (peer_it != name_to_pos.end() && !func_cnames[peer_it->second].empty() &&
            !sim_funcs[peer_it->second].is_extern) {
            body_out << "    if (pg_in_args.size() >= 2) {\n"
                     << "        pg_in.compute_with(" << func_cnames[peer_it->second]
                     << ".in(" << cons_c << "), Var(\"pg_in_xi\"));\n"
                     << "    }\n";
        }
    }
    emit_reg_stage_in();
    body_out << "}\n";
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

}  // namespace

std::string emit_schedule_source(const ScheduleTree &tree,
                                 const DAGInfo &dag,
                                 const Target &target,
                                 const std::string &summary_comment) {
    std::ostringstream header_out;
    emit_summary_header(header_out, summary_comment);

    if (tree.funcs.empty()) {
        header_out << "(void)pipeline;\n(void)target;\n";
        return header_out.str();
    }

    std::vector<size_t> rev_order(tree.funcs.size());
    for (size_t i = 0; i < tree.funcs.size(); ++i) {
        rev_order[i] = i;
    }
    std::stable_sort(rev_order.begin(), rev_order.end(), [&](size_t a, size_t b) {
        return tree.funcs[a].func_index > tree.funcs[b].func_index;
    });

    std::vector<const FuncNode *> dag_nodes(tree.funcs.size(), nullptr);
    std::vector<bool> need_func(tree.funcs.size(), false);
    std::map<std::string, size_t> name_to_pos;
    for (size_t i = 0; i < tree.funcs.size(); ++i) {
        dag_nodes[i] = lookup_dag_node(dag, tree.funcs[i]);
        if (!tree.funcs[i].func_name.empty()) {
            name_to_pos.emplace(tree.funcs[i].func_name, i);
        }
        const bool is_output = dag_nodes[i] && dag_nodes[i]->is_output;
        if (tree.funcs[i].placement != PlacementKind::ComputeInline || is_output ||
            tree.funcs[i].shared_stage_in.enabled || !tree.funcs[i].clone_in_specs.empty()) {
            need_func[i] = true;
        }
    }
    for (size_t i = 0; i < tree.funcs.size(); ++i) {
        if (!need_func[i]) {
            continue;
        }
        const auto &spec = tree.funcs[i];
        for (const std::string *ref_name :
             {&spec.compute_at_func, &spec.store_at_func, &spec.compute_with_func,
              &spec.shared_stage_in.consumer_func, &spec.shared_stage_in.compute_at_func,
              &spec.shared_stage_in.compute_with_peer_func}) {
            if (!ref_name->empty()) {
                if (auto it = name_to_pos.find(*ref_name); it != name_to_pos.end()) {
                    need_func[it->second] = true;
                }
            }
        }
        if (spec.shared_stage_in.enabled) {
            need_func[i] = true;
        }
        for (const CloneInSpec &ci : spec.clone_in_specs) {
            if (!ci.consumer_func.empty()) {
                if (auto it = name_to_pos.find(ci.consumer_func); it != name_to_pos.end()) {
                    need_func[it->second] = true;
                }
            }
            if (!ci.anchor_func.empty()) {
                if (auto it = name_to_pos.find(ci.anchor_func); it != name_to_pos.end()) {
                    need_func[it->second] = true;
                }
            }
            need_func[i] = true;
        }
        for (const StageScheduleSpec &st : spec.stages) {
            for (const PrefetchSpec &pf : st.prefetches) {
                if (!pf.target_func.empty()) {
                    if (auto it = name_to_pos.find(pf.target_func); it != name_to_pos.end()) {
                        need_func[it->second] = true;
                    }
                }
            }
        }
    }

    std::set<std::string> used_identifiers;
    std::vector<std::string> func_cnames(tree.funcs.size());
    std::ostringstream func_decls_out;
    bool any_func_declared = false;

    for (size_t idx : rev_order) {
        if (!need_func[idx]) {
            continue;
        }
        const auto &spec = tree.funcs[idx];
        const std::string raw_name = !spec.func_name.empty() ?
                                         spec.func_name :
                                         (dag_nodes[idx] ? dag_nodes[idx]->name : ("func_" + std::to_string(spec.func_index)));
        func_cnames[idx] = allocate_unique_identifier(raw_name, "f", used_identifiers);
        func_decls_out << "Func " << func_cnames[idx] << " = pipeline.get_func(" << spec.func_index << ");\n";
        any_func_declared = true;
    }

    if (!any_func_declared) {
        header_out << "(void)pipeline;\n(void)target;\n";
        return header_out.str();
    }

    std::map<std::string, std::string> pure_var_accessors;
    std::map<std::string, std::string> rvar_accessors;
    std::vector<SimFunc> sim_funcs(tree.funcs.size());
    for (size_t idx : rev_order) {
        sim_funcs[idx] = build_initial_sim_func(
            tree.funcs[idx], dag_nodes[idx], func_cnames[idx], pure_var_accessors, rvar_accessors);
    }

    VarSymbolTable vars{&used_identifiers, {}, {}};
    std::ostringstream body_out;

    // Pass 0: Emit clean unsplit `Func::clone_in` declarations before Pass 1 mutates producer stage splits.
    std::vector<std::vector<std::pair<const CloneInSpec *, std::string>>> clone_cnames(tree.funcs.size());
    for (size_t idx : rev_order) {
        if (!need_func[idx] || sim_funcs[idx].is_extern) {
            continue;
        }
        const FuncScheduleSpec &spec = tree.funcs[idx];
        for (const CloneInSpec &ci : spec.clone_in_specs) {
            if (ci.consumer_func.empty() || ci.compute_at_var.empty() ||
                ci.consumer_func == spec.func_name) {
                continue;
            }
            auto cons_it = name_to_pos.find(ci.consumer_func);
            if (cons_it == name_to_pos.end() ||
                func_cnames[cons_it->second].empty() ||
                sim_funcs[cons_it->second].is_extern) {
                continue;
            }
            std::string cl_c = allocate_unique_identifier(
                func_cnames[idx] + "_clone", "pg_clone", used_identifiers);
            body_out << "Func " << cl_c << " = " << func_cnames[idx]
                     << ".clone_in(" << func_cnames[cons_it->second] << ");\n";
            clone_cnames[idx].emplace_back(&ci, std::move(cl_c));
        }
    }

    // Pass 1: Storage layout, rfactor, loop reshaping, and bindings (reverse topological order).
    for (size_t idx : rev_order) {
        if (!need_func[idx]) {
            continue;
        }
        const FuncScheduleSpec &spec = tree.funcs[idx];
        SimFunc &sf = sim_funcs[idx];
        const std::string &fc = func_cnames[idx];
        if (spec.placement == PlacementKind::ComputeInline && !sf.is_output) {
            continue;
        }

        const std::vector<std::string> func_storage_chain =
            build_func_storage_chain_cpp(spec, sf, target, vars);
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
                emit_stage_rfactor_cpp(spec, st, sf, *sim_st, fc, stage_expr, target, vars, body_out);

                std::vector<std::string> chain;
                if (st.stage_index == 0 && !stage0_merged_storage) {
                    chain = func_storage_chain;
                    stage0_merged_storage = true;
                }
                append_stage_reshaping_and_bindings_cpp(
                    spec, st, *sim_st, name_to_pos, func_cnames, tree.funcs, sim_funcs, target, vars, chain);
                if (!chain.empty()) {
                    body_out << stage_expr;
                    for (const auto &c : chain) {
                        body_out << "\n    " << c;
                    }
                    body_out << ";\n";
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
                        body_out << fc << ".update(" << (sim_st.stage_index - 1) << ").unscheduled();\n";
                    }
                }
            }
        }

        if (!stage0_merged_storage && !func_storage_chain.empty()) {
            body_out << fc;
            for (const auto &c : func_storage_chain) {
                body_out << "\n    " << c;
            }
            body_out << ";\n";
        }
        emit_func_specializations_cpp(spec, sf, fc, body_out);
    }

    // Pass 2: Placement, hoist_storage, async, and compute_with (reverse topological order).
    for (size_t idx : rev_order) {
        if (!need_func[idx]) {
            continue;
        }
        emit_func_placement_cpp(
            tree.funcs[idx], sim_funcs[idx], func_cnames[idx],
            name_to_pos, func_cnames, sim_funcs, target, vars, body_out);
    }

    for (size_t idx : rev_order) {
        if (!need_func[idx]) {
            continue;
        }
        const FuncScheduleSpec &spec = tree.funcs[idx];
        const SimFunc &sf = sim_funcs[idx];
        if (spec.placement == PlacementKind::ComputeInline ||
            spec.compute_with_func.empty() ||
            spec.compute_with_var.empty() ||
            spec.compute_with_func == spec.func_name ||
            sf.is_extern) {
            continue;
        }
        auto peer_it = name_to_pos.find(spec.compute_with_func);
        if (peer_it == name_to_pos.end() ||
            func_cnames[peer_it->second].empty() ||
            sim_funcs[peer_it->second].is_extern) {
            continue;
        }
        const SimStage *s0 = sf.find_stage(0);
        const bool is_rv = s0 && s0->find_dim(spec.compute_with_var) && s0->find_dim(spec.compute_with_var)->is_rvar;
        body_out << func_cnames[idx] << "\n    .compute_with(" << func_cnames[peer_it->second]
                 << ", " << vars.ref(spec.compute_with_var, is_rv);
        if (spec.compute_with_align != LoopAlignStrategy::Auto) {
            body_out << ", " << align_strategy_cpp(spec.compute_with_align);
        }
        body_out << ");\n";
    }

    for (size_t idx : rev_order) {
        if (!need_func[idx]) {
            continue;
        }
        emit_func_clone_in_cpp(
            tree.funcs[idx], sim_funcs[idx], clone_cnames[idx],
            name_to_pos, func_cnames, sim_funcs, target, vars, body_out);
    }

    for (size_t idx : rev_order) {
        if (!need_func[idx]) {
            continue;
        }
        emit_func_shared_stage_in_cpp(
            tree.funcs[idx], sim_funcs[idx], func_cnames[idx],
            name_to_pos, func_cnames, sim_funcs, target, vars, body_out);
    }

    std::ostringstream var_decls_out;
    emit_var_and_rvar_declarations(var_decls_out, vars.ordered_decls, pure_var_accessors, rvar_accessors);

    std::ostringstream final_out;
    final_out << header_out.str() << "(void)target;\n"
              << func_decls_out.str() << var_decls_out.str() << body_out.str();
    return final_out.str();
}

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
