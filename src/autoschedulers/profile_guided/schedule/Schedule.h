#ifndef HALIDE_PROFILE_GUIDED_SCHEDULE_SCHEDULE_H
#define HALIDE_PROFILE_GUIDED_SCHEDULE_SCHEDULE_H

#include "Config.h"
#include "HalidePlugin.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct FuncGraphInfo;

// The JSON format and `ScheduleTree::structural_hash` are driven by one `visit_fields` list per
// struct in ScheduleTree.cpp; a new field must be added there to be serialized and hashed.

// Per-Func lock bitmask for Partial Anchor, Recursive Refinement, & Hardware Retargeting modes.
namespace ScheduleLock {
constexpr uint32_t None = 0u;
constexpr uint32_t Placement = 1u << 0;     // Preserve placement, compute_at, store_at
constexpr uint32_t Storage = 1u << 1;       // Preserve memory_type, storage_order, align, fold
constexpr uint32_t Stages = 1u << 2;        // Preserve stage splits, fuses, reorders, bindings
constexpr uint32_t SplitFactors = 1u << 3;  // Preserve exact integer split factors
constexpr uint32_t All = Placement | Storage | Stages | SplitFactors;
}  // namespace ScheduleLock

enum class PlacementKind {
    ComputeInline = 0,
    ComputeRoot = 1,
    ComputeAt = 2,
    StoreAtComputeAt = 3,
};

enum class LoopAnnotation {
    Serial = 0,
    Vectorize = 1,
    Parallel = 2,
    Unroll = 3,
    GPUBlock = 4,
    GPUThread = 5,
    GPULane = 6,
};

enum class TargetDirectiveKind : uint8_t {
    SMEStreaming = 0,      // `.sme_streaming(var)` on ARM SME2 targets
    CUDAMaxRegisters = 1,  // `.gpu_max_registers(DeviceAPI::CUDA, int_value)`
    StoreInTile = 2,       // `.store_in(MemoryType::Tile)` cooperative matrix / AMX tile
    VNNISplitStorage = 3,  // `.split_storage(var, sko, ski, int_value).reorder_storage(ski, dim0, sko)`
};

struct TargetDirective {
    TargetDirectiveKind kind = TargetDirectiveKind::SMEStreaming;
    std::string var_name;
    int int_value = 0;
};

// The last `kind` directive in `ds`, or nullptr.
const TargetDirective *find_target_directive(const std::vector<TargetDirective> &ds,
                                             TargetDirectiveKind kind);

// Appends `d` to `ds`. A stage streams over at most one var and a Func has at most one register
// cap, so `SMEStreaming` and `CUDAMaxRegisters` replace any earlier directive of the same kind.
void add_target_directive(std::vector<TargetDirective> &ds, const TargetDirective &d);

struct SplitDirective {
    std::string old_var;
    std::string outer_var;
    std::string inner_var;
    int factor = 1;
    TailStrategy tail = TailStrategy::Auto;
    bool is_rvar = false;
};

struct FuseDirective {
    std::string var1;
    std::string var2;
    std::string fused_var;
};

struct RFactorSpec {
    bool enabled = false;
    std::string rvar_name;
    std::string outer_rvar_name;
    std::string inner_rvar_name;
    std::string helper_var_name = "rf_u";
    int factor = 4;
    bool vectorize_intermediate = true;
};

struct LoopBinding {
    std::string var;
    LoopAnnotation annotation = LoopAnnotation::Serial;
    bool is_rvar = false;
};

struct PrefetchSpec {
    std::string target_func;
    std::string at_var;
    std::string from_var;
    int offset = 1;
};

struct StageScheduleSpec {
    int stage_index = 0;  // 0 = pure stage, >= 1 = update(stage_index - 1)
    std::vector<SplitDirective> splits;
    std::vector<std::string> reorder_vars;  // Innermost to outermost
    std::vector<FuseDirective> fuses;
    std::vector<LoopBinding> bindings;
    std::vector<PrefetchSpec> prefetches;
    std::vector<TargetDirective> target_directives;
    bool use_atomic = false;
    bool allow_race_conditions = false;
    RFactorSpec rfactor;

    // Loop var marked `.sme_streaming(...)` on ARM SME2 targets; empty when not streaming.
    std::string sme_streaming_var() const {
        const TargetDirective *d = find_target_directive(target_directives, TargetDirectiveKind::SMEStreaming);
        return d ? d->var_name : std::string{};
    }
};

