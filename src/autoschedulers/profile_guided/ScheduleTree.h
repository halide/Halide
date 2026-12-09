#ifndef HALIDE_PROFILE_GUIDED_SCHEDULE_TREE_H
#define HALIDE_PROFILE_GUIDED_SCHEDULE_TREE_H

#include "HalidePlugin.h"

#include <cstdint>
#include <optional>
#include <string>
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
    std::string sme_streaming_var;  // Loop var marked `.sme_streaming(...)` on ARM SME2 targets
    bool use_atomic = false;
    bool allow_race_conditions = false;
    RFactorSpec rfactor;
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

enum class VirtualNodeKind {
    WrapEdge = 0,         // `f.in(consumers)` or `f.in()` staged in GPUShared/GPUSharedAsync/Stack
    SelfWrapRoot = 1,     // `w = f.in(); w.compute_root(); f.store_in(mem).compute_at(w, outer_var)`
    SplitCone = 2,        // `f.clone_in(consumers)` scheduled independently per consumer cone
    FactorReduction = 3,  // First-class schedule override for `f.update(stage_index - 1).rfactor(...)`
};

struct VirtualStageSpec {
    VirtualNodeKind kind = VirtualNodeKind::WrapEdge;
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
    int gpu_max_registers = 0;
    MemoryType memory_type = MemoryType::Auto;
    std::vector<std::string> storage_order;
    std::string align_dim_var;
    int align_modulus = 0;
    std::vector<BoundExtentSpec> bound_extents;
    std::optional<StorageFoldSpec> fold_storage;
    std::vector<VirtualStageSpec> virtual_nodes;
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

    // Plain-language explanation of this Func's directives (`ScheduleExplainer`), emitted as a
    // comment above them; not part of structural_hash.
    std::string reason;
};

struct ScheduleTree {
    std::vector<FuncScheduleSpec> funcs;

    uint64_t structural_hash() const;
    void apply_to_pipeline(Pipeline &pipeline, const Target &target) const;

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

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SCHEDULE_TREE_H
