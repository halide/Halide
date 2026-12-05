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
- **CPU Performance Progress**: Replacing initial ad-hoc heuristics with the
  Algebraic Spanning Grammar, transitive `Internal::box_required` capacity
  propagation, false-sharing guards, and CEGAR repair improved PGAS's CPU
  geometric-mean speedup by **`1.68x`** overall:
  - **`4.203x` GeoMean** vs. `Li2018` (**15/15 wins** — 100% win rate).
  - **`0.954x` GeoMean** vs. `Mullapudi2016` (**7/17 wins**, up from `0.634x`).
  - **`0.528x` GeoMean** vs. `Adams2019` (**5/15 wins** + 2 apps where
    `Adams2019` fails, up from `0.310x`).
  - **`0.368x` GeoMean** vs. handwritten schedules (up from `0.219x`), with
    **outright wins over handwritten** on `max_filter` (**`1.19x`**) and
    `simple_blur` (**`1.13x`**), and near-parity on `harris` (**`0.99x`**),
    `unsharp` (**`0.97x`**), and `iir_blur` (**`0.96x`**).
- **GPU Performance (Zero Offline Weights)**: On CUDA (`RTX 3070 Ti`), PGAS
  achieves **`1.361x` GeoMean** vs. `Li2018` (**13/16 wins**) and **`0.797x`
  GeoMean** vs. the learned `Anderson2021` cost model—beating `Anderson2021`
  outright on `bilateral_grid` (**`2.65x`**), `iir_blur` (**`2.23x`**), and
  `depthwise_separable_conv` (**`1.40x`**) while succeeding on all 4 pipelines
  (`bgu`, `lens_blur`, `local_laplacian`, `nl_means`) where `Anderson2021`
  crashes or times out.
- **Verification & Test Suite (`5/5` CTests Passing)**: Unit tests
  (`profile_guided_test_units`), randomized 1D–5D DAG fuzzer
  (`profile_guided_test_fuzz`), end-to-end JIT/partial/recursive plugin tests
  (`profile_guided_test_end_to_end`), AOT `RunGen` demo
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

______________________________________________________________________

## 3. Benchmark Results Across `apps/`

All benchmarks were compiled ahead-of-time via `scripts/eval_apps.py` and
executed strictly sequentially via `RunGenMain` (`--benchmarks=all`).

### 3.1 CPU Full Sweep (`x86-64-windows` — AMD Ryzen 9 5950X, 16C/32T AVX2)

| App                        | Manual (ms) | Mullapudi2016 (ms) | Li2018 (ms) | Adams2019 (ms) |  PGAS (ms) | PGAS vs Manual | PGAS vs Mullapudi | PGAS vs Li2018 | PGAS vs Adams2019 | Status                 |
| :------------------------- | ----------: | -----------------: | ----------: | -------------: | ---------: | -------------: | ----------------: | -------------: | ----------------: | :--------------------- |
| `bgu`                      |      10.435 |             29.156 |     283.938 |          6.467 |     46.028 |          0.23x |             0.63x |      **6.17x** |             0.14x | ok                     |
| `bilateral_grid`           |       3.514 |              2.770 |        FAIL |          2.662 |      6.801 |          0.52x |             0.41x |            N/A |             0.39x | `run_fail:li2018`      |
| `camera_pipe`              |       0.869 |              6.424 |      48.777 |          3.346 |      8.270 |          0.11x |             0.78x |      **5.90x** |             0.40x | ok                     |
| `compositing`              |       0.413 |              6.258 |      29.994 |          2.895 |      3.124 |          0.13x |         **2.00x** |      **9.60x** |             0.93x | ok                     |
| `conv_layer`               |      23.248 |             31.093 |      65.948 |         15.521 |     37.399 |          0.62x |             0.83x |      **1.76x** |             0.42x | ok                     |
| `depthwise_separable_conv` |       0.178 |              2.071 |       6.168 |          0.492 |      4.361 |          0.04x |             0.47x |      **1.41x** |             0.11x | ok                     |
| `harris`                   |       1.400 |              4.274 |      33.399 |          1.222 |      1.413 |      **0.99x** |         **3.03x** |     **23.64x** |             0.87x | ok                     |
| `hist`                     |       1.774 |              6.085 |      21.963 |          3.921 |      2.629 |          0.67x |         **2.31x** |      **8.35x** |         **1.49x** | ok                     |
| `iir_blur`                 |      17.603 |             44.624 |      78.460 |         17.089 |     18.390 |      **0.96x** |         **2.43x** |      **4.27x** |             0.93x | ok                     |
| `interpolate`              |      11.354 |             19.819 |      61.476 |         31.334 |     24.048 |          0.47x |             0.82x |      **2.56x** |         **1.30x** | ok                     |
| `lens_blur`                |       6.228 |             12.291 |      41.844 |        TIMEOUT |     15.677 |          0.40x |             0.78x |      **2.67x** |               N/A | `timeout:adams2019`    |
| `local_laplacian`          |      24.304 |             39.442 |     134.069 |           FAIL |    104.113 |          0.23x |             0.38x |      **1.29x** |               N/A | `build_fail:adams2019` |
| `max_filter`               |     108.712 |            167.725 |     267.558 |         92.654 | **91.023** |      **1.19x** |         **1.84x** |      **2.94x** |         **1.02x** | ok                     |
| `nl_means`                 |      43.313 |            101.734 |        FAIL |         30.456 |    367.467 |          0.12x |             0.28x |            N/A |             0.08x | `run_fail:li2018`      |
| `simple_blur`              |       5.143 |              6.540 |      20.733 |          5.535 |  **4.550** |      **1.13x** |         **1.44x** |      **4.56x** |         **1.22x** | ok                     |
| `stencil_chain`            |       4.821 |              8.917 |      83.667 |          7.918 |     20.637 |          0.23x |             0.43x |      **4.05x** |             0.38x | ok                     |
| `unsharp`                  |       3.354 |              7.441 |      22.171 |          4.054 |      3.447 |      **0.97x** |         **2.16x** |      **6.43x** |         **1.18x** | ok                     |
| **Completion / GeoMean**   |   **17/17** |          **17/17** |   **15/17** |      **15/17** |  **17/17** |     **0.368x** |        **0.954x** |     **4.203x** |        **0.528x** | —                      |

