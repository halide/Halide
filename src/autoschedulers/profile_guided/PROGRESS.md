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

- **End-to-End Reliability (`34/34 = 100%`)**: Across all **17 CPU** and **17
  GPU** autoschedulable `apps/` pipelines, PGAS is the **only** autoscheduler to
  compile, verify, and execute **34/34 (100%)** without lowering crashes,
  out-of-memory failures, or beam-search timeouts (`Adams2019`: 15/17 CPU;
  `Anderson2021`: 13/17 GPU; `Li2018`: 15/17 CPU, 16/17 GPU).
- **CPU Performance Baseline (Post-Extensions 1–5 Full Sweep)**: Across all 17
  CPU pipelines, PGAS achieves:
  - **`5.608x` GeoMean** vs. `Li2018` (**15/15 wins** — 100% win rate, up from
    `5.106x`).
  - **`1.369x` GeoMean** vs. `Mullapudi2016` (**12/17 wins**, up **`+42.8%`**
    from `0.959x` and **`+8.8%`** from `1.258x`).
  - **`0.760x` GeoMean** vs. `Adams2019` (**7/15 outright wins** + 2 apps where
    `Adams2019` fails/times out, up **`+37.7%`** from `0.552x` and **`+9.7%`**
    from `0.693x`).
  - **`0.502x` GeoMean** vs. handwritten schedules (crossing **`0.50x`**, up
    **`+8.8%`** from `0.461x` and **`2.29x`** from `0.219x` initial), with
    **5/17 outright wins/ties** over handwritten (`max_filter` **`1.15x`**,
    `simple_blur` **`1.15x`**, `harris` **`1.09x`**, `iir_blur` **`1.08x`**,
    `unsharp` **`1.00x`**) plus near-parity on `conv_layer` (**`0.98x`**).
- **GPU Performance Baseline (Zero Offline Weights, Post-Extensions 1–5)**: On
  CUDA (`RTX 3070 Ti`), PGAS achieves **`2.268x` GeoMean** vs. `Li2018` (**15/16
  wins** — 93.8% win rate, up **`+29.8%`** from `1.747x`), **`0.929x` GeoMean**
  vs. the learned `Anderson2021` cost model (**92.9% parity** with zero offline
  training, up from `0.895x`, beating `Anderson2021` outright on
  `bilateral_grid` **`3.63x`**, `iir_blur` **`2.22x`**,
  `depthwise_separable_conv` **`1.34x`**, and `interpolate` **`1.18x`**, while
  succeeding on all 4 pipelines \[`bgu`, `lens_blur`, `local_laplacian`,
  `nl_means`\] where `Anderson2021` crashes or times out), and **`0.364x`
  GeoMean** vs. handwritten schedules (up **`+28.8%`** from `0.282x` and
  **`2.30x`** from `0.158x` initial, led by `stencil_chain` **`0.95x`**, `bgu`
  **`0.82x`** \[**`24.75x` faster**: `17.48 ms -> 0.71 ms`!\], `iir_blur`
  **`0.72x`**, `max_filter` **`0.66x`**, and `nl_means` **`0.59x`**).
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

1. **Core 6-Phase PGAS Architecture & Tooling**:

   - `HardwareProfile` (`HardwareProfile.h/.cpp`) host CPU/CUDA prober and JSON
     serialization backed by standalone RFC 8259 `JsonParser`.
   - Externalized JSON configuration (`PGASTuningConfig.h/.cpp`,
     `default_config.json`) via `autoscheduler.config=<path>`.
   - `DAGAnalyzer` & `TraceAnalyzer` for static topological/motif analysis,
     symbolic stride-1 and rational Jacobian ($p/q$) discovery, and pyramid-safe
     single-pass proxy tracing.
   - `SandboxedRunner` + `halide_pgas_worker` out-of-process crash/OOM/timeout
     isolation (Windows JobObject / POSIX `rlimit`), `ProfilerScope` in-process
     runner, and `RemoteHook` AOT cross-target runner.
   - Deterministic structural IR + topology SHA-256 disk cache
     (`ScheduleCache.h/.cpp`, `Sha256Hasher.h/.cpp`) and standalone C++
     `.schedule.h` code generator (`ScheduleEmitter.h/.cpp`).