struct StorageFoldSpec {
    std::string dim_var;
    int factor = 0;
    bool fold_forward = true;
};

struct BoundExtentSpec {
    std::string dim_var;
    int extent = 0;
};

struct DimSpecializationSpec {
    int dim_index = 0;
    int64_t min_val = 0;
    int64_t extent_val = 1;
    int modulus_val = 0;  // >= 2 specializes `(dim.extent() / M) * M == dim.extent()`
};

enum class ParamGuardKind {
    ScalarEq = 0,        // `param == value`
    BufferDimEq = 1,     // `buf.dim(dim_index).min() == min_val && buf.dim(dim_index).extent() == extent_val`
    BufferStrideEq = 2,  // `buf.dim(dim_index).stride() == stride_val`
    BufferModulus = 3,   // `buf.dim(dim_index).extent() >= mod && (ext / mod) * mod == ext`
};

struct ParamGuardSpec {
    ParamGuardKind kind = ParamGuardKind::ScalarEq;
    std::string param_name;
    int dim_index = 0;
    int64_t min_val = 0;
    int64_t value = 1;  // scalar value, extent, stride, or modulus
};

enum class StagingKind {
    WrapEdge = 0,         // `f.in(consumers)` or `f.in()` staged in GPUShared/GPUSharedAsync/Stack
    SelfWrapRoot = 1,     // `w = f.in(); w.compute_root(); f.store_in(mem).compute_at(w, outer_var)`
    SplitCone = 2,        // `f.clone_in(consumers)` scheduled independently per consumer cone
    FactorReduction = 3,  // First-class schedule override for `f.update(stage_index - 1).rfactor(...)`
};

struct StagingSpec {
    StagingKind kind = StagingKind::WrapEdge;
    std::vector<std::string> consumer_funcs;
    std::string anchor_func;
    std::string compute_at_var;
    std::string store_at_var;
    std::string compute_with_peer_func;
    MemoryType memory_type = MemoryType::Auto;
    bool hoist_storage = false;
    int stage_index = 0;
    int bx = 16;
    int by = 16;
    int vec_lanes = 1;
    int unroll_outer = 1;
    int align_modulus = 0;
    uint64_t est_bytes = 0;
    bool stage_loads_in_registers = false;
    std::string reg_compute_at_var;
    int reg_vec_lanes = 1;
    int reg_unroll_x = 1;
    int reg_unroll_y = 1;
    // `SelfWrapRoot` GPU multi-D scatter wrapper parameters (`scatter_dim >= 2` activates scatter
    // thread splitting along that pure dim with `scatter_x_tile` threads along dim 0).
    int scatter_dim = -1;
    int scatter_x_tile = 1;
    std::vector<BoundExtentSpec> bound_extents;

    std::string effective_anchor_func() const {
        if (!anchor_func.empty()) {
            return anchor_func;
        }
        return !consumer_funcs.empty() ? consumer_funcs[0] : std::string{};
    }
};

struct FuncScheduleSpec {
    int func_index = 0;  // Index for Pipeline::get_func(func_index)
    std::string func_name;
    PlacementKind placement = PlacementKind::ComputeRoot;

    std::string compute_at_func;
    std::string compute_at_var;
    std::string store_at_func;
    std::string store_at_var;

    bool hoist_storage = false;
    bool async_producer = false;
    bool never_partition_all = false;
    MemoryType memory_type = MemoryType::Auto;
    std::vector<std::string> storage_order;
    std::string align_dim_var;
    int align_modulus = 0;
    std::vector<BoundExtentSpec> bound_extents;
    std::optional<StorageFoldSpec> fold_storage;
    std::vector<StagingSpec> stagings;
    std::vector<DimSpecializationSpec> specializations;
    std::vector<ParamGuardSpec> param_guards;
    std::vector<TargetDirective> target_directives;

    std::string compute_with_func;
    std::string compute_with_var;
    LoopAlignStrategy compute_with_align = LoopAlignStrategy::Auto;

    std::vector<StageScheduleSpec> stages;