### 3.2 GPU Full Sweep (`host-cuda` — NVIDIA GeForce RTX 3070 Ti)

| App                        | Manual (ms) | Li2018 (ms) | Anderson2021 (ms) |  PGAS (ms) | PGAS vs Manual | PGAS vs Li2018 | PGAS vs Anderson2021 | Status                                    |
| :------------------------- | ----------: | ----------: | ----------------: | ---------: | -------------: | -------------: | -------------------: | :---------------------------------------- |
| `bgu`                      |       0.627 |      16.827 |              FAIL |    171.661 |         0.004x |          0.10x |                  N/A | `build_fail:anderson2021`                 |
| `bilateral_grid`           |       0.283 |       0.919 |             2.219 |  **0.837** |          0.34x |      **1.10x** |            **2.65x** | ok                                        |
| `camera_pipe`              |       0.464 |       2.096 |             1.160 |      1.963 |          0.24x |      **1.07x** |                0.59x | ok                                        |
| `compositing`              |       0.484 |       1.463 |             0.678 |      1.089 |          0.44x |      **1.34x** |                0.62x | ok                                        |
| `conv_layer`               |       1.000 |      16.349 |             5.415 |      8.467 |          0.12x |      **1.93x** |                0.64x | ok                                        |
| `cuda_mat_mul`             |       0.187 |       2.398 |             0.989 |      1.556 |          0.12x |      **1.54x** |                0.64x | ok                                        |
| `depthwise_separable_conv` |       0.042 |       0.522 |             0.267 |  **0.191** |          0.22x |      **2.73x** |            **1.40x** | ok                                        |
| `harris`                   |       0.157 |       0.774 |             0.358 |      0.462 |          0.34x |      **1.68x** |                0.78x | ok                                        |
| `hist`                     |       0.323 |       2.821 |             0.834 |      1.037 |          0.31x |      **2.72x** |                0.80x | ok                                        |
| `iir_blur`                 |       2.205 |       2.547 |             6.737 |  **3.015** |          0.73x |          0.84x |            **2.23x** | ok                                        |
| `interpolate`              |       0.570 |       4.553 |             1.844 |      2.874 |          0.20x |      **1.58x** |                0.64x | ok                                        |
| `lens_blur`                |       0.496 |       9.505 |           TIMEOUT |  **3.246** |          0.15x |      **2.93x** |                  N/A | `timeout:anderson2021`                    |
| `local_laplacian`          |       1.292 |      18.495 |           TIMEOUT |  **3.998** |          0.32x |      **4.63x** |                  N/A | `timeout:anderson2021`                    |
| `max_filter`               |       7.002 |      20.009 |             6.999 |     21.000 |          0.33x |          0.95x |                0.33x | ok                                        |
| `nl_means`                 |      10.404 |        FAIL |              FAIL | **60.794** |          0.17x |            N/A |                  N/A | `run_fail:li2018,build_fail:anderson2021` |
| `stencil_chain`            |       1.403 |       3.084 |             1.298 |      2.934 |          0.48x |      **1.05x** |                0.44x | ok                                        |
| `unsharp`                  |       0.218 |       0.818 |             0.436 |      0.611 |          0.36x |      **1.34x** |                0.71x | ok                                        |
| **Completion / GeoMean**   |   **17/17** |   **16/17** |         **13/17** |  **17/17** |     **0.210x** |     **1.361x** |           **0.797x** | —                                         |

______________________________________________________________________

## 4. Remaining Work & Optimization Roadmap

The CPU and GPU sweeps isolate five high-leverage structural gaps separating
current PGAS schedules from beating handwritten schedules across the remaining
tail pipelines:

### 4.1 Reduction-Loop (`RVar`) Producer Fusion (`nl_means`, `lens_blur`)

