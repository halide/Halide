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
  Ryzen 9 5950X + RTX 3070 Ti, and 17/17 CPU and 17/17 Metal on the Apple M5
  Max.
- **Architecture**: 10 tactics (`tactics/`), each a `TacticDef` table entry
  registered in `TacticRegistry::default_registry()` and routed by
  `TacticTrigger`, compose the rewrite primitives in `synthesis/Rewrites` and
  are expanded by the analytical `BeamSearch`; see
  [`HOW_IT_WORKS.md`](HOW_IT_WORKS.md).
- **Tests** (CTest label `profile_guided`): `test_units` (105 tests across
  per-module files in `units/`), `test_units_host_perf`, `test_fuzz`,
  `test_end_to_end`, `test_gpu`, `test_golden` (analysis, candidates, ranking,
  seeding and tactic snapshots: 70 snapshots on 5 fixed targets),
  `test_schedule_roundtrip` (emitted `.schedule.h` headers lower identically to
  the in-process schedule), `demo_rungen`, `roundtrip_rungen`, and the Python
  `test_py`.
- **Windows**: all `profile_guided` tests build and pass with MSVC.
  Out-of-process workers need `WITH_SERIALIZATION=ON`; without it every
  candidate runs in the generator process, where a crashing candidate takes the
  generator down. Full-pipeline compiles take up to 25 s, so whole-pipeline
  batches often time out within a 30 s budget.

### 1.1 Latest results by platform

Speedup vs handwritten, full 17-app corpus, 25 s budget, generator interface
facts off. All four columns are `dg/pgas` at `c9e494f6e`, the median over two
independent tunings per app (`--tune-repeats 2`, `--repeats 4`).

| App                        | M5 Max CPU | M5 Max Metal | Ryzen 5950X CPU | RTX 3070 Ti CUDA |
| :------------------------- | ---------: | -----------: | --------------: | ---------------: |
| `bgu`                      |      1.20x |        1.85x |           1.30x |            0.99x |
| `bilateral_grid`           |      1.05x |        1.10x |           0.75x |            1.36x |
| `camera_pipe`              |      0.93x |        0.34x |           0.65x |              —\* |
| `compositing`              |      0.98x |        2.58x |           0.55x |            4.90x |
| `conv_layer`               |      0.97x |        6.11x |           1.21x |            0.75x |
| `cuda_mat_mul`             |          — |        1.04x |               — |            0.80x |
| `depthwise_separable_conv` |      0.96x |        8.89x |           0.98x |            0.27x |
| `harris`                   |      1.00x |        0.93x |           1.27x |            0.73x |
| `hist`                     |      1.11x |        1.88x |           1.22x |            1.19x |
| `iir_blur`                 |      1.63x |        7.22x |           1.10x |            1.54x |
| `interpolate`              |      0.96x |        1.57x |           1.02x |            0.47x |
| `lens_blur`                |      0.62x |        0.96x |           0.45x |            0.93x |
| `local_laplacian`          |      0.96x |        1.26x |           1.06x |            0.72x |
| `max_filter`               |      5.49x |        1.50x |           1.34x |            0.81x |
| `nl_means`                 |      1.25x |        0.85x |           1.03x |            0.84x |
| `simple_blur`              |      1.57x |            — |           1.19x |                — |
| `stencil_chain`            |      1.07x |        0.96x |           1.04x |            0.43x |
| `unsharp`                  |      0.97x |        0.99x |           0.98x |            0.87x |
| **GeoMean**                | **1.160x** |   **1.601x** |      **0.968x** |       **0.873x** |

\*On RTX 3070 Ti CUDA with `interface_facts=off`, handwritten `camera_pipe`
fails at runtime (`CUDA_ERROR_INVALID_VALUE` in `cuLaunchKernel`), while PGAS
completes cleanly in `0.722 ms` (**17/17** PGAS completion vs 16/17 manual).

