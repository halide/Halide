#include "schedule/Schedule.h"

#include "analysis/Analyzer.h"
#include "analysis/Dataflow.h"
#include "schedule/Directives.h"
#include "schedule/Guards.h"
#include "schedule/Staging.h"
#include "util/FnvHash.h"
#include "util/Json.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <functional>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

std::string short_dim_name(const std::string &qualified_dim) {
    size_t dot = qualified_dim.rfind('.');
    if (dot == std::string::npos) {
        return qualified_dim;
    }
    return qualified_dim.substr(dot + 1);
}

bool dim_name_matches(const std::string &dim_var, const std::string &name) {
    if (dim_var == name) {
        return true;
    }
    return dim_var.size() > name.size() &&
           dim_var[dim_var.size() - name.size() - 1] == '.' &&
           dim_var.compare(dim_var.size() - name.size(), name.size(), name) == 0;
}

const Dim *find_dims_entry(const std::vector<Dim> &dims, const std::string &var_name) {
    for (const auto &d : dims) {
        if (dim_name_matches(d.var, var_name)) {
            return &d;
        }
    }
    return nullptr;
}

bool is_rvar_on_func(const Func &f, const std::string &var_name) {
    if (var_name.empty() || var_name == "__outermost" || var_name == "__root") {
        return false;
    }
    if (!f.is_extern() && f.function().has_pure_definition()) {
        if (const Dim *d = find_dims_entry(f.function().definition().schedule().dims(), var_name)) {
            return d->is_rvar();
        }
    }
    for (const auto &upd : f.function().updates()) {
        if (const Dim *d = find_dims_entry(upd.schedule().dims(), var_name)) {
            return d->is_rvar();
        }
    }
    return false;
}

void compute_at_target(Func &f, const Func &anchor, const std::string &var_name) {
    if (var_name.empty() || var_name == "__outermost") {
        f.compute_at(anchor, Var::outermost());
    } else if (is_rvar_on_func(anchor, var_name)) {
        f.compute_at(anchor, RVar(var_name));
    } else {
        f.compute_at(anchor, Var(var_name));
    }
}

void store_at_target(Func &f, const Func &anchor, const std::string &var_name) {
    if (var_name == "__root") {
        f.store_root();
    } else if (var_name.empty() || var_name == "__outermost") {
        f.store_at(anchor, Var::outermost());
    } else if (is_rvar_on_func(anchor, var_name)) {
        f.store_at(anchor, RVar(var_name));
    } else {
        f.store_at(anchor, Var(var_name));
    }
}

void hoist_storage_target(Func &f, const Func &anchor, const std::string &var_name) {
    if (var_name == "__root") {
        f.hoist_storage_root();
    } else if (var_name.empty() || var_name == "__outermost") {
        f.hoist_storage(anchor, Var::outermost());
    } else if (is_rvar_on_func(anchor, var_name)) {
        f.hoist_storage(anchor, RVar(var_name));
    } else {
        f.hoist_storage(anchor, Var(var_name));
    }
}

bool is_hoist_sentinel(const std::string &anchor_var) {
    return anchor_var.empty() || anchor_var == "__outermost" || anchor_var == "__root";
}

