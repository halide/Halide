#include "ScheduleTree.h"

#include "DAGAnalyzer.h"
#include "GuardSynthesizer.h"
#include "JsonParser.h"
#include "ScheduleGraph.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

namespace {

struct Fnv1a64 {
    uint64_t state = 14695981039346656037ULL;

    void mix_byte(uint8_t b) {
        state ^= static_cast<uint64_t>(b);
        state *= 1099511628211ULL;
    }

    void mix_u64(uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            mix_byte(static_cast<uint8_t>((v >> (i * 8)) & 0xffU));
        }
    }

    void mix_i32(int32_t v) {
        uint32_t u = static_cast<uint32_t>(v);
        for (int i = 0; i < 4; ++i) {
            mix_byte(static_cast<uint8_t>((u >> (i * 8)) & 0xffU));
        }
    }

    void mix_bool(bool v) {
        mix_byte(v ? 1U : 0U);
    }

    void mix_str(const std::string &s) {
        mix_u64(static_cast<uint64_t>(s.size()));
        for (char c : s) {
            mix_byte(static_cast<uint8_t>(static_cast<unsigned char>(c)));
        }
    }
};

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
    if (dim_var.size() > name.size() &&
        dim_var[dim_var.size() - name.size() - 1] == '.' &&
        dim_var.compare(dim_var.size() - name.size(), name.size(), name) == 0) {
        return true;
    }
    return false;
}

const Dim *find_dims_entry(const std::vector<Dim> &dims, const std::string &var_name) {
    for (const auto &d : dims) {
        if (dim_name_matches(d.var, var_name)) {
            return &d;
        }
    }
    return nullptr;
}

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

bool is_rvar_on_consumer(const Func &cons, const std::string &var_name) {
    if (var_name.empty() || var_name == "__outermost" || var_name == "__root") {
        return false;
    }
    if (!cons.is_extern() && cons.function().has_pure_definition()) {
        if (const Dim *d = find_dims_entry(cons.function().definition().schedule().dims(), var_name)) {
            return d->is_rvar();
        }
    }
    for (const auto &upd : cons.function().updates()) {
        if (const Dim *d = find_dims_entry(upd.schedule().dims(), var_name)) {
            return d->is_rvar();
        }
    }
    return false;
}

void apply_compute_at_target(Func &f, const Func &cons, const std::string &var_name) {
    if (var_name.empty() || var_name == "__outermost") {
        f.compute_at(cons, Var::outermost());
    } else if (is_rvar_on_consumer(cons, var_name)) {
        f.compute_at(cons, RVar(var_name));
    } else {
        f.compute_at(cons, Var(var_name));
    }
}

void apply_store_at_target(Func &f, const Func &cons, const std::string &var_name) {
    if (var_name == "__root") {
        f.store_root();
    } else if (var_name.empty() || var_name == "__outermost") {
        f.store_at(cons, Var::outermost());
    } else if (is_rvar_on_consumer(cons, var_name)) {
        f.store_at(cons, RVar(var_name));
    } else {
        f.store_at(cons, Var(var_name));
    }
}

void apply_hoist_storage_target(Func &f, const Func &cons, const std::string &var_name) {
    if (var_name == "__root") {
        f.hoist_storage_root();
    } else if (var_name.empty() || var_name == "__outermost") {
        f.hoist_storage(cons, Var::outermost());
    } else if (is_rvar_on_consumer(cons, var_name)) {
        f.hoist_storage(cons, RVar(var_name));
    } else {
        f.hoist_storage(cons, Var(var_name));
    }
}