On M5 Max CPU, `lens_blur` was bimodal across the two tunings (`0.26x` vs
`0.99x`; per-tuning CPU GeoMeans `1.101x` and `1.193x`, with all 16 other apps
`>= 0.93x`). On M5 Max Metal, `nl_means` was bimodal (`0.69x` vs `1.01x`;
per-tuning Metal GeoMeans `1.571x` and `1.626x`). The handwritten `max_filter`
CPU schedule is slow on the M5 Max (`73.3 ms` vs `13.4 ms` for PGAS; GeoMean
without it `1.053x`), and the handwritten GPU schedules are tuned for CUDA, so
the Metal GeoMean is not comparable with CUDA's. Run-to-run tuning moves
per-app Ryzen results by up to 1.6x (`conv_layer`, `harris`). Roofline targets
per app (`min(2x handwritten, 85% of the DRAM roofline)`) come from
`scripts/ceilings.py`; `simple_blur` and `unsharp` handwritten schedules
already run at the DRAM roofline.

### 1.2 Largest remaining gaps

- **Windows x86-64 / CUDA**:
  - `nl_means` CPU (`0.16x–0.26x` in the table) is closed: the L2 budget divided
    each core's L2 by 1.25 for SMT sharing, so the fused `sum`/`sum_1`/`sum_2`
    cone did not fit a 64x8 output tile and `sum` (all 49 search offsets) went
    to DRAM. With `grammar.l2_smt_sharer_factor = 1.0` PGAS fuses the cone per
    tile: 44.2 ms vs 45.2 ms handwritten on the Ryzen 5950X (5.8x faster). The
    same change sped up `conv_layer` 1.30x, `interpolate` 1.21x, and `hist`
    1.07x, cost `depthwise_separable_conv` 4%, and left the other CPU apps
    within noise (corpus GeoMean 1.142x). More compile budget alone (90 s) did
    not help.
  - `stencil_chain` (`0.43x`), `interpolate` (`0.37x–0.57x` across tunings), and
    `depthwise_separable_conv` (`0.20x–0.34x`) CUDA are not budget-limited: at
    90 s instead of 25 s they still run 2.4 vs 1.4 ms, 0.95 vs 0.54 ms, and 0.13
    vs 0.04 ms handwritten, so the grammar lacks their handwritten schedules:
    - `depthwise_separable_conv` tiles `{d, x, y}` channel-innermost (16x4x2
      threads, 1x2x2 per thread) and stages the depthwise result through `.in()`
      in shared and `.in().in()` in registers; the 2-D
      `BlockRegisterAccumulator` cannot express that, and raising register or
      accumulator-shape limits only reaches 0.120 ms.
    - `stencil_chain` handwritten double-stages every one of its 31 edges (60x12
      blocks, 2x2 per thread, `.in()` shared plus `.in().in()` registers). Phase
      2 generates that shape (isolated subgraph 0 runs in 0.80 ms), but only 14
      of 31 edges get register staging in the winner, and subgraph 1 is never
      screened within budget; preferring the measured subgraph's archetype on
      subgraph 1's Roofline tie gained only 3%.
  - Grafted seeds no longer replace an unmeasured rank-0 schedule with a slower
    measured one: when a subgraph's rank-0 candidate times out in isolated
    screening and another wins, the seeds also time the graft with rank 0
    restored. Forcing `stencil_chain` CUDA's top two subgraph-1 candidates to
    time out (`HL_PROFILE_GUIDED_DEBUG_TIMEOUT`) gave 10.6 ms before and 2.4 ms
    after.
- **Deep multi-octave pyramids** (`lens_blur`, `local_laplacian`,
  `interpolate`): 5–28 s compiles leave few measurements per 30 s, and
  `lens_blur` searches are bimodal (2.05 vs 3.99 ms on identical runs), and
  `interpolate` CPU lands at 10.3, 11.2, or 12.7 ms from the same plugin. The
  handwritten `lens_blur` computes its whole pyramid per `(z, c)` slice.
- **Fused CPU stencil pipelines** (`camera_pipe`, `harris` on M5): the
  handwritten schedules keep everything in short L1-resident scanline strips;
  PGAS materializes more intermediates.
- **Contractions** (`conv_layer` CPU on M5, `depthwise_separable_conv` GPU):
  need channel-first register tiles and `.in()` register staging that the
  grammar reaches only sometimes.
- **Metal `camera_pipe` / `local_laplacian`**: one-kernel handwritten schedules
  vs several PGAS kernels.
- **Search quality**: the online surrogate is data-starved (0–4 observations per
  CEGAR round; the GP never activates), and some tactics edit placement fields
  directly instead of through the `synthesis/Rewrites` primitives. See Section
  2\.

