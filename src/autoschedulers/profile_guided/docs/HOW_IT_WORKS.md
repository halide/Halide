# How PGAS Works: Step-by-Step Walkthrough

`Halide::ProfileGuided` (**PGAS**) is a zero-training, hardware-parametric,
profile-guided autoscheduler for CPU and GPU Halide pipelines. Instead of
relying on offline ML weights, it combines static algebraic analysis,
hardware-aware analytical pruning, 4 stratified decision trees, and budgeted
hardware benchmarking inside isolated worker processes.

## End-to-End Flow

```mermaid
flowchart TD
    IN["Input: Halide::Pipeline + Target + AutoschedulerParams"]
    P0["Step 0: Config, HardwareModel / ExecutionHierarchy &amp; Disk Cache<br/>ProfileGuided.cpp, hardware/, schedule/Cache"]
    P1["Step 1: Program Algebra, FuncId / FuncBitSet GraphWalk &amp; Cuts<br/>analysis/Analyzer, Algebra, Dataflow, Fusion, Recompute"]
    P2["Step 2: Seed Generation &amp; 4-Stage Tactical Beam Expansion<br/>synthesis/Candidates, tactics/BeamSearch (default_registry)"]
    PR["Step 3: Pure Capacity Gate, CostAlgebra &amp; Diversity Selection<br/>search/Pruner, Capacity, schedule/RealizationTree, estimates/CostAlgebra"]
    P3["Step 4: Group Screening, Cross-Cut Merges &amp; Surrogate Warming<br/>search/Search, FusionGroups, Surrogate, runner/WorkerPool"]
    P4["Step 5: Bottleneck-Directed CEGAR Refinement<br/>search/Search, Surrogate (MaternGP4D), tactics/ (TacticTrigger::Cegar)"]
    P5["Step 6: Polymorphic Envelope Confirmation, Verification &amp; Emission<br/>schedule/Guards, search/Verifier, schedule/Explainer, Emitter"]

    IN --> P0
    P0 -- "SHA-256 hit" --> HIT["Apply cached ScheduleTree &amp; return"]
    P0 -- "miss" --> P1 --> P2 --> PR --> P3 --> P4 --> P5
```

______________________________________________________________________

## Step-by-Step Walkthrough

### Step 0 — Options, Hardware Model & Disk Cache (`ProfileGuided.cpp`, `hardware/`, `schedule/Cache`)

1. **Parse options & tuning rules**: Reads `AutoschedulerParams::extra`
   (`budget_sec`, `num_candidates`, `cache_dir`, `mode`, `allowed_directives`,
   optional `hw_profile` / `tuning_config` JSON).
2. **Build `HardwareProfile`, `HardwareModel` & `ExecutionHierarchy`**: Loads an
   explicit profile JSON or probes the host/target (core topology, SIMD width,
   L1/L2/LLC/`ThreadFastHeap` sizes, GPU workgroup/warp/shared-memory limits,
   and hardware units such as `CUDA WMMA`, `x86 AMX`, `ARM SME2`,
   `Metal simdgroup_matrix`, `TransferEngineSpec` `cp.async`, and atomics),
   deriving a device-agnostic `ExecutionHierarchy` and `CostModelParams`
   (keeping `structural_dram_bw_bytes_per_ns` decoupled from startup-probed
   `dram_bw_bytes_per_ns`).
3. **Check SHA-256 disk cache**: Hashes the lowered pipeline structure, target,
   hardware profile, and options. On a hit, PGAS replays the cached
   `ScheduleTree` immediately in milliseconds.

______________________________________________________________________

### Step 1 — Program Algebra, Bounds & Subgraph Partitioning (`analysis/`)

