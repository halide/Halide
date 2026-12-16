#ifndef HALIDE_PROFILE_GUIDED_PROPOSALS_PROPOSALS_H
#define HALIDE_PROFILE_GUIDED_PROPOSALS_PROPOSALS_H

// Unified `Estimate -> Propose -> Synthesize -> Constrain` tactic pipeline.
//
// Tactics inspect a read-only `ScheduleEstimate` and emit plain-data `Proposal` records without
// cloning `ScheduleTree`, using `std::function`, or duplicating legality/provenance boilerplate.
// The shared pipeline materializes each surviving proposal through Level-A `synthesis/Rewrites`
// primitives (`Synthesize`), records provenance + locks uniformly, and enforces legality +
// deduplication + ranking (`Constrain`).

#include "synthesis/Synthesis.h"
#include "tactics/Tactics.h"

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

enum class ProposalKind : uint8_t {
    PrebuiltTree = 0,     // Coupled multi-Func transform stored in `prebuilt`
    Inline = 1,           // `place_inline(target_func_idx)`
    ComputeAt = 2,        // `place_compute_at(target_func_idx, host_func, compute_var, ...)`
    SlidingWindow = 3,    // `place_sliding_window(target_func_idx, host_func, store_var, compute_var, fold_dim, factor)`
    StorageLayout = 4,    // `set_storage_layout(target_func_idx, storage_order, align_dim, align_modulus, ...)`
    StageLoops = 5,       // `set_stage_loops(target_func_idx, stage_plan)`
    NeverPartition = 6,   // `set_never_partition(target_func_idx, flag)`
    Prefetch = 7,         // `add_prefetch(target_func_idx, stage_idx, prefetch)`
    TargetDirective = 8,  // `set_loop_bindings(target_func_idx, 0, {}, {}, {directive})`
    RFactor = 9,          // `set_rfactor(target_func_idx, stage_idx, rvar_name, factor, flag)`
    SelfWrapper = 10,     // `add_self_wrapper(target_func_idx, compute_var, mem_type, factor)`
    RootKeepLoops = 11,   // `place_root_keep_loops(target_func_idx, flag)`
};

// Bitmask of optional action modifiers carried on a `Proposal`.
namespace ProposalFlags {
constexpr uint32_t None = 0u;
constexpr uint32_t ClearComputeWith = 1u << 0;       // Clear stale compute_with links first
constexpr uint32_t ClearBoundExtents = 1u << 1;      // Clear bound_extents after placement
constexpr uint32_t HoistStorage = 1u << 2;           // ComputeAt: hoist_storage
constexpr uint32_t Enable = 1u << 3;                 // NeverPartition: enable flag
constexpr uint32_t ResetStorageOrder = 1u << 4;      // StorageLayout: reset storage_order
constexpr uint32_t ClearAlignment = 1u << 5;         // StorageLayout: clear storage alignment
constexpr uint32_t VectorizeIntermediate = 1u << 6;  // RFactor: vectorize intermediate Func
constexpr uint32_t ParallelizeOutermost = 1u << 7;   // RootKeepLoops: parallelize outer loop
constexpr uint32_t RetileAfterPlace = 1u << 8;       // Re-tile attached Func after placement
constexpr uint32_t RetileGpuShared = 1u << 9;        // Re-tile attached Func into GPUShared
}  // namespace ProposalFlags

// Plain-data declarative tactic intent emitted during `Propose` and materialized in `Synthesize`.
struct Proposal {
    ProposalKind kind = ProposalKind::PrebuiltTree;
    std::string tactic_name;
    std::string target_func;
    int target_func_idx = -1;
    int subgraph_id = -1;
    double estimated_delta_ns = 0.0;
    uint32_t domains_mask = 0;
    std::set<std::string> mutated_funcs;
    std::string rationale;

