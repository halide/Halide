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
- **CPU Performance Baseline (Post-Nine-Invariants Full Sweep)**: Across all 17
  CPU pipelines, PGAS achieves:
  - **`5.106x` GeoMean** vs. `Li2018` (**15/15 wins** — 100% win rate, up from
    `4.932x`).
  - **`1.258x` GeoMean** vs. `Mullapudi2016` (**11/17 wins**, up **`+31.2%`**
    from `0.959x` / `9/17`).
  - **`0.693x` GeoMean** vs. `Adams2019` (**6/15 outright wins** + 2 apps where
    `Adams2019` fails/times out, up **`+25.5%`** from `0.552x` / `4/15`).
  - **`0.461x` GeoMean** vs. handwritten schedules (up **`+22.3%`** from
    `0.377x` and **`2.11x`** from `0.219x` initial), with **3/17 outright wins**
    over handwritten (`max_filter` **`1.17x`**, `simple_blur` **`1.16x`**,
    `iir_blur` **`1.10x`**) plus near-parity on `unsharp` (**`0.99x`**) and
    `harris` (**`0.92x`**).
- **GPU Performance Baseline (Zero Offline Weights)**: On CUDA (`RTX 3070 Ti`),
  PGAS achieves **`1.747x` GeoMean** vs. `Li2018` (**14/16 wins** — 87.5% win
  rate, up **`+30.3%`** from `1.341x`), **`0.895x` GeoMean** vs. the learned
  `Anderson2021` cost model (up **`+23.8%`** from `0.723x` — nearly 90% parity
  with zero offline training, beating/tying `Anderson2021` on `bilateral_grid`
  **`2.61x`**, `iir_blur` **`2.25x`**, and `depthwise_separable_conv`
  **`1.00x`**, while succeeding on all 4 pipelines \[`bgu`, `lens_blur`,
  `local_laplacian`, `nl_means`\] where `Anderson2021` crashes or times out),
  and **`0.282x` GeoMean** vs. handwritten schedules (up **`+35.6%`** from
  `0.208x`, including **`0.97x`** on `stencil_chain`, **`0.73x`** on `iir_blur`,
  **`0.70x`** on `max_filter`, **`0.62x`** on `compositing`, and **`0.52x`** on
  `nl_means`).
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

______________________________________________________________________

## 3. Benchmark Results Across `apps/`

All benchmarks were compiled ahead-of-time via `scripts/eval_apps.py` and
executed strictly sequentially via `RunGenMain` (`--benchmarks=all`).

### 3.1 CPU Full Sweep (`x86-64-windows` — AMD Ryzen 9 5950X, 16C/32T AVX2)