// Walks outward from `anchor_var` in `cons`'s loop nest, stopping at (not past)
// the first enclosing parallel/vectorized/GPU loop so allocation hoisting never
// introduces a cross-thread data race.
std::string resolve_legal_hoist_var(const Func &cons, const std::string &anchor_var) {
    if (anchor_var.empty() || anchor_var == "__outermost" || anchor_var == "__root") {
        return anchor_var;
    }

    auto collect_chain_for_dims = [&](const std::vector<Dim> &dims, std::vector<std::string> *out_chain) -> bool {
        size_t pos = dims.size();
        for (size_t i = 0; i < dims.size(); ++i) {
            if (dim_name_matches(dims[i].var, anchor_var)) {
                pos = i;
                break;
            }
        }
        if (pos == dims.size()) {
            return false;
        }
        out_chain->clear();
        for (size_t p = pos; p < dims.size(); ++p) {
            out_chain->push_back(short_dim_name(dims[p].var));
            if (dims[p].is_parallel()) {
                break;
            }
        }
        return true;
    };

    std::vector<std::vector<std::string>> chains;
    if (!cons.is_extern() && cons.function().has_pure_definition()) {
        std::vector<std::string> ch;
        if (collect_chain_for_dims(cons.function().definition().schedule().dims(), &ch)) {
            chains.push_back(std::move(ch));
        }
    }
    for (const auto &upd : cons.function().updates()) {
        std::vector<std::string> ch;
        if (collect_chain_for_dims(upd.schedule().dims(), &ch)) {
            chains.push_back(std::move(ch));
        }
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

// Determines whether `reorder_vars` was authored against pre-fuse loop names
// (e.g. `reorder(xi, yi, xo, yo)` followed by `fuse(xo, yo, tile_xy)`) rather
// than post-fuse loop names (`fuse` first, then `reorder(xi, yi, tile_xy)`).
bool should_reorder_before_fuse(const Stage &stage, const StageScheduleSpec &st) {
    if (st.fuses.empty() || st.reorder_vars.size() < 2) {
        return false;
    }
    for (const auto &rv : st.reorder_vars) {
        if (rv != "__outermost" && find_stage_dim(stage, rv) == nullptr) {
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

std::optional<int64_t> constant_rvar_extent(const Stage &stage, const std::string &rvar_name) {
    for (const auto &rv : stage.get_schedule().rvars()) {
        if (dim_name_matches(rv.var, rvar_name)) {
            return as_const_int(simplify(rv.extent));
        }
    }
    return std::nullopt;
}

const char *placement_to_str(PlacementKind p) {
    switch (p) {
    case PlacementKind::ComputeInline:
        return "ComputeInline";
    case PlacementKind::ComputeRoot:
        return "ComputeRoot";
    case PlacementKind::ComputeAt:
        return "ComputeAt";
    case PlacementKind::StoreAtComputeAt:
        return "StoreAtComputeAt";
    }
    return "ComputeRoot";
}

PlacementKind placement_from_str(const std::string &s) {
    if (s == "ComputeInline" || s == "0") {
        return PlacementKind::ComputeInline;
    }
    if (s == "ComputeRoot" || s == "1") {
        return PlacementKind::ComputeRoot;
    }
    if (s == "ComputeAt" || s == "2") {
        return PlacementKind::ComputeAt;
    }
    if (s == "StoreAtComputeAt" || s == "3") {
        return PlacementKind::StoreAtComputeAt;
    }
    user_error << "ProfileGuided: invalid PlacementKind '" << s << "'\n";
    return PlacementKind::ComputeRoot;
}

const char *annotation_to_str(LoopAnnotation a) {
    switch (a) {
    case LoopAnnotation::Serial:
        return "Serial";
    case LoopAnnotation::Vectorize:
        return "Vectorize";
    case LoopAnnotation::Parallel:
        return "Parallel";
    case LoopAnnotation::Unroll:
        return "Unroll";
    case LoopAnnotation::GPUBlock:
        return "GPUBlock";
    case LoopAnnotation::GPUThread:
        return "GPUThread";
    case LoopAnnotation::GPULane:
        return "GPULane";
    }
    return "Serial";
}

LoopAnnotation annotation_from_str(const std::string &s) {
    if (s == "Serial" || s == "0") {
        return LoopAnnotation::Serial;
    }
    if (s == "Vectorize" || s == "1") {
        return LoopAnnotation::Vectorize;
    }
    if (s == "Parallel" || s == "2") {
        return LoopAnnotation::Parallel;
    }
    if (s == "Unroll" || s == "3") {
        return LoopAnnotation::Unroll;
    }
    if (s == "GPUBlock" || s == "4") {
        return LoopAnnotation::GPUBlock;
    }
    if (s == "GPUThread" || s == "5") {
        return LoopAnnotation::GPUThread;
    }
    if (s == "GPULane" || s == "6") {
        return LoopAnnotation::GPULane;
    }
    user_error << "ProfileGuided: invalid LoopAnnotation '" << s << "'\n";
    return LoopAnnotation::Serial;
}

const char *tail_to_str(TailStrategy t) {
    switch (t) {
    case TailStrategy::RoundUp:
        return "RoundUp";
    case TailStrategy::GuardWithIf:
        return "GuardWithIf";
    case TailStrategy::PredicateLoads:
        return "PredicateLoads";
    case TailStrategy::PredicateStores:
        return "PredicateStores";
    case TailStrategy::ShiftInwards:
        return "ShiftInwards";
    case TailStrategy::ShiftInwardsAndBlend:
        return "ShiftInwardsAndBlend";
    case TailStrategy::RoundUpAndBlend:
        return "RoundUpAndBlend";
    case TailStrategy::Auto:
        return "Auto";
    }
    return "Auto";
}

TailStrategy tail_from_str(const std::string &s) {
    if (s == "RoundUp") {
        return TailStrategy::RoundUp;
    }
    if (s == "GuardWithIf" || s == "Predicate") {
        return TailStrategy::GuardWithIf;
    }
    if (s == "PredicateLoads") {
        return TailStrategy::PredicateLoads;
    }
    if (s == "PredicateStores") {
        return TailStrategy::PredicateStores;
    }
    if (s == "ShiftInwards") {
        return TailStrategy::ShiftInwards;
    }
    if (s == "ShiftInwardsAndBlend") {
        return TailStrategy::ShiftInwardsAndBlend;
    }
    if (s == "RoundUpAndBlend") {
        return TailStrategy::RoundUpAndBlend;
    }
    if (s == "Auto") {
        return TailStrategy::Auto;
    }
    user_error << "ProfileGuided: invalid TailStrategy '" << s << "'\n";
    return TailStrategy::Auto;
}

const char *memory_type_to_str(MemoryType m) {
    switch (m) {
    case MemoryType::Auto:
        return "Auto";
    case MemoryType::Heap:
        return "Heap";
    case MemoryType::Stack:
        return "Stack";
    case MemoryType::Register:
        return "Register";
    case MemoryType::GPUShared:
        return "GPUShared";
    case MemoryType::GPUTexture:
        return "GPUTexture";
    case MemoryType::LockedCache:
        return "LockedCache";
    case MemoryType::VTCM:
        return "VTCM";
    case MemoryType::Tile:
        return "Tile";
    case MemoryType::GPUSharedAsync:
        return "GPUSharedAsync";
    }
    return "Auto";
}

MemoryType memory_type_from_str(const std::string &s) {
    if (s == "Auto") {
        return MemoryType::Auto;
    }
    if (s == "Heap") {
        return MemoryType::Heap;
    }
    if (s == "Stack") {
        return MemoryType::Stack;
    }
    if (s == "Register") {
        return MemoryType::Register;
    }
    if (s == "GPUShared") {
        return MemoryType::GPUShared;
    }
    if (s == "GPUTexture") {
        return MemoryType::GPUTexture;
    }
    if (s == "LockedCache") {
        return MemoryType::LockedCache;
    }
    if (s == "VTCM") {
        return MemoryType::VTCM;
    }
    if (s == "Tile" || s == "AMXTile") {
        return MemoryType::Tile;
    }
    if (s == "GPUSharedAsync") {
        return MemoryType::GPUSharedAsync;
    }
    user_error << "ProfileGuided: invalid MemoryType '" << s << "'\n";
    return MemoryType::Auto;
}

const char *align_strategy_to_str(LoopAlignStrategy a) {
    switch (a) {
    case LoopAlignStrategy::AlignStart:
        return "AlignStart";
    case LoopAlignStrategy::AlignEnd:
        return "AlignEnd";
    case LoopAlignStrategy::NoAlign:
        return "NoAlign";
    case LoopAlignStrategy::Auto:
        return "Auto";
    }
    return "Auto";
}

LoopAlignStrategy align_strategy_from_str(const std::string &s) {
    if (s == "AlignStart") {
        return LoopAlignStrategy::AlignStart;
    }
    if (s == "AlignEnd") {
        return LoopAlignStrategy::AlignEnd;
    }
    if (s == "NoAlign") {
        return LoopAlignStrategy::NoAlign;
    }
    if (s == "Auto") {
        return LoopAlignStrategy::Auto;
    }
    user_error << "ProfileGuided: invalid LoopAlignStrategy '" << s << "'\n";
    return LoopAlignStrategy::Auto;
}

constexpr const char *kScheduleJsonLabel = "ScheduleTree JSON";

// Reads an optional string field `key` (allowing empty `""` strings) from `obj` into `*out`.
// Inputs: `obj`, `key`. Side effects: writes `*out` when present. Outputs: true if present.
bool json_read_optional_string(const std::map<std::string, JsonValue> &obj,
                               const char *key,
                               std::string *out) {
    auto it = obj.find(key);
    if (it == obj.end()) {
        return false;
    }
    user_assert(it->second.type == JsonType::String)
        << "ProfileGuided: " << kScheduleJsonLabel << " field '" << key << "' must be a string\n";
    *out = it->second.str_val;
    return true;
}

// Finds an optional JSON array field `key` in `parent`, raising `user_error` if non-array.
// Inputs: `parent`, `key`. Outputs: pointer to array vector or nullptr. Side effects: none.
const std::vector<JsonValue> *json_find_array(const std::map<std::string, JsonValue> &parent,
                                              const char *key) {
    auto it = parent.find(key);
    if (it == parent.end()) {
        return nullptr;
    }
    user_assert(it->second.type == JsonType::Array)
        << "ProfileGuided: " << kScheduleJsonLabel << " field '" << key << "' must be an array\n";
    return &it->second.array_val;
}

// Writes one `StageScheduleSpec` as formatted JSON into `oss`.
// Inputs: `st`. Side effects: appends JSON object text to `oss`.
void write_stage_schedule_json(std::ostream &oss, const StageScheduleSpec &st) {
    oss << "        {\n"
        << "          \"stage_index\": " << st.stage_index << ",\n"
        << "          \"use_atomic\": " << (st.use_atomic ? "true" : "false") << ",\n"
        << "          \"allow_race_conditions\": " << (st.allow_race_conditions ? "true" : "false") << ",\n"
        << "          \"rfactor\": {\n"
        << "            \"enabled\": " << (st.rfactor.enabled ? "true" : "false") << ",\n"
        << "            \"rvar_name\": \"" << json_escape(st.rfactor.rvar_name) << "\",\n"
        << "            \"outer_rvar_name\": \"" << json_escape(st.rfactor.outer_rvar_name) << "\",\n"
        << "            \"inner_rvar_name\": \"" << json_escape(st.rfactor.inner_rvar_name) << "\",\n"
        << "            \"helper_var_name\": \"" << json_escape(st.rfactor.helper_var_name) << "\",\n"
        << "            \"factor\": " << st.rfactor.factor << ",\n"
        << "            \"vectorize_intermediate\": " << (st.rfactor.vectorize_intermediate ? "true" : "false") << "\n"
        << "          },\n";

    oss << "          \"splits\": [";
    for (size_t k = 0; k < st.splits.size(); ++k) {
        const SplitDirective &sp = st.splits[k];
        oss << (k == 0 ? "\n" : ",\n")
            << "            { \"old_var\": \"" << json_escape(sp.old_var)
            << "\", \"outer_var\": \"" << json_escape(sp.outer_var)
            << "\", \"inner_var\": \"" << json_escape(sp.inner_var)
            << "\", \"factor\": " << sp.factor
            << ", \"tail\": \"" << tail_to_str(sp.tail)
            << "\", \"is_rvar\": " << (sp.is_rvar ? "true" : "false") << " }";
    }
    oss << (st.splits.empty() ? "],\n" : "\n          ],\n");

    oss << "          \"fuses\": [";
    for (size_t k = 0; k < st.fuses.size(); ++k) {
        const FuseDirective &fu = st.fuses[k];
        oss << (k == 0 ? "\n" : ",\n")
            << "            { \"var1\": \"" << json_escape(fu.var1)
            << "\", \"var2\": \"" << json_escape(fu.var2)
            << "\", \"fused_var\": \"" << json_escape(fu.fused_var) << "\" }";
    }
    oss << (st.fuses.empty() ? "],\n" : "\n          ],\n");

    oss << "          \"reorder_vars\": [";
    for (size_t k = 0; k < st.reorder_vars.size(); ++k) {
        if (k > 0) {
            oss << ", ";
        }
        oss << "\"" << json_escape(st.reorder_vars[k]) << "\"";
    }
    oss << "],\n";

    oss << "          \"bindings\": [";
    for (size_t k = 0; k < st.bindings.size(); ++k) {
        const LoopBinding &b = st.bindings[k];
        oss << (k == 0 ? "\n" : ",\n")
            << "            { \"var\": \"" << json_escape(b.var)
            << "\", \"annotation\": \"" << annotation_to_str(b.annotation)
            << "\", \"is_rvar\": " << (b.is_rvar ? "true" : "false") << " }";
    }
    oss << (st.bindings.empty() ? "],\n" : "\n          ],\n");

    oss << "          \"prefetches\": [";
    for (size_t k = 0; k < st.prefetches.size(); ++k) {
        const PrefetchSpec &pf = st.prefetches[k];
        oss << (k == 0 ? "\n" : ",\n")
            << "            { \"target_func\": \"" << json_escape(pf.target_func)
            << "\", \"at_var\": \"" << json_escape(pf.at_var)
            << "\", \"from_var\": \"" << json_escape(pf.from_var)
            << "\", \"offset\": " << pf.offset << " }";
    }
    oss << (st.prefetches.empty() ? "]\n" : "\n          ]\n")
        << "        }";
}

// Writes one `FuncScheduleSpec` as formatted JSON into `oss`.
// Inputs: `f`. Side effects: appends JSON object text to `oss`.
void write_func_schedule_json(std::ostream &oss, const FuncScheduleSpec &f) {
    oss << "    {\n"
        << "      \"func_index\": " << f.func_index << ",\n"
        << "      \"func_name\": \"" << json_escape(f.func_name) << "\",\n"
        << "      \"placement\": \"" << placement_to_str(f.placement) << "\",\n"
        << "      \"compute_at_func\": \"" << json_escape(f.compute_at_func) << "\",\n"
        << "      \"compute_at_var\": \"" << json_escape(f.compute_at_var) << "\",\n"
        << "      \"store_at_func\": \"" << json_escape(f.store_at_func) << "\",\n"
        << "      \"store_at_var\": \"" << json_escape(f.store_at_var) << "\",\n"
        << "      \"hoist_storage\": " << (f.hoist_storage ? "true" : "false") << ",\n"
        << "      \"async_producer\": " << (f.async_producer ? "true" : "false") << ",\n"
        << "      \"never_partition_all\": " << (f.never_partition_all ? "true" : "false") << ",\n"
        << "      \"gpu_max_registers\": " << f.gpu_max_registers << ",\n"
        << "      \"memory_type\": \"" << memory_type_to_str(f.memory_type) << "\",\n";

    oss << "      \"storage_order\": [";
    for (size_t j = 0; j < f.storage_order.size(); ++j) {
        if (j > 0) {
            oss << ", ";
        }
        oss << "\"" << json_escape(f.storage_order[j]) << "\"";
    }
    oss << "],\n";

    oss << "      \"align_dim_var\": \"" << json_escape(f.align_dim_var) << "\",\n"
        << "      \"align_modulus\": " << f.align_modulus << ",\n";

    oss << "      \"bound_extents\": [";
    for (size_t j = 0; j < f.bound_extents.size(); ++j) {
        if (j > 0) {
            oss << ", ";
        }
        oss << "{ \"dim_var\": \"" << json_escape(f.bound_extents[j].dim_var)
            << "\", \"extent\": " << f.bound_extents[j].extent << " }";
    }
    oss << "],\n";

    if (f.fold_storage.has_value()) {
        oss << "      \"fold_storage\": { \"dim_var\": \"" << json_escape(f.fold_storage->dim_var)
            << "\", \"factor\": " << f.fold_storage->factor
            << ", \"fold_forward\": " << (f.fold_storage->fold_forward ? "true" : "false") << " },\n";
    } else {
        oss << "      \"fold_storage\": null,\n";
    }

    oss << "      \"shared_stage_in\": { \"enabled\": " << (f.shared_stage_in.enabled ? "true" : "false");
    if (f.shared_stage_in.enabled) {
        oss << ", \"consumer_func\": \"" << json_escape(f.shared_stage_in.consumer_func)
            << "\", \"compute_at_func\": \"" << json_escape(f.shared_stage_in.compute_at_func)
            << "\", \"compute_at_var\": \"" << json_escape(f.shared_stage_in.compute_at_var)
            << "\", \"compute_with_peer_func\": \"" << json_escape(f.shared_stage_in.compute_with_peer_func)
            << "\", \"memory_type\": \"" << memory_type_to_str(f.shared_stage_in.memory_type)
            << "\", \"bx\": " << f.shared_stage_in.bx
            << ", \"by\": " << f.shared_stage_in.by
            << ", \"vec_lanes\": " << f.shared_stage_in.vec_lanes
            << ", \"align_modulus\": " << f.shared_stage_in.align_modulus
            << ", \"est_shared_bytes\": " << f.shared_stage_in.est_shared_bytes
            << ", \"stage_loads_in_registers\": " << (f.shared_stage_in.stage_loads_in_registers ? "true" : "false")
            << ", \"reg_compute_at_var\": \"" << json_escape(f.shared_stage_in.reg_compute_at_var)
            << "\", \"reg_vec_lanes\": " << f.shared_stage_in.reg_vec_lanes
            << ", \"reg_unroll_x\": " << f.shared_stage_in.reg_unroll_x
            << ", \"reg_unroll_y\": " << f.shared_stage_in.reg_unroll_y;
    }
    oss << " },\n";

    oss << "      \"clone_in\": [";
    for (size_t j = 0; j < f.clone_in_specs.size(); ++j) {
        const CloneInSpec &ci = f.clone_in_specs[j];
        if (j > 0) {
            oss << ", ";
        }
        oss << "{ \"consumer_func\": \"" << json_escape(ci.consumer_func)
            << "\", \"anchor_func\": \"" << json_escape(ci.anchor_func)
            << "\", \"compute_at_var\": \"" << json_escape(ci.compute_at_var)
            << "\", \"store_at_var\": \"" << json_escape(ci.store_at_var)
            << "\", \"hoist_storage\": " << (ci.hoist_storage ? "true" : "false")
            << ", \"memory_type\": \"" << memory_type_to_str(ci.memory_type)
            << "\", \"vec_lanes\": " << ci.vec_lanes
            << ", \"bx\": " << ci.bx
            << ", \"by\": " << ci.by << " }";
    }
    oss << "],\n";

    write_virtual_nodes_json(oss, f.virtual_nodes);

    oss << "      \"specializations\": [";
    for (size_t j = 0; j < f.specializations.size(); ++j) {
        const DimSpecializationSpec &ds = f.specializations[j];
        if (j > 0) {
            oss << ", ";
        }
        oss << "{ \"dim_index\": " << ds.dim_index
            << ", \"min_val\": " << ds.min_val
            << ", \"extent_val\": " << ds.extent_val
            << ", \"modulus_val\": " << ds.modulus_val << " }";
    }
    oss << "],\n";

    write_param_guards_json(oss, f.param_guards);

    oss << "      \"compute_with_func\": \"" << json_escape(f.compute_with_func) << "\",\n"
        << "      \"compute_with_var\": \"" << json_escape(f.compute_with_var) << "\",\n"
        << "      \"compute_with_align\": \"" << align_strategy_to_str(f.compute_with_align) << "\",\n"
        << "      \"tile_x\": " << f.tile_x << ",\n"
        << "      \"tile_y\": " << f.tile_y << ",\n"
        << "      \"unroll_factor\": " << f.unroll_factor << ",\n"
        << "      \"est_l1_bytes\": " << f.est_l1_bytes << ",\n"
        << "      \"est_l2_bytes\": " << f.est_l2_bytes << ",\n"
        << "      \"est_tlb_pages\": " << f.est_tlb_pages << ",\n"
        << "      \"est_roofline_ns\": ";
    if (std::isfinite(f.est_roofline_ns)) {
        oss << format_json_double(f.est_roofline_ns);
    } else {
        oss << "null";
    }
    oss << ",\n";

    oss << "      \"stages\": [";
    for (size_t s = 0; s < f.stages.size(); ++s) {
        oss << (s == 0 ? "\n" : ",\n");
        write_stage_schedule_json(oss, f.stages[s]);
    }
    oss << (f.stages.empty() ? "]\n" : "\n      ]\n")
        << "    }";
}

// Parses a JSON stage object into `StageScheduleSpec`.
// Inputs: `sobj`. Outputs: `StageScheduleSpec`. Side effects: none.
StageScheduleSpec parse_stage_schedule_json(const std::map<std::string, JsonValue> &sobj) {
    StageScheduleSpec st;
    json_read_int(sobj, "stage", "stage_index", 0, &st.stage_index, kScheduleJsonLabel);
    json_read_bool(sobj, "stage", "use_atomic", &st.use_atomic, kScheduleJsonLabel);
    json_read_bool(sobj, "stage", "allow_race_conditions", &st.allow_race_conditions, kScheduleJsonLabel);

    if (const auto *rf = json_find_object(sobj, "rfactor", kScheduleJsonLabel)) {
        json_read_bool(*rf, "rfactor", "enabled", &st.rfactor.enabled, kScheduleJsonLabel);
        json_read_optional_string(*rf, "rvar_name", &st.rfactor.rvar_name);
        json_read_optional_string(*rf, "outer_rvar_name", &st.rfactor.outer_rvar_name);
        json_read_optional_string(*rf, "inner_rvar_name", &st.rfactor.inner_rvar_name);
        json_read_optional_string(*rf, "helper_var_name", &st.rfactor.helper_var_name);
        json_read_int(*rf, "rfactor", "factor", 1, &st.rfactor.factor, kScheduleJsonLabel);
        json_read_bool(*rf, "rfactor", "vectorize_intermediate", &st.rfactor.vectorize_intermediate, kScheduleJsonLabel);
    }

    if (const auto *splits = json_find_array(sobj, "splits")) {
        st.splits.reserve(splits->size());
        for (const JsonValue &sv : *splits) {
            user_assert(sv.type == JsonType::Object)
                << "ProfileGuided: " << kScheduleJsonLabel << " split entry must be an object\n";
            SplitDirective sp;
            json_read_optional_string(sv.object_val, "old_var", &sp.old_var);
            json_read_optional_string(sv.object_val, "outer_var", &sp.outer_var);
            json_read_optional_string(sv.object_val, "inner_var", &sp.inner_var);
            json_read_int(sv.object_val, "split", "factor", 1, &sp.factor, kScheduleJsonLabel);
            std::string tail_s;
            if (json_read_optional_string(sv.object_val, "tail", &tail_s) && !tail_s.empty()) {
                sp.tail = tail_from_str(tail_s);
            }
            json_read_bool(sv.object_val, "split", "is_rvar", &sp.is_rvar, kScheduleJsonLabel);
            st.splits.push_back(std::move(sp));
        }
    }

    if (const auto *fuses = json_find_array(sobj, "fuses")) {
        st.fuses.reserve(fuses->size());
        for (const JsonValue &fv : *fuses) {
            user_assert(fv.type == JsonType::Object)
                << "ProfileGuided: " << kScheduleJsonLabel << " fuse entry must be an object\n";
            FuseDirective fu;
            json_read_optional_string(fv.object_val, "var1", &fu.var1);
            json_read_optional_string(fv.object_val, "var2", &fu.var2);
            json_read_optional_string(fv.object_val, "fused_var", &fu.fused_var);
            st.fuses.push_back(std::move(fu));
        }
    }

    if (const auto *reorder_arr = json_find_array(sobj, "reorder_vars")) {
        st.reorder_vars.reserve(reorder_arr->size());
        for (const JsonValue &rv : *reorder_arr) {
            user_assert(rv.type == JsonType::String)
                << "ProfileGuided: " << kScheduleJsonLabel << " reorder_vars item must be a string\n";
            st.reorder_vars.push_back(rv.str_val);
        }
    }

    if (const auto *binds = json_find_array(sobj, "bindings")) {
        st.bindings.reserve(binds->size());
        for (const JsonValue &bv : *binds) {
            user_assert(bv.type == JsonType::Object)
                << "ProfileGuided: " << kScheduleJsonLabel << " binding entry must be an object\n";
            LoopBinding b;
            json_read_optional_string(bv.object_val, "var", &b.var);
            std::string ann_s;
            if (json_read_optional_string(bv.object_val, "annotation", &ann_s) && !ann_s.empty()) {
                b.annotation = annotation_from_str(ann_s);
            }
            json_read_bool(bv.object_val, "binding", "is_rvar", &b.is_rvar, kScheduleJsonLabel);
            st.bindings.push_back(std::move(b));
        }
    }

    if (const auto *prefs = json_find_array(sobj, "prefetches")) {
        st.prefetches.reserve(prefs->size());
        for (const JsonValue &pv : *prefs) {
            user_assert(pv.type == JsonType::Object)
                << "ProfileGuided: " << kScheduleJsonLabel << " prefetch entry must be an object\n";
            PrefetchSpec pf;
            json_read_optional_string(pv.object_val, "target_func", &pf.target_func);
            json_read_optional_string(pv.object_val, "at_var", &pf.at_var);
            json_read_optional_string(pv.object_val, "from_var", &pf.from_var);
            json_read_int(pv.object_val, "prefetch", "offset", 1, &pf.offset, kScheduleJsonLabel);
            if (!pf.target_func.empty() && !pf.at_var.empty() && !pf.from_var.empty()) {
                st.prefetches.push_back(std::move(pf));
            }
        }
    }

    return st;
}

// Parses a JSON function object into `FuncScheduleSpec`.
// Inputs: `fobj`. Outputs: `FuncScheduleSpec`. Side effects: none.
FuncScheduleSpec parse_func_schedule_json(const std::map<std::string, JsonValue> &fobj) {
    FuncScheduleSpec f;
    json_read_int(fobj, "func", "func_index", 0, &f.func_index, kScheduleJsonLabel);
    json_read_optional_string(fobj, "func_name", &f.func_name);

    std::string place_s;
    if (json_read_optional_string(fobj, "placement", &place_s) && !place_s.empty()) {
        f.placement = placement_from_str(place_s);
    }
    json_read_optional_string(fobj, "compute_at_func", &f.compute_at_func);
    json_read_optional_string(fobj, "compute_at_var", &f.compute_at_var);
    json_read_optional_string(fobj, "store_at_func", &f.store_at_func);
    json_read_optional_string(fobj, "store_at_var", &f.store_at_var);
    json_read_bool(fobj, "func", "hoist_storage", &f.hoist_storage, kScheduleJsonLabel);
    json_read_bool(fobj, "func", "async_producer", &f.async_producer, kScheduleJsonLabel);
    json_read_bool(fobj, "func", "never_partition_all", &f.never_partition_all, kScheduleJsonLabel);
    json_read_int(fobj, "func", "gpu_max_registers", 0, &f.gpu_max_registers, kScheduleJsonLabel);

    std::string mem_s;
    if (json_read_optional_string(fobj, "memory_type", &mem_s) && !mem_s.empty()) {
        f.memory_type = memory_type_from_str(mem_s);
    }

    if (const auto *storage_arr = json_find_array(fobj, "storage_order")) {
        f.storage_order.reserve(storage_arr->size());
        for (const JsonValue &sv : *storage_arr) {
            user_assert(sv.type == JsonType::String)
                << "ProfileGuided: " << kScheduleJsonLabel << " storage_order item must be a string\n";
            f.storage_order.push_back(sv.str_val);
        }
    }

    json_read_optional_string(fobj, "align_dim_var", &f.align_dim_var);
    json_read_int(fobj, "func", "align_modulus", 0, &f.align_modulus, kScheduleJsonLabel);

    if (const auto *be_arr = json_find_array(fobj, "bound_extents")) {
        f.bound_extents.reserve(be_arr->size());
        for (const JsonValue &bev : *be_arr) {
            user_assert(bev.type == JsonType::Object)
                << "ProfileGuided: " << kScheduleJsonLabel << " bound_extents item must be an object\n";
            BoundExtentSpec be;
            json_read_optional_string(bev.object_val, "dim_var", &be.dim_var);
            json_read_int(bev.object_val, "bound_extent", "extent", 0, &be.extent, kScheduleJsonLabel);
            if (!be.dim_var.empty() && be.extent > 0) {
                f.bound_extents.push_back(std::move(be));
            }
        }
    }

    if (auto fold_it = fobj.find("fold_storage");
        fold_it != fobj.end() && fold_it->second.type != JsonType::Null) {
        user_assert(fold_it->second.type == JsonType::Object)
            << "ProfileGuided: " << kScheduleJsonLabel << " field 'fold_storage' must be an object or null\n";
        StorageFoldSpec fold;
        json_read_optional_string(fold_it->second.object_val, "dim_var", &fold.dim_var);
        json_read_int(fold_it->second.object_val, "fold_storage", "factor", 0, &fold.factor, kScheduleJsonLabel);
        json_read_bool(fold_it->second.object_val, "fold_storage", "fold_forward", &fold.fold_forward, kScheduleJsonLabel);
        f.fold_storage = std::move(fold);
    }

    if (auto si_it = fobj.find("shared_stage_in");
        si_it != fobj.end() && si_it->second.type != JsonType::Null) {
        user_assert(si_it->second.type == JsonType::Object)
            << "ProfileGuided: " << kScheduleJsonLabel << " field 'shared_stage_in' must be an object\n";
        const auto &sio = si_it->second.object_val;
        json_read_bool(sio, "shared_stage_in", "enabled", &f.shared_stage_in.enabled, kScheduleJsonLabel);
        json_read_optional_string(sio, "consumer_func", &f.shared_stage_in.consumer_func);
        json_read_optional_string(sio, "compute_at_func", &f.shared_stage_in.compute_at_func);
        json_read_optional_string(sio, "compute_at_var", &f.shared_stage_in.compute_at_var);
        json_read_optional_string(sio, "compute_with_peer_func", &f.shared_stage_in.compute_with_peer_func);
        std::string si_mem;
        if (json_read_optional_string(sio, "memory_type", &si_mem) && !si_mem.empty()) {
            f.shared_stage_in.memory_type = memory_type_from_str(si_mem);
        }
        json_read_int(sio, "shared_stage_in", "bx", 1, &f.shared_stage_in.bx, kScheduleJsonLabel);
        json_read_int(sio, "shared_stage_in", "by", 1, &f.shared_stage_in.by, kScheduleJsonLabel);
        json_read_int(sio, "shared_stage_in", "vec_lanes", 1, &f.shared_stage_in.vec_lanes, kScheduleJsonLabel);
        json_read_int(sio, "shared_stage_in", "align_modulus", 0, &f.shared_stage_in.align_modulus, kScheduleJsonLabel);
        json_read_uint64(sio, "shared_stage_in", "est_shared_bytes", 0, &f.shared_stage_in.est_shared_bytes, kScheduleJsonLabel);
        json_read_bool(sio, "shared_stage_in", "stage_loads_in_registers",
                       &f.shared_stage_in.stage_loads_in_registers, kScheduleJsonLabel);
        json_read_optional_string(sio, "reg_compute_at_var", &f.shared_stage_in.reg_compute_at_var);
        json_read_int(sio, "shared_stage_in", "reg_vec_lanes", 1, &f.shared_stage_in.reg_vec_lanes, kScheduleJsonLabel);
        json_read_int(sio, "shared_stage_in", "reg_unroll_x", 1, &f.shared_stage_in.reg_unroll_x, kScheduleJsonLabel);
        json_read_int(sio, "shared_stage_in", "reg_unroll_y", 1, &f.shared_stage_in.reg_unroll_y, kScheduleJsonLabel);
    }

    if (const auto *ci_arr = json_find_array(fobj, "clone_in")) {
        f.clone_in_specs.reserve(ci_arr->size());
        for (const JsonValue &civ : *ci_arr) {
            user_assert(civ.type == JsonType::Object)
                << "ProfileGuided: " << kScheduleJsonLabel << " clone_in item must be an object\n";
            CloneInSpec ci;
            json_read_optional_string(civ.object_val, "consumer_func", &ci.consumer_func);
            json_read_optional_string(civ.object_val, "anchor_func", &ci.anchor_func);
            json_read_optional_string(civ.object_val, "compute_at_var", &ci.compute_at_var);
            json_read_optional_string(civ.object_val, "store_at_var", &ci.store_at_var);
            json_read_bool(civ.object_val, "clone_in", "hoist_storage", &ci.hoist_storage, kScheduleJsonLabel);
            std::string ci_mem;
            if (json_read_optional_string(civ.object_val, "memory_type", &ci_mem) && !ci_mem.empty()) {
                ci.memory_type = memory_type_from_str(ci_mem);
            }
            json_read_int(civ.object_val, "clone_in", "vec_lanes", 1, &ci.vec_lanes, kScheduleJsonLabel);
            json_read_int(civ.object_val, "clone_in", "bx", 1, &ci.bx, kScheduleJsonLabel);
            json_read_int(civ.object_val, "clone_in", "by", 1, &ci.by, kScheduleJsonLabel);
            if (!ci.consumer_func.empty() && !ci.compute_at_var.empty()) {
                f.clone_in_specs.push_back(std::move(ci));
            }
        }
    }

    if (const auto *vn_arr = json_find_array(fobj, "virtual_nodes")) {
        f.virtual_nodes = parse_virtual_nodes_json(*vn_arr);
    }

    if (const auto *sp_arr = json_find_array(fobj, "specializations")) {
        f.specializations.reserve(sp_arr->size());
        for (const JsonValue &spv : *sp_arr) {
            user_assert(spv.type == JsonType::Object)
                << "ProfileGuided: " << kScheduleJsonLabel << " specializations item must be an object\n";
            DimSpecializationSpec ds;
            json_read_int(spv.object_val, "specialization", "dim_index", 0, &ds.dim_index, kScheduleJsonLabel);
            int min_v = 0;
            int ext_v = 1;
            int mod_v = 0;
            json_read_int(spv.object_val, "specialization", "min_val", -1048576, &min_v, kScheduleJsonLabel);
            json_read_int(spv.object_val, "specialization", "extent_val", 0, &ext_v, kScheduleJsonLabel);
            json_read_int(spv.object_val, "specialization", "modulus_val", 0, &mod_v, kScheduleJsonLabel);
            ds.min_val = min_v;
            ds.extent_val = ext_v;
            ds.modulus_val = mod_v;
            f.specializations.push_back(ds);
        }
    }

    if (const auto *pg_arr = json_find_array(fobj, "param_guards")) {
        f.param_guards = parse_param_guards_json(*pg_arr);
    }

    json_read_optional_string(fobj, "compute_with_func", &f.compute_with_func);
    json_read_optional_string(fobj, "compute_with_var", &f.compute_with_var);
    std::string align_s;
    if (json_read_optional_string(fobj, "compute_with_align", &align_s) && !align_s.empty()) {
        f.compute_with_align = align_strategy_from_str(align_s);
    }

    json_read_int(fobj, "func", "tile_x", 0, &f.tile_x, kScheduleJsonLabel);
    json_read_int(fobj, "func", "tile_y", 0, &f.tile_y, kScheduleJsonLabel);
    json_read_int(fobj, "func", "unroll_factor", 0, &f.unroll_factor, kScheduleJsonLabel);
    json_read_uint64(fobj, "func", "est_l1_bytes", 0, &f.est_l1_bytes, kScheduleJsonLabel);
    json_read_uint64(fobj, "func", "est_l2_bytes", 0, &f.est_l2_bytes, kScheduleJsonLabel);
    json_read_uint64(fobj, "func", "est_tlb_pages", 0, &f.est_tlb_pages, kScheduleJsonLabel);

    if (auto rf_it = fobj.find("est_roofline_ns"); rf_it != fobj.end()) {
        if (rf_it->second.type == JsonType::Null) {
            f.est_roofline_ns = std::numeric_limits<double>::infinity();
        } else {
            user_assert(rf_it->second.type == JsonType::Number)
                << "ProfileGuided: " << kScheduleJsonLabel << " field 'est_roofline_ns' must be a number or null\n";
            f.est_roofline_ns = rf_it->second.num_val;
        }
    }

    if (const auto *stages = json_find_array(fobj, "stages")) {
        f.stages.reserve(stages->size());
        for (const JsonValue &sv : *stages) {
            user_assert(sv.type == JsonType::Object)
                << "ProfileGuided: " << kScheduleJsonLabel << " stage entry must be an object\n";
            f.stages.push_back(parse_stage_schedule_json(sv.object_val));
        }
    }

    return f;
}

// Applies Func-level storage layout directives (`gpu_max_registers`, `reorder_storage`,
// `store_in`, `align_storage`, `fold_storage`) to `f`. Mutates `f`.
void apply_func_storage_directives(Func &f,
                                   const FuncScheduleSpec &spec,
                                   bool is_output,
                                   const Target &target) {
    if (spec.gpu_max_registers > 0 && target.has_feature(Target::CUDA)) {
        f.gpu_max_registers(DeviceAPI::CUDA, spec.gpu_max_registers);
    }
    if (spec.storage_order.size() >= 2) {
        std::vector<Var> storage_vars;
        std::set<std::string> seen;
        for (const auto &vname : spec.storage_order) {
            if (!vname.empty() && !seen.count(vname) && has_storage_dim(f, vname)) {
                seen.insert(vname);
                storage_vars.emplace_back(vname);
            }
        }
        if (storage_vars.size() >= 2) {
            f.reorder_storage(storage_vars);
        }
    }

    if (is_output) {
        return;
    }
    if (spec.memory_type != MemoryType::Auto) {
        f.store_in(spec.memory_type);
    }
    if (!spec.align_dim_var.empty() && spec.align_modulus > 0 && has_storage_dim(f, spec.align_dim_var)) {
        f.align_storage(Var(spec.align_dim_var), spec.align_modulus);
    }
    for (const BoundExtentSpec &be : spec.bound_extents) {
        if (!be.dim_var.empty() && be.extent > 0 && has_storage_dim(f, be.dim_var)) {
            f.bound_extent(Var(be.dim_var), be.extent);
        }
    }
    if (spec.fold_storage.has_value() &&
        !spec.fold_storage->dim_var.empty() &&
        spec.fold_storage->factor > 0 &&
        has_storage_dim(f, spec.fold_storage->dim_var)) {
        f.fold_storage(Var(spec.fold_storage->dim_var),
                       spec.fold_storage->factor,
                       spec.fold_storage->fold_forward);
    }
}

// Applies associative `.rfactor(...)` decomposition on an update stage and schedules the
// synthesized intermediate `Func`. Mutates `f`, reassigns `stage` to the updated definition,
// and records `inter` in `rfactor_handles_out[st.stage_index]` for `ScheduleGraph` overrides.
void apply_stage_rfactor_directive(Func &f,
                                   Stage &stage,
                                   const FuncScheduleSpec &spec,
                                   const StageScheduleSpec &st,
                                   bool is_output,
                                   const Target &target,
                                   std::map<int, Func> &rfactor_handles_out) {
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

    if (spec.placement == PlacementKind::ComputeRoot || is_output) {
        inter.compute_root();
    } else {
        inter.compute_at(f, Var::outermost());
    }

    if (rf.vectorize_intermediate) {
        const Type elem_t = f.types().empty() ? Float(32) : f.types()[0];
        const int vec_w = std::max(2, target.natural_vector_size(elem_t));
        if (orig_ext.has_value() && *orig_ext > 0) {
            const int64_t outer_ext = (*orig_ext + rf.factor - 1) / rf.factor;
            if (outer_ext >= 2 && outer_ext <= 16) {
                inter.vectorize(Var(rf.helper_var_name));
                inter.update(0).vectorize(Var(rf.helper_var_name));
            } else if (outer_ext > 16) {
                inter.vectorize(Var(rf.helper_var_name), vec_w, TailStrategy::GuardWithIf);
                inter.update(0).vectorize(Var(rf.helper_var_name), vec_w, TailStrategy::GuardWithIf);
            }
        } else {
            inter.vectorize(Var(rf.helper_var_name), vec_w, TailStrategy::GuardWithIf);
            inter.update(0).vectorize(Var(rf.helper_var_name), vec_w, TailStrategy::GuardWithIf);
        }
        return;
    }

    if ((spec.placement == PlacementKind::ComputeRoot || is_output) && !target.has_gpu_feature()) {
        // Pad intermediate slices to 64B cache lines so threads updating distinct `u` lanes never false-share.
        const Type elem_t = f.types().empty() ? Float(32) : f.types()[0];
        const int cl_elems = std::max(2, 64 / std::max(1, elem_t.bytes()));
        if (inter.args().size() >= 2) {
            inter.align_storage(inter.args()[0], cl_elems);
        }
        std::vector<VarOrRVar> upd_order;
        for (const Dim &d : inter.update(0).get_schedule().dims()) {
            if (d.var != Var::outermost().name() && d.var != rf.helper_var_name) {
                upd_order.push_back(d.is_rvar() ? VarOrRVar(RVar(d.var)) : VarOrRVar(Var(d.var)));
            }
        }
        upd_order.emplace_back(Var(rf.helper_var_name));
        if (upd_order.size() >= 2) {
            inter.update(0).reorder(upd_order);
        }
        inter.parallel(Var(rf.helper_var_name));
        inter.update(0).parallel(Var(rf.helper_var_name));
    }
}

// Applies `.split`, `.fuse`, `.reorder`, atomicity, loop-type bindings, and CPU `.prefetch` to `stage`.
void apply_stage_reshaping_and_bindings(Stage &stage,
                                        const FuncScheduleSpec &spec,
                                        const StageScheduleSpec &st,
                                        const std::map<std::string, Func> &name_to_func,
                                        const std::map<std::string, PlacementKind> &name_to_placement,
                                        const Target &target) {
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
        if (is_rv) {
            stage.split(RVar(sp.old_var), RVar(sp.outer_var), RVar(sp.inner_var), sp.factor, tail);
        } else {
            stage.split(Var(sp.old_var), Var(sp.outer_var), Var(sp.inner_var), sp.factor, tail);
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
            if (d1->is_rvar()) {
                stage.fuse(RVar(fu.var1), RVar(fu.var2), RVar(fu.fused_var));
            } else {
                stage.fuse(Var(fu.var1), Var(fu.var2), Var(fu.fused_var));
            }
        }
    };

    auto apply_reorder = [&]() {
        if (st.reorder_vars.size() < 2) {
            return;
        }
        std::vector<VarOrRVar> order;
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
                }
                continue;
            }
            const Dim *d = find_stage_dim(stage, vname);
            if (!d || seen_dims.count(d->var)) {
                continue;
            }
            seen_dims.insert(d->var);
            order.push_back(d->is_rvar() ? VarOrRVar(RVar(vname)) : VarOrRVar(Var(vname)));
        }
        if (order.size() >= 2) {
            stage.reorder(order);
        }
    };

    if (should_reorder_before_fuse(stage, st)) {
        apply_reorder();
        apply_fuses();
    } else {
        apply_fuses();
        apply_reorder();
    }

    if (st.allow_race_conditions) {
        stage.allow_race_conditions();
    }
    if (st.use_atomic) {
        stage.atomic();
    }
    if (spec.never_partition_all) {
        stage.never_partition_all();
    }

    int gpu_block_count = 0;
    int gpu_thread_count = 0;
    for (const auto &b : st.bindings) {
        if (b.annotation == LoopAnnotation::Serial || b.var.empty()) {
            continue;
        }
        if (b.var != "__outermost" && find_stage_dim(stage, b.var) == nullptr) {
            continue;
        }
        const VarOrRVar loop_var = make_stage_var_or_rvar(stage, b.var, b.is_rvar);
        switch (b.annotation) {
        case LoopAnnotation::Serial:
            break;
        case LoopAnnotation::Vectorize:
            stage.vectorize(loop_var);
            break;
        case LoopAnnotation::Parallel:
            stage.parallel(loop_var);
            break;
        case LoopAnnotation::Unroll:
            stage.unroll(loop_var);
            break;
        case LoopAnnotation::GPUBlock:
            if (gpu_block_count < 3) {
                stage.gpu_blocks(loop_var);
                ++gpu_block_count;
            }
            break;
        case LoopAnnotation::GPUThread:
            if (gpu_thread_count < 3) {
                stage.gpu_threads(loop_var);
                ++gpu_thread_count;
            }
            break;
        case LoopAnnotation::GPULane:
            stage.gpu_lanes(loop_var);
            break;
        }
    }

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
            if (find_stage_dim(stage, pf.at_var) == nullptr ||
                find_stage_dim(stage, pf.from_var) == nullptr) {
                continue;
            }
            stage.prefetch(f_it->second,
                           make_stage_var_or_rvar(stage, pf.at_var, false),
                           make_stage_var_or_rvar(stage, pf.from_var, false),
                           pf.offset,
                           PrefetchBoundStrategy::NonFaulting);
        }
    }
}