1. **Target-free program graph (`analyze_program_graph`)**: Walks each `Func`
   and stage once to extract:
   - `StageAlgebra`: contractions (GEMM/conv), scatters (histograms, plus
     `ScatterTrait::injective_rvar_mask` for provably pairwise-disjoint `RVar`
     writes), sequential recurrences (IIR scans), modular phase periods (e.g.,
     Bayer `x % 2`), and associativity via `libHalide`'s own provers.
   - `AccessRelation`, `EdgeFootprint` & `FuncId` adjacency: stride-1 axes,
     crossed stride-1 transposes (`has_crossed_stride1`), decoupled channel/pure
     axes (`is_dim_decoupled`), subspace `reuse_ratio`, stencil spans,
     resampling ratios, data-dependent gathers, `RVar`-to-dim bindings, and
     pre-resolved `FuncId` `producer_indices` / `consumer_indices` queried via
     stack-inline `FuncBitSet` `GraphWalk` combinators and
     `for_each_effective_read_edge`.
   - `root_bounds`, `RDom` bounds, `BoundedGather` intervals, & pyramid octaves
     from scalar (`int`/`uint`/`float`/`bool`) and buffer `ArgumentEstimates`
     (`substitute_argument_estimates_safe`) plus Halide `box_required`.
     Downstream passes never re-walk Halide IR ASTs.
2. **Hardware-aware partitioning (`partition_for_hardware`)**:
   - Marks `Fusion` cuts (`CutReason`: pipeline outputs, externs, multiscale
     pyramid octaves, histograms/scatters, sequential recurrences,
     data-dependent gathers, contraction epilogues, unsupported 64-bit
     `HostOnlyType` stages on 32-bit GPUs, and large GPU partitions) to
     decompose large DAGs into independently manageable **subgraphs**.
   - Runs `RecomputeOrStore` to flag cheap/sparse producers that should inline
     rather than materialize full root buffers.
   - Optionally runs a downscaled `ProxyTrace` when a histogram/scatter lacks
     explicit bounds/estimates.

______________________________________________________________________

### Step 2 — Canonical Seeds & Stratified Tactical Beam Expansion (`synthesis/`, `proposals/`, `tactics/`)

For each subgraph, `synthesis/Candidates::enumerate_subgraph_candidates`:

1. **Builds canonical root seeds**: Synthesizes a compact set of valid
   hardware-parametric root schedules via unified `ScopeTilePlan` descriptors
   over `ExecutionHierarchy` (`synthesis/Tiling{CPU,GPU}` and
   `synthesis/Reduction{CPU,GPU}`, respecting any locked Funcs in `partial` /
   `refine` / `retarget` modes).
2. **Expands top-down via `tactics/BeamSearch`**: Applies
   `TacticRegistry::default_registry()`
   (`TacticTrigger::Seed | TacticTrigger::GroupMerge`) in strict stage order
   across the 4 stratified `DecisionStage` trees
   (`Topology -> Residency -> Mapping -> Envelope`, ranking within-stage
   siblings by analytical `estimated_delta_ns` without magic priority numbers)
   and interleaving moves round-robin by `tactic_name`. Each tree walks a
   `DecisionCursor` once per scope to emit plain-data `Proposal`s holding
   transactional `EditOp` `std::variant` scripts (zero `ScheduleTree` copies
   during `Propose`, plus automatic `DecisionLog` skip diagnostics for
   `Explainer`), materialized through `synthesis/Rewrites` with
   `<Domain>:<Variant>` `TacticAttribution` provenance:
   - `TopologyTree` (`TopologyProposals`) — L1/L2 sliding rings, co-tiled
     whole-cone fast-tile fusion (`WholeConeFastTile`), per-thread
     `ThreadFastHeap` scratch subtiling, $k$-hop capacity-horizon chains,
     `GPUShared` liveness packing, sibling and multi-output root `compute_with`
     (`tactics.max_output_compute_with_peers`), LCA placement (`PlaceFunc`),
     `.clone_in()` cone splitting (`SplitConsumers`), and 4D/octave pyramids
     (`SchedulePyramid`).
   - `ResidencyTree` (`ResidencyProposals`) — memory-tier promotion, first-class
     `StagingSpec::wrapper_stages` and recursive $N$-hop `nested_stagings`
     (`.in()` / `.in().in()` / `cp.async` / `reuse_ratio >= 2` subspace-table /
     `T x T` crossed-stride transpose-tile / coupled RVar-cone operand staging
     in `StageOperand`), and layout alignment + `.bound_storage`
     (`ReorderStorage`).
   - `MappingTree` (`MappingProposals`) — `Pure | Scan | Contraction | Scatter`
     stage mapping: loop tiling, TLB-aware strip splitting (`TlbStripSplit`),
     decoupled `(c, x)` fusion vs. coupled `c` unroll, & transpose-scan
     co-tiling (`TuneLoops`), `1×1` and multi-tile `2×2`/`4×2`
     `MemoryType::Tile` `WMMA`/`AMX`/`SME2`/`simdgroup_matrix` blocking, 3D+
     channel-innermost GPU register contractions (`ChannelInnerRegTile`), &
     2-level register-chunked column contractions (`TileReduction`), and
     `.rfactor()`, unified-memory split-host `rfactor`, `.atomic()`,
     `SelfWrapRoot`, & provably injective RVar scatters
     (`ParallelizeReduction`).
   - `EnvelopeTree` (`EnvelopeProposals`) — `CUDAMaxRegisters`, per-loop
     `LoopBinding::partition` (`Always` on vectorized clamped updates, `Never`
     on small/outer stencil loops), `never_partition_all`, CPU `.prefetch()`,
     and polymorphic envelopes / `.specialize()` guards (`TuneExecution`).