| App                        | Manual (ms) | Mullapudi2016 (ms) | Li2018 (ms) | Adams2019 (ms) |  PGAS (ms) | PGAS vs Manual | PGAS vs Mullapudi | PGAS vs Li2018 | PGAS vs Adams2019 | Cold Tune (s) | Warm Hit (ms) | Status                 |
| :------------------------- | ----------: | -----------------: | ----------: | -------------: | ---------: | -------------: | ----------------: | -------------: | ----------------: | ------------: | ------------: | :--------------------- |
| `bgu`                      |       9.660 |             28.847 |     283.035 |          6.159 |     26.873 |          0.36x |         **1.07x** |     **10.53x** |             0.23x |         69.30 |           N/A | ok                     |
| `bilateral_grid`           |       3.393 |              2.850 |        FAIL |          2.477 |      6.113 |          0.56x |             0.47x |            N/A |             0.41x |         28.07 |        1254.7 | `run_fail:li2018`      |
| `camera_pipe`              |       0.824 |              5.938 |      52.256 |          3.406 |  **4.181** |          0.20x |         **1.42x** |     **12.50x** |             0.81x |         30.15 |        2778.6 | ok                     |
| `compositing`              |       0.447 |              6.385 |      28.623 |          3.204 |  **2.435** |          0.18x |         **2.62x** |     **11.75x** |         **1.32x** |         37.26 |        3034.0 | ok                     |
| `conv_layer`               |      23.325 |             31.896 |      64.173 |         14.793 | **28.138** |          0.83x |         **1.13x** |      **2.28x** |             0.53x |         17.75 |          91.8 | ok                     |
| `depthwise_separable_conv` |       0.127 |              1.943 |       6.321 |          0.488 |      3.337 |          0.04x |             0.58x |      **1.89x** |             0.15x |         28.80 |        2010.7 | ok                     |
| `harris`                   |       1.315 |              7.680 |      32.902 |          1.364 |      1.425 |      **0.92x** |         **5.39x** |     **23.10x** |         **0.96x** |         26.06 |        1037.4 | ok                     |
| `hist`                     |       1.807 |              7.152 |      21.077 |          3.752 |  **3.038** |          0.59x |         **2.35x** |      **6.94x** |         **1.24x** |         26.29 |         726.8 | ok                     |
| `iir_blur`                 |      16.465 |             43.503 |      76.556 |         13.264 | **15.015** |      **1.10x** |         **2.90x** |      **5.10x** |             0.88x |         21.15 |         285.4 | ok                     |
| `interpolate`              |      10.418 |             20.222 |      61.614 |         24.253 | **22.662** |          0.46x |             0.89x |      **2.72x** |         **1.07x** |         47.18 |           N/A | ok                     |
| `lens_blur`                |       6.876 |              9.253 |      43.394 |        TIMEOUT | **30.714** |          0.22x |             0.30x |      **1.41x** |               N/A |         99.80 |           N/A | `timeout:adams2019`    |
| `local_laplacian`          |      25.257 |             39.567 |     134.354 |           FAIL | **74.482** |          0.34x |             0.53x |      **1.80x** |               N/A |         67.45 |           N/A | `build_fail:adams2019` |
| `max_filter`               |     100.055 |            151.543 |     255.439 |         78.793 | **85.465** |      **1.17x** |         **1.77x** |      **2.99x** |             0.92x |         26.75 |         745.6 | ok                     |
| `nl_means`                 |      41.669 |             96.093 |        FAIL |         28.659 | **98.412** |          0.42x |             0.98x |            N/A |             0.29x |         28.77 |        1582.1 | `run_fail:li2018`      |
| `simple_blur`              |       4.897 |              6.531 |      20.884 |          5.249 |  **4.233** |      **1.16x** |         **1.54x** |      **4.93x** |         **1.24x** |         27.97 |        1646.2 | ok                     |
| `stencil_chain`            |       5.385 |              9.217 |      77.021 |          8.322 |  **7.537** |          0.71x |         **1.22x** |     **10.22x** |         **1.10x** |         33.23 |           N/A | ok                     |
| `unsharp`                  |       3.104 |              7.344 |      22.949 |          4.041 |  **3.128** |      **0.99x** |         **2.35x** |      **7.34x** |         **1.29x** |         27.40 |        1962.3 | ok                     |
| **Completion / GeoMean**   |   **17/17** |          **17/17** |   **15/17** |      **15/17** |  **17/17** |     **0.461x** |        **1.258x** |     **5.106x** |        **0.693x** |             — |             — | **11/17 vs Mullapudi** |

### 3.2 GPU Full Sweep (`host-cuda-cuda_capability_80` — NVIDIA GeForce RTX 3070 Ti)