- **Current Gap**: On `nl_means` (`367 ms` CPU / `60.8 ms` GPU vs. `43.3 ms` /
  `10.4 ms` manual), 4D patch-difference stages `d(x, y, dx, dy)`, `blur_d_y`,
  `blur_d`, and `w` have pure dimensions `(dx, dy)` indexed solely by the
  consumer update stage's reduction domain `RDom(s_dom.x, s_dom.y)`. Placing
  them at `ComputeRoot` or `StoreAt(yo)` materializes all `49` `(dx, dy)` planes
  simultaneously (`~769 MB`).
- **Planned Fix**: Extend `RulePlacement`'s dominance lattice LCA walk to
  include **consumer update-stage `RVar` scopes**
  (`compute_at(consumer, s_dom.y)` / `s_dom.x`) whenever producer pure
  dimensions bind 1-to-1 to consumer `RVar`s, collapsing 4D patch volumes into
  L1/L2-resident 2D slices.

### 4.2 Multi-Stage L2 Segment Checkpointing & Stack-Folded Rings (`stencil_chain`, `camera_pipe`)

- **Current Gap**: On deep 20–32-stage stencil chains (`stencil_chain`:
  `20.6 ms` vs. `4.82 ms` manual; `camera_pipe`: `8.27 ms` vs. `0.87 ms`
  manual), fusing all 20+ stages into a single `StoreAt(yo) + ComputeAt(yi)`
  strip incurs per-thread heap `halide_malloc` calls on symbolic strip widths
  and exceeds L1D working-set capacity, while 2D `512x128` tiles exhaust L2
  every 3 stages.
- **Planned Fix**:
  1. Pair bounded 2D `tx` × `ty` outer tiles with explicit `.fold_storage(y, K)`
     so Halide proves compile-time constant ring sizes
     (`tx * K * bytes <= 16 KB`) and lowers ring buffers to zero-overhead stack
     `alloca`s.
  2. Partition long single-subgraph stencil chains into L2-sized 6–8-stage
     sliding groups rather than checkpointing individual stages to DRAM.

### 4.3 2D Register-Blocked Tensor Micro-Kernels & Cooperative `GPUShared` `RVar` Staging (`conv_layer`, `depthwise_separable_conv`, `cuda_mat_mul`)

- **Current Gap**: Dense contractions (`conv_layer`, `depthwise_separable_conv`,
  `cuda_mat_mul`) require simultaneous 2D/3D register tiling across spatial
  `(xi, yi)` and output-channel `ci` axes with `RVar` ordered
  outermost-inside-tile to reuse loaded weights/activations across multiple FMA
  accumulators, plus cooperative `.in()` `GPUShared` staging across `RVar` tiles
  (`ro`/`ri`) on GPU.
- **Planned Fix**:
  1. Generalize `RuleReduction` Case 3D to synthesize
     `(unroll_x, unroll_y, unroll_c)` register-accumulator tiles bounded by
     $\\text{ux}\\cdot\\text{uy}\\cdot\\text{uc} \\le 0.75,R\_{\\text{vec}}$.
  2. Add `Func::in()` `GPUShared` tile staging inside `ro`
     (`split(r, ro, ri, K)`) for high-reuse matrix/convolution inputs on GPU.

### 4.4 Small-Grid Batch `GPUBlock` Mapping & Multi-Octave Strip Fusion (`bgu`, `local_laplacian`)

- **Current Gap**:
  - `bgu` GPU (`171.7 ms` vs. `0.63 ms` manual): Low-resolution bilateral-grid
    stages (`~16x24` spatial cells, `4x4` linear-system channels) launch too few
    2D `(x, y)` threadblocks to saturate GPU SMs unless outer batch/grid axes
    `(z, c)` are mapped to `gpu_blocks` and tiny `4x4` Cholesky loops are
    unrolled in registers.
  - `local_laplacian` CPU (`104.1 ms` vs. `24.3 ms` manual): 8-octave pyramids
    benefit from fusing `gPyramid[k]` into `lPyramid[k]` strips within each
    octave rather than materializing every pyramid level separately at
    `ComputeRoot`.
- **Planned Fix**: Promote outer batch dimensions into `gpu_blocks` whenever 2D
  spatial block count $< 2 \\cdot N\_{\\text{SM}}$, and relax
  `multiscale_boundary` cuts to checkpoint only every second octave when
  intermediate octave footprints fit within L2.

### 4.5 Multi-Backend GPU Coverage, Python Bindings, & CI Integration

- Validate GPU codegen and `HardwareProfile` probing on Metal, Vulkan,
  D3D12Compute, and OpenCL targets alongside CUDA.
- Add Python bindings test coverage (`python_bindings/test/`) exercising
  `hl.AutoschedulerParams("ProfileGuided", ...)` across `full`, `partial`, and
  `refine` modes.
- Integrate `profile_guided` CTest suites (including `profile_guided_test_fuzz`)
  into the top-level CI workflow matrix.