    // Action modifiers & parameters (plain data; only fields for `kind` are read).
    uint32_t flags = ProposalFlags::None;
    int stage_idx = 0;
    int factor = 0;  // fold_factor / align_modulus / rfactor / vec_lanes
    MemoryType mem_type = MemoryType::Auto;
    std::string host_func;
    std::string store_var;
    std::string compute_var;
    std::string dim_var;  // fold_dim / align_dim / rvar_name
    std::vector<std::string> storage_order;
    StageScheduleSpec stage_plan;
    PrefetchSpec prefetch;
    TargetDirective directive;
    // Optional post-placement retiling parameters (used when RetileAfterPlace / RetileGpuShared is set).
    FusionDepth retile_depth = FusionDepth::OuterTileComputeAt;
    std::vector<int64_t> retile_box;
    std::optional<ScheduleTree> prebuilt;

    bool has_flag(uint32_t mask) const {
        return (flags & mask) != 0u;
    }
};

// Appends an already-synthesized multi-Func `ScheduleTree` as a `ProposalKind::PrebuiltTree` proposal.
inline void add_synthesized_proposal(std::vector<Proposal> &out,
                                     std::string tactic_name,
                                     std::string target_func,
                                     ScheduleTree candidate,
                                     int subgraph_id,
                                     std::set<std::string> mutated_funcs,
                                     double priority_delta_ns,
                                     std::string rationale,
                                     uint32_t domains_mask) {
    Proposal p;
    p.kind = ProposalKind::PrebuiltTree;
    p.tactic_name = std::move(tactic_name);
    p.target_func = std::move(target_func);
    p.subgraph_id = subgraph_id;
    p.estimated_delta_ns = priority_delta_ns;
    p.domains_mask = domains_mask;
    p.mutated_funcs = std::move(mutated_funcs);
    p.rationale = std::move(rationale);
    p.prebuilt = std::move(candidate);
    out.push_back(std::move(p));
}

// Materializes a single plain-data `Proposal` onto `cand_out`.
//
// What it does:
//   - Translates a declarative `Proposal` (`ProposalKind` + `ProposalFlags` + value fields)
//     into a concrete mutated `ScheduleTree` without calling `std::function`.
// How it does it:
//   - For `PrebuiltTree`, moves `proposal.prebuilt` directly. Otherwise clones `base_tree`,
//     optionally clears `compute_with` links, dispatches via `switch (proposal.kind)` to the
//     corresponding Level-A `synthesis/Rewrites` primitive, and applies any post-placement
//     retiling (`RetileAfterPlace` / `RetileGpuShared`) or `ClearBoundExtents` modifier.
// Results:
//   - Writes the synthesized tree to `cand_out` and returns `true` on success; returns `false`
//     (leaving `cand_out` unused) when locks or rewrite preconditions reject the edit.
bool synthesize_proposal(const TacticContext &ctx,
                         const ScheduleTree &base_tree,
                         Proposal &proposal,
                         ScheduleTree &cand_out);

// Executes the four-stage `Estimate -> Propose -> Synthesize -> Constrain` pipeline on `base_tree`.
//
// What it does:
//   - Produces all legal, deduplicated, ranked `ScheduleMove`s from every tactic in `registry`
//     whose `triggers` match `trigger_mask`.
// How it does it:
//   1. Estimate:   computes one shared `ScheduleEstimate` snapshot (if `ctx.estimate == nullptr`).
//   2. Propose:    calls `tactic->make_proposals(eff_ctx, base_tree, proposals)` in registration
//                  order to collect plain-data `Proposal` records.
//   3. Synthesize: materializes each `Proposal` via `synthesize_proposal`, stamping provenance
//                  (`TacticAttribution`) and `domains_mask` uniformly via `emit_move`.
//   4. Constrain:  filters to `ctx.target_subgraph_id`, runs `legalize_schedule`, deduplicates
//                  against `base_tree` and prior moves by `structural_hash()`, and stable-sorts
//                  ascending by `estimated_delta_ns` (most negative = highest priority first).
// Results:
//   - Returns a vector of legal, unique, priority-ranked `ScheduleMove`s ready for beam expansion
//     or hardware evaluation.
std::vector<ScheduleMove> run_tactic_pipeline(const TacticRegistry &registry,
                                              const TacticContext &ctx,
                                              const ScheduleTree &base_tree,
                                              uint32_t trigger_mask);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_PROPOSALS_PROPOSALS_H