| App                        | Manual (ms) | Li2018 (ms) | Anderson2021 (ms) |  PGAS (ms) | PGAS vs Manual | PGAS vs Li2018 | PGAS vs Anderson2021 | Cold Tune (s) | Warm Hit (ms) | Status                                    |
| :------------------------- | ----------: | ----------: | ----------------: | ---------: | -------------: | -------------: | -------------------: | ------------: | ------------: | :---------------------------------------- |
| `bgu`                      |       0.580 |      16.238 |           TIMEOUT | **17.482** |          0.03x |          0.93x |                  N/A |         32.09 |           N/A | `timeout:anderson2021`                    |
| `bilateral_grid`           |       0.278 |       0.904 |             2.110 |  **0.808** |          0.34x |      **1.12x** |            **2.61x** |         26.14 |        1451.4 | ok                                        |
| `camera_pipe`              |       0.498 |       2.074 |             1.094 |  **1.797** |          0.28x |      **1.15x** |                0.61x |         31.94 |           N/A | ok                                        |
| `compositing`              |       0.450 |       1.459 |             0.639 |  **0.729** |          0.62x |      **2.00x** |                0.88x |         26.85 |         344.4 | ok                                        |
| `conv_layer`               |       0.991 |      16.018 |             5.314 |     11.490 |          0.09x |      **1.39x** |                0.46x |         16.28 |         269.4 | ok                                        |
| `cuda_mat_mul`             |       0.186 |       2.375 |             1.010 |      1.563 |          0.12x |      **1.52x** |                0.65x |         19.61 |         259.1 | ok                                        |
| `depthwise_separable_conv` |       0.042 |       0.540 |             0.264 |  **0.263** |          0.16x |      **2.05x** |            **1.00x** |         26.94 |        1155.7 | ok                                        |
| `harris`                   |       0.156 |       0.757 |             0.349 |  **0.403** |          0.39x |      **1.88x** |                0.87x |         28.30 |        1778.5 | ok                                        |
| `hist`                     |       0.330 |       2.717 |             0.790 |  **1.077** |          0.31x |      **2.52x** |                0.73x |         25.69 |         541.9 | ok                                        |
| `iir_blur`                 |       2.128 |       2.528 |             6.537 |  **2.899** |      **0.73x** |          0.87x |            **2.25x** |         19.71 |         380.1 | ok                                        |
| `interpolate`              |       0.526 |       4.486 |             1.825 |  **2.176** |          0.24x |      **2.06x** |                0.84x |         39.97 |           N/A | ok                                        |
| `lens_blur`                |       0.477 |       9.412 |           TIMEOUT |  **2.663** |          0.18x |      **3.53x** |                  N/A |         58.51 |           N/A | `timeout:anderson2021`                    |
| `local_laplacian`          |       1.267 |      17.860 |           TIMEOUT |  **4.256** |          0.30x |      **4.20x** |                  N/A |         47.29 |           N/A | `timeout:anderson2021`                    |
| `max_filter`               |       6.773 |      19.580 |             6.882 |  **9.705** |      **0.70x** |      **2.02x** |                0.71x |         25.99 |         759.3 | ok                                        |
| `nl_means`                 |      10.163 |        FAIL |              FAIL | **19.441** |      **0.52x** |            N/A |                  N/A |         28.10 |        2672.2 | `run_fail:li2018,build_fail:anderson2021` |
| `stencil_chain`            |       1.367 |       3.007 |             1.236 |  **1.411** |      **0.97x** |      **2.13x** |                0.88x |         32.63 |           N/A | ok                                        |
| `unsharp`                  |       0.218 |       0.791 |             0.453 |      0.596 |          0.37x |      **1.33x** |                0.76x |         27.84 |        2204.4 | ok                                        |
| **Completion / GeoMean**   |   **17/17** |   **16/17** |         **13/17** |  **17/17** |     **0.282x** |     **1.747x** |           **0.895x** |             — |             — | **14/16 vs Li2018**                       |

### 3.3 Progression Across Baseline Sweeps (Post-4.1–4.5 vs. Post-Nine-Invariants)

