# Approach 4 Design Specification: Algebraic, Capability-Driven, Tactical PGAS

> **Historical design record.** This is the design as proposed before
> implementation (2026-12). The code differs in places; see
> [Current status](#current-status) below, [`DESIGN.md`](DESIGN.md) for the
> architecture as built, and [`PROGRESS.md`](PROGRESS.md) Section 3 for the
> remaining work. Names below (for example `SearchStage`, `CostEvaluator`,
> `TournamentSearch`) are those of the proposal.

## Current status

What landed (PROGRESS.md Sections 5.15, 5.16, and 2):

- **Layer 1**: `ProgramAlgebra` with `AccessRelation::compose` / `unify` and
  `StageAlgebra` traits; `analyze_program_graph` is separate from
  `partition_for_hardware`. Trait outputs that only tests read, and
  `is_invariant_under_loop_mask`, were later removed.
- **Layer 2**: `HardwareModel` with `HardwareCapabilities`, `MemoryHierarchy`,
  and `CostModelParams`; `HardwareCapabilities::from_target` serves target-only
  queries. CUDA WMMA, x86 AMX, and Metal `simdgroup_matrix` `MemoryType::Tile`
  units are wired end to end.
- **Layer 3**: `ScheduleState` provides loop metadata, footprints, the
  `GPUShared` liveness arena, and per-Func costs to `Legality`,
  `SurrogateModel`, `ScheduleExplainer`, and parts of `Pruner`. The twelve
  Level-A primitives exist (`PrimitiveRewrites.h`, `prim_*`).
- **Layer 4**: `EquivalenceVerifier`, `MemoizedGroupEvaluator`, and Group-and-
  Measure search as four functions (`screen_subgraph_groups`,
  `merge_tactical_groups`, `run_bottleneck_cegar`, `guard_and_confirm`) called
  by `run_search`. The tournament search and its `legacy` switch are gone.

What differs from this design or remains:

- **Footprint simulators (§4.1)**: three simulators became two-and-a-half, not
  one. `Placement` (`init_root_tile_box`, `compute_gpu_per_thread_consumer_box`)
  and `Pruner` (`compute_subgraph_footprints`) still simulate loop boxes
  alongside `ScheduleState`, and their root-host resolvers and fallback
  capacities differ.
- **Cost formulas (§3.1, §4.1)**: Roofline-style formulas are not unified on
  `CostModelParams`; `Fusion`, `RecomputeOrStore`, `Pruner`, `SurrogateModel`,
  and `GroupEval` each keep their own, and some passes build a default
  `TuningConfig` instead of the user's. There is no `AnalyticalBreakdown`; the
  output is `ScheduleDiagnosis`, and its compute time ignores RDom extents. The
  synthetic DRAM-bandwidth formula is still used by legacy thresholds.
- **`TargetDirective` registry (§3.2)**: not implemented as described.
  `TargetDirectiveKind` is a fixed enum (`SMEStreaming`, `CUDAMaxRegisters`,
  `StoreInTile`, `VNNISplitStorage`) interpreted by `switch`es in lowering,
  emission, and explanation; there is no 4-method registry. SME streaming and
  CUDA max-registers are also still stored as dedicated fields, so the two
  copies can disagree.
- **Tactics (§4.2)**: the registry holds `GroupMerge`, `GatherSplitCone`,
  `SlicePyramidHoist`, `ContractionMicroKernel`, `ScatterPrivatization`,
  `SiblingFusion`, `GuardSynthesis`, and `BottleneckRefinement` tactics;
  recompute-or-store, sliding rings, and scans stay in `RecomputeOrStore`,
  `Placement`, and `Reduction`. Phase 4 CEGAR placement moves (outward hoist,
  inward step, LCA ladder, soft-cut clone) still edit `FuncScheduleSpec`s
  directly instead of composing Level-A primitives.
- **Search (§5)**: there are no `CostEvaluator` classes and no
  `AnalyticalSeedStage`, `TacticalGroupBeamStage`, `IsoSubgraphASHA`, or
  separate `EquivalenceVerifyStage`; Phase 5 verification runs inside
  `guard_and_confirm`, and ASHA budgeting was removed.
- **Program algebra (§2)**: legacy `StageAnalysis` flags and op counts in
  `Analyzer` still duplicate `StageAlgebra` and can disagree with it.

This document specifies **Approach 4** for decoupling `Halide::ProfileGuided`
(`src/autoschedulers/profile_guided/`) into four orthogonal, independently
testable layers while preserving 100% (`34/34`) `apps/` reliability.

______________________________________________________________________

## 1. Architectural Overview & Four-Layer Dataflow

Approach 4 separates *what a pipeline computes* (`ProgramAlgebra`), *what the
target hardware supports and costs* (`HardwareModel`), *what a candidate
schedule requires* (`ScheduleState`), and *how schedules are synthesized and
searched* (`PrimitiveRewrites`, `Tactics`, and `SearchPipeline`):

```mermaid
flowchart TB
    subgraph L1["Layer 1: ProgramAlgebra (Target-Independent, Immutable)"]
        IR["Halide Pipeline / Func / Expr"] --> CAN["Canonicalize Copy:<br/>unfold_lets &rarr; simplify &rarr; find_intrinsics"]
        CAN --> SA["StageAlgebra<br/>(IRMatcher table: Contraction, Scatter,<br/>Scan, BranchFold, OpSpectrum)"]
        CAN --> AR["AccessRelation Semiring<br/>(DimRelations + compose() + unify())"]
    end

    subgraph L2["Layer 2: HardwareModel (JSON + Host Micro-Probes)"]
        HC["HardwareCapabilities<br/>(ComputeUnitSpecs, AsyncCopySpecs, AtomicSpecs)"]
        MH["MemoryHierarchy<br/>(Ordered MemoryTierSpecs: Reg..DRAM)"]
        CP["CostModelParams<br/>(Probed ns/B, launch_ns, gops + AST penalties)"]
    end

    subgraph L3["Layer 3: ScheduleState Oracle &amp; Two-Level Tactics"]
        SS["ScheduleState Analyzer (Single Oracle)<br/>SimulatedLoops + BoxCache + Liveness + Legality + AnalyticalCost"]
        PRIM["Level A: Verified Primitive Rewrites<br/>(Inline,Root,ComputeAt,SlidingRing,SplitCloneCone,<br/>WrapEdge,SelfWrap,RFactor,TileAndOrder,Bind...)"]
        MAC["Level B: Hardware-Parametric Macro-Tactics<br/>(StageAlgebra &times; ComputeUnitSpec &rarr; Primitive Transaction)"]
        MAC --> PRIM
        PRIM <--> SS
    end

    subgraph L4["Layer 4: Pluggable Search &amp; Evaluators"]
        EVAL["CostEvaluators:<br/>1. Analytical (&lt;0.1ms) | 2. Surrogate (&lt;0.2ms)<br/>3. MemoizedGroupEvaluator (&lt;0.05ms hash, O(1) cache)<br/>4. FullPipeline RunGen Benchmark"]
        PIPE["SearchStage Pipeline:<br/>AnalyticalSeed &rarr; TacticalGroupBeam / IsoSubgraphASHA<br/>&rarr; BottleneckCEGAR &rarr; GuardConfirm &rarr; EquivalenceVerify"]
        PIPE <--> EVAL
    end

    L1 --> SS
    L2 --> SS
    L1 --> MAC
    L2 --> MAC
    SS --> EVAL
    MAC --> PIPE
    PRIM --> PIPE
```

______________________________________________________________________

## 2. Layer 1: Target-Free `ProgramAlgebra` (`ProgramAlgebra.h/.cpp`)

### 2.1 Compile-Time Decoupling Invariant

`ProgramAlgebra.h` depends exclusively on `libHalide` IR headers (`IRMatch.h`,
`FindIntrinsics.h`, `Monotonic.h`, `Solve.h`, `Associativity.h`). It does not
include `HardwareProfile.h`, `TuningConfig.h`, or `ScheduleTree.h`. Downstream
tactics inspect `ProgramGraph` algebraic summaries rather than raw
`Halide::Function` ASTs.

### 2.2 Edge Algebra: `AccessRelation` Semiring

Every producer call `P(a_0, ..., a_{m-1})` inside consumer stage
`C(v_0..v_{n-1}, r_0..r_{k-1})` is represented as an `AccessRelation`:

```mermaid
flowchart LR
    E1["Edge u &rarr; v<br/>AccessRelation R_uv"] --> COMP["AccessRelation::compose(R_uv, R_vw)<br/>O(rank) rational scale, span,<br/>invariance &amp; gather-selectivity product"]
    E2["Edge v &rarr; w<br/>AccessRelation R_vw"] --> COMP
    COMP --> E3["Effective Inlined Edge u &rarr; w<br/>AccessRelation R_uw"]
```

```cpp
enum class CoordKind : uint8_t {
    Invariant = 0,        // Constant or Param-only: d(a_p)/d(u) == 0 for all loop vars u
    Affine = 1,           // floor((scale_num * u + [min_offset..max_offset]) / scale_den)
    Monotone = 2,         // Non-affine but is_monotonic(a_p, u) in {Increasing, Decreasing}
    BoundedGather = 3,    // Data-dependent Load/Call with finite static Interval
    UnboundedGather = 4,  // Data-dependent Load/Call spanning producer extent on dim p
};

struct DimRelation {
    CoordKind kind = CoordKind::Invariant;
    int var_ordinal = -1;       // [0..n-1] = pure var, [n..n+k-1] = rvar
    bool depends_on_rvar = false;
    uint32_t var_dep_mask = 0;  // Bitmask of all consumer ordinals referenced in a_p
    int scale_num = 1;          // Rational Jacobian p in p/q (p > 1 => strided / downsample)
    int scale_den = 1;          // Rational Jacobian q in p/q (q > 1 => upsample / repeat)
    int64_t min_offset = 0;
    int64_t max_offset = 0;     // stencil_span = max_offset - min_offset + 1
    int phase_period = 1;       // LCM modulus m from Mod(u, m) / Div(u, m)
    int distinct_exprs = 1;     // Gather selectivity k = distinct symbolic index Exprs
};

struct AccessRelation {
    int producer_dims = 0;
    int consumer_pure_dims = 0;
    int consumer_rvars = 0;
    int call_site_count = 1;
    std::vector<DimRelation> dims;

    static AccessRelation compose(const AccessRelation &u_to_v, const AccessRelation &v_to_w);
    static AccessRelation unify(const AccessRelation &a, const AccessRelation &b);

    bool is_pointwise_identity() const;
    bool is_pure_spatial_affine(int spatial_dims = 2) const;
    bool is_invariant_under_loop_mask(uint32_t inner_loops_mask) const;
    bool supports_sliding_along(int consumer_pure_dim) const;
    int64_t evaluated_points_per_consumer_point(const std::vector<int64_t> &prod_extents) const;
};
```

- **Composition under inlining**: When considering whether to inline `v` along
  `u -> v -> w`, `AccessRelation::compose(R_uv, R_vw)` computes the resulting
  rational Jacobian $(p_1 p_2)/(q_1 q_2)$, stencil span, invariance mask, and
  gather selectivity $k_1 k_2$ in $O(\\text{rank})$ arithmetic. On
  `local_laplacian`, composing `gPyramid[0] -> lPyramid[0]` (`Identity`) with
  `lPyramid[0] -> outLPyramid[0]`
  (`Affine(x), Affine(y), BoundedGather(j, k=2)`) directly proves that
  `outLPyramid[0]` is spatially affine in `(x, y)` and evaluates only 2 of 8
  pyramid levels per output pixel.
- **Coordinate extraction via `libHalide`**: Uses `simplify`, `solve_expression`
  (`Solve.h`), `IRMatcher` (`IRMatch.h`), and `derivative_bounds` /
  `is_monotonic` (`Monotonic.h`) so non-trivial affine and monotonic expressions
  are classified without fragile syntax-tree case splits.

### 2.3 Stage Algebra: Stateless `IRMatcher` Table

Each stage `Definition` is analyzed on a canonicalized copy
`find_intrinsics(simplify(unfold_small_lets(e)))`, allowing `libHalide`'s
`FindIntrinsics` pass to normalize `widening_mul`, `widening_add`,
`widen_right_add`, `mul_shift_right`, and `rounding_halving_add` automatically:

- **`OpSpectrum`**: Typed operation histogram (`fp32_ops`, `fp16_ops`,
  `int32_ops`, `narrow_int_ops`, `widening_macc_ops`, `transcendental_ops`,
  `select_ops`, `loads`).
- **`ContractionTrait`**: Uses `prove_associativity` + `IRMatcher` bilinear
  `Sum(Mul)` / widening-multiply-add patterns + `AccessRelation` operand
  incidence (`Coalesced | Broadcast | Strided`) to distinguish true matrix /
  dot-product contractions (`is_bilinear_mma = true`) from narrow `min`/`max`
  filters (`max_filter`).
- **`ScatterTrait`**: Inspects update LHS `AccessRelation`s to partition pure
  tileable axes (`bilateral_grid` `(x, y)`) from scattered bin axes, paired with
  `prove_associativity` (`associative`, `commutative`).
- **`ScanTrait`**: Inspects self-read `AccessRelation`s + `can_parallelize_rvar`
  to identify sequential recurrence axes and orthogonal SIMD lane axes
  (`iir_blur`).
- **`BranchFoldTrait`**: Extracts per-dimension `Mod`/`Div` phase periods
  (`camera_pipe` Bayer phases), `RVar`-controlled `Select`/`Call::mux` branch
  fanout, and pure boundary-clamp wrapper flags (`Call::Image` identity check
  for `cp.async`).

______________________________________________________________________

## 3. Layer 2: Declarative `HardwareModel` & `TargetDirective` Registry

### 3.1 Separating Capabilities, Memory Tiers, and Calibrated Costs

`HardwareModel` splits overloaded `HardwareProfile` and `PrunerTuningConfig`
state into three clean structs (fully backward-compatible with existing
`HardwareProfile` JSON files in `targets/`):

1. **`HardwareCapabilities`**:
   - `std::vector<ComputeUnitSpec>`: Uniformly describes scalar, native SIMD
     (`neon_128`, `avx2_256`, `avx512`, `rvv`), narrow dot-product
     (`arm_dotprod_i8`, `avx_vnni`), cluster-streaming SIMD
     (`arm_sme2_streaming` with `compatible_with_profiler = false`), and
     `MemoryType::Tile` cooperative matrix units (`cuda_wmma_f16` `{16,16,16}` /
     `{32,8,16}` / `{8,32,16}` matching `src/ExtractWMMAOperations.cpp`,
     `x86_amx_tile` matching `src/ExtractTileOperations.cpp`, and extensible
     descriptor slots for future `metal_simdgroup_matrix` / `arm_sme2_za_tile`).
   - `std::vector<AsyncCopySpec>`: Transaction widths and alignment invariants
     for `MemoryType::GPUSharedAsync` (`cp.async`) and future bulk DMA engines.
   - `supported_atomic_types`, `supports_gpu_lanes`, `max_shader_vector_lanes`,
     `max_gpu_workgroup_threads`, and `warp_width`.
2. **`MemoryHierarchy`**:
   - Ordered `std::vector<MemoryTierSpec>` (`Register`, `TileRegister`,
     `CPUStack`, `L1D`, `GPUShared`, `GPUSharedAsync`, `L2`, `SLC_or_LLC`,
     `DRAM`) carrying `capacity_bytes`, `utilization_cap`, `line_or_bank_bytes`,
     `num_banks_or_sets`, `liveness_interval_packed`, and
     `requires_constant_extents`.
3. **`CostModelParams`**:
   - Keeps **true physical / startup-probed rates** (`dram_bw_bytes_per_ns`,
     `slc_bw_bytes_per_ns`, `l2_bw_bytes_per_ns`, `sustained_alu_ops_per_ns`,
     `alloc_ns_per_byte`, `kernel_or_barrier_launch_ns`) strictly separate from
     **compiler/structural priors** (`ast_inline_compile_penalty_ns_per_op`,
     `gather_cache_miss_multiplier`), retiring the synthetic DRAM-bandwidth
     formula workaround (`PROGRESS.md` Sections 7.6 and 8.2).

### 3.2 Extensible `TargetDirective` Registry on `ScheduleTree`

Target-specific schedule annotations (`sme_streaming`, `cuda_max_registers`, and
future ISA-specific directives) are represented uniformly via `TargetDirective`
entries backed by a central 4-method registry (`apply`, `emit_cpp`, `explain`,
`validate_legality`), preserving JSON v2 compatibility with existing
`sme_streaming_var` and `gpu_max_registers` fields.

______________________________________________________________________

## 4. Layer 3: Single `ScheduleState` Oracle & Two-Level Tactical Rewrites

### 4.1 Unified `ScheduleState` & `AnalyticalBreakdown`

`ScheduleState` consolidates the three loop/footprint simulators (`Placement`,
`Legality`, `Pruner`) and four Roofline formulas into one shared service:

- Simulates stage loop nests and outer-to-inner LCA scope paths,
- Evaluates exact `LoopFootprint`s via `BoxQueryCache`
  (`Internal::box_required`),
- Computes per-tier working sets including topological `[birth, death]`
  `GPUShared` liveness intervals and span-aware TLB page counts,
- Validates static structural and capacity legality, and
- Produces one `AnalyticalBreakdown` (`compute_ns`, `mem_ns`, `alloc_ns`,
  `launch_sync_ns`, `compile_penalty_ns`) consumed by seeding, pruning,
  `SurrogateModel`, and `ScheduleExplainer`.

### 4.2 Level-A Verified Primitives & Level-B Macro-Tactics

```mermaid
flowchart LR
    ALG["StageAlgebra + AccessRelations"] --> TAC
    CAP["ComputeUnitSpec + MemoryTierSpec"] --> TAC
    TAC["Level-B Macro-Tactic<br/>(e.g. ContractionMicroKernelTactic)"] -->|"Transactional sequence"| P1["TileAndOrderStage(StageTilePlan)"]
    P1 --> P2["BindExecutionUnit(UnitSpec)"]
    P2 --> P3["WrapStageEdge(GPUShared / Tile)"]
    P3 --> CHK["ScheduleState::analyze()<br/>Legality + Capacity + CostDelta"]
```

- **Level-A Primitive Rewrites (`PrimitiveRewrites.h/.cpp`)**: Lock-respecting
  (`ScheduleLock`), composable mutators on `ScheduleTree`:
  01. `InlineFunc`,
  02. `MaterializeRoot`,
  03. `AttachComputeAt`,
  04. `AttachSlidingRing` (`StoreAtComputeAt` + `fold_storage` +
      `hoist_storage`),
  05. `SplitCloneCone` (`VirtualNodeKind::SplitCone`),
  06. `WrapStageEdge` (`VirtualNodeKind::WrapEdge` / `.in().in()`),
  07. `SelfWrapScatter` (`VirtualNodeKind::SelfWrapRoot`),
  08. `FactorReduction` (`RFactorSpec`),
  09. `TileAndOrderStage` (applies a complete `StageTilePlan` atomically),
  10. `BindExecutionUnit` (`LoopAnnotation`s + `TargetDirective`s +
      `MemoryType`),
  11. `AlignAndOrderStorage` (`reorder_storage` + coprime `align_storage`),
  12. `SynthesizeGuards` (`ParamGuardSpec` + `DimSpecializationSpec`).
- **Level-B Macro-Tactics (`Tactics.h/.cpp`)**: Stateless ~100-LOC tactics
  shared across initial seeding, `groups` merges, and Phase 4 CEGAR:
  - `RecomputeOrStoreTactic`,
  - `StencilSlidingRingTactic`,
  - `CooperativeTileFusionTactic`,
  - `ContractionMicroKernelTactic` (iterates compatible `ComputeUnitSpec`s:
    NEON/AVX register blocks, narrow `dotprod`, `SME2` streaming, multi-warp GPU
    CTAs, and `MemoryType::Tile` CUDA WMMA / x86 AMX tiles),
  - `ScatterPrivatizationTactic`,
  - `SequentialScanTactic`,
  - `SlicePyramidHoistTactic`,
  - `LocalRefinementTactics` (LCA stepping, tile/unroll scaling, vector axis
    swapping, occupancy tuning).

______________________________________________________________________

## 5. Layer 4: Pluggable `SearchPipeline` & Pre-Lowering Group Memoization

```mermaid
sequenceDiagram
    participant S as TacticalGroupBeamStage
    participant T as ScheduleTactic Registry
    participant O as ScheduleState Oracle
    participant M as MemoizedGroupEvaluator
    participant W as WorkerPool

    S->>T: propose(ProgramGraph, HardwareModel, Incumbent, Bottlenecks)
    T->>O: apply Level-A Primitives & check capacities/CostDelta
    O-->>S: Ranked legal ScheduleMove candidates
    loop Top candidates within budget
        S->>M: evaluate(CandidateTree)
        M->>M: Partition into groups G_1..G_m & hash ScheduleTree (<0.05ms)
        Note over M: Unchanged groups G_1, G_4..G_m hit cache in 0ms!
        M->>W: Compile & benchmark ONLY mutated group G_23 (~0.8-2s)
        W-->>M: GroupMeasurement (wall_ms, metrics)
        M-->>S: Predicted whole-pipeline ms + bottleneck attribution
    end
    S->>W: Confirm top K full-pipeline finalists + GuardSynthesizer race
```

1. **`EquivalenceVerifier.h/.cpp`**: Extracted cleanly out of
   `TournamentSearch.cpp`.
2. **`MemoizedGroupEvaluator`**: Partitions any `ScheduleTree` into fusion
   groups $G_1, \\dots, G_m$ and computes a deterministic hash over
   `(SubDAG_IR(G_k), GroupScheduleSpecs(G_k), ComputedSinkBounds(G_k))` directly
   on `ScheduleTree` in `<0.05 ms` without invoking `lower()`. Evaluating a
   merge or retile compiles and benchmarks only the changed group(s) in
   `WorkerPool` while reusing unchanged group measurements in $O(1)$.
3. **Composable `SearchStage` Pipeline**:
   - `AnalyticalSeedStage` $\\to$ `TacticalGroupBeamStage` (or
     `IsoSubgraphTournamentStage` while `legacy` remains active) $\\to$
     `BottleneckCEGARStage` $\\to$ `GuardAndConfirmStage` $\\to$
     `EquivalenceVerifyStage`.

______________________________________________________________________

## 6. Strangler-Fig Migration Plan

1. **Phase 0**: Consolidate documentation under `docs/` (`DESIGN.md`,
   `PROGRESS.md`, `ARCHITECTURE_REVIEW.md`, `APPROACH_4_DESIGN.md`).
2. **Phase 1**: Land target-free `ProgramAlgebra` (`AccessRelation` +
   `StageAlgebra`) with `<1 ms` unit and metamorphic inlining-composition tests;
   separate `Fusion` and `RecomputeOrStore` from pure graph analysis.
3. **Phase 2**: Land `HardwareModel` (`HardwareCapabilities`, `MemoryHierarchy`,
   `CostModelParams`) and `TargetDirective` registry on `ScheduleTree`.
4. **Phase 3**: Land unified `ScheduleState` oracle and route `Placement`,
   `Legality`, `Pruner`, `SurrogateModel`, and `ScheduleExplainer` through it.
5. **Phase 4**: Land `PrimitiveRewrites` and `Tactics` (including
   `MemoryType::Tile` WMMA/AMX contraction tactics), replacing duplicated
   builders in `GroupEval` and `TournamentSearch` Phase 4.
6. **Phase 5 & 6**: Land `EquivalenceVerifier`, `MemoizedGroupEvaluator`, and
   `SearchPipeline`; validate all 6 CTests + sequential ABBA `eval_apps.py`
   sweeps; promote `groups` to default at/above parity, enable measured DRAM
   bandwidth, and retire superseded `legacy` template branches and config keys.