    // Analytical footprint & N-D tile annotations
    int tile_x = 1;
    int tile_y = 1;
    std::vector<int> tile_extents;
    int unroll_factor = 1;
    uint64_t est_l1_bytes = 0;
    uint64_t est_l2_bytes = 0;
    // Active TLB pages per tile, set by the Pruner; diagnostic only (written to JSON, never read
    // back by the search).
    uint64_t est_tlb_pages = 0;
    double est_roofline_ns = 0.0;

    // Partial / recursive schedule lock bitmask (`ScheduleLock::*`; neither serialized nor hashed).
    uint32_t lock_mask = ScheduleLock::None;
    bool has_lock(uint32_t mask) const {
        return (lock_mask & mask) == mask;
    }

    // Clears the `compute_at` / `store_at` host Func and loop names.
    void clear_anchors() {
        compute_at_func.clear();
        compute_at_var.clear();
        store_at_func.clear();
        store_at_var.clear();
    }

    // CUDA registers-per-thread cap (`.gpu_max_registers`); 0 when uncapped.
    int max_registers() const {
        const TargetDirective *d = find_target_directive(target_directives, TargetDirectiveKind::CUDAMaxRegisters);
        return d ? (std::max)(0, d->int_value) : 0;
    }

    // Plain-language explanation of this Func's directives (`ScheduleExplainer`), emitted as a
    // comment above them; not part of structural_hash.
    std::string reason;

    // Provenance of tactics that shaped this Func (non-hashed JSON annotation). `domains_mask`
    // holds the `ScheduleLock` bits touched so later tactics supersede overlapping domains.
    struct TacticAttribution {
        std::string tactic_name;
        std::string rationale;
        uint32_t domains_mask = 0;
        double measured_before_ms = -1.0;
        double measured_after_ms = -1.0;
    };
    std::vector<TacticAttribution> tactic_attributions;
};

using TacticAttribution = FuncScheduleSpec::TacticAttribution;

// Records `attr` on `spec`, superseding any prior attribution whose `domains_mask` overlaps.
void record_tactic_attribution(FuncScheduleSpec &spec, TacticAttribution attr);

// A single Halide scheduling operation executed by `ScheduleTree::apply_to_pipeline`.
struct RecordedScheduleOp {
    std::string func_name;
    int stage_index = -1;  // -1 for Func-level ops, >= 0 for Stage ops
    std::string op;
    std::string detail;
};

// Live-Pipeline execution log recorded during `ScheduleTree::apply_to_pipeline`, passed to
// `emit_schedule_source` so emitted `.schedule.h` mirrors the exact resolved hoist loops, RVar
// classifications, and executed operations without re-guessing them.
struct ScheduleExecutionLog {
    std::vector<RecordedScheduleOp> ops;
    // Maps `(anchor_func_name, anchor_var)` -> exact legal hoist var resolved on the live Pipeline.
    std::map<std::pair<std::string, std::string>, std::string> resolved_hoist_vars;
    // Maps `(func_name, var_name)` -> whether `var_name` resolved as an `RVar` on the live Pipeline.
    std::map<std::pair<std::string, std::string>, bool> resolved_rvar_vars;

    void record(std::string func_name, int stage_index, std::string op, std::string detail = {}) {
        ops.push_back(RecordedScheduleOp{std::move(func_name), stage_index, std::move(op), std::move(detail)});
    }
};

struct ScheduleTree {
    std::vector<FuncScheduleSpec> funcs;

    uint64_t structural_hash() const;
    void apply_to_pipeline(Pipeline &pipeline,
                           const Target &target,
                           ScheduleExecutionLog *exec_log = nullptr) const;

    // Lifts any pre-existing Halide FuncSchedule and StageSchedule directives from `pipeline`
    // into a `ScheduleTree`, tagging user-touched functions with `ScheduleLock` bits.
    static ScheduleTree lift_from_pipeline(const FuncGraphInfo &dag,
                                           int *num_touched_funcs_out = nullptr,
                                           int *num_nontrivial_funcs_out = nullptr);

    std::string to_json() const;
    static ScheduleTree parse_json(const std::string &json_text);
    static ScheduleTree load_from_json_file(const std::string &path);
    void save_to_json_file(const std::string &path) const;

    const FuncScheduleSpec *find_func(const std::string &name) const;
    FuncScheduleSpec *find_func(const std::string &name);
};