// Pass 0 helper: creates clean unsplit `Func::clone_in(consumer)` clones before Pass 1 mutates `f`'s stage splits.
std::vector<std::vector<std::pair<const CloneInSpec *, Func>>>
create_func_clone_in_handles(const std::vector<FuncScheduleSpec> &funcs,
                             std::vector<Func> &idx_to_func,
                             const std::map<std::string, Func> &name_to_func) {
    std::vector<std::vector<std::pair<const CloneInSpec *, Func>>> out(funcs.size());
    for (size_t i = 0; i < funcs.size(); ++i) {
        const FuncScheduleSpec &spec = funcs[i];
        Func &f = idx_to_func[i];
        if (spec.clone_in_specs.empty() || f.is_extern()) {
            continue;
        }
        for (const CloneInSpec &ci : spec.clone_in_specs) {
            if (ci.consumer_func.empty() || ci.compute_at_var.empty() ||
                ci.consumer_func == spec.func_name) {
                continue;
            }
            auto cons_it = name_to_func.find(ci.consumer_func);
            if (cons_it == name_to_func.end() || cons_it->second.is_extern()) {
                continue;
            }
            Func cl = f.clone_in(cons_it->second);
            out[i].emplace_back(&ci, std::move(cl));
        }
    }
    return out;
}

