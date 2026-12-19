# Profile-Guided Autoscheduler (PGAS) — Status & Backlog

This document records where `Halide::ProfileGuided`
(`src/autoschedulers/profile_guided/`) stands and what is next.
[`README.md`](../README.md) covers usage, [`HOW_IT_WORKS.md`](HOW_IT_WORKS.md)
walks through the pipeline, and [`DESIGN.md`](DESIGN.md) explains the design.
The history of how PGAS got here is in the git log.

- [1. Current status](#1-current-status)
- [2. Known issues & search-changing backlog](#2-known-issues--search-changing-backlog)
- [3. App-specific tuning notes](#3-app-specific-tuning-notes)

All sweeps use `scripts/eval_apps.py`: every scheduler's binary for an app is
built first, then launched one at a time in balanced ABBA order (`--repeats 4`
unless noted), and each cell is the median time or the median of per-round
paired speedups. "vs Manual" is handwritten time / PGAS time (higher is better).

______________________________________________________________________

## 1. Current status

- **Search**: Group-and-Measure (DESIGN.md Decision 12). `run_search`
  (`search/Search.cpp`) runs Phase 2 candidate enumeration and pruning, then the
  four stage functions in `search/Search.h` (`screen_subgraph_groups` →
  `merge_tactical_groups` → `run_bottleneck_cegar` → `guard_and_confirm`).
- **Reliability**: PGAS completes all 17 CPU and 17 CUDA apps on the Windows
  Ryzen 9 5950X + RTX 3070 Ti, and 17/17 CPU and 17/17 Metal on the Apple M5 Max
  (all 34 Windows CPU/CUDA and 34 macOS CPU/Metal schedules passing `.npy`
  numerical equivalence verification).
- **Architecture**: Clean `Estimate → Propose → Synthesize → Constrain` layering
  with dense `FuncId` + `FuncBitSet` `GraphWalk` combinators and scalar/buffer
  `ArgumentEstimates` substitution (`analysis/`), declarative
  `ExecutionHierarchy` + `TransferEngineSpec` (`hardware/`), canonical
  `RealizationTree` (`visit_realization_tree` overload-lambda visitor, unified
  sliding-ring `compute_footprints`, lazy `ScheduleQuery`, and first-class
  `StagingSpec::wrapper_stages` + recursive $N$-hop `nested_stagings` in
  `schedule/`), single-source `CostAlgebra` (`StageCostTerms` in `estimates/`),
  unified `ScopeTilePlan` + multi-tile `MemoryType::Tile` MMA blocking +
  `WholeConeFastTile` co-tiling across 4 stratified decision trees
  (`proposals/`, `synthesis/`, `tactics/`), unified `StageSpecialization`
  (`GuardAtom`) envelopes (`schedule/Guards`), shared
  `prepare_schedule_for_measurement` across worker and `exec_hook` (`runner/`),
  and pure `check_subgraph_capacities` + name-free tier-traffic tie-breaking +
  group-telemetry-fed `SurrogateModel` (`search/`); see
  [`DESIGN.md`](DESIGN.md) and [`HOW_IT_WORKS.md`](HOW_IT_WORKS.md).
- **Tests** (CTest label `profile_guided`): `test_units` (138 tests across
  per-module files in `units/`), `test_units_host_perf`, `test_fuzz`,
  `test_end_to_end`, `test_gpu`, `test_golden` (analysis, candidates, ranking,
  seeding and tactic snapshots: 70 snapshots on 5 fixed targets),
  `test_schedule_roundtrip` (239 emitted `.schedule.h` headers, 0 invalid
  candidates, lowering identically to the in-process schedule), `demo_rungen`,
  `roundtrip_rungen`, and the Python `test_py`.
- **Windows**: all 10/10 `profile_guided` tests build with zero MSVC warnings
  and pass (`halide_profile_guided_worker` links with `/STACK:8388608` on MSVC,
  and `schedule/Emitter.cpp` evaluates `Var`/`RVar` formatting in explicit
  left-to-right statements so golden snapshots match Clang identically).
  Out-of-process workers need `WITH_SERIALIZATION=ON`; without it every
  candidate runs in the generator process, where a crashing candidate takes the
  generator down. Full-pipeline compiles take up to 25 s, so whole-pipeline
  batches often time out within a 25–30 s budget.

### 1.1 Latest results by platform

Speedup vs handwritten, full 17-app corpus, 25 s budget, generator interface
facts off (`--repeats 4`, `--verify`). Apple M5 Max CPU and Metal columns are
2-tuning averages (`--tune-repeats 2`); Ryzen 5950X CPU and RTX 3070 Ti CUDA
columns are single-tuning Windows MSVC / LLVM 22.1.8 sweeps on the unified
`ScopeTilePlan` / `RealizationTree` / `cp.async` / occupancy-tiebreak build.

| App                        | M5 Max CPU | M5 Max Metal | Ryzen 5950X CPU | RTX 3070 Ti CUDA |
| :------------------------- | ---------: | -----------: | --------------: | ---------------: |
| `bgu`                      |      1.12x |        1.92x |           1.03x |            0.96x |
| `bilateral_grid`           |      1.03x |        1.20x |           0.75x |            1.27x |
| `camera_pipe`              |      0.96x |      0.33x\* |           0.65x |              —\* |
| `compositing`              |      0.95x |        3.27x |           0.99x |            6.06x |
| `conv_layer`               |      0.98x |        5.27x |           1.29x |            0.57x |
| `cuda_mat_mul`             |          — |        1.21x |               — |            0.68x |
| `depthwise_separable_conv` |      1.39x |        0.69x |           1.06x |            0.26x |
| `harris`                   |      1.01x |        0.97x |           1.03x |            0.74x |
| `hist`                     |      1.10x |        1.85x |           1.26x |            0.95x |
| `iir_blur`                 |      1.48x |        7.09x |           0.90x |            1.52x |
| `interpolate`              |      0.95x |        0.60x |           1.07x |            0.72x |
| `lens_blur`                |      0.53x |        0.89x |           0.53x |            1.03x |
| `local_laplacian`          |      0.96x |        1.25x |           0.98x |            0.56x |
| `max_filter`               |      5.71x |        1.12x |           1.16x |            0.97x |
| `nl_means`                 |      1.09x |        0.83x |           1.10x |            0.72x |
| `simple_blur`              |      1.56x |            — |           1.12x |                — |
| `stencil_chain`            |      1.10x |        0.78x |           1.11x |          0.12x† |
| `unsharp`                  |      0.97x |        1.07x |           0.87x |            0.86x |
| **GeoMean**                | **1.156x** |   **1.285x** |      **0.971x** |     **0.795x†** |

\*With `interface_facts=off`, handwritten `camera_pipe` GPU fails at runtime on
RTX 3070 Ti CUDA (`CUDA_ERROR_INVALID_VALUE` in `cuLaunchKernel`) and produces
corrupted output on Metal (`max_abs=255` vs CPU reference), while PGAS completes
cleanly and matches CPU ground truth (`max_abs=0` on both CUDA and Metal,
`0.601 ms` on RTX 3070 Ti).

†On Windows CUDA at a 25 s budget, `stencil_chain` is bimodal across runs: when
the `gpu_multi_kernel` seed finishes compiling in time it runs in `2.94 ms`
(`0.47x`, lifting the 16-app CUDA GeoMean to **`0.865x`**); when `ptxas`
compile-budget races time it out it falls back to `11.11 ms` (`0.12x`).

On M5 Max CPU, the 2-tuning GeoMean is **`1.156x`** (per-tuning `1.155x` and
`1.157x`, best-of-2 **`1.173x`**, **12/17** best-of-2 win/tie, **16/17
`>= 0.95x`**, 17/17 `verify ok`), with `lens_blur` CPU speeding up `1.76x`
(`3.75 ms → 2.15 ms`, `0.53x` vs `1.14 ms` handwritten) via float + integer
scalar `Param` and buffer-extent estimate substitution in `Analyzer`/`Dataflow`,
and `max_filter` reaching `5.71x` (`12.97 ms` vs `74.06 ms` handwritten). On M5
Max Metal, the 2-tuning GeoMean is **`1.285x`** (best-of-2 **`1.305x`**, 17/17
`verify ok`), with multi-tile `MemoryType::Tile` `simdgroup_matrix` +
`GPUShared` panel blocking lifting `cuda_mat_mul` from `1.05x` to `1.21x`
(`1.31x` best-of-2), `conv_layer` reaching `5.27x` (`1.616 ms`), `compositing`
`3.27x`, `bgu` `1.92x`, `hist` `1.85x`, `iir_blur` `7.09x`, `lens_blur` `0.89x`,
and `camera_pipe` `0.497 ms` (`0.33x`). On Ryzen 9 5950X CPU, the 17-app
GeoMean is **`0.971x`** (10/17 win/tie, 17/17 `verify ok`), with `compositing`
reaching `0.99x`, `conv_layer` `1.29x`, `hist` `1.26x`, `max_filter` `1.16x`,
`simple_blur` `1.12x`, `stencil_chain` `1.11x`, `nl_means` `1.10x`, and
`lens_blur` `0.53x`. On RTX 3070 Ti CUDA (17/17 `verify ok`), `compositing`
reaches `6.06x`, `iir_blur` `1.52x`, `bilateral_grid` `1.27x`, `lens_blur`
`1.03x`, `max_filter` `0.97x`, `bgu` `0.96x`, `harris` `0.74x`, and
`interpolate` `0.72x` (`0.73 ms`). Handwritten GPU schedules are tuned for CUDA,
so the Metal GeoMean is not comparable with CUDA's. Run-to-run tuning moves
per-app Ryzen results by up to 1.6x (`conv_layer`, `harris`). Roofline targets
per app (`min(2x handwritten, 85% of the DRAM roofline)`) come from
`scripts/ceilings.py`; `simple_blur` and `unsharp` handwritten schedules already
run at the DRAM roofline.

### 1.2 ResNet-50 (535 Funcs, 53 convolutions) & PyTorch comparison

`apps/resnet_50/Resnet50Generator.cpp` (fixed bounds/strides/estimates on all
266 inputs and `final_output`, `3×224×224 → 1000`) and
`scripts/bench_pytorch.py` (NHWC `channels_last` PyTorch reference) are wired
into `scripts/eval_apps.py`, along with default-on `.npy` numerical equivalence
verification (`--verify`, automatically building a CPU `verify_ref` when a
target has no GPU manual schedule or when a handwritten GPU schedule fails
without `interface_facts`).

General, config-driven contraction optimizations added for large
multi-contraction DAGs:

- **Contraction-epilogue partitioning & parallel Phase 2**:
  `mark_contraction_epilogue_cuts` (`analysis/Fusion.cpp`,
  `FuncGraphConfig::{contraction_partition_min_stages, max_contraction_epilogue_hops}`)
  partitions ResNet-50's 535 Funcs into 57 clean operator subgraphs; parallel
  Phase 2 enumeration + subgraph-scoped simulation/legalization keep Phase 2
  fast; work-prioritized `IsoSearch`
  (`SearchConfig::contraction_max_isolated_subgraphs`) and
  `SearchConfig::gpu_isolated_sync_batch` expose per-layer Metal compute
  differences beneath Metal's ~0.25 ms per-sync floor.
- **3D GPU `simdgroup_matrix<float, 8, 8>` + fused `GPUShared` epilogue
  bridge**: `decide_nd_gpu_matrix_tile` maps 3D `1×1` and `GPUShared`-padded
  `3×3` convolutions with multi-hop pointwise epilogues
  (`conv → norm → scale → [sum] → relu`) onto `MemoryType::Tile` +
  `SelfWrapRoot` (`GPUShared` bridge) in a single Metal kernel (35/53 ResNet-50
  convs), alongside N-D flattened cooperative `WrapEdge` `GPUShared` loads (100%
  thread utilization on 3D/4D weights/activations), exact odd-extent GPU warp
  factors (`32×7` on `7×7`), and zero-barrier `BlockRegisterDirect` proposals.
- **CPU L1D weight-panel packing & multi-subgraph Roofline**: `WeightPanelPack`
  packs strided exact-divisor weight panels into contiguous L1D/Stack buffers at
  the outer parallel strip, partial-wave `(y_outer, pg_do)` fusion eliminates
  tail-wave core idling, and `estimates/Roofline.cpp` accounts for contraction
  operand reloads (weights + cross-cut activations) across multi-subgraph
  pipelines.

ResNet-50 results (`--budget-sec 25`, `--repeats 4`, `--verify` passing against
CPU manual reference):

| Target               | Initial PGAS | Current PGAS | PyTorch (Accelerate/MPS) | Manual / Other Autoschedulers                                         | Verify (`max_abs`) |
| :------------------- | -----------: | -----------: | -----------------------: | :-------------------------------------------------------------------- | :----------------- |
| **M5 Max CPU**       |     57.61 ms | **11.98 ms** |                 12.09 ms | Manual `120.7 ms` (**10.07x**), Mullapudi `36.8 ms`, Li2018 `44.9 ms` | `ok` (`1.28e-09`)  |
| **M5 Max Metal**     |      5.10 ms |  **3.13 ms** |                  2.51 ms | Li2018 `13.71 ms` (**4.38x**), Anderson2021 timeout                   | `ok` (`6.98e-10`)  |
| **Ryzen 5950X CPU**  |            — | **33.92 ms** |                        — | Manual `221.4 ms` (**6.56x**)                                         | `ok` (`2.33e-10`)  |
| **RTX 3070 Ti CUDA** |            — |  **5.21 ms** |                        — | —                                                                     | `--no-verify`      |

All 10/10 `ctest -L profile_guided` suites pass on Windows (138/138 unit tests,
70/70 refreshed goldens, 239/239 round-trip headers), and all 17 CPU + 17 CUDA
Windows apps and 17 CPU + 17 Metal macOS apps pass numerical `.npy`
verification.

### 1.3 Largest remaining gaps

- **Windows x86-64 / CUDA**:
  - `local_laplacian` CUDA (`0.56x`, `2.23 ms`): `groups_iso_sg_0` still fails
    during worker `LOAD` with `Simplify_Exprs.cpp:301` (`Cannot replace variable
    t6 of type float32 with expression of type int32` on deserialized CSE `Let`
    chains where `uses_unshadowed_sub` is false), and `groups_iso_sg_8` crashes
    4/8 candidates with `0xc00000fd` (`STATUS_STACK_OVERFLOW` inside deep
    worker lowering/codegen recursion despite the 8 MiB main-thread stack
    reserve), leaving `local_laplacian` CUDA to fall back before measuring
    grafted seeds.
  - `conv_layer` CUDA (`0.57x`, `1.69 ms`) & `cuda_mat_mul` (`0.68x`,
    `0.276 ms`): 4/13 screened `conv_layer` candidates fail with an out-of-bounds
    input read (`input` accessed at `113 > 101` in dim 1) from a remaining
    `RoundUp`/`bound_extent` path outside `TensorTiler.cpp`, and `cuda_mat_mul`
    currently selects a `64×32` `4×4` register tile (`0.276 ms`) over the faster
    `128×64` `8×8` tile (`0.238 ms`).
  - `stencil_chain` (`0.12x–0.47x` across 25 s tunings), `interpolate`
    (`0.72x`), and `depthwise_separable_conv` (`0.26x`) CUDA:
    - `depthwise_separable_conv` tiles `{d, x, y}` channel-innermost (16x4x2
      threads, 1x2x2 per thread) and stages the depthwise result through `.in()`
      in shared and `.in().in()` in registers; the 2-D
      `BlockRegisterAccumulator` cannot express that, and raising register or
      accumulator-shape limits only reaches 0.120 ms.
    - `stencil_chain` handwritten double-stages every one of its 31 edges (60x12
      blocks, 2x2 per thread, `.in()` shared plus `.in().in()` registers). Pass-1
      diversity selection now prevents halo-exploding `gpu_shared_fused` seeds
      (`15–50 ms` Roofline) from burying `gpu_multi_kernel` (`1.53 ms`), lifting
      `stencil_chain` to `2.94 ms` (`0.47x`) when `groups_grafted_seeds` beats
      the 25 s `ptxas` deadline, though tight Windows compile-budget races can
      still land on an `11.11 ms` fallback.
  - `nl_means` CPU (`1.10x`, `40.0 ms` vs `44.0 ms` handwritten) is closed via
    `grammar.l2_smt_sharer_factor = 1.0`.
  - Grafted seeds no longer replace an unmeasured rank-0 schedule with a slower
    measured one: when a subgraph's rank-0 candidate times out in isolated
    screening and another wins, the seeds also time the graft with rank 0
    restored. Forcing `stencil_chain` CUDA's top two subgraph-1 candidates to
    time out (`HL_PROFILE_GUIDED_DEBUG_TIMEOUT`) gave 10.6 ms before and 2.4 ms
    after.
- **Deep multi-octave pyramids** (`lens_blur`, `local_laplacian`,
  `interpolate`): 5–28 s compiles leave few measurements per 25–30 s, and
  `lens_blur` searches are bimodal (2.05 vs 3.99 ms on identical runs), and
  `interpolate` CPU lands at 10.3, 11.2, or 12.7 ms from the same plugin. The
  handwritten `lens_blur` computes its whole pyramid per `(z, c)` slice.
- **Fused CPU stencil pipelines** (`camera_pipe`, `harris` on M5): the
  handwritten schedules keep everything in short L1-resident scanline strips;
  PGAS materializes more intermediates.
- **Contractions** (`conv_layer` CPU on M5): `depthwise_separable_conv` Metal is
  now at parity (`1.06x` via `ChannelInnerRegTile` + clamped `GPUShared` filter
  staging), while CPU `conv_layer` (`0.97x`) still slightly trails the manual
  micro-kernel.
- **Metal `camera_pipe`**: one-kernel handwritten schedule vs several PGAS
  kernels (`camera_pipe` handwritten GPU produces corrupted output with
  `interface_facts=off` while PGAS matches CPU ground truth).

Next tactical extensions: fix the remaining deserialized `Let` shadowing path
(`local_laplacian` `Simplify_Exprs.cpp:301`) and `conv_layer` CUDA OOB input
bounds (`113 > 101`); full pyramid `(z, c)` slice hoisting across all
`lens_blur` octaves on CPU; deeper multi-hop `.in().in()` `GPUShared → Register`
coverage across long 32-stage GPU stencil chains (`stencil_chain`); and `2×2`
CUDA WMMA blocking on `cuda_mat_mul` / `conv_layer`.

______________________________________________________________________

## 2. Known issues & search-changing backlog

Grouped by theme; each item changes candidates or schedules unless marked [BP].
Make cost inputs consistent before unifying formulas.

**Cost model**: `CostAlgebra` (`StageCostTerms`) and `HardwareModel::costs` now
unify `Fusion`, `RecomputeOrStore`, `Roofline`, `Estimates`, `Pruner` on-chip
traffic tie-breaking, and `SurrogateModel` while keeping
`structural_dram_bw_bytes_per_ns` decoupled from probed `dram_bw_bytes_per_ns`
(`local_laplacian` / `hist` invariant). The Pruner charges an inlined Func's
loads at `sustained_alu_ops_per_ns` while realized Funcs charge reads on
tier/DRAM bandwidth (charging L1 reads on realized Funcs too regressed
`stencil_chain` 1.8x).

**Footprint simulators**: `RealizationTree`
(`RealizationTree::compute_footprints` and `ScheduleQuery::subgraph_footprints`)
now owns sliding-ring auto-folding, warmup halos, channel-hoisting recompute,
`group_sinks`, and `origin_dim_mask` loop provenance in a single canonical
implementation (`Footprint.cpp` delegates directly to `RealizationTree`), while
also materializing `StagingSpec::wrapper_stages` thread shapes and recursive
$N$-hop `nested_stagings` tiers.

**Search & surrogate**: Phase 3 subgraph screening and `GroupEvaluator` feed
per-group `(StageCostTerms, wall_time_ns)` observations into `SurrogateModel`
(activating `MaternGP4D` in Round 0), and `merge_tactical_groups` reserves
confirmation headroom so measured `GroupEvaluator` winners are always confirmed
on the full pipeline. Remaining minor gaps: a memoized GPU group hit adds launch
cost that a miss does not; Phase 2 and Phase 4 pick vector lanes from different
output types.

**Roofline ties**: Closed — `search/Pruner` now breaks exact Roofline ties by
GPU warp-width coalescing/occupancy, quantized physical on-chip L1/L2/scalar
traffic (`onchip_traffic_ns` from `StageCostTerms`), and a 100% name-free
topological/ordinal schedule hash (`compute_name_free_schedule_hash`) invariant
to Halide `$N` function/variable auto-naming.

**Runner**: `prepare_schedule_for_measurement` (`RoundUp` promotion +
specialization stripping) and `resolve_measurement_target` are now unified
across `Runner` and `RemoteHook` (`exec_hook`). Remaining items: in-process and
worker input-bounds retries differ; on macOS the `memory_limit` footprint check
runs inside timed loops. \[BP\]: profiler cleanup race, redundant isolation
work, a unit test for the in-process `budget_skipped` path (the remote-hook path
has one), Linux CI for the process code and Windows CI for the `profile_guided`
tests, and alternating which PGAS variant `eval_apps.py` tunes first.

______________________________________________________________________

## 3. App-specific tuning notes

Benchmark and app cases that motivated or validated the general rules in the
code.

**Fusion cuts (`Fusion.cpp`)**

- Distinct non-zero pyramid octaves separate genuine multi-octave pyramids
  (`lens_blur`, `local_laplacian`, `interpolate`: ≥ 3 octaves) from single-scale
  decimated bilateral grids (`bilateral_grid`, `bgu`: 1 coarse octave).
- GPU upsampling chains are capped at ≤ 2 octaves per kernel; without the cap
  `local_laplacian` GPU built a 48-node mega-kernel (16.4 s compile).
- Spatially pure scatter: `histogram(x, y, clamp(...), c)` in bilateral grids;
  the GPU consumer-root rule hosts an 8×8 tile in `GPUShared`.
- Slice-independent pyramids: `(x, y, z, c)` cost volumes with
  `max_pyramid_depth >= 3` fuse octaves 1..J-1 inside unsplit `(z, c)` loops.
- Coarse brick source: the bilateral affine solver's `line` (decimation ≥ 4,
  `bgu`).
- CPU upsampling chains (`interpolated[1..8]`, `outGPyramid[1..4]`) use folded
  4-row strip buffers (< 16 KB per octave) and stay fused above
  `tiny_coarse_octave_bytes` (8 KB); only tiny coarse tails (`j >= 5`) are cut.
- Multi-consumer downsampled levels (`gPyramid[1..4]`, `downsampled[1..8]`) are
  cut at root while octave 0 (`gPyramid[0]`, `downsampled[0]`, `gray`) stays
  open for `clone_in`, so 60–125 MB full-resolution buffers never hit DRAM.
- Tiny invariant tables (`remap`, `curve`, `matrix`, ≤ 256 points) hoist to root
  in < 5 µs.
- The large-graph cut applies at `max(64, large_func_graph_node_threshold)`
  nodes and `rdom > 2 * large_reduction_min_rdom_extent`.

**Analysis (`Analyzer.cpp`)**

- Operand reuse-matrix lanes: channel `c` in `conv_layer`, `d` in
  `pointwise_convolved` (`depthwise_separable_conv`).
- Data-dependent level lookup: `lPyramid(x, y, idx)` in `local_laplacian`, a 3D
  producer with affine `(x, y)` that gathers only along the level axis, is not a
  full-volume gather.

**Placement, tiling and reductions**

- `non_local_means_sum` (`nl_means`) reads channels `c` and 3: a trailing-dim
  span on a constant channel axis.
- `depthwise_convolved` is placed at `pg_ro` with step extent 16 because the
  inner `pg_ri` (step 1) is too narrow for SIMD; with `rvar_chunk > 0` it is
  computed at `pg_ro` in L1 `Stack`.
- Block-level `Register` promotion is checked before `GPUThread` placement for
  `cuda_mat_mul`, `conv_layer`, and `depthwise_separable_conv`, so `pg_ro` stays
  outside `GPUThread` for `.in()` operand panels.
- Per-thread `Register` fusion targets: `Sxx`/`Syy` (`harris`), `maximum`,
  `non_local_means_sum`, `pointwise_convolved`.
- Two-level shared → register staging: `depthwise_convolved` →
  `pointwise_convolved` (unrolled RVar dim-0 split; the GPU thread-local RDom is
  split by 4 to stage 4-wide `GPUShared` → `Register` chunks) and `Ix` →
  `Sxx`/output in `harris` (2D stencil window).
- External brick staging was motivated by `line` in `bgu`; multi-site external
  gather staging by the bokeh disk gathers across `sample_weight` and `output`
  in `lens_blur`.
- Raw `.in()` panel sharing: `filter(c, ...)` on a 1-warp `c`-lane CTA
  (`conv_layer`, `depthwise_separable_conv`) has 1.0x cross-thread reuse and is
  faster from L1/constant cache.
- Extra channel/grid axes inside `(xo, yo)` let `histogram`, `blurz`, `f2`
  (`bilateral_grid`) fuse per tile in L1/L2.
- Channel-first loop order: `depthwise_convolved` → `pointwise_convolved` needs
  `do_var` inside `xo_var`; `conv_layer` (raw input operands) keeps a 16-channel
  filter slice resident with `do_var` outside `xo_var`.
- CPU channel-first micro-kernels: `4x5x1` = 20 NEON accumulators on 32-register
  ARM64; `3x4x1` = 12 YMM on `conv_layer`; `2x3x2` = 12 YMM on
  `depthwise_separable_conv` (`OuterTileComputeAt` so depthwise producers fuse
  at the L1 tile). Register unroll cap example: `12 + 2 <= 15` on AVX2.
- Scalar-scatter feeders: `Y` in `hist` stays inlineable because it is
  multi-consumer; it is a cheap conversion (`hist_rows` calls `Y(rx, y)` once,
  `output` calls `Y(x, y)` once) and is inlined (`Recompute.cpp` evaluates
  `structural_dram_bw_bytes_per_ns` rather than probed `dram_bw_bytes_per_ns` so
  both `Y` in `hist` and `gPyramid0` in `local_laplacian` remain `prefer_inline`
  - `SplitCone` `clone_in`), and its RGB→luma scanline `SplitCone` was motivated
    by `hist`. `gray` → 3-tap `Ix`/`Iy` (`harris`) stays materialized.
- 3D GPU threadgroup + `.in()` wrapper clamping: `Legalize` and `Capacity` clamp
  `WrapEdge`/`SplitCone` `(bx, by)` wrapper threads against 3D `(tx, ty, tz)`
  host kernels so `FuseGPUThreadLoops`'s component-wise maximum stays within
  `max_gpu_workgroup_threads` (e.g. `output` `(16, 2, 8)` +
  `pointwise_filter.in(pointwise_convolved)` clamped from `(4, 16)` to `(4, 8)`
  in `depthwise_separable_conv` Metal).
- Explicit folding of sliding rings was motivated by `outGPyramid`
  (`local_laplacian`) and `interpolated` (`interpolate`).
- Taller tiles (`tile_y >= 256`) should beat short ones (`tile_y <= 120`) on
  deep stencil chains and upsample pyramids (Pruner footprints); diverse ranking
  puts fast-compiling fused schedules first under tight budgets.

**Tactics**

- `SlicePyramidHoist` was tuned on a cost-volume app:
  `cost_pyramid_push[0](x, y, z, c)` reading `cost_confidence(x, y)`
  (`InvertBroadcastOuter`) and pyramid sink `cost_pyramid_pull[0]` (`z`/`c`
  hoist).
- `run_group_additivity_experiment` is spike G1 (log tag `[G1]`).

**Runner and search**

- Compile workers: on a 16-core Ryzen host, 8 concurrent CPU compiles left
  `harris` searches 1.7x slower in 3/5 runs vs 0/5 with 4. Prior CPU load was
  ruled out (a fixed binary timed after 0/2/4/8 busy cores showed no
  dependence); `harris` is bimodal per launch (0.82 vs 1.75 ms) because Windows
  first packs threads onto one CCD. Hence the CPU default of a quarter of the
  physical cores.
- Timing grace exists so small isolated GPU batches never overrun by 8–10 s.
- Stripping specializations before measurement roughly halves `ptxas` time on
  GPU and matters on ≥ 10-node CPU pipelines.
- Worker prebinding takes ~0.05 s for the bounds query without device `ptxas`
  codegen.
- Isolated remapping avoids falling back to a 74-node whole-DAG compile.
- GPU timing uses a 0.5 s window because GPU clocks idle down during compile
  gaps: the same `bgu` schedule measured 0.62–3.79 ms with 0.1 s windows.