Next tactical extensions: propagate estimated scalar parameter bounds into
unbounded `repeat_edge` wrappers so `lens_blur` octaves 1–2 can join the
`(z, c)` slice-hoisted pyramid group; a multi-sink strip-height sweep (`tile_y`
16..48) for `camera_pipe` / `harris` CPU; and 2×2 / 2×4 `MemoryType::Tile`
accumulator blocking for large GEMM and `conv_layer`.

______________________________________________________________________

## 2. Known issues & search-changing backlog

Grouped by theme; each item changes candidates or schedules unless marked [BP].
Fix correctness bugs first, then make cost inputs consistent before unifying
formulas.

**Correctness bugs**

- Clone-cone splitting checks but never reserves `GPUShared`/L2 capacity.
- `SelfWrapRoot` reuses `reg_unroll_x/y` for its scatter dim and x tile (hash
  collisions).
- Some stage checks index stage specs by position, not `stage_index`.
- `inline_cheaper_to_recompute` runs inside the legalization pass and undoes
  deliberate `ComputeRoot` proposals.
- Legalize passes schedules that fail to lower (2 round-trip cases, both Metal):
  a `SelfWrapRoot` candidate whose lowering reports a `gpu_lanes` loop of extent
  64 (Metal allows at most 32; `row_histogram`), and a `Tile` store that is not
  a recognized matrix multiply (`gemm_f32`).

**Cost model unification**

- Five Roofline/compute-rate formulas (Fusion, RecomputeOrStore, Pruner,
  SurrogateModel, FusionGroups) and inconsistent fallback capacities and launch
  costs should all read `CostModelParams` / `MemoryHierarchy`. Measured DRAM
  bandwidth stays out of the threshold-based rules until they are retired (it
  regressed `local_laplacian`).
- The Pruner charges an inlined Func's loads but not a realized Func's
  L1-resident reads, and `RecomputeOrStore` still costs recompute in ALU ops
  only. One work unit (ALU ops plus loads at the stencil rate) for every Func
  was tried and regressed `stencil_chain` 1.8x.

**Footprint simulators**: Placement (`init_root_tile_box`,
`compute_gpu_per_thread_consumer_box`) and Pruner
(`compute_subgraph_footprints`) still simulate loop boxes alongside
`schedule/Simulation`; `root_host_indices` (tactics) and `group_sinks`
(`search/FusionGroups`) treat inlined and extern Funcs differently; Pruner rules
match loop names (`"xo"`, `"tile"`, `'x'`) instead of `origin_dim`. Shadow-run
and log mismatches before switching.

**Emitter / lowering single path**: `apply_to_pipeline` and
`emit_schedule_source` (with its own simulated loop nest) are two
implementations of the same lowering. They agree on all 197 round-trip cases,
but every new directive needs both. Plan: record the Halide calls that lowering
makes and print them, deleting ~1.1K lines of emitter simulation.

**Search & surrogate**: the surrogate sees 0–4 observations per CEGAR round and
the GP never scores (feed per-group metrics or drop the GP); a memoized GPU
group hit adds launch cost that a miss does not; Phase 2 and Phase 4 pick vector
lanes from different output types.

**Roofline ties**: the Pruner breaks roofline ties by `structural_hash`, which
mixes Func names, so uniquified names (`f$1`) make the tie order depend on what
else the process created. Equal-roofline candidates can differ several-fold in
measured time: breaking ties by generation order instead regressed
`depthwise_separable_conv` CPU 3.3x (reproduced across runs). A name-free tie
order needs a cost signal that separates those candidates first (e.g. recompute
of overlapping stencil windows at finer `compute_at` levels).

**Runner**: the `exec_hook` path compiles a different program (no RoundUp
promotion or specialization stripping, target from the environment); in-process
and worker input-bounds retries differ; on macOS the `memory_limit` footprint
check runs inside timed loops. \[BP\]: profiler cleanup race, redundant
isolation work, a unit test for the in-process `budget_skipped` path (the
remote-hook path has one), Linux CI for the process code and Windows CI for the
`profile_guided` tests, and alternating which PGAS variant `eval_apps.py` tunes
first.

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
  `output` calls `Y(x, y)` once) and is inlined, and its RGB→luma scanline
  `SplitCone` was motivated by `hist`. `gray` → 3-tap `Ix`/`Iy` (`harris`) stays
  materialized.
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