| Metric / App                    | Prior CPU Baseline | New CPU Baseline |  CPU Delta | Prior GPU Baseline | New GPU Baseline |  GPU Delta |
| :------------------------------ | -----------------: | ---------------: | ---------: | -----------------: | ---------------: | ---------: |
| **Completion Reliability**      |              17/17 |        **17/17** |        0.0 |              17/17 |        **17/17** |        0.0 |
| **GeoMean vs. Handwritten**     |             0.377x |       **0.461x** | **+22.3%** |             0.208x |       **0.282x** | **+35.6%** |
| **GeoMean vs. `Mullapudi2016`** |             0.959x |       **1.258x** | **+31.2%** |                N/A |              N/A |        N/A |
| **Wins vs. `Mullapudi2016`**    |               9/17 |        **11/17** |     **+2** |                N/A |              N/A |        N/A |
| **GeoMean vs. `Li2018`**        |             4.932x |       **5.106x** |  **+3.5%** |             1.341x |       **1.747x** | **+30.3%** |
| **GeoMean vs. `Adams2019`**     |             0.552x |       **0.693x** | **+25.5%** |                N/A |              N/A |        N/A |
| **GeoMean vs. `Anderson2021`**  |                N/A |              N/A |        N/A |             0.723x |       **0.895x** | **+23.8%** |
| `camera_pipe` (ms)              |             14.395 |        **4.181** |  **3.44x** |              1.930 |        **1.797** |  **1.07x** |
| `nl_means` (ms)                 |            308.010 |       **98.412** |  **3.13x** |             56.416 |       **19.441** |  **2.90x** |
| `interpolate` (ms)              |             28.979 |       **22.662** |  **1.28x** |              7.808 |        **2.176** |  **3.59x** |
| `bgu` (ms)                      |             23.807 |           26.873 |      0.89x |             49.049 |       **17.482** |  **2.81x** |
| `stencil_chain` (ms)            |              9.163 |        **7.537** |  **1.22x** |              2.878 |        **1.411** |  **2.04x** |
| `compositing` (ms)              |              3.660 |        **2.435** |  **1.50x** |              1.058 |        **0.729** |  **1.45x** |
| `max_filter` (ms)               |             78.124 |           85.465 |      0.91x |             15.029 |        **9.705** |  **1.55x** |
| `lens_blur` (ms)                |             37.008 |       **30.714** |  **1.20x** |              3.447 |        **2.663** |  **1.29x** |
| `conv_layer` (ms)               |             32.264 |       **28.138** |  **1.15x** |             11.574 |       **11.490** |  **1.01x** |
| `local_laplacian` (ms)          |             78.228 |       **74.482** |  **1.05x** |              4.588 |        **4.256** |  **1.08x** |

### 3.4 PGAS vs. Handwritten Summary (`apps/`, Sorted by CPU Speedup)

| Tier                                            | App                        | CPU Manual (ms) | CPU PGAS (ms) | CPU vs Handwritten | GPU Manual (ms) | GPU PGAS (ms) | GPU vs Handwritten |
| :---------------------------------------------- | :------------------------- | --------------: | ------------: | -----------------: | --------------: | ------------: | -----------------: |
| **Wins / Parity ($\\ge 0.90\\text{x}$)**        | `max_filter`               |         100.055 |    **85.465** |          **1.17x** |           6.773 |         9.705 |          **0.70x** |
|                                                 | `simple_blur`              |           4.897 |     **4.233** |          **1.16x** |             N/A |           N/A |                N/A |
|                                                 | `iir_blur`                 |          16.465 |    **15.015** |          **1.10x** |           2.128 |         2.899 |          **0.73x** |
|                                                 | `unsharp`                  |           3.104 |     **3.128** |          **0.99x** |           0.218 |         0.596 |              0.37x |
|                                                 | `harris`                   |           1.315 |     **1.425** |          **0.92x** |           0.156 |         0.403 |              0.39x |
| **Competitive ($0.40\\text{x}–0.89\\text{x}$)** | `conv_layer`               |          23.325 |        28.138 |          **0.83x** |           0.991 |        11.490 |              0.09x |
|                                                 | `stencil_chain`            |           5.385 |         7.537 |          **0.71x** |           1.367 |     **1.411** |          **0.97x** |
|                                                 | `hist`                     |           1.807 |         3.038 |              0.59x |           0.330 |         1.077 |              0.31x |
|                                                 | `bilateral_grid`           |           3.393 |         6.113 |              0.56x |           0.278 |         0.808 |              0.34x |
|                                                 | `interpolate`              |          10.418 |        22.662 |              0.46x |           0.526 |         2.176 |              0.24x |
|                                                 | `nl_means`                 |          41.669 |        98.412 |              0.42x |          10.163 |        19.441 |          **0.52x** |
| **Gap Tail ($< 0.40\\text{x}$)**                | `bgu`                      |           9.660 |        26.873 |              0.36x |           0.580 |        17.482 |              0.03x |
|                                                 | `local_laplacian`          |          25.257 |        74.482 |              0.34x |           1.267 |         4.256 |              0.30x |
|                                                 | `lens_blur`                |           6.876 |        30.714 |              0.22x |           0.477 |         2.663 |              0.18x |
|                                                 | `camera_pipe`              |           0.824 |         4.181 |              0.20x |           0.498 |         1.797 |              0.28x |
|                                                 | `compositing`              |           0.447 |         2.435 |              0.18x |           0.450 |         0.729 |          **0.62x** |
|                                                 | `cuda_mat_mul`             |             N/A |           N/A |                N/A |           0.186 |         1.563 |              0.12x |
|                                                 | `depthwise_separable_conv` |           0.127 |         3.337 |              0.04x |           0.042 |         0.263 |              0.16x |
| **Corpus Geometric Mean**                       | **All 17 Evaluated Apps**  |               — |             — |         **0.461x** |               — |             — |         **0.282x** |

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