// Pass 2 helper: schedules `Func::clone_in` handles created in Pass 0 once consumer loop vars exist.
void apply_func_clone_in_directives(std::vector<std::pair<const CloneInSpec *, Func>> &clones,
                                    const std::map<std::string, Func> &name_to_func,
                                    const Target &target) {
    for (auto &[ci_ptr, cl] : clones) {
        const CloneInSpec &ci = *ci_ptr;
        const std::string &anc_name = ci.anchor_func.empty() ? ci.consumer_func : ci.anchor_func;
        auto cons_it = name_to_func.find(anc_name);
        if (cons_it == name_to_func.end() || cons_it->second.is_extern()) {
            continue;
        }
        const Func &cons = cons_it->second;
        if (ci.memory_type != MemoryType::Auto &&
            (target.has_gpu_feature() ||
             (ci.memory_type != MemoryType::GPUShared && ci.memory_type != MemoryType::GPUSharedAsync))) {
            cl.store_in(ci.memory_type);
        }
        if (!ci.store_at_var.empty()) {
            apply_store_at_target(cl, cons, ci.store_at_var);
        }
        apply_compute_at_target(cl, cons, ci.compute_at_var);
        if (ci.hoist_storage) {
            const std::string anchor = !ci.store_at_var.empty() ? ci.store_at_var : ci.compute_at_var;
            const std::string hoist_v = resolve_legal_hoist_var(cons, anchor);
            if (!hoist_v.empty() && hoist_v != anchor) {
                apply_hoist_storage_target(cl, cons, hoist_v);
            }
        }
        const std::vector<Var> c_args = cl.args();
        if (target.has_gpu_feature()) {
            if (c_args.size() == 1) {
                const int b1 = (std::max)(2, ci.bx * (std::max)(1, ci.by));
                Var pxo("pg_cl_xo"), pxi("pg_cl_xi");
                cl.split(c_args[0], pxo, pxi, b1, TailStrategy::GuardWithIf)
                    .reorder(pxo, pxi)
                    .gpu_threads(pxi);
            } else if (c_args.size() >= 2) {
                const int bx = (std::max)(2, ci.bx);
                const int by = (std::max)(2, ci.by);
                Var pxo("pg_cl_xo"), pxi("pg_cl_xi"), pyo("pg_cl_yo"), pyi("pg_cl_yi");
                cl.split(c_args[0], pxo, pxi, bx, TailStrategy::GuardWithIf)
                    .split(c_args[1], pyo, pyi, by, TailStrategy::GuardWithIf);
                std::vector<VarOrRVar> order;
                for (size_t d = 2; d < c_args.size(); ++d) {
                    order.emplace_back(c_args[d]);
                }
                order.emplace_back(pxo);
                order.emplace_back(pyo);
                order.emplace_back(pxi);
                order.emplace_back(pyi);
                cl.reorder(order).gpu_threads(pxi).gpu_threads(pyi);
            }
        } else if (ci.vec_lanes >= 2 && !c_args.empty()) {
            Var pxo("pg_cl_xo"), pxi("pg_cl_xi");
            cl.split(c_args[0], pxo, pxi, ci.vec_lanes, TailStrategy::GuardWithIf)
                .vectorize(pxi);
        }
    }
}