std::string select_legal_hoist_var(const std::vector<std::vector<std::string>> &chains,
                                   const std::string &anchor_var) {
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

std::string resolve_legal_hoist_var(const Func &anchor, const std::string &anchor_var) {
    if (is_hoist_sentinel(anchor_var)) {
        return anchor_var;
    }

    std::vector<std::vector<std::string>> chains;
    auto add_chain = [&](const std::vector<Dim> &dims) {
        for (size_t pos = 0; pos < dims.size(); ++pos) {
            if (!dim_name_matches(dims[pos].var, anchor_var)) {
                continue;
            }
            std::vector<std::string> chain;
            for (size_t p = pos; p < dims.size(); ++p) {
                chain.push_back(short_dim_name(dims[p].var));
                if (dims[p].is_parallel()) {
                    break;
                }
            }
            chains.push_back(std::move(chain));
            return;
        }
    };
    std::function<void(const Definition &)> visit_def = [&](const Definition &def) {
        if (!def.defined()) {
            return;
        }
        add_chain(def.schedule().dims());
        for (const Specialization &sp : def.specializations()) {
            if (sp.failure_message.empty() && sp.definition.defined()) {
                visit_def(sp.definition);
            }
        }
    };
    if (!anchor.is_extern() && anchor.function().has_pure_definition()) {
        visit_def(anchor.function().definition());
    }
    for (const auto &upd : anchor.function().updates()) {
        visit_def(upd);
    }
    return select_legal_hoist_var(chains, anchor_var);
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

bool has_unsafe_race_directive(const ScheduleTree &tree) {
    for (const FuncScheduleSpec &fs : tree.funcs) {
        for (const StageScheduleSpec &st : fs.stages) {
            if (st.allow_race_conditions) {
                return true;
            }
        }
        for (const StageSpecialization &sp : fs.stage_specializations) {
            if (sp.stage_override.has_value() && sp.stage_override->allow_race_conditions) {
                return true;
            }
        }
    }
    return false;
}

namespace {

const Dim *find_stage_dim(const Stage &stage, const std::string &var_name) {
    return find_dims_entry(stage.get_schedule().dims(), var_name);
}

bool has_storage_dim(const Func &f, const std::string &var_name) {
    const auto &sdims = f.function().schedule().storage_dims();
    for (const auto &sd : sdims) {
        if (dim_name_matches(sd.var, var_name)) {
            return true;
        }
    }
    return false;
}

VarOrRVar make_stage_var_or_rvar(const Stage &stage, const std::string &var_name, bool fallback_is_rvar) {
    if (var_name == "__outermost") {
        return VarOrRVar(Var::outermost());
    }
    if (const Dim *d = find_stage_dim(stage, var_name)) {
        return d->is_rvar() ? VarOrRVar(RVar(var_name)) : VarOrRVar(Var(var_name));
    }
    return fallback_is_rvar ? VarOrRVar(RVar(var_name)) : VarOrRVar(Var(var_name));
}

std::optional<int64_t> constant_rvar_extent(const Stage &stage, const std::string &rvar_name) {
    for (const auto &rv : stage.get_schedule().rvars()) {
        if (dim_name_matches(rv.var, rvar_name)) {
            return as_const_int(simplify(rv.extent));
        }
    }
    return std::nullopt;
}

// Cap on the product of unrolled split factors recorded as a lifted Func's `unroll_factor`.
constexpr int kMaxLiftedUnrollFactor = 64;

constexpr const char *kScheduleJsonLabel = "ScheduleTree JSON";
constexpr const char *kScheduleJsonFormat = "halide_pgas_schedule_tree";
// Version 3 adds `tile_extents`; version 4 drops the `sme_streaming_var` / `gpu_max_registers`
// fields in favor of `target_directives`. Versions 2 and 3 still load.
constexpr int kScheduleJsonVersion = 4;

// Field lists. `visit_fields(v, s)` names every serialized field of `s` once, and the JSON
// writer, JSON reader, and `structural_hash` all walk these lists. `v.field(name, x)` is a
// structural field (serialized and hashed); `v.annotation(name, x)` is an estimate or explanation
// (serialized, not hashed). The hash mixes structural fields in the order listed here, so
// reordering them changes hash values. `FuncScheduleSpec::lock_mask` is neither serialized nor
// hashed.

template<typename V>
void visit_fields(V &v, TargetDirective &d) {
    v.field("kind", d.kind);
    v.field("var_name", d.var_name);
    v.field("int_value", d.int_value);
}

template<typename V>
void visit_fields(V &v, SplitDirective &s) {
    v.field("old_var", s.old_var);
    v.field("outer_var", s.outer_var);
    v.field("inner_var", s.inner_var);
    v.field("factor", s.factor);
    v.field("tail", s.tail);
    v.field("is_rvar", s.is_rvar);
    if (!V::kIsHasher || s.symbolic_kind != SymbolicSplitKind::Constant) {
        v.field("symbolic_kind", s.symbolic_kind);
        v.field("min_work_units", s.min_work_units);
        v.field("target_tasks", s.target_tasks);
    }
}

template<typename V>
void visit_fields(V &v, FuseDirective &f) {
    v.field("var1", f.var1);
    v.field("var2", f.var2);
    v.field("fused_var", f.fused_var);
}

template<typename V>
void visit_fields(V &v, RFactorSpec &r) {
    v.field("enabled", r.enabled);
    // A disabled rfactor hashes the same whatever its (unused) parameters are.
    if (!V::kIsHasher || r.enabled) {
        v.field("rvar_name", r.rvar_name);
        v.field("outer_rvar_name", r.outer_rvar_name);
        v.field("inner_rvar_name", r.inner_rvar_name);
        v.field("helper_var_name", r.helper_var_name);
        v.field("factor", r.factor);
        v.field("vectorize_intermediate", r.vectorize_intermediate);
    }
}

template<typename V>
void visit_fields(V &v, LoopBinding &b) {
    v.field("var", b.var);
    v.field("annotation", b.annotation);
    v.field("is_rvar", b.is_rvar);
    if (!V::kIsHasher || b.partition != Partition::Auto) {
        v.field("partition", b.partition);
    }
}

template<typename V>
void visit_fields(V &v, PrefetchSpec &p) {
    v.field("target_func", p.target_func);
    v.field("at_var", p.at_var);
    v.field("from_var", p.from_var);
    v.field("offset", p.offset);
}

template<typename V>
void visit_fields(V &v, StageScheduleSpec &st) {
    v.field("stage_index", st.stage_index);
    v.field("splits", st.splits);
    v.field("reorder_vars", st.reorder_vars);
    v.field("fuses", st.fuses);
    v.field("bindings", st.bindings);
    v.field("prefetches", st.prefetches);
    if constexpr (V::kIsHasher) {
        // `structural_hash` breaks Pruner roofline ties, so it keeps mixing the streaming var where
        // the version 3 `sme_streaming_var` field stood; moving it would reorder tied candidates.
        v.field("sme_streaming_var", st.sme_streaming_var());
    }
    v.field("target_directives", st.target_directives);
    if constexpr (V::kIsReader) {
        // Version <= 3 files also kept the streaming var in its own field, which took precedence.
        std::string legacy_sme_var;
        v.field("sme_streaming_var", legacy_sme_var);
        if (!legacy_sme_var.empty()) {
            add_target_directive(st.target_directives,
                                 TargetDirective{TargetDirectiveKind::SMEStreaming, legacy_sme_var, 0});
        }
    }
    v.field("use_atomic", st.use_atomic);
    v.field("allow_race_conditions", st.allow_race_conditions);
    v.field("rfactor", st.rfactor);
}

template<typename V>
void visit_fields(V &v, StorageFoldSpec &f) {
    v.field("dim_var", f.dim_var);
    v.field("factor", f.factor);
    v.field("fold_forward", f.fold_forward);
}

template<typename V>
void visit_fields(V &v, BoundExtentSpec &b) {
    v.field("dim_var", b.dim_var);
    v.field("extent", b.extent);
    if (!V::kIsHasher || b.storage_only) {
        v.field("storage_only", b.storage_only);
    }
}

template<typename V>
void visit_fields(V &v, GuardAtom &g) {
    v.field("kind", g.kind);
    v.field("param_name", g.param_name);
    v.field("dim_index", g.dim_index);
    v.field("min_val", g.min_val);
    v.field("value", g.value);
    v.field("check_min_modulus", g.check_min_modulus);
}

template<typename V>
void visit_fields(V &v, StageSpecialization &sp) {
    v.field("stage_index", sp.stage_index);
    v.field("guards", sp.guards);
    v.field("stage_override", sp.stage_override);
}

template<typename V>
void visit_fields(V &v, StagingSpec &vn) {
    v.field("kind", vn.kind);
    v.field("consumer_funcs", vn.consumer_funcs);
    v.field("anchor_func", vn.anchor_func);
    v.field("compute_at_var", vn.compute_at_var);
    v.field("store_at_var", vn.store_at_var);
    v.field("compute_with_peer_func", vn.compute_with_peer_func);
    v.field("memory_type", vn.memory_type);
    v.field("hoist_storage", vn.hoist_storage);
    v.field("stage_index", vn.stage_index);
    v.field("bx", vn.bx);
    v.field("by", vn.by);
    v.field("vec_lanes", vn.vec_lanes);
    v.field("unroll_outer", vn.unroll_outer);
    v.field("align_modulus", vn.align_modulus);
    v.annotation("est_bytes", vn.est_bytes);
    v.field("stage_loads_in_registers", vn.stage_loads_in_registers);
    // Register-staging parameters only matter (and only hash) when registers are used.
    if (!V::kIsHasher || vn.stage_loads_in_registers) {
        v.field("reg_compute_at_var", vn.reg_compute_at_var);
        v.field("reg_vec_lanes", vn.reg_vec_lanes);
        v.field("reg_unroll_x", vn.reg_unroll_x);
        v.field("reg_unroll_y", vn.reg_unroll_y);
    }
    if (!V::kIsHasher || (vn.kind == StagingKind::SelfWrapRoot && vn.scatter_dim >= 2)) {
        v.field("scatter_dim", vn.scatter_dim);
        v.field("scatter_x_tile", vn.scatter_x_tile);
    }
    v.field("bound_extents", vn.bound_extents);
    v.field("wrapper_stages", vn.wrapper_stages);
    v.field("nested_stagings", vn.nested_stagings);
}

template<typename V>
void visit_fields(V &v, TacticAttribution &a) {
    v.field("tactic_name", a.tactic_name);
    v.field("rationale", a.rationale);
    v.field("domains_mask", a.domains_mask);
    v.field("measured_before_ms", a.measured_before_ms);
    v.field("measured_after_ms", a.measured_after_ms);
}

template<typename V>
void visit_fields(V &v, FuncScheduleSpec &f) {
    v.field("func_index", f.func_index);
    v.field("func_name", f.func_name);
    v.annotation("reason", f.reason);
    v.annotation("tactic_attributions", f.tactic_attributions);
    v.field("placement", f.placement);
    v.field("compute_at_func", f.compute_at_func);
    v.field("compute_at_var", f.compute_at_var);
    v.field("store_at_func", f.store_at_func);
    v.field("store_at_var", f.store_at_var);
    v.field("hoist_storage", f.hoist_storage);
    v.field("async_producer", f.async_producer);
    v.field("never_partition_all", f.never_partition_all);
    if constexpr (V::kIsHasher) {
        // Mixed where the version 3 `gpu_max_registers` field stood, as for `sme_streaming_var`.
        v.field("gpu_max_registers", f.max_registers());
    }
    v.field("memory_type", f.memory_type);
    v.field("storage_order", f.storage_order);
    v.field("align_dim_var", f.align_dim_var);
    v.field("align_modulus", f.align_modulus);
    v.field("bound_extents", f.bound_extents);
    v.field("fold_storage", f.fold_storage);
    v.field("stagings", f.stagings);
    v.field("stage_specializations", f.stage_specializations);
    if constexpr (V::kIsReader) {
        v.upgrade_legacy_guards(f);
    }
    v.field("compute_with_func", f.compute_with_func);
    v.field("compute_with_var", f.compute_with_var);
    v.field("compute_with_align", f.compute_with_align);
    v.field("target_directives", f.target_directives);
    if constexpr (V::kIsReader) {
        // Version <= 3 files also kept the register cap in its own field, used when no
        // `CUDAMaxRegisters` directive set a positive cap.
        int legacy_max_registers = 0;
        v.field("gpu_max_registers", legacy_max_registers);
        if (legacy_max_registers > 0 && f.max_registers() == 0) {
            add_target_directive(f.target_directives,
                                 TargetDirective{TargetDirectiveKind::CUDAMaxRegisters, "", legacy_max_registers});
        }
    }
    v.annotation("tile_x", f.tile_x);
    v.annotation("tile_y", f.tile_y);
    v.annotation("tile_extents", f.tile_extents);
    v.annotation("unroll_factor", f.unroll_factor);
    v.annotation("est_l1_bytes", f.est_l1_bytes);
    v.annotation("est_l2_bytes", f.est_l2_bytes);
    v.annotation("est_tlb_pages", f.est_tlb_pages);
    v.annotation("est_roofline_ns", f.est_roofline_ns);
    v.field("stages", f.stages);
}

// Visitors that only read the struct (writer, hasher) share the mutable field lists.
template<typename V, typename T>
void visit_fields_const(V &v, const T &s) {
    visit_fields(v, const_cast<T &>(s));
}

template<typename T, typename = void>
struct HasFields : std::false_type {};
template<typename T>
struct HasFields<T, std::void_t<decltype(visit_fields(std::declval<HasFields<T> &>(), std::declval<T &>()))>>
    : std::true_type {};

// Enum spellings: `enum_to_name` writes the canonical name; `enum_from_name` accepts names,
// aliases, and integer values.
const char *enum_to_name(PlacementKind e) {
    return placement_name(e);
}
const char *enum_to_name(LoopAnnotation e) {
    return loop_annotation_name(e);
}
const char *enum_to_name(TargetDirectiveKind e) {
    return target_directive_name(e);
}
const char *enum_to_name(StagingKind e) {
    return staging_kind_name(e);
}
const char *enum_to_name(SymbolicSplitKind e) {
    return symbolic_split_kind_name(e);
}
const char *enum_to_name(Partition e) {
    return partition_name(e);
}
const char *enum_to_name(GuardKind e) {
    return guard_kind_name(e);
}
const char *enum_to_name(TailStrategy e) {
    return tail_strategy_name(e);
}
const char *enum_to_name(MemoryType e) {
    return memory_type_name(e);
}
const char *enum_to_name(LoopAlignStrategy e) {
    return loop_align_name(e);
}

std::optional<PlacementKind> enum_from_name(const std::string &s, PlacementKind) {
    return parse_enum_name(kPlacementNames, s, true);
}
std::optional<LoopAnnotation> enum_from_name(const std::string &s, LoopAnnotation) {
    return parse_enum_name(kLoopAnnotationNames, s, true);
}
std::optional<TargetDirectiveKind> enum_from_name(const std::string &s, TargetDirectiveKind) {
    return parse_enum_name(kTargetDirectiveNames, s, true);
}
std::optional<StagingKind> enum_from_name(const std::string &s, StagingKind) {
    return parse_enum_name(kStagingKindNames, s, true);
}
std::optional<SymbolicSplitKind> enum_from_name(const std::string &s, SymbolicSplitKind) {
    return parse_enum_name(kSymbolicSplitKindNames, s, true);
}
std::optional<Partition> enum_from_name(const std::string &s, Partition) {
    return parse_enum_name(kPartitionNames, s, true);
}
std::optional<GuardKind> enum_from_name(const std::string &s, GuardKind) {
    return parse_enum_name(kGuardKindNames, s, true);
}
std::optional<TailStrategy> enum_from_name(const std::string &s, TailStrategy) {
    return parse_enum_name(kTailStrategyNames, s, true);
}
std::optional<MemoryType> enum_from_name(const std::string &s, MemoryType) {
    return parse_enum_name(kMemoryTypeNames, s, true);
}
std::optional<LoopAlignStrategy> enum_from_name(const std::string &s, LoopAlignStrategy) {
    return parse_enum_name(kLoopAlignNames, s, true);
}

// FNV-1a over the structural fields. Integers are little-endian (`int` as 4 bytes, `int64_t` as
// 8), enums as their `int` value, strings and lists length-prefixed, and optionals prefixed with
// a presence byte.
class StructuralHasher {
public:
    static constexpr bool kIsHasher = true;
    static constexpr bool kIsReader = false;

    template<typename T>
    void field(const char *, const T &x) {
        mix(x);
    }
    template<typename T>
    void annotation(const char *, const T &) {
    }

    template<typename T>
    void mix(const T &x) {
        if constexpr (std::is_same_v<T, bool>) {
            h_.mix_bool(x);
        } else if constexpr (std::is_same_v<T, int> || std::is_enum_v<T>) {
            h_.mix_i32(static_cast<int32_t>(x));
        } else if constexpr (std::is_same_v<T, int64_t>) {
            h_.mix_u64(static_cast<uint64_t>(x));
        } else if constexpr (std::is_same_v<T, std::string>) {
            h_.mix_str(x);
        } else {
            static_assert(HasFields<T>::value, "unhashable ScheduleTree field type");
            visit_fields_const(*this, x);
        }
    }
    template<typename T>
    void mix(const std::vector<T> &xs) {
        h_.mix_u64(static_cast<uint64_t>(xs.size()));
        for (const T &x : xs) {
            mix(x);
        }
    }
    template<typename T>
    void mix(const std::optional<T> &x) {
        h_.mix_bool(x.has_value());
        if (x.has_value()) {
            mix(*x);
        }
    }

    void mix_list_size(size_t n) {
        h_.mix_u64(static_cast<uint64_t>(n));
    }

    uint64_t value() const {
        return h_.state;
    }

private:
    Fnv1a64 h_;
};

// Objects whose fields include lists are written one field per line; all others on one line.
template<typename T>
constexpr bool kJsonMultiline = false;
template<>
constexpr bool kJsonMultiline<FuncScheduleSpec> = true;
template<>
constexpr bool kJsonMultiline<StageScheduleSpec> = true;
template<>
constexpr bool kJsonMultiline<StagingSpec> = true;
template<>
constexpr bool kJsonMultiline<StageSpecialization> = true;

class JsonFieldWriter {
public:
    static constexpr bool kIsHasher = false;
    static constexpr bool kIsReader = false;

    JsonFieldWriter(std::ostream &out, int depth)
        : out_(out), depth_(depth) {
    }

    template<typename T>
    void field(const char *name, const T &x) {
        if (multiline_) {
            out_ << (first_ ? "\n" : ",\n") << indent(depth_);
        } else {
            out_ << (first_ ? " " : ", ");
        }
        first_ = false;
        out_ << "\"" << name << "\": ";
        write(x);
    }
    template<typename T>
    void annotation(const char *name, const T &x) {
        field(name, x);
    }

    template<typename T>
    void write(const T &x) {
        if constexpr (std::is_same_v<T, bool>) {
            out_ << (x ? "true" : "false");
        } else if constexpr (std::is_same_v<T, double>) {
            if (std::isfinite(x)) {
                out_ << format_json_double(x);
            } else {
                out_ << "null";
            }
        } else if constexpr (std::is_arithmetic_v<T>) {
            out_ << x;
        } else if constexpr (std::is_enum_v<T>) {
            out_ << "\"" << enum_to_name(x) << "\"";
        } else if constexpr (std::is_same_v<T, std::string>) {
            out_ << "\"" << json_escape(x) << "\"";
        } else {
            const bool outer_first = first_;
            const bool outer_multiline = multiline_;
            first_ = true;
            multiline_ = kJsonMultiline<T>;
            out_ << "{";
            ++depth_;
            visit_fields_const(*this, x);
            --depth_;
            if (multiline_) {
                out_ << "\n"
                     << indent(depth_) << "}";
            } else {
                out_ << " }";
            }
            first_ = outer_first;
            multiline_ = outer_multiline;
        }
    }
    template<typename T>
    void write(const std::vector<T> &xs) {
        if constexpr (HasFields<T>::value) {
            if (xs.empty()) {
                out_ << "[]";
                return;
            }
            out_ << "[";
            ++depth_;
            for (size_t i = 0; i < xs.size(); ++i) {
                out_ << (i ? ",\n" : "\n") << indent(depth_);
                write(xs[i]);
            }
            --depth_;
            out_ << "\n"
                 << indent(depth_) << "]";
        } else {
            out_ << "[";
            for (size_t i = 0; i < xs.size(); ++i) {
                out_ << (i ? ", " : "");
                write(xs[i]);
            }
            out_ << "]";
        }
    }
    template<typename T>
    void write(const std::optional<T> &x) {
        if (x.has_value()) {
            write(*x);
        } else {
            out_ << "null";
        }
    }

private:
    static std::string indent(int depth) {
        return std::string(2 * depth, ' ');
    }

    std::ostream &out_;
    int depth_;
    bool first_ = true;
    bool multiline_ = true;
};

class JsonFieldReader {
public:
    static constexpr bool kIsHasher = false;
    static constexpr bool kIsReader = true;

    explicit JsonFieldReader(const std::map<std::string, JsonValue> &obj)
        : obj_(obj) {
    }

    // Missing fields keep their default values.
    template<typename T>
    void field(const char *name, T &x) {
        if (auto it = obj_.find(name); it != obj_.end()) {
            read(it->second, name, x);
        }
    }
    template<typename T>
    void annotation(const char *name, T &x) {
        field(name, x);
    }

    template<typename T>
    static void read(const JsonValue &j, const char *name, T &x) {
        if constexpr (std::is_same_v<T, bool>) {
            expect(j.type == JsonType::Bool, name, "a boolean");
            x = j.bool_val;
        } else if constexpr (std::is_same_v<T, double>) {
            // `null` stands for an infinite (unknown) estimate.
            expect(j.type == JsonType::Number || j.type == JsonType::Null, name, "a number or null");
            x = j.type == JsonType::Null ? std::numeric_limits<double>::infinity() : j.num_val;
        } else if constexpr (std::is_unsigned_v<T>) {
            expect(j.type == JsonType::Number && (j.has_uint || (j.has_int && j.int_val >= 0)), name,
                   "a non-negative integer");
            const uint64_t uval = j.has_uint ? j.uint_val : static_cast<uint64_t>(j.int_val);
            expect(uval <= static_cast<uint64_t>((std::numeric_limits<T>::max)()), name,
                   "an integer in range");
            x = static_cast<T>(uval);
        } else if constexpr (std::is_integral_v<T>) {
            expect(j.type == JsonType::Number && j.has_int &&
                       j.int_val >= std::numeric_limits<T>::min() && j.int_val <= std::numeric_limits<T>::max(),
                   name, "an integer in range");
            x = static_cast<T>(j.int_val);
        } else if constexpr (std::is_enum_v<T>) {
            expect(j.type == JsonType::String, name, "a string");
            if (!j.str_val.empty()) {
                std::optional<T> e = enum_from_name(j.str_val, x);
                user_assert(e.has_value())
                    << "ProfileGuided: " << kScheduleJsonLabel << " field '" << name << "' has unknown value '"
                    << j.str_val << "'\n";
                x = *e;
            }
        } else if constexpr (std::is_same_v<T, std::string>) {
            expect(j.type == JsonType::String, name, "a string");
            x = j.str_val;
        } else {
            expect(j.type == JsonType::Object, name, "an object");
            JsonFieldReader sub(j.object_val);
            visit_fields(sub, x);
        }
    }
    template<typename T>
    static void read(const JsonValue &j, const char *name, std::vector<T> &xs) {
        expect(j.type == JsonType::Array, name, "an array");
        xs.clear();
        xs.reserve(j.array_val.size());
        for (const JsonValue &e : j.array_val) {
            T x{};
            read(e, name, x);
            xs.push_back(std::move(x));
        }
    }
    template<typename T>
    static void read(const JsonValue &j, const char *name, std::optional<T> &x) {
        if (j.type == JsonType::Null) {
            x.reset();
            return;
        }
        T v{};
        read(j, name, v);
        x = std::move(v);
    }

    // Upgrades legacy v2-v4 `"specializations"` and `"param_guards"` arrays onto `f.stage_specializations`.
    void upgrade_legacy_guards(FuncScheduleSpec &f) const {
        if (auto it = obj_.find("specializations"); it != obj_.end()) {
            expect(it->second.type == JsonType::Array, "specializations", "an array");
            for (const JsonValue &el : it->second.array_val) {
                expect(el.type == JsonType::Object, "specializations", "an object");
                JsonFieldReader sub(el.object_val);
                int dim_index = 0;
                int64_t min_val = 0;
                int64_t extent_val = 1;
                int modulus_val = 0;
                sub.field("dim_index", dim_index);
                sub.field("min_val", min_val);
                sub.field("extent_val", extent_val);
                sub.field("modulus_val", modulus_val);
                if (dim_index < 0) {
                    continue;
                }
                if (modulus_val >= 2) {
                    f.add_baseline_guard(
                        GuardAtom{GuardKind::DimModulus, {}, dim_index, min_val, modulus_val, true});
                } else if (extent_val > 0) {
                    f.add_baseline_guard(GuardAtom::output_dim_eq(dim_index, min_val, extent_val));
                }
            }
        }
        if (auto it = obj_.find("param_guards"); it != obj_.end()) {
            expect(it->second.type == JsonType::Array, "param_guards", "an array");
            for (const JsonValue &el : it->second.array_val) {
                expect(el.type == JsonType::Object, "param_guards", "an object");
                JsonFieldReader sub(el.object_val);
                int legacy_kind = 0;
                if (auto kit = el.object_val.find("kind"); kit != el.object_val.end()) {
                    const JsonValue &kj = kit->second;
                    if (kj.type == JsonType::Number && kj.has_int) {
                        user_assert(kj.int_val >= 0 && kj.int_val <= 3)
                            << "ProfileGuided: " << kScheduleJsonLabel
                            << " field 'kind' has unknown value " << kj.int_val << "\n";
                        legacy_kind = static_cast<int>(kj.int_val);
                    } else if (kj.type == JsonType::String) {
                        const std::string &ks = kj.str_val;
                        if (ks.empty() || ks == "0" || ks == "ScalarEq" || ks == "scalar_eq") {
                            legacy_kind = 0;
                        } else if (ks == "1" || ks == "BufferDimEq" || ks == "buffer_dim_eq") {
                            legacy_kind = 1;
                        } else if (ks == "2" || ks == "BufferStrideEq" || ks == "buffer_stride_eq") {
                            legacy_kind = 2;
                        } else if (ks == "3" || ks == "BufferModulus" || ks == "buffer_modulus") {
                            legacy_kind = 3;
                        } else {
                            user_error << "ProfileGuided: " << kScheduleJsonLabel
                                       << " field 'kind' has unknown value '" << ks << "'\n";
                        }
                    } else {
                        expect(false, "kind", "a string or integer");
                    }
                }
                std::string param_name;
                int dim_index = 0;
                int64_t min_val = 0;
                int64_t value = 1;
                sub.field("param_name", param_name);
                sub.field("dim_index", dim_index);
                sub.field("min_val", min_val);
                sub.field("value", value);
                if (param_name.empty()) {
                    continue;
                }
                switch (legacy_kind) {
                case 0:
                    f.add_baseline_guard(GuardAtom{GuardKind::ScalarEq, param_name, 0, 0, value, false});
                    break;
                case 1:
                    if (dim_index >= 0 && value >= 1) {
                        f.add_baseline_guard(
                            GuardAtom{GuardKind::DimEq, param_name, dim_index, min_val, value, false});
                    }
                    break;
                case 2:
                    if (dim_index >= 0) {
                        f.add_baseline_guard(
                            GuardAtom{GuardKind::StrideEq, param_name, dim_index, 0, value, false});
                    }
                    break;
                case 3:
                    if (dim_index >= 0 && value >= 2) {
                        f.add_baseline_guard(
                            GuardAtom{GuardKind::DimModulus, param_name, dim_index, 0, value, false});
                    }
                    break;
                default:
                    break;
                }
            }
        }
    }

private:
    static void expect(bool ok, const char *name, const char *what) {
        user_assert(ok) << "ProfileGuided: " << kScheduleJsonLabel << " field '" << name << "' must be " << what
                        << "\n";
    }

    const std::map<std::string, JsonValue> &obj_;
};

// Drops list entries that cannot be applied, as earlier JSON readers did: bound extents without
// a dim or a positive extent, empty consumer names, incomplete prefetches, and malformed guard atoms.
void drop_incomplete_entries(FuncScheduleSpec &f) {
    auto drop_bad_extents = [](std::vector<BoundExtentSpec> &bes) {
        bes.erase(std::remove_if(bes.begin(), bes.end(),
                                 [](const BoundExtentSpec &be) { return be.dim_var.empty() || be.extent <= 0; }),
                  bes.end());
    };
    auto drop_bad_prefetches = [](std::vector<PrefetchSpec> &pfs) {
        pfs.erase(std::remove_if(pfs.begin(), pfs.end(),
                                 [](const PrefetchSpec &pf) {
                                     return pf.target_func.empty() || pf.at_var.empty() ||
                                            pf.from_var.empty();
                                 }),
                  pfs.end());
    };
    std::function<void(StagingSpec &)> clean_staging = [&](StagingSpec &vn) {
        drop_bad_extents(vn.bound_extents);
        vn.consumer_funcs.erase(std::remove(vn.consumer_funcs.begin(), vn.consumer_funcs.end(), std::string{}),
                                vn.consumer_funcs.end());
        for (StageScheduleSpec &wst : vn.wrapper_stages) {
            drop_bad_prefetches(wst.prefetches);
        }
        for (StagingSpec &child : vn.nested_stagings) {
            clean_staging(child);
        }
    };
    auto is_malformed_guard = [](const GuardAtom &ga) {
        switch (ga.kind) {
        case GuardKind::ScalarEq:
        case GuardKind::ScalarLe:
            return ga.param_name.empty();
        case GuardKind::DimEq:
        case GuardKind::DimAtLeast:
            return ga.dim_index < 0 || ga.value < 1;
        case GuardKind::DimModulus:
            return ga.dim_index < 0 || ga.value < 2;
        case GuardKind::StrideEq:
            return ga.dim_index < 0;
        }
        return true;
    };
    drop_bad_extents(f.bound_extents);
    for (StagingSpec &vn : f.stagings) {
        clean_staging(vn);
    }
    for (StageScheduleSpec &st : f.stages) {
        drop_bad_prefetches(st.prefetches);
    }
    for (StageSpecialization &sp : f.stage_specializations) {
        sp.guards.erase(std::remove_if(sp.guards.begin(), sp.guards.end(), is_malformed_guard),
                        sp.guards.end());
        if (sp.stage_override.has_value()) {
            drop_bad_prefetches(sp.stage_override->prefetches);
        }
    }
    f.stage_specializations.erase(
        std::remove_if(f.stage_specializations.begin(), f.stage_specializations.end(),
                       [](const StageSpecialization &sp) { return sp.guards.empty(); }),
        f.stage_specializations.end());
}

// Builds the runtime `Halide::Expr` split factor for a `WorkGatedParallel` or `WaveBalanced`
// pure-loop split over `out_buf`, or returns an undefined `Expr` when constant `sp.factor` applies.
Expr build_symbolic_split_factor_expr(const OutputImageParam &out_buf,
                                      int dim_index,
                                      int cum_div,
                                      const SplitDirective &sp) {
    if (sp.symbolic_kind == SymbolicSplitKind::Constant || !out_buf.defined() ||
        dim_index < 0 || dim_index >= out_buf.dimensions()) {
        return Expr();
    }
    const int n_dims = out_buf.dimensions();
    Expr raw_ext = out_buf.dim(dim_index).extent();
    Expr dim_ext = (cum_div > 1) ?
                       Halide::max((raw_ext + (cum_div - 1)) / cum_div, 1) :
                       Halide::max(raw_ext, 1);

    switch (sp.symbolic_kind) {
    case SymbolicSplitKind::Constant:
        return Expr();
    case SymbolicSplitKind::WorkGatedParallel: {
        if (sp.min_work_units <= 0 || n_dims <= 0) {
            return Expr();
        }
        Expr work = Halide::cast<int64_t>(out_buf.dim(0).extent());
        for (int d = 1; d < n_dims; ++d) {
            work = work * Halide::cast<int64_t>(out_buf.dim(d).extent());
        }
        return Halide::select(work >= IntImm::make(Int(64), sp.min_work_units),
                              Expr(sp.factor),
                              dim_ext);
    }
    case SymbolicSplitKind::WaveBalanced: {
        if (sp.target_tasks < 1) {
            return Expr();
        }
        const int tasks = sp.target_tasks;
        const int64_t eff_min = (std::max<int64_t>)(tasks, sp.min_work_units);
        Expr cond = (Halide::cast<int64_t>(dim_ext) >= IntImm::make(Int(64), eff_min)) &&
                    ((dim_ext / tasks) * tasks == dim_ext);
        return Halide::select(cond, dim_ext / tasks, Expr(sp.factor));
    }
    }
    return Expr();
}

// Applies Func-level storage layout directives (`gpu_max_registers`, `reorder_storage`,
// `store_in`, `align_storage`, `bound_extent`, `bound_storage`, `fold_storage`) to `f`.
void apply_func_storage_directives(Func &f,
                                   const FuncScheduleSpec &spec,
                                   bool is_output,
                                   const Target &target,
                                   int func_handle,
                                   ScheduleExecutionLog *exec_log) {
    TargetDirectiveRegistry::instance().apply_func_directives(
        f, spec, is_output, target, func_handle, exec_log);
    if (spec.storage_order.size() >= 2) {
        std::vector<Var> storage_vars;
        std::vector<LoggedVarRef> logged_vars;
        std::set<std::string> seen;
        for (const auto &vname : spec.storage_order) {
            if (!vname.empty() && !seen.count(vname) && has_storage_dim(f, vname)) {
                seen.insert(vname);
                storage_vars.emplace_back(vname);
                logged_vars.push_back(LoggedVarRef::named(vname, false));
            }
        }
        if (storage_vars.size() >= 2) {
            f.reorder_storage(storage_vars);
            if (exec_log != nullptr && func_handle >= 0) {
                RecordedScheduleOp op;
                op.pass = ScheduleOpPass::StageAndGuard;
                op.kind = ScheduleOpKind::ReorderStorage;
                op.func_name = spec.func_name;
                op.target_handle = func_handle;
                op.stage_index = -1;
                op.vars = std::move(logged_vars);
                op.op = "reorder_storage";
                exec_log->push(std::move(op));
            }
        }
    }

    if (is_output) {
        return;
    }
    if (spec.memory_type != MemoryType::Auto) {
        f.store_in(spec.memory_type);
        if (exec_log != nullptr && func_handle >= 0) {
            RecordedScheduleOp op;
            op.pass = ScheduleOpPass::StageAndGuard;
            op.kind = ScheduleOpKind::StoreIn;
            op.func_name = spec.func_name;
            op.target_handle = func_handle;
            op.stage_index = -1;
            op.mem_type = spec.memory_type;
            op.op = "store_in";
            op.detail = memory_type_name(spec.memory_type);
            exec_log->push(std::move(op));
        }
    }
    if (!spec.align_dim_var.empty() && spec.align_modulus > 0 && has_storage_dim(f, spec.align_dim_var)) {
        f.align_storage(Var(spec.align_dim_var), spec.align_modulus);
        if (exec_log != nullptr && func_handle >= 0) {
            RecordedScheduleOp op;
            op.pass = ScheduleOpPass::StageAndGuard;
            op.kind = ScheduleOpKind::AlignStorage;
            op.func_name = spec.func_name;
            op.target_handle = func_handle;
            op.stage_index = -1;
            op.vars.push_back(LoggedVarRef::named(spec.align_dim_var, false));
            op.int_val = spec.align_modulus;
            op.op = "align_storage";
            op.detail = spec.align_dim_var + "," + std::to_string(spec.align_modulus);
            exec_log->push(std::move(op));
        }
    }
    for (const BoundExtentSpec &be : spec.bound_extents) {
        if (!be.dim_var.empty() && be.extent > 0 && has_storage_dim(f, be.dim_var)) {
            if (be.storage_only) {
                f.bound_storage(Var(be.dim_var), be.extent);
            } else {
                f.bound_extent(Var(be.dim_var), be.extent);
            }
            if (exec_log != nullptr && func_handle >= 0) {
                RecordedScheduleOp op;
                op.pass = ScheduleOpPass::StageAndGuard;
                op.kind = be.storage_only ? ScheduleOpKind::BoundStorage : ScheduleOpKind::BoundExtent;
                op.func_name = spec.func_name;
                op.target_handle = func_handle;
                op.stage_index = -1;
                op.vars.push_back(LoggedVarRef::named(be.dim_var, false));
                op.int_val = be.extent;
                op.op = be.storage_only ? "bound_storage" : "bound_extent";
                op.detail = be.dim_var + "," + std::to_string(be.extent);
                exec_log->push(std::move(op));
            }
        }
    }
    if (spec.fold_storage.has_value() &&
        !spec.fold_storage->dim_var.empty() &&
        spec.fold_storage->factor > 0 &&
        has_storage_dim(f, spec.fold_storage->dim_var)) {
        f.fold_storage(Var(spec.fold_storage->dim_var),
                       spec.fold_storage->factor,
                       spec.fold_storage->fold_forward);
        if (exec_log != nullptr && func_handle >= 0) {
            RecordedScheduleOp op;
            op.pass = ScheduleOpPass::StageAndGuard;
            op.kind = ScheduleOpKind::FoldStorage;
            op.func_name = spec.func_name;
            op.target_handle = func_handle;
            op.stage_index = -1;
            op.vars.push_back(LoggedVarRef::named(spec.fold_storage->dim_var, false));
            op.int_val = spec.fold_storage->factor;
            op.bool_val = spec.fold_storage->fold_forward;
            op.op = "fold_storage";
            op.detail = spec.fold_storage->dim_var + "," + std::to_string(spec.fold_storage->factor);
            exec_log->push(std::move(op));
        }
    }
}

// Applies associative `.rfactor(...)` decomposition on an update stage and schedules the
// synthesized intermediate `Func`. Mutates `f`, reassigns `stage` to the updated definition,
// and records `inter` in `rfactor_handles_out[st.stage_index]` for `FactorReduction` overrides.
void apply_stage_rfactor_directive(Func &f,
                                   Stage &stage,
                                   const FuncScheduleSpec &spec,
                                   const StageScheduleSpec &st,
                                   bool is_output,
                                   const Target &target,
                                   int func_handle,
                                   int owner_func_pos,
                                   std::map<int, Func> &rfactor_handles_out,
                                   std::map<int, int> &rfactor_handle_ids_out,
                                   ScheduleExecutionLog *exec_log) {
    if (!st.rfactor.enabled || st.stage_index < 1) {
        return;
    }
    const auto &rf = st.rfactor;
    const Dim *rdim = rf.rvar_name.empty() ? nullptr : find_stage_dim(stage, rf.rvar_name);
    if (!rdim || !rdim->is_rvar() ||
        rf.outer_rvar_name.empty() ||
        rf.inner_rvar_name.empty() ||
        rf.outer_rvar_name == rf.inner_rvar_name ||
        rf.helper_var_name.empty() ||
        rf.factor <= 0) {
        return;
    }

    const std::optional<int64_t> orig_ext = constant_rvar_extent(stage, rf.rvar_name);
    stage.split(RVar(rf.rvar_name),
                RVar(rf.outer_rvar_name),
                RVar(rf.inner_rvar_name),
                rf.factor,
                TailStrategy::GuardWithIf);
    Func inter = f.update(st.stage_index - 1).rfactor(RVar(rf.outer_rvar_name), Var(rf.helper_var_name));
    rfactor_handles_out[st.stage_index] = inter;
    stage = f.update(st.stage_index - 1);

    int inter_h = -1;
    if (exec_log != nullptr && func_handle >= 0) {
        RecordedScheduleOp sp_op;
        sp_op.pass = ScheduleOpPass::StageAndGuard;
        sp_op.kind = ScheduleOpKind::Split;
        sp_op.func_name = spec.func_name;
        sp_op.target_handle = func_handle;
        sp_op.stage_index = st.stage_index;
        sp_op.vars = {LoggedVarRef::named(rf.rvar_name, true),
                      LoggedVarRef::named(rf.outer_rvar_name, true),
                      LoggedVarRef::named(rf.inner_rvar_name, true)};
        sp_op.int_val = rf.factor;
        sp_op.tail = TailStrategy::GuardWithIf;
        sp_op.op = "split";
        exec_log->push(std::move(sp_op));

        const std::string base = (!spec.func_name.empty() ? spec.func_name : f.name()) + "_intm";
        inter_h = exec_log->add_handle(
            LoggedHandle{LoggedHandleKind::RFactorFunc, -1, owner_func_pos, base, ""});
        rfactor_handle_ids_out[st.stage_index] = inter_h;

        RecordedScheduleOp rf_op;
        rf_op.pass = ScheduleOpPass::StageAndGuard;
        rf_op.kind = ScheduleOpKind::DeclareRFactor;
        rf_op.func_name = spec.func_name;
        rf_op.target_handle = func_handle;
        rf_op.stage_index = st.stage_index;
        rf_op.result_handle = inter_h;
        rf_op.vars = {LoggedVarRef::named(rf.outer_rvar_name, true),
                      LoggedVarRef::named(rf.helper_var_name, false)};
        rf_op.op = "rfactor";
        rf_op.detail = rf.rvar_name + "," + std::to_string(rf.factor);
        exec_log->push(std::move(rf_op));
    }

    if (spec.placement == PlacementKind::ComputeRoot || is_output) {
        inter.compute_root();
        if (exec_log != nullptr && inter_h >= 0) {
            RecordedScheduleOp op;
            op.pass = ScheduleOpPass::StageAndGuard;
            op.kind = ScheduleOpKind::ComputeRoot;
            op.target_handle = inter_h;
            op.stage_index = 0;
            op.op = "compute_root";
            exec_log->push(std::move(op));
        }
    } else {
        inter.compute_at(f, Var::outermost());
        if (exec_log != nullptr && inter_h >= 0) {
            RecordedScheduleOp op;
            op.pass = ScheduleOpPass::StageAndGuard;
            op.kind = ScheduleOpKind::ComputeAt;
            op.target_handle = inter_h;
            op.stage_index = 0;
            op.ref_handle = func_handle;
            op.vars.push_back(LoggedVarRef::named("__outermost", false));
            op.op = "compute_at";
            exec_log->push(std::move(op));
        }
    }

    if (rf.vectorize_intermediate) {
        const Type elem_t = f.types().empty() ? Float(32) : f.types()[0];
        const int vec_w = std::max(2, target.natural_vector_size(elem_t));
        auto log_vec_whole = [&](int stg) {
            if (exec_log != nullptr && inter_h >= 0) {
                RecordedScheduleOp op;
                op.pass = ScheduleOpPass::StageAndGuard;
                op.kind = ScheduleOpKind::LoopBind;
                op.target_handle = inter_h;
                op.stage_index = stg;
                op.annotation = LoopAnnotation::Vectorize;
                op.vars.push_back(LoggedVarRef::named(rf.helper_var_name, false));
                op.op = "Vectorize";
                exec_log->push(std::move(op));
            }
        };
        auto log_vec_factored = [&](int stg) {
            if (exec_log != nullptr && inter_h >= 0) {
                RecordedScheduleOp op;
                op.pass = ScheduleOpPass::StageAndGuard;
                op.kind = ScheduleOpKind::VectorizeFactored;
                op.target_handle = inter_h;
                op.stage_index = stg;
                op.vars.push_back(LoggedVarRef::named(rf.helper_var_name, false));
                op.int_val = vec_w;
                op.tail = TailStrategy::GuardWithIf;
                op.op = "vectorize";
                exec_log->push(std::move(op));
            }
        };
        if (orig_ext.has_value() && *orig_ext > 0) {
            const int64_t outer_ext = (*orig_ext + rf.factor - 1) / rf.factor;
            if (outer_ext >= kRFactorMinVectorSlices && outer_ext <= kRFactorMaxWholeVectorSlices) {
                inter.vectorize(Var(rf.helper_var_name));
                inter.update(0).vectorize(Var(rf.helper_var_name));
                log_vec_whole(0);
                log_vec_whole(1);
            } else if (outer_ext > kRFactorMaxWholeVectorSlices) {
                inter.vectorize(Var(rf.helper_var_name), vec_w, TailStrategy::GuardWithIf);
                inter.update(0).vectorize(Var(rf.helper_var_name), vec_w, TailStrategy::GuardWithIf);
                log_vec_factored(0);
                log_vec_factored(1);
            }
        } else {
            inter.vectorize(Var(rf.helper_var_name), vec_w, TailStrategy::GuardWithIf);
            inter.update(0).vectorize(Var(rf.helper_var_name), vec_w, TailStrategy::GuardWithIf);
            log_vec_factored(0);
            log_vec_factored(1);
        }
        return;
    }

    if ((spec.placement == PlacementKind::ComputeRoot || is_output) && !target.has_gpu_feature()) {
        // Pad intermediate slices to hardware cache lines (128B on Apple Silicon, 64B elsewhere)
        // so threads updating distinct `u` lanes never false-share.
        const Type elem_t = f.types().empty() ? Float(32) : f.types()[0];
        const int line_bytes =
            (target.arch == Target::ARM && (target.os == Target::MacOS || target.os == Target::IOS)) ? 128 : 64;
        const int cl_elems = std::max(2, line_bytes / std::max(1, elem_t.bytes()));
        if (inter.args().size() >= 2) {
            inter.align_storage(inter.args()[0], cl_elems);
            if (exec_log != nullptr && inter_h >= 0) {
                RecordedScheduleOp op;
                op.pass = ScheduleOpPass::StageAndGuard;
                op.kind = ScheduleOpKind::AlignStorage;
                op.target_handle = inter_h;
                op.stage_index = 0;
                op.vars.push_back(LoggedVarRef::wrapper_arg(inter_h, 0));
                op.int_val = cl_elems;
                op.op = "align_storage";
                exec_log->push(std::move(op));
            }
        }
        inter.parallel(Var(rf.helper_var_name));
        if (exec_log != nullptr && inter_h >= 0) {
            RecordedScheduleOp op;
            op.pass = ScheduleOpPass::StageAndGuard;
            op.kind = ScheduleOpKind::LoopBind;
            op.target_handle = inter_h;
            op.stage_index = 0;
            op.annotation = LoopAnnotation::Parallel;
            op.vars.push_back(LoggedVarRef::named(rf.helper_var_name, false));
            op.op = "Parallel";
            exec_log->push(std::move(op));
        }

        std::vector<VarOrRVar> upd_order;
        std::vector<LoggedVarRef> logged_upd_order;
        const auto &intm_upd_dims = inter.update(0).get_schedule().dims();
        for (size_t di = 0; di < intm_upd_dims.size(); ++di) {
            const Dim &d = intm_upd_dims[di];
            const std::string sname = short_dim_name(d.var);
            if (d.var != Var::outermost().name() && sname != rf.helper_var_name) {
                upd_order.push_back(d.is_rvar() ? VarOrRVar(RVar(sname)) : VarOrRVar(Var(sname)));
                if (d.is_rvar() && inter_h >= 0) {
                    logged_upd_order.push_back(
                        LoggedVarRef::stage_dim(inter_h, /*stg_idx=*/1, static_cast<int>(di), true));
                } else {
                    logged_upd_order.push_back(LoggedVarRef::named(sname, d.is_rvar()));
                }
            }
        }
        upd_order.emplace_back(Var(rf.helper_var_name));
        logged_upd_order.push_back(LoggedVarRef::named(rf.helper_var_name, false));
        if (upd_order.size() >= 2) {
            inter.update(0).reorder(upd_order);
            if (exec_log != nullptr && inter_h >= 0) {
                RecordedScheduleOp op;
                op.pass = ScheduleOpPass::StageAndGuard;
                op.kind = ScheduleOpKind::Reorder;
                op.target_handle = inter_h;
                op.stage_index = 1;
                op.vars = std::move(logged_upd_order);
                op.op = "reorder";
                exec_log->push(std::move(op));
            }
        }
        inter.update(0).parallel(Var(rf.helper_var_name));
        if (exec_log != nullptr && inter_h >= 0) {
            RecordedScheduleOp op;
            op.pass = ScheduleOpPass::StageAndGuard;
            op.kind = ScheduleOpKind::LoopBind;
            op.target_handle = inter_h;
            op.stage_index = 1;
            op.annotation = LoopAnnotation::Parallel;
            op.vars.push_back(LoggedVarRef::named(rf.helper_var_name, false));
            op.op = "Parallel";
            exec_log->push(std::move(op));
        }
    }
}

// Applies `.split`, `.fuse`, `.reorder`, atomicity, loop-type bindings, per-loop `.partition`,
// target directives, and CPU `.prefetch` to `stage`.
void apply_stage_reshaping_and_bindings(const Func &f,
                                        Stage &stage,
                                        const FuncScheduleSpec &spec,
                                        const StageScheduleSpec &st,
                                        bool self_wrapped,
                                        const std::map<std::string, Func> &name_to_func,
                                        const std::map<std::string, PlacementKind> &name_to_placement,
                                        const std::map<std::string, int> &name_to_handle,
                                        const Target &target,
                                        int target_handle,
                                        int log_stage_index,
                                        int func_handle_for_sym_split,
                                        ScheduleExecutionLog *exec_log) {
    const std::vector<OutputImageParam> out_bufs = f.output_buffers();
    const std::vector<std::string> &pure_args = f.function().args();
    std::map<std::string, std::pair<int, int>> pure_dim_origin;
    if (!out_bufs.empty()) {
        const size_t n_dim = (std::min)(pure_args.size(), static_cast<size_t>(out_bufs[0].dimensions()));
        for (size_t d = 0; d < n_dim; ++d) {
            pure_dim_origin[pure_args[d]] = {static_cast<int>(d), 1};
        }
    }

    for (const auto &sp : st.splits) {
        if (sp.factor <= 0 || sp.old_var.empty() || sp.outer_var.empty() ||
            sp.inner_var.empty() || sp.outer_var == sp.inner_var) {
            continue;
        }
        if (st.rfactor.enabled && st.stage_index >= 1 && sp.is_rvar && sp.old_var == st.rfactor.rvar_name) {
            continue;
        }
        const Dim *d = find_stage_dim(stage, sp.old_var);
        if (!d) {
            continue;
        }
        const bool is_rv = d->is_rvar();
        const TailStrategy tail = sanitize_tail_strategy(sp.tail, is_rv, st.stage_index);

        LoggedSymbolicSplit sym_info;
        Expr sym_factor_expr;
        if (!is_rv && sp.symbolic_kind != SymbolicSplitKind::Constant && !out_bufs.empty()) {
            auto oit = pure_dim_origin.find(sp.old_var);
            if (oit != pure_dim_origin.end()) {
                const int dim_idx = oit->second.first;
                const int cum_div = oit->second.second;
                sym_factor_expr = build_symbolic_split_factor_expr(out_bufs[0], dim_idx, cum_div, sp);
                if (sym_factor_expr.defined()) {
                    sym_info.kind = sp.symbolic_kind;
                    sym_info.func_handle = func_handle_for_sym_split;
                    sym_info.dim_index = dim_idx;
                    sym_info.cum_div = cum_div;
                    sym_info.num_output_dims = out_bufs[0].dimensions();
                    sym_info.min_work_units = sp.min_work_units;
                    sym_info.target_tasks = sp.target_tasks;
                }
            }
        }
        if (!is_rv) {
            auto oit = pure_dim_origin.find(sp.old_var);
            if (oit != pure_dim_origin.end()) {
                const int dim_idx = oit->second.first;
                const int cum_div = oit->second.second;
                pure_dim_origin.erase(sp.inner_var);
                if (!sym_factor_expr.defined()) {
                    pure_dim_origin[sp.outer_var] = {dim_idx, cum_div * (std::max)(1, sp.factor)};
                } else {
                    pure_dim_origin.erase(sp.outer_var);
                }
            }
        }

        if (is_rv) {
            stage.split(RVar(sp.old_var), RVar(sp.outer_var), RVar(sp.inner_var), sp.factor, tail);
        } else if (sym_factor_expr.defined()) {
            stage.split(Var(sp.old_var), Var(sp.outer_var), Var(sp.inner_var), sym_factor_expr, tail);
        } else {
            stage.split(Var(sp.old_var), Var(sp.outer_var), Var(sp.inner_var), sp.factor, tail);
        }

        if (exec_log != nullptr && target_handle >= 0) {
            RecordedScheduleOp op;
            op.pass = ScheduleOpPass::StageAndGuard;
            op.kind = ScheduleOpKind::Split;
            op.func_name = spec.func_name;
            op.target_handle = target_handle;
            op.stage_index = log_stage_index;
            op.vars = {LoggedVarRef::named(sp.old_var, is_rv),
                       LoggedVarRef::named(sp.outer_var, is_rv),
                       LoggedVarRef::named(sp.inner_var, is_rv)};
            op.int_val = sp.factor;
            op.tail = tail;
            op.symbolic_split = sym_info;
            op.op = "split";
            op.detail = sp.old_var + "," + std::to_string(sp.factor);
            exec_log->push(std::move(op));
        }
    }

    auto apply_fuses = [&]() {
        for (const auto &fu : st.fuses) {
            if (fu.var1.empty() || fu.var2.empty() || fu.fused_var.empty() || fu.var1 == fu.var2) {
                continue;
            }
            const Dim *d1 = find_stage_dim(stage, fu.var1);
            const Dim *d2 = find_stage_dim(stage, fu.var2);
            if (!d1 || !d2 || d1->is_rvar() != d2->is_rvar()) {
                continue;
            }
            const bool is_rv = d1->is_rvar();
            if (is_rv) {
                stage.fuse(RVar(fu.var1), RVar(fu.var2), RVar(fu.fused_var));
            } else {
                stage.fuse(Var(fu.var1), Var(fu.var2), Var(fu.fused_var));
            }
            if (exec_log != nullptr && target_handle >= 0) {
                RecordedScheduleOp op;
                op.pass = ScheduleOpPass::StageAndGuard;
                op.kind = ScheduleOpKind::Fuse;
                op.func_name = spec.func_name;
                op.target_handle = target_handle;
                op.stage_index = log_stage_index;
                op.vars = {LoggedVarRef::named(fu.var1, is_rv),
                           LoggedVarRef::named(fu.var2, is_rv),
                           LoggedVarRef::named(fu.fused_var, is_rv)};
                op.op = "fuse";
                exec_log->push(std::move(op));
            }
        }
    };

    auto apply_reorder = [&]() {
        if (st.reorder_vars.size() < 2) {
            return;
        }
        std::vector<VarOrRVar> order;
        std::vector<LoggedVarRef> logged_order;
        std::set<std::string> seen_dims;
        for (size_t ri = 0; ri < st.reorder_vars.size(); ++ri) {
            std::string vname = st.reorder_vars[ri];
            if (st.rfactor.enabled && st.stage_index >= 1 && vname == st.rfactor.rvar_name) {
                vname = st.rfactor.outer_rvar_name;
            }
            if (vname == "__outermost") {
                if (ri + 1 == st.reorder_vars.size() && !seen_dims.count("__outermost")) {
                    seen_dims.insert("__outermost");
                    order.emplace_back(Var::outermost());
                    logged_order.push_back(LoggedVarRef::named("__outermost", false));
                }
                continue;
            }
            const Dim *d = find_stage_dim(stage, vname);
            if (!d || seen_dims.count(d->var)) {
                continue;
            }
            seen_dims.insert(d->var);
            order.push_back(d->is_rvar() ? VarOrRVar(RVar(vname)) : VarOrRVar(Var(vname)));
            logged_order.push_back(LoggedVarRef::named(vname, d->is_rvar()));
        }
        if (order.size() >= 2) {
            stage.reorder(order);
            if (exec_log != nullptr && target_handle >= 0) {
                RecordedScheduleOp op;
                op.pass = ScheduleOpPass::StageAndGuard;
                op.kind = ScheduleOpKind::Reorder;
                op.func_name = spec.func_name;
                op.target_handle = target_handle;
                op.stage_index = log_stage_index;
                op.vars = std::move(logged_order);
                op.op = "reorder";
                exec_log->push(std::move(op));
            }
        }
    };

    if (should_reorder_before_fuse(st, [&](const std::string &v) { return find_stage_dim(stage, v) != nullptr; })) {
        apply_reorder();
        apply_fuses();
    } else {
        apply_fuses();
        apply_reorder();
    }

    if (st.allow_race_conditions) {
        stage.allow_race_conditions();
        if (exec_log != nullptr && target_handle >= 0) {
            RecordedScheduleOp op;
            op.pass = ScheduleOpPass::StageAndGuard;
            op.kind = ScheduleOpKind::AllowRaceConditions;
            op.func_name = spec.func_name;
            op.target_handle = target_handle;
            op.stage_index = log_stage_index;
            op.op = "allow_race_conditions";
            exec_log->push(std::move(op));
        }
    }
    if (st.use_atomic) {
        stage.atomic();
        if (exec_log != nullptr && target_handle >= 0) {
            RecordedScheduleOp op;
            op.pass = ScheduleOpPass::StageAndGuard;
            op.kind = ScheduleOpKind::Atomic;
            op.func_name = spec.func_name;
            op.target_handle = target_handle;
            op.stage_index = log_stage_index;
            op.op = "atomic";
            exec_log->push(std::move(op));
        }
    }
    if (spec.never_partition_all) {
        stage.never_partition_all();
        if (exec_log != nullptr && target_handle >= 0) {
            RecordedScheduleOp op;
            op.pass = ScheduleOpPass::StageAndGuard;
            op.kind = ScheduleOpKind::NeverPartitionAll;
            op.func_name = spec.func_name;
            op.target_handle = target_handle;
            op.stage_index = log_stage_index;
            op.op = "never_partition_all";
            exec_log->push(std::move(op));
        }
    }

    int gpu_block_count = 0;
    int gpu_thread_count = 0;
    for (const auto &b : st.bindings) {
        if (b.var.empty()) {
            continue;
        }
        const Dim *dim_entry = (b.var == "__outermost") ? nullptr : find_stage_dim(stage, b.var);
        if (b.var != "__outermost" && dim_entry == nullptr) {
            continue;
        }
        const bool is_rv = (dim_entry != nullptr) ? dim_entry->is_rvar() : b.is_rvar;
        const VarOrRVar loop_var = (b.var == "__outermost") ?
                                       VarOrRVar(Var::outermost()) :
                                       (is_rv ? VarOrRVar(RVar(b.var)) : VarOrRVar(Var(b.var)));

        bool applied_ann = false;
        switch (b.annotation) {
        case LoopAnnotation::Serial:
            break;
        case LoopAnnotation::Vectorize:
            stage.vectorize(loop_var);
            applied_ann = true;
            break;
        case LoopAnnotation::Parallel:
            if (!(self_wrapped && !target.has_gpu_feature())) {
                stage.parallel(loop_var);
                applied_ann = true;
            }
            break;
        case LoopAnnotation::Unroll:
            stage.unroll(loop_var);
            applied_ann = true;
            break;
        case LoopAnnotation::GPUBlock:
            if (!self_wrapped && gpu_block_count < kMaxGpuLoopDims) {
                stage.gpu_blocks(loop_var);
                ++gpu_block_count;
                applied_ann = true;
            }
            break;
        case LoopAnnotation::GPUThread:
            if (gpu_thread_count < kMaxGpuLoopDims) {
                stage.gpu_threads(loop_var);
                ++gpu_thread_count;
                applied_ann = true;
            }
            break;
        case LoopAnnotation::GPULane:
            stage.gpu_lanes(loop_var);
            applied_ann = true;
            break;
        }
        if (applied_ann && exec_log != nullptr && target_handle >= 0) {
            RecordedScheduleOp op;
            op.pass = ScheduleOpPass::StageAndGuard;
            op.kind = ScheduleOpKind::LoopBind;
            op.func_name = spec.func_name;
            op.target_handle = target_handle;
            op.stage_index = log_stage_index;
            op.annotation = b.annotation;
            op.vars.push_back(LoggedVarRef::named(b.var, is_rv));
            op.op = loop_annotation_name(b.annotation);
            op.detail = b.var;
            exec_log->push(std::move(op));
        }

        if (b.partition != Partition::Auto) {
            stage.partition(loop_var, b.partition);
            if (exec_log != nullptr && target_handle >= 0) {
                RecordedScheduleOp op;
                op.pass = ScheduleOpPass::StageAndGuard;
                op.kind = ScheduleOpKind::PartitionLoop;
                op.func_name = spec.func_name;
                op.target_handle = target_handle;
                op.stage_index = log_stage_index;
                op.partition = b.partition;
                op.vars.push_back(LoggedVarRef::named(b.var, is_rv));
                op.op = "partition";
                op.detail = b.var + "," + partition_name(b.partition);
                exec_log->push(std::move(op));
            }
        }
    }

    TargetDirectiveRegistry::instance().apply_stage_directives(
        stage, st, target, target_handle, log_stage_index, exec_log);

    if (!target.has_gpu_feature()) {
        for (const PrefetchSpec &pf : st.prefetches) {
            if (pf.target_func.empty() || pf.at_var.empty() || pf.from_var.empty() || pf.offset < 1) {
                continue;
            }
            auto f_it = name_to_func.find(pf.target_func);
            auto p_it = name_to_placement.find(pf.target_func);
            if (f_it == name_to_func.end() || p_it == name_to_placement.end() ||
                p_it->second != PlacementKind::ComputeRoot) {
                continue;
            }
            const Dim *at_d = find_stage_dim(stage, pf.at_var);
            const Dim *from_d = find_stage_dim(stage, pf.from_var);
            if (at_d == nullptr || from_d == nullptr) {
                continue;
            }
            stage.prefetch(f_it->second,
                           make_stage_var_or_rvar(stage, pf.at_var, false),
                           make_stage_var_or_rvar(stage, pf.from_var, false),
                           pf.offset,
                           PrefetchBoundStrategy::NonFaulting);
            if (exec_log != nullptr && target_handle >= 0) {
                auto h_it = name_to_handle.find(pf.target_func);
                const int pf_h = (h_it != name_to_handle.end()) ? h_it->second : -1;
                if (pf_h >= 0) {
                    RecordedScheduleOp op;
                    op.pass = ScheduleOpPass::StageAndGuard;
                    op.kind = ScheduleOpKind::Prefetch;
                    op.func_name = spec.func_name;
                    op.target_handle = target_handle;
                    op.stage_index = log_stage_index;
                    op.ref_handle = pf_h;
                    op.vars = {LoggedVarRef::named(pf.at_var, at_d->is_rvar()),
                               LoggedVarRef::named(pf.from_var, from_d->is_rvar())};
                    op.int_val = pf.offset;
                    op.op = "prefetch";
                    exec_log->push(std::move(op));
                }
            }
        }
    }
}

// Applies Pass 2 placement (`compute_inline`, `compute_root`, `compute_at`, `store_at`, `hoist_storage`).
// Adapts a stage schedule for a user-authored `.specialize(cond)` branch: when `cond` asserts a
// unit-stride non-0 axis (e.g. interleaved channels `stride.2 == 1`) on CPU and that pure `Var`
// is unsplit, unfused, unanchored, and serial, moves it innermost (and unrolls it if `cond` also
// pins a small constant extent `<= 8`).
StageScheduleSpec adapt_stage_for_user_specialization(const Func &f,
                                                      const StageScheduleSpec &base_st,
                                                      const Expr &condition,
                                                      const std::set<std::string> &anchored_vars,
                                                      const Target &target) {
    StageScheduleSpec out = base_st;
    if (target.has_gpu_feature() || !condition.defined() || base_st.stage_index != 0) {
        return out;
    }
    int unit_stride_dim = -1;
    std::map<int, int64_t> pinned_extents;
    auto check_eq = [&](const Expr &lhs, const Expr &rhs) {
        const Variable *v = lhs.as<Variable>();
        const auto val = as_const_int(rhs);
        if (!v || !val) {
            return;
        }
        const size_t s_pos = v->name.rfind(".stride.");
        if (s_pos != std::string::npos && *val == 1) {
            const int d = std::atoi(v->name.c_str() + s_pos + 8);
            if (d >= 1) {
                unit_stride_dim = d;
            }
        }
        const size_t e_pos = v->name.rfind(".extent.");
        if (e_pos != std::string::npos && *val >= 1) {
            const int d = std::atoi(v->name.c_str() + e_pos + 8);
            if (d >= 0) {
                pinned_extents[d] = *val;
            }
        }
    };
    visit_with(condition, [&](auto *self, const EQ *op) {
        check_eq(op->a, op->b);
        check_eq(op->b, op->a);
        self->visit_base(op);
    });

    const std::vector<std::string> &pure_args = f.function().args();
    if (unit_stride_dim < 1 || static_cast<size_t>(unit_stride_dim) >= pure_args.size()) {
        return out;
    }
    const std::string &dim_var = pure_args[static_cast<size_t>(unit_stride_dim)];
    if (anchored_vars.count(dim_var) > 0) {
        return out;
    }
    for (const SplitDirective &sp : out.splits) {
        if (sp.old_var == dim_var || sp.outer_var == dim_var || sp.inner_var == dim_var) {
            return out;
        }
    }
    for (const FuseDirective &fu : out.fuses) {
        if (fu.var1 == dim_var || fu.var2 == dim_var || fu.fused_var == dim_var) {
            return out;
        }
    }
    bool already_unrolled = false;
    for (const LoopBinding &lb : out.bindings) {
        if (lb.var == dim_var) {
            if (lb.annotation == LoopAnnotation::Unroll) {
                already_unrolled = true;
            } else if (lb.annotation != LoopAnnotation::Serial) {
                return out;
            }
        }
    }
    auto it = std::find(out.reorder_vars.begin(), out.reorder_vars.end(), dim_var);
    if (it != out.reorder_vars.end() && it != out.reorder_vars.begin()) {
        out.reorder_vars.erase(it);
        out.reorder_vars.insert(out.reorder_vars.begin(), dim_var);
        auto eit = pinned_extents.find(unit_stride_dim);
        if (!already_unrolled && eit != pinned_extents.end() && eit->second >= 2 && eit->second <= 8) {
            out.bindings.push_back(LoopBinding{dim_var, LoopAnnotation::Unroll, false});
        }
    }
    return out;
}

// Recursively propagates `st` onto any pre-existing user-authored `.specialize(cond)` branches
// attached to `def` (preserving `.specialize_fail()` branches untouched).
void apply_stage_to_user_specializations(Func &f,
                                         Stage &parent_stage,
                                         const Definition &def,
                                         const FuncScheduleSpec &spec,
                                         const StageScheduleSpec &st,
                                         bool self_wrapped,
                                         const std::set<std::string> &anchored_vars,
                                         const std::map<std::string, Func> &name_to_func,
                                         const std::map<std::string, PlacementKind> &name_to_placement,
                                         const std::map<std::string, int> &name_to_handle,
                                         const Target &target) {
    if (!def.defined() || def.specializations().empty()) {
        return;
    }
    const std::vector<Specialization> specs = def.specializations();
    for (const Specialization &sp : specs) {
        if (!sp.failure_message.empty() || !sp.condition.defined()) {
            continue;
        }
        Stage branch = parent_stage.specialize(sp.condition);
        const StageScheduleSpec branch_st =
            adapt_stage_for_user_specialization(f, st, sp.condition, anchored_vars, target);
        apply_stage_reshaping_and_bindings(
            f, branch, spec, branch_st, self_wrapped,
            name_to_func, name_to_placement, name_to_handle, target,
            /*target_handle=*/-1, /*log_stage_index=*/0, /*func_handle_for_sym_split=*/-1, nullptr);
        apply_stage_to_user_specializations(
            f, branch, sp.definition, spec, branch_st, self_wrapped, anchored_vars,
            name_to_func, name_to_placement, name_to_handle, target);
    }
}

// Applies flat 1-level `StageSpecialization` entries with `stage_override.has_value()` onto
// unsplit stage definitions of `f` prior to mutating `f`'s fallback stage schedules.
void apply_stage_override_specializations(Pipeline &pipeline,
                                          Func &f,
                                          const FuncScheduleSpec &spec,
                                          bool self_wrapped,
                                          const std::set<int> &stages_with_user_specs,
                                          const std::map<std::string, Func> &name_to_func,
                                          const std::map<std::string, PlacementKind> &name_to_placement,
                                          const std::map<std::string, int> &name_to_handle,
                                          const Target &target,
                                          int func_handle,
                                          int owner_func_pos,
                                          ScheduleExecutionLog *exec_log) {
    if (spec.stage_specializations.empty() || f.is_extern() ||
        !spec.compute_with_func.empty() || spec.async_producer) {
        return;
    }
    for (const StageSpecialization &sp : spec.stage_specializations) {
        if (!sp.stage_override.has_value()) {
            continue;
        }
        if (sp.stage_index < 0 ||
            (sp.stage_index == 0 && !f.function().has_pure_definition()) ||
            (sp.stage_index >= 1 && sp.stage_index - 1 >= f.num_update_definitions()) ||
            stages_with_user_specs.count(sp.stage_index) > 0) {
            continue;
        }
        std::vector<GuardAtom> resolved_atoms;
        Expr cond = evaluate_guard_atoms(pipeline, f, sp.guards, /*has_override=*/true, &resolved_atoms);
        if (!cond.defined() || resolved_atoms.empty()) {
            continue;
        }
        Stage target_stage = (sp.stage_index == 0) ? Stage(f) : f.update(sp.stage_index - 1);
        Stage branch = target_stage.specialize(cond);

        int branch_handle = -1;
        if (exec_log != nullptr && func_handle >= 0) {
            RecordedScheduleOp b_open;
            b_open.pass = ScheduleOpPass::StageAndGuard;
            b_open.kind = ScheduleOpKind::BeginBlock;
            b_open.target_handle = func_handle;
            b_open.op = "begin_block";
            exec_log->push(std::move(b_open));

            branch_handle = exec_log->add_handle(
                LoggedHandle{LoggedHandleKind::SpecializeStage, -1, owner_func_pos, "pg_spec_st", ""});
            RecordedScheduleOp sp_op;
            sp_op.pass = ScheduleOpPass::StageAndGuard;
            sp_op.kind = ScheduleOpKind::Specialize;
            sp_op.func_name = spec.func_name;
            sp_op.target_handle = func_handle;
            sp_op.stage_index = sp.stage_index;
            sp_op.result_handle = branch_handle;
            sp_op.guard_atoms = std::move(resolved_atoms);
            sp_op.op = "specialize";
            exec_log->push(std::move(sp_op));
        }

        StageScheduleSpec override_st = *sp.stage_override;
        override_st.stage_index = sp.stage_index;
        override_st.rfactor.enabled = false;
        apply_stage_reshaping_and_bindings(
            f, branch, spec, override_st, self_wrapped,
            name_to_func, name_to_placement, name_to_handle, target,
            branch_handle, /*log_stage_index=*/0, func_handle, exec_log);

        if (exec_log != nullptr && branch_handle >= 0) {
            RecordedScheduleOp b_close;
            b_close.pass = ScheduleOpPass::StageAndGuard;
            b_close.kind = ScheduleOpKind::EndBlock;
            b_close.target_handle = func_handle;
            b_close.op = "end_block";
            exec_log->push(std::move(b_close));
        }
    }
}

void apply_func_placement_directives(Func &f,
                                     const FuncScheduleSpec &spec,
                                     bool is_output,
                                     const std::map<std::string, Func> &name_to_func,
                                     const std::map<std::string, int> &name_to_handle,
                                     const Target &target,
                                     int func_handle,
                                     ScheduleExecutionLog *exec_log) {
    auto log_root = [&]() {
        if (exec_log != nullptr && func_handle >= 0) {
            RecordedScheduleOp op;
            op.pass = ScheduleOpPass::Placement;
            op.kind = ScheduleOpKind::ComputeRoot;
            op.func_name = spec.func_name;
            op.target_handle = func_handle;
            op.stage_index = -1;
            op.op = "compute_root";
            exec_log->push(std::move(op));
        }
    };
    auto lookup_handle = [&](const std::string &fn_name) -> int {
        auto it = name_to_handle.find(fn_name);
        return it != name_to_handle.end() ? it->second : -1;
    };

    if (is_output) {
        f.compute_root();
        log_root();
        return;
    }

    switch (spec.placement) {
    case PlacementKind::ComputeInline:
        if (f.function().is_pure() && f.function().can_be_inlined()) {
            f.compute_inline();
            if (exec_log != nullptr && func_handle >= 0) {
                RecordedScheduleOp op;
                op.pass = ScheduleOpPass::Placement;
                op.kind = ScheduleOpKind::ComputeInline;
                op.func_name = spec.func_name;
                op.target_handle = func_handle;
                op.stage_index = -1;
                op.op = "compute_inline";
                exec_log->push(std::move(op));
            }
        }
        break;

    case PlacementKind::ComputeRoot:
        f.compute_root();
        log_root();
        break;

    case PlacementKind::ComputeAt: {
        auto cons_it = name_to_func.find(spec.compute_at_func);
        if (cons_it == name_to_func.end() || spec.compute_at_var.empty()) {
            f.compute_root();
            log_root();
            break;
        }
        const Func &cons = cons_it->second;
        const int cons_h = lookup_handle(spec.compute_at_func);
        compute_at_target(f, cons, spec.compute_at_var);
        if (exec_log != nullptr && func_handle >= 0 && cons_h >= 0) {
            const bool is_rv = is_rvar_on_func(cons, spec.compute_at_var);
            exec_log->resolved_rvar_vars[{spec.compute_at_func, spec.compute_at_var}] = is_rv;
            RecordedScheduleOp op;
            op.pass = ScheduleOpPass::Placement;
            op.kind = ScheduleOpKind::ComputeAt;
            op.func_name = spec.func_name;
            op.target_handle = func_handle;
            op.stage_index = -1;
            op.ref_handle = cons_h;
            op.vars.push_back(LoggedVarRef::named(spec.compute_at_var, is_rv));
            op.op = "compute_at";
            op.detail = spec.compute_at_func + "." + spec.compute_at_var;
            exec_log->push(std::move(op));
        }
        if (spec.hoist_storage && !f.is_extern()) {
            const std::string hoist_var = resolve_legal_hoist_var(cons, spec.compute_at_var);
            if (exec_log != nullptr) {
                exec_log->resolved_hoist_vars[{spec.compute_at_func, spec.compute_at_var}] = hoist_var;
            }
            if (!hoist_var.empty() && hoist_var != spec.compute_at_var) {
                hoist_storage_target(f, cons, hoist_var);
                if (exec_log != nullptr && func_handle >= 0 && cons_h >= 0) {
                    const bool h_rv = is_rvar_on_func(cons, hoist_var);
                    exec_log->resolved_rvar_vars[{spec.compute_at_func, hoist_var}] = h_rv;
                    RecordedScheduleOp op;
                    op.pass = ScheduleOpPass::Placement;
                    op.kind = ScheduleOpKind::HoistStorage;
                    op.func_name = spec.func_name;
                    op.target_handle = func_handle;
                    op.stage_index = -1;
                    op.ref_handle = cons_h;
                    op.vars.push_back(LoggedVarRef::named(hoist_var, h_rv));
                    op.op = "hoist_storage";
                    op.detail = spec.compute_at_func + "." + hoist_var;
                    exec_log->push(std::move(op));
                }
            }
        }
        break;
    }

    case PlacementKind::StoreAtComputeAt: {
        auto comp_it = name_to_func.find(spec.compute_at_func);
        const std::string &store_func_name = spec.store_at_func.empty() ? spec.compute_at_func : spec.store_at_func;
        auto store_it = name_to_func.find(store_func_name);
        if (comp_it == name_to_func.end() || spec.compute_at_var.empty()) {
            f.compute_root();
            log_root();
            break;
        }
        const Func &comp_cons = comp_it->second;
        const int comp_h = lookup_handle(spec.compute_at_func);
        const bool has_distinct_store = (store_it != name_to_func.end() && !spec.store_at_var.empty());
        const int store_h = has_distinct_store ? lookup_handle(store_func_name) : -1;
        if (has_distinct_store) {
            store_at_target(f, store_it->second, spec.store_at_var);
            if (exec_log != nullptr && func_handle >= 0 && (spec.store_at_var == "__root" || store_h >= 0)) {
                const bool s_rv = (spec.store_at_var != "__root") &&
                                  is_rvar_on_func(store_it->second, spec.store_at_var);
                if (spec.store_at_var != "__root") {
                    exec_log->resolved_rvar_vars[{store_func_name, spec.store_at_var}] = s_rv;
                }
                RecordedScheduleOp op;
                op.pass = ScheduleOpPass::Placement;
                op.kind = ScheduleOpKind::StoreAt;
                op.func_name = spec.func_name;
                op.target_handle = func_handle;
                op.stage_index = -1;
                op.ref_handle = store_h;
                op.vars.push_back(LoggedVarRef::named(spec.store_at_var, s_rv));
                op.op = "store_at";
                op.detail = store_func_name + "." + spec.store_at_var;
                exec_log->push(std::move(op));
            }
        }
        compute_at_target(f, comp_cons, spec.compute_at_var);
        if (exec_log != nullptr && func_handle >= 0 && comp_h >= 0) {
            const bool c_rv = is_rvar_on_func(comp_cons, spec.compute_at_var);
            exec_log->resolved_rvar_vars[{spec.compute_at_func, spec.compute_at_var}] = c_rv;
            RecordedScheduleOp op;
            op.pass = ScheduleOpPass::Placement;
            op.kind = ScheduleOpKind::ComputeAt;
            op.func_name = spec.func_name;
            op.target_handle = func_handle;
            op.stage_index = -1;
            op.ref_handle = comp_h;
            op.vars.push_back(LoggedVarRef::named(spec.compute_at_var, c_rv));
            op.op = "compute_at";
            op.detail = spec.compute_at_func + "." + spec.compute_at_var;
            exec_log->push(std::move(op));
        }
        if (spec.hoist_storage && !f.is_extern() && spec.store_at_var != "__root") {
            const Func &anchor_cons = has_distinct_store ? store_it->second : comp_cons;
            const std::string &anchor_name = has_distinct_store ? store_func_name : spec.compute_at_func;
            const std::string &anchor_var = has_distinct_store ? spec.store_at_var : spec.compute_at_var;
            const int anchor_h = has_distinct_store ? store_h : comp_h;
            const std::string hoist_var = resolve_legal_hoist_var(anchor_cons, anchor_var);
            if (exec_log != nullptr) {
                exec_log->resolved_hoist_vars[{anchor_name, anchor_var}] = hoist_var;
            }
            if (!hoist_var.empty() && hoist_var != anchor_var) {
                hoist_storage_target(f, anchor_cons, hoist_var);
                if (exec_log != nullptr && func_handle >= 0 && anchor_h >= 0) {
                    const bool h_rv = is_rvar_on_func(anchor_cons, hoist_var);
                    exec_log->resolved_rvar_vars[{anchor_name, hoist_var}] = h_rv;
                    RecordedScheduleOp op;
                    op.pass = ScheduleOpPass::Placement;
                    op.kind = ScheduleOpKind::HoistStorage;
                    op.func_name = spec.func_name;
                    op.target_handle = func_handle;
                    op.stage_index = -1;
                    op.ref_handle = anchor_h;
                    op.vars.push_back(LoggedVarRef::named(hoist_var, h_rv));
                    op.op = "hoist_storage";
                    op.detail = anchor_name + "." + hoist_var;
                    exec_log->push(std::move(op));
                }
            }
        } else if (spec.async_producer && !spec.hoist_storage && !target.has_gpu_feature() &&
                   has_distinct_store && spec.fold_storage.has_value() && !f.is_extern()) {
            f.async();
            if (exec_log != nullptr && func_handle >= 0) {
                RecordedScheduleOp op;
                op.pass = ScheduleOpPass::Placement;
                op.kind = ScheduleOpKind::Async;
                op.func_name = spec.func_name;
                op.target_handle = func_handle;
                op.stage_index = -1;
                op.op = "async";
                exec_log->push(std::move(op));
            }
        }
        break;
    }
    }
}

LoopAnnotation map_for_type_to_annotation(ForType ft) {
    switch (ft) {
    case ForType::Vectorized:
        return LoopAnnotation::Vectorize;
    case ForType::Parallel:
        return LoopAnnotation::Parallel;
    case ForType::Unrolled:
        return LoopAnnotation::Unroll;
    case ForType::GPUBlock:
        return LoopAnnotation::GPUBlock;
    case ForType::GPUThread:
        return LoopAnnotation::GPUThread;
    case ForType::GPULane:
        return LoopAnnotation::GPULane;
    default:
        return LoopAnnotation::Serial;
    }
}

// Lifts unlocked `compute_level` / `store_level` / `hoist_storage_level` into `spec`.
// Returns true if an explicit non-default placement was present.
bool lift_func_placement_from_schedule(const FuncNode &node,
                                       const Function &fn,
                                       const FuncSchedule &fs,
                                       bool any_stage_touched,
                                       FuncScheduleSpec &spec) {
    const std::string undef_var = LoopLevel().var_name();
    const std::string inline_var = LoopLevel::inlined().var_name();
    const std::string root_var = LoopLevel::root().var_name();

    // Inspect unlocked LoopLevels strictly via `func_name()` / `var_name()` to avoid `check_locked()`.
    const LoopLevel &cl = fs.compute_level();
    const LoopLevel &sl = fs.store_level();
    const LoopLevel &hl = fs.hoist_storage_level();

    const bool cl_is_undef = (cl.var_name() == undef_var);
    const bool cl_is_inline = cl_is_undef || (cl.var_name() == inline_var);
    const bool cl_is_root = !cl_is_undef && (cl.var_name() == root_var);
    const bool sl_is_undef = (sl.var_name() == undef_var);
    const bool sl_is_inline = sl_is_undef || (sl.var_name() == inline_var);
    const bool sl_is_root = !sl_is_undef && (sl.var_name() == root_var);

    bool explicit_placement = false;
    if (node.is_output) {
        spec.placement = PlacementKind::ComputeRoot;
        explicit_placement = cl_is_root || any_stage_touched;
    } else if (!cl_is_inline) {
        explicit_placement = true;
        if (cl_is_root) {
            spec.placement = PlacementKind::ComputeRoot;
        } else {
            spec.compute_at_func = cl.func_name();
            spec.compute_at_var = short_dim_name(cl.var_name());
            if (!sl_is_inline &&
                (sl_is_root || sl.func_name() != cl.func_name() ||
                 short_dim_name(sl.var_name()) != short_dim_name(cl.var_name()))) {
                spec.placement = PlacementKind::StoreAtComputeAt;
                spec.store_at_func = sl_is_root ? cl.func_name() : sl.func_name();
                spec.store_at_var = sl_is_root ? "__root" : short_dim_name(sl.var_name());
            } else {
                spec.placement = PlacementKind::ComputeAt;
            }
        }
    } else if (any_stage_touched) {
        explicit_placement = true;
        spec.placement = PlacementKind::ComputeRoot;
    } else {
        spec.placement = fn.can_be_inlined() ? PlacementKind::ComputeInline : PlacementKind::ComputeRoot;
    }

    if (hl.var_name() != undef_var && hl.var_name() != inline_var) {
        spec.hoist_storage = true;
        explicit_placement = true;
    }
    if (fs.async()) {
        spec.async_producer = true;
        explicit_placement = true;
    }
    return explicit_placement;
}

// Lifts storage ordering, alignment, folding, memory type, the register cap, and `compute_with` into `spec`.
// Returns true if any explicit storage/fusion directive was present.
bool lift_func_storage_from_schedule(const Function &fn,
                                     const FuncSchedule &fs,
                                     FuncScheduleSpec &spec) {
    bool explicit_storage = false;
    if (fs.memory_type() != MemoryType::Auto) {
        spec.memory_type = fs.memory_type();
        explicit_storage = true;
    }
    if (fs.gpu_max_registers() > 0) {
        add_target_directive(spec.target_directives,
                             TargetDirective{TargetDirectiveKind::CUDAMaxRegisters, "", fs.gpu_max_registers()});
        explicit_storage = true;
    }

    const auto &sdims = fs.storage_dims();
    const auto &pargs = fn.args();
    if (sdims.size() >= 2 && sdims.size() == pargs.size()) {
        bool reordered = false;
        for (size_t d = 0; d < sdims.size(); ++d) {
            if (sdims[d].var != pargs[d]) {
                reordered = true;
                break;
            }
        }
        if (reordered) {
            for (const StorageDim &sd : sdims) {
                spec.storage_order.push_back(sd.var);
            }
            explicit_storage = true;
        }
    }
    for (const StorageDim &sd : sdims) {
        if (sd.alignment.defined()) {
            if (auto al = as_const_int(simplify(sd.alignment)); al && *al > 1) {
                spec.align_dim_var = sd.var;
                spec.align_modulus = static_cast<int>(*al);
                explicit_storage = true;
            }
        }
        if (sd.bound.defined()) {
            if (auto bd = as_const_int(simplify(sd.bound)); bd && *bd >= 1) {
                spec.bound_extents.push_back(
                    BoundExtentSpec{sd.var, static_cast<int>(*bd), /*storage_only=*/true});
                explicit_storage = true;
            }
        }
        if (sd.fold_factor.defined()) {
            if (auto ff = as_const_int(simplify(sd.fold_factor)); ff && *ff > 1) {
                spec.fold_storage = StorageFoldSpec{sd.var, static_cast<int>(*ff), sd.fold_forward};
                explicit_storage = true;
            }
        }
    }

    if (fn.has_pure_definition()) {
        const std::string undef_var = LoopLevel().var_name();
        const std::string inline_var = LoopLevel::inlined().var_name();
        const std::string root_var = LoopLevel::root().var_name();
        const FuseLoopLevel &fll = fn.definition().schedule().fuse_level();
        if (fll.level.var_name() != undef_var &&
            fll.level.var_name() != inline_var &&
            fll.level.var_name() != root_var &&
            !fll.level.func_name().empty()) {
            spec.compute_with_func = fll.level.func_name();
            spec.compute_with_var = short_dim_name(fll.level.var_name());
            explicit_storage = true;
        }
    }
    return explicit_storage;
}

// Lifts a single Halide `Definition`'s splits, fuses, reorders, and loop annotations into `spec.stages`.
void lift_stage_schedule_from_definition(int s_idx,
                                         const Definition &def,
                                         const std::vector<std::string> &pargs,
                                         FuncScheduleSpec &spec) {
    if (!def.defined()) {
        return;
    }
    const StageSchedule &ss = def.schedule();
    if (!ss.touched() && ss.splits().empty() && !ss.atomic() && !ss.allow_race_conditions()) {
        return;
    }

    StageScheduleSpec st;
    st.stage_index = s_idx;
    st.use_atomic = ss.atomic();
    st.allow_race_conditions = ss.allow_race_conditions();

    std::set<std::string> rvar_names;
    for (const ReductionVariable &rv : ss.rvars()) {
        rvar_names.insert(short_dim_name(rv.var));
    }

    std::map<std::string, int> inner_split_factors;
    std::map<std::string, std::string> root_origin_of;
    for (const std::string &a : pargs) {
        root_origin_of[a] = a;
    }

    for (const Split &sp : ss.splits()) {
        if (sp.split_type == Split::SplitVar) {
            const std::string old_v = short_dim_name(sp.old_var);
            const std::string outer_v = short_dim_name(sp.outer);
            const std::string inner_v = short_dim_name(sp.inner);
            auto fc = sp.factor.defined() ? as_const_int(simplify(sp.factor)) : std::nullopt;
            const int factor = (fc && *fc >= 2) ? static_cast<int>(*fc) : 2;
            const bool is_rv = rvar_names.count(old_v) > 0;
            if (is_rv) {
                rvar_names.insert(outer_v);
                rvar_names.insert(inner_v);
            }
            if (auto oit = root_origin_of.find(old_v); oit != root_origin_of.end()) {
                const std::string orig = oit->second;
                root_origin_of[outer_v] = orig;
                root_origin_of[inner_v] = orig;
            }
            inner_split_factors[inner_v] = factor;
            st.splits.push_back(SplitDirective{old_v, outer_v, inner_v, factor, sp.tail, is_rv});
        } else if (sp.split_type == Split::FuseVars) {
            // `Stage::fuse(inner, outer, fused)` stores `old_var=fused, outer=outer, inner=inner`.
            const std::string in_v = short_dim_name(sp.inner);
            const std::string out_v = short_dim_name(sp.outer);
            const std::string fused_v = short_dim_name(sp.old_var);
            if (rvar_names.count(in_v) || rvar_names.count(out_v)) {
                rvar_names.insert(fused_v);
            }
            st.fuses.push_back(FuseDirective{in_v, out_v, fused_v});
        }
    }

    int pure_dim_cnt = 0;
    int never_part_cnt = 0;
    bool outermost_is_never = false;
    int unroll_prod = 1;

    for (const Dim &d : ss.dims()) {
        if (d.var == Var::outermost().name()) {
            if (d.partition_policy == Partition::Never) {
                outermost_is_never = true;
            }
            if (d.device_api == DeviceAPI::SMEStreaming && st.sme_streaming_var().empty()) {
                add_target_directive(st.target_directives,
                                     TargetDirective{TargetDirectiveKind::SMEStreaming, "__outermost", 0});
            }
            continue;
        }
        const std::string short_v = short_dim_name(d.var);
        if (d.device_api == DeviceAPI::SMEStreaming) {
            add_target_directive(st.target_directives,
                                 TargetDirective{TargetDirectiveKind::SMEStreaming, short_v, 0});
        }
        st.reorder_vars.push_back(short_v);
        if (!d.is_rvar()) {
            ++pure_dim_cnt;
            if (d.partition_policy == Partition::Never) {
                ++never_part_cnt;
            }
        }
        const LoopAnnotation ann = map_for_type_to_annotation(d.for_type);
        if (ann != LoopAnnotation::Serial || d.partition_policy != Partition::Auto) {
            st.bindings.push_back(LoopBinding{short_v, ann, d.is_rvar(), d.partition_policy});
            if (ann == LoopAnnotation::Unroll && !d.is_rvar()) {
                if (auto fit = inner_split_factors.find(short_v); fit != inner_split_factors.end()) {
                    unroll_prod = std::min(kMaxLiftedUnrollFactor, unroll_prod * std::max(1, fit->second));
                }
            }
        }
    }

    for (const PrefetchDirective &pd : ss.prefetches()) {
        if (!pd.name.empty() && !pd.at.empty() && !pd.from.empty() && !pd.param.defined()) {
            auto off_c = pd.offset.defined() ? as_const_int(simplify(pd.offset)) : std::nullopt;
            const int off_v = (off_c && *off_c >= 1) ? static_cast<int>(*off_c) : 1;
            st.prefetches.push_back(PrefetchSpec{pd.name, short_dim_name(pd.at), short_dim_name(pd.from), off_v});
        }
    }

    if (s_idx == 0) {
        if (pure_dim_cnt > 0 && never_part_cnt == pure_dim_cnt && outermost_is_never) {
            spec.never_partition_all = true;
            for (LoopBinding &lb : st.bindings) {
                if (lb.partition == Partition::Never) {
                    lb.partition = Partition::Auto;
                }
            }
            st.bindings.erase(
                std::remove_if(st.bindings.begin(), st.bindings.end(),
                               [](const LoopBinding &lb) {
                                   return lb.annotation == LoopAnnotation::Serial &&
                                          lb.partition == Partition::Auto;
                               }),
                st.bindings.end());
        }
        spec.unroll_factor = std::max(1, unroll_prod);
        for (const SplitDirective &sd : st.splits) {
            if (!sd.is_rvar) {
                if (auto oit = root_origin_of.find(sd.inner_var); oit != root_origin_of.end()) {
                    if (!pargs.empty() && oit->second == pargs[0]) {
                        spec.tile_x = std::max(spec.tile_x, sd.factor);
                    } else if (pargs.size() >= 2 && oit->second == pargs[1]) {
                        spec.tile_y = std::max(spec.tile_y, sd.factor);
                    }
                }
            }
        }
    }

    spec.stages.push_back(std::move(st));
}

}  // namespace

void record_tactic_attribution(FuncScheduleSpec &spec, TacticAttribution attr) {
    if (attr.tactic_name.empty()) {
        return;
    }
    auto &list = spec.tactic_attributions;
    // Update an existing identical attribution in place if one already exists.
    for (TacticAttribution &existing : list) {
        if (existing.tactic_name == attr.tactic_name && existing.rationale == attr.rationale) {
            existing.domains_mask |= attr.domains_mask;
            if (attr.measured_before_ms > 0.0 && attr.measured_after_ms > 0.0) {
                existing.measured_before_ms = attr.measured_before_ms;
                existing.measured_after_ms = attr.measured_after_ms;
            }
            return;
        }
    }
    // Supersede prior attributions whose touched schedule domains overlap with `attr.domains_mask`
    // so stale explanations from overwritten moves never survive into the final schedule.
    if (attr.domains_mask != 0) {
        for (TacticAttribution &existing : list) {
            existing.domains_mask &= ~attr.domains_mask;
        }
        list.erase(std::remove_if(list.begin(), list.end(),
                                  [](const TacticAttribution &a) { return a.domains_mask == 0; }),
                   list.end());
    } else {
        list.erase(std::remove_if(list.begin(), list.end(),
                                  [&](const TacticAttribution &a) {
                                      return a.tactic_name == attr.tactic_name;
                                  }),
                   list.end());
    }
    list.push_back(std::move(attr));
}

void stamp_tactic_measurement(ScheduleTree &tree,
                              const std::string &tactic_name,
                              const std::set<std::string> &mutated_funcs,
                              const std::string &target_func,
                              double before_ms,
                              double after_ms) {
    if (tactic_name.empty() || before_ms <= 0.0 || after_ms <= 0.0) {
        return;
    }
    auto stamp_one = [&](const std::string &fname) {
        FuncScheduleSpec *fs = tree.find_func(fname);
        if (fs == nullptr) {
            return;
        }
        for (auto it = fs->tactic_attributions.rbegin(); it != fs->tactic_attributions.rend(); ++it) {
            if (it->tactic_name == tactic_name) {
                it->measured_before_ms = before_ms;
                it->measured_after_ms = after_ms;
                return;
            }
        }
        record_tactic_attribution(*fs, TacticAttribution{tactic_name, "", 0, before_ms, after_ms});
    };
    if (!mutated_funcs.empty()) {
        for (const std::string &fn : mutated_funcs) {
            stamp_one(fn);
        }
    } else if (!target_func.empty()) {
        stamp_one(target_func);
    }
}

const TargetDirective *find_target_directive(const std::vector<TargetDirective> &ds,
                                             TargetDirectiveKind kind) {
    for (auto it = ds.rbegin(); it != ds.rend(); ++it) {
        if (it->kind == kind) {
            return &*it;
        }
    }
    return nullptr;
}

void add_target_directive(std::vector<TargetDirective> &ds, const TargetDirective &d) {
    if (d.kind == TargetDirectiveKind::SMEStreaming || d.kind == TargetDirectiveKind::CUDAMaxRegisters) {
        ds.erase(std::remove_if(ds.begin(), ds.end(),
                                [&](const TargetDirective &e) { return e.kind == d.kind; }),
                 ds.end());
    }
    ds.push_back(d);
}

const FuncScheduleSpec *ScheduleTree::find_func(const std::string &name) const {
    for (const auto &f : funcs) {
        if (f.func_name == name) {
            return &f;
        }
    }
    return nullptr;
}

FuncScheduleSpec *ScheduleTree::find_func(const std::string &name) {
    for (auto &f : funcs) {
        if (f.func_name == name) {
            return &f;
        }
    }
    return nullptr;
}

const FuncScheduleSpec *ScheduleTree::spec_for(const FuncNode &node) const {
    if (node.topo_index >= 0 && static_cast<size_t>(node.topo_index) < funcs.size()) {
        const FuncScheduleSpec &cand = funcs[static_cast<size_t>(node.topo_index)];
        if (cand.func_name == node.name) {
            return &cand;
        }
    }
    return !node.name.empty() ? find_func(node.name) : spec_at(node.topo_index);
}

FuncScheduleSpec *ScheduleTree::spec_for(const FuncNode &node) {
    return const_cast<FuncScheduleSpec *>(
        static_cast<const ScheduleTree *>(this)->spec_for(node));
}

namespace {

FuncId resolve_incoming_edge_producer(const FuncGraphInfo &dag, const EdgeFootprint &ef) {
    FuncId pid = ef.producer_idx;
    if (pid == kInvalidFuncId && !ef.producer_name.empty()) {
        pid = dag.find_node_index(ef.producer_name);
    }
    return dag.node_at(pid) != nullptr ? pid : kInvalidFuncId;
}

bool has_split_cone_for_consumer(const FuncScheduleSpec *prod_spec,
                                 const std::string &direct_caller_name,
                                 const std::string &root_consumer_name) {
    if (prod_spec == nullptr) {
        return false;
    }
    for (const StagingSpec &vn : prod_spec->stagings) {
        if (vn.kind != StagingKind::SplitCone) {
            continue;
        }
        if (!vn.consumer_funcs.empty()) {
            for (const std::string &cn : vn.consumer_funcs) {
                if ((!direct_caller_name.empty() && cn == direct_caller_name) ||
                    (!root_consumer_name.empty() && cn == root_consumer_name)) {
                    return true;
                }
            }
        } else if (!root_consumer_name.empty() && vn.anchor_func == root_consumer_name) {
            return true;
        }
    }
    return false;
}

bool is_inlined_intermediate_node(const FuncNode &node, const FuncScheduleSpec *spec) {
    if (node.is_output || is_extern_func(node) || spec == nullptr) {
        return false;
    }
    return spec->placement == PlacementKind::ComputeInline;
}

AccessRelation normalized_edge_relation(const EdgeFootprint &ef) {
    AccessRelation rel = ef.relation;
    rel.call_site_count = (std::max)(1, (std::max)(ef.call_site_count, rel.call_site_count));
    return rel;
}

AccessRelation unify_effective_relations(const AccessRelation &a, const AccessRelation &b) {
    if (a.dims.empty() && b.dims.empty()) {
        AccessRelation out = b;
        out.producer_dims = (std::max)(a.producer_dims, b.producer_dims);
        out.consumer_pure_dims = (std::max)(a.consumer_pure_dims, b.consumer_pure_dims);
        out.consumer_rvars = (std::max)(a.consumer_rvars, b.consumer_rvars);
        const int64_t sites = static_cast<int64_t>((std::max)(1, a.call_site_count)) +
                              static_cast<int64_t>((std::max)(1, b.call_site_count));
        out.call_site_count = static_cast<int>((std::min<int64_t>)(1 << 20, sites));
        return out;
    }
    return AccessRelation::unify(a, b);
}

struct EffectiveNodeState {
    FuncId id = kInvalidFuncId;
    int inlined_consumer_edges = 0;
    bool via_split_cone = false;
    bool has_inline_rel = false;
    AccessRelation inline_rel;
    bool has_realized_rel = false;
    AccessRelation realized_rel;
};

}  // namespace

namespace detail {

void walk_effective_read_edges_impl(const FuncGraphInfo &dag,
                                    const ScheduleTree &tree,
                                    FuncId consumer_idx,
                                    void *ctx,
                                    bool (*visit)(void *ctx, EffectiveReadEdge &&edge)) {
    const FuncNode *consumer_ptr = dag.node_at(consumer_idx);
    if (consumer_ptr == nullptr || consumer_ptr->incoming_edges.empty()) {
        return;
    }
    const FuncNode &consumer = *consumer_ptr;

    std::vector<int> stages;
    stages.reserve(4);
    for (const EdgeFootprint &ef : consumer.incoming_edges) {
        if (std::find(stages.begin(), stages.end(), ef.consumer_stage) == stages.end()) {
            stages.push_back(ef.consumer_stage);
        }
    }
    std::sort(stages.begin(), stages.end());

    std::vector<EffectiveNodeState> states;
    std::vector<int32_t> dense_slot;
    auto get_state = [&](FuncId id) -> EffectiveNodeState & {
        if (!dense_slot.empty()) {
            int32_t &slot = dense_slot[static_cast<size_t>(id)];
            if (slot < 0) {
                slot = static_cast<int32_t>(states.size());
                EffectiveNodeState st;
                st.id = id;
                states.push_back(std::move(st));
            }
            return states[static_cast<size_t>(slot)];
        }
        for (EffectiveNodeState &st : states) {
            if (st.id == id) {
                return st;
            }
        }
        if (states.size() >= 16) {
            dense_slot.assign(dag.nodes.size(), -1);
            for (size_t i = 0; i < states.size(); ++i) {
                dense_slot[static_cast<size_t>(states[i].id)] = static_cast<int32_t>(i);
            }
            const int32_t slot = static_cast<int32_t>(states.size());
            dense_slot[static_cast<size_t>(id)] = slot;
        }
        EffectiveNodeState st;
        st.id = id;
        states.push_back(std::move(st));
        return states.back();
    };

    for (int stage_idx : stages) {
        states.clear();
        if (!dense_slot.empty()) {
            std::fill(dense_slot.begin(), dense_slot.end(), -1);
        }
        FuncBitSet inlined_cone;
        FuncBitSet realized_mask;
        detail::SmallFuncIdStack worklist;

        auto record_edge = [&](FuncId pid,
                               const std::string &direct_caller_name,
                               AccessRelation &&rel,
                               bool from_root_consumer) {
            const FuncNode *pnode = dag.node_at(pid);
            if (pnode == nullptr || pid == consumer_idx) {
                return;
            }
            const FuncScheduleSpec *pspec = tree.spec_for(*pnode);
            const bool split_cone =
                has_split_cone_for_consumer(pspec, direct_caller_name, consumer.name);
            if (!split_cone && is_inlined_intermediate_node(*pnode, pspec)) {
                EffectiveNodeState &st = get_state(pid);
                st.inline_rel = st.has_inline_rel ?
                                    unify_effective_relations(st.inline_rel, rel) :
                                    std::move(rel);
                st.has_inline_rel = true;
                if (from_root_consumer && !inlined_cone.test(pid)) {
                    inlined_cone.set(pid);
                    worklist.push_back(pid);
                }
                return;
            }
            EffectiveNodeState &st = get_state(pid);
            st.via_split_cone = st.via_split_cone || split_cone;
            st.realized_rel = st.has_realized_rel ?
                                  unify_effective_relations(st.realized_rel, rel) :
                                  std::move(rel);
            st.has_realized_rel = true;
            realized_mask.set(pid);
        };

        for (const EdgeFootprint &ef : consumer.incoming_edges) {
            if (ef.consumer_stage != stage_idx) {
                continue;
            }
            const FuncId pid = resolve_incoming_edge_producer(dag, ef);
            if (pid == kInvalidFuncId || pid == consumer_idx) {
                continue;
            }
            record_edge(pid, consumer.name, normalized_edge_relation(ef), /*from_root_consumer=*/true);
        }

        // Discover the reachable inlined cone and count in-cone consumer edges for linear-time
        // reverse-topological relation composition across arbitrary diamond topologies.
        while (!worklist.empty()) {
            const FuncId v_id = worklist.pop_back();
            const FuncNode *v_node = dag.node_at(v_id);
            if (v_node == nullptr) {
                continue;
            }
            for (const EdgeFootprint &ef : v_node->incoming_edges) {
                const FuncId u_id = resolve_incoming_edge_producer(dag, ef);
                if (u_id == kInvalidFuncId || u_id == v_id || u_id == consumer_idx) {
                    continue;
                }
                const FuncNode *u_node = dag.node_at(u_id);
                const FuncScheduleSpec *u_spec = u_node ? tree.spec_for(*u_node) : nullptr;
                const bool split_cone =
                    has_split_cone_for_consumer(u_spec, v_node->name, consumer.name);
                if (!split_cone && u_node != nullptr &&
                    is_inlined_intermediate_node(*u_node, u_spec)) {
                    EffectiveNodeState &u_st = get_state(u_id);
                    ++u_st.inlined_consumer_edges;
                    if (!inlined_cone.test(u_id)) {
                        inlined_cone.set(u_id);
                        worklist.push_back(u_id);
                    }
                }
            }
        }

        detail::SmallFuncIdStack ready;
        inlined_cone.for_each_reverse([&](FuncId v_id) {
            if (get_state(v_id).inlined_consumer_edges == 0) {
                ready.push_back(v_id);
            }
        });

        while (!ready.empty()) {
            const FuncId v_id = ready.pop_back();
            const FuncNode *v_node = dag.node_at(v_id);
            if (v_node == nullptr) {
                continue;
            }
            const AccessRelation v_to_consumer = get_state(v_id).inline_rel;
            for (const EdgeFootprint &ef : v_node->incoming_edges) {
                const FuncId u_id = resolve_incoming_edge_producer(dag, ef);
                if (u_id == kInvalidFuncId || u_id == v_id || u_id == consumer_idx) {
                    continue;
                }
                AccessRelation composed =
                    AccessRelation::compose(normalized_edge_relation(ef), v_to_consumer);
                const FuncNode *u_node = dag.node_at(u_id);
                const FuncScheduleSpec *u_spec = u_node ? tree.spec_for(*u_node) : nullptr;
                const bool split_cone =
                    has_split_cone_for_consumer(u_spec, v_node->name, consumer.name);
                const bool u_inlined = !split_cone && u_node != nullptr &&
                                       is_inlined_intermediate_node(*u_node, u_spec);
                record_edge(u_id, v_node->name, std::move(composed), /*from_root_consumer=*/false);
                if (u_inlined) {
                    EffectiveNodeState &u_st = get_state(u_id);
                    if (--u_st.inlined_consumer_edges == 0) {
                        ready.push_back(u_id);
                    }
                }
            }
        }

        bool stop = false;
        realized_mask.for_each([&](FuncId pid) -> bool {
            EffectiveNodeState &st = get_state(pid);
            EffectiveReadEdge edge;
            edge.producer_idx = pid;
            edge.consumer_idx = consumer_idx;
            edge.consumer_stage = stage_idx;
            edge.via_split_cone = st.via_split_cone;
            edge.call_site_count = (std::max)(1, st.realized_rel.call_site_count);
            edge.relation = std::move(st.realized_rel);
            if (!visit(ctx, std::move(edge))) {
                stop = true;
                return false;
            }
            return true;
        });
        if (stop) {
            return;
        }
    }
}

}  // namespace detail

std::vector<EffectiveReadEdge> collect_effective_read_edges(const FuncGraphInfo &dag,
                                                            const ScheduleTree &tree,
                                                            FuncId consumer_idx) {
    std::vector<EffectiveReadEdge> edges;
    for_each_effective_read_edge(dag, tree, consumer_idx, [&](const EffectiveReadEdge &edge) {
        edges.push_back(edge);
    });
    return edges;
}

uint64_t ScheduleTree::structural_hash() const {
    std::vector<size_t> order(funcs.size());
    for (size_t i = 0; i < funcs.size(); ++i) {
        order[i] = i;
    }
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        if (funcs[a].func_index != funcs[b].func_index) {
            return funcs[a].func_index < funcs[b].func_index;
        }
        return funcs[a].func_name < funcs[b].func_name;
    });

    StructuralHasher h;
    h.mix_list_size(order.size());
    for (size_t idx : order) {
        h.mix(funcs[idx]);
    }
    return h.value();
}