______________________________________________________________________

## 5. Summary & Remaining Gaps vs. Handwritten Schedules

### Current Assessment

PGAS achieves **`100%` (`34/34`) end-to-end reliability** across CPU and GPU
with **zero offline training**, outperforming `Li2018` on both CPU (**`5.11x`**)
and GPU (**`1.75x`**), outperforming `Mullapudi2016` on CPU (**`1.26x`**,
`11/17` wins), reaching **`0.90x`** of the learned `Anderson2021` GPU cost model
(while succeeding on all 4 GPU apps where `Anderson2021` crashes or times out),
and reaching **`0.461x` CPU** / **`0.282x` GPU** GeoMean relative to expert
handwritten schedules. PGAS already beats or essentially ties handwritten
schedules on **4 CPU apps** (`max_filter` `1.17x`, `simple_blur` `1.16x`,
`iir_blur` `1.10x`, `unsharp` `0.99x`, plus `harris` `0.92x`) and **1 GPU app**
(`stencil_chain` `0.97x`, with `iir_blur` `0.73x` and `max_filter` `0.70x`
following closely).

### Primary Remaining Bottlenecks Toward $>1.0\\text{x}$ Handwritten Parity

1. **Dense & Depthwise Contraction Micro-Kernels (`depthwise_separable_conv`,
   `conv_layer`, `cuda_mat_mul`)**:
   - Handwritten schedules chain two-level shared $\\rightarrow$ register
     wrapper staging (`Func::in().in()`), fuse depthwise/pointwise stages or
     bias/ReLU epilogues directly into register accumulators, and map warp-level
     matrix tiles (`gpu_lanes` / `rfactor` across `k`).
2. **Narrow-Integer Interleaved Camera & Alpha Pipelines (`camera_pipe`,
   `compositing` on CPU)**:
   - Handwritten CPU schedules exploit `uint8`/`uint16` widening/narrowing SIMD
     vector lanes (`32–64` lanes per vector register), deinterleaved load
     folding (`mux`/Bayer phase alignment), and deeper fused L1 scanline strips
     to avoid intermediate memory traffic on sub-millisecond pipelines.
3. **Coarse 3D/4D Grid Slicing & Patch-Reuse Stencils (`bgu` GPU, `lens_blur`,
   `local_laplacian`, `nl_means`)**:
   - On `bgu` GPU, cooperative `GPUShared` caching of the low-resolution
     bilateral grid (`interpolated_matrix_y` / `blurz`) across spatial
     threadblocks can eliminate repeated trilinear global-memory gathers in
     `slice`.
   - On `nl_means` and `lens_blur`, sharing patch-difference / push-pull
     producers across outer spatial tiles `(tx, ty)` while keeping the final
     reduction register-tiled at `(x, y)` eliminates halo recomputation.