2. **Algebraic Spanning Grammar & Constraint Satisfaction (`Rule*`,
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

3. **Online Ephemeral `SurrogateModel` & Closed-Loop CEGAR (`SurrogateModel`,
   `TournamentSearch`)**:

   - Renamed and expanded `SurrogateModel` (`SurrogateModel.h/.cpp`) supporting
     four selectable modes (`autoscheduler.config` `search.surrogate_mode`):
     `LinearNNLS` ($w_i = 1/y_i^2$, $D = \\text{diag}(\\beta_0^{-1})$, $\\lambda
     \\propto 1/N$), `RooflineMax` (piecewise-linear bottleneck overlap),
     `PairwiseRank` (within-`Func` squared-hinge ranking), and `Hybrid` (adding
     a per-stage 4D Matérn-5/2 Cholesky Gaussian Process with Expected
     Improvement).
   - Phase 4 Counterexample-Guided Schedule Repair (CEGAR) diagnosing profiler
     telemetry anomalies: low thread utilization (Symptom A), scalarization /
     register pressure (Symptom B), and memory/TLB stalls (Symptom C).

4. **Four-Layer `libHalide` Legality Alignment & DAG Fuzzing**:

   - Direct delegation to `Function::can_be_inlined()`,
     `Internal::can_parallelize_rvar()`, `Internal::prove_associativity()`, and
     `Internal::box_required()`.
   - Structural loop/LCA simulation (`RuleLegality`), static CSP + runtime
     worker memory/watchdog enforcement, Phase 5 numerical equivalence
     verification, and randomized 1D–5D prime-extent DAG fuzzing
     (`test/autoschedulers/profile_guided/test_fuzz.cpp`).

5. **Partial Schedules, Recursive Refinement ($\\text{PGAS}^k$), & Hardware
   Retargeting**:

   - `ScheduleTree::lift_from_pipeline` + per-stage `ScheduleLock` bitmasks +
     `reset_pipeline_schedules_in_place` supporting
     `autoscheduler.mode=auto|full|partial|refine|retarget`.

6. **Canonical JSON `ScheduleTree` Persistence, Fully Externalized Rule
   Thresholds, & Roadmap Sections 4.1–4.5**:

   - Canonical RFC 8259 JSON serialization for `ScheduleTree`
     (`ScheduleTree::to_json`, `parse_json`, `load_from_json_file`,
     `save_to_json_file`) with zero-compile `<1 ms` replay via
     `autoscheduler.schedule_in` / `autoscheduler.schedule_out` alongside
     `.schedule.h` C++ emission.
   - Externalized all tunable DAG, grammar, analytical pruner, and search
     thresholds into `PGASTuningConfig` and `default_config.json` (eliminating
     hardcoded rule literals).
   - Completed modular subroutine refactoring and all five structural roadmap
     items (Sections 4.1–4.5 below): `RVar` producer slice fusion, L1/L2
     sliding-segment checkpointing with explicit `.fold_storage`, 2D/3D
     register-blocked contraction micro-kernels with `GPUShared` `RVar` /
     `Func::in()` staging, work-reducing sparse-domain inlining & small-grid
     `GPUBlock` sizing, and multi-backend GPU / Python / CI integration.

7. **Nine Domain-Independent Algebraic Invariants & OS/ABI Thread Stack
   Budgeting**:

   - Implemented and unit-tested all nine domain-independent compiler invariants
     (Section 4.6 below): (1) $\\Delta\\text{box} = 0$ invariance-point
     hoisting, (2) uniform `.in()` edge staging & `MemoryType::Register` block
     accumulator promotion, (3) pure byte-capacity residency across
     L1/L2/registers/stack, (4) variance-guided `Var`/`RVar` commutation &
     I-cache-bounded unrolling, (5) guarded `.specialize()` fast paths, (6)
     `Func::clone_in()` asymmetric consumer-cone splitting, (7) coprime
     storage-stride padding for GPU shared banks & L1D cache sets, (8)
     hardware-parametric vectorized cooperative staging & `GPULane` warp
     mapping, and (9) multi-tap boundary-clamp wrapper amortization.
   - Added OS/ABI per-thread stack probing and defaults
     (`core_topology.thread_stack_bytes` + `stack_thread_fraction`), profiler
     dangling-instance cleanup (`ScopedProfilerCleanup`), exact input-bounds
     preservation in `TraceAnalyzer`, and uniform `.never_partition_all()`
     across all GPU kernel stages.

8. **Extensions 1–5 (Operand Reuse Matrix, Modular Phase / Narrow SIMD,
   Finite-Difference Sublinear Brick Staging, Hardware Software Pipelining, &
   Parallel Wave Micro-Compilation)**:

   - Implemented and unit-tested all five domain-independent compiler extensions
     (Section 4.8 below): (1) pure-axis $\\times$ `RVar`-operand reuse-matrix
     axis selection, internal `storage_order` permutation, and two-level
     `.in().in()` register vector load staging (`depthwise_separable_conv` CPU
     **`2.65x`** & GPU **`1.33x`**, `conv_layer` CPU **`1.18x`**); (2) AST
     modular phase-period inner unrolling ($P_d = \\operatorname{lcm}$) and
     narrow-integer SIMD lane widening (`harris` CPU **`1.18x`** beating
     handwritten at **`1.09x`**); (3) `[32, 128]` symbolic finite-difference
     sublinear brick staging across subgraphs (`bgu` GPU **`24.75x`**
     \[`17.48 ms -> 0.71 ms`\], `interpolate` GPU **`1.40x`**, `bilateral_grid`
     GPU **`1.39x`**); (4) `MemoryType::GPUSharedAsync` (`cp.async` on
     `sm_80+`), strictly guarded CPU `.async()` & `.prefetch()`, and CUDA
     `.gpu_max_registers()` occupancy sweep (`lens_blur` GPU **`1.44x`**,
     `nl_means` GPU **`1.13x`**, `local_laplacian` GPU **`1.13x`**); and (5)
     synthetic-boundary isolated subgraph `.hlpipe` micro-compilation +
     two-phase `READY`/`GO` parallel wave compilation with strictly sequential
     timing (`bgu` CPU cold tune `69.3s -> 55.9s`).
   - Fixed duplicate-name `$N` `Func` wrapper misclassification in `DAGAnalyzer`
     (`is_raw_image_wrapper` via `Call::Image`), unlocking `.fold_storage` on
     user `Func`s sharing names (`nl_means`, `local_laplacian`).

______________________________________________________________________

## 3. Benchmark Results Across `apps/`

All benchmarks were compiled ahead-of-time via `scripts/eval_apps.py` and
executed strictly sequentially via `RunGenMain` (`--benchmarks=all`).

### 3.1 CPU Full Sweep (`x86-64-windows` — AMD Ryzen 9 5950X, 16C/32T AVX2)

| App                        | Manual (ms) | Mullapudi2016 (ms) | Li2018 (ms) | Adams2019 (ms) |  PGAS (ms) | PGAS vs Manual | PGAS vs Mullapudi | PGAS vs Li2018 | PGAS vs Adams2019 | Cold Tune (s) | Warm Hit (ms) | Status                 |
| :------------------------- | ----------: | -----------------: | ----------: | -------------: | ---------: | -------------: | ----------------: | -------------: | ----------------: | ------------: | ------------: | :--------------------- |
| `bgu`                      |       9.660 |             28.847 |     283.035 |          6.159 | **23.679** |          0.41x |         **1.22x** |     **11.95x** |             0.26x |         55.94 |           N/A | ok                     |
| `bilateral_grid`           |       3.393 |              2.850 |        FAIL |          2.477 |      6.103 |          0.56x |             0.47x |            N/A |             0.41x |         29.70 |        1483.0 | `run_fail:li2018`      |
| `camera_pipe`              |       0.824 |              5.938 |      52.256 |          3.406 |  **4.178** |          0.20x |         **1.42x** |     **12.51x** |             0.82x |         31.24 |        2775.8 | ok                     |
| `compositing`              |       0.447 |              6.385 |      28.623 |          3.204 |  **2.834** |          0.16x |         **2.25x** |     **10.10x** |         **1.13x** |         38.47 |        3296.7 | ok                     |
| `conv_layer`               |      23.325 |             31.896 |      64.173 |         14.793 | **23.917** |      **0.98x** |         **1.33x** |      **2.68x** |             0.62x |         25.22 |          94.1 | ok                     |
| `depthwise_separable_conv` |       0.127 |              1.943 |       6.321 |          0.488 |  **1.259** |          0.10x |         **1.54x** |      **5.02x** |             0.39x |         29.58 |        1363.1 | ok                     |
| `harris`                   |       1.315 |              7.680 |      32.902 |          1.364 |  **1.207** |      **1.09x** |         **6.36x** |     **27.26x** |         **1.13x** |         30.63 |        1028.3 | ok                     |
| `hist`                     |       1.807 |              7.152 |      21.077 |          3.752 |  **2.693** |          0.67x |         **2.66x** |      **7.83x** |         **1.39x** |         28.62 |         712.1 | ok                     |
| `iir_blur`                 |      16.465 |             43.503 |      76.556 |         13.264 | **15.190** |      **1.08x** |         **2.86x** |      **5.04x** |             0.87x |         23.88 |         277.6 | ok                     |
| `interpolate`              |      10.418 |             20.222 |      61.614 |         24.253 | **23.106** |          0.45x |             0.88x |      **2.67x** |         **1.05x** |         51.74 |           N/A | ok                     |
| `lens_blur`                |       6.876 |              9.253 |      43.394 |        TIMEOUT | **29.747** |          0.23x |             0.31x |      **1.46x** |               N/A |         91.25 |           N/A | `timeout:adams2019`    |
| `local_laplacian`          |      25.257 |             39.567 |     134.354 |           FAIL | **73.770** |          0.34x |             0.54x |      **1.82x** |               N/A |         69.32 |           N/A | `build_fail:adams2019` |
| `max_filter`               |     100.055 |            151.543 |     255.439 |         78.793 | **87.260** |      **1.15x** |         **1.74x** |      **2.93x** |             0.90x |         29.00 |         995.2 | ok                     |
| `nl_means`                 |      41.669 |             96.093 |        FAIL |         28.659 | **95.282** |          0.44x |         **1.01x** |            N/A |             0.30x |         29.82 |        1560.2 | `run_fail:li2018`      |
| `simple_blur`              |       4.897 |              6.531 |      20.884 |          5.249 |  **4.263** |      **1.15x** |         **1.53x** |      **4.90x** |         **1.23x** |         29.79 |        1641.7 | ok                     |
| `stencil_chain`            |       5.385 |              9.217 |      77.021 |          8.322 |  **7.433** |          0.72x |         **1.24x** |     **10.36x** |         **1.12x** |         34.93 |           N/A | ok                     |
| `unsharp`                  |       3.104 |              7.344 |      22.949 |          4.041 |  **3.102** |      **1.00x** |         **2.37x** |      **7.40x** |         **1.30x** |         30.04 |        1947.5 | ok                     |
| **Completion / GeoMean**   |   **17/17** |          **17/17** |   **15/17** |      **15/17** |  **17/17** |     **0.502x** |        **1.369x** |     **5.608x** |        **0.760x** |             — |             — | **13/17 vs Mullapudi** |

### 3.2 GPU Full Sweep (`host-cuda-cuda_capability_80` — NVIDIA GeForce RTX 3070 Ti)

| App                        | Manual (ms) | Li2018 (ms) | Anderson2021 (ms) |  PGAS (ms) | PGAS vs Manual | PGAS vs Li2018 | PGAS vs Anderson2021 | Cold Tune (s) | Warm Hit (ms) | Status                                    |
| :------------------------- | ----------: | ----------: | ----------------: | ---------: | -------------: | -------------: | -------------------: | ------------: | ------------: | :---------------------------------------- |
| `bgu`                      |       0.580 |      16.238 |           TIMEOUT |  **0.706** |      **0.82x** |     **22.99x** |                  N/A |         36.74 |           N/A | `timeout:anderson2021`                    |
| `bilateral_grid`           |       0.278 |       0.904 |             2.110 |  **0.581** |          0.48x |      **1.56x** |            **3.63x** |         29.73 |        1577.4 | ok                                        |
| `camera_pipe`              |       0.498 |       2.074 |             1.094 |  **1.809** |          0.28x |      **1.15x** |                0.60x |         35.07 |           N/A | ok                                        |
| `compositing`              |       0.450 |       1.459 |             0.639 |      1.061 |          0.42x |      **1.38x** |                0.60x |         28.31 |         549.6 | ok                                        |
| `conv_layer`               |       0.991 |      16.018 |             5.314 |     11.521 |          0.09x |      **1.39x** |                0.46x |         21.52 |         262.5 | ok                                        |
| `cuda_mat_mul`             |       0.186 |       2.375 |             1.010 |      1.579 |          0.12x |      **1.50x** |                0.64x |         20.02 |         237.6 | ok                                        |
| `depthwise_separable_conv` |       0.042 |       0.540 |             0.264 |  **0.197** |          0.21x |      **2.74x** |            **1.34x** |         29.27 |        1146.2 | ok                                        |
| `harris`                   |       0.156 |       0.757 |             0.349 |  **0.373** |          0.42x |      **2.03x** |            **0.93x** |         29.20 |        1838.3 | ok                                        |
| `hist`                     |       0.330 |       2.717 |             0.790 |  **1.124** |          0.29x |      **2.42x** |                0.70x |         27.74 |         434.1 | ok                                        |
| `iir_blur`                 |       2.128 |       2.528 |             6.537 |  **2.948** |      **0.72x** |          0.86x |            **2.22x** |         23.28 |         456.8 | ok                                        |
| `interpolate`              |       0.526 |       4.486 |             1.825 |  **1.551** |          0.34x |      **2.89x** |            **1.18x** |         44.49 |           N/A | ok                                        |
| `lens_blur`                |       0.477 |       9.412 |           TIMEOUT |  **1.850** |          0.26x |      **5.09x** |                  N/A |         59.02 |           N/A | `timeout:anderson2021`                    |
| `local_laplacian`          |       1.267 |      17.860 |           TIMEOUT |  **3.777** |          0.34x |      **4.73x** |                  N/A |         46.23 |           N/A | `timeout:anderson2021`                    |
| `max_filter`               |       6.773 |      19.580 |             6.882 | **10.195** |      **0.66x** |      **1.92x** |                0.68x |         28.93 |         984.7 | ok                                        |
| `nl_means`                 |      10.163 |        FAIL |              FAIL | **17.217** |      **0.59x** |            N/A |                  N/A |         29.88 |        2008.4 | `run_fail:li2018,build_fail:anderson2021` |
| `stencil_chain`            |       1.367 |       3.007 |             1.236 |  **1.440** |      **0.95x** |      **2.09x** |                0.86x |         35.36 |           N/A | ok                                        |
| `unsharp`                  |       0.218 |       0.791 |             0.453 |      0.611 |          0.36x |      **1.29x** |                0.74x |         29.87 |        2121.0 | ok                                        |
| **Completion / GeoMean**   |   **17/17** |   **16/17** |         **13/17** |  **17/17** |     **0.364x** |     **2.268x** |           **0.929x** |             — |             — | **15/16 vs Li2018**                       |

### 3.3 Progression Across Baseline Sweeps (4.1–4.5 $\\rightarrow$ 9 Invariants $\\rightarrow$ Extensions 1–5)

| Metric / App                    | CPU Post-4.5 | CPU 9-Inv | CPU Ext 1–5 |  CPU Step | GPU Post-4.5 | GPU 9-Inv | GPU Ext 1–5 |   GPU Step |
| :------------------------------ | -----------: | --------: | ----------: | --------: | -----------: | --------: | ----------: | ---------: |
| **Completion Reliability**      |        17/17 |     17/17 |   **17/17** |       0.0 |        17/17 |     17/17 |   **17/17** |        0.0 |
| **GeoMean vs. Handwritten**     |       0.377x |    0.461x |  **0.502x** | **+8.8%** |       0.208x |    0.282x |  **0.364x** | **+28.8%** |
| **Wins/Ties vs. Handwritten**   |         3/17 |      3/17 |    **5/17** |    **+2** |         0/17 |      0/17 |        0/17 |        0.0 |
| **GeoMean vs. `Mullapudi2016`** |       0.959x |    1.258x |  **1.369x** | **+8.8%** |          N/A |       N/A |         N/A |        N/A |
| **Wins vs. `Mullapudi2016`**    |         9/17 |     11/17 |   **13/17** |    **+2** |          N/A |       N/A |         N/A |        N/A |
| **GeoMean vs. `Li2018`**        |       4.932x |    5.106x |  **5.608x** | **+9.8%** |       1.341x |    1.747x |  **2.268x** | **+29.8%** |
| **GeoMean vs. `Adams2019`**     |       0.552x |    0.693x |  **0.760x** | **+9.7%** |          N/A |       N/A |         N/A |        N/A |
| **GeoMean vs. `Anderson2021`**  |          N/A |       N/A |         N/A |       N/A |       0.723x |    0.895x |  **0.929x** |  **+3.8%** |
| `bgu` (ms)                      |       23.807 |    26.873 |  **23.679** | **1.13x** |       49.049 |    17.482 |   **0.706** | **24.75x** |
| `depthwise_separable_conv` (ms) |        3.504 |     3.337 |   **1.259** | **2.65x** |        0.268 |     0.263 |   **0.197** |  **1.33x** |
| `conv_layer` (ms)               |       32.264 |    28.138 |  **23.917** | **1.18x** |       11.574 |    11.490 |      11.521 |      1.00x |
| `harris` (ms)                   |        1.430 |     1.425 |   **1.207** | **1.18x** |        0.415 |     0.403 |   **0.373** |  **1.08x** |
| `lens_blur` (ms)                |       37.008 |    30.714 |  **29.747** | **1.03x** |        3.447 |     2.663 |   **1.850** |  **1.44x** |
| `interpolate` (ms)              |       28.979 |    22.662 |      23.106 |     0.98x |        7.808 |     2.176 |   **1.551** |  **1.40x** |
| `bilateral_grid` (ms)           |        6.082 |     6.113 |   **6.103** |     1.00x |        0.812 |     0.808 |   **0.581** |  **1.39x** |
| `hist` (ms)                     |        3.076 |     3.038 |   **2.693** | **1.13x** |        1.085 |     1.077 |       1.124 |      0.96x |
| `nl_means` (ms)                 |      308.010 |    98.412 |  **95.282** | **1.03x** |       56.416 |    19.441 |  **17.217** |  **1.13x** |
| `local_laplacian` (ms)          |       78.228 |    74.482 |  **73.770** | **1.01x** |        4.588 |     4.256 |   **3.777** |  **1.13x** |

### 3.4 PGAS vs. Handwritten Summary (`apps/`, Sorted by CPU Speedup)

| Tier                                            | App                        | CPU Manual (ms) | CPU PGAS (ms) | CPU vs Handwritten | GPU Manual (ms) | GPU PGAS (ms) | GPU vs Handwritten |
| :---------------------------------------------- | :------------------------- | --------------: | ------------: | -----------------: | --------------: | ------------: | -----------------: |
| **Wins / Parity ($\\ge 0.90\\text{x}$)**        | `max_filter`               |         100.055 |    **87.260** |          **1.15x** |           6.773 |        10.195 |          **0.66x** |
|                                                 | `simple_blur`              |           4.897 |     **4.263** |          **1.15x** |             N/A |           N/A |                N/A |
|                                                 | `harris`                   |           1.315 |     **1.207** |          **1.09x** |           0.156 |         0.373 |              0.42x |
|                                                 | `iir_blur`                 |          16.465 |    **15.190** |          **1.08x** |           2.128 |         2.948 |          **0.72x** |
|                                                 | `unsharp`                  |           3.104 |     **3.102** |          **1.00x** |           0.218 |         0.611 |              0.36x |
|                                                 | `conv_layer`               |          23.325 |    **23.917** |          **0.98x** |           0.991 |        11.521 |              0.09x |
| **Competitive ($0.40\\text{x}–0.89\\text{x}$)** | `stencil_chain`            |           5.385 |         7.433 |          **0.72x** |           1.367 |     **1.440** |          **0.95x** |
|                                                 | `hist`                     |           1.807 |         2.693 |          **0.67x** |           0.330 |         1.124 |              0.29x |
|                                                 | `bilateral_grid`           |           3.393 |         6.103 |              0.56x |           0.278 |     **0.581** |          **0.48x** |
|                                                 | `interpolate`              |          10.418 |        23.106 |              0.45x |           0.526 |         1.551 |              0.34x |
|                                                 | `nl_means`                 |          41.669 |        95.282 |              0.44x |          10.163 |    **17.217** |          **0.59x** |
|                                                 | `bgu`                      |           9.660 |        23.679 |              0.41x |           0.580 |     **0.706** |          **0.82x** |
| **Gap Tail ($< 0.40\\text{x}$)**                | `local_laplacian`          |          25.257 |        73.770 |              0.34x |           1.267 |         3.777 |              0.34x |
|                                                 | `lens_blur`                |           6.876 |        29.747 |              0.23x |           0.477 |         1.850 |              0.26x |
|                                                 | `camera_pipe`              |           0.824 |         4.178 |              0.20x |           0.498 |         1.809 |              0.28x |
|                                                 | `compositing`              |           0.447 |         2.834 |              0.16x |           0.450 |     **1.061** |              0.42x |
|                                                 | `depthwise_separable_conv` |           0.127 |         1.259 |              0.10x |           0.042 |         0.197 |              0.21x |
|                                                 | `cuda_mat_mul`             |             N/A |           N/A |                N/A |           0.186 |         1.579 |              0.12x |
| **Corpus Geometric Mean**                       | **All 17 Evaluated Apps**  |               — |             — |         **0.502x** |               — |             — |         **0.364x** |

______________________________________________________________________

## 4. Implemented Roadmap Fixes (Sections 4.1–4.7 — Complete)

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
  - Wired `autoschedule_profileguided` and `halide_pgas_worker` into `CMake`,
    top-level `Makefile`, and `.github/workflows/testing-make.yml`.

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
  `HardwareProfile.{h,cpp}`, `PGASTuningConfig.{h,cpp}`,
  `default_config.json`)**:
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
  `TraceAnalyzer.cpp`, `pgas_worker_main.cpp`)**:
  - Preserved exact `infer_input_bounds` mins/extents in `TraceAnalyzer`
    (removing post-inference `mins -= 32; extents += 64` shifts that violated
    extent-dependent `RDom` bounds in `hist`).
  - Added `ScopedProfilerCleanup` clearing dangling stack-allocated
    `halide_profiler_state->instances` pointers before `~JITModule()` teardown
    and added `"before the min"` bounds-retry matching, eliminating `100%` of
    `halide_pgas_worker` access violations during empirical tournament search.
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