void ScheduleTree::apply_to_pipeline(Pipeline &pipeline,
                                     const Target &target,
                                     ScheduleExecutionLog *exec_log) const {
    if (funcs.empty() || !pipeline.defined()) {
        return;
    }

    if (exec_log != nullptr) {
        exec_log->handles.clear();
        exec_log->initial_vars.clear();
        exec_log->ops.clear();
        exec_log->resolved_hoist_vars.clear();
        exec_log->resolved_rvar_vars.clear();
    }

    std::set<std::string> output_names;
    std::vector<Function> pipe_out_fns;
    for (const Func &out_f : pipeline.outputs()) {
        output_names.insert(out_f.name());
        pipe_out_fns.push_back(out_f.function());
    }
    const std::map<std::string, Function> pipe_env = build_environment(pipe_out_fns);
    const std::vector<std::string> pipe_order = topological_order(pipe_out_fns, pipe_env);

    // Fetch all Func handles up front before any rfactor() call alters topological function indices.
    std::vector<Func> idx_to_func;
    idx_to_func.reserve(funcs.size());
    std::vector<int> idx_to_handle(funcs.size(), -1);
    std::map<std::string, Func> name_to_func;
    std::map<std::string, PlacementKind> name_to_placement;
    std::map<std::string, int> name_to_handle;
    auto make_stable_func = [](const Function &fn) {
        FunctionPtr ptr = fn.get_contents();
        ptr.follow_global_wrappers = false;
        return Func(Function(ptr));
    };
    for (size_t i = 0; i < funcs.size(); ++i) {
        const auto &spec = funcs[i];
        Func fh;
        if (spec.func_index >= 0 && static_cast<size_t>(spec.func_index) < pipe_order.size()) {
            const std::string &ord_name = pipe_order[static_cast<size_t>(spec.func_index)];
            if (spec.func_name.empty() || ord_name == spec.func_name ||
                pipe_env.count(spec.func_name) == 0) {
                fh = make_stable_func(pipe_env.at(ord_name));
            }
        }
        if (!fh.defined() && !spec.func_name.empty()) {
            if (auto eit = pipe_env.find(spec.func_name); eit != pipe_env.end()) {
                fh = make_stable_func(eit->second);
            }
        }
        if (!fh.defined()) {
            fh = pipeline.get_func(static_cast<size_t>(spec.func_index));
        }
        idx_to_func.push_back(fh);
        const bool is_out = output_names.count(fh.name()) > 0;
        const PlacementKind eff_place = is_out ? PlacementKind::ComputeRoot : spec.placement;
        const std::string pref = !spec.func_name.empty() ? spec.func_name : fh.name();
        const int h_id =
            exec_log != nullptr ?
                exec_log->add_handle(
                    LoggedHandle{LoggedHandleKind::PipelineFunc, spec.func_index, static_cast<int>(i), pref, ""}) :
                -1;
        idx_to_handle[i] = h_id;
        if (!spec.func_name.empty()) {
            name_to_func.emplace(spec.func_name, fh);
            name_to_placement.emplace(spec.func_name, eff_place);
            if (h_id >= 0) {
                name_to_handle.emplace(spec.func_name, h_id);
            }
        }
        name_to_func.emplace(fh.name(), fh);
        name_to_placement.emplace(fh.name(), eff_place);
        if (h_id >= 0) {
            name_to_handle.emplace(fh.name(), h_id);
        }
    }

    std::vector<size_t> rev_order(funcs.size());
    for (size_t i = 0; i < funcs.size(); ++i) {
        rev_order[i] = i;
    }
    std::stable_sort(rev_order.begin(), rev_order.end(), [&](size_t a, size_t b) {
        return funcs[a].func_index > funcs[b].func_index;
    });

    // Snapshot initial unsplit pure and reduction dim names before Pass 1 mutates stage schedules.
    if (exec_log != nullptr) {
        for (size_t idx : rev_order) {
            const Func &fh = idx_to_func[idx];
            const int h_id = idx_to_handle[idx];
            if (fh.is_extern()) {
                continue;
            }
            if (fh.function().has_pure_definition()) {
                const auto &pargs = fh.function().args();
                for (size_t d = 0; d < pargs.size(); ++d) {
                    exec_log->initial_vars.push_back(
                        LoggedInitialVar{h_id, 0, static_cast<int>(d), pargs[d], false});
                }
            }
            for (int u = 0; u < fh.num_update_definitions(); ++u) {
                const auto &rvars = fh.function().update(u).schedule().rvars();
                for (size_t r = 0; r < rvars.size(); ++r) {
                    exec_log->initial_vars.push_back(
                        LoggedInitialVar{h_id, u + 1, static_cast<int>(r), rvars[r].var, true});
                }
            }
        }
    }

    // Pass 0: Create clean unsplit `clone_in` handles before Pass 1 mutates producer stage schedules.
    std::vector<std::vector<int>> clone_handle_ids;
    auto clone_handles = create_clone_handles(
        funcs, idx_to_func, name_to_func, &rev_order,
        exec_log != nullptr ? &idx_to_handle : nullptr,
        exec_log != nullptr ? &name_to_handle : nullptr,
        exec_log != nullptr ? &clone_handle_ids : nullptr,
        exec_log);
    std::vector<std::map<int, Func>> rfactor_handles(funcs.size());
    std::vector<std::map<int, int>> rfactor_handle_ids(funcs.size());

    // Pass 1: Storage layout, rfactor, loop reshaping, bindings, and specializations on non-inlined Funcs.
    for (size_t idx : rev_order) {
        const FuncScheduleSpec &spec = funcs[idx];
        Func &f = idx_to_func[idx];
        const int func_handle = idx_to_handle[idx];
        const bool is_output = output_names.count(f.name()) > 0;
        if (spec.placement == PlacementKind::ComputeInline && !is_output) {
            continue;
        }

        apply_func_storage_directives(f, spec, is_output, target, func_handle, exec_log);
        if (f.function().has_extern_definition()) {
            continue;
        }

        // Snapshot pre-existing user-authored specializations before PGAS attaches any branches.
        std::set<int> stages_with_user_specs;
        if (f.function().has_pure_definition() &&
            !f.function().definition().specializations().empty()) {
            stages_with_user_specs.insert(0);
        }
        for (int u = 0; u < f.num_update_definitions(); ++u) {
            if (!f.function().update(u).specializations().empty()) {
                stages_with_user_specs.insert(u + 1);
            }
        }

        const bool self_wrapped = will_apply_self_wrap_root(f, spec, name_to_func, target);
        apply_stage_override_specializations(
            pipeline, f, spec, self_wrapped, stages_with_user_specs,
            name_to_func, name_to_placement, name_to_handle, target,
            func_handle, static_cast<int>(idx), exec_log);

        for (const auto &st : spec.stages) {
            if (st.stage_index < 0 ||
                (st.stage_index == 0 && !f.function().has_pure_definition()) ||
                (st.stage_index >= 1 && st.stage_index - 1 >= f.num_update_definitions())) {
                continue;
            }
            Stage stage = (st.stage_index == 0) ? Stage(f) : f.update(st.stage_index - 1);
            const Definition &stage_def =
                (st.stage_index == 0) ? f.function().definition() : f.function().update(st.stage_index - 1);
            const bool has_user_specs = stages_with_user_specs.count(st.stage_index) > 0;
            apply_stage_rfactor_directive(
                f, stage, spec, st, is_output, target,
                func_handle, static_cast<int>(idx),
                rfactor_handles[idx], rfactor_handle_ids[idx], exec_log);
            apply_stage_reshaping_and_bindings(
                f, stage, spec, st, self_wrapped,
                name_to_func, name_to_placement, name_to_handle, target,
                func_handle, st.stage_index, func_handle, exec_log);
            if (has_user_specs) {
                std::set<std::string> anchored_vars;
                for (const FuncScheduleSpec &other : funcs) {
                    if (other.compute_at_func == spec.func_name && !other.compute_at_var.empty()) {
                        anchored_vars.insert(other.compute_at_var);
                    }
                    if (other.store_at_func == spec.func_name && !other.store_at_var.empty()) {
                        anchored_vars.insert(other.store_at_var);
                    }
                }
                apply_stage_to_user_specializations(
                    f, stage, stage_def, spec, st, self_wrapped, anchored_vars,
                    name_to_func, name_to_placement, name_to_handle, target);
            }
        }

        apply_synthesized_guards_to_func(
            pipeline, f, spec, is_output, func_handle, exec_log, &stages_with_user_specs);

        bool any_stage_touched = f.function().has_pure_definition() &&
                                 f.function().definition().schedule().touched();
        for (int u = 0; u < f.num_update_definitions(); ++u) {
            any_stage_touched = any_stage_touched || f.function().update(u).schedule().touched();
        }
        if (any_stage_touched) {
            for (int u = 0; u < f.num_update_definitions(); ++u) {
                if (!f.function().update(u).schedule().touched()) {
                    f.update(u).unscheduled();
                    if (exec_log != nullptr && func_handle >= 0) {
                        RecordedScheduleOp op;
                        op.pass = ScheduleOpPass::StageAndGuard;
                        op.kind = ScheduleOpKind::Unscheduled;
                        op.func_name = spec.func_name;
                        op.target_handle = func_handle;
                        op.stage_index = u + 1;
                        op.op = "unscheduled";
                        exec_log->push(std::move(op));
                    }
                }
            }
        }
    }

    // Pass 2: Placement and sibling `compute_with` in reverse topological order.
    for (size_t idx : rev_order) {
        Func &f = idx_to_func[idx];
        apply_func_placement_directives(
            f, funcs[idx], output_names.count(f.name()) > 0,
            name_to_func, name_to_handle, target, idx_to_handle[idx], exec_log);
    }

    for (size_t idx : rev_order) {
        const FuncScheduleSpec &spec = funcs[idx];
        if (spec.placement == PlacementKind::ComputeInline ||
            spec.compute_with_func.empty() ||
            spec.compute_with_var.empty() ||
            spec.compute_with_func == spec.func_name) {
            continue;
        }
        Func &f = idx_to_func[idx];
        if (f.is_extern() || !f.function().has_pure_definition()) {
            continue;
        }
        auto peer_it = name_to_func.find(spec.compute_with_func);
        if (peer_it == name_to_func.end() ||
            peer_it->second.is_extern() ||
            !peer_it->second.function().has_pure_definition()) {
            continue;
        }
        const Dim *cw_dim = find_stage_dim(Stage(f), spec.compute_with_var);
        const bool cw_is_rv = cw_dim != nullptr && cw_dim->is_rvar();
        const VarOrRVar cw_var = make_stage_var_or_rvar(Stage(f), spec.compute_with_var, false);
        Stage(f).compute_with(Stage(peer_it->second), cw_var, spec.compute_with_align);
        if (exec_log != nullptr && idx_to_handle[idx] >= 0) {
            auto ph_it = name_to_handle.find(spec.compute_with_func);
            if (ph_it != name_to_handle.end() && ph_it->second >= 0) {
                RecordedScheduleOp op;
                op.pass = ScheduleOpPass::ComputeWith;
                op.kind = ScheduleOpKind::ComputeWith;
                op.func_name = spec.func_name;
                op.target_handle = idx_to_handle[idx];
                op.stage_index = 0;
                op.ref_handle = ph_it->second;
                op.vars.push_back(LoggedVarRef::named(spec.compute_with_var, cw_is_rv));
                op.loop_align = spec.compute_with_align;
                op.op = "compute_with";
                exec_log->push(std::move(op));
            }
        }
    }

    for (size_t idx : rev_order) {
        apply_staging_to_pipeline(
            idx_to_func[idx], funcs[idx], clone_handles[idx], rfactor_handles[idx],
            name_to_func, target, idx_to_handle[idx],
            exec_log != nullptr ? &clone_handle_ids[idx] : nullptr,
            exec_log != nullptr ? &rfactor_handle_ids[idx] : nullptr,
            exec_log != nullptr ? &name_to_handle : nullptr,
            exec_log);
    }
}