// Stamps empirical `before_ms -> after_ms` measurements onto the matching `TacticAttribution`
// entries of all `mutated_funcs` (or `target_func` when `mutated_funcs` is empty).
void stamp_tactic_measurement(ScheduleTree &tree,
                              const std::string &tactic_name,
                              const std::set<std::string> &mutated_funcs,
                              const std::string &target_func,
                              double before_ms,
                              double after_ms);

// Extent the full pipeline computes for each pure dim of `spec`'s pure stage when the required
// extent is `required[d]`: `RoundUp` splits round it up to a multiple of their factor (nested
// splits compound), other tails compute exactly the required extent. Fusing outer loops does not
// change the computed region; a split of a fused loop is treated as exact.
std::vector<int64_t> round_up_computed_extents(const FuncScheduleSpec &spec,
                                               const std::vector<std::string> &pure_args,
                                               const std::vector<int64_t> &required);

// Rewrites compute-neutral `ShiftInwards` tails to `RoundUp` on Funcs whose over-compute cannot
// widen any pipeline input/output region. Apply only to trees about to be compiled (see definition).
void promote_round_up_tails(ScheduleTree &tree, const FuncGraphInfo &dag);

template<typename E>
struct EnumName {
    E value;
    const char *name;
};

// Canonical names come first; later entries for the same value are parse-only aliases.
inline constexpr EnumName<PlacementKind> kPlacementNames[] = {
    {PlacementKind::ComputeInline, "ComputeInline"},
    {PlacementKind::ComputeRoot, "ComputeRoot"},
    {PlacementKind::ComputeAt, "ComputeAt"},
    {PlacementKind::StoreAtComputeAt, "StoreAtComputeAt"},
};

inline constexpr EnumName<LoopAnnotation> kLoopAnnotationNames[] = {
    {LoopAnnotation::Serial, "Serial"},
    {LoopAnnotation::Vectorize, "Vectorize"},
    {LoopAnnotation::Parallel, "Parallel"},
    {LoopAnnotation::Unroll, "Unroll"},
    {LoopAnnotation::GPUBlock, "GPUBlock"},
    {LoopAnnotation::GPUThread, "GPUThread"},
    {LoopAnnotation::GPULane, "GPULane"},
};

inline constexpr EnumName<TargetDirectiveKind> kTargetDirectiveNames[] = {
    {TargetDirectiveKind::SMEStreaming, "SMEStreaming"},
    {TargetDirectiveKind::CUDAMaxRegisters, "CUDAMaxRegisters"},
    {TargetDirectiveKind::StoreInTile, "StoreInTile"},
    {TargetDirectiveKind::VNNISplitStorage, "VNNISplitStorage"},
};

inline constexpr EnumName<StagingKind> kStagingKindNames[] = {
    {StagingKind::WrapEdge, "WrapEdge"},
    {StagingKind::SelfWrapRoot, "SelfWrapRoot"},
    {StagingKind::SplitCone, "SplitCone"},
    {StagingKind::FactorReduction, "FactorReduction"},
};

inline constexpr EnumName<ParamGuardKind> kParamGuardKindNames[] = {
    {ParamGuardKind::ScalarEq, "ScalarEq"},
    {ParamGuardKind::BufferDimEq, "BufferDimEq"},
    {ParamGuardKind::BufferStrideEq, "BufferStrideEq"},
    {ParamGuardKind::BufferModulus, "BufferModulus"},
};

inline constexpr EnumName<TailStrategy> kTailStrategyNames[] = {
    {TailStrategy::RoundUp, "RoundUp"},
    {TailStrategy::GuardWithIf, "GuardWithIf"},
    {TailStrategy::PredicateLoads, "PredicateLoads"},
    {TailStrategy::PredicateStores, "PredicateStores"},
    {TailStrategy::ShiftInwards, "ShiftInwards"},
    {TailStrategy::ShiftInwardsAndBlend, "ShiftInwardsAndBlend"},
    {TailStrategy::RoundUpAndBlend, "RoundUpAndBlend"},
    {TailStrategy::Auto, "Auto"},
    {TailStrategy::GuardWithIf, "Predicate"},
};

