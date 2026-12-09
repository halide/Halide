# Profile-Guided Autoscheduler (PGAS) — Implementation Progress & Roadmap

This document tracks the implementation status, empirical CPU and GPU benchmark
results across Halide's `apps/` suite, and the prioritized remaining roadmap for
`Halide::ProfileGuided` (`src/autoschedulers/profile_guided/`).

______________________________________________________________________

## 1. Executive Summary

`Halide::ProfileGuided` (`autoschedule_profileguided`) is a zero-training,
hardware-parametric, profile-guided autoscheduler for CPU and GPU Halide
pipelines. Unlike offline-trained cost-model autoschedulers (`Adams2019`,
`Anderson2021`), PGAS separates **legality and completeness** (via an algebraic
spanning grammar constrained by exact `libHalide` interval footprints and
hardware capacities) from **optimality** (via empirical `Target::Profile`
tournament search, an ephemeral online surrogate, and closed-loop CEGAR repair).

### Current Headline Status

- **Section 11 (2026-12) Update: Legacy search retirement, AST/`Target` firewall
  completion, Intel AMX & Apple Silicon `simdgroup_matrix` `MemoryType::Tile`
  support, and core `libHalide` Metal runtime/atomic upgrades.** Retired
  `SearchEngine::Legacy` and shrank `TournamentSearch.cpp` from `4,169` to `509`
  LOC on top of `SearchPipeline` + `TacticRegistry::cegar_registry()`; wired
  `TacticRegistry::default_registry()` into Phase 2 seeding and added Intel AMX
  (`x86_amx_tile` + `VNNISplitStorage`) and Apple Silicon `simdgroup_matrix`
  (`metal_simdgroup_8x8`) `MemoryType::Tile` lowering alongside `CUDA WMMA`;
  consolidated `ScheduleExplainer`, `SurrogateModel`, and `Pruner` onto
  `ScheduleState`; closed all remaining `.func.` and `Target::*` leaks across
  scheduling passes via `BoundsOracle`, `StageAlgebra`, and
  `HardwareCapabilities`; and upgraded core `libHalide` Metal
  (`src/runtime/metal.cpp` `MTLComputePipelineState` caching +
  `halide_reuse_device_allocations` buffer pooling, and
  `src/CodeGen_Metal_Dev.cpp` 32-bit `Atomic` + `simdgroup_matrix` lowering),
  lifting Apple M5 Max Metal GeoMean from **`1.270x` to `1.512x`** (`9/9`
  complete, `5/8` wins/ties including **`hist` `1.78x`**, **`camera_pipe`
  `0.42x → 0.65x`**, and **`local_laplacian` `0.32x → 0.60x`**) and CPU `hist`
  to **`1.26x`** (`0.443 ms` vs `0.553 ms` manual). See
  [Section 11](#11-legacy-retirement-asttarget-firewall-amxsimdgroup-tiles--metal-runtimecodegen-2026-12).

- **Section 10 (2026-12) Update: Approach 4 architecture decoupling, WMMA
  `MemoryType::Tile` codegen, measured DRAM bandwidth, and promotion of
  `search.engine = "groups"` to default.** Decoupled PGAS into four testable
  layers ([`ARCHITECTURE_REVIEW.md`](ARCHITECTURE_REVIEW.md),
  [`APPROACH_4_DESIGN.md`](APPROACH_4_DESIGN.md)): target-free `ProgramAlgebra`
  (`AccessRelation::compose`/`unify`, `StageAlgebra` `IRMatcher`s), declarative
  `HardwareModel` + `TargetDirective`s (including end-to-end `CUDA sm_80`
  `MemoryType::Tile` `wmma.mma` Tensor Core lowering), unified `ScheduleState`
  loop/footprint/`GPUShared`-arena oracle, two-level `PrimitiveRewrites` +
  `Tactics` (`TacticRegistry`), extracted `EquivalenceVerifier`, and
  pre-lowering group-hash `MemoizedGroupEvaluator` + `SearchPipeline`. Added
  `sustained_dram_bandwidth_gbps` (`~345 GB/s` M5 Max CPU, `~447 GB/s` Metal)
  decoupled via `CostModelParams`, fixed duplicate `SplitCone` grafting in
  `graft_subgraph_schedules`, and promoted `search.engine = "groups"` to default
  after sequential 4-round ABBA sweeps beat `legacy` on CPU (`0.835x` vs
  `0.785x` GeoMean, `4/9` wins over handwritten including **`hist` `1.03x`**
  \[`0.510 ms` vs `0.526 ms`\] and **`bilateral_grid` `1.01x`** \[`1.397 ms` vs
  `1.405 ms`\]) and matched Metal GPU parity (`9/9` complete, `1.270x` GeoMean
  vs handwritten). See
  [Section 10](#10-approach-4-architecture-decoupling-wmma-tiles--groups-promotion-2026-12).

- **Section 9 (2026-12) Update: module/`FuncGraph` naming cleanup, M5 CPU/Metal
  upgrades, ARM `SME2`, and `search.engine=groups|legacy`.** Renamed core
  modules (`Analyzer`, `Fusion`, `Pruner`, `Candidates`, `Helpers`, `Legality`,
  `Placement`, `Reduction`, `Tiling`) and `FuncGraph*` types; added live macOS
  `MTLDevice` + 48 MiB SLC probing, Darwin `kqueue(EVFILT_PROC)` parent-exit
  cleanup, and XNU `phys_footprint` memory caps; extended `RecomputeOrStore` to
  GPU/SLC with topological liveness-interval `GPUShared` accounting and
  capacity-driven Metal partitioning (`camera_pipe` Metal
  **`0.13x → 0.41–0.44x`**, `nl_means` Metal **`0.72x → 0.76–0.78x`**,
  `bilateral_grid` Metal **`1.50x`** via explicit-consumer `SelfWrapRoot`);
  resolved M5 CPU `4x5x1` 20-register NEON contraction blockers (`conv_layer`
  CPU **`0.66x → 0.93x`**) and added vectorized scanline `SplitCone` (`hist` CPU
  **`0.39x → 0.82–0.83x`**) plus ARM `SME2` `.sme_streaming()` candidates; and
  implemented GPU `group_additivity`, per-group hardware bottleneck attribution,
  and `search.engine=groups|legacy` (`bilateral_grid` CPU **`0.92x`**, `hist`
  CPU **`0.82x`**). See
  [Section 9](#9-module-naming-simplification-m5-cpumetal-upgrades--groups-engine-2026-12).

- **Section 8 (2026-12) Update: macOS / Apple M5 Max port.** All 6 CTests pass
  on macOS. Fixed the Apple core-class probe (M5 Max "Super" + "Performance"
  cores were treated as 6 P + 12 E, so PGAS planned for 6 of 18 threads), the
  SME streaming width taken as the SIMD width (512 instead of 128-bit NEON), the
  Metal GPU core count (12 estimated, 40 actual), Metal atomics (`hist` failed
  to build), and warm-cache misses on ARM targets. CPU GeoMean vs handwritten
  **`0.820x` → `0.944x`** (17/17, 6 wins); Metal **`1.237x`** (17/17, 11 wins).
  Profiles for this machine are in [`../targets/`](../targets). A follow-up
  fixed IIR scans on 128-byte cache lines (`iir_blur` 1.19x → 1.44x): CPU
  GeoMean **`0.986x`** (7 wins). See
  [Section 8](#8-macos--apple-m5-max-port-2026-12).

- **Section 7.6 (2026-12) Update**: a recompute-or-store cost model
  (`RecomputeOrStore`, measured allocation cost and stencil throughput) inlines
  shared intermediates that are cheaper to recompute than to allocate and store.
  CPU GeoMean **`0.809x` → `0.881x`** vs handwritten (17/17 complete, 6 wins);
  `local_laplacian` **0.31x → 0.99x**, `interpolate` 0.48x → 0.71x. See
  [Section 7.6](#76-recompute-or-store-recomputeorstore).

- **Section 7 (2026-12) Update**: fresh CPU baseline **`0.809x`** GeoMean vs
  handwritten (5/17 wins); per-app roofline targets (`scripts/ceilings.py`) show
  2x is physically unreachable on `simple_blur` and `unsharp` (handwritten
  already at the DRAM roofline) and reachable elsewhere. Remaining gaps are
  structural (whole-subgraph templates, 5–28 s compiles); the plan is
  group-and-measure search (DESIGN.md Decision 12). Spike G1 groundwork, the
  `interface_facts` generator switch, and per-`Func` schedule explanations
  landed; see
  [Section 7](#7-gap-analysis-and-group-and-measure-groundwork-2026-12).

- **Section 6 (2026-12) Update**: Spikes S1 (No-Go) and S3 (Go) ran; a
  compile-throughput and measurement-fidelity pass replaced the worker layer
  with a persistent parallel pool and made the harness time what `RunGen` times.
  Re-measured sweeps (`manual` vs. `pgas`, 30 s budget): **CPU `0.699x`** and
  **GPU `0.609x`** GeoMean vs. handwritten (`34/34` complete). The v2 figures
  below were ranked on under-sized harness inputs for some apps; see
  [Section 6.3](#63-results-2026-12). Follow-up: stale `bound_extent` fix, 0.5 s
  GPU timing window (`bgu` GPU 0.45x → 0.87x), and interleaved ABBA evaluation;
  paired GeoMean **CPU `0.668x`**, **GPU `0.638x`**, with search-to-search
  variance on compile-bound apps now the largest remaining noise source. Second
  follow-up: memoized footprint queries (Phase 2 8.6 s → 1.5 s on `bgu` CPU),
  target-dependent compile-worker count, and an upstream `FuseGPUThreadLoops`
  fix; paired GeoMean **CPU `0.719x`**, **GPU `0.651x`** (`bgu` GPU `0.97x`).
  Third follow-up: fixed `WorkerPool` suspension-time compile accounting, raised
  `skew_max_subgraphs` (`24 → 64`), and capped GPU upsample chains at `<= 2`
  octaves (`FusionDP`); paired GeoMean **CPU `0.725x`**, **GPU `0.691x`**
  (`interpolate` GPU `0.41x → 0.59x`, `lens_blur` GPU `0.17x → 0.30x`,
  `local_laplacian` GPU `0.44x → 0.51x`). Fourth follow-up: ran Spike S2 (No-Go;
  item 3 dropped), fixed `.prefetch()` on `ComputeAt` stages (`local_laplacian`
  CPU `1,831.79 → 55.66 ms` at 60 s) and cross-subgraph isolated-helper
  remapping (`lens_blur` GPU `sg_5` `28.09 → 1.71 s`), unified placement staging
  into `VirtualStageSpec` with v2 JSON (item 6 done), and removed unused
  `TuningConfig` keys (item 8 done); v9 validation sweeps measure **CPU
  `0.663x`** (6/17 wins), **GPU `0.679x`** (3/17 wins; `bgu` GPU `1.03x`). Fifth
  follow-up: implemented general items 1–4 (direct-edge TLB footprint queries &
  coarse single-consumer fusion, work-conserving zero-halo fusion & trailing
  small-channel ordering + Phase 3a fast-path guards, GPU two-level
  `GPUShared -> Register` N-D `.in().in()` staging & small-channel unrolling
  with coarsening, and CPU outer task-count slack refinement) plus expanded unit
  tests across `RuleHelpers`, `AnalyticalPruner`, `DAGAnalyzer`,
  `ScheduleCache`, and `TournamentSearch`; v10 sweeps reach **CPU `0.730x`**
  (6/17 wins; `bgu` `0.28x → 0.49x`, `depthwise_separable_conv` `0.24x → 0.57x`)
  and **GPU `0.701x`** (3/17 wins; `compositing` `2.78x`, `bilateral_grid`
  `0.39x → 0.57x`, `local_laplacian` `0.52x → 0.56x`, `bgu` `1.06x`).

- **End-to-End Reliability (`34/34 = 100%`)**: Across all **17 CPU** and **17
  GPU** autoschedulable `apps/` pipelines, PGAS is the **only** autoscheduler to
  compile, verify, and execute **34/34 (100%)** without lowering crashes,
  out-of-memory failures, or beam-search timeouts (`Adams2019`: 15/17 CPU;
  `Anderson2021`: 13/17 GPU; `Li2018`: 15/17 CPU, 16/17 GPU).

- **CPU Performance Baseline (5-Module PGAS v2 — Outperforming `Adams2019`,
  `Mullapudi2016`, and `Li2018` Outright, Beating Handwritten on `7/17` Apps)**:
  Across all 17 CPU pipelines, PGAS achieves:

  - **`8.011x` GeoMean** vs. `Li2018` (**15/15 wins** — 100% win rate, up from
    `7.356x`, peaking at **`97.04x`** on `compositing`).
  - **`1.991x` GeoMean** vs. `Mullapudi2016` (**13/17 wins**, up **`+13.0%`**
    from `1.762x` and **`2.08x`** from `0.959x`).
  - **`1.102x` GeoMean** vs. `Adams2019` (**outright victory over
    offline-trained `Adams2019` neural weights** with zero training data —
    **7/15 wins/ties** \[`compositing` **`11.37x`**, `camera_pipe` **`2.21x`**,
    `depthwise_separable_conv` **`2.11x`**, `hist` **`1.30x`**, `harris`
    **`1.15x`**, `simple_blur` **`1.12x`**, `unsharp` **`1.04x`**\] + **2
    complex multi-scale apps** \[`lens_blur`, `local_laplacian`\] where
    `Adams2019` times out or crashes).
  - **`0.752x` GeoMean** vs. handwritten schedules (up **`+13.3%`** from
    `0.664x` and **`3.43x`** from `0.219x` initial, with worst-case tail raised
    from `0.23x` to **`0.35x`**), **outperforming handwritten schedules on
    `7/17` CPU apps**: `compositing` **`1.66x`** (`0.300 ms` vs. `0.498 ms`),
    `conv_layer` **`1.27x`** (`16.926 ms` vs. `21.451 ms`), `harris` **`1.16x`**
    (`1.177 ms` vs. `1.362 ms`), `simple_blur` **`1.16x`** (`4.915 ms` vs.
    `5.693 ms`), `unsharp` **`1.10x`** (`3.901 ms` vs. `4.303 ms`), `max_filter`
    **`1.08x`** (`87.507 ms` vs. `94.852 ms`), and `iir_blur` **`1.01x`**
    (`14.245 ms` vs. `14.355 ms`), plus `nl_means` **`0.88x`** and
    `depthwise_separable_conv` **`2.30x` faster** (`0.524 ms -> 0.228 ms`).

- **GPU Performance Baseline (5-Module PGAS v2 — `2.19x` Handwritten Win,
  `3.788x` Over `Li2018`, & `1.779x` Over `Anderson2021`)**: On CUDA
  (`RTX 3070 Ti`), PGAS achieves **`3.788x` GeoMean** vs. `Li2018` (**16/16
  wins** — 100% win rate, up **`+22.4%`** from `3.094x`), **`1.779x` GeoMean**
  vs. `Anderson2021` (up **`+28.2%`** from `1.388x`, winning on **9/13** shared
  pipelines \[`conv_layer` **`5.17x`**, `iir_blur` **`4.91x`**, `cuda_mat_mul`
  **`4.01x`**, `compositing` **`3.21x`**, `bilateral_grid` **`2.51x`**,
  `unsharp` **`1.96x`**, `hist` **`1.42x`**, `interpolate` **`1.34x`**, `harris`
  **`1.22x`**\] while succeeding on all 4 pipelines \[`bgu`, `lens_blur`,
  `local_laplacian`, `nl_means`\] where `Anderson2021` crashes or times out),
  and **`0.580x` GeoMean** vs. handwritten schedules (up **`+19.8%`** from
  `0.484x` and **`3.67x`** from `0.158x` initial), highlighted by
  **`compositing` GPU `2.19x` faster than handwritten** (`0.211 ms` vs.
  `0.462 ms`), **`iir_blur` GPU `1.61x` faster than handwritten** (`1.355 ms`
  vs. `2.187 ms`), `stencil_chain` **`0.97x`**, `conv_layer` **`0.93x`**
  (**`3.91x` faster**: `4.148 ms -> 1.060 ms`), `unsharp` **`0.92x`** (**`2.16x`
  faster**: `0.499 ms -> 0.231 ms`), `bgu` **`0.85x`**, and `cuda_mat_mul`
  **`0.77x`–`0.90x`** (**`2.73x` faster**: `0.681 ms -> 0.249 ms`).

- **Verification & Test Suite (`6/6` C++ CTests + Python Bindings + CI)**: Unit
  tests (`profile_guided_test_units`), randomized 1D–5D DAG fuzzer
  (`profile_guided_test_fuzz`), end-to-end JIT/partial/recursive plugin tests
  (`profile_guided_test_end_to_end`), multi-backend GPU codegen & live-device
  equivalence test (`profile_guided_test_gpu` across `OpenCL`, `Metal`,
  `Vulkan`, `D3D12Compute`, `WebGPU`, and `CUDA`), Python bindings test
  (`test/autoschedulers/profile_guided/test.py`), AOT `RunGen` demo
  (`profile_guided_demo_rungen`), and `.schedule.h` C++ round-trip verification
  (`profile_guided_roundtrip_rungen`) all pass cleanly.

______________________________________________________________________

## 2. Completed Milestones

01. **Core 6-Phase PGAS Architecture & Tooling**:

    - `HardwareProfile` (`HardwareProfile.h/.cpp`) host CPU/CUDA prober and JSON
      serialization backed by standalone RFC 8259 `JsonParser`.
    - Externalized JSON configuration (`TuningConfig.h/.cpp`,
      `default_config.json`) via `autoscheduler.config=<path>`.
    - `DAGAnalyzer` & `TraceAnalyzer` for static topological/motif analysis,
      symbolic stride-1 and rational Jacobian ($p/q$) discovery, and
      pyramid-safe single-pass proxy tracing.
    - `SandboxedRunner` + `halide_profile_guided_worker` out-of-process
      crash/OOM/timeout isolation (Windows JobObject / POSIX `rlimit`),
      `ProfilerScope` in-process runner, and `RemoteHook` AOT cross-target
      runner.
    - Deterministic structural IR + topology SHA-256 disk cache
      (`ScheduleCache.h/.cpp`, `Sha256Hasher.h/.cpp`) and standalone C++
      `.schedule.h` code generator (`ScheduleEmitter.h/.cpp`).

02. **Algebraic Spanning Grammar & Constraint Satisfaction (`Rule*`,
    `AnalyticalPruner`)**:

    - Eliminated hardcoded tile/channel/hop heuristics in favor of split factors
      synthesized from IR extent divisors, natural SIMD multiples, cache-line /
      page / L1 / L2 / core-wave boundaries, power-of-two brackets, and rational
      resampling denominators $q$.
    - Full Producer–Consumer Dominance Lattice (`AllRoot`, `OuterTileComputeAt`,
      `SlidingRing`, `InnerSubtileComputeAt`, `ComputeInline`) governed by exact
      transitive `Internal::box_required` working-set propagation across inlined
      intermediate chains and gather-amplification guards.
    - Symbolic stride-1 axis promotion, 2D L1 cache-line transpose blocking,
      cache-line-aligned strip parallelization on sequential recurrences and
      scatter updates (preventing multi-core false sharing), parallelism-deficit
      `.rfactor()`, and live-SSA register unroll bounds.

03. **Online Ephemeral `SurrogateModel` & Closed-Loop CEGAR (`SurrogateModel`,
    `TournamentSearch`)**:

    - Renamed and expanded `SurrogateModel` (`SurrogateModel.h/.cpp`) supporting
      four selectable modes (`autoscheduler.config` `search.surrogate_mode`):
      `LinearNNLS` ($w_i = 1/y_i^2$, $D = \\text{diag}(\\beta_0^{-1})$,
      $\\lambda \\propto 1/N$), `RooflineMax` (piecewise-linear bottleneck
      overlap), `PairwiseRank` (within-`Func` squared-hinge ranking), and
      `Hybrid` (adding a per-stage 4D Matérn-5/2 Cholesky Gaussian Process with
      Expected Improvement).
    - Phase 4 Counterexample-Guided Schedule Repair (CEGAR) diagnosing profiler
      telemetry anomalies: low thread utilization (Symptom A), scalarization /
      register pressure (Symptom B), and memory/TLB stalls (Symptom C).

04. **Four-Layer `libHalide` Legality Alignment & DAG Fuzzing**:

    - Direct delegation to `Function::can_be_inlined()`,
      `Internal::can_parallelize_rvar()`, `Internal::prove_associativity()`, and
      `Internal::box_required()`.
    - Structural loop/LCA simulation (`RuleLegality`), static CSP + runtime
      worker memory/watchdog enforcement, Phase 5 numerical equivalence
      verification, and randomized 1D–5D prime-extent DAG fuzzing
      (`test/autoschedulers/profile_guided/test_fuzz.cpp`).

05. **Partial Schedules, Recursive Refinement ($\\text{PGAS}^k$), & Hardware
    Retargeting**:

    - `ScheduleTree::lift_from_pipeline` + per-stage `ScheduleLock` bitmasks +
      `reset_pipeline_schedules_in_place` supporting
      `autoscheduler.mode=auto|full|partial|refine|retarget`.

06. **Canonical JSON `ScheduleTree` Persistence, Fully Externalized Rule
    Thresholds, & Roadmap Sections 4.1–4.5**:

    - Canonical RFC 8259 JSON serialization for `ScheduleTree`
      (`ScheduleTree::to_json`, `parse_json`, `load_from_json_file`,
      `save_to_json_file`) with zero-compile `<1 ms` replay via
      `autoscheduler.schedule_in` / `autoscheduler.schedule_out` alongside
      `.schedule.h` C++ emission.
    - Externalized all tunable DAG, grammar, analytical pruner, and search
      thresholds into `TuningConfig` and `default_config.json` (eliminating
      hardcoded rule literals).
    - Completed modular subroutine refactoring and all five structural roadmap
      items (Sections 4.1–4.5 below): `RVar` producer slice fusion, L1/L2
      sliding-segment checkpointing with explicit `.fold_storage`, 2D/3D
      register-blocked contraction micro-kernels with `GPUShared` `RVar` /
      `Func::in()` staging, work-reducing sparse-domain inlining & small-grid
      `GPUBlock` sizing, and multi-backend GPU / Python / CI integration.

07. **Nine Domain-Independent Algebraic Invariants & OS/ABI Thread Stack
    Budgeting**:

    - Implemented and unit-tested all nine domain-independent compiler
      invariants (Section 4.6 below): (1) $\\Delta\\text{box} = 0$
      invariance-point hoisting, (2) uniform `.in()` edge staging &
      `MemoryType::Register` block accumulator promotion, (3) pure byte-capacity
      residency across L1/L2/registers/stack, (4) variance-guided `Var`/`RVar`
      commutation & I-cache-bounded unrolling, (5) guarded `.specialize()` fast
      paths, (6) `Func::clone_in()` asymmetric consumer-cone splitting, (7)
      coprime storage-stride padding for GPU shared banks & L1D cache sets, (8)
      hardware-parametric vectorized cooperative staging & `GPULane` warp
      mapping, and (9) multi-tap boundary-clamp wrapper amortization.
    - Added OS/ABI per-thread stack probing and defaults
      (`core_topology.thread_stack_bytes` + `stack_thread_fraction`), profiler
      dangling-instance cleanup (`ScopedProfilerCleanup`), exact input-bounds
      preservation in `TraceAnalyzer`, and uniform `.never_partition_all()`
      across all GPU kernel stages.

08. **Extensions 1–5 (Operand Reuse Matrix, Modular Phase / Narrow SIMD,
    Finite-Difference Sublinear Brick Staging, Hardware Software Pipelining, &
    Parallel Wave Micro-Compilation)**:

    - Implemented and unit-tested all five domain-independent compiler
      extensions (Section 4.8 below): (1) pure-axis $\\times$ `RVar`-operand
      reuse-matrix axis selection, internal `storage_order` permutation, and
      two-level `.in().in()` register vector load staging
      (`depthwise_separable_conv` CPU **`2.65x`** & GPU **`1.33x`**,
      `conv_layer` CPU **`1.18x`**); (2) AST modular phase-period inner
      unrolling ($P_d = \\operatorname{lcm}$) and narrow-integer SIMD lane
      widening (`harris` CPU **`1.18x`** beating handwritten at **`1.09x`**);
      (3) `[32, 128]` symbolic finite-difference sublinear brick staging across
      subgraphs (`bgu` GPU **`24.75x`** \[`17.48 ms -> 0.71 ms`\], `interpolate`
      GPU **`1.40x`**, `bilateral_grid` GPU **`1.39x`**); (4)
      `MemoryType::GPUSharedAsync` (`cp.async` on `sm_80+`), strictly guarded
      CPU `.async()` & `.prefetch()`, and CUDA `.gpu_max_registers()` occupancy
      sweep (`lens_blur` GPU **`1.44x`**, `nl_means` GPU **`1.13x`**,
      `local_laplacian` GPU **`1.13x`**); and (5) synthetic-boundary isolated
      subgraph `.hlpipe` micro-compilation + two-phase `READY`/`GO` parallel
      wave compilation with strictly sequential timing (`bgu` CPU cold tune
      `69.3s -> 55.9s`).
    - Fixed duplicate-name `$N` `Func` wrapper misclassification in
      `DAGAnalyzer` (`is_raw_image_wrapper` via `Call::Image`), unlocking
      `.fold_storage` on user `Func`s sharing names (`nl_means`,
      `local_laplacian`).

09. **Consolidation onto The Five Universal Scheduling Laws (`StageMotif`
    Elimination & Contraction/Scanline Unification)**:

    - Deleted `enum class StageMotif` and all motif-branching code across PGAS,
      unifying all 19 rules into **Five Universal Scheduling Laws** (Section 4.9
      below): (1) Memory Placement & Staging Law (including orthogonal
      contraction panel reload Roofline accounting), (2) Loop Tiling & Vector
      Lane Law (fixing GPU block-register `(cx, cy)` tile matching on Stage 1
      updates and supporting `preferred_reuse_lane_dim == 0` on `conv_layer`),
      (3) Constant-Folding Unroll Law (`Call::mux` & `Select` `RVar`
      branch-factor folding), (4) Storage Layout & Ring Overlap Law (1-scanline
      `ComputeAt(yi)` for zero-vertical-overlap horizontal stages
      \[`camera_pipe` CPU **`2.71x`**\], co-staged `.in()`
      `compute_with_peer_func`, and `StoreAtComputeAt` sibling `compute_with`),
      and (5) Composable Rewrite & Single-Oracle Search Law (`FuseSiblings`,
      `AlignStorage`, and Pareto schedule crossover).

10. **Super-Handwritten Capabilities 1–5 & Structured Decision Diagnostics
    (`DecisionLog`)**:

    - Implemented and validated all five $>2\\times$ capabilities (Section 4.10
      below): (1) Smart Cut Cloning (`CloneInSpec::anchor_func` across
      `ComputeInline` chains, `CloneSoftCut`/`CloneSoftCutInline` soft-cut
      dissolution) & `RVar`-bound pure-slice `bound_extents`; (2) 128-bit
      adaptive `GPUShared` `.in()` staging, two-level stencil `.in().in()`, and
      vectorized coarsened GPU stores (`compositing` GPU **`2.39x` faster than
      handwritten**, `compositing` CPU **`7.35x` faster**); (3) modulus/equality
      `DimSpecializationSpec` and `.never_partition_all()` clean-loop rewrites;
      (4) coalesced 1D row-histogram `GPULane` atomics (`hist` GPU **`2.38x`
      faster**), non-faulting CPU `.prefetch()`, and 3D/4D `AnalyticalPruner`
      footprint fixes unlocking `.gpu_max_registers()`; and (5) `DecisionLog`
      (`autoscheduler.report_out=<path.json>` and tiered
      `HL_DEBUG_AUTOSCHEDULE=1|2`), isolated sub-pipeline `"$N"` stand-in fixes,
      and single-candidate wave watchdog budget fixes.

11. **Five-Module PGAS v2 Architecture (`ScheduleGraph`, `FusionDP`,
    `TensorTiler`, `IsoSearch`, `GuardSynthesizer`)**:

    - Implemented five clean, domain-independent compiler modules (Section 4.11
      below): (1) `ScheduleGraph` virtual staging IR (`WrapEdge`,
      `SelfWrapRoot`, `SplitCone`, `FactorReduction`); (2) `FusionDP` Roofline
      DP cut/trapezoid/gather-halo solver with spatially-pure 3D/4D scatter
      fusion and multi-octave slice-pyramid cuts (`lens_blur` CPU **`1.60x`
      faster**: `30.41 ms -> 19.01 ms`, `local_laplacian` CPU **`1.36x`
      faster**: `78.10 ms -> 57.22 ms`); (3) `TensorTiler` rank-agnostic 4-tier
      multi-warp / 1-warp `GPULane` contraction tiler and 3D CPU channel-first
      micro-tiler (`conv_layer` GPU **`3.91x` faster**: `4.148 ms -> 1.060 ms`,
      `cuda_mat_mul` GPU **`2.73x` faster**: `0.681 ms -> 0.249 ms`,
      `depthwise_separable_conv` CPU **`2.30x` faster**: `0.524 ms -> 0.228 ms`,
      `iir_blur` GPU **`2.22x` faster**: `3.007 ms -> 1.355 ms` \[**`1.61x`**
      over handwritten!\]); (4) `IsoSearch` subgraph isomorphism grouping, ASHA
      rung budgeting, and zero-profiler GPU / single-subgraph exact wall-clock
      scoring; and (5) `GuardSynthesizer` post-search conjunctive
      `.specialize()` fast-path emission.

______________________________________________________________________

## 3. Benchmark Results Across `apps/`

These are the v2 sweeps, kept for history; some apps were ranked on under-sized
harness inputs (Section 6.3). Current CPU figures are in
[Section 7.6](#76-recompute-or-store-recomputeorstore) (`0.881x` GeoMean vs
handwritten).

All benchmarks were compiled ahead-of-time via `scripts/eval_apps.py` and
executed strictly sequentially via `RunGenMain` (`--benchmarks=all`).

### 3.1 CPU Full Sweep (`x86-64-windows` — AMD Ryzen 9 5950X, 16C/32T AVX2)

| App                        | Manual (ms) | Mullapudi2016 (ms) | Li2018 (ms) | Adams2019 (ms) |  PGAS (ms) | PGAS vs Manual | PGAS vs Mullapudi | PGAS vs Li2018 | PGAS vs Adams2019 | Cold Tune (s) | Warm Hit (ms) | Status                 |
| :------------------------- | ----------: | -----------------: | ----------: | -------------: | ---------: | -------------: | ----------------: | -------------: | ----------------: | ------------: | ------------: | :--------------------- |
| `bgu`                      |       9.965 |             29.130 |     279.616 |          6.525 | **22.519** |          0.44x |         **1.29x** |     **12.42x** |             0.29x |         57.85 |           N/A | ok                     |
| `bilateral_grid`           |       3.269 |              2.748 |        FAIL |          2.509 |  **5.160** |          0.63x |             0.53x |            N/A |             0.49x |         31.48 |        1071.0 | `run_fail:li2018`      |
| `camera_pipe`              |       0.818 |              6.391 |      50.394 |          3.396 |  **1.539** |          0.53x |         **4.15x** |     **32.75x** |         **2.21x** |         56.81 |           N/A | ok                     |
| `compositing`              |       0.498 |              6.122 |      29.144 |          3.414 |  **0.300** |      **1.66x** |        **20.38x** |     **97.04x** |        **11.37x** |         42.19 |        2716.1 | ok                     |
| `conv_layer`               |      21.451 |             31.340 |      64.281 |         15.354 | **16.926** |      **1.27x** |         **1.85x** |      **3.80x** |         **0.91x** |         21.53 |         383.4 | ok                     |
| `depthwise_separable_conv` |       0.148 |              3.710 |       6.422 |          0.480 |  **0.228** |          0.65x |        **16.28x** |     **28.19x** |         **2.11x** |         37.65 |        4442.3 | ok                     |
| `harris`                   |       1.362 |              4.130 |      34.239 |          1.356 |  **1.177** |      **1.16x** |         **3.51x** |     **29.08x** |         **1.15x** |         31.75 |         635.0 | ok                     |
| `hist`                     |       1.781 |              6.717 |      21.250 |          3.559 |  **2.745** |          0.65x |         **2.45x** |      **7.74x** |         **1.30x** |         26.64 |         452.7 | ok                     |
| `iir_blur`                 |      14.355 |             42.725 |      78.895 |         12.625 | **14.245** |      **1.01x** |         **3.00x** |      **5.54x** |         **0.89x** |         22.89 |         390.2 | ok                     |
| `interpolate`              |      11.237 |             19.124 |      61.305 |         21.750 | **31.607** |          0.36x |             0.61x |      **1.94x** |             0.69x |         48.29 |           N/A | ok                     |
| `lens_blur`                |       6.733 |             12.087 |      41.086 |        TIMEOUT | **19.015** |          0.35x |             0.64x |      **2.16x** |               N/A |         50.59 |           N/A | `timeout:adams2019`    |
| `local_laplacian`          |      23.964 |             39.694 |     141.377 |           FAIL | **57.223** |          0.42x |             0.69x |      **2.47x** |               N/A |         65.61 |           N/A | `build_fail:adams2019` |
| `max_filter`               |      94.852 |            135.029 |     247.186 |         81.664 | **87.507** |      **1.08x** |         **1.54x** |      **2.82x** |         **0.93x** |         34.65 |        2556.1 | ok                     |
| `nl_means`                 |      41.317 |            103.755 |        FAIL |         30.589 | **47.024** |      **0.88x** |         **2.21x** |            N/A |             0.65x |         38.20 |        4937.3 | `run_fail:li2018`      |
| `simple_blur`              |       5.693 |              7.045 |      20.896 |          5.528 |  **4.915** |      **1.16x** |         **1.43x** |      **4.25x** |         **1.12x** |         38.56 |        4708.0 | ok                     |
| `stencil_chain`            |       6.997 |              9.577 |      80.824 |          8.670 |  **8.805** |          0.79x |         **1.09x** |      **9.18x** |         **0.98x** |         39.90 |           N/A | ok                     |
| `unsharp`                  |       4.303 |              7.399 |      23.321 |          4.046 |  **3.901** |      **1.10x** |         **1.90x** |      **5.98x** |         **1.04x** |         35.41 |        2330.0 | ok                     |
| **Completion / GeoMean**   |   **17/17** |          **17/17** |   **15/17** |      **15/17** |  **17/17** |     **0.752x** |        **1.991x** |     **8.011x** |        **1.102x** |             — |             — | **7/17 > Manual!**     |

### 3.2 GPU Full Sweep (`host-cuda-cuda_capability_80` — NVIDIA GeForce RTX 3070 Ti)

| App                        | Manual (ms) | Li2018 (ms) | Anderson2021 (ms) |  PGAS (ms) | PGAS vs Manual | PGAS vs Li2018 | PGAS vs Anderson2021 | Cold Tune (s) | Warm Hit (ms) | Status                                    |
| :------------------------- | ----------: | ----------: | ----------------: | ---------: | -------------: | -------------: | -------------------: | ------------: | ------------: | :---------------------------------------- |
| `bgu`                      |       0.584 |      16.204 |           TIMEOUT |  **0.684** |      **0.85x** |     **23.70x** |                  N/A |         36.68 |        3085.8 | `timeout:anderson2021`                    |
| `bilateral_grid`           |       0.279 |       0.907 |             2.117 |  **0.842** |          0.33x |      **1.08x** |            **2.51x** |         31.93 |        1450.9 | ok                                        |
| `camera_pipe`              |       0.457 |       2.067 |             1.121 |  **1.220** |          0.37x |      **1.69x** |            **0.92x** |         43.70 |           N/A | ok                                        |
| `compositing`              |       0.462 |       1.458 |             0.678 |  **0.211** |      **2.19x** |      **6.90x** |            **3.21x** |         32.52 |        1516.8 | ok                                        |
| `conv_layer`               |       0.986 |      16.308 |             5.479 |  **1.060** |      **0.93x** |     **15.38x** |            **5.17x** |         25.71 |         780.5 | ok                                        |
| `cuda_mat_mul`             |       0.192 |       2.408 |             0.998 |  **0.249** |      **0.77x** |      **9.68x** |            **4.01x** |         24.85 |         632.1 | ok                                        |
| `depthwise_separable_conv` |       0.046 |       0.522 |             0.274 |  **0.290** |          0.16x |      **1.80x** |            **0.94x** |         32.63 |        2144.7 | ok                                        |
| `harris`                   |       0.129 |       0.749 |             0.355 |  **0.292** |          0.44x |      **2.56x** |            **1.22x** |         31.85 |        1134.3 | ok                                        |
| `hist`                     |       0.359 |       2.971 |             0.821 |  **0.578** |      **0.62x** |      **5.14x** |            **1.42x** |         31.35 |         922.2 | ok                                        |
| `iir_blur`                 |       2.187 |       2.565 |             6.645 |  **1.355** |      **1.61x** |      **1.89x** |            **4.91x** |         19.09 |         464.8 | ok                                        |
| `interpolate`              |       0.545 |       4.487 |             1.881 |  **1.406** |          0.39x |      **3.19x** |            **1.34x** |         42.02 |           N/A | ok                                        |
| `lens_blur`                |       0.464 |       9.435 |           TIMEOUT |  **2.744** |          0.17x |      **3.44x** |                  N/A |         59.14 |           N/A | `timeout:anderson2021`                    |
| `local_laplacian`          |       1.287 |      18.083 |           TIMEOUT |  **2.852** |      **0.45x** |      **6.34x** |                  N/A |         48.03 |           N/A | `timeout:anderson2021`                    |
| `max_filter`               |       6.998 |      20.163 |             7.043 | **11.255** |      **0.62x** |      **1.79x** |                0.63x |         31.23 |        1293.9 | ok                                        |
| `nl_means`                 |      10.158 |        FAIL |              FAIL | **20.563** |      **0.49x** |            N/A |                  N/A |         33.89 |        2214.6 | `run_fail:li2018,build_fail:anderson2021` |
| `stencil_chain`            |       1.379 |       2.994 |             1.262 |  **1.422** |      **0.97x** |      **2.11x** |            **0.89x** |         42.19 |           N/A | ok                                        |
| `unsharp`                  |       0.213 |       0.792 |             0.453 |  **0.231** |      **0.92x** |      **3.43x** |            **1.96x** |         32.42 |        1676.8 | ok                                        |
| **Completion / GeoMean**   |   **17/17** |   **16/17** |         **13/17** |  **17/17** |     **0.580x** |     **3.788x** |           **1.779x** |             — |             — | **1.779x vs Anderson!**                   |

### 3.3 Progression Across Baseline Sweeps (9 Invariants $\\rightarrow$ 5 Laws $\\rightarrow$ 2x Capabilities $\\rightarrow$ 5-Module PGAS v2)

| Metric / App                    | CPU 9-Inv | CPU 5-Laws | CPU 2x-Cap | CPU PGAS v2 |    v2 Step | GPU 9-Inv | GPU 5-Laws | GPU 2x-Cap | GPU PGAS v2 |    v2 Step |
| :------------------------------ | --------: | ---------: | ---------: | ----------: | ---------: | --------: | ---------: | ---------: | ----------: | ---------: |
| **Completion Reliability**      |     17/17 |      17/17 |      17/17 |   **17/17** |        0.0 |     17/17 |      17/17 |      17/17 |   **17/17** |        0.0 |
| **GeoMean vs. Handwritten**     |    0.461x |     0.582x |     0.664x |  **0.752x** | **+13.3%** |    0.282x |     0.384x |     0.484x |  **0.580x** | **+19.8%** |
| **GeoMean vs. `Mullapudi2016`** |    1.258x |     1.587x |     1.762x |  **1.991x** | **+13.0%** |       N/A |        N/A |        N/A |         N/A |        N/A |
| **GeoMean vs. `Li2018`**        |    5.106x |     6.268x |     7.356x |  **8.011x** |  **+8.9%** |    1.747x |     2.422x |     3.094x |  **3.788x** | **+22.4%** |
| **GeoMean vs. `Adams2019`**     |    0.693x |     0.898x |     1.091x |  **1.102x** |  **+1.0%** |       N/A |        N/A |        N/A |         N/A |        N/A |
| **GeoMean vs. `Anderson2021`**  |       N/A |        N/A |        N/A |         N/A |        N/A |    0.895x |     1.008x |     1.388x |  **1.779x** | **+28.2%** |
| `conv_layer` (ms)               |    28.138 |     23.835 |     16.046 |  **16.926** |      0.95x |    11.490 |      5.325 |      4.148 |   **1.060** |  **3.91x** |
| `cuda_mat_mul` (ms)             |       N/A |        N/A |        N/A |         N/A |        N/A |     1.730 |      0.740 |      0.681 |   **0.249** |  **2.73x** |
| `depthwise_separable_conv` (ms) |     3.337 |      0.780 |      0.524 |   **0.228** |  **2.30x** |     0.263 |      0.239 |      0.206 |       0.290 |      0.71x |
| `iir_blur` (ms)                 |    18.500 |     17.400 |     17.224 |  **14.245** |  **1.21x** |     3.210 |      3.050 |      3.007 |   **1.355** |  **2.22x** |
| `unsharp` (ms)                  |     4.120 |      3.550 |      3.417 |   **3.901** |      0.88x |     0.520 |      0.505 |      0.499 |   **0.231** |  **2.16x** |
| `lens_blur` (ms)                |    34.100 |     31.200 |     30.411 |  **19.015** |  **1.60x** |     3.110 |      2.420 |      2.152 |       2.744 |      0.78x |
| `local_laplacian` (ms)          |    76.500 |     73.480 |     78.104 |  **57.223** |  **1.36x** |     4.390 |      3.866 |      2.734 |       2.852 |      0.96x |
| `compositing` (ms)              |     2.435 |      2.322 |      0.316 |   **0.300** |  **1.05x** |     0.729 |      0.987 |      0.189 |   **0.211** |      0.90x |

### 3.4 PGAS vs. Handwritten Summary (`apps/`, Sorted by CPU Speedup)

| Tier                                                  | App                        | CPU Manual (ms) | CPU PGAS (ms) | CPU vs Handwritten | GPU Manual (ms) | GPU PGAS (ms) | GPU vs Handwritten |
| :---------------------------------------------------- | :------------------------- | --------------: | ------------: | -----------------: | --------------: | ------------: | -----------------: |
| **Wins / Parity ($\\ge 0.85\\text{x}$)**              | `compositing`              |           0.498 |     **0.300** |          **1.66x** |           0.462 |     **0.211** |          **2.19x** |
|                                                       | `conv_layer`               |          21.451 |    **16.926** |          **1.27x** |           0.986 |     **1.060** |          **0.93x** |
|                                                       | `harris`                   |           1.362 |     **1.177** |          **1.16x** |           0.129 |     **0.292** |              0.44x |
|                                                       | `simple_blur`              |           5.693 |     **4.915** |          **1.16x** |             N/A |           N/A |                N/A |
|                                                       | `unsharp`                  |           4.303 |     **3.901** |          **1.10x** |           0.213 |     **0.231** |          **0.92x** |
|                                                       | `max_filter`               |          94.852 |    **87.507** |          **1.08x** |           6.998 |    **11.255** |          **0.62x** |
|                                                       | `iir_blur`                 |          14.355 |    **14.245** |          **1.01x** |           2.187 |     **1.355** |          **1.61x** |
|                                                       | `nl_means`                 |          41.317 |    **47.024** |          **0.88x** |          10.158 |    **20.563** |          **0.49x** |
|                                                       | `bgu`                      |           9.965 |    **22.519** |          **0.44x** |           0.584 |     **0.684** |          **0.85x** |
|                                                       | `stencil_chain`            |           6.997 |     **8.805** |          **0.79x** |           1.379 |     **1.422** |          **0.97x** |
|                                                       | `cuda_mat_mul`             |             N/A |           N/A |                N/A |           0.192 |     **0.249** |          **0.77x** |
| **Competitive ($0.40\\text{x}–0.84\\text{x}$)**       | `depthwise_separable_conv` |           0.148 |     **0.228** |          **0.65x** |           0.046 |         0.290 |              0.16x |
|                                                       | `hist`                     |           1.781 |     **2.745** |          **0.65x** |           0.359 |     **0.578** |          **0.62x** |
|                                                       | `bilateral_grid`           |           3.269 |     **5.160** |          **0.63x** |           0.279 |     **0.842** |              0.33x |
|                                                       | `camera_pipe`              |           0.818 |     **1.539** |          **0.53x** |           0.457 |     **1.220** |              0.37x |
|                                                       | `local_laplacian`          |          23.964 |    **57.223** |          **0.42x** |           1.287 |     **2.852** |          **0.45x** |
| **Multi-Octave Tail ($0.35\\text{x}–0.39\\text{x}$)** | `interpolate`              |          11.237 |    **31.607** |          **0.36x** |           0.545 |     **1.406** |              0.39x |
|                                                       | `lens_blur`                |           6.733 |    **19.015** |          **0.35x** |           0.464 |     **2.744** |              0.17x |
| **Corpus Geometric Mean**                             | **All 17 Evaluated Apps**  |               — |             — |         **0.752x** |               — |             — |         **0.580x** |

______________________________________________________________________

## 4. Implemented Roadmap Fixes (Sections 4.1–4.11 — Complete)

### 4.1 Reduction-Loop (`RVar`) Producer Fusion (`nl_means`, `lens_blur`) — **Completed**

- **Implemented**:
  - Extended `DAGAnalyzer` (`EdgeFootprint::binds_rvar_to_pure_dim`,
    `StageAnalysis::has_rvar_bound_producer`) and `RuleHelpers`
    (`compute_exact_producer_box_extents` with `RVar` slice overrides).
  - Exposed outer `RVar` / `ro` staging scopes in `RuleReduction`
    (`partition_stage_rvars_for_staging`) and added `find_rvar_fusion_candidate`
    in `RulePlacement` (preserving separate unsliced `outer_box_of` and sliced
    `rvar_box_of` footprints across multi-stage chains) plus `RVar`-sliced box
    accounting in `AnalyticalPruner`.

### 4.2 Multi-Stage L1/L2 Segment Checkpointing & Stack-Folded Rings (`stencil_chain`, `camera_pipe`) — **Completed**

- **Implemented**:
  - Added 2D $\\lceil E / \\sqrt{P} \\rceil$ core-grid tile synthesis in
    `RuleHelpers::synthesize_outer_tile_factors` (`stencil_chain` improved
    **`2.25x`** from `20.64 ms` to **`9.16 ms`**, outperforming `Mullapudi2016`
    and `Li2018`).
  - Added transitive cold-start row span propagation (`yi_box_of`), bounded
    L1/L2 sliding-segment checkpointing (`sliding_l1_segment_mult`,
    `max_sliding_stages_per_segment`), and chain-wide `.fold_storage(y, K)` on
    monotonic non-resampling pure stages.

### 4.3 2D/3D Register-Blocked Tensor Micro-Kernels & Cooperative `GPUShared` Staging (`conv_layer`, `depthwise_separable_conv`, `cuda_mat_mul`) — **Completed**

- **Implemented**:
  - Generalized CPU and GPU associative reductions in `RuleReduction` and
    `RuleGenerator` to synthesize 2D/3D `(ux, uy, uc)` / `(cx, cy)`
    register-accumulator micro-tiles bounded by
    `register_accum_utilization_cap`, and enabled `InnerSubtileComputeAt` on
    pointwise-consumed multi-stage reductions (`harris` improved **`1.37x`** on
    CPU to beat handwritten **`1.28x`**; `depthwise_separable_conv` improved
    **`1.20x`** on CPU and **`1.12x`** on GPU to beat `Anderson2021`
    **`1.55x`**; `conv_layer` improved **`1.16x`** on CPU).
  - Added `GPUShared` tile staging of `Input<Buffer>` wrappers inside `ro`
    (`should_stage_gpu_input_wrapper_in_shared`) and `Func::in(consumer)`
    shared-memory staging (`SharedStageInSpec`).

### 4.4 Sparse-Domain Inlining, Small-Grid `GPUBlock` Mapping, & Multi-Octave Strip Fusion (`bgu`, `local_laplacian`) — **Completed**

- **Implemented**:
  - Added `is_work_reducing_sparse_inline` in `RulePlacement` using per-edge
    `call_site_count`, eliminating the `1.51 GB` `interpolated_matrix_x`
    materialization in `bgu` (**`3.50x`** faster on GPU and **`1.93x`** faster
    on CPU, beating `Mullapudi2016` **`1.14x`**) and `lPyramid` materialization
    in `local_laplacian` (**`1.33x`** faster on CPU).
  - Added per-thread `GPUThread` local matrix fusion
    (`gpu_thread_local_max_bytes`), occupancy-aware small-grid `GPUBlock`
    block-size shrinking (`gpu_min_blocks_per_sm`), small-grid GPU atomic
    scatter parallelization, and L2-aware multi-octave pyramid cut relaxation
    (`multiscale_l2_fit_fraction`).

### 4.5 Multi-Backend GPU Coverage, Python Bindings, & CI Integration — **Completed**

- **Implemented**:
  - Extended `HardwareProfile` with dynamic OpenCL (`OpenCL.dll`/`libOpenCL.so`)
    probing, Apple Silicon Metal unified-memory refinement, and Vulkan/D3D12
    portable workgroup/shared-memory presets, and hardened
    `can_host_jit_execute` in `SandboxedRunner` so cross-target AOT compilation
    cleanly falls back without triggering host `JITModule` assertions.
  - Added `test/autoschedulers/profile_guided/test_gpu.cpp` validating `OpenCL`,
    `Metal`, `Vulkan`, `D3D12Compute`, `WebGPU`, and `CUDA` codegen, JSON
    `schedule_out`/`schedule_in` replay, and live GPU execution.
  - Added Python bindings test `test/autoschedulers/profile_guided/test.py`
    covering `full`, `partial`, `refine`, `retarget`, and JSON schedule replay.
  - Wired `autoschedule_profileguided` and `halide_profile_guided_worker` into
    `CMake`, top-level `Makefile`, and `.github/workflows/testing-make.yml`.

### 4.6 Nine Domain-Independent Algebraic Invariants & Platform Stack Budgeting — **Completed**

- **Implemented**:
  - **Invariant 1 ($\\Delta\\text{box}(u, L) = 0$ Invariance-Point Hoisting)**:
    Hoists 0D/1D/small-LUT producers and outer-block-invariant multi-stage GPU
    reductions (`non_local_means_sum` on `nl_means`) above parallel/block loops
    whenever per-task required bounds fail to shrink (`camera_pipe` CPU
    **`3.44x`**, `nl_means` GPU **`2.90x`**).
  - **Invariant 2 (Uniform `.in()` Edge Staging & Block-Level
    `MemoryType::Register` Promotion)**: Stages raw `Input<Buffer>` panels into
    `GPUShared`/`Stack` via `.in(consumer)` and promotes pointwise-consumed
    block-tiled reductions (`prod`, `conv`) to `MemoryType::Register` at
    `GPUBlock` (`conv_layer` CPU **`1.15x`**).
  - **Invariant 3 (Pure Byte-Capacity Residency & OS Stack Budgeting)**:
    Replaces stage-count cutoffs with exact byte capacities across registers, L1
    sliding rings, L2 tiles, and per-thread OS/ABI stack limits
    (`core_topology.thread_stack_bytes` $\\times$ `stack_thread_fraction`),
    while requiring constant per-thread extents for `GPUThread` register
    promotion and materializing multi-consumer pyramid octaves across
    independent GPU threadblocks (`interpolate` GPU **`3.59x`**, `bgu` GPU
    **`2.81x`**, `stencil_chain` CPU **`1.22x`** & GPU **`2.04x`**).
  - **Invariant 4 (Variance-Guided `Var`/`RVar` Commutation & I-Cache-Bounded
    Unrolling)**: Commutes stride-1 SIMD loops inside `Var`-invariant
    `RDom::where` / `Select` `RVar` loops (`lens_blur` CPU **`1.20x`** & GPU
    **`1.29x`**) and bounds constant-`RVar` unrolling by total unrolled AST ops.
  - **Invariant 5 (Semantics-Preserving `.specialize()` Fast Paths)**: Emits
    chained single-equality `.specialize(min == M).specialize(extent == E)` on
    small runtime-symbolic output axes (`compositing` CPU **`1.50x`** & GPU
    **`1.45x`**).
  - **Invariant 6 (`Func::clone_in()` Asymmetric Consumer-Cone Splitting)**:
    Clones cheap multi-consumer producers across disjoint consumer subgraphs
    when total duplicated work stays within `clone_in_max_work_ratio`.
  - **Invariant 7 (Hardware-Parametric Coprime Stride Padding)**: Pads shared
    and L1D inner strides via `align_storage` so $\\gcd(\\text{stride},
    B\_{\\text{banks}}) = 1$, eliminating power-of-two bank and cache-set
    conflicts.
  - **Invariant 8 (Hardware-Parametric Vectorized Staging & `GPULane` Warp
    Mapping)**: Sizes cooperative `GPUShared` `.in()` vector loads from
    `gpu.max_vector_load_bytes` and binds warp-sized inner threads to
    `gpu_lanes` when supported.
  - **Invariant 9 (Multi-Tap Boundary-Clamp Wrapper Amortization)**: Credits
    eliminated `Select` clamp ALU ops per byte when staging multi-tap
    `BoundaryConditions` wrappers (`nl_means` CPU **`3.13x`**), paired with
    uniform `.never_partition_all()` across all GPU kernel stages (`max_filter`
    GPU **`1.55x`**).

### 4.7 Outline of Recent Subsystem Changes & Lowering/Runtime Fixes — **Completed**

- **Design Spec & Hardware/OS Configuration (`DESIGN.md`,
  `HardwareProfile.{h,cpp}`, `TuningConfig.{h,cpp}`, `default_config.json`)**:
  - Updated `DESIGN.md` with the formal specification of all nine algebraic
    compiler invariants and OS/ABI stack capacity budgeting.
  - Added host-probed and OS-target-defaulted `core_topology.thread_stack_bytes`
    (`1 MiB` Windows/Android, `512 KiB` macOS/iOS worker pthreads, `8 MiB`
    Linux, `256 KiB` Wasm/Hexagon) paired with `stack_thread_fraction`
    (`0.0625`), `cache_hierarchy.l1d_set_stride_bytes`, and
    `gpu.{max_vector_load_bytes, shared_memory_banks, shared_bank_width_bytes}`.
- **Static Footprint, Variance, & Pyramid Cut Analysis
  (`DAGAnalyzer.{h,cpp}`)**:
  - Added parameter-free constant interval propagation (`const_required_boxes` /
    `const_update_box`) so multi-update per-thread stages (`bgu` solver) prove
    constant register footprints.
  - Added `detect_pure_invariant_rvar_control` (`RDom::where` and `Select`
    variance) and `detect_boundary_clamp_select`.
  - Made multi-scale pyramid cuts target-aware: keeps L2-fitting octaves fused
    on CPU (while cutting clamped `/2^k` octaves to prevent $O(2^L)$ `TrimNoOps`
    Presburger blowup on `lens_blur`) and materializes multi-consumer
    downsampled octaves at `ComputeRoot` on GPU (`interpolate` GPU **`3.59x`**).
- **GPU Kernel Legality, Register Residency, & Barrier Safety
  (`RulePlacement.cpp`, `RuleTiling.cpp`, `RuleLegality.cpp`,
  `AnalyticalPruner.cpp`)**:
  - Extended Invariant 1 on GPU to hoist multi-stage reductions whose footprint
    is invariant along outer `GPUBlock` axes (`d >= 2`, e.g., `c` on
    `nl_means`), eliminating $C\\times$ redundant reduction recomputation.
  - Restricted `GPUThread`-level `ComputeAt` to stages with compile-time
    constant per-thread extents (`MemoryType::Register`) and restricted
    `RVar`-scoped `GPUShared` staging to `ComputeRoot` or block-level `Register`
    hosts, eliminating `CUDA_ERROR_OUT_OF_MEMORY` per-thread `global_alloc`
    spills on `local_laplacian`.
  - Emitted `.never_partition_all()` uniformly across all GPU stages
    (`ComputeRoot`, `GPUShared`, and `Register`) so `PartitionLoops` never
    duplicates `gpu_thread_barrier()` across thread-divergent boundary
    predicates (`nl_means`, `stencil_chain`, `max_filter`).
  - Added in-place `MemoryType::Stack` $\\rightarrow$ `MemoryType::Auto` +
    `.hoist_storage()` demotion in `AnalyticalPruner` when per-thread stack
    footprint exceeds `stack_budget`.
- **Worker Sandbox & Sampling Profiler Stability (`SandboxedRunner.cpp`,
  `TraceAnalyzer.cpp`, `worker_main.cpp`)**:
  - Preserved exact `infer_input_bounds` mins/extents in `TraceAnalyzer`
    (removing post-inference `mins -= 32; extents += 64` shifts that violated
    extent-dependent `RDom` bounds in `hist`).
  - Added `ScopedProfilerCleanup` clearing dangling stack-allocated
    `halide_profiler_state->instances` pointers before `~JITModule()` teardown
    and added `"before the min"` bounds-retry matching, eliminating `100%` of
    `halide_profile_guided_worker` access violations during empirical tournament
    search.
- **Unit & Multi-Backend GPU Verification (`test_units.cpp`, `test_gpu.cpp`)**:
  - Added `test_nine_algebraic_invariants()` verifying all 9 invariants
    (including live CUDA lowering through `CheckGPUCrossTalk` and
    `PromoteGPURegisters`) plus `thread_stack_bytes` JSON round-trip tests; all
    `6/6` `profile_guided` CTests and `pre-commit` hooks pass cleanly.

### 4.8 Extensions 1–5 (Domain-Independent Algebraic Extensions & Wave Compilation) — **Completed**

- **Extension 1 (Operand Reuse-Matrix Axis Selection & Two-Level `.in().in()`
  Register Staging)**:
  - `analyze_stage_operand_reuse_matrix` in `DAGAnalyzer` builds the pure-dim
    $\\times$ `RVar`-operand incidence matrix to select
    `preferred_reuse_lane_dim` and broadcast partner axes, permuting internal
    producer `storage_order` and synthesizing `.in(consumer).in()` register
    vector load wrappers (`try_attach_register_load_stage_in`) on unrolled
    contractions (`depthwise_separable_conv` CPU **`2.65x`** & GPU **`1.33x`**,
    `conv_layer` CPU **`1.18x`** -> **`0.98x`** of handwritten).
- **Extension 2 (AST Modular Phase Alignment & Narrow-Integer SIMD Widening)**:
  - `extract_ast_phase_periods_and_min_bytes` computes `phase_period_per_dim`
    ($P_d = \\operatorname{lcm}\_k p_k \\le P\_{\\max}$) and
    `min_ast_elem_bytes` ($b\_{\\min}$), widening natural SIMD vector lanes by
    $|T| / b\_{\\min}$ on narrow-operand stages and unrolling inner
    phase-aligned loops by $P_d$ (`harris` CPU **`1.18x`**, beating handwritten
    at **`1.09x`**).
- **Extension 3 (Symbolic Finite-Difference Sublinear Brick Staging)**:
  - Probes producer required box extents across interior consumer windows $\[32,
    128\]$ via `Internal::box_required`
    (`sublinear_probe_max_growth_ratio = 2.5`), cutting at
    `coarse_upsample_source` and staging external `ComputeRoot` coarse bricks
    into `GPUShared` across subgraphs (`bgu` GPU **`24.75x`**:
    `17.48 ms -> 0.71 ms` \[**`0.82x`** of handwritten\], `interpolate` GPU
    **`1.40x`**, `bilateral_grid` GPU **`1.39x`**).
- **Extension 4 (Hardware Software Pipelining: `GPUSharedAsync` `cp.async`,
  Guarded CPU `.async()`, `.prefetch()`, & `.gpu_max_registers()`)**:
  - Upgrades cooperative `GPUShared` wrappers on `sm_80+` to
    `MemoryType::GPUSharedAsync` (`cp.async`) when all 10 PTX unpredicated
    bare-load invariants hold; emits CPU `.async()` strictly on non-hoisted,
    forward-folded (`factor >= 2`) `StoreAtComputeAt` producers free of nested
    non-async `ComputeAt` upstream dependencies (`AsyncProducers` safety law);
    emits CPU `.prefetch()` on streaming `ComputeRoot` inputs; and sweeps
    `.gpu_max_registers(DeviceAPI::CUDA, R)` occupancy caps in Phase 4
    (`lens_blur` GPU **`1.44x`**, `nl_means` GPU **`1.13x`**, `local_laplacian`
    GPU **`1.13x`**).
- **Extension 5 (Synthetic-Boundary Isolated Subgraph `.hlpipe` & Parallel Wave
  Compilation)**:
  - `try_build_isolated_subpipeline` replaces external upstream `ComputeRoot`
    producers with synthetic `ImageParam` + pure `Func` stand-ins while
    preserving full-DAG `root_bounds`, and `evaluate_batch_parallel_waves`
    compiles $W$ candidates concurrently via `READY`/`GO` barrier files before
    releasing each worker strictly sequentially for uncontended timing (`bgu`
    CPU cold tune `69.3s -> 55.9s`).

### 4.9 Unified Five Universal Scheduling Laws & `StageMotif` Elimination — **Completed**

- **Law 1 (Memory Placement & Staging Law)**:
  - Removed `enum class StageMotif` and dead motif detectors across PGAS,
    driving placement and staging purely from edge `box_required` geometry,
    multi-stage `SlidingWindow` eligibility
    (`!has_scatter_store && !has_sequential_self_dep`), and orthogonal
    outer-block operand reload Roofline accounting in `AnalyticalPruner`
    (`nl_means` CPU **`2.14x`**: `95.28 ms -> 44.53 ms` \[**`0.94x`** of
    handwritten\], `depthwise_separable_conv` CPU **`1.61x`**:
    `1.26 ms -> 0.78 ms`).
- **Law 2 (Loop Tiling & Vector Lane Law)**:
  - Unified Stage 0 and Stage 1 GPU block-register `(cx, cy)` tile calculation
    around `compute_box_extents` (fixing `dims.pure_dims[0].extent_est` root
    mismatch), extended `prefer_reuse_axis` to dimension 0 (`conv_layer`), and
    unrolled inner 4-step outer-product sub-chunks (`pg_rii`) (`cuda_mat_mul`
    GPU **`2.42x`**: `1.58 ms -> 0.65 ms` \[**`1.55x`** over `Anderson2021`\],
    `conv_layer` GPU **`2.16x`**: `11.52 ms -> 5.33 ms`).
- **Law 3 (Constant-Folding Unroll Law)**:
  - Added `Call::mux` and `Select` `RVar` branch-factor folding
    (`rvar_mux_branch_factor`) and `Call::mux` pure dispatch-table inlining
    (`compositing` CPU **`1.22x`**: `2.83 ms -> 2.32 ms`).
- **Law 4 (Storage Layout & Ring Overlap Law)**:
  - Replaced unfolded `StoreAtComputeAt` on zero-vertical-overlap scanline
    producers (`yi_prod_box[1] <= 1`) with 1-row L1 `ComputeAt(yi)`
    (`camera_pipe` CPU **`2.71x`**: `4.18 ms -> 1.54 ms` \[**`2.21x`** over
    `Adams2019`\]), added co-staged `.in()` wrapper `compute_with_peer_func`
    fusion (plus `.schedule.h` `ComputeInline` wrapper emission fix), and
    extended sibling `compute_with` across `ComputeAt` and `StoreAtComputeAt`.
- **Law 5 (Composable Rewrite & Single-Oracle Search Law)**:
  - Added Phase 4 `FuseSiblings` (`compute_with`), `AlignStorage` (cross-cut
    `reorder_storage`), and Pareto runner-up schedule crossover, and separated
    Phase 3b skew-isolation reserve (`graft_reserve`) from Phase 3a reserve.

### 4.10 Super-Handwritten Capabilities 1–5 & `DecisionLog` — **Completed**

- **Capability 1 (Smart Cut Cloning & Reduction Slicing — Law 1)**:
  - Added `CloneInSpec::anchor_func` across `ComputeInline` intermediates, Phase
    4 `CloneSoftCut`/`CloneSoftCutInline` soft-cut dissolution, and direct
    `binds_rvar_to_pure_dim` `bound_extents` (`depthwise_separable_conv` CPU
    **`1.49x` faster**: `0.780 ms -> 0.524 ms`; `conv_layer` CPU **`1.49x`
    faster**: `23.84 ms -> 16.05 ms` \[**`1.40x`** over handwritten!\]).
- **Capability 2 (Wide Async Staging, Thread Coarsening, & Multi-Stage
  Consolidation — Laws 1 & 2)**:
  - Added 128-bit adaptive `GPUShared` `.in()` cooperative vector staging,
    two-level stencil `.in().in()`, inner `co_var` scanline ordering, and
    zero-ALU `Call::mux` table inlining (`compositing` GPU **`2.39x` faster than
    handwritten**: `0.987 ms -> 0.189 ms`; `compositing` CPU **`7.35x` faster**:
    `2.322 ms -> 0.316 ms` \[**`10.15x`** over `Adams2019`\]).
- **Capability 3 (Guarded Specialization & Clean Loops — Law 3)**:
  - Extended `DimSpecializationSpec` with `modulus_val` divisibility guards,
    gated `.specialize()` away from `.async()` producer nests, and added Phase 4
    `ToggleNeverPartition`.
- **Capability 4 (Shared Atomics, Streaming Prefetch, & Register Tuning — Law
  4)**:
  - Added coalesced 1D row-histogram `GPULane`/`GPUThread` atomics (`hist` GPU
    **`2.38x` faster**: `1.046 ms -> 0.439 ms`), non-faulting CPU `.prefetch()`
    (`InjectPrefetch`), and 3D/4D `AnalyticalPruner` `GPUBlock` footprint fixes
    unlocking `.gpu_max_registers()`.
- **Capability 5 & Structured Decision Diagnostics (`DecisionLog` — Law 5)**:
  - Implemented `DecisionLog` (`autoscheduler.report_out=<path.json>` and tiered
    `HL_DEBUG_AUTOSCHEDULE=1|2`), fixed isolated sub-pipeline `"$N"`
    `unique_name` mapping, fixed single-candidate wave watchdog timeouts, and
    allowed 1-ULP quantization tolerance on float-to-int pipelines (`hist` CPU
    `2.50 ms`).

### 4.11 Five-Module PGAS v2 Architecture (`ScheduleGraph`, `FusionDP`, `TensorTiler`, `IsoSearch`, `GuardSynthesizer`) — **Completed**

- **Module 1 (`ScheduleGraph.h/.cpp` — Virtual-Node Staging IR)**:
  - Added `VirtualStageSpec` (`WrapEdge`, `SelfWrapRoot`, `SplitCone`,
    `FactorReduction`) with JSON serialization, live `Pipeline` application, and
    standalone `.schedule.h` C++ emission; fixed 1D `.in()` wrapper GPU thread
    bounds (`b1 = max(2, bx)`) and diamond transitive `boxes_required`
    propagation (`RuleHelpers.cpp`).
- **Module 2 (`FusionDP.h/.cpp` — Roofline DP Cut, Trapezoid, & Gather-Halo
  Solver)**:
  - Extracted structural cut discovery into `FusionDP` with spatially-pure 3D/4D
    scatter tile fusion (`bilateral_grid` CPU `6.29 ms -> 5.16 ms`),
    per-dimension partial-gather `boxes_required` clamping, and multi-octave
    slice-pyramid sink cuts (`lens_blur` CPU **`1.60x` faster**:
    `30.41 ms -> 19.01 ms`; `local_laplacian` CPU **`1.36x` faster**:
    `78.10 ms -> 57.22 ms`).
- **Module 3 (`TensorTiler.h/.cpp` — Rank-Agnostic N-D Contraction &
  Outer-Product Tiler)**:
  - Added 4-tier GPU multi-warp and 1-warp `GPULane` contraction tiling with
    innermost unrolled `RVar` ordering (eliminating 9x loop cloning and `.local`
    DRAM spills), cross-thread `GPUShared` reuse filtering
    (`N_thr * B_1t >= 2 * B_CTA`), and 128-bit `float4` `GPUSharedAsync`
    (`cp.async.cg`) DMA with mixed-vector `.compute_with` barrier pairing:
    `conv_layer` GPU jumped **`3.91x`** (`4.148 ms -> 1.060 ms`, **`5.17x`**
    over `Anderson2021`), `cuda_mat_mul` GPU jumped **`2.73x`**
    (`0.681 ms -> 0.249 ms`, **`4.01x`** over `Anderson2021`), and
    `depthwise_separable_conv` CPU jumped **`2.30x`** (`0.524 ms -> 0.228 ms`,
    **`2.11x`** over `Adams2019`).
  - Added 2D in-register AVX2 transpose (`iir_blur` CPU **`1.21x` faster** and
    GPU **`2.22x` faster** \[**`1.61x`** over handwritten!\]), 1-stage
    thread-private GPU register residency (`harris` GPU **`1.29x` faster**), and
    coarsened vectorized GPU epilogue stores.
- **Module 4 (`IsoSearch.h/.cpp` — Subgraph Isomorphism & Zero-Distortion
  Tournament Search)**:
  - Added cache-regime subgraph isomorphism grouping, ASHA multi-fidelity rung
    budgeting, Phase 3c candidate-hash deduplication against Phase 3a, distinct
    watchdog exit code (`77`) with batch resume, and zero-profiler synchronized
    wall-clock evaluation on GPU and single-subgraph CPU pipelines.
- **Module 5 (`GuardSynthesizer.h/.cpp` — Post-Search Conjunctive Runtime
  Fast-Path Guards)**:
  - Synthesizes conjunctive scalar equality, small filter extent, unit
    channel-multiplier stride (`stride.1 == 1`), and SIMD modulus
    `.specialize()` guards onto the winning schedule after Phase 4 so search
    compiles 1x single-branch IR while AOT emits specialized fast paths.

______________________________________________________________________

## 5. Summary & Roofline Analysis vs. Handwritten Schedules

### Current Assessment

As of Section 7.6 (CPU, 30 s budget, 4 ABBA launches): **`0.881x`** GeoMean vs
handwritten, 17/17 complete, 6 wins (`bgu` 1.27x, `compositing` 1.08x,
`conv_layer` 1.37x, `harris` 1.40x, `max_filter` 1.39x, `simple_blur` 1.22x).
Largest gaps: `lens_blur` 0.33x, `camera_pipe` 0.50x, `bilateral_grid` 0.63x,
`depthwise_separable_conv` 0.63x, `hist` 0.69x. The v2 figures below predate the
harness input fix (Section 6.3).

With the 5-module PGAS v2 architecture, PGAS achieves **`100%` (`34/34`)
end-to-end reliability** across CPU and GPU with **zero offline training**,
**outperforming every existing Halide autoscheduler outright on both CPU and
GPU**:

- **vs. `Li2018`**: **`8.011x` CPU** (`15/15` wins, up to `97.04x`) and
  **`3.788x` GPU** (`16/16` wins, up to `23.70x`).
- **vs. `Mullapudi2016`**: **`1.991x` CPU** (`13/17` wins, up to `20.38x`).
- **vs. `Adams2019` (learned CPU beam search)**: **`1.102x` CPU GeoMean**
  (`7/15` head-to-head wins + **2 exclusive completions** on `lens_blur` and
  `local_laplacian`).
- **vs. `Anderson2021` (learned GPU beam search)**: **`1.779x` GPU GeoMean**
  (`9/13` head-to-head wins including **`5.17x`** on `conv_layer`, **`4.91x`**
  on `iir_blur`, **`4.01x`** on `cuda_mat_mul`, and **`3.21x`** on `compositing`
  \+ **4 exclusive completions** on `bgu`, `lens_blur`, `local_laplacian`, and
  `nl_means`).
- **vs. Expert Handwritten Schedules (`apps/`)**: **`0.752x` CPU GeoMean**
  (**beating handwritten on `7/17` CPU apps**: `compositing` **`1.66x`**,
  `conv_layer` **`1.27x`**, `harris` **`1.16x`**, `simple_blur` **`1.16x`**,
  `unsharp` **`1.10x`**, `max_filter` **`1.08x`**, `iir_blur` **`1.01x`**) and
  **`0.580x` GPU GeoMean** (**beating handwritten by `2.19x` on `compositing`
  GPU** and **`1.61x` on `iir_blur` GPU**, plus `0.97x` on `stencil_chain`,
  `0.93x` on `conv_layer`, `0.92x` on `unsharp`, `0.85x` on `bgu`, and `0.77x`
  on `cuda_mat_mul`).

### Physical & API Boundaries Explaining Remaining Gaps to $>2\\times$ Across All 17 Apps

1. **Hardware Roofline Saturation on Compute/Bandwidth-Optimal Baselines**:
   - Several handwritten `apps/` schedules already operate at $88\\%–95\\%$ of
     physical hardware Roofline ceilings (`conv_layer` GPU at `91.5%` of NVIDIA
     Nsight FMA peak, `cuda_mat_mul` at cuBLAS SGEMM parity using FP32 CUDA
     cores, `simple_blur` / `unsharp` / `stencil_chain` near memory-bandwidth
     saturation), making a $>2\\times$ speedup physically impossible without
     changing numeric precision (e.g., FP16 Tensor Cores) or the algorithm.
2. **Compile-Time Parameter Constraints Outside Autoscheduler Scope**:
   - Certain `apps/*_generator.cpp` files gate compile-time buffer layout
     mutations (`depthwise_filter.dim(1).set_stride(channel_multiplier)`,
     `set_alignment_and_bounds` with `host_alignment(16)`) behind
     `if (!using_autoscheduler())` — invariants that Halide's autoscheduler
     plugin ABI cannot legally assert unconditionally without risking runtime
     constraint violations on arbitrary caller strides.
3. **Deep Multi-Octave Pyramid Compile Budgets (`interpolate`,
   `local_laplacian`, `lens_blur`)**:
   - 39–65 stage multi-scale pyramids spend most of a 30s tuning budget in LLVM
     backend codegen when fusing $>4$ octaves simultaneously; extending
     `IsoSearch` with per-octave isolated sub-pipeline neighborhood search can
     further close the remaining $2\\times–2.5\\times$ gap on deep pyramids.

______________________________________________________________________

## 6. Proposed Next Architecture: Evolve, Don't Rewrite (Adversarial Review, 2026-12)

An adversarial architecture review (divergent proposals → failure-mode
pre-mortem → synthesis) evaluated three radical redesigns against the goals of
generated-code performance, generality, elegance, and compile time:

| Option                                                    | Verdict                                                                                                                                                                                              |
| :-------------------------------------------------------- | :--------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| **StmtMILP** (global fusion+tiling MILP + lowered-`Stmt`) | Rejected: linearized `boxes_required` cannot model stencils, $p/q$ resampling, gathers, update stages, or `rfactor`; `lower()` is not a 1–5 ms probe (`src/Lower.h:42-46`).                          |
| **ParametricUber** (`Param<int>` split sweeps)            | Rejected for GPU: vector/unroll extents must be constant, and non-constant thread allocations lose register promotion (`src/FuseGPUThreadLoops.cpp:350-354`); interval DP is wrong for fan-out DAGs. |
| **KernelMCTS** (kernel-memoized whole-DAG search)         | Core ideas kept, mechanism rejected: after `lower()`, parallel/GPU loops are already closures/offloaded kernels (`src/Lower.cpp:531-564`), so compiled kernels cannot be sliced and timed alone.     |

The recommendation is to keep PGAS's sandboxed, empirical search — the source of
`34/34` reliability — and evolve it with targeted changes.

### 6.1 Planned Changes

1. **[Dropped — S1 No-Go] Real-lowering verifier in the sandboxed worker**:
   lower surviving candidates and inspect the pre-offload conceptual `Stmt`
   (`Module::get_conceptual_stmt()`, captured at `src/Lower.cpp:518`) to reject
   structural degradations (failed sliding windows / `fold_storage`, scalarized
   tails, oversized `Allocate`s, thread allocations that will not reach
   registers). Retire overlapping `RuleLegality` / `AnalyticalPruner` simulation
   only after it agrees on all 34 configurations. Spills and occupancy remain
   empirical decisions.
2. **[Dropped — S1 No-Go] Per-kernel measurement memoization**: hash each
   top-level `Parallel` / `GPUBlock` loop in the conceptual `Stmt`
   (alpha-renamed, keyed with required-region and Halide/lowering-pass version).
   Reuse cached timings only when *every* kernel of a candidate hits; otherwise
   run the whole pipeline. Re-time a random 5% of hits to detect stale entries.
3. **[Dropped — S2 No-Go] Cut-boundary re-tournament**: after per-subgraph
   tournaments, run a joint tournament over each adjacent subgraph pair (merge
   or shift the cut), scored by whole-pipeline wall clock, to fix premature cut
   commitment on `lens_blur`, `local_laplacian`, and `interpolate`.
4. **[Done] Bottleneck-directed budget**: use per-`Func` profiler attribution to
   spend most of the budget on the slowest kernel and its neighbours instead of
   a uniform per-subgraph candidate quota.
5. **[Done — S3 Go] Batched sub-ms / GPU timing**: time N back-to-back runs with
   a single sync, with N chosen so total time exceeds ~20x timer resolution;
   rank GPU candidates on this instead of `Target::Profile`, which syncs after
   every kernel launch (`src/Profiling.cpp:1447-1456`). Per-kernel CUDA event
   timing is an optional, flagged runtime patch.
6. **[Done] Unified placement representation**: merged `SharedStageInSpec`,
   `CloneInSpec`, and `VirtualStageSpec` into one `VirtualStageSpec` node
   (`FuncScheduleSpec::virtual_nodes`), with ScheduleTree JSON `version: 2` and
   automatic v1 migration so existing `schedule_in` files and caches still load.
7. **[Done] Persistent workers over pipes**: keep process isolation but replace
   the 4 ms temp-file polling in `SandboxedRunner.cpp` with persistent workers
   communicating over pipes.
8. **[Done] Shadow-mode migration & config cleanup**: with S1 No-Go,
   `RuleLegality` and `AnalyticalPruner` remain the legality authority; removed
   the three unused `TuningConfig` fields (`multiscale_cut_octave_stride`,
   `large_dag_cut_l2_fraction`, `scatter_simd_penalty`) from `TuningConfig` and
   `default_config.json`.

Explicitly rejected: global MILP, parametric tile search on GPU, "provably
optimal" interval fusion DP, and unsandboxed in-process compile/execute.

### 6.2 Validation Spikes (Riskiest Assumption First)

| #      | Question                                              | Experiment                                                                                                                                                                          | Go / No-Go                                                                                                                    | Effort   |
| :----- | :---------------------------------------------------- | :---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | :---------------------------------------------------------------------------------------------------------------------------- | :------- |
| **S1** | Is real lowering cheap and kernel hashing stable?     | `HL_TIME_LOWERING_PASSES` on `local_laplacian`, `lens_blur`, `camera_pipe` (host + CUDA), to conceptual `Stmt` vs. full; 20 random single-`Func` `compute_at`/tile edits → hit rate | Go if median ≤ 50 ms CPU / ≤ 150 ms GPU at ~60 stages **and** hit rate ≥ 60%; otherwise drop 6.1 items 1–2 and keep items 3–8 | 2–3 days |
| S2     | Does cut re-tournament recover pyramid tails?         | Prototype 6.1 item 3 on `lens_blur` and `local_laplacian`, fixed 60 s budget, old vs. new                                                                                           | ≥ `1.5x` on at least one, no regressions on the other 32 configurations                                                       | 3–4 days |
| S3     | Does batched timing fix sub-ms ranking?               | Re-rank `depthwise_separable_conv` (GPU) and one fast CPU app vs. 1,000-repetition ground truth                                                                                     | Spearman ρ ≥ 0.9 vs. ground truth (compare to current ρ)                                                                      | 1–2 days |
| S4     | (Optional) Is parametric pre-screening viable on CPU? | Tiled blur, 30 outer-tile configs, `Param<int>` vs. constant builds                                                                                                                 | Spearman ρ ≥ 0.85, otherwise abandon                                                                                          | 1 day    |

### 6.3 Results (2026-12)

#### Spike Outcomes

| #      | Result                                                                                                                                                                                                                                                                                                                                                                                     | Decision                                                 |
| :----- | :----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | :------------------------------------------------------- |
| **S1** | Lowering to the conceptual `Stmt` (custom lowering pass that captures and empties the body) costs **0.57–28 s** on CPU and **5.5–24 s** on CUDA for winning schedules, not 50/150 ms; `harris` edits hit **0/9** kernel fingerprints (one fused kernel per schedule).                                                                                                                      | **No-Go**: items 1–2 dropped and the probe code removed. |
| **S2** | Whole-pipeline cut-boundary re-tournament (`lens_blur` & `local_laplacian`, CPU + GPU, 60 s fixed budget, `graft_frac = 0.90`) failed to finish a single `phase3c_finalists` wave in all 4 runs (`ok=0/3` or `0/4`; full-pipeline compiles `14.7–26.4 s`, `best=-1 ms`), yielding no speedup (`lens_blur` CPU `20.44 ms`, GPU `1.52 ms`; `local_laplacian` CPU `59.32 ms`, GPU `2.26 ms`). | **No-Go**: item 3 dropped and S2 prototype reverted.     |
| **S3** | Spearman ρ vs. a 1 s ground truth: CPU (`harris`) **0.93**; GPU (`depthwise_separable_conv`) **−0.06** with fixed-count epochs, because GPU clocks idle down during compile gaps and short epochs never ramp them up. With `Halide::Tools::benchmark` (the `RunGen` protocol) GPU ρ = **0.93**, test–retest 0.90.                                                                          | **Go**: item 5 implemented as the `RunGen` protocol.     |
| S4     | Not run (optional).                                                                                                                                                                                                                                                                                                                                                                        | —                                                        |

#### What S1 Revealed: Compile Throughput and Fidelity Were Binding

- **14/34 v2 configurations measured zero candidates** and shipped the
  analytical fallback: winners took 5–28 s to compile, a fixed per-candidate
  watchdog killed them, and Windows compiled candidates serially.
- **ShiftInwards tails dominated lowering**: on 25-intermediate CPU fusions,
  ShiftInwards threads clamped min/max chains through sliding-window,
  storage-folding and allocation bounds inference (`camera_pipe` winner: 24 s to
  lower vs. 0.74 s for the manual schedule).
- **The harness timed the wrong problem**: inputs whose required region depends
  on their own extent (e.g. `bgu`'s splat grid, `depthwise_separable_conv`'s
  reduction width) were sized by a bounds query alone (1x1x1), so `bgu` was
  ranked 5x too fast. `apps/depthwise_separable_conv` also declared a channel
  multiplier estimate of `CI / CO` = 2 instead of `CM` = 1 (fixed).

#### Implemented

- **Persistent parallel worker pool** (`WorkerPool.h/.cpp`, `WorkerProtocol.h`,
  `halide_profile_guided_worker --serve`; items 7 + compile throughput): up to
  half the physical cores compile concurrently; the worker being timed runs
  while all others are suspended; pipelines and bound inputs stay loaded across
  batches; compiles start only when the observed median compile time fits the
  batch and are never killed before the run deadline. Replaces the per-batch
  processes, temp-file `READY`/`GO` polling and wave barriers (~780 lines
  removed).
- **RunGen-equivalent measurement** (item 5): wall-clock ranking uses
  `Halide::Tools::benchmark`; inputs are the estimate box unioned with the
  bounds query; the emitted tree (re-legalized, with `.specialize()` guards
  compiled in) is timed against the measured winner and the faster ships.
- **Codegen-time RoundUp tails**: compute-neutral `ShiftInwards` → `RoundUp` on
  Funcs whose over-compute provably cannot widen a pipeline input
  (`FuncNode::round_up_safe`), applied only to compiled trees so analytical
  ranking is unchanged. Lowering is 2–4x faster on deep CPU pipelines.
- **Bottleneck-directed Phase 4** (item 4): coordinate-descent rounds repeat
  around the current best, re-profiling it on CPU after each improvement, while
  unmeasured neighbors and budget remain.
- **Budgeted verification**: Phase 5 runs when four compiles at the observed
  compile time fit the remaining budget (always for race-condition directives).
  Removed thresholds (item 8): `skip_equiv_min_remaining_sec`,
  `worker_per_cand_timeout_fraction`, `worker_per_cand_min_sec`.
- **Tests**: `test_compile_throughput` (round-up safety, tail canonicalization
  run on an exactly sized input, frame codec, estimate-sized inputs; fails
  without the input fix). All 6 `profile_guided` CTests pass; POSIX code paths
  compile cleanly under g++ (WSL).

#### Re-Measured Sweeps (`manual` vs. `pgas`, `budget_sec=30`, sequential RunGen)

CPU (`Ryzen 9 5950X`; `depthwise_separable_conv` re-run after the estimate fix):

| App                        | Manual (ms) | v2 PGAS (ms) | PGAS (ms) | v2 vs Manual | PGAS vs Manual | PGAS Step |
| :------------------------- | ----------: | -----------: | --------: | -----------: | -------------: | --------: |
| `bgu`                      |      10.014 |       22.519 |    23.194 |        0.44x |          0.43x |     0.97x |
| `bilateral_grid`           |       3.338 |        5.160 |     5.402 |        0.63x |          0.62x |     0.96x |
| `camera_pipe`              |       0.827 |        1.539 |     1.549 |        0.53x |          0.53x |     0.99x |
| `compositing`              |       0.294 |        0.300 |     0.286 |        1.66x |          1.03x |     1.05x |
| `conv_layer`               |      22.223 |       16.926 |    15.957 |        1.27x |          1.39x |     1.06x |
| `depthwise_separable_conv` |       0.132 |        0.228 |     0.551 |        0.65x |          0.24x |     0.41x |
| `harris`                   |       1.385 |        1.177 |     1.002 |        1.16x |          1.38x |     1.18x |
| `hist`                     |       1.724 |        2.745 |     2.625 |        0.65x |          0.66x |     1.05x |
| `iir_blur`                 |      14.569 |       14.245 |    14.803 |        1.01x |          0.98x |     0.96x |
| `interpolate`              |      10.230 |       31.607 |    31.492 |        0.36x |          0.32x |     1.00x |
| `lens_blur`                |       6.938 |       19.015 |    19.996 |        0.35x |          0.35x |     0.95x |
| `local_laplacian`          |      24.638 |       57.223 |    60.215 |        0.42x |          0.41x |     0.95x |
| `max_filter`               |     101.841 |       87.507 |    77.284 |        1.08x |          1.32x |     1.13x |
| `nl_means`                 |      42.353 |       47.024 |    46.829 |        0.88x |          0.90x |     1.00x |
| `simple_blur`              |       5.304 |        4.915 |     4.224 |        1.16x |          1.26x |     1.16x |
| `stencil_chain`            |       5.264 |        8.805 |     7.900 |        0.79x |          0.67x |     1.11x |
| `unsharp`                  |       4.060 |        3.901 |     3.576 |        1.10x |          1.14x |     1.09x |
| **GeoMean**                |           — |            — |         — |   **0.752x** |     **0.699x** | **0.98x** |

GPU (`RTX 3070 Ti`, `host-cuda-cuda_capability_80`):

| App                        | Manual (ms) | v2 PGAS (ms) | PGAS (ms) | v2 vs Manual | PGAS vs Manual | PGAS Step |
| :------------------------- | ----------: | -----------: | --------: | -----------: | -------------: | --------: |
| `bgu`                      |       0.605 |        0.684 |     1.344 |        0.85x |          0.45x |     0.51x |
| `bilateral_grid`           |       0.281 |        0.842 |     0.539 |        0.33x |          0.52x |     1.56x |
| `camera_pipe`              |       0.454 |        1.220 |     1.240 |        0.37x |          0.37x |     0.98x |
| `compositing`              |       0.472 |        0.211 |     0.180 |        2.19x |          2.63x |     1.18x |
| `conv_layer`               |       0.983 |        1.060 |     1.062 |        0.93x |          0.92x |     1.00x |
| `cuda_mat_mul`             |       0.219 |        0.249 |     0.288 |        0.77x |          0.76x |     0.86x |
| `depthwise_separable_conv` |       0.042 |        0.290 |     0.187 |        0.16x |          0.22x |     1.55x |
| `harris`                   |       0.156 |        0.292 |     0.270 |        0.44x |          0.58x |     1.08x |
| `hist`                     |       0.318 |        0.578 |     0.504 |        0.62x |          0.63x |     1.15x |
| `iir_blur`                 |       2.168 |        1.355 |     1.333 |        1.61x |          1.63x |     1.02x |
| `interpolate`              |       0.558 |        1.406 |     1.385 |        0.39x |          0.40x |     1.01x |
| `lens_blur`                |       0.459 |        2.744 |     2.877 |        0.17x |          0.16x |     0.95x |
| `local_laplacian`          |       1.313 |        2.852 |     3.000 |        0.45x |          0.44x |     0.95x |
| `max_filter`               |       7.104 |       11.255 |    11.591 |        0.62x |          0.61x |     0.97x |
| `nl_means`                 |      10.474 |       20.563 |    16.148 |        0.49x |          0.65x |     1.27x |
| `stencil_chain`            |       1.410 |        1.422 |     1.480 |        0.97x |          0.95x |     0.96x |
| `unsharp`                  |       0.215 |        0.231 |     0.221 |        0.92x |          0.97x |     1.05x |
| **GeoMean**                |           — |            — |         — |   **0.580x** |     **0.609x** | **1.03x** |

"PGAS Step" is v2 PGAS time / new PGAS time (machine-independent of manual
timing noise; manual `compositing` CPU measured 0.294 ms here vs. 0.498 ms in
v2). Regressions are where v2's ranking on under-sized inputs happened to favor
a schedule that is also good at full size (`bgu`) or where a good candidate now
fails (`depthwise_separable_conv` CPU, below).

#### Remaining Gaps and Next Steps

1. ~~**Stale `bound_extent` after legalization**~~ — **Fixed** (see
   [Follow-Up](#follow-up-stale-bounds-gpu-timing-and-interleaved-evaluation-2026-12)).
   TensorTiler attached `.bound_extent()` from a mis-modeled anchor box; Rule 4
   now re-derives the required region at the final compute_at loop and drops
   bounds that do not cover it.
2. **Compile-bound budgets on deep DAGs**: median compiles of 5–14 s still allow
   only a few full-pipeline measurements per 30 s on `bgu`, `camera_pipe`,
   `interpolate`, `lens_blur` and `local_laplacian`; these keep their v2
   schedules, and spike S2 confirmed whole-pipeline cut re-tournament cannot
   finish even at 60 s.
3. **Items 6 and 8 completed** in the fourth follow-up below; with item 1
   dropped, `RuleLegality` and `AnalyticalPruner` remain the legality authority.
4. The `>2x` vs. handwritten goal is not met: after the fourth follow-up below,
   paired GeoMean is CPU `0.663x` (6/17 wins) and GPU `0.679x` (3/17 wins);
   handwritten schedules still win on 11/17 CPU and 14/17 GPU apps.

#### Follow-Up: Stale Bounds, GPU Timing, and Interleaved Evaluation (2026-12)

- **Stale `bound_extent` (gap 1, fixed)**: for a root host, `init_root_tile_box`
  uses the host's register-tile extents as the box per iteration of its parallel
  loop. When that loop is a fused `(y, b)` with the tile loops inside it
  (`pointwise_convolved`), the real box is a full row, so TensorTiler bounded
  `depthwise_convolved` to `x` = 3 where Halide needs 112.
  `apply_rule4_hardware_binding_and_legality` now rebuilds each anchor stage's
  final loop nest, takes the per-iteration consumer box at `compute_at_var`,
  maps it through `compute_exact_producer_box_extents` (`box_required`), and
  drops any bound smaller than the required region (dropping never invalidates a
  schedule). `depthwise_separable_conv` CPU Phase 3 now compiles 12/12
  candidates (was 11/12); the pass dropped no bound on `max_filter`, `iir_blur`,
  `simple_blur`, `harris` or `hist`, and adds no measurable Phase 2 time. Test:
  `test_bound_extents_cover_compute_site` (fails without the pass).
- **`bgu` GPU regression (measurement, fixed)**: the search was not at fault —
  Phase 2's rank-0 tree is the best candidate — but the same tree measured
  0.62–3.79 ms across runs with a 0.1 s benchmark window, because GPU clocks
  idle down during compile gaps. With only 3 of 12 rounds measurable (7.8 s
  compiles), one slow window shipped round 2 (1.38 ms). GPU targets now use
  `search.gpu_timing_min_sec = 0.5` (RunGen's ground-truth window): rank 0
  measured 0.606–0.636 ms in 8/8 runs and `bgu` GPU ships 0.673 ms (0.87x
  manual, was 0.45x).
- **Interleaved evaluation**: `eval_apps.py` now builds every scheduler for an
  app first, then launches the binaries in balanced ABBA order (`--repeats`,
  default 4; one process per launch), reporting median time and the median of
  per-round paired speedups with their min–max band. Separate launches of one
  binary vary by up to ~20% on CPU (`iir_blur` 14.4–16.9 ms), and a single slow
  manual launch had inflated `depthwise_separable_conv` GPU from 0.29x to 0.47x
  vs. manual in a single-launch sweep.

Interleaved sweeps (`manual` vs. `pgas`, 30 s budget, 4 ABBA launches each; v4
column is the single-launch sweep above):

| App                        | GPU Manual (ms) | GPU PGAS (ms) | GPU vs Manual (band) | v4 GPU | CPU Manual (ms) | CPU PGAS (ms) | CPU vs Manual (band) | v4 CPU |
| :------------------------- | --------------: | ------------: | -------------------: | -----: | --------------: | ------------: | -------------------: | -----: |
| `bgu`                      |           0.585 |         0.673 |    0.87x (0.87–0.91) |  0.45x |          10.024 |        36.580 |    0.27x (0.27–0.28) |  0.43x |
| `bilateral_grid`           |           0.281 |         0.549 |    0.51x (0.51–0.56) |  0.52x |           3.336 |         5.313 |    0.63x (0.62–0.64) |  0.62x |
| `camera_pipe`              |           0.455 |         1.222 |    0.37x (0.36–0.38) |  0.37x |           0.824 |         1.589 |    0.52x (0.52–0.52) |  0.53x |
| `compositing`              |           0.458 |         0.186 |    2.47x (2.14–2.47) |  2.63x |           0.276 |         0.284 |    0.98x (0.97–1.01) |  1.03x |
| `conv_layer`               |           0.974 |         1.048 |    0.93x (0.92–0.94) |  0.92x |          22.752 |        16.720 |    1.36x (1.29–1.40) |  1.39x |
| `cuda_mat_mul`             |           0.202 |         0.259 |    0.78x (0.69–0.88) |  0.76x |               — |             — |                    — |      — |
| `depthwise_separable_conv` |           0.043 |         0.149 |    0.29x (0.28–0.48) |  0.22x |           0.129 |         0.532 |    0.24x (0.24–0.24) |  0.24x |
| `harris`                   |           0.123 |         0.280 |    0.44x (0.42–0.57) |  0.58x |           1.293 |         0.880 |    1.47x (1.31–1.48) |  1.38x |
| `hist`                     |           0.322 |         0.504 |    0.64x (0.63–0.64) |  0.63x |           1.712 |         2.426 |    0.70x (0.66–0.73) |  0.66x |
| `iir_blur`                 |           2.168 |         1.301 |    1.67x (1.62–1.67) |  1.63x |          14.978 |        15.014 |    1.00x (0.97–1.03) |  0.98x |
| `interpolate`              |           0.535 |         1.298 |    0.41x (0.41–0.42) |  0.40x |          10.404 |        28.057 |    0.37x (0.36–0.38) |  0.32x |
| `lens_blur`                |           0.485 |         2.689 |    0.18x (0.17–0.18) |  0.16x |           6.617 |        20.923 |    0.32x (0.29–0.35) |  0.35x |
| `local_laplacian`          |           1.268 |         2.975 |    0.43x (0.43–0.43) |  0.44x |          24.565 |        58.287 |    0.42x (0.41–0.43) |  0.41x |
| `max_filter`               |           6.879 |        11.092 |    0.62x (0.61–0.63) |  0.61x |         102.129 |        93.365 |    1.10x (1.08–1.16) |  1.32x |
| `nl_means`                 |          10.267 |        15.596 |    0.66x (0.66–0.66) |  0.65x |          42.380 |        44.992 |    0.94x (0.93–0.96) |  0.90x |
| `simple_blur`              |               — |             — |                    — |      — |           5.046 |         4.551 |    1.09x (1.07–1.15) |  1.26x |
| `stencil_chain`            |           1.387 |         1.447 |    0.96x (0.95–0.98) |  0.95x |           6.770 |         8.398 |    0.75x (0.68–0.81) |  0.67x |
| `unsharp`                  |           0.229 |         0.233 |    0.98x (0.91–1.04) |  0.97x |           3.295 |         3.756 |    0.88x (0.86–0.90) |  1.14x |
| **GeoMean**                |                 |               |           **0.638x** | 0.609x |                 |               |           **0.668x** | 0.699x |

With measurement noise now bounded, **search-to-search variance** dominates the
remaining differences between sweeps (same code, different runs):

1. **Compile-bound search** (gap 2): `bgu` CPU spent 8 s in Phase 2 and compiled
   at a 21.7 s median, so 1/12 candidates was measured and the first to compile
   shipped (20.9 ms in one sweep, 36.6 ms in the next). `bgu` GPU also spends
   7.4 s of 30 s in Phase 2.
2. **Unmeasured fast-path guards**: on `depthwise_separable_conv` CPU the
   `.specialize()` guards from `synthesize_fast_path_guards` are worth 2.4x
   (0.55 → 0.23 ms), but ship only if a guarded tree is measured (a Phase 4
   `SynthesizeGuards` neighbor or the confirmation step). The pool admits a
   batch's first wave before any compile time is observed, so Phase 4 overruns
   into the confirmation reserve and the guarded tree is often never timed
   (0.219 ms in one sweep, 0.532 ms in the next). Seeding admission with the
   previous batch's compile median would keep the reserve.
3. **Halide internal error**: one `bgu` GPU candidate trips
   `FuseGPUThreadLoops.cpp` `merge_repeated_allocations` ("Mismatched register
   allocations share the name blurx"), wasting a 7.8 s compile slot each run.
4. `bgu` GPU round-2 candidate is bimodal across processes (1.3 vs 2.5 ms); it
   never wins, but per-process state can matter for close rankings.

#### Second Follow-Up: Phase 2 Cost, Worker Count, and `FuseGPUThreadLoops` (2026-12)

- **Phase 2 footprint memo (variance item 1)**: 6.6 s of `bgu` CPU's 8.2 s Phase
  2 was ~46k `Internal::box_required` + `simplify` calls, mostly repeated.
  `compute_direct_producer_box_extents` is now memoized in a per-`DAGInfo`
  `BoxQueryCache` keyed by every input the answer depends on (producer/consumer,
  both nodes' bounds, consumer box, RVar slices), so entries stay valid when
  bounds are refined after analysis. Phase 2 output is identical (candidate
  lists diffed on `bgu` CPU and GPU) and takes 8.6 → 1.5 s on CPU and 7.2 → 3.2
  s on GPU. `bgu` CPU now measures 7/12 Phase 3 candidates instead of 0–1
  (shipping 22.6 ms instead of 20.9–36.6 ms).
- **Worker count (variance item 2)**: the depthwise guard loss was not unseeded
  admission (the pool already keeps compile medians per pipeline): the
  stale-bound fix made the twelfth Phase 3 candidate compile, Phase 3 ran past
  its budget, and the 7 s specialized compiles of Phase 4 / confirmation no
  longer fit. Doubling compile workers (4 → 8 on 16 cores) restored it in 3/3
  runs but made CPU timing noisier: the same `harris` tree measured 1.15–1.97 ms
  across runs (1.23–1.27 ms with 4 workers), so Phase 4 started from the wrong
  incumbent or stopped early and settled at 1.17–1.47 ms in 3/5 runs (4 workers:
  0.79–0.93 ms in 5/5). `search.parallel_compile_workers` now defaults to 0 =
  auto: half the physical cores for GPU targets, a quarter for CPU targets
  (capped at half); this is an empirical choice. With 4 CPU workers,
  `depthwise_separable_conv` still found its guarded tree (0.217 ms) once Phase
  2 and the bound fix were in.
- **CPU timing noise is not compile load**: timing the shipped `harris` RunGen
  binary right after 2 s of 0, 2, 4 or 8 busy cores (then suspended, as the pool
  does), 10 rotated trials each, gave the same median (2.04–2.07 ms) and spread
  (12–20%) at every load. The binary is instead **bimodal per launch**:
  0.81–0.90 ms or 1.69–1.79 ms at every `benchmark_min_time` from 0.1 to 0.5 s
  (0.1 s windows were almost always slow; 0.3–1.0 s mostly fast). `unsharp` and
  `conv_layer` show neither effect. A per-process state (buffer address aliasing
  or thread placement across the two CCDs are the leading suspects) makes one
  measurement of a tree unreliable for some pipelines, so a `HardwareProfile`
  probe of the worker count would tune the wrong knob.
- **`FuseGPUThreadLoops` internal error (variance item 3, fixed upstream-style
  in its own commit)**: a `compute_at` without a stage index matches the thread
  loop of every update stage, so a register Func gets one realization per stage
  under differently named loops over the same thread dimension;
  `merge_repeated_allocations` asserted equal loop names. It now merges by the
  thread dimension `rewrap()` uses. Regression test
  `correctness/gpu_register_computed_in_each_update`; all 54 `correctness_gpu_*`
  tests pass on CUDA.

Interleaved sweeps (4 ABBA launches each; GPU with 8 workers, CPU with 4 — the
new auto defaults on this 16-core host; "prev" is the first follow-up):

| App                        | GPU PGAS (ms) | GPU vs Manual (band) | prev GPU | CPU PGAS (ms) | CPU vs Manual (band) | prev CPU |
| :------------------------- | ------------: | -------------------: | -------: | ------------: | -------------------: | -------: |
| `bgu`                      |         0.629 |    0.97x (0.93–0.99) |    0.87x |        22.578 |    0.45x (0.41–0.48) |    0.27x |
| `bilateral_grid`           |         0.543 |    0.52x (0.50–0.52) |    0.51x |         5.429 |    0.62x (0.60–0.63) |    0.63x |
| `camera_pipe`              |         1.030 |    0.44x (0.44–0.47) |    0.37x |         1.583 |    0.52x (0.51–0.52) |    0.52x |
| `compositing`              |         0.175 |    2.69x (2.60–2.77) |    2.47x |         0.287 |    0.98x (0.94–0.99) |    0.98x |
| `conv_layer`               |         1.046 |    0.93x (0.91–0.93) |    0.93x |        17.915 |    1.28x (1.26–1.32) |    1.36x |
| `cuda_mat_mul`             |         0.251 |    0.75x (0.75–0.85) |    0.78x |             — |                    — |        — |
| `depthwise_separable_conv` |         0.152 |    0.30x (0.25–0.43) |    0.29x |         0.217 |    0.60x (0.60–0.63) |    0.24x |
| `harris`                   |         0.303 |    0.41x (0.41–0.51) |    0.44x |         0.871 |    1.49x (1.46–1.52) |    1.47x |
| `hist`                     |         0.515 |    0.63x (0.58–0.68) |    0.64x |         2.671 |    0.64x (0.63–0.67) |    0.70x |
| `iir_blur`                 |         1.335 |    1.61x (1.60–1.63) |    1.67x |        15.820 |    0.91x (0.85–1.14) |    1.00x |
| `interpolate`              |         1.287 |    0.41x (0.41–0.43) |    0.41x |        28.166 |    0.38x (0.37–0.44) |    0.37x |
| `lens_blur`                |         2.732 |    0.17x (0.16–0.19) |    0.18x |        20.185 |    0.33x (0.31–0.38) |    0.32x |
| `local_laplacian`          |         2.884 |    0.44x (0.44–0.46) |    0.43x |        59.744 |    0.42x (0.39–0.43) |    0.42x |
| `max_filter`               |        11.114 |    0.62x (0.61–0.62) |    0.62x |        92.337 |    1.01x (1.01–1.21) |    1.10x |
| `nl_means`                 |        13.977 |    0.73x (0.73–0.74) |    0.66x |        45.158 |    0.94x (0.93–0.94) |    0.94x |
| `simple_blur`              |             — |                    — |        — |         4.352 |    1.19x (1.14–1.21) |    1.09x |
| `stencil_chain`            |         1.441 |    0.96x (0.96–0.97) |    0.96x |         7.553 |    0.65x (0.62–0.67) |    0.75x |
| `unsharp`                  |         0.231 |    0.99x (0.93–1.05) |    0.98x |         3.155 |    1.01x (0.98–1.07) |    0.88x |
| **GeoMean**                |               |           **0.651x** |   0.638x |               |           **0.719x** |   0.668x |

Remaining sweep-to-sweep differences of ±10% on `iir_blur`, `max_filter` and
`stencil_chain` CPU come mostly from the manual baseline's own launch-to-launch
spread across sessions (e.g. `stencil_chain` manual 6.77 vs 4.90 ms), which
paired ratios remove only within a sweep.

#### Third Follow-Up: `harris` Dual-CCD Cause, `WorkerPool` Compile Accounting, and Pyramid Cut Fixes (2026-12)

- **`harris` CPU bimodality diagnosed**: per-iteration probing of `harris_pgas`
  (`1536x2560`, 32 parallel strips of 80 rows on 32 logical threads) showed that
  Windows initially packs Halide's worker threads onto CCD0 (`ccd0=30..32`,
  `ccd1=0..2`), thrashing CCD0's 32 MB L3 on the 62 MB working set (`47 MB`
  input + `15 MB` output) at `1.7–1.9 ms` for the first ~250 calls (~0.45 s)
  before spreading threads across both CCDs (`ccd0=18..22`, `ccd1=10..14`) into
  64 MB combined L3 (`0.65–0.90 ms`). Pinning 16 threads across physical cores
  (`0x55555555`) removes the slow mode immediately (`0.80 ms`), while pinning 16
  threads to CCD0 (`0xFFFF`) stays flat at `1.77 ms`; `harris_manual` (`80`
  strips of 32 rows) balances via work stealing. Capped CPU
  `Halide::Tools::benchmark` `max_time` at `2.0 * min_time` (instead of `4.0 *`)
  so mid-window transitions do not multiply timing overhead.
- **`WorkerPool` compile-time accounting**: `WorkerPool` suspends peer workers
  via `NtSuspendProcess` while timing a ready candidate, yet `Slot` wall time
  (and the worker's own `steady_clock` `compile_sec`) kept counting suspension
  time as compile time—causing `may_start()` to falsely abort Phase 4 with
  `Batch budget expired` whenever `timing_min_sec` was raised. `Slot` now tracks
  paused duration (`elapsed_compile_sec`) and writes the un-suspended compile
  time into `CandidateRunResult::compile_sec` (`harris` CPU `1.3 s` median
  compile, 44 evaluations in 29 s, shipping `0.890 ms` vs. `1.311 ms` manual =
  `1.45x`).
- **Deep pyramid Phase 3b & GPU mega-kernel fixes**:
  - Raised `search.skew_max_subgraphs` (`24 → 64`), which had silently skipped
    Phase 3b (`run_skew_standalone_fallback`) on `local_laplacian` CPU (30
    subgraphs) and `lens_blur` GPU (26 subgraphs).
  - Capped GPU upsample fusion chains in `FusionDP` at `<= 2` octaves (by
    propagating the downstream non-cut minimum `pyramid_octave`, since pointwise
    level outputs had previously reset the chain byte counter), splitting
    `local_laplacian` GPU's 48-node `sg 0` (`16.4 s` compile) into `<= 21`-node
    subgraphs (`6.8 s` compile).
  - Passed `build_subgraph_candidate_pools`'s precomputed baseline into
    `enumerate_subgraph_candidates` so multi-subgraph pipelines do not
    re-generate the whole-DAG baseline 26–30 times in Phase 2.
  - Gated `RuleReduction`'s `apply_cpu_pure_update_stage` parallelization by
    per-stage work (`>= min_parallel_work_ops`, `4x` when `> 4` stages) so
    many-stage small-work update chains do not emit redundant barriers.
  - Tests: `test_gpu_upsample_octave_cap_and_multistage_parallel_guard`; all 6
    `profile_guided` CTests pass.

Interleaved sweeps (4 ABBA launches each; GPU with 8 workers, CPU with 4; "prev"
is the second follow-up):

| App                        | GPU PGAS (ms) | GPU vs Manual (band) | prev GPU | CPU PGAS (ms) | CPU vs Manual (band) | prev CPU |
| :------------------------- | ------------: | -------------------: | -------: | ------------: | -------------------: | -------: |
| `bgu`                      |         0.613 |    0.94x (0.90–0.99) |    0.97x |        23.592 |    0.42x (0.42–0.43) |    0.45x |
| `bilateral_grid`           |         0.547 |    0.51x (0.51–0.51) |    0.52x |         5.391 |    0.63x (0.61–0.65) |    0.62x |
| `camera_pipe`              |         1.029 |    0.44x (0.44–0.49) |    0.44x |         1.593 |    0.52x (0.51–0.52) |    0.52x |
| `compositing`              |         0.186 |    2.46x (2.25–2.66) |    2.69x |         0.286 |    0.97x (0.95–0.97) |    0.98x |
| `conv_layer`               |         1.046 |    0.92x (0.90–0.93) |    0.93x |        16.596 |    1.33x (1.29–1.44) |    1.28x |
| `cuda_mat_mul`             |         0.244 |    0.77x (0.69–0.81) |    0.75x |             — |                    — |        — |
| `depthwise_separable_conv` |         0.149 |    0.28x (0.27–0.40) |    0.30x |         0.217 |    0.60x (0.59–0.60) |    0.60x |
| `harris`                   |         0.271 |    0.45x (0.45–0.46) |    0.41x |         0.890 |    1.45x (1.42–1.51) |    1.49x |
| `hist`                     |         0.497 |    0.64x (0.64–0.70) |    0.63x |         2.335 |    0.73x (0.69–0.84) |    0.64x |
| `iir_blur`                 |         1.289 |    1.65x (1.65–1.67) |    1.61x |        15.687 |    0.99x (0.92–1.14) |    0.91x |
| `interpolate`              |         0.916 |    0.59x (0.56–0.60) |    0.41x |        28.684 |    0.39x (0.36–0.41) |    0.38x |
| `lens_blur`                |         1.495 |    0.30x (0.30–0.33) |    0.17x |        20.798 |    0.31x (0.29–0.35) |    0.33x |
| `local_laplacian`          |         2.487 |    0.51x (0.51–0.53) |    0.44x |        60.204 |    0.41x (0.40–0.42) |    0.42x |
| `max_filter`               |        10.988 |    0.62x (0.62–0.63) |    0.62x |        90.286 |    1.08x (1.07–1.13) |    1.01x |
| `nl_means`                 |        14.264 |    0.73x (0.72–0.74) |    0.73x |        45.172 |    0.94x (0.94–0.94) |    0.94x |
| `simple_blur`              |             — |                    — |        — |         4.529 |    1.09x (1.07–1.11) |    1.19x |
| `stencil_chain`            |         1.453 |    0.96x (0.95–0.96) |    0.96x |         9.120 |    0.69x (0.66–0.83) |    0.65x |
| `unsharp`                  |         0.229 |    0.96x (0.95–0.96) |    0.99x |         3.235 |    1.00x (0.97–1.04) |    1.01x |
| **GeoMean**                |               |           **0.691x** |   0.651x |               |           **0.725x** |   0.719x |

#### Fourth Follow-Up: Spike S2 (No-Go), `.prefetch()` / Isolation Fixes, Item 6 Unification, and Item 8 Cleanup (2026-12)

- **`.prefetch()` restricted to `PlacementKind::ComputeRoot`**: 60 s CPU runs
  exposed a `1,831.79 ms` blowup on `local_laplacian` CPU caused by
  `.prefetch(..., pg_xo, pg_xo, 2)` on `ComputeAt` stage `f4`, whose symbolic
  enclosing `pg_yi` loop bounds forced Halide to emit a ~1,000-row inner
  `prefetch_reduce` loop. Restricting `.prefetch()` emission and legality to
  `ComputeRoot` targets (`RuleLegality`, `RulePlacement`, `TournamentSearch`)
  restores `local_laplacian` CPU at 60 s to `55.66 ms`.
- **Isolated sub-pipeline helper remapping & `graft_reserve` cap removal**:
  `remap_candidate_to_isolated_subdag` (`SandboxedRunner.cpp`) previously
  returned `false`—silently falling back to full-DAG compilation—when a shared
  helper (`repeat_edge$2`) had `compute_at_func` in a peer subgraph (`lens_blur`
  GPU `sg_5`: `28.09 s` compile). Inlining or rooting cross-subgraph helpers
  inside the isolated sub-pipeline drops `sg_5` compile from `21–28 s` to
  `1.71 s` (`0.241 ms`). Also removed the hardcoded `9.5 s` cap on
  `graft_reserve` in `TournamentSearch.cpp` so Phase 3c scales with budget.
- **Spike S2 (`cut-boundary re-tournament`) -> No-Go (item 3 dropped)**:
  prototyped `build_cut_boundary_retournament_candidates` on `lens_blur` and
  `local_laplacian` (CPU + GPU, 60 s budget, `graft_frac = 0.90`). All 4 runs
  timed out evaluating whole-pipeline `phase3c_finalists` (`ok=0/3` or `0/4`,
  `14.7–26.4 s` compiles, `best=-1`), yielding no speedup; the S2 prototype was
  reverted while keeping the `.prefetch()` and isolation fixes.
- **Unified placement representation (item 6 done)**: merged `SharedStageInSpec`
  and `CloneInSpec` into `VirtualStageSpec` (`FuncScheduleSpec::virtual_nodes`,
  `WrapEdge` and `SplitCone`), ported `by == 1`, `compute_with_peer_func`, CPU
  `hoist_storage`, and `reg_unroll_x`/`reg_unroll_y` parity into
  `ScheduleGraph.cpp`, removed duplicate apply/emit paths in `ScheduleTree.cpp`
  and `ScheduleEmitter.cpp`, and bumped ScheduleTree JSON to `"version": 2` with
  automatic v1 migration on parse.
- **Config cleanup (item 8 done)**: removed unused `TuningConfig` fields
  (`multiscale_cut_octave_stride`, `large_dag_cut_l2_fraction`,
  `scatter_simd_penalty`) from `TuningConfig.h/.cpp` and `default_config.json`.
- **Tests**: added
  `test_prefetch_root_only_isolated_helper_and_v2_json_migration`
  (`profile_guided_test_units`); all 6 `profile_guided` CTests pass.

Interleaved v9 validation sweeps (4 ABBA launches each, 30 s budget; GPU with 8
workers, CPU with 4; "prev" is the third follow-up):

| App                        | GPU PGAS (ms) | GPU vs Manual (band) | prev GPU | CPU PGAS (ms) | CPU vs Manual (band) | prev CPU |
| :------------------------- | ------------: | -------------------: | -------: | ------------: | -------------------: | -------: |
| `bgu`                      |         0.564 |    1.03x (0.98–1.04) |    0.94x |        36.141 |    0.28x (0.27–0.28) |    0.42x |
| `bilateral_grid`           |         0.732 |    0.39x (0.38–0.42) |    0.51x |         5.289 |    0.63x (0.63–0.64) |    0.63x |
| `camera_pipe`              |         1.027 |    0.44x (0.44–0.44) |    0.44x |         1.662 |    0.51x (0.50–0.56) |    0.52x |
| `compositing`              |         0.194 |    2.37x (2.26–2.39) |    2.46x |         0.279 |    0.99x (0.98–0.99) |    0.97x |
| `conv_layer`               |         1.556 |    0.63x (0.62–0.64) |    0.92x |        16.969 |    1.31x (1.23–1.38) |    1.33x |
| `cuda_mat_mul`             |         0.247 |    0.90x (0.80–0.91) |    0.77x |             — |                    — |        — |
| `depthwise_separable_conv` |         0.137 |    0.30x (0.27–0.35) |    0.28x |         0.550 |    0.24x (0.23–0.25) |    0.60x |
| `harris`                   |         0.274 |    0.45x (0.42–0.56) |    0.45x |         0.873 |    1.43x (1.42–1.52) |    1.45x |
| `hist`                     |         0.449 |    0.70x (0.69–0.73) |    0.64x |         2.303 |    0.73x (0.69–0.75) |    0.73x |
| `iir_blur`                 |         1.295 |    1.65x (1.65–1.65) |    1.65x |        15.776 |    1.01x (0.91–1.16) |    0.99x |
| `interpolate`              |         0.933 |    0.58x (0.56–0.59) |    0.59x |        28.253 |    0.39x (0.36–0.42) |    0.39x |
| `lens_blur`                |         1.570 |    0.31x (0.28–0.36) |    0.30x |        19.371 |    0.36x (0.33–0.40) |    0.31x |
| `local_laplacian`          |         2.445 |    0.52x (0.51–0.52) |    0.51x |        72.880 |    0.33x (0.30–0.35) |    0.41x |
| `max_filter`               |        10.959 |    0.62x (0.62–0.62) |    0.62x |        93.703 |    1.04x (0.99–1.09) |    1.08x |
| `nl_means`                 |        13.914 |    0.73x (0.72–0.74) |    0.73x |        44.747 |    0.93x (0.93–0.94) |    0.94x |
| `simple_blur`              |             — |                    — |        — |         4.504 |    1.09x (1.06–1.11) |    1.09x |
| `stencil_chain`            |         1.429 |    0.97x (0.96–0.98) |    0.96x |         9.012 |    0.65x (0.55–0.75) |    0.69x |
| `unsharp`                  |         0.232 |    0.93x (0.93–0.94) |    0.96x |         3.127 |    1.02x (0.99–1.09) |    1.00x |
| **GeoMean**                |               |           **0.679x** |   0.691x |               |           **0.663x** |   0.725x |

At a 30 s budget, `depthwise_separable_conv` CPU (`0.550 ms` vs. `0.217 ms` in
v8) and `bgu` CPU (`36.14 ms` vs. `23.59 ms`) sit on the Phase 4 / Phase 3a
budget boundary (`SynthesizeGuards` recovers `depthwise_separable_conv` to
`0.229 ms` at 60 s), and `bgu` GPU now beats handwritten (`0.564 ms`, `1.03x`).

#### Fifth Follow-Up: General Items 1–4, Unit Test Coverage, and v10 Sweeps (2026-12)

- **Item 1 (Multi-scale pyramid cuts, direct-edge TLB pruner, and Phase 3c
  budget)**:
  - `FusionDP.cpp`: keeps single-consumer same-octave CPU apex helpers
    (`pyramid_octave >= 5 && <= multiscale_min_cut_bytes`) fused with their
    consumer (`local_laplacian` subgraphs `30 → 19`).
  - `RuleHelpers.h/.cpp` & `AnalyticalPruner.cpp`: switched
    `propagate_tile_across_edge` from transitive
    `compute_exact_producer_box_extents` to direct-edge
    `compute_direct_producer_box_extents` (with transitive fallback only when no
    direct edge matches) so upstream `ComputeRoot` downsamples do not bloat TLB
    leaf page counts (`local_laplacian` `sg 0` went from `0/219` feasible with
    `soft_fallback_used=true` to `176/203` feasible and `0` TLB rejections),
    handled trivial full-extent `(co, ci)` planar channel splits while
    preserving `Parallel`, fixed a dangling `fp` reference in
    `evaluate_and_repair_rule3_tlb_pages`, and added progressive X-strip /
    `tile_y` TLB repair.
  - `TournamentSearch.cpp`: raised `large_dag` (`>= 48` nodes)
    `phase3c_finalists` `graft_frac` from `0.58` to `0.90`.
- **Item 2 (Compile starvation & Phase 3a fast-path guards)**:
  - `RulePlacement.cpp`: enabled work-conserving zero-spatial-halo multi-stage
    sliding/subtile fusion (`zero_spatial_halo`).
  - `RuleTiling.cpp` & `RuleGenerator.cpp`: kept trailing small channels
    (`<= 2 * reg_unroll_cap`, e.g., `c = 12` on `bgu` `line`) inner serial in
    `select_cpu_vector_and_secondary_dims` instead of forcing outer 12x
    recompute (`bgu` CPU `36.14 → 21.36 ms`), emitted
    `inner_permute_non_stride1` in section 1 for multi-dim grids, and attached
    `synthesize_fast_path_guards` onto priority CPU candidates for compact
    (`<= 2` subgraphs, `< 10` nodes) DAGs so Phase 3a times `.specialize()` fast
    paths directly (`depthwise_separable_conv` CPU `0.550 → 0.237 ms`).
- **Item 3 (GPU two-level `.in().in()` register staging & channel unrolling)**:
  - `RulePlacement.cpp`, `ScheduleGraph.cpp`, `ScheduleTree.cpp`: enabled
    two-level `GPUShared -> MemoryType::Register` staging in
    `try_attach_register_load_stage_in` when per-thread producer register
    footprints fit `<= gpu_thread_local_max_bytes`, storing full N-D
    `bound_extents` on `VirtualStageSpec` (with JSON serialization and
    `structural_hash()`) and emitting `bound_extent` across all dims `0..N-1`.
  - `RuleTiling.cpp`: allowed small-constant channel unrolling
    (`specialized_back_c`) alongside `coarsen_x`/`coarsen_y` when
    `c_ext * cx * cy <= reg_unroll_cap` (`bilateral_grid` GPU
    `0.732 → 0.513 ms`, `depthwise_separable_conv` GPU `0.137 → 0.123 ms`).
- **Item 4 (CPU outer work-stealing granularity)**:
  - `RuleTiling.cpp`: refined `req_ty` when total parallel tasks
    (`(dy / req_ty) * x_tile_trips * outer_extra_trips`) `< 2 * eff_threads` and
    per-task ops stay `>= min_parallel_work_ops` (`max_filter` CPU
    `1.04x → 1.14x`, `simple_blur` `1.09x → 1.26x`).
- **Tests**: linked `TournamentSearch.cpp` into `profile_guided_test_units` and
  added `test_direct_producer_box_tlb_and_items_1_to_4` and
  `test_dag_analyzer_cache_and_tournament` covering `RuleHelpers`,
  `AnalyticalPruner`, `DAGAnalyzer`, `ScheduleCache`, and `TournamentSearch`;
  all 6 `profile_guided` CTests pass.

Interleaved v10 validation sweeps (4 ABBA launches each, 30 s budget; GPU with 8
workers, CPU with 4; "prev" is v9):

| App                        | GPU PGAS (ms) | GPU vs Manual (band) | prev GPU | CPU PGAS (ms) | CPU vs Manual (band) | prev CPU |
| :------------------------- | ------------: | -------------------: | -------: | ------------: | -------------------: | -------: |
| `bgu`                      |         0.571 |    1.06x (0.98–1.08) |    1.03x |        21.359 |    0.49x (0.48–0.50) |    0.28x |
| `bilateral_grid`           |         0.513 |    0.57x (0.52–0.60) |    0.39x |         5.563 |    0.63x (0.61–0.64) |    0.63x |
| `camera_pipe`              |         1.057 |    0.43x (0.42–0.44) |    0.44x |         1.626 |    0.52x (0.52–0.53) |    0.51x |
| `compositing`              |         0.168 |    2.78x (2.71–2.86) |    2.37x |         0.301 |    1.20x (0.99–1.72) |    0.99x |
| `conv_layer`               |         1.550 |    0.63x (0.61–0.63) |    0.63x |        17.289 |    1.37x (1.30–1.37) |    1.31x |
| `cuda_mat_mul`             |         0.253 |    0.80x (0.70–0.83) |    0.90x |             — |                    — |        — |
| `depthwise_separable_conv` |         0.123 |    0.36x (0.36–0.37) |    0.30x |         0.237 |    0.57x (0.56–0.59) |    0.24x |
| `harris`                   |         0.291 |    0.45x (0.43–0.52) |    0.45x |         0.944 |    1.36x (1.29–1.46) |    1.43x |
| `hist`                     |         0.425 |    0.76x (0.75–0.77) |    0.70x |         2.432 |    0.71x (0.65–0.75) |    0.73x |
| `iir_blur`                 |         1.299 |    1.65x (1.64–1.65) |    1.65x |        14.071 |    1.04x (1.01–1.18) |    1.01x |
| `interpolate`              |         0.938 |    0.57x (0.56–0.57) |    0.58x |        24.884 |    0.42x (0.41–0.48) |    0.39x |
| `lens_blur`                |         1.588 |    0.30x (0.29–0.32) |    0.31x |        19.279 |    0.33x (0.32–0.43) |    0.36x |
| `local_laplacian`          |         2.285 |    0.56x (0.56–0.57) |    0.52x |        83.647 |    0.29x (0.29–0.30) |    0.33x |
| `max_filter`               |        11.079 |    0.62x (0.61–0.63) |    0.62x |        87.292 |    1.14x (1.05–1.39) |    1.04x |
| `nl_means`                 |        15.585 |    0.66x (0.65–0.66) |    0.73x |        45.242 |    0.95x (0.94–0.96) |    0.93x |
| `simple_blur`              |             — |                    — |        — |         4.017 |    1.26x (1.23–1.28) |    1.09x |
| `stencil_chain`            |         1.442 |    0.96x (0.95–0.96) |    0.97x |        10.736 |    0.58x (0.57–0.60) |    0.65x |
| `unsharp`                  |         0.253 |    0.87x (0.86–0.89) |    0.93x |         3.464 |    0.98x (0.96–1.02) |    1.02x |
| **GeoMean**                |               |           **0.701x** |   0.679x |               |           **0.730x** |   0.663x |

#### Sixth Follow-Up: GPU Scatter/Inlining/Tiling Fixes, CPU Sliding-Window Warm-Up & Phase 3 Budget Protection (2026-12)

- **GPU scatter, reduction, and gather-table improvements
  (`GPU GeoMean 0.701x → 0.850x`)**:
  - `FusionDP.cpp`: extended `spatially_pure_scatter` to GPU (`bilateral_grid`
    cuts pointwise `(x, y)` consumer `blurz` via `"scatter_consumer_root"` while
    `histogram` lives in `GPUShared` at `blurz.pg_bx` with zero global atomics,
    **`0.513 → 0.223 ms`**, **`1.25x`** over handwritten); required
    `cnode->pyramid_octave != node.pyramid_octave` for
    `has_upsample_octave_change` and skipped single-producer `upx` half-steps
    from `multiscale_boundary` (`lens_blur` subgraphs `26 → 13`,
    **`1.588 → 0.856 ms`**); added 2-pass `gpu_subgraph_partition` splitting
    `>= 18`-non-wrapper-node GPU subgraphs near 50/50 DFS upstream cone size
    (`camera_pipe` **`1.057 → 0.721 ms`**).
  - `DAGAnalyzer.cpp` & `RulePlacement.cpp`: added `inline_oversized_shared` and
    `allow_large_table_inline` for `>= 64 MB`, `<= 2`-consumer, 1-stage 3D+/4D+
    tables (`local_laplacian` `gPyramid0`/`lPyramid0` **`2.285 → 1.358 ms`**
    \[`0.93x`\]; `max_filter` `vert` **`11.079 → 8.127 ms`** \[`0.84x`\], even
    when `DAGAnalyzer` clears `has_data_dependent_gather` on local `(x, y)`
    shifts).
  - `RuleTiling.cpp` & `RuleReduction.cpp`: scoped `is_contraction_epilogue`
    strictly to `node.preferred_reuse_lane_dim >= 0` (eliminating false 48-reg
    caps on non-contractions); unrolled small trailing `c <= 4` in 3D (`hist`
    `output`, `compositing` **`3.28x`**) while capping 4D `back()` unrolling to
    `<= 2` and keeping 4D `node.is_output` batch axes (`b = 4`) in `GPUBlock`
    rather than serial `GPUThread` (`depthwise_separable_conv`, with block-level
    `Register` promotion for `pointwise_convolved`); added 1D GPU
    `AtomicParallel` (`severe_sm_underfill`, `hist` **`0.425 → 0.328 ms`**
    \[`0.97x`\]) and coalesced 2D+ multi-`RVar` `GPUThread` scatter +
    `atomic()`.
  - `RulePlacement.cpp` & `RuleHelpers.cpp`: bypassed `GPUShared` for
    zero-cross-thread-reuse 1:1 pointwise inlineable stages (`harris`
    **`0.291 → 0.137 ms`** \[`0.91x`\]); fixed `affine_same_rank` rank checks
    (`>=` with per-dim extent/channel verification),
    `try_attach_register_load_stage_in` (`!is_gpu_sh` bug,
    `binds_rvar_to_pure_dim`, multi-hop stencils), and
    `adapt_gpu_shared_in_threads` `float4` vectorization (`conv_layer`
    **`1.550 → 1.224 ms`**).
- **CPU conversion inlining, sliding-window warm-up modeling, and Phase 3 budget
  balance (`CPU GeoMean 0.730x → 0.748x`)**:
  - `RuleHelpers.cpp` & `RulePlacement.cpp`: prevented arithmetic color
    conversions (`gray` -> `Ix`/`Iy`) from matching
    `is_pure_input_boundary_wrapper` while allowing cheap
    single-site-per-consumer CPU conversions over raw/wrapped inputs (`Y` in
    `hist`) to inline across subgraphs (`hist` **`2.392 ms`**; `harris`
    **`1.285 ms`** \[`1.08x`\]).
  - `RuleTiling.cpp` & `AnalyticalPruner.cpp`: absorbed small (`<= 25%`) halo
    expansion slivers on internal CPU `ComputeRoot` checkpoints
    (`!node.is_output`) and preserved exact `1`-wave 2D sliding-window grids
    (`cur_tasks == eff_threads`); modeled cold-start `SlidingWindow` warm-up row
    overhead (`0.5 * (alloc_y - active_rows) / host.ty`) in
    `annotate_store_at_footprint` (`interpolate` **`24.88 → 21.85 ms`**, `bgu`
    **`21.36 → 8.28 ms`** \[`1.23x`\]).
  - `TournamentSearch.cpp` & `WorkerPool.cpp`: allowed `next == 0` in
    `may_start()`; enabled `unattributed_multi_sg` GPU `phase3b` with
    reduction/scatter prioritization and `SelfWrapRoot` inclusion; added
    `enforce_batch_hard_cap` exclusively on Phase 3b (`phase3a` never aborts
    Wave 1 mid-compile while `phase3b` stops before stealing `graft_reserve`);
    restricted `+2.5 s` `timing_deadline` grace to micro-batches
    (`budget_sec < 6.0`); focused `phase3c` on the top `1` grafted finalist
    whenever `phase3a` has `0` completions (`stencil_chain` GPU **`0.94x`**).
- **Tests**: added `test_gpu_scatter_inlining_and_tiling_rules` in
  `test/autoschedulers/profile_guided/test_units.cpp` covering boundary-wrapper
  arithmetic rejection, GPU `allow_large_table_inline` (`max_filter` `vert` &
  `local_laplacian` `gPyramid0`), `FusionDP` `scatter_consumer_root` & `upx`
  half-step non-cuts, 3D vs. 4D `specialized_back_c`, 1D GPU `AtomicParallel`,
  internal CPU checkpoint sliver absorption, and CPU single-site conversion
  inlining. All 6 `profile_guided` CTests pass.

Interleaved v11 validation sweeps (4 ABBA launches each, 30 s budget; GPU with 8
workers, CPU with 4; "prev" is v10):

| App                        | GPU Manual (ms) | GPU PGAS (ms) | GPU vs Manual (band) | prev GPU | CPU Manual (ms) | CPU PGAS (ms) | CPU vs Manual (band) | prev CPU |
| :------------------------- | --------------: | ------------: | -------------------: | -------: | --------------: | ------------: | -------------------: | -------: |
| `bgu`                      |           0.600 |         0.585 |    1.03x (0.97–1.08) |    1.06x |          10.294 |         8.275 |    1.23x (1.17–1.29) |    0.49x |
| `bilateral_grid`           |           0.280 |         0.223 |    1.25x (1.24–1.39) |    0.57x |           3.414 |         5.855 |    0.58x (0.58–0.59) |    0.63x |
| `camera_pipe`              |           0.511 |         0.721 |    0.71x (0.64–0.71) |    0.43x |           0.835 |         1.634 |    0.51x (0.50–0.52) |    0.52x |
| `compositing`              |           0.454 |         0.140 |    3.28x (2.92–3.87) |    2.78x |           0.276 |         0.286 |    0.97x (0.95–0.98) |    1.20x |
| `conv_layer`               |           0.978 |         1.224 |    0.79x (0.79–0.81) |    0.63x |          21.831 |        17.846 |    1.21x (1.17–1.40) |    1.37x |
| `cuda_mat_mul`             |           0.204 |         0.249 |    0.82x (0.75–0.88) |    0.80x |               — |             — |                    — |        — |
| `depthwise_separable_conv` |           0.044 |         0.137 |    0.37x (0.32–0.54) |    0.36x |           0.129 |         0.271 |    0.48x (0.48–0.49) |    0.57x |
| `harris`                   |           0.125 |         0.137 |    0.91x (0.91–1.12) |    0.45x |           1.412 |         1.285 |    1.08x (1.04–1.14) |    1.36x |
| `hist`                     |           0.319 |         0.328 |    0.97x (0.82–0.97) |    0.76x |           1.765 |         2.392 |    0.74x (0.72–0.77) |    0.71x |
| `iir_blur`                 |           2.130 |         1.367 |    1.56x (1.52–1.58) |    1.65x |          15.732 |        16.403 |    1.00x (0.92–1.04) |    1.04x |
| `interpolate`              |           0.557 |         1.370 |    0.41x (0.39–0.41) |    0.57x |          10.393 |        21.850 |    0.48x (0.44–0.52) |    0.42x |
| `lens_blur`                |           0.454 |         0.856 |    0.53x (0.50–0.54) |    0.30x |           6.424 |        19.432 |    0.33x (0.32–0.35) |    0.33x |
| `local_laplacian`          |           1.260 |         1.358 |    0.93x (0.91–0.97) |    0.56x |          23.900 |        78.192 |    0.31x (0.29–0.32) |    0.29x |
| `max_filter`               |           6.805 |         8.127 |    0.84x (0.84–0.84) |    0.62x |         104.386 |        89.294 |    1.18x (1.09–1.19) |    1.14x |
| `nl_means`                 |          10.165 |        20.943 |    0.49x (0.48–0.49) |    0.66x |          41.706 |        43.886 |    0.95x (0.94–0.95) |    0.95x |
| `simple_blur`              |               — |             — |                    — |        — |           4.916 |         4.012 |    1.24x (1.22–1.29) |    1.26x |
| `stencil_chain`            |           1.372 |         1.453 |    0.94x (0.94–0.96) |    0.96x |           6.442 |        10.159 |    0.64x (0.61–0.64) |    0.58x |
| `unsharp`                  |           0.231 |         0.276 |    0.85x (0.71–1.00) |    0.87x |           3.120 |         3.098 |    1.02x (0.98–1.04) |    0.98x |
| **GeoMean**                |                 |               |           **0.850x** |   0.701x |                 |               |           **0.748x** |   0.730x |

#### Remaining Gaps for Next Iteration

1. **Deep multi-octave CPU pyramids (`local_laplacian` `78 ms`, `lens_blur`
   `19.4 ms`, `interpolate` `21.9 ms`)**: 49–103 node composite LLVM
   compilations take `15–20 s` on Windows, leaving 30 s budgets tight for both
   `phase3b` `sg 0` and `phase3c_finalists`; `lens_blur` CPU's
   `cost_pyramid_push0` (`21.4 ms`) also uses 1D `64x1` parallel splits across
   `19,200` tasks instead of `(z, c)` slice-parallel outer loops
   (`has_slice_independent_pyramid`).
2. **CPU `stencil_chain` (`10.16 vs 6.44 ms`) & `camera_pipe`
   (`1.63 vs 0.84 ms`)**: `stencil_chain` `phase3a` only completes Wave 1 (`4`
   of `12` candidates at `~12.5 s`/compile) and still selects `512x120` (`4`
   segments) ahead of `384x640` (`16` uniform tasks); `camera_pipe` materializes
   `20` `StoreAtComputeAt` intermediate scanline ring buffers instead of
   inlining small `<= 2`-consumer Demosaic terms.
3. **GPU `depthwise_separable_conv` (`0.137 vs 0.044 ms`), `nl_means`
   (`20.94 vs 10.17 ms`), & `interpolate` (`1.37 vs 0.56 ms`)**:
   `depthwise_separable_conv` needs `depthwise_convolved.in()` `Register`
   `float4` staging + `(2x2)` output coarsening with `output` driven by
   `pointwise_convolved`'s `preferred_reuse_lane_dim`; `nl_means` still spills
   `non_local_means_sum` (`4` channels vs `3` in `non_local_means`) into
   `GPUShared` instead of `Register`.

______________________________________________________________________

## 7. Gap Analysis and Group-and-Measure Groundwork (2026-12)

A deep dive into why handwritten schedules still win found the gaps are
structural, not tuning (DESIGN.md Decision 12):

- **Templates cannot reach per-`Func` decisions.** CPU candidates come from
  whole-subgraph templates (`enumerate_cpu_subgraph_candidates`: lattice level ×
  tile ladder × fixed `{3,4,1}`-style micro-tiles), steered by ~5,000 branches
  and 108 config keys. The decisive handwritten choices are per `Func` and per
  edge: `local_laplacian` inlines `gPyramid[0]` into the two levels its consumer
  gathers and `clone_in`s it for `gPyramid[1]`; `lens_blur` computes its whole
  7-level pyramid inside one fused `(z, c)` slice loop; `stencil_chain` roots
  every 11th of 32 stages.
- **Measurement is too expensive where it matters.** 5–28 s compiles leave 5–40
  measured candidates per 30 s on the deep pipelines; the shipped
  `local_laplacian` CPU schedule was `budget_fallback` after 5 evaluations.
- **The cost terms behind handwritten decisions were missing**: gather
  selectivity, per-call allocation of intermediates, and task/barrier counts.

### 7.1 Fresh CPU Baseline (30 s, 4 ABBA launches, facts off)

GeoMean **0.809x** vs handwritten (5/17 wins: `bgu` 1.28x, `conv_layer` 1.38x,
`harris` 1.59x, `max_filter` 1.44x, `simple_blur` 1.21x). Worst:
`local_laplacian` 0.31x, `lens_blur` 0.36x, `interpolate` 0.48x, `camera_pipe`
0.50x, `depthwise_separable_conv` 0.62x, `bilateral_grid` 0.66x.

### 7.2 Roofline Floors and Per-App Targets

`roofline_probe` (Halide STREAM-scale and FMA kernels) measured CPU DRAM 24.3
GB/s, LLC 99.9 GB/s, FP32 761 GFLOP/s; GPU DRAM 520 GB/s, FP32 17.9 TFLOP/s.
`scripts/ceilings.py` runs `experiment=work` (compulsory I/O bytes; op counts
are reported but are not a lower bound because they include index math, clamps
and every `select` branch) and sets each target to
`max(manual / 2, floor / 0.85)`:

| App                        | I/O (MB) | Floor (ms) | Manual (ms) | Manual % roofline | Target (ms) | PGAS (ms) | PGAS / target |
| :------------------------- | -------: | ---------: | ----------: | ----------------: | ----------: | --------: | ------------: |
| `bgu`                      |     91.4 |      3.938 |      10.235 |               38% |       5.117 |     7.925 |          1.55 |
| `bilateral_grid`           |     30.0 |      0.315 |       3.435 |                9% |       1.717 |     5.212 |          3.03 |
| `camera_pipe`              |     24.3 |      0.255 |       0.819 |               31% |       0.410 |     1.651 |          4.03 |
| `compositing`              |    105.0 |      4.524 |       0.281 |       not binding |       0.140 |     0.287 |          2.05 |
| `conv_layer`               |     40.5 |      0.425 |      22.286 |                2% |      11.143 |    16.143 |          1.45 |
| `depthwise_separable_conv` |      9.2 |      0.096 |       0.131 |               74% |       0.113 |     0.272 |          2.40 |
| `harris`                   |     59.9 |      0.629 |       1.289 |               49% |       0.740 |     0.802 |          1.08 |
| `hist`                     |     22.5 |      0.236 |       1.711 |               14% |       0.855 |     2.369 |          2.77 |
| `iir_blur`                 |     90.0 |      3.877 |      14.667 |               26% |       7.334 |    16.047 |          2.19 |
| `interpolate`              |    105.0 |      4.524 |      10.354 |               44% |       5.322 |    21.846 |          4.10 |
| `lens_blur`                |      1.1 |      0.011 |       7.090 |                0% |       3.545 |    19.655 |          5.54 |
| `local_laplacian`          |     45.0 |      0.472 |      23.904 |                2% |      11.952 |    79.897 |          6.68 |
| `max_filter`               |     90.0 |      3.877 |     107.959 |                4% |      53.980 |    74.757 |          1.38 |
| `nl_means`                 |     90.0 |      3.877 |      41.664 |                9% |      20.832 |    43.674 |          2.10 |
| `simple_blur`              |    120.0 |      5.170 |       4.967 |              104% |       6.082 |     4.075 |          0.67 |
| `stencil_chain`            |     15.0 |      0.157 |       6.216 |                3% |       3.108 |     7.157 |          2.30 |
| `unsharp`                  |     90.0 |      3.877 |       3.774 |              103% |       4.562 |     4.261 |          0.93 |

`simple_blur` and `unsharp` handwritten schedules already run at the DRAM
roofline, so 2x is not physically reachable; PGAS meets their capped targets.
`compositing` reads far less than its declared inputs (not binding). Everything
else has 2x headroom; `local_laplacian`, `lens_blur`, `interpolate` and
`camera_pipe` are furthest from target.

### 7.3 Generator Interface Facts (`interface_facts=auto|on|off`)

Three generators declared buffer facts only on the manual path. They now take an
`interface_facts` GeneratorParam (`auto` keeps the old behavior), and
`eval_apps.py --interface-facts both` builds every scheduler with the facts off
and on. CPU: the `depthwise_separable_conv` filter-stride fact makes the
handwritten schedule **1.29x** faster but PGAS only 1.01x and `Adams2019` 1.04x;
`camera_pipe`'s even-size output bound changes nothing for anyone (and
`Adams2019` rejects it as a non-constant bound). `cuda_mat_mul` (alignment,
stride, bounds) is GPU-only and not yet swept.

### 7.4 Spike G1: Do Isolated Group Times Add Up?

`GroupEval` partitions a schedule into fusion groups and times the whole
pipeline and each group in isolation, interleaved over rounds
(`experiment=group_additivity`). Two measurement bugs surfaced and were fixed:

1. A group whose sink is a full-pipeline intermediate with `RoundUp` tails
   failed in isolation ("Output buffer accessed beyond max") because its output
   buffer was sized to the required region; the shared isolation path (also used
   by Phase 3) now sizes it to what the schedule computes
   (`round_up_computed_extents`).
2. A `compute_root` intermediate is allocated fresh on every call. On this
   Windows host that costs **~160 ns/KB** of page faults (1.31 ms for 8.4 MB, 9x
   the 0.15 ms to compute it); isolated timing writes into a preallocated buffer
   instead. `intermediate_alloc_ns_per_byte` measures it per target.

| App (CPU, shipped PGAS tree) | Groups | Whole (ms) | Sum of groups (ms) | Predicted, with allocation (ms) |  Error | Largest group compile |
| :--------------------------- | -----: | ---------: | -----------------: | ------------------------------: | -----: | --------------------: |
| `camera_pipe`                |      4 |      1.692 |              1.751 |                               — |  +3.5% |                 9.9 s |
| `stencil_chain`              |      3 |      7.122 |              5.671 |                           8.422 | +18.3% |                 3.3 s |

Isolation cuts compile time only when groups are small: `camera_pipe`'s
33-`Func` group still compiles in ~10 s. `local_laplacian` and `lens_blur` are
next; the Go criterion is ±15% and Spearman ≥ 0.9 across regroupings.

### 7.5 Explained Schedules (`ScheduleExplainer`)

Every `Func` in the emitted `.schedule.h` now carries a short comment derived
from the final schedule: buffer sizes vs caches, compute/store sites, task
counts vs threads, vector widths vs native widths, measured runtime shares, and
`Check:` notes on decisions those facts contradict (`autoscheduler.explain=1` by
default; also the `reason` field in ScheduleTree JSON and the decision report).
On the shipped `local_laplacian` CPU schedule it flags the handwritten
schedule's key trick: `gPyramid0` (192 MB at root) is read through the inlined
`lPyramid0` with a data-dependent index needing 2 of 8 levels per point, so a
`clone_in` copy inside `outLPyramid0` would evaluate ~6.4x fewer points.

### 7.6 Recompute or Store (`RecomputeOrStore`)

The `local_laplacian` explanation pointed at the largest CPU gap: the shipped
schedule kept `gPyramid0` (192 MB) and `gray` (24 MB) at root, and with ~288 MB
of root intermediates the whole run was dominated by allocation and DRAM
traffic. Hand-edited trees, timed with the new `experiment=time` (whole-pipeline
time of a `schedule_in` tree, with its intermediate bytes and estimated
allocation time), showed inlining just those two takes the tree from 70.98 ms to
24.67 ms.

`mark_cheaper_to_recompute` turns that into a general cost decision for every
inlinable single-stage `Func` (DESIGN.md Decision 12):

- recompute = Σ call sites × consumer evaluations × ops / sustained ops/ns,
  visiting consumers first so inlined chains multiply;
- store = points × ops / ops/ns + bytes × allocation ns/byte + a DRAM round trip
  when the pipeline's intermediates together exceed the LLC.

Two host measurements feed it, taken at startup on CPU host-JIT targets and
rounded to 2^(k/4) steps: allocation 0.14–0.17 ns/byte (flat from 2 MB to 128
MB), and a 3x3 float stencil at 254–297 ops/ns (2.7x below the 761 GFLOP/s FMA
peak). Shared `Func`s that recompute cheaper are not cut, and Rule 4 rewrites
their `compute_root` to inline when nothing is anchored to them. Explained
schedules state the comparison, e.g.
`gPyramid0: Inlined into f4, lPyramid0: recomputing it where it is used (~8.2 ms) is cheaper than storing it at root (191.7 MB, ~38 ms to compute, allocate, and move through memory).`
The shipped `local_laplacian` schedule is still `budget_fallback` after 4
measured candidates; the gain comes entirely from the analytical decision
applied to the fallback tree, which is the point: deep pipelines need placement
decided before measurement.

What did not work, and why the scope is narrow:

- **Dissolving FusionDP's pyramid cuts** (`multiscale_boundary`,
  `slice_pyramid_sink`) made `lens_blur` exceed the build timeout.
- **Dissolving `data_dependent_gather` cuts** regressed `lens_blur` from 19.7 to
  28.7 ms: inlining a gathered `Func` moves its producers into the gathering
  consumer, where bounds inference computes them over the whole gathered range.
- **Correcting the probed DRAM bandwidth** (formula 98 GB/s vs measured 25 GB/s)
  moved `lens_blur` to 28.7 ms and `local_laplacian` to 28–29 ms through the
  legacy thresholds that read it (FusionDP, RulePlacement's ridge point, the
  pruner, the surrogate); with the formula left in place they measured 18.6 and
  24.3 ms. The formula stays until those thresholds are retired.
- **A host-expression-size guard** could not separate `lens_blur`'s upsampling
  chain (110 ops) from `local_laplacian`'s profitable inlines (109–166 ops), so
  it was dropped.

CPU sweep (30 s, 4 ABBA launches, facts off) vs the Section 7.1 baseline:

| App                        |   Baseline | Recompute or store |
| :------------------------- | ---------: | -----------------: |
| `bgu`                      |      1.28x |              1.27x |
| `bilateral_grid`           |      0.66x |              0.63x |
| `camera_pipe`              |      0.50x |              0.50x |
| `compositing`              |      0.97x |              1.08x |
| `conv_layer`               |      1.38x |              1.37x |
| `depthwise_separable_conv` |      0.62x |              0.63x |
| `harris`                   |      1.59x |              1.40x |
| `hist`                     |      0.73x |              0.69x |
| `iir_blur`                 |      0.98x |              0.94x |
| `interpolate`              |      0.48x |              0.71x |
| `lens_blur`                |      0.36x |              0.33x |
| `local_laplacian`          |      0.31x |              0.99x |
| `max_filter`               |      1.44x |              1.39x |
| `nl_means`                 |      0.95x |              0.97x |
| `simple_blur`              |      1.21x |              1.22x |
| `stencil_chain`            |      0.87x |              0.92x |
| `unsharp`                  |      0.88x |              0.99x |
| **GeoMean**                | **0.809x** |         **0.881x** |

`local_laplacian` (79.9 → 24.9 ms) and `interpolate` (21.8 → 15.6 ms) are the
real changes; the other moves are within the paired noise bands and
search-to-search variance.

### 7.7 Next Steps

1. `lens_blur` (0.33x) still ends in `budget_fallback`: the handwritten schedule
   computes the whole pyramid per `(z, c)` slice inside `cost_pyramid_pull[1]`.
   Slice-dimension hoisting is the next per-`Func` move.
2. `camera_pipe` (0.50x), `bilateral_grid` (0.63x), `depthwise_separable_conv`
   (0.63x), `hist` (0.69x): diff the explained schedules against the handwritten
   ones for the next general levers (task counts below thread count, as flagged
   on `bilateral_grid`'s `blury`, and `clone_in` into gathering consumers).
3. Finish G1 on `local_laplacian` and `lens_blur` (CPU), then GPU.
4. Measured group merging behind `search.engine=groups|legacy`; retire subsumed
   templates and config keys once it reaches parity, then measure DRAM bandwidth
   instead of deriving it.

## 8. macOS / Apple M5 Max Port (2026-12)

First runs on macOS 26 on an Apple M5 Max: 18 CPU cores (6 "Super" sharing a 16
MB L2, 12 "Performance" in two clusters each sharing an 8 MB L2), 128-bit NEON
with SME2 (512-bit streaming vectors), 48 GB unified memory, and a 40-core GPU.
Halide was built against LLVM 23 from the `uv` environment. All 6 PGAS CTests
pass, and `profile_guided_test_gpu` exercises Metal on the device.

### 8.1 Fixes

- **Core classes.** The probe counted `hw.perflevel0` as performance cores and
  `hw.perflevel1` as efficiency cores. On M5 Max both levels are
  performance-class ("Super" and "Performance"), so PGAS planned for 6 threads
  while Halide's thread pool runs 18. Levels are now classified by
  `hw.perflevel<N>.name`, and only "Efficiency" cores count as efficiency cores.
  L1D and L2 sizes come from the performance-class level with the least cache
  per core (64 KB and 8 MB per 6 cores here), because parallel loops run across
  every class.
- **SIMD width.** `probe_simd_from_target` took the SME streaming vector length
  (`sme_svl512`) as the SIMD width. Halide only uses streaming vectors for loops
  scheduled as streaming tasks; ordinary code is 128-bit NEON, as in
  `Target::natural_vector_size`.
- **Metal GPU.** The core count was estimated as twice the P-core count (12). It
  now comes from the IORegistry (`AGXAccelerator` `gpu-core-count`, 40 here),
  with bandwidth at ~11 GB/s per GPU core (440 GB/s; measured 447 GB/s).
- **Metal atomics.** `supports_gpu_atomic_type` listed Metal, but Halide's Metal
  backend rejects every `Atomic` node, so the `hist` GPU build failed.
- **Cache keys.** Keys hashed `target.to_string()`. The warm-hit lookup in
  `eval_apps.py` uses the target recorded in `.schedule.h`, which on ARM spells
  out implied features (`armv81a`..`armv84a`), so it always missed. Keys now
  normalize implied features.
- **Scripts.** `eval_apps.py` looked for `libautoschedule_profileguided.dylib`
  (CMake `MODULE` libraries are `.so` on macOS) and gained `--hw-profile`.
  `scripts/roofline_probe.cpp`, which Section 7.2 used, is now checked in.
  `HL_DEBUG_AUTOSCHEDULE=1` prints the resolved hardware profile.

### 8.2 Machine Ceilings and Host Costs

`roofline_probe` measures **345 GB/s** CPU DRAM bandwidth (14x the Windows
host's 24.3 GB/s), ~1.2 TB/s aggregate L2 bandwidth (32 MB working set), and
**447 GB/s** Metal DRAM bandwidth. PGAS's own probes measure a 3x3 stencil at
~820-850 ops/ns. The allocation cost (`alloc_ns_per_byte`) is ~0: macOS `malloc`
reuses freed large regions without new page faults (0.001-0.005 ns/byte from 2
to 512 MB vs ~0.15 on Windows), so recompute-or-store decisions only weigh
compute and DRAM traffic here.

Using the measured 345 GB/s instead of the 152 GB/s formula gave GeoMean
`0.939x` vs `0.944x`: `local_laplacian` regressed (0.79x → 0.56x) as on Windows,
so the formula stays (Section 7.6). `lens_blur` also moved (0.31x → 0.41x), but
its searches are bimodal (Section 8.5), so that move is not attributable to the
profile. [`../targets/apple_m5_max.json`](../targets/apple_m5_max.json) and
[`../targets/apple_m5_max_metal.json`](../targets/apple_m5_max_metal.json)
reproduce the probed profiles.

### 8.3 CPU Sweep (30 s, 4 ABBA launches, facts off)

"Before" is the unmodified branch after merging `main`; "Windows" is the Section
7.6 column.

| App                        | Manual (ms) | PGAS before (ms) | PGAS after (ms) |     Before |      After |    Windows |
| :------------------------- | ----------: | ---------------: | --------------: | ---------: | ---------: | ---------: |
| `bgu`                      |       5.550 |            4.437 |           4.740 |      1.15x |      1.17x |      1.27x |
| `bilateral_grid`           |       1.536 |            1.659 |           1.518 |      0.86x |      1.01x |      0.63x |
| `camera_pipe`              |       0.709 |            1.565 |           1.009 |      0.46x |      0.70x |      0.50x |
| `compositing`              |       0.198 |            0.234 |           0.197 |      0.85x |      1.00x |      1.08x |
| `conv_layer`               |       8.275 |           10.217 |          12.923 |      0.87x |      0.64x |      1.37x |
| `depthwise_separable_conv` |       0.171 |            0.168 |           0.201 |      0.95x |      0.88x |      0.63x |
| `harris`                   |       0.433 |            0.643 |           0.588 |      0.68x |      0.74x |      1.40x |
| `hist`                     |       0.533 |            1.321 |           1.344 |      0.40x |      0.40x |      0.69x |
| `iir_blur`                 |       2.162 |            1.533 |           1.830 |      1.42x |      1.18x |      0.94x |
| `interpolate`              |       1.339 |            5.609 |           1.731 |      0.24x |      0.77x |      0.71x |
| `lens_blur`                |       1.143 |            4.779 |           3.718 |      0.24x |      0.31x |      0.33x |
| `local_laplacian`          |       4.069 |            6.256 |           5.151 |      0.64x |      0.79x |      0.99x |
| `max_filter`               |      74.813 |            9.779 |           9.707 |      7.53x |      7.71x |      1.39x |
| `nl_means`                 |      41.824 |           42.332 |          44.828 |      0.99x |      0.93x |      0.97x |
| `simple_blur`              |       0.658 |            0.523 |           0.385 |      1.27x |      1.71x |      1.22x |
| `stencil_chain`            |       4.600 |            5.767 |           4.417 |      0.80x |      1.04x |      0.92x |
| `unsharp`                  |       0.486 |            0.493 |           0.499 |      0.99x |      0.97x |      0.99x |
| **GeoMean**                |             |                  |                 | **0.820x** | **0.944x** | **0.882x** |

The handwritten `max_filter` schedule is slow here (74.8 ms vs 9.7 ms for PGAS);
without it the GeoMean is `0.714x` → `0.828x` (Windows `0.857x`). `interpolate`,
`camera_pipe`, `stencil_chain` and `local_laplacian` gain most from planning for
all 18 threads. `conv_layer` and `iir_blur` lost ground: the old 6-thread,
512-bit profile let PGAS use 16-wide float vectors (4x NEON), and `conv_layer`
picked them with a 4-row unroll (9.9 ms). Isolating the two fields with
`--hw-profile`:

| Profile                       | `conv_layer` (ms) | `iir_blur` vs manual |
| :---------------------------- | ----------------: | -------------------: |
| 18 threads, 128-bit (shipped) |             12.51 |                1.20x |
| 6 threads, 128-bit            |             12.21 |                1.02x |
| 18 threads, 512-bit           |             15.17 |                1.30x |

The thread count is right (it helps `iir_blur` and costs `conv_layer` nothing).
Neither app is recovered by the profile alone: the grammar caps vectors at 2x
the native width (`max_vector_multiple`), and `iir_blur` wants 4x NEON while
`conv_layer` wants 4x NEON with a different unroll than the 512-bit profile
produced. An added 32-register micro-tile ladder (`4x5x1`, as in the handwritten
ARM schedule) did not change `conv_layer` and was dropped.

### 8.4 Metal Sweep (`host-metal`, 30 s, 4 ABBA launches, facts off)

| App                        | Manual (ms) | PGAS (ms) | PGAS vs Manual |
| :------------------------- | ----------: | --------: | -------------: |
| `bgu`                      |       1.308 |     0.850 |          1.54x |
| `bilateral_grid`           |       0.582 |     0.383 |          1.52x |
| `camera_pipe`              |       0.173 |     1.296 |          0.13x |
| `compositing`              |       0.717 |     0.248 |          2.90x |
| `conv_layer`               |       9.316 |     1.371 |          6.78x |
| `cuda_mat_mul`             |       0.445 |     0.433 |          1.03x |
| `depthwise_separable_conv` |       0.197 |     0.310 |          0.65x |
| `harris`                   |       0.297 |     0.330 |          0.90x |
| `hist`                     |       1.244 |     1.384 |          0.90x |
| `iir_blur`                 |      18.613 |     3.138 |          5.93x |
| `interpolate`              |       1.009 |     1.416 |          0.71x |
| `lens_blur`                |       1.654 |     1.099 |          1.51x |
| `local_laplacian`          |       2.889 |     2.372 |          1.22x |
| `max_filter`               |      16.187 |    15.305 |          1.06x |
| `nl_means`                 |      22.322 |    31.123 |          0.72x |
| `stencil_chain`            |       4.416 |     2.486 |          1.78x |
| `unsharp`                  |       0.377 |     0.358 |          1.05x |
| **GeoMean**                |             |           |     **1.237x** |

The handwritten GPU schedules are tuned for CUDA (`conv_layer`, `iir_blur` and
`compositing` are 3-7x slower than PGAS on Metal), so this GeoMean is not
comparable with the CUDA `0.701x`. `hist` is from a rerun after the atomics fix.

### 8.5 Follow-Up: Scan ILP, Vector Width, Search Variance, Metal `camera_pipe`

**Sequential scans on 128-byte cache lines.** `iir_blur`'s gain under the old
512-bit profile was not about vector width. A recurrence scan
(`apply_cpu_sequential_recurrence_stage`) is parallel only across its lanes, so
each scan step must issue several independent vector chains. The rule splits `x`
into strips of two cache lines and unrolls the native vectors in a strip when
there are at most 4. That is 4 vectors on x86 (64-byte lines) but 16 on Apple
(128-byte lines, 128-bit NEON), so the strip was left as a serial loop of single
4-lane chains. The strip is now cut into at most 4 unrolled chains, each widened
to a multiple of the native width (16 floats here; x86 is unchanged). All four
`iir_blur` scans now issue 4 chains: **1.19x → 1.44x** (1.83 → 1.52 ms),
matching the old profile's 1.42x. `test_sequential_recurrence_ilp` checks this.

**Vector multiples above 2.** Letting the CPU grammar try 4x native vectors on
NEON (up to 512 bits) changed neither `conv_layer` (12.1 ms) nor `iir_blur`,
whose wide vectors come from the paths above rather than from `vec_width_mult`;
`simple_blur` dropped to 1.43x, so this was not kept. `conv_layer` (0.66x)
remains open.

CPU sweep with the scan fix (30 s, 4 ABBA launches, facts off):

| App                        | Manual (ms) | PGAS (ms) | PGAS vs Manual |
| :------------------------- | ----------: | --------: | -------------: |
| `bgu`                      |       5.280 |     4.778 |          1.10x |
| `bilateral_grid`           |       1.510 |     1.473 |          1.02x |
| `camera_pipe`              |       0.714 |     1.067 |          0.67x |
| `compositing`              |       0.193 |     0.194 |          0.99x |
| `conv_layer`               |       8.701 |    13.251 |          0.66x |
| `depthwise_separable_conv` |       0.152 |     0.174 |          0.88x |
| `harris`                   |       0.432 |     0.585 |          0.73x |
| `hist`                     |       0.526 |     1.340 |          0.39x |
| `iir_blur`                 |       2.183 |     1.519 |          1.44x |
| `interpolate`              |       1.344 |     1.779 |          0.76x |
| `lens_blur`                |       1.154 |     2.070 |          0.56x |
| `local_laplacian`          |       4.084 |     5.205 |          0.79x |
| `max_filter`               |      74.217 |     9.856 |          7.53x |
| `nl_means`                 |      42.005 |    45.026 |          0.93x |
| `simple_blur`              |       0.659 |     0.392 |          1.69x |
| `stencil_chain`            |       4.603 |     4.445 |          1.03x |
| `unsharp`                  |       0.485 |     0.451 |          1.08x |
| **GeoMean**                |             |           |     **0.986x** |

Without `max_filter` the GeoMean is `0.869x` (Windows `0.857x`). Only `iir_blur`
and `max_filter` contain scans.

**Search variance.** `lens_blur` (0.56x above) is bimodal: three identical 30 s
searches gave 3.99, 2.05 and 2.07 ms. The two outcomes differ in which pyramid
stages get parallel `y` loops and whether one stage is stored at root or hoisted
under the output, so the first sweep's 0.31x and this 0.56x are the same code.
Single sweeps of `lens_blur` cannot resolve changes smaller than 2x.

**Metal `camera_pipe` (0.13x).** The handwritten schedule is one kernel: every
stage is computed per 28x12 tile in threadgroup memory. PGAS cuts the pipeline
into 6 subgraphs (shared stages `f7` and `f13`, a data-dependent `curve` gather,
a 7-`Func` GPU partition) and stores `f3` and `f4` at root for their 5
consumers. Per call it launches 7 kernels and allocates 7 device buffers (~20
MB); its best fused group alone takes 0.84 ms against 0.17 ms for the whole
handwritten pipeline. Halide's Metal runtime also ignores
`halide_reuse_device_allocations` (CUDA, Vulkan and D3D12 honor it), so every
`compute_root` intermediate is a fresh `MTLBuffer` on every call; a JIT probe
bounds that at ~0.01 ns/byte (~0.2 ms here), so most of the gap is the
structure. CUDA shows the same gap (0.37x, Section 3.2).

### 8.6 Next Steps

1. GPU recompute-or-store: `RecomputeOrStore` is CPU-only. Metal and CUDA
   `camera_pipe` need its GPU analogue (recompute shared stages per tile in
   threadgroup memory instead of storing them at root), costed with kernel
   launches and device allocations.
2. Metal `nl_means` (0.72x): compare the explained schedule against the
   handwritten one.
3. CPU `conv_layer` (0.66x) and `hist` (0.39x) remain the furthest from
   handwritten; `lens_blur` needs a search that does not depend on its first
   measured candidates.
4. Honor `halide_reuse_device_allocations` in the Metal runtime (a Halide
   runtime change, separate from PGAS).

______________________________________________________________________

## 9. Module Naming Simplification, M5 CPU/Metal Upgrades & `groups` Engine (2026-12)

### 9.1 Module & `FuncGraph` Naming Cleanup

Simplified core module and type names across
`src/autoschedulers/profile_guided/`:

- Renamed `DAGAnalyzer` → `Analyzer` (`FuncGraphInfo`, `analyze_func_graph`,
  `FuncGraphTuningConfig`), `FusionDP` → `Fusion`, `AnalyticalPruner` →
  `Pruner`, `RuleGenerator` → `Candidates`, and dropped the `Rule` prefix from
  `Helpers`, `Legality`, `Placement`, `Reduction`, and `Tiling`.
- Replaced numbered `_rule1_.._rule5_` entry points with descriptive names
  (`apply_placement_and_storage`, `apply_canonical_tiling`,
  `apply_rdom_decomposition`, `apply_hardware_binding_and_legality`,
  `evaluate_l1_and_gpu_shared`, `evaluate_l2_and_memory_limit`,
  `evaluate_and_repair_tlb_pages`, `evaluate_register_unroll_cap`,
  `evaluate_roofline_lower_bound`), while keeping backward-compatible JSON
  parsing for legacy `"dag"` and `*_dag_*` keys.

### 9.2 Apple Silicon M5 Max Probing & macOS Worker Sandboxing

- **`HardwareProfile`**: added runtime `MTLDevice` probing via `dlopen`
  (`maxThreadgroupMemoryLength`, `maxThreadsPerThreadgroup`, `hasUnifiedMemory`,
  and `MTLGPUFamilyApple9`+ `dynamic_caching`), Apple Silicon SLC estimation
  (`48 MiB` on M5 Max), `CoreTopology::heterogeneous_perf_cores` (`true` when
  multiple performance-class clusters such as "Super" + "Performance" coexist),
  and `MemorySystem::gpu_launch_ns`, updating `targets/apple_m5_max*.json`.
- **macOS Worker Pool & Memory Cap**: added `kqueue(EVFILT_PROC, NOTE_EXIT)`
  parent-exit cleanup in `worker_main.cpp`, default `SIGHUP`/`SIGTERM`
  restoration and `SIGCONT` in `WorkerPool.cpp`, and Darwin
  `task_info(TASK_VM_INFO)` `phys_footprint` enforcement in `worker_main.cpp`
  and `SandboxedRunner.cpp` (since XNU `setrlimit(RLIMIT_AS)` is a no-op).

### 9.3 GPU `RecomputeOrStore`, Topological `GPUShared` Liveness & Metal `nl_means`

- **GPU `RecomputeOrStore` & Cost Probes**: added `gpu_kernel_launch_ns`, GPU
  `intermediate_alloc_ns_per_byte`, and GPU `sustained_stencil_gops` in
  `GroupEval`, extending `mark_cheaper_to_recompute` to GPU and unified-memory
  SLC targets.
- **Liveness-Interval `GPUShared` Accounting & Metal Partitioning**: replaced
  monotonic per-kernel `GPUShared` sums in `Placement` and `Pruner` with
  topological `[birth, last_consumer_read]` liveness intervals matching
  `FuseGPUThreadLoops.cpp`, and made `Fusion`'s `gpu_subgraph_partition`
  capacity-driven on Metal / `dynamic_caching` GPUs so 28-stage `camera_pipe`
  fuses into one subgraph instead of splitting into 6 kernels (`0.13x` →
  `0.41–0.44x`, `1.30 ms` → `0.89–0.97 ms`, >3x faster on M5 Metal; remaining
  gap is per-call `MTLComputePipelineState` compilation in core Halide's
  `src/runtime/metal.cpp`).
- **Metal `nl_means` & `SelfWrapRoot`**: preserved pure-LHS pass-through
  constant bounds across update stages in `Analyzer`, promoted 4-channel
  spatially-pointwise accumulators (`non_local_means_sum`) to
  `MemoryType::Register` at `GPUThread` (`nl_means` `0.72x` → `0.76–0.78x`), and
  fixed `ScheduleGraph::apply_self_wrap_root` to pass explicit consumer handles
  (`f.in(targets)`) so `deep_copy`-cloned pipelines substitute calls cleanly
  (`bilateral_grid` Metal `0.384 ms` vs `0.575 ms` manual = `1.50x`).

### 9.4 Apple M5 CPU Contractions (`conv_layer`), Scatter `SplitCone` (`hist`) & ARM `SME2`

- **`conv_layer` (`0.66x` → `0.93x`, `13.25 ms` → `8.73–9.20 ms`)**: resolved
  three interacting blockers that previously defeated the `4x5x1` (20-register
  NEON) micro-tile: (1) `TensorTiler` used `TailStrategy::RoundUp` on inner
  `dvec` splits of output epilogues (`relu`), causing `Legality` to reset `relu`
  to a 1-vector fallback; (2) `Placement::init_root_tile_box` shrank
  `outer_box_of` along non-parallel `x`, preventing `conv` from nesting at
  `relu.pg_xo`; and (3) leaf input wrappers (`input_im`, `filter_im`) blocked
  channel-outer (`co` outside `xo`) ordering.
- **`hist` (`0.39x` → `0.82–0.83x`, `1.34 ms` → `0.67 ms`)**: added vectorized
  scanline `SplitCone` (`Y.clone_in(hist_rows)` on `MemoryType::Stack`) for pure
  conversions shared with scalar scatter stages, preserved cross-subgraph
  `SplitCone` nodes in `graft_subgraph_schedules`, and added `+selfwrap` /
  `+sme2` diversity tags in `Pruner` alongside the `SelfWrapRoot`
  `f.in(targets)` fix.
- **ARM `SME2` (`.sme_streaming(...)`)**: plumbed
  `StageScheduleSpec::sme_streaming_var` end-to-end (`ScheduleTree`,
  `ScheduleEmitter`, `ScheduleExplainer`, `Legality`, `Candidates`) for
  compute-dense stages (`>= 12` ALU ops/pt, SVL512 16-lane float32 vectors
  nested inside `.parallel(...)`), guarded `Target::Profile` against
  `.sme_streaming()` closures in `SandboxedRunner`, and prevented profiled Phase
  3a timings from poisoning un-instrumented Phase 3c finalist selection.

### 9.5 `search.engine = "groups" | "legacy"` & Per-Group Attribution

- Unlocked `GroupEval::promote_to_root` and `experiment=group_additivity` on GPU
  targets via `build_safe_root_func_spec`.
- Added `measure_group_profile_metrics` in `GroupEval` to attribute isolated
  group runtimes + intermediate allocation + GPU launch overhead onto
  `FuncProfileMetrics` and `DecisionLog::bottlenecks` whenever `Target::Profile`
  is disabled (GPU, `SME2`, and `>= 22`-node CPU graphs).
- Implemented `SearchEngine::Groups` (`search.engine = "groups"` /
  `autoscheduler.engine=groups`): isolated per-subgraph timing, `all_root` +
  `RecomputeOrStore` seeding, iterative pairwise group merges (`Inline`, tile
  `ComputeAt` / `GPUShared`, CPU `StoreAtComputeAt`), per-edge gather
  `SplitCone` (`local_laplacian`), and 4D `(x, y, z, c)` slice-pyramid hoisting
  (`lens_blur`).

| Target & Engine (M5 Max, 20 s budget) | `bilateral_grid` | `camera_pipe` | `conv_layer` | `hist` | `local_laplacian` | `nl_means` |
| :------------------------------------ | ---------------: | ------------: | -----------: | -----: | ----------------: | ---------: |
| CPU (`host`, `legacy`)                |            0.86x |         0.61x |        0.93x |  0.83x |             0.68x |          — |
| CPU (`host`, `groups`)                |            0.92x |         0.50x |        0.91x |  0.82x |             0.67x |          — |
| Metal (`host-metal`, `legacy`)        |            1.50x |         0.41x |        6.59x |      — |             0.33x |      0.76x |

Remaining out-of-PGAS core Halide Metal items (deferred from PGAS-scoped work in
Section 9; **all completed in Section 11**): caching `MTLComputePipelineState`
across calls in `halide_metal_run` (`src/runtime/metal.cpp`), honoring
`halide_reuse_device_allocations` in the Metal allocator, and adding `Atomic`
(plus `MemoryType::Tile` `simdgroup_matrix`) codegen in
`src/CodeGen_Metal_Dev.cpp`.

______________________________________________________________________

## 10. Approach 4 Architecture Decoupling, WMMA Tiles & `groups` Promotion (2026-12)

Implemented the four-layer architecture described in
[`ARCHITECTURE_REVIEW.md`](ARCHITECTURE_REVIEW.md) and
[`APPROACH_4_DESIGN.md`](APPROACH_4_DESIGN.md):

1. **Layer 1 (`ProgramAlgebra.h/.cpp`)**: extracted target-free stage and edge
   algebra (`StageAlgebra` over `IRMatcher`, `find_intrinsics`, `is_monotonic`,
   `solve_expression`, `prove_associativity`, and composable `AccessRelation`
   with `compose` / `unify`), split `analyze_program_graph` from
   `partition_for_hardware` in `Analyzer`, and eliminated raw AST walks in
   `Placement`, `Fusion`, and `TensorTiler`.
2. **Layer 2 (`HardwareModel.h/.cpp` & `TargetDirective`)**: split declarative
   `HardwareCapabilities` (`ComputeUnitSpec` covering SIMD, `dotprod`/`VNNI`,
   `SME2`, `CUDA WMMA`, `x86 AMX`, and gated `metal_simdgroup_8x8`;
   `AsyncCopySpec`; atomics), N-tier `MemoryHierarchy`, and `CostModelParams`
   (decoupling startup-probed `measured_dram_bw_gbps` via
   `sustained_dram_bandwidth_gbps` from structural ridge-point priors), plus
   extensible `TargetDirective`s on `ScheduleTree` / `ScheduleEmitter` /
   `ScheduleExplainer`.
3. **Layer 3 (`ScheduleState.h/.cpp`, `PrimitiveRewrites.h/.cpp`,
   `Tactics.h/.cpp`)**: unified loop-footprint simulation, `GPUShared`
   `SharedMemoryLivenessArena` intervals (deduplicating `Placement`, `Legality`,
   and `Pruner`), and analytical Roofline costing; replaced duplicated schedule
   builders in `GroupEval` with lock-aware Level-A primitives and Level-B
   `TacticRegistry` tactics, including end-to-end `CUDA sm_80`
   `MemoryType::Tile` (`Call::wmma_mma` + `wmma.mma` PTX) codegen verification.
4. **Layer 4 (`EquivalenceVerifier.h/.cpp`, `SearchPipeline.h/.cpp`, `groups`
   default promotion)**: extracted numerical verification from
   `TournamentSearch`, added pre-lowering group-hash `MemoizedGroupEvaluator`
   (`O(1)` reuse of unchanged `FusionGroup`s) and composable `SearchPipeline`
   stages, fixed duplicate cross-subgraph `SplitCone` attachment in
   `graft_subgraph_schedules`, added compact multi-subgraph crossover +
   `IsoSearch` peer transfer + `Target::Profile` counter collection in
   `run_groups_engine_phase3`, and promoted `search.engine = "groups"` to
   default.

Sequential 4-round ABBA comparison on Apple M5 Max (`20 s` budget):

| App               | CPU `legacy` vs Manual | CPU `groups` vs Manual | Metal `legacy` vs Manual | Metal `groups` vs Manual |
| :---------------- | ---------------------: | ---------------------: | -----------------------: | -----------------------: |
| `bgu`             |                  1.24x |                  1.22x |                        — |                        — |
| `bilateral_grid`  |                  0.83x |              **1.01x** |                    1.49x |                **1.51x** |
| `camera_pipe`     |                  0.61x |                  0.58x |                    0.43x |                    0.42x |
| `conv_layer`      |                  0.93x |                  0.91x |                    7.32x |                **7.57x** |
| `cuda_mat_mul`    |                      — |                      — |             `0.406 ms`\* |             `0.399 ms`\* |
| `harris`          |                  0.74x |              **0.78x** |                    0.96x |                    0.87x |
| `hist`            |                  0.91x |              **1.03x** |                    0.81x |                    0.79x |
| `iir_blur`        |                  1.33x |              **1.45x** |                    5.96x |                **6.02x** |
| `lens_blur`       |                  0.30x |                  0.31x |                        — |                        — |
| `local_laplacian` |                  0.71x |                  0.72x |                    0.33x |                    0.32x |
| `unsharp`         |                      — |                      — |                    1.06x |                    1.06x |
| **GeoMean**       |             **0.785x** |             **0.835x** |               **1.287x** |               **1.270x** |

\*`cuda_mat_mul` manual `interface_facts` alignment check is unsupported on
Metal; PGAS completes in `0.399 ms`.

______________________________________________________________________

## 11. Legacy Retirement, AST/`Target` Firewall, AMX/`simdgroup` Tiles & Metal Runtime/Codegen (2026-12)

Completed all five post-strangler-fig retirement, firewall, multi-backend matrix
tile, and core `libHalide` Metal workstreams:

1. **Retired `SearchEngine::Legacy` & Inline CEGAR Mutators**: removed the
   legacy Phase 3a/3b/3c tournament path and obsolete `skew_*` /
   `phase3_reserve_*` config keys (`engine="legacy"` aliases `"groups"` with a
   notice), extracted all ~12 Phase 4 CEGAR and local neighborhood mutators into
   `TacticRegistry::cegar_registry()`, implemented the 4-stage production
   `SearchPipeline` (`SubgraphGroupScreenStage` → `TacticalGroupMergeStage` →
   `BottleneckCEGARStage` → `GuardAndConfirmStage`), and reduced
   `TournamentSearch.cpp` from **4,169 LOC to 509 LOC**.
2. **Phase 2 `TacticRegistry` Seeding & Intel AMX `MemoryType::Tile`**: wired
   `TacticRegistry::default_registry()` directly into
   `Candidates::enumerate_subgraph_candidates`, removing hardcoded
   `Target::SME2` loops, and added `TargetDirectiveKind::VNNISplitStorage` +
   Intel AMX (`x86_amx_tile` `16x16x64` `int8 → int32` and `16x16x32`
   `bf16 → fp32`) synthesis in `ContractionMicroKernelTactic`, verified against
   `libHalide` `ExtractTileOperations` (`tile_zero` / `tile_load` /
   `tile_matmul` / `tile_store`).
3. **`ScheduleState` Single-Source Consolidation**: added
   `compute_stage_loop_metadata` to `ScheduleState`, deleting duplicate loop and
   `RVar`-slice simulators in `ScheduleExplainer` and `Pruner`, and routed
   `SurrogateModel` feature extraction and Phase 4 analytical deltas through
   `analyze_schedule_state`.
4. **Closed `.func.` AST & `Target::*` Firewall**: added `BoundsOracle` in
   `Helpers`, cached `FuncNode` inlineability / structural parameter references
   in `Analyzer`, and added
   `BranchFoldTrait::{has_select_or_mux,is_pure_select_mux_only}` in
   `ProgramAlgebra` plus `HardwareCapabilities` flags, reducing `.func.` AST and
   `Target::*` / `has_gpu_feature()` checks to **zero** across all PGAS
   scheduling, placement, fusion, tiling, reduction, legality, pruner, tactic,
   surrogate, explainer, and search passes.
5. **Core `libHalide` Metal Runtime/Codegen & Algorithmic Refinements**:
   - `src/runtime/metal.cpp`: added per-`MTLLibrary` `MTLComputePipelineState`
     caching in `halide_metal_run` and `halide_reuse_device_allocations`
     best-fit `MTLBuffer` pooling (with command-buffer submission/completion IDs
     guarding host writes), verified by `correctness_gpu_allocation_cache`.
   - `src/CodeGen_Metal_Dev.cpp`, `src/ExtractWMMAOperations.cpp`,
     `src/CanonicalizeGPUVars.cpp`, `src/CodeGen_GPU_Dev.cpp`: added 32-bit
     `int`/`uint`/`float` `Atomic` lowering (`device` and `threadgroup`,
     verified by `correctness_gpu_atomics`) and Apple Silicon `8x8x8`
     `MemoryType::Tile` `simdgroup_matrix` (`<metal_simdgroup_matrix>`)
     lowering, enabling both in `HardwareModel.cpp` and verifying live M5 Max
     Metal `MemoryType::Tile` GEMM execution in `test_units.cpp`.
   - `Placement.cpp`, `RecomputeOrStore.cpp`, `Pruner.cpp`, `Tactics.cpp`:
     refined zero-ALU identity slice projections and single-octave sub-lattice
     `Select`/`mux` leaf inlining (`camera_pipe`), fixed 4D `d >= 2`
     extra-dimension L2 accounting in `Pruner`, and generalized
     `SlicePyramidHoistTactic`.

Sequential 4-round ABBA evaluation on Apple M5 Max (`20 s` budget):

| App               | CPU Manual (ms) | CPU PGAS (ms) | CPU vs Manual | Metal Manual (ms) | Metal PGAS (ms) | Metal vs Manual |
| :---------------- | --------------: | ------------: | ------------: | ----------------: | --------------: | --------------: |
| `bgu`             |           5.327 |         4.338 |     **1.23x** |                 — |               — |               — |
| `bilateral_grid`  |           1.539 |         1.529 |     **1.01x** |             0.326 |           0.322 |       **1.02x** |
| `camera_pipe`     |           0.739 |         1.385 |         0.53x |             0.386 |           0.596 |       **0.65x** |
| `conv_layer`      |           9.213 |        10.060 |         0.91x |             9.914 |           1.833 |       **5.42x** |
| `cuda_mat_mul`    |               — |             — |             — |              FAIL |       **0.425** |               — |
| `harris`          |           0.464 |         0.653 |         0.71x |             0.284 |           0.323 |           0.96x |
| `hist`            |           0.553 |         0.443 |     **1.26x** |             0.926 |           0.514 |       **1.78x** |
| `iir_blur`        |           2.252 |         1.722 |     **1.31x** |            15.682 |           2.234 |       **7.02x** |
| `lens_blur`       |           1.185 |         4.225 |         0.28x |                 — |               — |               — |
| `local_laplacian` |           4.219 |         6.160 |         0.68x |             1.305 |           2.185 |       **0.60x** |
| `unsharp`         |               — |             — |             — |             0.376 |           0.354 |       **1.06x** |
| **GeoMean**       |                 |               |    **0.799x** |                   |                 |      **1.512x** |

### Future Optimization Frontiers

With the four-layer architecture, AST/`Target` firewall, multi-backend
`MemoryType::Tile` tactics (`CUDA WMMA`, `Intel AMX`, `Metal simdgroup_matrix`),
and core `libHalide` Metal runtime/atomic upgrades complete, remaining
performance opportunities are purely tactical extensions within the existing
layers:

1. **Runtime-Parametric Bounds Tightening (`lens_blur` CPU)**: propagating
   estimated scalar parameter bounds (`slices`, `focus_depth`,
   `blur_radius_scale`) into unbounded `BoundaryConditions::repeat_edge`
   wrappers at `1024×1024` so octaves `1..2` merge into the single `(z, c)`
   slice-hoisted pyramid group without expanding `diff`/`cost` recomputation.
2. **Cross-Stage L1 Strip Co-Sizing (`camera_pipe` CPU & `harris` CPU)**: adding
   a `TacticRegistry` multi-sink strip-height sweep (`tile_y` `16..48` with
   `StoreAtComputeAt` scanline rings across `deinterleaved` → `demosaic` →
   `curved` → `unsharp_y`) so `unsharp_y` stays L1D-resident rather than
   spilling `82`-row strips to L2.
3. **Multi-Tile Cooperative Accumulator Blocking (`16×16` / `32×32`
   `MemoryType::Tile`)**: unrolling `2×2` or `2×4` `8×8` `simdgroup_matrix` /
   `16×16` WMMA accumulator subtiles per SIMD-group/warp in
   `ContractionMicroKernelTactic` alongside `GPUShared` operand staging for
   large GEMM and `conv_layer` shapes.
