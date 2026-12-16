# How PGAS Works: Step-by-Step Walkthrough

`Halide::ProfileGuided` (**PGAS**) is a zero-training, hardware-parametric,
profile-guided autoscheduler for CPU and GPU Halide pipelines. Instead of
relying on offline ML weights, it combines static algebraic analysis,
hardware-aware analytical pruning, 10 composable scheduling tactics, and
budgeted hardware benchmarking inside isolated worker processes.

## End-to-End Flow

```mermaid
flowchart TD
    IN["Input: Halide::Pipeline + Target + AutoschedulerParams"]
    P0["Step 0: Config, Hardware Calibration &amp; Disk Cache<br/>ProfileGuided.cpp, hardware/, schedule/Cache"]
    P1["Step 1: Static Program Algebra &amp; Subgraph Cuts<br/>analysis/Analyzer, Algebra, Dataflow, Fusion, Recompute"]
    P2["Step 2: Seed Generation &amp; Tactical Beam Expansion<br/>synthesis/Candidates, tactics/BeamSearch (default_registry)"]
    PR["Step 3: Analytical Pruning &amp; Diversity Selection<br/>search/Pruner (Capacity + estimates/Footprint &amp; Roofline)"]
    P3["Step 4: Subgraph Group Screening &amp; Cross-Cut Merges<br/>search/Search, Groups, runner/WorkerPool"]
    P4["Step 5: Bottleneck-Directed CEGAR Refinement<br/>search/Search, Surrogate, tactics/ (TacticTrigger::Cegar)"]
    P5["Step 6: Fast-Path Guard Confirmation, Verification &amp; Emission<br/>schedule/Guards, search/Verifier, schedule/Explainer, Emitter"]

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
2. **Build `HardwareProfile` & `HardwareModel`**: Loads an explicit profile JSON
   or probes the host/target (core topology, SIMD width, L1/L2/LLC sizes, GPU
   workgroup/warp/shared-memory limits, and hardware units such as `CUDA WMMA`,
   `x86 AMX`, `ARM SME2`, `Metal simdgroup_matrix`, `cp.async`, and atomics). On
   host-JIT runs, quick startup micro-benchmarks calibrate DRAM bandwidth,
   stencil throughput, intermediate allocation cost, and GPU kernel launch
   latency (quantized to quarter-octave steps for stability).
3. **Check SHA-256 disk cache**: Hashes the lowered pipeline structure, target,
   hardware profile, and options. On a hit, PGAS replays the cached
   `ScheduleTree` immediately in milliseconds.

______________________________________________________________________

### Step 1 — Program Algebra, Bounds & Subgraph Partitioning (`analysis/`)

1. **Target-free program graph (`analyze_program_graph`)**: Walks each `Func`
   and stage once to extract:
   - `StageAlgebra`: contractions (GEMM/conv), scatters (histograms), sequential
     recurrences (IIR scans), modular phase periods (e.g., Bayer `x % 2`), and
     associativity via `libHalide`'s own provers.
   - `AccessRelation` & `EdgeFootprint`: stride-1 axes, transposed reads,
     stencil spans, resampling ratios, data-dependent gathers, and `RVar`-to-dim
     bindings.
   - `root_bounds` & pyramid octaves from estimates and Halide `box_required`.
     Downstream passes never re-walk Halide IR ASTs.
2. **Hardware-aware partitioning (`partition_for_hardware`)**:
   - Marks `Fusion` cuts (`CutReason`: pipeline outputs, externs, multiscale
     pyramid octaves, histograms/scatters, sequential recurrences,
     data-dependent gathers, and large GPU partitions) to decompose large DAGs
     into independently manageable **subgraphs**.
   - Runs `RecomputeOrStore` to flag cheap/sparse producers that should inline
     rather than materialize full root buffers.
   - Optionally runs a downscaled `ProxyTrace` when a histogram/scatter lacks
     explicit bounds/estimates.

______________________________________________________________________

### Step 2 — Canonical Seeds & Tactical Beam Expansion (`synthesis/`, `tactics/`)

For each subgraph, `synthesis/Candidates::enumerate_subgraph_candidates`:

1. **Builds canonical root seeds**: Synthesizes a compact set of valid
   hardware-parametric root schedules using `synthesis/Tiling{CPU,GPU}` and
   `synthesis/Reduction{CPU,GPU}` (respecting any locked Funcs in `partial` /
   `refine` / `retarget` modes).
2. **Expands via `tactics/BeamSearch`**: Applies
   `TacticRegistry::default_registry()`
   (`TacticTrigger::Seed | TacticTrigger::GroupMerge`) in bounded analytical
   beam rounds. Each tactic composes the lock-respecting rewrite primitives in
   `synthesis/Rewrites` (`place_inline`, `place_compute_at`,
   `place_sliding_window`, `add_wrapper_in`, `add_clone_in`, `set_rfactor`,
   `set_stage_loops`, `set_storage_layout`, `set_loop_bindings`, etc.) and
   stamps a human-readable `TacticAttribution` rationale (`<Tactic>:<Variant>`):
   - `FuseSubgraph` — L1/L2 sliding rings, chunked deep stencil chains,
     `GPUShared` liveness packing, cascaded chains, `compute_with` sibling
     fusion & co-staging
   - `PlaceFunc` — `ComputeRoot` ↔ `ComputeAt` ↔ `ComputeInline` / LCA /
     hoisting
   - `SplitConsumers` — `.clone_in()` cone splitting for multi-consumer
     gather/recompute
   - `SchedulePyramid` — 4D `(z, c)` hoisting and CPU/GPU octave layout & blocks
   - `TileReduction` — GEMM/conv register tiles,
     `WMMA`/`AMX`/`SME2`/`simdgroup_matrix`, K-chunking
   - `ParallelizeReduction` — `.rfactor()`, `.atomic()`, `SelfWrapRoot`
     privatization, warp-lane atomics
   - `StageOperand` — `.in()`, `GPUShared`/`GPUSharedAsync`, register
     double-staging, coupled RVar cones
   - `TuneLoops` — cache blocking, GPU coarsening, sliding-ring folding,
     transpose-scan co-tiling, broadcast loop inversion
   - `ReorderStorage` — storage-order permutation and alignment for
     gather/scatter and cross-cut reuse
   - `TuneExecution` — `CUDAMaxRegisters`, `never_partition_all`, CPU prefetch,
     and `.specialize()` guards
3. **Legalizes every move (`synthesis/Legalize`)**: Enforces Halide's loop,
   anchor, wrapper-enclosure, GPU block/thread, and `allowed_directives`
   invariants before any candidate leaves Phase 2.

______________________________________________________________________

### Step 3 — Analytical Pruning & Archetype Diversity (`search/Pruner`, `estimates/`)

Before a single candidate is compiled, `search/Search` passes each subgraph's
raw pool into `search/Pruner::filter_and_rank_candidates`:

1. **Deduplicates** by `ScheduleTree::structural_hash()`.
2. **Checks hard constraints (`Footprint` + `Capacity`)**: Rejects schedules
   violating GPU shared-memory limits, workgroup thread limits, register
   pressure, user `memory_limit_bytes`, or CPU TLB thrashing (attempting
   non-mutating TLB repair on wide multi-channel stages). Falls back to
   soft-bounded ranking if hard rules reject everything.
3. **Scores with `Roofline`**: Estimates compute + memory lower-bound latency
   accounting for recomputation and consumer fanout.
4. **Selects top-$K$ diverse seeds** (`options.num_candidates`, default 24):
   Picks the best-scoring schedule from each structural archetype first (e.g.,
   shared-fused, inline-fused, register-tiled, multi-kernel) before filling
   remaining slots, so hardware screening tests genuinely distinct strategies.

______________________________________________________________________

### Step 4 — Group Screening & Cross-Cut Merges (`search/`, `runner/`)

1. **Isomorphic subgraph transfer**: Structurally identical subgraphs (common in
   multi-octave pyramids) share screening results instead of re-tuning from
   scratch.
2. **Parallel worker screening (`screen_subgraph_groups`)**: Compiles candidates
   in parallel across persistent `halide_profile_guided_worker --serve`
   processes and benchmarks each one sequentially (suspending other workers
   during timing to avoid CPU/GPU contention) with `Halide::Tools::benchmark`
   RunGen-equivalent timing. Multi-subgraph pipelines screen subgraphs in
   isolation, then graft per-subgraph winners into full-pipeline seeds.
3. **Cross-cut group merges (`merge_tactical_groups`)**: Runs
   `default_registry()` with `TacticTrigger::GroupMerge` to inline or fuse
   producers across soft subgraph cuts, caching unchanged fusion-group timings
   in `GroupEvaluator` and accepting only measured full-pipeline improvements.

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
   `TacticRegistry::default_registry()` with `TacticTrigger::Cegar`
   (`FuseSubgraph` sibling fusion, `ReorderStorage`, `TuneLoops`, `PlaceFunc`,
   `SplitConsumers`, `TuneExecution`), ranks the legalized moves with the online
   Roofline-regularized `SurrogateModel` (fitted to real measurements collected
   so far), compiles/benchmarks the top batch, and accepts only measured wins.

______________________________________________________________________

### Step 6 — Guard Confirmation, Equivalence & Emission (`schedule/`, `search/Verifier`)

1. **Fast-path guard confirmation (`guard_and_confirm`)**: Synthesizes runtime
   `.specialize(cond)` fast paths (keeping the general fallback intact) via
   `schedule/Guards`, times the guarded vs. unguarded winner head-to-head, and
   keeps the guarded tree only when it clears `specialize_min_speedup` (default
   ≥ 3%). By default PGAS emits only size-generalizing guards (alignment modulus
   `% 16 == 0` and small `<= 4` output channels); exact estimate equality guards
   (`ScalarEq`/`BufferDimEq`) are opt-in via `specialize_estimate_equality=1`.
   Any user-authored `.specialize()` / `.specialize_fail()` branches declared on
   a `Func` are preserved and scheduled automatically (with layout-aware loop
   ordering for unit-stride interleaved branches).
2. **Equivalence check (`Verifier`)**: Optionally compares the winning schedule
   against a reference schedule on synthetic inputs to verify numerical
   equivalence.
3. **Apply, explain, cache & emit (`schedule/Schedule`, `Explainer`, `Cache`,
   `Emitter`)**: Applies the winning `ScheduleTree` to the live `Pipeline`,
   records the exact executed directives in a `ScheduleExecutionLog`, annotates
   every `Func` with human-readable rationale + counterfactual diagnostics
   (`Explainer`), persists the winner in the SHA-256 disk cache, and emits a
   clean, standalone C++ `.schedule.h` file.