3. **Legalizes every move (`synthesis/Legalize`)**: Runs 5 modular invariant
   passes over `FuncBitSet` dirty-subgraph closures enforcing loop, anchor,
   wrapper-enclosure, GPU block/thread (including kernel-wide
   `FuseGPUThreadLoops` component-wise threadgroup caps across 3D root stages,
   nested `ComputeAt` stages, and `WrapEdge`/`SplitCone` `.in()` wrappers),
   host-only FP64/Int64 CPU retention, and `allowed_directives` invariants.

______________________________________________________________________

### Step 3 — Analytical Pruning & Archetype Diversity (`search/Pruner`, `estimates/`)

Before a single candidate is compiled, `search/Search` passes each subgraph's
raw pool into `search/Pruner::filter_and_rank_candidates`:

1. **Deduplicates** by `ScheduleTree::structural_hash()`.
2. **Checks hard constraints (`RealizationTree` + `Capacity`)**: Runs
   loop-name-free `origin_dim_mask` sliding-ring footprint propagation
   (`RealizationTree::compute_footprints` / `Footprint`) and pure read-only
   `check_subgraph_capacities` (`Capacity`, returning structured
   `CapacityViolation`s across GPU shared-memory, kernel-wide workgroup threads,
   register/RDom unroll bounds, L2/`memory_limit_bytes`, and CPU TLB active
   pages, with isolated working-copy TLB repair on `TlbThrashing`). Falls back
   to soft-bounded ranking if hard rules reject everything.
3. **Scores with `CostAlgebra` / `Roofline` & Name-Free Tie-Breaking**:
   Evaluates single-source `StageCostTerms` lower-bound latency accounting for
   recomputation, contraction operand reloads, and consumer fanout, breaking
   Roofline ties via GPU coalescing and actual Stage-0 `GPUThread`/`GPULane`
   occupancy, quantized physical on-chip L1/L2/scalar traffic
   (`onchip_traffic_ns`), and a name-free topological schedule hash
   (`compute_name_free_schedule_hash`).
4. **Selects top-$K$ diverse seeds** (`options.num_candidates`, default 24):
   Picks the best-scoring schedule from each structural archetype first
   (promoting fused archetypes ahead of multi-kernel roots only when their
   Roofline is within `3.0×` of `feasible[0].roofline_ns`), e.g.,
   shared-fused, inline-fused, register-tiled, multi-kernel) before filling
   remaining slots, so hardware screening tests genuinely distinct strategies.

______________________________________________________________________

### Step 4 — Group Screening & Cross-Cut Merges (`search/`, `runner/`)

1. **Isomorphic subgraph transfer**: Structurally identical subgraphs (common in
   multi-octave pyramids) share screening results instead of re-tuning from
   scratch.
2. **Parallel worker screening (`screen_subgraph_groups`)**: Compiles candidates
   in parallel across persistent `halide_profile_guided_worker --serve`
   processes (or AOT remote bundles via `exec_hook`, sharing
   `prepare_schedule_for_measurement` and `resolve_measurement_target` with the
   worker/in-process runner) and benchmarks each one sequentially (suspending
   other workers during timing to avoid CPU/GPU contention) with
   `Halide::Tools::benchmark` RunGen-equivalent timing. Multi-subgraph pipelines
   screen subgraphs in isolation, then graft per-subgraph winners into
   full-pipeline seeds, while `SurrogateModel::record_subgraph_wall_observation`
   records every measured subgraph/group `(StageCostTerms, wall_time_ns)` pair.