inline constexpr EnumName<MemoryType> kMemoryTypeNames[] = {
    {MemoryType::Auto, "Auto"},
    {MemoryType::Heap, "Heap"},
    {MemoryType::Stack, "Stack"},
    {MemoryType::Register, "Register"},
    {MemoryType::GPUShared, "GPUShared"},
    {MemoryType::GPUTexture, "GPUTexture"},
    {MemoryType::LockedCache, "LockedCache"},
    {MemoryType::VTCM, "VTCM"},
    {MemoryType::Tile, "Tile"},
    {MemoryType::GPUSharedAsync, "GPUSharedAsync"},
    {MemoryType::Tile, "AMXTile"},
};

inline constexpr EnumName<LoopAlignStrategy> kLoopAlignNames[] = {
    {LoopAlignStrategy::AlignStart, "AlignStart"},
    {LoopAlignStrategy::AlignEnd, "AlignEnd"},
    {LoopAlignStrategy::NoAlign, "NoAlign"},
    {LoopAlignStrategy::Auto, "Auto"},
};

// Returns the canonical name of `value`, or `fallback` if `value` is not in `table`.
template<typename E, size_t N>
const char *enum_name(const EnumName<E> (&table)[N], E value, const char *fallback) {
    for (const EnumName<E> &e : table) {
        if (e.value == value) {
            return e.name;
        }
    }
    return fallback;
}

// Looks up `s` by name (including aliases) and, if `accept_index`, by the enum's integer value.
template<typename E, size_t N>
std::optional<E> parse_enum_name(const EnumName<E> (&table)[N], const std::string &s, bool accept_index) {
    for (const EnumName<E> &e : table) {
        if (s == e.name) {
            return e.value;
        }
    }
    if (accept_index) {
        for (const EnumName<E> &e : table) {
            if (s == std::to_string(static_cast<int>(e.value))) {
                return e.value;
            }
        }
    }
    return std::nullopt;
}

inline const char *placement_name(PlacementKind p) {
    return enum_name(kPlacementNames, p, "ComputeRoot");
}

inline const char *loop_annotation_name(LoopAnnotation a) {
    return enum_name(kLoopAnnotationNames, a, "Serial");
}

inline const char *target_directive_name(TargetDirectiveKind k) {
    return enum_name(kTargetDirectiveNames, k, "SMEStreaming");
}

inline const char *staging_kind_name(StagingKind k) {
    return enum_name(kStagingKindNames, k, "WrapEdge");
}

inline const char *param_guard_kind_name(ParamGuardKind k) {
    return enum_name(kParamGuardKindNames, k, "ScalarEq");
}

inline const char *tail_strategy_name(TailStrategy t) {
    return enum_name(kTailStrategyNames, t, "Auto");
}

inline const char *memory_type_name(MemoryType m) {
    return enum_name(kMemoryTypeNames, m, "Auto");
}

inline const char *loop_align_name(LoopAlignStrategy a) {
    return enum_name(kLoopAlignNames, a, "Auto");
}

// C++ spellings used in emitted `.schedule.h` source.
inline std::string memory_type_cpp(MemoryType m) {
    return std::string("MemoryType::") + memory_type_name(m);
}

inline std::string tail_strategy_cpp(TailStrategy t) {
    return std::string("TailStrategy::") + tail_strategy_name(t);
}

inline std::string loop_align_cpp(LoopAlignStrategy a) {
    return std::string("::Halide::LoopAlignStrategy::") + loop_align_name(a);
}

// Halide binds at most three GPU block and three GPU thread loops per stage; further
// `GPUBlock` / `GPUThread` bindings are dropped.
constexpr int kMaxGpuLoopDims = 3;

// An rfactor intermediate with between `kRFactorMinVectorSlices` and `kRFactorMaxWholeVectorSlices`
// partial results is vectorized across all of them; with more it is vectorized at the natural
// vector width, and with fewer it is not vectorized.
constexpr int64_t kRFactorMinVectorSlices = 2;
constexpr int64_t kRFactorMaxWholeVectorSlices = 16;

// Returns true if any stage in `tree` enables `allow_race_conditions`.
bool has_unsafe_race_directive(const ScheduleTree &tree);

// Exhaustive enum-to-ScheduleDirective mappings (compile-time checked with -Wswitch when
// new enum variants are added).
inline std::optional<ScheduleDirective> directive_for(LoopAnnotation a) {
    switch (a) {
    case LoopAnnotation::Serial:
        return std::nullopt;
    case LoopAnnotation::Vectorize:
        return ScheduleDirective::Vectorize;
    case LoopAnnotation::Parallel:
        return ScheduleDirective::Parallel;
    case LoopAnnotation::Unroll:
        return ScheduleDirective::Unroll;
    case LoopAnnotation::GPUBlock:
        return ScheduleDirective::GPUBlocks;
    case LoopAnnotation::GPUThread:
        return ScheduleDirective::GPUThreads;
    case LoopAnnotation::GPULane:
        return ScheduleDirective::GPULanes;
    }
    return std::nullopt;
}