std::string ScheduleTree::to_json() const {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << "{\n"
        << "  \"format\": \"" << kScheduleJsonFormat << "\",\n"
        << "  \"version\": " << kScheduleJsonVersion << ",\n"
        << "  \"funcs\": ";
    JsonFieldWriter(oss, 1).write(funcs);
    oss << "\n}\n";
    return oss.str();
}

ScheduleTree ScheduleTree::parse_json(const std::string &json_text) {
    JsonParser parser(json_text, kScheduleJsonLabel);
    const JsonValue root = parser.parse_root_object();
    JsonFieldReader reader(root.object_val);

    std::string format;
    reader.field("format", format);
    user_assert(format.empty() || format == kScheduleJsonFormat)
        << "ProfileGuided: unsupported ScheduleTree JSON format '" << format << "'\n";
    int version = kScheduleJsonVersion;
    reader.field("version", version);
    user_assert(version != 1)
        << "ProfileGuided: ScheduleTree JSON version 1 (`shared_stage_in` / `clone_in`) is no longer "
           "supported; regenerate the schedule with this version of PGAS\n";
    user_assert(version >= 2 && version <= kScheduleJsonVersion)
        << "ProfileGuided: unsupported ScheduleTree JSON version " << version << "\n";

    ScheduleTree tree;
    reader.field("funcs", tree.funcs);
    for (FuncScheduleSpec &f : tree.funcs) {
        drop_incomplete_entries(f);
    }
    return tree;
}

