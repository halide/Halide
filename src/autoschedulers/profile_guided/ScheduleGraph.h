#ifndef HALIDE_PROFILE_GUIDED_SCHEDULE_GRAPH_H
#define HALIDE_PROFILE_GUIDED_SCHEDULE_GRAPH_H

#include "JsonParser.h"
#include "ScheduleTree.h"

#include <cstdint>
#include <functional>
#include <iosfwd>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Applies all `VirtualStageSpec` nodes (`WrapEdge`, `SplitCone`, `FactorReduction`) attached to
// `spec` onto live `Pipeline` `Func` handles after base stage and placement directives are set.
// Inputs: `f` (producer Func), `spec`, `clone_handles` (pre-split clone_in handles from Pass 0),
//         `rfactor_handles` (intermediate Funcs returned by Stage::rfactor in Pass 1),
//         `name_to_func`, `target`.
// Side effects: mutates wrapper/clone/rfactor Func schedules in `pipeline`.
void apply_virtual_stage_nodes_to_pipeline(
    Func &f,
    const FuncScheduleSpec &spec,
    std::vector<Func> &virtual_clone_handles,
    std::map<int, Func> &rfactor_handles,
    const std::map<std::string, Func> &name_to_func,
    const Target &target);

// Creates pre-split `Func::clone_in` handles for any `VirtualNodeKind::SplitCone` entries on `funcs`
// before Pass 1 mutates producer stage splits.
// Inputs: `funcs`, `idx_to_func`, `name_to_func`.
// Outputs: per-func vector of cloned `Func` handles aligned with `SplitCone` virtual nodes.
std::vector<std::vector<Func>> create_virtual_clone_handles(
    const std::vector<FuncScheduleSpec> &funcs,
    std::vector<Func> &idx_to_func,
    const std::map<std::string, Func> &name_to_func);

// Emits standalone C++ `.schedule.h` statements for Pass 0 `SplitCone` declarations on `spec`.
// Side effects: appends `Func cl = ...clone_in(...);` lines to `body_out` and records C++ names.
std::vector<std::string> emit_virtual_clone_decls_cpp(
    const FuncScheduleSpec &spec,
    const std::string &fc,
    bool is_extern,
    const std::map<std::string, size_t> &name_to_pos,
    const std::vector<std::string> &func_cnames,
    std::set<std::string> &used_identifiers,
    std::ostringstream &body_out);

// Emits standalone C++ `.schedule.h` statements for `WrapEdge` and `SplitCone` virtual nodes on `spec`.
// Side effects: appends C++ scheduling blocks to `body_out`.
void emit_virtual_stage_nodes_cpp(
    const FuncScheduleSpec &spec,
    const std::string &fc,
    bool is_extern,
    const std::vector<std::string> &virtual_clone_cnames,
    const std::map<std::string, size_t> &name_to_pos,
    const std::vector<std::string> &func_cnames,
    const Target &target,
    std::set<std::string> &used_identifiers,
    std::ostringstream &body_out,
    const std::function<std::string(const std::string &, const std::string &)> &resolve_hoist_var = {});

// Walks outward from `anchor_var` in `cons`'s loop nest, stopping at the first enclosing
// parallel/vectorized/GPU loop so allocation hoisting never introduces a cross-thread race.
std::string resolve_legal_hoist_var_on_func(const Func &cons, const std::string &anchor_var);

// Serializes `virtual_nodes` as a formatted JSON array field into `oss`.
void write_virtual_nodes_json(std::ostream &oss, const std::vector<VirtualStageSpec> &nodes);

// Parses a JSON array of virtual stage node objects into `VirtualStageSpec` entries.
std::vector<VirtualStageSpec> parse_virtual_nodes_json(const std::vector<JsonValue> &arr);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SCHEDULE_GRAPH_H