// Applies uniform `.in(consumer)` edge staging (`GPUShared` vectorized cooperative loads on GPU,
// or L1 `Stack`/`Auto` buffer packing on CPU) with optional coprime row-stride padding.
void apply_func_shared_stage_in_directive(Func &f,
                                          const FuncScheduleSpec &spec,
                                          const std::map<std::string, Func> &name_to_func,
                                          const Target &target) {
    const SharedStageInSpec &si = spec.shared_stage_in;
    if (!si.enabled || si.consumer_func.empty() || si.compute_at_var.empty() ||
        si.consumer_func == spec.func_name || f.is_extern()) {
        return;
    }
    const bool is_gpu_mem = (si.memory_type == MemoryType::GPUShared ||
                             si.memory_type == MemoryType::GPUSharedAsync);
    if (is_gpu_mem && !target.has_gpu_feature()) {
        return;
    }
    if (!is_gpu_mem && target.has_gpu_feature()) {
        return;
    }
    auto cons_it = name_to_func.find(si.consumer_func);
    if (cons_it == name_to_func.end() || cons_it->second.is_extern()) {
        return;
    }
    const std::string &anchor_fn = si.compute_at_func.empty() ? si.consumer_func : si.compute_at_func;
    auto anchor_it = name_to_func.find(anchor_fn);
    if (anchor_it == name_to_func.end() || anchor_it->second.is_extern()) {
        return;
    }
    const Func &cons = cons_it->second;
    const Func &anchor = anchor_it->second;
    Func wrap = f.in(cons);
    if (si.memory_type != MemoryType::Auto) {
        wrap.store_in(si.memory_type);
    }
    apply_compute_at_target(wrap, anchor, si.compute_at_var);

    const std::vector<Var> w_args = wrap.args();
    if (!w_args.empty() && si.align_modulus > 0) {
        wrap.align_storage(w_args[0], si.align_modulus);
    }

    auto apply_reg_stage_in = [&](Func &shared_w) {
        if (!si.stage_loads_in_registers || si.reg_compute_at_var.empty()) {
            return;
        }
        Func reg_w = shared_w.in(cons);
        apply_compute_at_target(reg_w, cons, si.reg_compute_at_var);
        const std::vector<Var> rw_args = reg_w.args();
        const int rvec = (std::max)(1, si.reg_vec_lanes);
        if (!target.has_gpu_feature()) {
            reg_w.store_in(MemoryType::Stack);
            if (!rw_args.empty() && rvec >= 2) {
                Var rxo("pg_rin_xo"), rxi("pg_rin_xi");
                reg_w.split(rw_args[0], rxo, rxi, rvec, TailStrategy::RoundUp)
                    .vectorize(rxi);
            }
            return;
        }
        if (!rw_args.empty() && rvec >= 2) {
            const int ext0 = rvec * (std::max)(1, si.reg_unroll_x);
            reg_w.bound_extent(rw_args[0], ext0);
            Var rxo("pg_rin_xo"), rxi("pg_rin_xi");
            reg_w.split(rw_args[0], rxo, rxi, rvec, TailStrategy::RoundUp)
                .vectorize(rxi)
                .unroll(rxo);
        } else if (!rw_args.empty() && si.reg_unroll_x >= 2) {
            reg_w.bound_extent(rw_args[0], si.reg_unroll_x);
            Var rxo("pg_rin_xo"), rxi("pg_rin_xi");
            reg_w.split(rw_args[0], rxo, rxi, si.reg_unroll_x, TailStrategy::GuardWithIf)
                .unroll(rxi);
        }
        if (rw_args.size() >= 2 && si.reg_unroll_y >= 2) {
            reg_w.bound_extent(rw_args[1], si.reg_unroll_y);
            Var ryo("pg_rin_yo"), ryi("pg_rin_yi");
            reg_w.split(rw_args[1], ryo, ryi, si.reg_unroll_y, TailStrategy::GuardWithIf)
                .unroll(ryi);
        }
    };

    if (!target.has_gpu_feature()) {
        if (si.memory_type != MemoryType::Stack && si.memory_type != MemoryType::Register) {
            const std::string hoist_v = resolve_legal_hoist_var(anchor, si.compute_at_var);
            if (!hoist_v.empty() && hoist_v != si.compute_at_var) {
                apply_hoist_storage_target(wrap, anchor, hoist_v);
            }
        }
        if (si.vec_lanes >= 2 && !w_args.empty()) {
            Var pxo("pg_in_xo"), pxi("pg_in_xi");
            wrap.split(w_args[0], pxo, pxi, si.vec_lanes, TailStrategy::GuardWithIf)
                .vectorize(pxi);
        }
        apply_reg_stage_in(wrap);
        return;
    }

    const int vec_w = (std::max)(1, si.vec_lanes);
    if (w_args.size() == 1) {
        // Keep `thread_id_x <= si.bx` so a 1D `.in()` wrapper inside a 2D `(bx, by)` threadblock
        // never inflates `(max_tid_x * max_tid_y)` above hardware CTA thread limits.
        const int b1 = (std::max)(2, si.bx);
        if (vec_w >= 2) {
            Var pxo("pg_in_xo"), pvec("pg_in_xvec"), pxi("pg_in_xi"), pv("pg_in_xv");
            wrap.split(w_args[0], pxo, pvec, b1 * vec_w, TailStrategy::GuardWithIf)
                .split(pvec, pxi, pv, vec_w, TailStrategy::GuardWithIf)
                .reorder(pv, pxo, pxi)
                .vectorize(pv)
                .gpu_threads(pxi);
        } else {
            Var pxo("pg_in_xo"), pxi("pg_in_xi");
            wrap.split(w_args[0], pxo, pxi, b1, TailStrategy::GuardWithIf)
                .reorder(pxo, pxi)
                .gpu_threads(pxi);
        }
        apply_reg_stage_in(wrap);
        return;
    }
    if (w_args.size() >= 2) {
        const int bx = (std::max)(2, si.bx);
        const int by = (std::max)(1, si.by);
        Var pxo("pg_in_xo"), pxi("pg_in_xi"), pyo("pg_in_yo"), pyi("pg_in_yi");
        std::vector<VarOrRVar> order;
        if (vec_w >= 2) {
            Var pvec("pg_in_xvec"), pv("pg_in_xv");
            wrap.split(w_args[0], pxo, pvec, bx * vec_w, TailStrategy::GuardWithIf)
                .split(pvec, pxi, pv, vec_w, TailStrategy::GuardWithIf);
            if (by >= 2) {
                wrap.split(w_args[1], pyo, pyi, by, TailStrategy::GuardWithIf);
            }
            order.emplace_back(pv);
            for (size_t d = 2; d < w_args.size(); ++d) {
                order.emplace_back(w_args[d]);
            }
            order.emplace_back(pxo);
            order.emplace_back(by >= 2 ? pyo : w_args[1]);
            order.emplace_back(pxi);
            if (by >= 2) {
                order.emplace_back(pyi);
            }
            wrap.reorder(order)
                .vectorize(pv)
                .gpu_threads(pxi);
            if (by >= 2) {
                wrap.gpu_threads(pyi);
            }
        } else {
            wrap.split(w_args[0], pxo, pxi, bx, TailStrategy::GuardWithIf);
            if (by >= 2) {
                wrap.split(w_args[1], pyo, pyi, by, TailStrategy::GuardWithIf);
            }
            for (size_t d = 2; d < w_args.size(); ++d) {
                order.emplace_back(w_args[d]);
            }
            order.emplace_back(pxo);
            order.emplace_back(by >= 2 ? pyo : w_args[1]);
            order.emplace_back(pxi);
            if (by >= 2) {
                order.emplace_back(pyi);
            }
            wrap.reorder(order)
                .gpu_threads(pxi);
            if (by >= 2) {
                wrap.gpu_threads(pyi);
            }
        }
        if (!si.compute_with_peer_func.empty() && si.compute_with_peer_func != spec.func_name) {
            auto peer_it = name_to_func.find(si.compute_with_peer_func);
            if (peer_it != name_to_func.end() && !peer_it->second.is_extern()) {
                Func peer_fn = peer_it->second;
                Func peer_wrap = peer_fn.in(cons);
                wrap.compute_with(peer_wrap, pxi);
            }
        }
    }
    apply_reg_stage_in(wrap);
}