______________________________________________________________________

## 5. Summary & Remaining Gaps vs. Handwritten Schedules

### Current Assessment

PGAS achieves **`100%` (`34/34`) end-to-end reliability** across CPU and GPU
with **zero offline training**, outperforming `Li2018` on both CPU (**`5.61x`**,
`15/15` wins) and GPU (**`2.27x`**, `15/16` wins), outperforming `Mullapudi2016`
on CPU (**`1.37x`**, `13/17` wins), reaching **`0.76x`** of `Adams2019` on CPU
(`7/15` wins + 2 `Adams2019` failures), reaching **`0.93x`** (`92.9%` parity) of
the learned `Anderson2021` GPU cost model (`4/13` outright wins + 4
`Anderson2021` failures), and reaching **`0.502x` CPU** / **`0.364x` GPU**
GeoMean relative to expert handwritten schedules. PGAS now beats or ties
handwritten schedules on **5 CPU apps** (`max_filter` `1.15x`, `simple_blur`
`1.15x`, `harris` `1.09x`, `iir_blur` `1.08x`, `unsharp` `1.00x`, plus
`conv_layer` `0.98x`) and reaches **`0.82x–0.95x`** of handwritten on GPU
`stencil_chain` (`0.95x`) and `bgu` (`0.82x`).