ScheduleTree ScheduleTree::load_from_json_file(const std::string &path) {
    user_assert(!path.empty()) << "ProfileGuided: ScheduleTree JSON file path is empty\n";
    std::ifstream ifs(path, std::ios::in | std::ios::binary);
    user_assert(ifs.is_open() && ifs.good())
        << "ProfileGuided: failed to open ScheduleTree JSON file '" << path << "'\n";
    std::ostringstream buf;
    buf << ifs.rdbuf();
    user_assert(!ifs.bad())
        << "ProfileGuided: I/O error reading ScheduleTree JSON file '" << path << "'\n";
    return parse_json(buf.str());
}

void ScheduleTree::save_to_json_file(const std::string &path) const {
    user_assert(!path.empty()) << "ProfileGuided: ScheduleTree output JSON path is empty\n";
    std::ofstream ofs(path, std::ios::out | std::ios::binary | std::ios::trunc);
    user_assert(ofs.is_open() && ofs.good())
        << "ProfileGuided: failed to open ScheduleTree output JSON file '" << path << "'\n";
    const std::string data = to_json();
    ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
    user_assert(ofs.good())
        << "ProfileGuided: I/O error writing ScheduleTree JSON file '" << path << "'\n";
}

std::vector<int64_t> round_up_computed_extents(const FuncScheduleSpec &spec,
                                               const std::vector<std::string> &pure_args,
                                               const std::vector<int64_t> &required) {
    std::vector<int64_t> computed = required;
    const StageScheduleSpec *st = nullptr;
    for (const StageScheduleSpec &s : spec.stages) {
        if (s.stage_index == 0) {
            st = &s;
        }
    }
    if (st == nullptr) {
        return computed;
    }
    std::map<std::string, const SplitDirective *> split_of;
    for (const SplitDirective &sp : st->splits) {
        split_of[sp.old_var] = &sp;
    }
    std::map<std::string, int64_t> extent;
    for (size_t d = 0; d < pure_args.size() && d < required.size(); ++d) {
        extent[pure_args[d]] = required[d];
    }
    for (const SplitDirective &sp : st->splits) {
        const int64_t e = extent.count(sp.old_var) ? extent[sp.old_var] : 1;
        const int64_t f = (std::max)(1, sp.factor);
        extent[sp.outer_var] = (e + f - 1) / f;
        extent[sp.inner_var] = f;
    }
    std::function<int64_t(const std::string &)> computed_extent = [&](const std::string &v) -> int64_t {
        auto it = split_of.find(v);
        if (it == split_of.end() || it->second->tail != TailStrategy::RoundUp) {
            return extent[v];
        }
        return computed_extent(it->second->outer_var) * computed_extent(it->second->inner_var);
    };
    for (size_t d = 0; d < pure_args.size() && d < computed.size(); ++d) {
        computed[d] = (std::max)(required[d], computed_extent(pure_args[d]));
    }
    return computed;
}