// Applies Pass 2 placement (`compute_inline`, `compute_root`, `compute_at`, `store_at`, `hoist_storage`).
void apply_func_placement_directives(Func &f,
                                     const FuncScheduleSpec &spec,
                                     bool is_output,
                                     const std::map<std::string, Func> &name_to_func,
                                     const Target &target) {
    if (is_output) {
        f.compute_root();
        return;
    }

    switch (spec.placement) {
    case PlacementKind::ComputeInline:
        if (f.function().is_pure() && f.function().can_be_inlined()) {
            f.compute_inline();
        }
        break;

    case PlacementKind::ComputeRoot:
        f.compute_root();
        break;

    case PlacementKind::ComputeAt: {
        auto cons_it = name_to_func.find(spec.compute_at_func);
        if (cons_it == name_to_func.end() || spec.compute_at_var.empty()) {
            f.compute_root();
            break;
        }
        const Func &cons = cons_it->second;
        apply_compute_at_target(f, cons, spec.compute_at_var);
        if (spec.hoist_storage && !f.is_extern()) {
            const std::string hoist_var = resolve_legal_hoist_var(cons, spec.compute_at_var);
            if (!hoist_var.empty() && hoist_var != spec.compute_at_var) {
                apply_hoist_storage_target(f, cons, hoist_var);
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
            break;
        }
        const Func &comp_cons = comp_it->second;
        const bool has_distinct_store = (store_it != name_to_func.end() && !spec.store_at_var.empty());
        if (has_distinct_store) {
            apply_store_at_target(f, store_it->second, spec.store_at_var);
        }
        apply_compute_at_target(f, comp_cons, spec.compute_at_var);
        if (spec.hoist_storage && !f.is_extern() && spec.store_at_var != "__root") {
            const Func &anchor_cons = has_distinct_store ? store_it->second : comp_cons;
            const std::string &anchor_var = has_distinct_store ? spec.store_at_var : spec.compute_at_var;
            const std::string hoist_var = resolve_legal_hoist_var(anchor_cons, anchor_var);
            if (!hoist_var.empty() && hoist_var != anchor_var) {
                apply_hoist_storage_target(f, anchor_cons, hoist_var);
            }
        } else if (spec.async_producer && !spec.hoist_storage && !target.has_gpu_feature() &&
                   has_distinct_store && spec.fold_storage.has_value() && !f.is_extern()) {
            f.async();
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

// Lifts storage ordering, alignment, folding, memory type, `gpu_max_registers`, and `compute_with` into `spec`.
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
        spec.gpu_max_registers = fs.gpu_max_registers();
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
    int unroll_prod = 1;

    for (const Dim &d : ss.dims()) {
        if (d.var == Var::outermost().name()) {
            continue;
        }
        const std::string short_v = short_dim_name(d.var);
        st.reorder_vars.push_back(short_v);
        if (!d.is_rvar()) {
            ++pure_dim_cnt;
            if (d.partition_policy == Partition::Never) {
                ++never_part_cnt;
            }
        }
        const LoopAnnotation ann = map_for_type_to_annotation(d.for_type);
        if (ann != LoopAnnotation::Serial) {
            st.bindings.push_back(LoopBinding{short_v, ann, d.is_rvar()});
            if (ann == LoopAnnotation::Unroll && !d.is_rvar()) {
                if (auto fit = inner_split_factors.find(short_v); fit != inner_split_factors.end()) {
                    unroll_prod = std::min(64, unroll_prod * std::max(1, fit->second));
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
        if (pure_dim_cnt > 0 && never_part_cnt == pure_dim_cnt) {
            spec.never_partition_all = true;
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

uint64_t ScheduleTree::structural_hash() const {
    Fnv1a64 h;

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

    h.mix_u64(static_cast<uint64_t>(order.size()));
    for (size_t idx : order) {
        const FuncScheduleSpec &f = funcs[idx];
        h.mix_i32(f.func_index);
        h.mix_str(f.func_name);
        h.mix_i32(static_cast<int32_t>(f.placement));
        h.mix_str(f.compute_at_func);
        h.mix_str(f.compute_at_var);
        h.mix_str(f.store_at_func);
        h.mix_str(f.store_at_var);
        h.mix_bool(f.hoist_storage);
        h.mix_bool(f.async_producer);
        h.mix_bool(f.never_partition_all);
        h.mix_i32(f.gpu_max_registers);
        h.mix_i32(static_cast<int32_t>(f.memory_type));

        h.mix_u64(static_cast<uint64_t>(f.storage_order.size()));
        for (const auto &dim : f.storage_order) {
            h.mix_str(dim);
        }

        h.mix_str(f.align_dim_var);
        h.mix_i32(f.align_modulus);

        h.mix_u64(static_cast<uint64_t>(f.bound_extents.size()));
        for (const BoundExtentSpec &be : f.bound_extents) {
            h.mix_str(be.dim_var);
            h.mix_i32(be.extent);
        }

        h.mix_bool(f.fold_storage.has_value());
        if (f.fold_storage.has_value()) {
            h.mix_str(f.fold_storage->dim_var);
            h.mix_i32(f.fold_storage->factor);
            h.mix_bool(f.fold_storage->fold_forward);
        }

        h.mix_bool(f.shared_stage_in.enabled);
        if (f.shared_stage_in.enabled) {
            h.mix_str(f.shared_stage_in.consumer_func);
            h.mix_str(f.shared_stage_in.compute_at_func);
            h.mix_str(f.shared_stage_in.compute_at_var);
            h.mix_str(f.shared_stage_in.compute_with_peer_func);
            h.mix_i32(static_cast<int32_t>(f.shared_stage_in.memory_type));
            h.mix_i32(f.shared_stage_in.bx);
            h.mix_i32(f.shared_stage_in.by);
            h.mix_i32(f.shared_stage_in.vec_lanes);
            h.mix_i32(f.shared_stage_in.align_modulus);
            h.mix_bool(f.shared_stage_in.stage_loads_in_registers);
            if (f.shared_stage_in.stage_loads_in_registers) {
                h.mix_str(f.shared_stage_in.reg_compute_at_var);
                h.mix_i32(f.shared_stage_in.reg_vec_lanes);
                h.mix_i32(f.shared_stage_in.reg_unroll_x);
                h.mix_i32(f.shared_stage_in.reg_unroll_y);
            }
        }

        h.mix_u64(static_cast<uint64_t>(f.clone_in_specs.size()));
        for (const CloneInSpec &ci : f.clone_in_specs) {
            h.mix_str(ci.consumer_func);
            h.mix_str(ci.anchor_func);
            h.mix_str(ci.compute_at_var);
            h.mix_str(ci.store_at_var);
            h.mix_bool(ci.hoist_storage);
            h.mix_i32(static_cast<int32_t>(ci.memory_type));
            h.mix_i32(ci.vec_lanes);
            h.mix_i32(ci.bx);
            h.mix_i32(ci.by);
        }

        h.mix_u64(static_cast<uint64_t>(f.virtual_nodes.size()));
        for (const VirtualStageSpec &vn : f.virtual_nodes) {
            h.mix_i32(static_cast<int32_t>(vn.kind));
            h.mix_u64(static_cast<uint64_t>(vn.consumer_funcs.size()));
            for (const std::string &cn : vn.consumer_funcs) {
                h.mix_str(cn);
            }
            h.mix_str(vn.anchor_func);
            h.mix_str(vn.compute_at_var);
            h.mix_str(vn.store_at_var);
            h.mix_i32(static_cast<int32_t>(vn.memory_type));
            h.mix_bool(vn.hoist_storage);
            h.mix_i32(vn.stage_index);
            h.mix_i32(vn.bx);
            h.mix_i32(vn.by);
            h.mix_i32(vn.vec_lanes);
            h.mix_i32(vn.unroll_outer);
            h.mix_i32(vn.align_modulus);
            h.mix_bool(vn.stage_loads_in_registers);
            if (vn.stage_loads_in_registers) {
                h.mix_str(vn.reg_compute_at_var);
                h.mix_i32(vn.reg_vec_lanes);
            }
        }

        h.mix_u64(static_cast<uint64_t>(f.specializations.size()));
        for (const DimSpecializationSpec &ds : f.specializations) {
            h.mix_i32(ds.dim_index);
            h.mix_u64(static_cast<uint64_t>(ds.min_val));
            h.mix_u64(static_cast<uint64_t>(ds.extent_val));
            h.mix_i32(ds.modulus_val);
        }

        h.mix_u64(static_cast<uint64_t>(f.param_guards.size()));
        for (const ParamGuardSpec &pg : f.param_guards) {
            h.mix_i32(static_cast<int32_t>(pg.kind));
            h.mix_str(pg.param_name);
            h.mix_i32(pg.dim_index);
            h.mix_u64(static_cast<uint64_t>(pg.min_val));
            h.mix_u64(static_cast<uint64_t>(pg.value));
        }

        h.mix_str(f.compute_with_func);
        h.mix_str(f.compute_with_var);
        h.mix_i32(static_cast<int32_t>(f.compute_with_align));

        h.mix_u64(static_cast<uint64_t>(f.stages.size()));
        for (const auto &st : f.stages) {
            h.mix_i32(st.stage_index);

            h.mix_u64(static_cast<uint64_t>(st.splits.size()));
            for (const auto &sp : st.splits) {
                h.mix_str(sp.old_var);
                h.mix_str(sp.outer_var);
                h.mix_str(sp.inner_var);
                h.mix_i32(sp.factor);
                h.mix_i32(static_cast<int32_t>(sp.tail));
                h.mix_bool(sp.is_rvar);
            }

            h.mix_u64(static_cast<uint64_t>(st.reorder_vars.size()));
            for (const auto &rv : st.reorder_vars) {
                h.mix_str(rv);
            }

            h.mix_u64(static_cast<uint64_t>(st.fuses.size()));
            for (const auto &fu : st.fuses) {
                h.mix_str(fu.var1);
                h.mix_str(fu.var2);
                h.mix_str(fu.fused_var);
            }

            h.mix_u64(static_cast<uint64_t>(st.bindings.size()));
            for (const auto &b : st.bindings) {
                h.mix_str(b.var);
                h.mix_i32(static_cast<int32_t>(b.annotation));
                h.mix_bool(b.is_rvar);
            }

            h.mix_u64(static_cast<uint64_t>(st.prefetches.size()));
            for (const auto &pf : st.prefetches) {
                h.mix_str(pf.target_func);
                h.mix_str(pf.at_var);
                h.mix_str(pf.from_var);
                h.mix_i32(pf.offset);
            }

            h.mix_bool(st.use_atomic);
            h.mix_bool(st.allow_race_conditions);

            h.mix_bool(st.rfactor.enabled);
            if (st.rfactor.enabled) {
                h.mix_str(st.rfactor.rvar_name);
                h.mix_str(st.rfactor.outer_rvar_name);
                h.mix_str(st.rfactor.inner_rvar_name);
                h.mix_str(st.rfactor.helper_var_name);
                h.mix_i32(st.rfactor.factor);
                h.mix_bool(st.rfactor.vectorize_intermediate);
            }
        }
    }

    return h.state;
}

void ScheduleTree::apply_to_pipeline(Pipeline &pipeline, const Target &target) const {
    if (funcs.empty() || !pipeline.defined()) {
        return;
    }

    std::set<std::string> output_names;
    for (const Func &out_f : pipeline.outputs()) {
        output_names.insert(out_f.name());
    }

    // Fetch all Func handles up front before any rfactor() call alters topological function indices.
    std::vector<Func> idx_to_func;
    idx_to_func.reserve(funcs.size());
    std::map<std::string, Func> name_to_func;
    std::map<std::string, PlacementKind> name_to_placement;
    for (const auto &spec : funcs) {
        Func fh = pipeline.get_func(static_cast<size_t>(spec.func_index));
        idx_to_func.push_back(fh);
        const bool is_out = output_names.count(fh.name()) > 0;
        const PlacementKind eff_place = is_out ? PlacementKind::ComputeRoot : spec.placement;
        if (!spec.func_name.empty()) {
            name_to_func.emplace(spec.func_name, fh);
            name_to_placement.emplace(spec.func_name, eff_place);
        }
        name_to_func.emplace(fh.name(), fh);
        name_to_placement.emplace(fh.name(), eff_place);
    }

    std::vector<size_t> rev_order(funcs.size());
    for (size_t i = 0; i < funcs.size(); ++i) {
        rev_order[i] = i;
    }
    std::stable_sort(rev_order.begin(), rev_order.end(), [&](size_t a, size_t b) {
        return funcs[a].func_index > funcs[b].func_index;
    });

    // Pass 0: Create clean unsplit `clone_in` handles before Pass 1 mutates producer stage schedules.
    auto clone_handles = create_func_clone_in_handles(funcs, idx_to_func, name_to_func);
    auto virtual_clone_handles = create_virtual_clone_handles(funcs, idx_to_func, name_to_func);
    std::vector<std::map<int, Func>> rfactor_handles(funcs.size());

    // Pass 1: Storage layout, rfactor, loop reshaping, and bindings on non-inlined Funcs.
    for (size_t idx : rev_order) {
        const FuncScheduleSpec &spec = funcs[idx];
        Func &f = idx_to_func[idx];
        const bool is_output = output_names.count(f.name()) > 0;
        if (spec.placement == PlacementKind::ComputeInline && !is_output) {
            continue;
        }

        apply_func_storage_directives(f, spec, is_output, target);
        if (f.function().has_extern_definition()) {
            continue;
        }

        for (const auto &st : spec.stages) {
            if (st.stage_index < 0 ||
                (st.stage_index == 0 && !f.function().has_pure_definition()) ||
                (st.stage_index >= 1 && st.stage_index - 1 >= f.num_update_definitions())) {
                continue;
            }
            Stage stage = (st.stage_index == 0) ? Stage(f) : f.update(st.stage_index - 1);
            apply_stage_rfactor_directive(f, stage, spec, st, is_output, target, rfactor_handles[idx]);
            apply_stage_reshaping_and_bindings(stage, spec, st, name_to_func, name_to_placement, target);
        }

        bool any_stage_touched = f.function().has_pure_definition() &&
                                 f.function().definition().schedule().touched();
        for (int u = 0; u < f.num_update_definitions(); ++u) {
            any_stage_touched = any_stage_touched || f.function().update(u).schedule().touched();
        }
        if (any_stage_touched) {
            for (int u = 0; u < f.num_update_definitions(); ++u) {
                if (!f.function().update(u).schedule().touched()) {
                    f.update(u).unscheduled();
                }
            }
        }
        apply_synthesized_guards_to_func(pipeline, f, spec, is_output);
    }

    // Pass 2: Placement and sibling `compute_with` in reverse topological order.
    for (size_t idx : rev_order) {
        Func &f = idx_to_func[idx];
        apply_func_placement_directives(f, funcs[idx], output_names.count(f.name()) > 0, name_to_func, target);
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
        const VarOrRVar cw_var = make_stage_var_or_rvar(Stage(f), spec.compute_with_var, false);
        Stage(f).compute_with(Stage(peer_it->second), cw_var, spec.compute_with_align);
    }

    for (size_t idx : rev_order) {
        apply_func_clone_in_directives(clone_handles[idx], name_to_func, target);
    }

    for (size_t idx : rev_order) {
        apply_func_shared_stage_in_directive(idx_to_func[idx], funcs[idx], name_to_func, target);
    }

    for (size_t idx : rev_order) {
        apply_virtual_stage_nodes_to_pipeline(
            idx_to_func[idx], funcs[idx], virtual_clone_handles[idx],
            rfactor_handles[idx], name_to_func, target);
    }
}

std::string ScheduleTree::to_json() const {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << "{\n"
        << "  \"format\": \"halide_pgas_schedule_tree\",\n"
        << "  \"version\": 1,\n"
        << "  \"funcs\": [";
    for (size_t i = 0; i < funcs.size(); ++i) {
        oss << (i == 0 ? "\n" : ",\n");
        write_func_schedule_json(oss, funcs[i]);
    }
    oss << (funcs.empty() ? "]\n" : "\n  ]\n")
        << "}\n";
    return oss.str();
}

ScheduleTree ScheduleTree::parse_json(const std::string &json_text) {
    JsonParser parser(json_text, kScheduleJsonLabel);
    JsonValue root_val = parser.parse_root_object();
    const auto &root = root_val.object_val;

    std::string fmt;
    if (json_read_optional_string(root, "format", &fmt) && !fmt.empty()) {
        user_assert(fmt == "halide_pgas_schedule_tree")
            << "ProfileGuided: unsupported ScheduleTree JSON format '" << fmt << "'\n";
    }
    int ver = 1;
    if (json_read_int(root, "", "version", 1, &ver, kScheduleJsonLabel)) {
        user_assert(ver == 1)
            << "ProfileGuided: unsupported ScheduleTree JSON version " << ver << "\n";
    }

    ScheduleTree tree;
    if (const auto *farr = json_find_array(root, "funcs")) {
        tree.funcs.reserve(farr->size());
        for (const JsonValue &fv : *farr) {
            user_assert(fv.type == JsonType::Object)
                << "ProfileGuided: " << kScheduleJsonLabel << " funcs item must be an object\n";
            tree.funcs.push_back(parse_func_schedule_json(fv.object_val));
        }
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

std::string ScheduleTree::serialize_text() const {
    return to_json();
}

ScheduleTree ScheduleTree::deserialize_text(const std::string &text) {
    return parse_json(text);
}

ScheduleTree ScheduleTree::lift_from_pipeline(const Pipeline &pipeline,
                                              const DAGInfo &dag,
                                              int *num_touched_funcs_out,
                                              int *num_nontrivial_funcs_out) {
    (void)pipeline;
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

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