3. **Cross-cut group merges (`merge_tactical_groups`)**: Runs
   `default_registry()` with `TacticTrigger::GroupMerge` to inline or fuse
   producers across soft subgraph cuts, caching unchanged fusion-group timings
   in `GroupEvaluator` (with dedicated confirmation headroom for measured group
   winners and new group timings fed into `SurrogateModel`) and accepting only
   measured full-pipeline improvements.

______________________________________________________________________

### Step 5 — Bottleneck-Directed CEGAR Refinement (`search/`, `tactics/`)

While budget remains, `run_bottleneck_cegar` runs iterative refinement:

1. **Profile the current winner**: Runs one instrumented `Target::Profile` pass
   to collect per-`Func` wall time, bytes loaded/stored, vector/scalar ops,
   gathers/scatters, and active thread utilization.
2. **Rank bottlenecks**: Picks the hottest `Func`s as the bottlenecks that CEGAR
   tactics target. (`classify_bottleneck_triggers` can map a `Func`'s counters
   to `TacticTrigger` symptom bits such as `MemoryBound` or `LaunchBound`, but
   the search currently dispatches every CEGAR tactic.)
3. **Propose & surrogate-rank CEGAR moves**: Queries
   `TacticRegistry::default_registry()` (`TopologyTree`, `ResidencyTree`,
   `MappingTree`, `EnvelopeTree`) with `TacticTrigger::Cegar`, legalizes and
   capacity-checks the neighbors, ranks them with the online
   Roofline-regularized `SurrogateModel` (already warm-started from Step 4's
   isolated subgraph and `GroupEvaluator` `(StageCostTerms, wall_time_ns)`
   observations with `MaternGP4D` Expected Improvement active on hot stages),
   compiles/benchmarks the top batch, and accepts only measured wins.

______________________________________________________________________

### Step 6 — Guard Confirmation, Equivalence & Emission (`schedule/`, `search/Verifier`)

1. **Fast-path & polymorphic envelope confirmation (`guard_and_confirm`)**: On
   CPU targets when `grammar.enable_polymorphic_envelopes` is enabled (default),
   `synthesize_polymorphic_envelope` (`schedule/Guards`) synthesizes symbolic
   `WorkGatedParallel` / `WaveBalanced` outer splits (serializing tiny ROIs
   inline on the calling thread without duplicating loop nests) and flat 1-level
   `StageSpecialization` (`GuardAtom`) fast paths (planar vs. interleaved `HWC`
   on unconstrained 3D outputs, or width-tiered `DimAtLeast` `ShiftInwards` vs.
   `GuardWithIf` when neither `compute_with` nor `.async()` is active), confirms
   non-default runtime regimes in a single worker compile via
   `confirm_polymorphic_schedule_regimes` (rebinding runtime buffer extents and
   strides across `[EstimatePlanar, EstimateInterleavedHWC, TinyROI_17x19]`),
   and times the guarded vs. unguarded winner head-to-head (falling back to
   `synthesize_fast_path_guards` when polymorphic envelopes are disabled, on
   deep multi-subgraph networks, or on GPU, where guards must clear
   `specialize_min_speedup`, default ≥ 3%). By default PGAS emits only
   size-generalizing guards (alignment modulus `% 16 == 0` and small `<= 4`
   output channels); exact estimate equality guards (`ScalarEq`/`BufferDimEq`)
   are opt-in via `specialize_estimate_equality=1`. Any user-authored
   `.specialize()` / `.specialize_fail()` branches declared on a `Func` are
   preserved and scheduled automatically (with layout-aware loop ordering for
   unit-stride interleaved branches).
2. **Equivalence check (`Verifier`)**: Optionally compares the winning schedule
   against a reference schedule on synthetic inputs to verify numerical
   equivalence.
3. **Apply, explain, cache & emit (`schedule/Schedule`, `Explainer`, `Cache`,
   `Emitter`)**: Applies the winning `ScheduleTree` to the live `Pipeline`,
   records the exact executed handles, resolved hoist loops, and operations in a
   single-path `ScheduleExecutionLog`, annotates every `Func` with
   human-readable rationale + counterfactual diagnostics (`Explainer`), persists
   the winner in the SHA-256 disk cache, and formats the execution log directly
   into a standalone C++ `.schedule.h` file (`Emitter`).
