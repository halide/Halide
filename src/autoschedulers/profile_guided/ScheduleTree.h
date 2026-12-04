#ifndef HALIDE_PGAS_SCHEDULE_TREE_H
#define HALIDE_PGAS_SCHEDULE_TREE_H

#include "HalidePlugin.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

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

struct StageScheduleSpec {
    int stage_index = 0;  // 0 = pure stage, >= 1 = update(stage_index - 1)
    std::vector<SplitDirective> splits;
    std::vector<std::string> reorder_vars;  // Innermost to outermost
    std::vector<FuseDirective> fuses;
    std::vector<LoopBinding> bindings;
    bool use_atomic = false;
    bool allow_race_conditions = false;
    RFactorSpec rfactor;
};

struct StorageFoldSpec {
    std::string dim_var;
    int factor = 0;
    bool fold_forward = true;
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
    bool never_partition_all = false;
    MemoryType memory_type = MemoryType::Auto;
    std::vector<std::string> storage_order;
    std::string align_dim_var;
    int align_modulus = 0;
    std::optional<StorageFoldSpec> fold_storage;

    std::string compute_with_func;
    std::string compute_with_var;
    LoopAlignStrategy compute_with_align = LoopAlignStrategy::Auto;

    std::vector<StageScheduleSpec> stages;

    // Analytical footprint & Roofline annotations
    int tile_x = 1;
    int tile_y = 1;
    int unroll_factor = 1;
    uint64_t est_l1_bytes = 0;
    uint64_t est_l2_bytes = 0;
    uint64_t est_tlb_pages = 0;
    double est_roofline_ns = 0.0;
};

struct ScheduleTree {
    std::vector<FuncScheduleSpec> funcs;

    uint64_t structural_hash() const;
    void apply_to_pipeline(Pipeline &pipeline, const Target &target) const;

    std::string serialize_text() const;
    static ScheduleTree deserialize_text(const std::string &text);

    const FuncScheduleSpec *find_func(const std::string &name) const;
    FuncScheduleSpec *find_func(const std::string &name);
};

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PGAS_SCHEDULE_TREE_H