### Primary Remaining Bottlenecks Toward $>1.0\\text{x}$ Handwritten Parity

1. **GPU Dense GEMM / Winograd Contraction Register Blocking (`conv_layer` GPU,
   `cuda_mat_mul` GPU)**:
   - Handwritten GPU GEMM/conv schedules split both spatial/batch (`M`) and
     channel (`N`) dimensions into $8 \\times 8$ per-thread `Register` output
     tiles fed by double-buffered `GPUShared` `A`/`B` panels unrolled along $K$
     (`k_inner = 4..8`), raising arithmetic intensity $8\\times$ over 1D
     per-thread register strips.
2. **Narrow-Integer Interleaved Camera & Alpha Pipelines (`camera_pipe`,
   `compositing`, `depthwise_separable_conv` CPU)**:
   - Handwritten CPU schedules fuse deeper multi-stage `uint8`/`uint16` L1
     scanline strips (`camera_pipe` hot-pixel $\\rightarrow$ demosaic
     $\\rightarrow$ color-correct $\\rightarrow$ curve) with zero intermediate
     DRAM materialization and vectorize interleaved channel/spatial axes jointly
     on sub-millisecond kernels.
3. **Multi-Octave Pyramid & Patch-Reuse Stencils (`local_laplacian`,
   `lens_blur`, `interpolate`, `nl_means`)**:
   - Coarser cross-octave L2/LLC strip fusion on CPU and shared-memory halo
     tiling of multi-tap stencil chains across outer spatial tiles `(tx, ty)`
     can further cut intermediate pyramid bandwidth.