ScheduleTree ScheduleTree::lift_from_pipeline(const FuncGraphInfo &dag,
                                              int *num_touched_funcs_out,
                                              int *num_nontrivial_funcs_out) {
    ScheduleTree lifted;
    const size_t n_funcs = dag.nodes.size();
    lifted.funcs.resize(n_funcs);

    int num_touched = 0;
    int num_nontrivial = 0;

    for (size_t i = 0; i < n_funcs; ++i) {
        const FuncNode &node = dag.nodes[i];
        FuncScheduleSpec &spec = lifted.funcs[i];
        spec.func_index = static_cast<int>(i);
        spec.func_name = node.name;

        if (!node.func.get_contents().defined() || node.is_extern) {
            spec.placement = PlacementKind::ComputeRoot;
            if (node.is_extern) {
                spec.lock_mask = ScheduleLock::All;
            }
            continue;
        }

        const bool is_raw_input_wrapper = (node.is_wrapper && node.producers.empty());
        if (!is_raw_input_wrapper) {
            ++num_nontrivial;
        }

        const Function &fn = node.func;
        const FuncSchedule &fs = fn.schedule();

        bool any_stage_touched = false;
        if (fn.has_pure_definition()) {
            const StageSchedule &ss0 = fn.definition().schedule();
            any_stage_touched = ss0.touched() || !ss0.splits().empty() ||
                                ss0.atomic() || ss0.allow_race_conditions();
        }
        for (size_t u = 0; u < fn.updates().size(); ++u) {
            const StageSchedule &ssu = fn.updates()[u].schedule();
            if (ssu.touched() || !ssu.splits().empty() ||
                ssu.atomic() || ssu.allow_race_conditions()) {
                any_stage_touched = true;
            }
        }

        const bool explicit_placement =
            lift_func_placement_from_schedule(node, fn, fs, any_stage_touched, spec);
        const bool explicit_storage =
            lift_func_storage_from_schedule(fn, fs, spec);

        const auto &pargs = fn.args();
        if (fn.has_pure_definition()) {
            lift_stage_schedule_from_definition(0, fn.definition(), pargs, spec);
        }
        for (size_t u = 0; u < fn.updates().size(); ++u) {
            lift_stage_schedule_from_definition(static_cast<int>(u + 1), fn.updates()[u], pargs, spec);
        }

        if (explicit_placement) {
            spec.lock_mask |= ScheduleLock::Placement;
        }
        if (explicit_storage) {
            spec.lock_mask |= ScheduleLock::Storage;
        }
        if (any_stage_touched) {
            spec.lock_mask |= (ScheduleLock::Placement | ScheduleLock::Stages | ScheduleLock::SplitFactors);
        }
        if (spec.lock_mask != ScheduleLock::None && !is_raw_input_wrapper) {
            ++num_touched;
        }
    }

    if (num_touched_funcs_out != nullptr) {
        *num_touched_funcs_out = num_touched;
    }
    if (num_nontrivial_funcs_out != nullptr) {
        *num_nontrivial_funcs_out = num_nontrivial;
    }
    return lifted;
}

