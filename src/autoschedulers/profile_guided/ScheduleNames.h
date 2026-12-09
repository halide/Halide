#ifndef HALIDE_PROFILE_GUIDED_SCHEDULE_NAMES_H
#define HALIDE_PROFILE_GUIDED_SCHEDULE_NAMES_H

// Canonical enum <-> string spellings shared by ScheduleTree / virtual-node JSON, emitted
// `.schedule.h` source, decision logs, and reports. Each enum has one table; parsing also accepts
// the listed legacy aliases and, where the JSON format allows it, the enum's integer value.

#include "ScheduleTree.h"

#include <cstddef>
#include <optional>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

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

inline constexpr EnumName<VirtualNodeKind> kVirtualNodeKindNames[] = {
    {VirtualNodeKind::WrapEdge, "WrapEdge"},
    {VirtualNodeKind::SelfWrapRoot, "SelfWrapRoot"},
    {VirtualNodeKind::SplitCone, "SplitCone"},
    {VirtualNodeKind::FactorReduction, "FactorReduction"},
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

inline const char *virtual_node_kind_name(VirtualNodeKind k) {
    return enum_name(kVirtualNodeKindNames, k, "WrapEdge");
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

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SCHEDULE_NAMES_H