inline ScheduleDirective directive_for(TargetDirectiveKind k) {
    switch (k) {
    case TargetDirectiveKind::SMEStreaming:
        return ScheduleDirective::SMEStreaming;
    case TargetDirectiveKind::CUDAMaxRegisters:
        return ScheduleDirective::GPUMaxRegisters;
    case TargetDirectiveKind::StoreInTile:
        return ScheduleDirective::StoreIn;
    case TargetDirectiveKind::VNNISplitStorage:
        return ScheduleDirective::SplitStorage;
    }
    return ScheduleDirective::SMEStreaming;
}

inline ScheduleDirective directive_for(StagingKind k) {
    switch (k) {
    case StagingKind::SplitCone:
        return ScheduleDirective::CloneIn;
    case StagingKind::FactorReduction:
        return ScheduleDirective::RFactor;
    case StagingKind::WrapEdge:
    case StagingKind::SelfWrapRoot:
        return ScheduleDirective::In;
    }
    return ScheduleDirective::In;
}

// Returns the loop name without its `func.sN.` qualifier (`"f.s0.x"` -> `"x"`).
std::string short_dim_name(const std::string &qualified_dim);

// True when `dim_var` is `name` or a qualified name ending in `".name"`.
bool dim_name_matches(const std::string &dim_var, const std::string &name);

// The first loop in `dims` whose name matches `var_name` (see `dim_name_matches`), or nullptr.
const Dim *find_dims_entry(const std::vector<Dim> &dims, const std::string &var_name);

// True when `var_name` is an RVar loop of any stage of `f`. The `__outermost` / `__root`
// sentinels are never RVars.
bool is_rvar_on_func(const Func &f, const std::string &var_name);

// `f.compute_at(anchor, var)`, `f.store_at(anchor, var)`, and `f.hoist_storage(anchor, var)`,
// resolving `var_name` to a Var or RVar of `anchor`. An empty name or `__outermost` means
// `Var::outermost()`; `__root` means `store_root()` / `hoist_storage_root()`.
void compute_at_target(Func &f, const Func &anchor, const std::string &var_name);
void store_at_target(Func &f, const Func &anchor, const std::string &var_name);
void hoist_storage_target(Func &f, const Func &anchor, const std::string &var_name);

// True for the anchor names that `resolve_legal_hoist_var` returns unchanged.
bool is_hoist_sentinel(const std::string &anchor_var);

// Given, per stage of the anchor Func, the loops from `anchor_var` outward up to and including
// the first parallel/vectorized/GPU loop, returns the outermost loop present in every chain, or
// `anchor_var` when there is none. Hoisting storage there never introduces a cross-thread race.
std::string select_legal_hoist_var(const std::vector<std::vector<std::string>> &chains,
                                   const std::string &anchor_var);

// `select_legal_hoist_var` over the current loop nests of `anchor`'s stages.
std::string resolve_legal_hoist_var(const Func &anchor, const std::string &anchor_var);

// RVar splits only support `GuardWithIf` (or `Auto`), and update stages cannot use `ShiftInwards`.
TailStrategy sanitize_tail_strategy(TailStrategy tail, bool is_rvar, int stage_index);

// Determines whether `st.reorder_vars` was authored against pre-fuse loop names
// (e.g. `reorder(xi, yi, xo, yo)` followed by `fuse(xo, yo, tile_xy)`) rather than post-fuse loop
// names (`fuse` first, then `reorder(xi, yi, tile_xy)`). `has_dim(name)` reports whether the stage
// currently has a loop called `name`.
template<typename HasDim>
bool should_reorder_before_fuse(const StageScheduleSpec &st, HasDim has_dim) {
    if (st.fuses.empty() || st.reorder_vars.size() < 2) {
        return false;
    }
    for (const auto &rv : st.reorder_vars) {
        if (rv != "__outermost" && !has_dim(rv)) {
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

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SCHEDULE_SCHEDULE_H