// Codegen-time tail canonicalization, applied to a tree only where it is compiled (candidate
// evaluation and the emitted winner) -- never during enumeration or analytical ranking, whose cost
// models assume the tails the grammar generated.
//
// Rewrites `ShiftInwards` / `Auto` tails on the pure stage of every `round_up_safe` intermediate to
// `RoundUp`. Both strategies compute ceil(E/F)*F points (ShiftInwards recomputes an overlapping last
// block), so the rewrite is compute-neutral: RoundUp only pads the allocation by < F per dimension and
// drops the clamped min/max chains ShiftInwards threads through sliding-window, storage-folding and
// allocation bounds inference -- the dominant lowering cost on deep fused CPU pipelines. Update
// stages keep their `GuardWithIf` tails: their extents are unknown here, so RoundUp is not
// compute-neutral there. Folded and explicitly bounded dimensions keep their tails (their footprint
// must not grow), as do `compute_with` members (loop structures must stay aligned) and user-locked
// stages. Idempotent.
void promote_round_up_tails(ScheduleTree &tree, const FuncGraphInfo &dag) {
    std::set<std::string> compute_with_members;
    for (const FuncScheduleSpec &fs : tree.funcs) {
        if (!fs.compute_with_func.empty()) {
            compute_with_members.insert(fs.func_name);
            compute_with_members.insert(fs.compute_with_func);
        }
    }
    for (size_t i = 0; i < tree.funcs.size() && i < dag.nodes.size(); ++i) {
        const FuncNode &node = dag.nodes[i];
        FuncScheduleSpec &spec = tree.funcs[i];
        if (!node.round_up_safe || spec.placement == PlacementKind::ComputeInline ||
            spec.has_lock(ScheduleLock::Stages) || compute_with_members.count(node.name)) {
            continue;
        }
        std::set<std::string> pinned_dims;
        if (spec.fold_storage.has_value()) {
            pinned_dims.insert(spec.fold_storage->dim_var);
        }
        for (const BoundExtentSpec &b : spec.bound_extents) {
            if (!b.storage_only) {
                pinned_dims.insert(b.dim_var);
            }
        }
        const std::vector<std::string> pure_args = get_pure_storage_args(node);
        bool any_promoted = false;
        for (StageScheduleSpec &st : spec.stages) {
            if (st.stage_index != 0) {
                continue;
            }
            std::map<std::string, std::string> root_dim;  // split-derived var -> pure dim it came from
            for (const std::string &a : pure_args) {
                root_dim[a] = a;
            }
            for (SplitDirective &sp : st.splits) {
                auto it = root_dim.find(sp.old_var);
                if (it == root_dim.end() || sp.is_rvar) {
                    continue;  // fused or reduction var: leave as generated
                }
                const std::string root = it->second;
                if (sp.symbolic_kind == SymbolicSplitKind::Constant) {
                    root_dim[sp.outer_var] = root;
                    root_dim[sp.inner_var] = root;
                    if (!pinned_dims.count(root) &&
                        (sp.tail == TailStrategy::ShiftInwards || sp.tail == TailStrategy::Auto)) {
                        sp.tail = TailStrategy::RoundUp;
                        any_promoted = true;
                    }
                }
            }
        }
        if (any_promoted && !spec.bound_extents.empty()) {
            std::vector<int64_t> req(pure_args.size(), 1);
            for (size_t d = 0; d < pure_args.size(); ++d) {
                for (const BoundExtentSpec &b : spec.bound_extents) {
                    if (b.storage_only && b.dim_var == pure_args[d] && b.extent > 0) {
                        req[d] = b.extent;
                    }
                }
            }
            const std::vector<int64_t> padded = round_up_computed_extents(spec, pure_args, req);
            for (size_t d = 0; d < pure_args.size() && d < padded.size(); ++d) {
                for (BoundExtentSpec &b : spec.bound_extents) {
                    if (b.storage_only && b.dim_var == pure_args[d] && b.extent > 0) {
                        b.extent = static_cast<int>((std::max<int64_t>)(b.extent, padded[d]));
                    }
                }
            }
        }
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
