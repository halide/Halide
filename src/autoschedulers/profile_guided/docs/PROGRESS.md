# Profile-Guided Autoscheduler (PGAS) — Progress, Status & Backlog

This document records where `Halide::ProfileGuided`
(`src/autoschedulers/profile_guided/`) stands, what changed and why, and what is
next. [`DESIGN.md`](DESIGN.md) describes the architecture.

- [1. Current status](#1-current-status)
- [2. Code cleanup (2026-12)](#2-code-cleanup-2026-12)
- [3. Known issues & search-changing backlog](#3-known-issues--search-changing-backlog)
- [4. App-specific tuning notes](#4-app-specific-tuning-notes)
- [5. Changelog](#5-changelog)

All sweeps use `scripts/eval_apps.py`: every scheduler's binary for an app is
built first, then launched one at a time in balanced ABBA order (`--repeats 4`
unless noted), and each cell is the median time or the median of per-round
paired speedups. "vs Manual" is handwritten time / PGAS time (higher is better).

______________________________________________________________________

## 1. Current status

- **Search**: Group-and-Measure (DESIGN.md Decision 12) is the only search.
  `run_search` (`search/Search.cpp`) runs Phase 2 candidate enumeration and
  pruning, then the four stage functions in `search/Search.h`
  (`screen_subgraph_groups` → `merge_tactical_groups` → `run_bottleneck_cegar` →
  `guard_and_confirm`). The old tournament engine and its `engine` /
  `search.engine` switches are gone.
- **Reliability**: PGAS completed all 34 CPU + CUDA app configurations in the v2
  sweeps, where `Adams2019` completed 15/17 CPU, `Anderson2021` 13/17 GPU, and
  `Li2018` 15/17 CPU and 16/17 GPU; it completes 17/17 CPU and 17/17 Metal on
  the Apple M5 Max.
- **Architecture**: The four layers of DESIGN.md Decision 13 are consolidated
  into 10 orthogonal verb-noun tactics (`tactics/`) registered in a single
  trigger-driven `TacticRegistry::default_registry()`, composing Level-A
  primitives (`synthesis/Rewrites`) and expanded by analytical `BeamSearch`; see
  [`DESIGN.md`](DESIGN.md) and [`HOW_IT_WORKS.md`](HOW_IT_WORKS.md).
- **Tests** (CTest label `profile_guided`): `test_units` (105 tests across
  per-module files in `units/`), `test_units_host_perf`, `test_fuzz`,
  `test_end_to_end`, `test_gpu`, `test_golden` (analysis, candidates, ranking,
  seeding and tactic snapshots for 14 fixtures on 5 fixed targets = 70
  snapshots), `test_schedule_roundtrip` (205 emitted `.schedule.h` headers, 0
  known-failing), `demo_rungen`, `roundtrip_rungen`, and the Python `test_py`.
- **Code cleanup** (Section 2): golden snapshots and all emitted headers are
  byte-identical, and A/B sweeps against the pre-cleanup plugin show performance
  parity on the M5 Max CPU and Metal (Section 2.8) and the Ryzen 5950X CPU
  (Section 5.18).
- **Windows** (Section 5.18): all `profile_guided` tests build and pass with
  MSVC. Out-of-process workers need `WITH_SERIALIZATION=ON`; without it every
  candidate runs in the generator process, where a crashing candidate takes the
  generator down. Full-pipeline compiles take up to 25 s, so whole-pipeline
  batches often time out within a 30 s budget.

### 1.1 Latest results by platform

Speedup vs handwritten, full 17-app corpus, 25–30 s budget, generator interface
facts off. Each column is the most recent full sweep on that platform; the
columns are from different code revisions (named in the header) and different
machines, so compare within a column. Every cell is the median of per-round
paired speedups (`--repeats 4`, balanced ABBA order).

| App                        | M5 Max CPU (§5.37) | M5 Max Metal (§5.35) | Ryzen 5950X CPU (§5.39) | RTX 3070 Ti CUDA (§5.39) |
| :------------------------- | -----------------: | -------------------: | ----------------------: | -----------------------: |
| `bgu`                      |              1.32x |                1.84x |                   1.27x |                    1.01x |
| `bilateral_grid`           |              1.05x |                1.12x |                   0.77x |                    1.37x |
| `camera_pipe`              |              0.91x |                0.35x |                   0.65x |                     —\*  |
| `compositing`              |              0.94x |                2.73x |                   0.94x |                    5.02x |
| `conv_layer`               |              0.99x |                6.03x |                   1.37x |                    0.75x |
| `cuda_mat_mul`             |                  — |                1.03x |                       — |                    0.83x |
| `depthwise_separable_conv` |              0.94x |                9.25x |                   1.06x |                    0.52x |
| `harris`                   |              0.95x |                0.93x |                   1.78x |                    0.76x |
| `hist`                     |              1.16x |                1.99x |                   1.22x |                    1.04x |
| `iir_blur`                 |              1.56x |                7.04x |                   1.07x |                    1.60x |
| `interpolate`              |              0.96x |                1.58x |                   1.00x |                    0.37x |
| `lens_blur`                |              0.97x |                0.97x |                   0.45x |                    0.87x |
| `local_laplacian`          |              0.94x |                1.29x |                   1.13x |                    0.71x |
| `max_filter`               |              5.25x |                1.49x |                   1.41x |                    0.80x |
| `nl_means`                 |              1.27x |                0.94x |                   0.16x |                    0.84x |
| `simple_blur`              |              1.49x |                    — |                   1.18x |                        — |
| `stencil_chain`            |              1.06x |                1.00x |                   0.98x |                    0.53x |
| `unsharp`                  |              1.05x |                1.09x |                   0.99x |                    0.83x |
| **GeoMean**                |         **1.186x** |           **1.636x** |              **0.926x** |               **0.902x** |

\*On RTX 3070 Ti CUDA with `interface_facts=off`, handwritten `camera_pipe`
fails at runtime (`CUDA_ERROR_INVALID_VALUE` in `cuLaunchKernel`), while PGAS
completes cleanly in `0.706 ms` (**17/17** PGAS completion vs 16/17 manual).

After Wave 16 (§5.39), PGAS reaches new Windows highs on both targets:
**17/17** Ryzen 9 5950X CPU apps at **0.926x** GeoMean vs handwritten (up from
**0.849x** in §5.38 and **0.825x** in §5.18; **10/17 wins**, **13/17 `>= 0.94x`**,
**1.035x** across the 16 non-`nl_means` apps) and **17/17** RTX 3070 Ti CUDA
apps at **0.902x** GeoMean across the 16 working-manual apps (up from **0.882x**
in §5.38 and **0.850x** in §5.11). At `57d0c93de` on the same Ryzen, PGAS was
2.05x faster than `Mullapudi2016` (15/17 wins), 9.2x faster than `Li2018`
(15/15) and 1.15x faster than `Adams2019` (8/15). Run-to-run tuning moves
per-app Ryzen results by up to 1.6x (`conv_layer`, `harris`).

The handwritten `max_filter` CPU schedule is slow on the M5 Max (74.8 ms vs 9.8
ms for PGAS; GeoMean without it 0.869x), and the handwritten GPU schedules are
tuned for CUDA, so the Metal GeoMean is not comparable with CUDA's.

The most recent measurement is a 10-app subset on the M5 Max after the Approach
4 work (Section 5.16; 20 s budget, 4 rounds):

| App               | CPU Manual (ms) | CPU PGAS (ms) | CPU vs Manual | Metal Manual (ms) | Metal PGAS (ms) | Metal vs Manual |
| :---------------- | --------------: | ------------: | ------------: | ----------------: | --------------: | --------------: |
| `bgu`             |           5.327 |         4.338 |     **1.23x** |                 — |               — |               — |
| `bilateral_grid`  |           1.539 |         1.529 |     **1.01x** |             0.326 |           0.322 |       **1.02x** |
| `camera_pipe`     |           0.739 |         1.385 |         0.53x |             0.386 |           0.596 |           0.65x |
| `conv_layer`      |           9.213 |        10.060 |         0.91x |             9.914 |           1.833 |       **5.42x** |
| `cuda_mat_mul`    |               — |             — |             — |              FAIL |           0.425 |               — |
| `harris`          |           0.464 |         0.653 |         0.71x |             0.284 |           0.323 |           0.96x |
| `hist`            |           0.553 |         0.443 |     **1.26x** |             0.926 |           0.514 |       **1.78x** |
| `iir_blur`        |           2.252 |         1.722 |     **1.31x** |            15.682 |           2.234 |       **7.02x** |
| `lens_blur`       |           1.185 |         4.225 |         0.28x |                 — |               — |               — |
| `local_laplacian` |           4.219 |         6.160 |         0.68x |             1.305 |           2.185 |           0.60x |
| `unsharp`         |               — |             — |             — |             0.376 |           0.354 |       **1.06x** |
| **GeoMean**       |                 |               |    **0.799x** |                   |                 |      **1.512x** |

Roofline targets per app (`min(2x handwritten, 85% of the DRAM roofline)`,
`scripts/ceilings.py`) are in Section 5.12; `simple_blur` and `unsharp`
handwritten schedules already run at the DRAM roofline.

#### Latest Windows Ryzen 5950X CPU & RTX 3070 Ti CUDA progression (§5.21–§5.24)

On the Windows Ryzen 9 5950X + RTX 3070 Ti workstation (25 s budget, `--repeats 4`,
interface facts off), fixing x86/CUDA traps (`c956912a8`), adding Tactics Phases
2–3 (`90cf7140e`, `028fa2024`), and landing the x86-64 compile/chunked-chain/Roofline
package (`bd1a2546a`) produced large paired ABBA improvements on the lagging apps:

| App                        | Target   | Before (`888722eed` / base) | Latest PGAS | Manual (ms) | Latest vs Manual | Paired ABBA gain | Source |
| :------------------------- | :------- | --------------------------: | ----------: | ----------: | ---------------: | ---------------: | :----- |
| `stencil_chain`            | x86 CPU  |                   46.833 ms |    6.893 ms |    6.809 ms |        **0.99x** |        **6.78x** | §5.24  |
| `iir_blur`                 | x86 CPU  |                   34.921 ms |   14.693 ms |   15.378 ms |        **1.05x** |        **2.43x** | §5.22  |
| `interpolate`              | x86 CPU  |                   21.756 ms |   12.687 ms |   10.573 ms |            0.83x |        **1.70x** | §5.22  |
| `compositing`              | x86 CPU  |                    3.412 ms |    0.301 ms |    0.282 ms |        **0.94x** |       **11.34x** | §5.21/24 |
| `camera_pipe`              | x86 CPU  |                   11.316 ms |    1.985 ms |    0.884 ms |            0.45x |        **5.70x** | §5.21/24 |
| `lens_blur`                | x86 CPU  |                   34.214 ms |   16.756 ms |    7.037 ms |            0.42x |        **2.04x** | §5.21/24 |
| `local_laplacian`          | x86 CPU  |                   31.800 ms |   30.899 ms |   24.461 ms |            0.79x |            1.03x | §5.24  |
| `max_filter`               | RTX CUDA |                    8.338 ms |    7.033 ms |    6.772 ms |        **0.96x** |        **1.19x** | §5.22  |
| `depthwise_separable_conv` | RTX CUDA |                    0.155 ms |    0.142 ms |    0.058 ms |            0.41x |        **1.09x** | §5.22  |

In the full 17-app baseline sweep immediately after `c956912a8` (before Phases
2–3 and `bd1a2546a`), Ryzen CPU rose from **0.561x** (5/17 wins, `888722eed`) to
**0.788x** (7/17 wins, 17/17 completion), and RTX 3070 Ti CUDA completed 16/17
(vs 14/17 on `888722eed`, resolving `interpolate`, `lens_blur`, and
`stencil_chain` runtime failures). In the full 17-app post-Wave 15 (`d568db407`,
§5.38) and Wave 16 (§5.39) sweeps, Ryzen CPU advanced **`0.849x → 0.926x`**
(**10/17 wins**, **13/17 `>= 0.94x`**, **1.035x** across the 16 non-`nl_means`
apps) and RTX 3070 Ti CUDA advanced **`0.882x → 0.902x`** (**17/17** PGAS
completion vs 16/17 manual, with `compositing` `5.02x`, `bilateral_grid`
`1.37x`, `harris` `0.76x`, `nl_means` `0.84x`).

### 1.2 Largest remaining gaps

- **Windows x86-64 / CUDA remaining targets after Wave 16 (§5.39)** (Wave 16
  closed `compositing` CPU `0.28x → 0.94x`, `unsharp` CPU `0.85x → 0.99x`,
  `local_laplacian` CPU `0.92x → 1.13x`, `harris` CUDA `0.54x → 0.76x`,
  `nl_means` CUDA `0.72x → 0.84x`, `bilateral_grid` CUDA `1.25x → 1.37x`, and
  `compositing` CUDA `4.22x → 5.02x`):
  - `nl_means` CPU (`0.16x–0.26x` across runs): single-row L2 fusion now pulls
    `sum` off DRAM (`740.6 MB → 13.4 KB`), but `CoupledRVarCone` fusing
    `sum`/`sum_1`/`sum_2` inside `non_local_means_sum.r92_x` still ranks past
    the first 4 candidates that finish compiling in 30 s.
  - `stencil_chain` (`0.53x–0.76x`) & `interpolate` (`0.37x–0.57x`) CUDA:
    slow `ptxas` compiles (~17 s whole-DAG) make 30 s CUDA sweeps sensitive to
    which grafted seeds finish first (`1.82 ms` / `0.76x` when the fused graft
    finishes in time vs `2.63 ms` / `0.53x` on `budget_fallback`).
  - `depthwise_separable_conv` CUDA (`0.52x`, `0.140 vs 0.073 ms`): needs
    coarsened `BlockRegisterAccumulator` (`coarsen_x = 2/4`) on
    `pointwise_convolved`.
- **Deep multi-octave pyramids** (`lens_blur`, `local_laplacian`,
  `interpolate`): 5–28 s compiles leave few measurements per 30 s, and
  `lens_blur` searches are bimodal (2.05 vs 3.99 ms on identical runs). On the
  Ryzen, `lens_blur` (`0.45x`) and `bgu` (`1.27x`) still spend ~70 s
  cold-tuning. The handwritten `lens_blur` computes its whole pyramid per
  `(z, c)` slice.
- **Fused CPU stencil pipelines** (`camera_pipe`, `harris` on M5): the
  handwritten schedules keep everything in short L1-resident scanline strips;
  PGAS materializes more intermediates.
- **Contractions** (`conv_layer` CPU on M5, `depthwise_separable_conv` GPU):
  need channel-first register tiles and `.in()` register staging that the
  grammar reaches only sometimes.
- **Metal `camera_pipe` / `local_laplacian`**: one-kernel handwritten schedules
  vs several PGAS kernels.
- **Search quality**: the online surrogate is data-starved (0–4 observations per
  CEGAR round; the GP never activates), and Phase 4 placement moves bypass the
  Level-A primitives. See Section 3.

Next tactical extensions (from the Approach 4 work): propagate estimated scalar
parameter bounds into unbounded `repeat_edge` wrappers so `lens_blur` octaves
1–2 can join the `(z, c)` slice-hoisted pyramid group; a multi-sink strip-height
sweep (`tile_y` 16..48) for `camera_pipe` / `harris` CPU; and 2×2 / 2×4
`MemoryType::Tile` accumulator blocking for large GEMM and `conv_layer`.

______________________________________________________________________

## 2. Code cleanup (2026-12)

A behavior-preserving cleanup aimed at readability and maintainability. The
Approach 4 refactor (Section 5.15) had added new layers next to the old code
paths, leaving many facts with 2–5 sources of truth, 29 functions over 180 lines
(the longest, `analyze_program_graph`, at 867), and docs that overstated how far
consolidation had gone. Changes were classified as **[BP]**
(behavior-preserving: golden snapshots must stay byte-identical) or **[SC]**
(search-changing: one per PR with a reviewed golden diff and an ABBA benchmark
gate). This pass landed only [BP] changes plus a few robustness fixes; [SC]
items are in Section 3.

### 2.1 Safety net (landed first)

- **`profile_guided_test_golden`** (label `golden`): snapshots the timer-free
  phases for 13 named fixtures on 5 fixed targets (ARM SME2, Metal, x86 AVX2,
  x86 Sapphire Rapids, CUDA sm_80) with checked-in hardware profiles: the full
  `FuncGraphInfo` analysis, baseline and analytical seed, Phase 2
  enumerated/pruned/ranked candidates, the cross-target Roofline winner, default
  and CEGAR tactic proposals, and a `HardwareModel` dump per target. Each
  fixture runs in its own child process so Halide's global `unique_name`
  counters cannot make names order-dependent. `PGAS_UPDATE_GOLDEN=1` rewrites
  snapshots, `PGAS_GOLDEN_FILTER` restricts the run. It also checks invariants:
  `default_config.json == TuningConfig{}.to_json()`,
  `structural_hash`-preserving JSON round trips on fuzzed trees, and worker
  request/result round trips.
- **`profile_guided_test_schedule_roundtrip`**: emits one `.schedule.h` per
  emitter feature (virtual nodes, rfactor, atomics, Tile/GPUShared memory, SME
  streaming, VNNI, GPU lanes, fold/hoist/async/prefetch/guards) and checks that
  it lowers to the same conceptual Stmt as `apply_to_pipeline`. Current emitter
  mismatches are reported as KNOWN-FAILING.
- **Plugin A/B benchmarking**:
  `eval_apps.py --schedulers pgas@before=<plugin>,pgas@after=<plugin>` tunes and
  times two plugin builds in the same ABBA rounds; the `ScheduleCache` key
  includes the plugin binary's SHA-256 so the two never replay each other's
  schedules.
- The top-level Makefile's PGAS test source list (missing 7 files) was fixed.

### 2.2 Robustness fixes

Worker: clear `load_error` when `LOAD` hits the pipeline cache (every later
`EVAL` failed), report `Halide::Error` messages from `LOAD`/`EVAL`, and log why
a batch falls back to in-process evaluation. `WorkerPool`: build the child
environment before `fork` (no `setenv` after `fork` in a multithreaded host),
fix fd/handle leaks on spawn failure, check Job Object assignment. Guard the CPU
intermediate-allocation probe against errors; `EquivalenceResult` defaults to
not-equivalent; specialization bounds parse as int64; exec-hook result parsing
matches keys only. Late-search evaluations (CEGAR re-profile, Refine seed
timing, runner-up verification) now stay within the remaining budget; these only
differ from before when the budget is nearly exhausted.

### 2.3 What was removed

- Retired-engine remnants: `CostEvaluator` and its analytical/surrogate
  subclasses, `AnalyticalSeedStage`, `TacticalGroupBeamStage`, the
  `SearchEngine` enum, the `engine` / `search_engine` params, `search.engine`,
  the `"legacy"` alias, and the `dag` / `*_dag_nodes` config aliases.
- Test-only or unused code: `plan_asha_rungs` / `ASHABudgetPlan`,
  `generate_group_structural_candidates`, TensorTiler
  `stage_contraction_operands_in_shared`, several ProgramAlgebra helpers and
  test-only `StageAlgebra` outputs, `BoundsOracle`, `HardwareModel::to_json`,
  `ScheduleTree::serialize_text`/`deserialize_text`, write-only fields, 7 unread
  worker request options, ~30 unused parameters.

### 2.4 What was simplified

- **Shared helpers instead of copies**: `ScheduleNames.h` (one enum⇄string table
  per schedule enum, replacing 4–5 copies), `SaturatingMath.h`,
  `AlgebraUtils.{h,cpp}` (Expr helpers shared by Analyzer and ProgramAlgebra),
  `ScheduleState` stage/footprint helpers, `ScheduleIRUtils.{h,cpp}` (dim-name
  matching, compute-at/hoist resolution shared by lowering, virtual nodes and
  emission), `LoopBuilders.h` (split/bind idioms), `apply_stage_schedules`
  (canonical tiling + RDom decomposition, always paired),
  `HardwareCapabilities::from_target` / `gpu_lanes_supported` (no full
  `HardwareModel` built just for target flags), `JsonWriter`, `WorkerRequest`
  (one encoder/parser for plugin and worker), `ProcessUtil` (kill-on-close job,
  terminate-and-reap), and a member-pointer table driving profiler metric
  roll-up and serialization.
- **Long functions split along their existing steps**, emission order preserved:
  `analyze_program_graph` 869 → 66 lines, `apply_placement_and_storage` 790 →
  30, `apply_gpu_update_stage` 734 → ~85, `place_producer_on_gpu_lattice` 571 →
  ~95, `solve_fusion_cuts` ~460 → ~40 (one function per cut rule),
  `analyze_stage_definition` ~416 → ~30, the subgraph screening stage 385 → 24,
  `GroupEval.cpp` 788 → 252, `ProfileGuided::operator()` ~200 → ~100, and the
  CPU/GPU subgraph enumerators into named candidate families.
- **Types instead of strings**: `CutReason` and `RejectKind` enums;
  `CandidateRunResult::budget_skipped` instead of matching "Batch budget
  expired".
- **Search structure**: `SearchStage` classes became four functions over a
  read-only `SearchInputs` and a mutable `SearchState`; measurement helpers
  (`measure_and_record`, `is_valid_wall`, `ranked_successes`, `profile_best`)
  and named `BudgetSlice` constants replace repeated code and literals.
- **Config**: one field list per `TuningConfig` section drives parsing,
  validation, and `to_json`; unknown keys are logged.
- **Magic numbers** became named `constexpr`s (values unchanged); "Law / Rule /
  Invariant / Extension / Module N" comment labels became descriptive names;
  benchmark narration moved out of code comments into Section 4.
- **Logging only**: `report_out` now records per CEGAR round how many
  observations the surrogate had and how many predictions the GP scored.

### 2.5 Files renamed or split

| Before                         | After                                                                                                                                                                                                              |
| :----------------------------- | :----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `TournamentSearch.{h,cpp}`     | `SearchDriver.{h,cpp}` (`run_search`), `SearchHelpers.h`                                                                                                                                                           |
| `TraceAnalyzer.{h,cpp}`        | `PipelineIO.{h,cpp}` (serialization, cloning, inputs, isolation) + `ProxyTrace.{h,cpp}`                                                                                                                            |
| `ScheduleGraph.{h,cpp}`        | `VirtualNodes.{h,cpp}`                                                                                                                                                                                             |
| `SandboxedRunner.cpp`          | `CandidateRunner.cpp` (worker side) + `EvaluationDispatch.cpp` (plugin side); `SandboxedRunner.h` kept as the shared header                                                                                        |
| `Pruner.cpp`                   | `Pruner.cpp` + `PrunerFootprint.cpp`, `PrunerCapacityRules.cpp`, `TlbRepair.cpp`, `PrunerRoofline.cpp`, `CandidateRanking.cpp`, `PrunerInternal.h`                                                                 |
| `GroupEval.{h,cpp}`            | `GroupEval` + `HardwareCalibration.{h,cpp}` + `GroupExperiments.{h,cpp}`                                                                                                                                           |
| `Helpers.{h,cpp}`              | `FuncQueries.{h,cpp}` (Func/graph queries, stage dims, `resolve_subgraph`, producer boxes), `CandidateConfig.h`, and the owning modules (`ScheduleState`, `Candidates`, `HardwareModel`, `ScheduleTree`, `Tiling`) |
| `test_units.cpp`               | `test/autoschedulers/profile_guided/units/`: one `<module>_test.cpp` per module, `main.cpp` (name-substring filters, `--host-perf`), `pgas_test_util.h`                                                            |
| `SearchPipeline` stage classes | `screen_subgraph_groups`, `merge_tactical_groups`, `run_bottleneck_cegar`, `guard_and_confirm`                                                                                                                     |

The worker no longer compiles `WorkerPool`, `RemoteHook`, `Sha256Hasher`, or the
plugin-side dispatch. CMake builds the PGAS sources once into two object
libraries, `pgas_worker_core` (the worker's subset) and `pgas_core` (the rest),
which the plugin, worker and tests link; the Makefiles derive their file lists
with `$(wildcard)`, and the top-level Makefile builds the plugin.

### 2.6 Format changes

- **ScheduleTree JSON v3**: one `visit_fields` list per struct drives the
  writer, the reader, and `structural_hash` (hash values unchanged). v3
  serializes `tile_extents` (dropped on reload before) and keeps param-guard
  values' full int64 range. v2 files still load; **v1 files are rejected** with
  an error instead of migrated.
- **TuningConfig**: four duplicated knobs merged into `grammar`
  (`l1d_budget_fraction`, `l2_budget_fraction`, `l2_smt_sharer_factor`,
  `register_accum_utilization_cap`); the old `pruner.*` keys are deprecated
  aliases (logged; the grammar key wins if both are set). This invalidates
  existing `cache_dir` entries once.
- **ScheduleCache key** includes the plugin binary hash (every plugin rebuild
  misses the cache).
- **Worker protocol**: shared request encoding; results carry `budget_skipped`;
  request doubles accept `inf`/`nan`.
- `experiment=work` output is semantically identical with different spacing and
  now escapes Func names. `HardwareProfile::to_json` and `DecisionLog::to_json`
  are byte-identical.

### 2.7 Validation and size

After every commit: build, `ctest -L golden` byte-identical, all 183 emitted
round-trip headers byte-identical with unchanged results (160 / 16 / 6), and
`test_units`; `ctest -L profile_guided` passed at each merge. The only golden
change is the reviewed removal of test-only `StageAlgebra` fields from the
analysis dump. Additional scratch harnesses compared tactic move fingerprints
(~159K lines over 17 fixtures × 5 targets), worker request encoding, profiler
roll-up text, isolated sub-pipelines (90 sub-pipelines), cache-key text,
`HardwareProfile::to_json` for 32 targets, and `report_out` structure across
repeated runs. Windows and Linux process code (`ProcessUtil`, `WorkerPool`
spawn/kill, `RemoteHook`, Linux driver `dlopen`) was not compiled or run.

Source size is roughly flat (50,945 → 51,347 lines of `.cpp`/`.h`): about 2K
lines of dead and duplicated code were removed, and the splits added function
signatures and doc comments. The gain is in structure, not line count.

### 2.8 Performance parity

`eval_apps.py --schedulers pgas@base=<dg/pgas plugin>,pgas@cleanup=<cleanup plugin>`
on the Apple M5 Max, all 17 apps per target, 30 s budget, `--repeats 4`,
interface facts off, `--quiet-max-busy 10`, two full sweeps per target. Ratio =
paired cleanup / base time (> 1: cleanup slower):

| Target | Sweep 1 GeoMean | Sweep 2 GeoMean | Both sweeps | Completed (base / cleanup) |
| :----- | --------------: | --------------: | ----------: | -------------------------: |
| CPU    |           1.013 |           0.989 |   **1.001** | 17/17 / 17/17, both sweeps |
| Metal  |           1.025 |           1.005 |   **1.015** | 17/17 / 17/17, both sweeps |

Per-app differences are search noise: re-tuning the same plugin moves per-app
times by up to 7–20% (CPU) and 34–46% (Metal). Of the apps more than 3% slower
in one sweep, re-tuning with 8 rounds brought `compositing`, `stencil_chain` and
Metal `unsharp` back within noise, and two effects traced to non-code causes:

- `eval_apps.py` tunes PGAS variants back to back in a fixed order, and the
  second runs on a hot chip. On CPU `stencil_chain` it measured the same
  candidates ~3.5% slower in-search, and the bias flipped when the order was
  swapped.
- Metal `bilateral_grid`: the in-search timer prefers a 32-wide `gpu_lanes` tile
  family that standalone RunGen runs 10–35% slower than the 16×8 family.

CPU `hist` leans ~4% slower over 12 tunings (not significant, p ≈ 0.14): its
Phase 4 more often stalls after two non-improving rounds, and no Phase 4 code
difference was found. A measurement record/replay harness would settle it.

______________________________________________________________________

## 3. Known issues & search-changing backlog

Grouped by theme; each item changes candidates or schedules unless marked [BP].
Fix correctness bugs first, then make cost inputs consistent before unifying
formulas.

**Correctness bugs**

- Clone-cone splitting checks but never reserves `GPUShared`/L2 capacity.
- `SelfWrapRoot` reuses `reg_unroll_x/y` for its scatter dim and x tile (hash
  collisions).
- Some stage checks index stage specs by position, not `stage_index`.
- `inline_cheaper_to_recompute` runs inside the legality pass and undoes
  deliberate `ComputeRoot` proposals.

**Cost model unification**

- Several passes build a default `TuningConfig`, `PrunerTuningConfig`, or
  `HardwareProfile` instead of the user's (Legality, ScheduleExplainer,
  CandidateRunner, Fusion), so custom knobs are ignored there.
- Five Roofline/compute-rate formulas (Fusion, RecomputeOrStore, Pruner,
  SurrogateModel, GroupEval) and inconsistent fallback capacities and launch
  costs should all read `CostModelParams` / `MemoryHierarchy`. The measured DRAM
  bandwidth stays out of the legacy thresholds until they are retired (it
  regressed `local_laplacian`; Section 5.12).
- The Pruner charges an inlined Func's loads but not a realized Func's
  L1-resident reads, and `RecomputeOrStore` still costs recompute in ALU ops
  only (Section 5.18). One work unit (ALU ops plus loads at the stencil rate)
  for every Func was tried and regressed `stencil_chain` 1.8x.

**Footprint simulators**: Placement (`init_root_tile_box`,
`compute_gpu_per_thread_consumer_box`) and Pruner
(`compute_subgraph_footprints`) still simulate loop boxes alongside
`ScheduleState`; root-host and group-sink resolvers disagree on edge cases;
Pruner rules match loop names (`"xo"`, `"tile"`, `'x'`) instead of `origin_dim`.
Shadow-run and log mismatches before switching.

**Emitter / lowering single path**: `apply_to_pipeline` and
`emit_schedule_source` (with its own simulated loop nest) are two
implementations that disagree on 16 round-trip cases (unqualified `VarOrRVar`,
WrapEdge `bound_extents`, SelfWrapRoot loop types and consumers, `__root` hoist,
Var-vs-RVar resolution). Plan: record the Halide calls that lowering makes and
print them, deleting ~1.1K lines of emitter simulation.

**Search & surrogate**: the surrogate sees 0–4 observations per CEGAR round and
the GP never scores (feed per-group metrics or drop the GP); a memoized GPU
group hit adds launch cost that a miss does not; Phase 2 and Phase 4 pick vector
lanes from different output types.

**Runner**: the `exec_hook` path compiles a different program (no RoundUp
promotion or specialization stripping, target from the environment); in-process
and worker input-bounds retries differ; on macOS the `memory_limit` footprint
check runs inside timed loops. \[BP\]: profiler cleanup race, redundant
isolation work, a unit test for the in-process `budget_skipped` path (the
remote-hook path has one), Linux CI for the process code and Windows CI for the
`profile_guided` tests, and alternating which PGAS variant `eval_apps.py` tunes
first (Section 2.8).

______________________________________________________________________

## 4. App-specific tuning notes

Benchmark and app references that used to live in code comments. The rules in
the code are general; these are the cases that motivated or validated them.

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
  first packs threads onto one CCD (Section 5.9). Hence the CPU default of a
  quarter of the physical cores.
- Timing grace exists so small isolated GPU batches never overrun by 8–10 s.
- Stripping specializations before measurement roughly halves `ptxas` time on
  GPU and matters on ≥ 10-node CPU pipelines.
- Worker prebinding takes ~0.05 s for the bounds query without device `ptxas`
  codegen.
- Isolated remapping avoids falling back to a 74-node whole-DAG compile.
- GPU timing uses a 0.5 s window because GPU clocks idle down during compile
  gaps: the same `bgu` schedule measured 0.62–3.79 ms with 0.1 s windows.

______________________________________________________________________

## 5. Changelog

Oldest first. Module and file names are those of the time; Section 2.5 maps
renamed files, and the naming cleanup in 5.14 maps older ones (`DAGAnalyzer` →
`Analyzer`, `FusionDP` → `Fusion`, `AnalyticalPruner` → `Pruner`,
`RuleGenerator` → `Candidates`, `Rule*` → unprefixed).

### 5.1 Core architecture and tooling

Milestones 1–6 built the six-phase pipeline: `HardwareProfile` host/CUDA probing
and JSON (standalone RFC 8259 `JsonParser`), `TuningConfig`
(`default_config.json`), `DAGAnalyzer` and `TraceAnalyzer` (stride-1 and
rational $p/q$ resampling discovery, single-pass proxy tracing), the sandboxed
worker (`SandboxedRunner`, Windows Job Objects / POSIX `rlimit`), in-process
`ProfilerScope` runner, `RemoteHook`, SHA-256 `ScheduleCache`, `.schedule.h`
emission, the algebraic spanning grammar and dominance lattice (`AllRoot`,
`OuterTileComputeAt`, `SlidingRing`, `InnerSubtileComputeAt`, `ComputeInline`)
with split factors from IR divisors and hardware boundaries, the online
`SurrogateModel` (`LinearNNLS`, `RooflineMax`, `PairwiseRank`, `Hybrid` with a
4D Matérn-5/2 GP), Phase 4 CEGAR (Symptoms A–C), direct delegation to
`can_be_inlined` / `can_parallelize_rvar` / `prove_associativity` /
`box_required`, 1D–5D DAG fuzzing, `partial`/`refine`/`retarget` modes via
`lift_from_pipeline` and lock masks, and canonical JSON `schedule_in` /
`schedule_out`.

### 5.2 Structural roadmap items 4.1–4.5

RVar producer slice fusion (`nl_means`, `lens_blur`); 2D core-grid tiles and
L1/L2 sliding-segment checkpointing with `.fold_storage` (`stencil_chain` 20.64
→ 9.16 ms); 2D/3D register-blocked contraction micro-tiles with `GPUShared`
operand staging (`harris` CPU 1.37x, `depthwise_separable_conv` 1.20x CPU /
1.12x GPU, `conv_layer` CPU 1.16x); work-reducing sparse-domain inlining
(removed `bgu`'s 1.51 GB `interpolated_matrix_x`: 3.50x GPU, 1.93x CPU) and
small-grid `GPUBlock` sizing; OpenCL/Metal/Vulkan/D3D12 profiles, `test_gpu`,
Python bindings tests and CI wiring.

### 5.3 Nine algebraic invariants and OS stack budgeting

Zero-growth hoisting (`camera_pipe` CPU 3.44x, `nl_means` GPU 2.90x), uniform
`.in()` staging and block-level `Register` accumulators, byte-capacity residency
with probed per-thread stack limits (`interpolate` GPU 3.59x, `bgu` GPU 2.81x),
`Var`/`RVar` commutation and I-cache-bounded unrolling (`lens_blur` 1.20x CPU /
1.29x GPU), guarded `.specialize()` (`compositing` 1.50x / 1.45x), `clone_in`
cone splitting, coprime stride padding, vectorized cooperative staging with
`GPULane`, and clamp-wrapper amortization (`nl_means` CPU 3.13x). Also: uniform
GPU `.never_partition_all()` (no duplicated barriers), exact input bounds in the
tracer (fixed `hist` RDom violations), and profiler dangling-instance cleanup
that removed all worker access violations.

### 5.4 Extensions 1–5

Operand reuse-matrix lane selection with `.in().in()` register load panels
(`depthwise_separable_conv` 2.65x CPU / 1.33x GPU); modular phase-period
unrolling and narrow-integer SIMD widening (`harris` CPU 1.18x, beating
handwritten); finite-difference sublinear brick staging (`bgu` GPU 17.48 → 0.71
ms); `cp.async` `GPUSharedAsync`, guarded CPU `.async()` / `.prefetch()`, and
CUDA `.gpu_max_registers()` sweeps (`lens_blur` GPU 1.44x); synthetic-boundary
isolated sub-pipelines with parallel wave compilation (`bgu` cold tune 69.3 →
55.9 s).

### 5.5 Five universal scheduling laws

Deleted `StageMotif` and all motif branching, folding 19 rules into the five
laws of DESIGN.md Decision 7: placement from edge geometry (`nl_means` CPU
2.14x), unified block-register tiling (`cuda_mat_mul` GPU 2.42x, `conv_layer`
GPU 2.16x), `mux`/`Select` RVar folding (`compositing` CPU 1.22x), 1-row L1
scanlines for zero-overlap producers (`camera_pipe` CPU 2.71x), and Phase 4
`FuseSiblings` / `AlignStorage` / Pareto crossover.

### 5.6 Super-handwritten capabilities 1–5 and `DecisionLog`

Soft-cut cloning and RVar-bound slices (`conv_layer` CPU 23.84 → 16.05 ms);
128-bit adaptive `GPUShared` staging and coarsened stores (`compositing` GPU
0.987 → 0.189 ms, CPU 2.322 → 0.316 ms); modulus specializations and
`ToggleNeverPartition`; coalesced row-histogram GPU atomics (`hist` GPU 2.38x)
and CPU `.prefetch()`; and `DecisionLog` (`report_out`, tiered
`HL_DEBUG_AUTOSCHEDULE`).

### 5.7 Five-module PGAS v2 and the v2 sweeps

Added `ScheduleGraph` (now `VirtualNodes`: `WrapEdge`, `SelfWrapRoot`,
`SplitCone`, `FactorReduction`), `FusionDP` (now the rule-based `Fusion`;
spatially pure scatter fusion and slice-pyramid cuts: `lens_blur` CPU 30.41 →
19.01 ms, `local_laplacian` CPU 78.10 → 57.22 ms), `TensorTiler` (multi-warp GPU
contractions: `conv_layer` GPU 4.148 → 1.060 ms, `cuda_mat_mul` 0.681 → 0.249
ms, `iir_blur` GPU 3.007 → 1.355 ms), `IsoSearch` (isomorphism grouping; its
ASHA budgeting was later removed), and `GuardSynthesizer`.

The v2 sweeps (Ryzen 9 5950X CPU, RTX 3070 Ti CUDA, single launches) ranked
several apps on under-sized harness inputs (Section 5.8), so they overstate some
results:

| GeoMean (v2)         | 9 invariants | 5 laws | 2x capabilities | v2 modules |
| :------------------- | -----------: | -----: | --------------: | ---------: |
| CPU vs handwritten   |       0.461x | 0.582x |          0.664x |     0.752x |
| CPU vs Mullapudi2016 |       1.258x | 1.587x |          1.762x |     1.991x |
| CPU vs Li2018        |       5.106x | 6.268x |          7.356x |     8.011x |
| CPU vs Adams2019     |       0.693x | 0.898x |          1.091x |     1.102x |
| GPU vs handwritten   |       0.282x | 0.384x |          0.484x |     0.580x |
| GPU vs Li2018        |       1.747x | 2.422x |          3.094x |     3.788x |
| GPU vs Anderson2021  |       0.895x | 1.008x |          1.388x |     1.779x |

PGAS completed 34/34 configurations; `Adams2019` timed out or failed on
`lens_blur` and `local_laplacian`, and `Anderson2021` on `bgu`, `lens_blur`,
`local_laplacian`, and `nl_means`. Remaining gaps were attributed to handwritten
schedules already near the roofline (`conv_layer` GPU at 91.5% of FMA peak,
`cuda_mat_mul` at cuBLAS parity, `simple_blur`/`unsharp` at DRAM bandwidth),
generator facts gated behind `!using_autoscheduler()`, and deep pyramid compile
budgets.

### 5.8 Adversarial review and validation spikes

A review rejected three redesigns: a global fusion+tiling MILP (linearized boxes
cannot model stencils, resampling, gathers or `rfactor`; `lower()` is not a
millisecond probe), parametric `Param<int>` split sweeps (GPU vectors and
unrolls must be constant), and kernel-memoized whole-DAG search (lowered kernels
cannot be timed alone). Spikes: **S1 No-Go** (lowering to the conceptual Stmt
costs 0.57–28 s CPU and 5.5–24 s CUDA, and edits hit 0/9 kernel fingerprints);
**S2 No-Go** (whole-pipeline cut re-tournament on `lens_blur` /
`local_laplacian` never finished a wave at 60 s); **S3 Go** (fixed-count GPU
epochs had Spearman ρ = −0.06 vs ground truth; `Halide::Tools::benchmark` gives
0.93).

S1 revealed that compile throughput and measurement fidelity were binding: 14/34
v2 configurations measured zero candidates (5–28 s compiles, a fixed watchdog,
serial Windows compiles), `ShiftInwards` tails made lowering slow (`camera_pipe`
24 s vs 0.74 s), and inputs whose region depends on their own extent were sized
1×1×1 (`bgu` ranked 5x too fast). Fixes: the persistent parallel worker pool
with suspend-while-timing (~780 lines of per-batch process code removed),
RunGen-equivalent timing on estimate-sized inputs, timing the emitted
(specialized) tree against the measured winner, compute-neutral `RoundUp` tails
(lowering 2–4x faster), bottleneck-directed Phase 4, and budgeted Phase 5
verification. Re-measured paired GeoMean (30 s): **CPU 0.699x, GPU 0.609x**.

### 5.9 Follow-ups 1–3: bounds, timing, worker count, compile accounting

- **1**: rebuild the final loop nest and drop `bound_extent`s smaller than the
  required region (stale TensorTiler bounds); GPU timing window 0.5 s (`bgu` GPU
  0.45x → 0.87x); interleaved ABBA evaluation (single launches vary up to 20%).
  **CPU 0.668x, GPU 0.638x.**
- **2**: memoized producer-box queries (`bgu` Phase 2 8.6 → 1.5 s CPU, identical
  output); compile workers default to half the cores on GPU and a quarter on
  CPU; an upstream `FuseGPUThreadLoops` fix for register allocations shared
  across update stages. **CPU 0.719x, GPU 0.651x.**
- **3**: `harris` bimodality traced to Windows packing threads onto one CCD
  (pinning across CCDs removes it; benchmark `max_time` capped at 2×
  `min_time`); `WorkerPool` stopped counting suspended time as compile time
  (`harris` 1.45x); `skew_max_subgraphs` 24 → 64; GPU upsample chains capped at
  2 octaves; Phase 2 reuses one baseline. **CPU 0.725x, GPU 0.691x**
  (`interpolate` GPU 0.41x → 0.59x, `lens_blur` GPU 0.17x → 0.30x).

### 5.10 Follow-ups 4–5: prefetch, isolation, unified virtual nodes

- **4**: `.prefetch()` only on `ComputeRoot` (`local_laplacian` CPU 1,831.79 →
  55.66 ms at 60 s); cross-subgraph helper remapping in isolated sub-pipelines
  (`lens_blur` GPU sg 5 compile 28.09 → 1.71 s); S2 prototype reverted;
  `SharedStageInSpec` and `CloneInSpec` merged into `StagingSpec` (JSON v2);
  three unused config keys removed. **CPU 0.663x, GPU 0.679x** (`bgu` GPU
  1.03x).
- **5**: direct-edge producer boxes for TLB footprints (`local_laplacian` sg 0
  from 0/219 to 176/203 feasible), work-conserving zero-halo fusion, trailing
  small channels kept inner (`bgu` CPU 36.14 → 21.36 ms), Phase 2 fast-path
  guards on compact DAGs (`depthwise_separable_conv` CPU 0.550 → 0.237 ms), GPU
  two-level `.in().in()` register staging, small-channel unrolling with
  coarsening, CPU task-count slack. **CPU 0.730x, GPU 0.701x.**

### 5.11 Follow-up 6: GPU scatter, inlining and tiling (v11)

GPU spatially pure scatter (`bilateral_grid` GPU 0.513 → 0.223 ms, 1.25x), fewer
spurious pyramid cuts (`lens_blur` subgraphs 26 → 13, 1.588 → 0.856 ms), 2-pass
GPU subgraph partitioning (`camera_pipe` 1.057 → 0.721 ms), large-table inlining
(`local_laplacian` GPU 2.285 → 1.358 ms, `max_filter` 11.08 → 8.13 ms), 1D GPU
atomic scatter (`hist` 0.97x), bypassing `GPUShared` for zero-reuse pointwise
stages (`harris` GPU 0.291 → 0.137 ms); CPU cheap-conversion inlining, sliding
window warm-up modeling (`bgu` CPU 21.36 → 8.28 ms, 1.23x), and Phase 3 budget
balancing. **GPU 0.850x** (the CUDA column of Section 1.1), **CPU 0.748x**.
Remaining gaps then: deep CPU pyramids (15–20 s compiles), `stencil_chain` and
`camera_pipe` CPU, `depthwise_separable_conv` / `nl_means` / `interpolate` GPU.

### 5.12 Gap analysis, roofline targets and recompute-or-store

The remaining gaps were structural: whole-subgraph templates cannot express the
per-Func, per-edge decisions that make handwritten schedules fast
(`local_laplacian` inlines `gPyramid[0]` into the levels its consumer gathers
and `clone_in`s it for the downsample; `lens_blur` computes its pyramid inside
one `(z, c)` slice; `stencil_chain` roots every 11th stage), and 5–28 s compiles
starve measurement. This motivated Group-and-Measure (DESIGN.md Decision 12).
Fresh CPU baseline: **0.809x** (5/17 wins).

Roofline floors (`roofline_probe`: CPU DRAM 24.3 GB/s, FP32 761 GFLOP/s; GPU
DRAM 520 GB/s) and targets `max(manual / 2, floor / 0.85)`:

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

Groundwork: the `interface_facts` GeneratorParam
(`eval_apps.py --interface-facts both`; the `depthwise_separable_conv`
filter-stride fact speeds handwritten 1.29x but PGAS only 1.01x); spike G1
(`experiment=group_additivity`: isolated group times sum to within +3.5%
(`camera_pipe`) and +18.3% (`stencil_chain`) of the whole once per-call
intermediate allocation, ~160 ns/KB on Windows, is included); and
`ScheduleExplainer` comments, which pointed at `local_laplacian`'s 192 MB root
`gPyramid0`.

`RecomputeOrStore` then compared recomputing each inlinable single-stage Func in
all consumers against storing it at root, using measured allocation cost and
stencil throughput: `local_laplacian` 79.9 → 24.9 ms (0.31x → 0.99x),
`interpolate` 0.48x → 0.71x, **CPU 0.881x** (the Ryzen column of Section 1.1).
What did not work: dissolving pyramid cuts (`lens_blur` build timeout),
dissolving data-dependent gather cuts (`lens_blur` 19.7 → 28.7 ms), using the
measured 25 GB/s DRAM bandwidth in the legacy thresholds (regressed `lens_blur`
and `local_laplacian`), and an expression-size guard.

### 5.13 macOS / Apple M5 Max port

Fixes: Apple core classes by `hw.perflevel<N>.name` (M5 Max "Super" and
"Performance" cores were treated as 6 P + 12 E, so PGAS planned 6 of 18
threads), SIMD width from NEON rather than the SME streaming length, Metal GPU
core count from IORegistry (40, not 12), Metal atomics no longer claimed
(Halide's Metal backend gained them in 5.16), ARM cache keys normalized for
implied features, `.so` plugin name and `--hw-profile` in `eval_apps.py`.
Machine ceilings: 345 GB/s CPU DRAM, 447 GB/s Metal, ~0 allocation cost (macOS
`malloc` reuses large regions). The measured bandwidth again regressed
`local_laplacian` (0.79x → 0.56x), so the formula stayed. A follow-up fixed IIR
scans on 128-byte cache lines (at most 4 unrolled chains per strip, each widened
to a multiple of the native width: `iir_blur` 1.19x → 1.44x). Results: **CPU
0.820x → 0.944x → 0.986x**, **Metal 1.237x** — the M5 columns of Section 1.1.
`lens_blur` was found to be bimodal across identical searches.

### 5.14 Naming cleanup, M5 upgrades and the `groups` engine

Renamed `DAGAnalyzer` → `Analyzer`, `FusionDP` → `Fusion`, `AnalyticalPruner` →
`Pruner`, `RuleGenerator` → `Candidates`, dropped `Rule` prefixes, and replaced
numbered `_ruleN_` entry points with descriptive names. Added live `MTLDevice`
probing, Apple SLC estimation, `heterogeneous_perf_cores`, `kqueue` parent-exit
cleanup and `phys_footprint` caps for macOS workers; GPU `RecomputeOrStore` with
launch/allocation/throughput probes; topological liveness-interval `GPUShared`
accounting and capacity-driven Metal partitioning (`camera_pipe` Metal 0.13x →
0.41–0.44x); 4-channel register accumulators for Metal `nl_means` (0.72x →
0.76–0.78x); explicit-consumer `SelfWrapRoot` (`bilateral_grid` Metal 1.50x);
the M5 `4x5x1` NEON contraction (`conv_layer` CPU 0.66x → 0.93x); vectorized
scanline `SplitCone` for `hist` (CPU 0.39x → 0.82x); ARM `SME2`
`.sme_streaming()` candidates; and the `groups` search engine with per-group
bottleneck attribution.

### 5.15 Approach 4: four-layer decoupling and `groups` promotion

Implemented the layers of `ARCHITECTURE_REVIEW.md` and
`APPROACH_4_DESIGN.md` (later merged into [`DESIGN.md`](DESIGN.md) in §5.22): `ProgramAlgebra`
(`StageAlgebra`, composable `AccessRelation`), `HardwareModel` and
`TargetDirective`s (with end-to-end CUDA sm_80 WMMA `MemoryType::Tile`), and
measured DRAM bandwidth decoupled from structural priors via `CostModelParams`;
`ScheduleState`, `PrimitiveRewrites`, and `Tactics`; `EquivalenceVerifier`,
`GroupEvaluator`, and `SearchPipeline`. Fixed duplicate `SplitCone` grafting. On
the M5 Max (20 s) `groups` beat the tournament engine on CPU (**0.835x vs
0.785x**) and matched it on Metal (**1.270x vs 1.287x**), so it became the
default.

### 5.16 Tournament retirement, AMX/simdgroup tiles, Metal runtime

Removed the tournament search path (`TournamentSearch.cpp` 4,169 → 509 lines),
moved the ~12 Phase 4 mutators into `TacticRegistry::cegar_registry()`, and
seeded Phase 2 from `default_registry()`. Added Intel AMX (`VNNISplitStorage`)
and Apple `simdgroup_matrix` `MemoryType::Tile` lowering, `ScheduleState` loop
metadata shared by Explainer, Pruner, and SurrogateModel, and cached
inlineability / structural-param facts so scheduling passes stop reading Func
ASTs and `Target` flags directly (the `BoundsOracle` added here was removed in
the cleanup as unnecessary). Core Halide Metal: `MTLComputePipelineState`
caching, `halide_reuse_device_allocations` buffer pooling, 32-bit `Atomic`
codegen, and `simdgroup_matrix` codegen. M5 Max (20 s, 10-app subset): **CPU
0.799x, Metal 1.512x** (`hist` Metal 1.78x, `camera_pipe` Metal 0.42x → 0.65x,
`local_laplacian` Metal 0.32x → 0.60x) — the subset table of Section 1.1.

### 5.17 Code cleanup

See Section 2.

### 5.18 Windows regression hunt

On the Ryzen 5950X, a 30 s CPU sweep after the cleanup gave **0.694x** against
the **0.881x** of Section 5.12, with `bgu` 34 ms (8.7 ms at `47abe3d0e`) and
`local_laplacian` 84 ms (28.6 ms). An A/B against the pre-cleanup plugin showed
parity (1.014x), so the cleanup was not the cause. Windows full-pipeline
compiles take up to 25 s, so whole-pipeline batches often all time out, and:

- **Unmeasured fallback**: the tournament engine emitted the grafted rank-0
  composite when nothing was measured, but the `groups` engine emitted the
  conservative baseline. It now emits the rank-0 graft, using isolated screening
  winners where measured (Section 2.2 of DESIGN.md). Searches that measure a
  winner are unaffected. Paired with the plugin before the change (fixed core
  Halide for both): `bgu` 3.96x, `local_laplacian` 3.69x, `lens_blur` 0.74x;
  **CPU 0.678x → 0.822x** vs handwritten (4/17 → 9/17 wins).
- **Pyramid ranking** (`be59f6255`): the Pruner's Roofline began charging
  `alloc_ns_per_byte` for every stored intermediate, while it charged inlined
  Funcs only their ALU ops at peak FP32. Where the host measures a nonzero
  allocation cost (0.149 ns/byte here, ~0 on the M5 Max), inlining `lens_blur`'s
  pyramid levels then ranked first, though it runs ~9 ms slower: each inlined
  bilinear level re-reads the one below it 16 times per point, and those reads
  were free in the model. Inlined Funcs are now charged ALU ops plus loads at
  the measured stencil rate (`accumulate_inlined_host_ns`). Two paired sweeps
  against the fallback fix: `lens_blur` 1.27x and 1.58x, `interpolate` 1.96x and
  1.33x, geomean 1.026x and 1.003x; the `harris`, `conv_layer` and
  `bilateral_grid` differences flipped sign between sweeps (tuning noise). It
  changes ranking in 48 of 70 golden snapshots, and the round trip now emits 180
  headers (158 pass, 17 known mismatches, 5 invalid).
- **Dropped assertion** (core Halide): a Phase 4 `Neighbor` move on `conv_layer`
  gave `conv` a `bound_extent` smaller than its unrolled `RoundUp` split. Its
  stores were then provably out of bounds, and the simplifier removed the whole
  pipeline body along with the always-failing bounds assertion before them, so
  the schedule "ran" in 0.4 µs and wrote nothing. It won Phase 4 and shipped
  when Phase 5 verification was skipped. The simplifier now keeps an
  always-failing assertion and drops only the code after it (core Halide issue
  [#9766](https://github.com/halide/Halide/issues/9766), regression test
  `correctness_assertion_failure_before_unreachable_code`).

Supporting changes: `test_golden` and `test_schedule_roundtrip` spawn their
child processes through a portable `child_process.h` (they used `posix_spawn`),
and golden snapshots are checked out with LF line endings (`.gitattributes`) so
their byte comparison holds with `core.autocrlf`. All three fixes together bring
the Ryzen CPU to **0.825x** vs handwritten (Section 1.1), still short of the
0.881x of Section 5.12: `depthwise_separable_conv` (0.63x → 0.33x), `conv_layer`
(1.37x → 0.83x) and `harris` (1.40x → 0.82x) lost the most since then, the last
two within their run-to-run tuning noise.

### 5.19 Layered directory layout & source consolidation

Behavior-preserving reorganization of `src/autoschedulers/profile_guided/` from
107 flat root files into 3 root code files (`ProfileGuided.cpp`,
`Config.{h,cpp}`), `configs/default_config.json`, and 8 layered subdirectories
(`util/`, `hardware/`, `analysis/`, `schedule/`, `synthesis/`, `pruner/`,
`runner/`, `search/`, preserving the `pgas_worker_core` vs `pgas_core` split).
Key structural cleanups in the same pass:

- Consolidated fragmented pairs into concept modules: `Options`+`TuningConfig` →
  `Config`, `ProgramAlgebra`+`AlgebraUtils` → `analysis/Algebra`,
  `FuncQueries`+`WorkModel` → `analysis/Dataflow`,
  `ScheduleTree`+`ScheduleNames`+`ScheduleIRUtils` → `schedule/Schedule`,
  `CandidateConfig`+`LoopBuilders` → `synthesis/CandidateConfig`,
  `Pruner`+`CandidateRanking` → `pruner/Pruner`,
  `PrunerCapacityRules`+`TlbRepair` → `pruner/Capacity`,
  `WorkerProtocol`+`WorkerRequest` → `runner/Protocol`,
  `SearchDriver`+`SearchPipeline`+`SearchHelpers`+`IsoSearch` → `search/Search`,
  `GroupEval`+`GroupEvaluator` → `search/Groups`,
  `DecisionLog`+`GroupExperiments`+work JSON → `search/Diagnostics`.
- Split `Placement.cpp` (3,691 LOC) into `synthesis/Placement.{h,cpp}` and
  `synthesis/Storage.{h,cpp}`; split `SandboxedRunner.h` into `runner/Runner.h`
  - `runner/Dispatch.h`; replaced `PrunerInternal.h` with matching
    `pruner/Footprint.h`, `pruner/Capacity.h`, and `pruner/Roofline.h`.
- Extracted `util/ScalarType.h` to unify `halide_type_t`/`halide_scalar_value_t`
  `memcpy` and binding switches across `runner/Bindings`, `runner/Protocol`, and
  `search/Verifier`, and removed dead hardcoded app-parameter name heuristics
  from `runner/Bindings.cpp`.
- Moved `pruner/Roofline.cpp`'s 7 model constants into `PrunerConfig` and
  `configs/default_config.json`, and shortened config section struct names to
  `FuncGraphConfig`, `GrammarConfig`, `PrunerConfig`, `SearchConfig`.
- Renamed `units/schedule_tree_test.cpp` → `schedule_test.cpp` and
  `units/schedule_state_test.cpp` → `state_test.cpp`. Golden snapshots and
  emitted round-trip headers remain unchanged.

### 5.20 Config completeness, CPU/GPU splits, round-trip & §3 fixes

- Moved `BudgetTimer` to `util/BudgetTimer.h`, extracted shared 64-bit FNV-1a
  hashing to `util/FnvHash.h`, moved `clamp_int`/`next_power_of_two_int` to
  `util/SaturatingMath.h`, moved `has_unsafe_race_directive` to
  `schedule/Schedule`, moved `graft_subgraph_schedules` and the three
  `synthesize_*` helpers out of `synthesis/Candidates` into `Placement`,
  `Tiling`, and `Reduction`, dropped the `prim_` prefix in `synthesis/Rewrites`,
  and split `synthesis/{Candidates,Placement,Storage,Tiling,Reduction}` into
  symmetric shared + `*CPU.cpp` + `*GPU.cpp` files alongside `CegarTactics.cpp`
  and decomposed dense helpers across `synthesis/` and `search/`.
- Added `TacticsConfig` (`"tactics"` section),
  `GrammarConfig::allowed_directives` (default `"all"`, CLI
  `allowed_directives=...`, exhaustive `ScheduleDirective` mappings,
  `Legality`/`Guards` enforcement, and an Emitter/Guards auto-sync unit test),
  and migrated remaining hardcoded policy/tactic thresholds into `TuningConfig`
  and `configs/default_config.json`.
- Cleared all 5 remaining `known_failing()` entries in
  `test_schedule_roundtrip.cpp` (0 remaining): stopped applying per-thread
  register `StagingSpec::bound_extents` to the block-level `GPUShared` wrapper
  in `schedule/Staging.cpp`, and suppressed `.parallel()` emission on Funcs
  whose outer loops are serialized by CPU `SelfWrapRoot` in
  `schedule/Emitter.cpp`.
- Fixed 7 Section 3 correctness bugs: moved-from tree guard bug in
  `CandidatesCPU.cpp`, `ProxyTrace` bounds propagation to `stages[*].pure_dims`,
  `TensorTiler` `select_tail_strategy` stage-index bug, CPU-only post-passes
  running on GPU in `Placement.cpp`, portable workgroup clamp in
  `ReductionGPU.cpp`, async validation before specialization suppression and
  fuse-var matching in `Legality.cpp`, and per-Func `has_self_wrap` in
  `Pruner.cpp` (5 golden snapshots updated).

### 5.21 Modular tactics, tactical beam, and x86/CUDA fixes (`fc9883b14`, `c956912a8`)

- Replaced hardcoded Phase 2 placement/candidate waterfalls with modular
  hardware-parametric tactics (`tactics/`), `TargetDirectiveRegistry`,
  non-hashed `TacticAttribution` provenance, `ConstraintRuleRegistry`,
  live-recorded `ScheduleExecutionLog`, a generic 4-layer `Explainer`, and
  analytical multi-step `BeamSearch` (`fc9883b14`; M5 Max ABBA: 1.027x CPU,
  0.932x Metal).
- Fixed x86/CUDA unit test failures, GPU bounds/async traps, and Windows tuning
  gaps (`c956912a8`). On the Windows Ryzen 9 5950X + RTX 3070 Ti workstation
  (25 s budget, 4 ABBA rounds), 17-app CPU GeoMean vs manual improved from
  **0.561x** (`888722eed`) to **0.788x** (17/17 ok; `camera_pipe` 11.32 → 2.02 ms,
  `compositing` 3.41 → 0.446 ms, `lens_blur` 34.21 → 16.94 ms, `nl_means`
  109.45 → 45.62 ms, `stencil_chain` 32.21 → 19.93 ms), and RTX CUDA completion
  improved from 14/17 to 16/17 (resolving `interpolate`, `lens_blur`, and
  `stencil_chain` runtime failures).

### 5.22 Tactics consolidation & Phases 2–3 (`641310a41`, `90cf7140e`, `028fa2024`)

- Consolidated 33 tactic files into 12 orthogonal verb-noun tactics
  (`641310a41`, renamed in `028fa2024`), added `docs/HOW_IT_WORKS.md`,
  clarified `synthesis/` ↔ `tactics/` ↔ `pruner/` ↔ `search/` roles in
  `docs/DESIGN.md`, and removed obsolete `ARCHITECTURE_REVIEW.md`,
  `APPROACH_4_DESIGN.md`, and `HalideSchedulingGuide.md`.
- **Phase 2 (`90cf7140e`)**: Added `SchedulePyramid:CpuOctaveLayout` /
  `GpuOctaveSchedule`, `StageOperand:CoupledRVarCone`, and
  `FuseSubgraph:CascadedChain`. Paired 5-app CPU ABBA GeoMean **1.116x** (4/5
  faster, led by **`interpolate` 1.704x**: 21.76 → **12.69 ms**, 0.83x manual);
  5-app CUDA ABBA GeoMean **1.008x** (**`depthwise_separable_conv` 1.094x**:
  0.155 → **0.142 ms**).
- **Phase 3 (`028fa2024`)**: Added `TuneLoops:TransposeScanTiling` (CPU
  double-vectorized strips with unrolled column vectors; GPU `warp×warp`
  `GPULane` + `MemoryType::Heap` + bank-conflict-free shared transpose),
  `CoScheduledSiblingStaging`, `ParallelizeReduction:WarpLaneScatter`, and
  Seed-mode `MaxRegisters`. Added `producer_encloses_wrapper` legality check in
  `synthesis/Legality.cpp` and streaming-page TLB accounting in
  `pruner/Capacity.cpp`. Paired ABBA wins: **`iir_blur` CPU 2.433x** (34.92 →
  **14.69 ms**, **1.05x faster than manual 15.38 ms**); **`max_filter` CUDA
  1.185x** (8.34 → **7.03 ms**, 0.96x manual; 4-app CUDA GeoMean **1.037x**).

### 5.23 `.specialize()` policy & user-branch preservation (`002beb3fc`)

- Made estimate-equality guards (`ScalarEq`/`BufferDimEq`/`BufferStrideEq`)
  opt-in via `GrammarConfig::specialize_estimate_equality = false` (CLI
  `autoscheduler.specialize_estimate_equality=1`) while keeping size-generalizing
  alignment modulus and small `<= 4` channel guards enabled; added
  `SearchConfig::specialize_min_speedup = 1.03` in `guard_and_confirm`.
- Preserved user-authored `Definition::specializations()` / `specialize_fail()`
  through `runner/Bindings.cpp`, propagated PGAS stage schedules onto each user
  branch in `schedule/Schedule.cpp` with layout-aware adaptation (unit-stride
  interleaved axes innermost, small pinned extents unrolled), and skipped PGAS
  auto-guards on user-specialized Funcs.

### 5.24 x86-64 compile throughput, chunked chains & Roofline footprints (`bd1a2546a`)

- **Compile throughput & large-DAG budget**: Disabled CPU `PartitionLoops`
  splitting during large-DAG intermediate screening (`runner/Runner.cpp`),
  scoped Phase 2 tactic moves to `target_subgraph_id` early
  (`tactics/Registry.cpp`), and reserved post-isolated budget with lean grafted
  seeds + proactive CPU `SchedulePyramid` seeds (`search/Search.cpp`).
- **Deep stencil chains & L2/Stack placement**: Added `FuseSubgraph:ChunkedChain`
  (coarse physical-core parallel 2D tiles + automatic `StorageFolding` sliding
  windows + `ShiftInwards` tails), physical-core L2 budgets when
  `par_trips <= p_cores` (`pruner/Capacity.cpp`), row-hoisted `Stack` for
  pure-invariant `RVar` control, and an `eff_fanout < 4` guard on CPU
  multi-sibling inlining (`tactics/FuseSubgraph.cpp`).
- **Roofline footprint calibration**: Added `EdgeSpanInfo::call_site_count` to
  cap non-pointwise `taps` by `call_site_count * max_rdom_pts` (fixing 3.9M×
  transpose distortion) and preserved multi-slice allocation + recompute
  penalties when a consumer reduces an extra dimension inside a sliced outer
  loop (`pruner/Footprint.{h,cpp}`).
- **Paired CPU ABBA (Ryzen 9 5950X vs `002beb3fc`)**: **`stencil_chain` 6.784x**
  (46.83 → **6.89 ms**, **0.99x** of manual 6.81 ms), `lens_blur` **1.003x**
  (16.87 → **16.76 ms**), `camera_pipe` 1.002x (2.01 → 1.98 ms),
  `local_laplacian` 1.004x (31.02 → 30.90 ms), `compositing` 0.998x (**0.301 ms**,
  **0.94x** of manual 0.282 ms).

### 5.25 Unified single-registry 10-tactic architecture (`76fe764ca`)

- Dropped `TacticMode` and collapsed `default_registry()`, `cegar_registry()`,
  and `all_tactics()` into one trigger-driven `TacticRegistry::default_registry()`
  (`TacticTrigger::CegarPhase` + `TacticalContext::active_triggers`).
- Folded `SpecializeGuards` into `TuneExecution`, folded `FuseSiblings` into
  `FuseSubgraph`, and moved `InvertBroadcast` from `SchedulePyramid` into
  `TuneLoops` (12 → 10 orthogonal verb-noun tactics).
- Factored shared boilerplate (`build_edge_staging_spec()` in `TacticHelpers`,
  descriptor-driven `propose_matrix_tile_move` in `TileReduction`,
  `emit_synthesized_root_retile()` in `TuneLoops`), standardized all move
  labels to `<Tactic>:<Variant>`, and verified bit-for-bit identical golden
  structural hashes with 10/10 `ctest -L profile_guided` (102/102 unit tests,
  70/70 goldens, 187/187 round-trip schedules).

### 5.26 M5 Max regression fixes, hardware/tuning config externalization & Waves 1–3

- **Hardware limits & config externalization**: Added `GPUInfo::max_vector_lanes`
  (`hardware/Profile.{h,cpp}`, `targets/apple_m5_max_metal.json`,
  `golden/hw/cuda_sm80.json`) and routed `compute_gpu_vector_load_lanes` through
  `HardwareProfile` (fixing Metal `uint16x8` codegen failures). Migrated all 14
  remaining `constexpr` model constants from `hardware/Model.cpp` and all new
  tactic/pruner/guard thresholds into `TuningConfig` (`Config.{h,cpp}`,
  `configs/default_config.json`), wired `cpu_prefetch_offset` in
  `TuneExecution.cpp`, and removed 17 unused `TuningConfig` fields and dead
  `constexpr` slices/variables (`FuseSubgraph.cpp`, `Search.cpp`, `Groups.cpp`).
- **Tactics, placement & pruning improvements**:
  - Propagated `compute_box` through `retile_attached` (`TacticHelpers`,
    `FuseSubgraph`, `StageOperand`, `TileReduction`), unlocking branchless
    `TailStrategy::ShiftInwards`, narrow-SIMD widening, and modular phase
    unrolling on fused CPU producers; cleared stale `bound_extents` on
    relocation (`synthesis/Rewrites.cpp`).
  - Enabled config-gated unit-divisor `dim(0).extent == 1` guard (`Guards.cpp`)
    and coupled CPU RVar producer cones (`TileReduction.cpp`, `StageOperand.cpp`).
  - Added effective post-inlining stencil area, zero-ALU identity-alias
    inlining, and multi-consumer stencil guards in `FuseSubgraph.cpp`, plus
    `StageOperand:ChainSharedStaging` / `ChainDoubleStageRegister`, dual-depth
    liveness-aware `CoupledRVarCone`, `SchedulePyramid:SliceHoistOctave1`,
    outer parallel fusion on baseline/safe CPU roots (`Legality.cpp`,
    `Candidates.cpp`), GPU `with_recompute_inlining` on large DAGs (`Search.cpp`),
    and `+reg2d`/`+reg8` + `gpu_multi_kernel_shared`/`sh_in`/`reg_in` archetypes
    (`Pruner.cpp`).
- **Full 17-app Apple M5 Max sweeps (25 s budget, 4 ABBA rounds, interface facts off)**:
  - **CPU**: **0.973x** vs manual (up from **0.917x** at `8e721efa3`), **1.133x**
    paired vs `888722eed` (up from 1.068x). Resolved `depthwise_separable_conv`
    (`0.704 → 0.242 ms`, 2.90x faster), brought `harris` (`0.609 → 0.428 ms`,
    0.99x) and `unsharp` (`0.500 ms`, 1.00x) to manual parity, and improved
    `camera_pipe` (`1.335 → 1.134 ms`) and `lens_blur` (`4.292 → 3.663 ms`;
    `1.734 ms` when `SliceHoistOctave1` fires).
  - **Metal**: **1.391x** vs manual (up from **1.311x** at `8e721efa3`),
    **1.283x** paired vs `888722eed` (up from 1.192x). Resolved all four Metal
    regressions: `conv_layer` (`2.117 → 1.391 ms`, 6.32x vs manual), `nl_means`
    (`22.70 → 12.36 ms`, 2.04x vs `888722eed`, 0.94x manual), `harris`
    (`0.355 → 0.304 ms`, 0.97x manual), and `lens_blur` (`0.718 → 0.594 ms`);
    `depthwise_separable_conv` reaches `0.022 ms` (8.42x vs manual).
  - Verified 9/9 `ctest -L profile_guided` (102/102 unit tests, 184/184
    round-trip schedules, 70/70 golden snapshots).

### 5.27 Waves 4–5: CPU > 1.10x and Metal > 1.51x vs handwritten on M5 Max

- **Modularity & helper consolidation**:
  - Factored `is_zero_alu_alias` into `tactics/TacticHelpers.{h,cpp}` (shared by
    `FuseSubgraph` and `StageOperand`), broke `SchedulePyramid::propose_zc_hoist`
    into `build_zc_slice_stage` / `has_resample_or_stencil_out` /
    `emit_zc_hoist_for_host`, and decomposed `StageOperand::propose_gpu_chain_shared_staging`
    into `collect_gpu_stencil_chain_edges` and `emit_gpu_chain_staging_for_shape`.
- **CPU synthesis, cuts & contraction fusion**:
  - `analysis/Fusion.cpp`: Tracked topological `has_pyramid_ancestor`
    (`pyramid_octave >= 1` reachability) so leaf 4D Funcs (`diff` in `lens_blur`)
    are no longer misclassified as `SlicePyramidSink` cuts while true pyramid
    sinks (`cost_pyramid_pull0`) remain cut; `SchedulePyramid` now traverses
    sinks in reverse order weighted by cone size so `SliceHoistOctave1` fires
    deterministically.
  - `analysis/Recompute.cpp`: Kept multi-consumer pure Funcs feeding multi-stage
    reductions and reading computed (non-boundary-wrapper) producers (`cost` in
    `lens_blur`) eligible for L1 fusion; `TilingCPU.cpp` places `pg_yi` outside
    extra non-spatial `(z, c)` axes on 2D-tiled 4D+ roots so per-row producers
    stay in `Stack`, and unrolls exact small channel dims (`<= specialize_max_const_extent`)
    on 3D nested CPU stages (`f28`/`unsharp_y` in `camera_pipe`).
  - `synthesis/ReductionCPU.cpp`: Generalized sequential recurrence strip sizing
    (`min(safe_cl_strip, aligned_avail)`), accelerating `iir_blur` CPU to
    `1.342 ms` (1.63x vs manual).
  - `tactics/TileReduction.cpp`: Matched `kChannelTileOuterPrefix` (`pg_do`) in
    `AccumulatorBlocking`, locked the fused contraction + coupled RVar producer
    cone against downstream `FuseSubgraph` clobbering, and propagated
    `TensorTiler` micro-tile config into coupled RVar producers — cutting
    `depthwise_separable_conv` CPU from `0.312 → 0.160 ms` (0.95x manual, 1.94x
    vs `888722eed`).
- **GPU staging, recompute & legality**:
  - `tactics/StageOperand.cpp` + `schedule/{Staging,Emitter}.cpp` +
    `synthesis/{CandidateConfig.h,TilingGPU.cpp}`: Added halo-shrunk exact-wave
    block sizing (`eff_bx = (warp*cx - hx)/cx`), unrolled 2D `GPUShared` Y-load
    loops (`vn.unroll_outer`), preserved power-of-two shared row strides, used
    branchless `ShiftInwards` on exact-multiple inner coarsening/vector splits,
    and gated single-subgraph `RoundUp` on internal `round_up_safe` chain stages
    — cutting `stencil_chain` Metal from `2.083 → 1.302 ms` (0.99x manual, 1.60x
    vs `888722eed`).
  - `analysis/Recompute.cpp` + `synthesis/TilingGPU.cpp` +
    `tactics/SplitConsumers.cpp`: Used `gpu_sustained_peak_fraction * peak_fp32_gflops`
    for DRAM-spilling (`> SLC`) zero-spatial-halo GPU LUT volumes (`gPyramid0`)
    and allowed 3D GPU roots with ample 2D blocks (`gPyramid1..4`) to keep
    bounded trailing channels serial inside threads — cutting `local_laplacian`
    Metal from `2.691 → 1.636 ms` (1.64x vs `888722eed`).
  - `analysis/Dataflow.cpp` + `tactics/FuseSubgraph.cpp` +
    `synthesis/TilingGPU.cpp` + `synthesis/Candidates.cpp`: Excluded spatial
    stencils (`stencil_span_per_dim[0..1] > 1`) from `is_pure_input_boundary_wrapper`
    (keeping `denoised` out while preserving `clamped_with_alpha`), unrolled
    small channel dims and host `coarsen_x` in `apply_gpu_shared_tiling`, and
    validated global `.in()` consumer enclosure in `Legality.cpp`
    (`consumers_nested_in_anchor`) — improving `camera_pipe` Metal
    (`0.722 → 0.609 ms`, 1.19x) and keeping `harris` Metal at `0.321 ms` (1.02x
    manual) and `nl_means` Metal at `12.57 ms` (1.45x vs `888722eed`).
- **Full 17-app Apple M5 Max results (25 s budget, 4 ABBA rounds, interface facts off)**:
  - **CPU**: **1.101x** vs manual (up from **0.973x** in §5.26; 7/17 wins,
    worst-case tail **0.77x**), **1.300x** paired vs `888722eed` (faster on
    15/17). Highlights: `lens_blur` `1.186 ms` (0.97x manual, 3.59x vs
    `888722eed`), `depthwise_separable_conv` `0.160 ms` (0.95x manual, 1.94x),
    `iir_blur` `1.342 ms` (1.63x manual), `camera_pipe` `0.920 ms` (1.42x),
    `local_laplacian` `4.885 ms` (1.74x), `nl_means` `41.22 ms` (1.06x manual).
  - **Metal**: **1.514x** vs manual (up from **1.391x** in §5.26; 11/17 wins),
    **1.353x** paired vs `888722eed` (faster on 14/17). Highlights:
    `stencil_chain` `1.302 ms` (0.99x manual, 1.60x vs `888722eed`),
    `local_laplacian` `1.636 ms` (1.64x), `lens_blur` `0.521 ms` (1.14x manual),
    `harris` `0.321 ms` (1.02x manual), `camera_pipe` `0.609 ms` (1.19x).
  - Verified 9/9 `ctest -L profile_guided` (102/102 unit tests, 186/186
    round-trip schedules, 70/70 golden snapshots).

### 5.28 Wave 6: 1-Wave GPUShared Direct Threads, Accurate Interleave/Mux Roofline, Power-of-Two Shared Stride Guard, and CPU Dual-Path `SplitCone` + `(x, c, y)` Storage (CPU 1.132x, Metal 1.572x)

- **Modularity & cleanup**:
  - Decomposed `TilingGPU::apply_gpu_shared_tiling` into
    `choose_gpu_shared_wave_shape`, `split_gpu_shared_axis`, and
    `stage_needs_channel_unroll`, eliminating duplicated X/Y split logic.
  - Shared `propose_inlined_stencil_clone` between Phase 2
    `propose_gather_split_cones` and Phase 4 CEGAR `propose_soft_cut_clones` in
    `tactics/SplitConsumers.cpp`.
- **CPU locality & multi-consumer stencil cloning (`local_laplacian` 1.04x manual, `interpolate` 0.84x)**:
  - `synthesis/TilingCPU.cpp` + `synthesis/Candidates.cpp`: Aligned internal 3D
    `ComputeRoot` storage layout (`reorder_storage(x, c, y)`) whenever
    `do_inner_sec` places the trailing channel/level axis inside `y`, and lifted
    the wave-balanced `perm_in` seed cap from `outer_c <= 4` to
    `gtune.small_rvar_unroll_product_cap` (covering 8-level pyramid stages such
    as `gPyramid1..7` and `downsampled_1..8`).
  - `tactics/SplitConsumers.cpp` + `pruner/Pruner.cpp`: Added
    `propose_inlined_stencil_clone` so an inlined multi-consumer producer
    spilling L2/SLC (`gPyramid0`, 192 MB) stays inlined for sparse-gather
    consumers while staging a local sliding-window `SplitCone`
    (`gPyramid0.clone_in(f4)`) for dense stencil/downsampling consumers.
    Added `+clone` diversity tracking (including upstream `SplitCone` clones
    targeting subgraph consumers) and distinguished X-tiled (`pg_xtile`)
    `cpu_tile_2d_sliding` from full-scanline `cpu_sliding_window` in
    `Pruner.cpp` — cutting `local_laplacian` CPU from `4.885 → 3.898 ms`
    (**1.04x manual**, **2.16x vs `888722eed`**).
- **GPU shared-memory codegen, Roofline accuracy & diversity (`interpolate` Metal 1.63x manual, `camera_pipe` Metal 1-kernel 0.467 ms)**:
  - `tactics/FuseSubgraph.cpp`: Skipped non-power-of-two `align_storage(dim0, m)`
    on `GPUShared` stencil tiles (eliminating runtime 32-bit `/ m` integer
    divisions and `2*m` doubled shared-memory strides in lowered Metal shaders),
    allowed 1-hop GPU inlining into realized `ComputeRoot` boundaries
    (`downx_k -> downsampled_k`), preserved high-fanout/cascaded-stencil/cross-channel
    GPU hubs under `SharedHubs`, and propagated host `GPULane` flags into
    `GPUShared` configs — cutting `interpolate` Metal from `0.885 → 0.409 ms`
    (**1.63x manual**, **3.24x vs `888722eed`**).
  - `pruner/Footprint.cpp`: Fixed `recompute_rho` `pts_ratio` for 1-tap
    coordinate interleaves (`select(x % 2 == 0, a(x/2, y), b(x/2, y))`) and
    2D→3D channel `mux(c, ...)` selections (`eff_pts_ratio = 1.0`), eliminating
    the 500× Roofline overestimate that previously excluded 1-kernel
    `gpu_shared_compact_fused` schedules on `camera_pipe`.
  - `synthesis/TilingGPU.cpp` + `synthesis/Candidates.cpp` +
    `pruner/Capacity.cpp` + `synthesis/Legality.cpp` + `pruner/Pruner.cpp`:
    Shrank phase-coarsened GPU CTA widths by cumulative stencil X-halo to keep
    halo-expanded tiles inside one warp; added direct 1-wave `gpu_threads(x, y)`
    binding (no outer `pg_pxo`/`pg_pyo` `GuardWithIf` loops) gated to avoid
    crossing warp boundaries or breaking power-of-two CTA occupancy; kept
    uniform per-channel `c` serial on spatially coarsened (`cx * cy >= 2`) GPU
    stages; bounded `ComputeAt` stage-0 thread extents in
    `check_gpu_func_threadgroup_cap` by `fp.req_box`; added
    `sanitize_gpu_lane_extents` in `Legality.cpp`; and freed single-kernel GPU
    diversity slots (`gpu_shared_compact_fused`, restricting `+cwith`/`+lanes`
    on GPU) — cutting `camera_pipe` Metal to **`0.467 ms`** (**1.64x vs
    `888722eed`**, 1-kernel 6-`GPUShared` Metal shader with 0 divisions and 5
    barriers) while holding `harris` Metal at `0.320 ms` (0.95x manual) and
    `stencil_chain` Metal at `1.304 ms` (0.99x manual).
- **Full 17-app Apple M5 Max results (25 s budget, 4 ABBA rounds, interface facts off)**:
  - **CPU**: **1.132x** vs manual (up from **1.101x** in §5.27; 8/17 wins,
    worst-case tail **0.781x**), **1.319x** paired vs `888722eed` (faster on
    16/17). Highlights: `local_laplacian` `3.898 ms` (**1.04x manual**, 2.16x vs
    `888722eed`), `max_filter` `13.060 ms` (5.63x manual), `bgu` `4.719 ms`
    (1.16x manual), `harris` `0.425 ms` (1.02x manual), `hist` `0.486 ms` (1.07x
    manual), `iir_blur` `1.341 ms` (1.61x manual), `depthwise_separable_conv`
    `0.152 ms` (0.97x manual, 1.96x), `interpolate` `1.579 ms` (1.03x).
  - **Metal**: **1.572x** vs manual (up from **1.514x** in §5.27; 11/17 wins),
    **1.409x** paired vs `888722eed` (faster on 12/17). Highlights:
    `interpolate` `0.409 ms` (**1.63x manual**, 3.24x vs `888722eed`),
    `camera_pipe` `0.467 ms` (1.64x vs `888722eed`, 1-kernel), `depthwise_separable_conv`
    `0.020 ms` (9.31x manual), `iir_blur` `2.193 ms` (7.33x manual),
    `conv_layer` `1.459 ms` (6.22x manual), `stencil_chain` `1.304 ms` (0.99x
    manual), `harris` `0.320 ms` (0.95x manual).
  - Verified 9/9 `ctest -L profile_guided` (102/102 unit tests, 197/197
    round-trip schedules, 70/70 golden snapshots).

### 5.29 Wave 7: Inner-`RVar` GPU Cone Fusion & Multi-Kernel GPU Diversity Archetypes (CPU 1.132x, Metal 1.617x)

- **Modularity & GPU coupled-`RVar` cone fusion (`nl_means` Metal 0.97x manual, 1.81x vs `888722eed`)**:
  - `tactics/StageOperand.cpp`: Extracted `emit_rvar_slice_for_loop` from
    `propose_rvar_slice_staging` and, on GPU, enumerated both the outermost and
    innermost distinct serial `RVar` loops on the consumer update stage (e.g.
    both `s_dom.y` and `s_dom.x` on 2D patch reductions like `nl_means`).
    Slicing at the inner `RVar` shrinks multi-dimensional `GPUShared` cones by
    the outer `RVar` extent so deep reduction chains fit inside threadgroup
    memory without DRAM spills.
- **Multi-kernel GPU archetype diversity (`local_laplacian` Metal 1.29x manual, `max_filter` Metal 1.49x manual)**:
  - `pruner/Pruner.cpp`: Split GPU multi-kernel diversity classification
    (`num_internal_root > 0`) into `"gpu_multi_kernel_deep_shared"`
    (`num_gpu_shared > num_internal_root`), `"gpu_multi_kernel_shared"`,
    `"gpu_multi_kernel_inline"` (`num_inline > num_internal_root`), and
    `"gpu_multi_kernel"`. Prevents unfused `AllRoot` candidates from evicting
    fused-inline schedules (`local_laplacian` subgraph 0, eliminating `f29`
    60 MB + `f58` 15 MB + `f57` 7.5 MB DRAM traffic) and deep `GPUShared` cones
    (`nl_means` `sum`/`sum_1` in `GPUShared`, eliminating `1.48 GB` DRAM
    traffic).
- **Full 17-app Apple M5 Max Metal results (25 s budget, 4 ABBA rounds, interface facts off)**:
  - **Metal**: **1.617x** vs manual (up from **1.572x** in §5.28; 11/17 wins;
    16/17 apps `>= 0.81x` manual), **1.436x** paired vs `888722eed`.
    Highlights: `local_laplacian` `1.034 ms` (**1.29x manual**, 2.65x vs
    `888722eed`), `nl_means` `14.130 ms` (**0.97x manual**, 1.81x vs
    `888722eed`), `max_filter` `4.991 ms` (**1.49x manual**, 1.55x),
    `interpolate` `0.423 ms` (**1.59x manual**, 2.52x), `stencil_chain`
    `1.369 ms` (0.98x manual, 1.63x), `cuda_mat_mul` `0.497 ms` (0.96x manual).
  - **CPU**: Unchanged (**1.132x** vs manual, **1.319x** vs `888722eed`, 0 CPU
    golden diffs).
  - Verified 9/9 `ctest -L profile_guided` (102/102 unit tests, 203/203
    round-trip schedules, 70/70 golden snapshots).

### 5.30 Wave 8: Phase-Parity Fast-Path Specializations & `camera_pipe` Metal `interface_facts=off` Audit

- **Phase-parity output specializations (`schedule/Guards.cpp`) & warp-fit CTA halo sizing (`synthesis/Candidates.cpp`)**:
  - `schedule/Guards.cpp`: Extracted `synthesize_phase_parity_specializations`
    from `synthesize_fast_path_guards` so output `Func`s whose subgraph contains
    modular phase branching (`phase_period_per_dim[d] >= 2`, e.g. Bayer
    `x % 2, y % 2` demosaicing) automatically emit a semantics-preserving
    `.specialize()` fast path on `min % P == 0 && extent >= P && extent % P == 0`
    (preserving the general `else` branch for odd or arbitrary runtime sizes).
    Updated `apply_synthesized_guards_to_func` and `emit_synthesized_guards_cpp`
    so `DimSpecializationSpec::modulus_val >= 2` guards both `min` and `extent`
    divisibility.
  - `synthesis/Candidates.cpp`: Capped phase-coarsened GPU CTA X-halo shrinkage
    to `warp / 8` (yielding `28x12` / `56x12` tiles on 32-wide warps so
    halo-expanded `GPUShared` stages stay within one 32-thread warp).
- **Root-cause finding on Metal `camera_pipe` (`0.164 ms` manual vs `0.383 ms` real manual)**:
  - Verified pixel-by-pixel on Apple M5 Max that Halide's handwritten Metal
    schedule in `apps/camera_pipe/camera_pipe_generator.cpp` relies on
    `processed.bound(x, 0, (out_width / 2) * 2)` (`interface_facts=on`). Under
    `--interface-facts off`, Halide's bounds inference on the manual schedule's
    `ShiftInwards` split expands `t4777` to `1300` threads in X (`1300 x 14 =
    18,200 > 1024` Metal max threads/threadgroup), causing Metal to reject
    `_kernel_processed` as a no-op (leaving all-zero output while only timing
    `curve`/`f26`/`sharpen_strength_x32` at `0.164 ms`).
  - Under `--interface-facts both` on Apple M5 Max (`25 s`, 4 ABBA rounds),
    the working manual schedule (`manual_facts`, 15.1M non-zero pixels) runs at
    **`0.383 ms`** vs PGAS **`0.479 ms`** (**0.80x of real manual**, 1.51x vs
    `888722eed`, 100% bit-exact). Against working handwritten Metal schedules
    across all 17 apps, PGAS is now **`>= 0.80x` on all 17/17 apps** (effective
    17-app Metal GeoMean **~1.70x** vs working handwritten).
  - Verified 9/9 `ctest -L profile_guided` (102/102 unit tests, 205/205
    round-trip schedules, 70/70 golden snapshots); CPU `interpolate` improved to
    `0.86x` manual (`1.611 ms` vs `1.385 ms`) and `camera_pipe` CPU held at
    `0.77x` (`0.948 ms`, 1.45x vs `888722eed`).

### 5.31 Wave 9: CPU Update-Stage Narrow SIMD Widening, Same-Anchor `.in()` Pruning, Subgraph Y-Phase Unrolling, SME2 Work Guard & GPUShared Thread Resync

- **CPU improvements (`1.132x → 1.150x` vs manual; 9/17 wins; worst-case tail `0.781x → 0.816x`)**:
  - `synthesis/ReductionCPU.cpp`: Applied `enable_narrow_simd_widening`
    (`elem_bytes / node.min_ast_elem_bytes`) to CPU reduction update stages in
    `split_cpu_reduction_pure_axes`, matching Stage 0 widening so `uint8`→`uint16`
    update loops (`compositing` `blended.update(0)`) vectorize at full narrow
    SIMD width (`16`-wide instead of `8`-wide).
  - `tactics/StageOperand.cpp` & `synthesis/Legality.cpp`: Pruned redundant
    non-`Register` CPU `WrapEdge` (`.in()`) copies when the producer is already
    `ComputeAt` at the exact same `(anchor_func, compute_at_var)` loop
    (eliminating the wasted scanline-to-scanline `blended.in(output)` copy on
    `compositing`).
  - `synthesis/CandidateConfig.h`, `synthesis/Candidates.cpp`,
    `synthesis/TilingCPU.cpp`, `pruner/Pruner.cpp`: Propagated 2D 1-tap modular
    phase periods (`sg_phase_x >= 2 && sg_phase_y >= 2`, excluding multi-tap
    bilinear upsamplers) into a dedicated `CPUCandidateConfig::phase_y` seed
    with its own `+py` CPU diversity suffix in `Pruner.cpp`, and guarded
    `pg_yio`/`pg_yii` phase unrolling on `dy.extent_est >= 2 * ty_used`.
    Unlocks full-scanline `fold_storage(y, 4)` sliding windows on `camera_pipe`
    CPU (`0.905 → 0.891 ms`, `0.82x` manual; `0.832 ms` isolated) without
    disturbing `interpolate` (`0.83x`).
  - `tactics/TileReduction.cpp`: Guarded `propose_sme_streaming_move` on
    `vec_dim_ext >= sme_lanes` and `stage_work_ops >= min_parallel_work_ops` so
    tiny setup LUTs/matrices (`curve`, `f26`) avoid Apple M5 Max SME2
    `smstart`/`smstop` coprocessor transition latency.
  - `tactics/TuneLoops.cpp`: Preserved exact full-extent small-channel unrolls
    (`extent_est == factor <= specialize_max_const_extent`) against partial
    non-divisor unroll mutations (`c = 3 → 2`, `c = 4 → 2` with `GuardWithIf`).
- **GPU improvements (`tactics/TacticHelpers.{h,cpp}`, `tactics/TuneLoops.cpp`)**:
  - Extracted `resync_gpu_shared_children` and propagated `use_gpu_lanes` in
    `retile_attached_gpu_shared` so whenever `TuneLoops` resizes a GPU
    `ComputeRoot` host's tile or unroll factor, nested `GPUShared` producers
    re-tile their cooperative `(bx, by)` thread shapes to match the host block
    instead of leaving warps idle.
- **Full 17-app Apple M5 Max results (25 s budget, 4 ABBA rounds, interface facts off)**:
  - **CPU**: **1.150x** vs manual (up from **1.132x**; **9/17 wins**, 15/17
    `>= 0.91x`, worst-case tail lifted **`0.781x → 0.816x`**). Highlights:
    `compositing` `0.203 ms` (`0.95x`, up from `0.88x`), `camera_pipe`
    `0.891 ms` (`0.82x`, up from `0.78x`), `bgu` `4.272 ms` (**1.25x**),
    `nl_means` `38.141 ms` (**1.09x**), `hist` `0.484 ms` (**1.08x**),
    `bilateral_grid` `1.485 ms` (**1.05x**), `harris` `0.435 ms` (**1.02x**),
    `local_laplacian` `4.033 ms` (**1.00x**), `max_filter` `12.973 ms`
    (**5.66x**), `iir_blur` `1.342 ms` (**1.63x**), `simple_blur` `0.431 ms`
    (**1.49x**).
  - **Metal**: **1.604x** raw vs manual (**~1.69x** vs working handwritten
    `camera_pipe`; **11/17 wins**; all 17/17 `>= 0.80x` of working manual).
    Highlights: `lens_blur` `0.513 ms` (**1.21x**, up from `0.93x`),
    `stencil_chain` `1.302 ms` (**1.00x**), `hist` `0.459 ms` (**2.04x**),
    `bgu` `0.625 ms` (**1.87x**), `interpolate` `0.415 ms` (**1.63x**),
    `max_filter` `4.975 ms` (**1.49x**), `local_laplacian` `1.033 ms`
    (**1.28x**), `unsharp` `0.361 ms` (**1.06x**), `conv_layer` `1.411 ms`
    (**6.63x**), `iir_blur` `2.229 ms` (**7.06x**), `depthwise_separable_conv`
    `0.020 ms` (**9.14x**).
  - Verified 9/9 `ctest -L profile_guided` (102/102 unit tests, 205/205
    round-trip schedules, 70/70 golden snapshots).

### 5.32 Wave 10: Phase-4 Bottleneck Inlining, Row-Interleaved `(x, c, y)` TLB Accounting & Deep-Shared-Register GPU Archetype

- **Modular, zero-heuristic improvements (3 files, ~50 LOC)**:
  - `tactics/PlaceFunc.cpp`: Added `propose_bottleneck_inline` to Phase 4 CEGAR
    so any profiled bottleneck producer that is pure, unanchored, within
    `inline_max_fanout`, and bounded by `alu <= max_inlined_ast_ops` and
    `alu * stencil_area <= 2 * max_inlined_ast_ops` (preventing 2D multi-tap
    AST blowup on patch stencils like `nl_means`) is empirically benchmarked
    for inlining and accepted only when strictly faster on hardware. Unlocks
    `unsharp_y` inlining on `camera_pipe` CPU (`0.82x → 0.84x`), `blur_x`
    inlining on `simple_blur` CPU (`1.49x → 1.72x`), and redundant barrier
    elimination on `harris` Metal (`0.80x → 0.97x`, `0.370 → 0.303 ms`) and
    `camera_pipe` Metal (`0.521 → 0.477 ms`, `0.81x` working manual).
  - `pruner/Capacity.cpp`: Treated row-interleaved `(x, c, y)` storage
    (`storage_order[1] == c_var`) as 1 contiguous active plane
    (`y` stride = `w * c_ext`) rather than `c_ext` separate planar image
    planes, eliminating the `c_ext×` TLB overestimate on Wave 6 `(x, c, y)`
    CPU roots.
  - `pruner/Pruner.cpp`: Distinguished `gpu_multi_kernel_deep_shared_reg`
    (`num_gpu_shared > num_internal_root && num_gpu_reg > 0`) from pure
    `gpu_multi_kernel_deep_shared` so register-fused 2-kernel GPU schedules
    (`nl_means` `non_local_means_sum` + `sum_2` in `Register`, `sum_1`/`sum`
    in `GPUShared`) are never evicted by unfolded `ComputeRoot` cones under
    high-bandwidth Metal profiles (`nl_means` Metal `0.83x → 0.97x`).
- **Full 17-app Apple M5 Max results (25 s budget, 4 ABBA rounds, interface facts off)**:
  - **Metal (new all-time high)**: **1.626x** raw vs manual (**~1.71x** vs
    working handwritten `camera_pipe`; **11/17 wins**; **all 16/16
    working-manual Metal apps `>= 0.96x`**!). Highlights: `harris` `0.303 ms`
    (`0.97x`, up from `0.80x`), `nl_means` `12.828 ms` (`0.97x`, up from
    `0.83x`), `bilateral_grid` `0.280 ms` (**1.15x**, up from `0.99x`),
    `compositing` `0.263 ms` (**2.73x**, up from `2.36x`), `camera_pipe`
    `0.477 ms` (`0.81x` working manual), `lens_blur` `0.545 ms` (`0.99x`),
    `cuda_mat_mul` `0.465 ms` (`0.96x`), `stencil_chain` `1.369 ms` (`0.96x`),
    `unsharp` `0.349 ms` (**1.03x**), `local_laplacian` `1.056 ms` (**1.26x**),
    `max_filter` `5.078 ms` (**1.45x**), `interpolate` `0.417 ms` (**1.62x**),
    `hist` `0.524 ms` (**1.73x**), `bgu` `0.629 ms` (**1.86x**), `conv_layer`
    `1.390 ms` (**6.64x**), `iir_blur` `2.240 ms` (**7.04x**),
    `depthwise_separable_conv` `0.020 ms` (**8.98x**).
  - **CPU (new all-time worst-case tail)**: **1.138x** vs manual (7/17 wins;
    **all 17/17 CPU apps `>= 0.840x`**, lifting worst-case tail from `0.816x`
    to **`0.840x`**). Highlights: `simple_blur` `0.382 ms` (**1.72x**, up from
    `1.49x`), `compositing` `0.199 ms` (`0.98x`, up from `0.95x`),
    `camera_pipe` `0.845 ms` (`0.84x`, up from `0.82x`), `interpolate`
    `1.597 ms` (`0.84x`), `bilateral_grid` `1.422 ms` (**1.06x**), `hist`
    `0.482 ms` (**1.10x**), `iir_blur` `1.333 ms` (**1.63x**), `max_filter`
    `13.048 ms` (**5.64x**).
  - Verified 9/9 `ctest -L profile_guided` (102/102 unit tests, 206/206
    round-trip schedules, 70/70 golden snapshots).

### 5.33 Wave 11: Exact Core-Grid Chunked Chains, `InwardFusion` Stack Promotion & Size-Aware Isolated Screening

- **Modular CPU & search improvements**:
  - `tactics/FuseSubgraph.cpp`: Extracted `choose_balanced_tile_grid(target_tasks, w, h, min_tile_x)`
    to factor `p_cores` and `2 * p_cores` into exact 2D task grids minimizing
    perimeter halo (`gx / w + gy / h`) inside `propose_chunked_stencil_chain`
    (e.g. `3x6 = 18` tasks on 18-core M5 Max instead of `5x4 = 20`, eliminating
    the 16-core idle tail wave). Flipped `stencil_chain` CPU from `0.90x`
    (`5.195 ms`) to **`1.09x` win (`4.401 ms` vs `4.824 ms`, +18% faster)**.
  - `tactics/PlaceFunc.cpp`: Promoted `PlaceFunc:InwardFusion` targets whose
    shrunk footprint fits `MemoryTierId::CPUStack` directly to
    `MemoryType::Stack` (`hoist_storage = false`) instead of leaving small
    nested buffers heap-allocated (`depthwise_separable_conv` CPU `0.88x →
    0.93x`, `0.173 → 0.161 ms`).
  - `Config.h`, `configs/default_config.json`, `search/Search.cpp`: Raised
    `isolated_candidates_per_subgraph` from `6` to `8` for small subgraphs
    (`func_indices.size() <= iso_k_cap`) while keeping larger subgraphs capped
    at `6` (or `4` on `large_dag`) so fast-compiling subgraphs screen more
    diverse archetypes in parallel without stealing Phase 4 budget from large
    subgraphs (`lens_blur` CPU `0.92x → 0.99x`, `1.279 → 1.191 ms`).
- **Full 17-app Apple M5 Max CPU results (25 s budget, 4 ABBA rounds, interface facts off)**:
  - **CPU (new all-time high)**: **1.162x** vs manual (up from **1.150x** in
    Wave 9 / **1.138x** in Wave 10; **8/17 wins**, **15/17 `>= 0.90x`**, worst-case
    tail **`0.826x`**). Highlights: `stencil_chain` `4.401 ms` (**1.09x**, up
    from `0.90x`), `lens_blur` `1.191 ms` (`0.99x`, up from `0.92x`), `hist`
    `0.451 ms` (**1.14x**), `harris` `0.435 ms` (**1.03x**),
    `depthwise_separable_conv` `0.161 ms` (`0.93x`, up from `0.88x`), `bgu`
    `4.300 ms` (**1.23x**), `bilateral_grid` `1.456 ms` (**1.06x**),
    `local_laplacian` `4.025 ms` (**1.00x**), `iir_blur` `1.345 ms` (**1.62x**),
    `simple_blur` `0.395 ms` (**1.64x**), `max_filter` `13.049 ms` (**5.72x**).
  - **Metal spot-check** (`bgu`, `interpolate`, `lens_blur`, `local_laplacian`):
    zero regressions (`local_laplacian` improved to **1.29x**, `1.031 ms`;
    `bgu 1.83x`, `interpolate 1.61x`, `lens_blur 0.550 ms`).
  - Verified 9/9 `ctest -L profile_guided` (102/102 unit tests, 206/206
    round-trip schedules, 70/70 golden snapshots, 0 golden diffs).

### 5.34 Wave 12: Tile-Overlap Micro-Tile Scoring, Expanded GPU Block-Register GEMM Tiles & 64×16 CPU Seed

- **Modular synthesis & tactic improvements (3 files, zero hardcoded policy literals)**:
  - `synthesis/TensorTiler.{h,cpp}` & `tactics/TileReduction.cpp`: Weighted
    `synthesize_cpu_register_micro_tiles` by exact spatial tile-overlap
    efficiency `eff_x * eff_y = (ext_x / ceil_mult(ext_x, ux)) * (ext_y /
    ceil_mult(ext_y, uy))` so exact spatial divisors (e.g. `ux = 5` on
    `conv_layer` `W = 100`) rank into top contraction micro-tiles (`conv_layer`
    CPU `0.95x → 0.97x`).
  - `tactics/TileReduction.cpp`: Derived GPU `BlockRegisterAccumulator`
    accumulator cap from `gpu_thread_local_max_bytes / elem_bytes` (up to 64
    float32 accumulators on Metal instead of capping at 16), synthesized up to
    4 register tile shapes, and tested `2 * rvar_stage_chunk_size` (`32`)
    reduction chunks alongside `16`. Flipped `cuda_mat_mul` Metal from `0.96x`
    (`0.465 ms`) to **`1.04x` win (`0.424 ms` vs `0.441 ms`)**.
  - `synthesis/Candidates.cpp`: Added the `2 * l1_tx × 16` (`64×16`) CPU 2D
    tile seed when `rep_ext_x >= 4 * l1_tx`, moving `nl_means` CPU's low-halo
    `64×16` tile directly into Phase 2 (`nl_means` CPU `0.90x → 1.11x`,
    `45.28 → 36.51 ms`, +24% faster).
- **Full 17-app Apple M5 Max results (25 s budget, 4 ABBA rounds, interface facts off)**:
  - **CPU (10/17 wins, new worst-case tail `0.846x`)**: **1.161x** vs manual
    (**10/17 wins**, **13/17 `>= 0.97x`**, **all 17/17 `>= 0.846x`**).
    Highlights: `nl_means` `36.511 ms` (**1.11x**, up from `0.90x`),
    `simple_blur` `0.369 ms` (**1.77x**), `camera_pipe` `0.820 ms` (`0.87x`,
    min `0.781 ms`), `stencil_chain` `4.457 ms` (**1.04x**), `hist` `0.464 ms`
    (**1.14x**), `compositing` `0.200 ms` (`0.98x`), `conv_layer` `8.901 ms`
    (`0.97x`), `unsharp` `0.497 ms` (`0.99x`), `local_laplacian` `4.075 ms`
    (**1.00x**), `harris` `0.449 ms` (**1.00x**).
  - **Metal (12/17 wins, all 16 working-manual apps `>= 0.90x`)**: **1.595x**
    raw (**~1.68x** vs working handwritten `camera_pipe`). Highlights:
    `cuda_mat_mul` `0.424 ms` (**1.04x**, up from `0.96x`), `local_laplacian`
    `1.029 ms` (**1.29x**), `camera_pipe` `0.473 ms` (`0.81x` working manual),
    `bilateral_grid` `0.341 ms` (**1.03x**), `compositing` `0.264 ms`
    (**2.72x**), `unsharp` `0.372 ms` (**1.05x**), `max_filter` `5.068 ms`
    (**1.46x**), `interpolate` `0.425 ms` (**1.57x**), `hist` `0.515 ms`
    (**1.79x**), `bgu` `0.638 ms` (**1.83x**), `conv_layer` `1.406 ms`
    (**6.17x**), `iir_blur` `2.245 ms` (**6.97x**), `depthwise_separable_conv`
    `0.020 ms` (**9.05x**).
  - **Combined**: **22/34 wins/ties** across the full M5 Max CPU + Metal corpus.
  - Verified 9/9 `ctest -L profile_guided` (102/102 unit tests, 206/206
    round-trip schedules, 70/70 golden snapshots).

### 5.35 Wave 13: Contiguous CPU Contraction `RVar` Unrolling, Wide-Image `64×16` Guard & Clean-`AllRoot` GPU Chain Staging

- **Surgical fixes (3 files, ~25 LOC, zero hardcoded policy literals)**:
  - `synthesis/TensorTiler.cpp`: When a CPU channel-first contraction has no
    non-wrapper `RVar`-bound intermediate `Func` (`!has_nonwrapper_rvar_prod`)
    and fits the register file (`ud * ux * uy + ud + 2 <= num_vec_regs`,
    replacing the hardcoded `<= 20` cap), unrolled the dominant `RVar` directly
    by 2 (`pg_rio`/`pg_rii`) inside outer spatial filter `RVar`s without
    splitting an unnecessary outer `pg_ro` loop. Keeps `filter`/`input`
    streaming sequentially across all 128 channels and lifts `conv_layer` CPU
    from `0.97x` to **`1.00x`** (`8.817 vs 8.796 ms`) and
    `depthwise_separable_conv` CPU from `0.89x` to **`0.96x`**.
  - `synthesis/Candidates.cpp`: Raised the `2 * l1_tx × 16` (`64×16`) CPU tile
    seed width guard to `rep_ext_x >= 16 * l1_tx` (`>= 512`), keeping
    `nl_means` CPU at **`1.11x`** (`36.17 ms`) while preventing `64×16` from
    evicting `32×16` on narrow outputs (`lens_blur` CPU `0.86x → 0.96x`).
  - `tactics/StageOperand.cpp`: Restricted `propose_gpu_chain_shared_staging`
    to clean `AllRoot` chains (skipping subgraphs with partially fused
    `GPUShared` stages that left edges unstaged and evicted the full 31-edge
    chain). Restored `stencil_chain` Metal from `0.90x` (`1.449 ms`) to
    **`1.00x` (`1.302 ms` vs `1.296 ms`)**.
- **Full 17-app Apple M5 Max results (25 s budget, 4 ABBA rounds, interface facts off)**:
  - **CPU (new all-time record)**: **1.170x** vs manual (up from **1.161x**;
    **16/17 apps `>= 0.90x`**, **14/17 `>= 0.96x`**, **new worst-case tail
    `0.849x`**). Highlights: `conv_layer` `8.817 ms` (**1.00x**),
    `compositing` `0.201 ms` (`0.99x`), `camera_pipe` `0.813 ms` (`0.90x`,
    min `0.784 ms`), `depthwise_separable_conv` `0.160 ms` (`0.96x`),
    `lens_blur` `1.218 ms` (`0.96x`, up from `0.86x`), `nl_means` `36.171 ms`
    (**1.11x**), `stencil_chain` `4.505 ms` (**1.05x**), `hist` `0.466 ms`
    (**1.16x**), `iir_blur` `1.315 ms` (**1.67x**), `simple_blur` `0.379 ms`
    (**1.73x**), `max_filter` `14.335 ms` (**5.10x**).
  - **Metal (new all-time record)**: **1.636x** raw vs manual (**~1.72x** vs
    working handwritten `camera_pipe`; **12/17 wins**; **all 16 working-manual
    apps `>= 0.93x`**!). Highlights: `stencil_chain` `1.302 ms` (**1.00x**, up
    from `0.90x`), `cuda_mat_mul` `0.429 ms` (**1.03x**), `unsharp` `0.352 ms`
    (**1.09x**), `bilateral_grid` `0.287 ms` (**1.12x**), `local_laplacian`
    `1.034 ms` (**1.29x**), `max_filter` `4.975 ms` (**1.49x**), `interpolate`
    `0.423 ms` (**1.58x**), `bgu` `0.638 ms` (**1.84x**), `hist` `0.469 ms`
    (**1.99x**), `compositing` `0.263 ms` (**2.73x**), `conv_layer` `1.416 ms`
    (**6.03x**), `iir_blur` `2.238 ms` (**7.04x**), `depthwise_separable_conv`
    `0.020 ms` (**9.25x**).
  - Verified 9/9 `ctest -L profile_guided` (102/102 unit tests, 206/206
    round-trip schedules, 70/70 golden snapshots).

### 5.36 Wave 14: SME2 Point-Count Guard & `TileReduction` Modularity Refactor

- **Fix & refactor (`tactics/TileReduction.cpp`, 0 golden diffs)**:
  - Tightened `propose_sme_streaming_move` from `total_points >=
    min_parallel_work_ops / stage_ops` to `total_points >=
    min_parallel_work_ops`, preventing tiny transcendental 1D setup LUTs (e.g.
    `camera_pipe` `curve`, 1,024 elements with `pow()`) from incurring Apple M5
    Max SME2 `smstart`/`smstop` transition latency (`camera_pipe` CPU hit
    **`0.91x`** in full sweep and **`0.94x`** / `0.731 ms` isolated).
  - Extracted `stage_gpu_contraction_operands_in_shared` out of
    `propose_block_register_accumulator`, cutting the method from ~290 lines
    (6 indentation levels) to ~100 lines with byte-identical behavior across
    all 70 golden snapshots.
- **Full 17-app Apple M5 Max CPU results (25 s budget, 4 ABBA rounds, interface facts off)**:
  - **CPU**: **1.156x** vs manual (**9/17 wins**, **16/17 `>= 0.90x`**, **14/17
    `>= 0.96x`**, worst-case tail **`0.849x`**). Highlights: `camera_pipe`
    `0.811 ms` (`0.91x`, min `0.784 ms`; `0.731 ms` / `0.94x` isolated),
    `nl_means` `36.978 ms` (**1.24x**), `lens_blur` `1.281 ms` (**1.01x**),
    `conv_layer` `8.922 ms` (**1.00x**), `stencil_chain` `4.779 ms`
    (**1.04x**), `local_laplacian` `4.364 ms` (`0.99x`), `unsharp` `0.580 ms`
    (`0.98x`), `compositing` `0.206 ms` (`0.97x`), `depthwise_separable_conv`
    `0.169 ms` (`0.96x`).
  - **Metal**: Unchanged (**1.636x** raw / **~1.72x** working manual, **12/17
    wins**, all 16 working-manual apps `>= 0.93x`, 0 golden diffs).
  - Verified 9/9 `ctest -L profile_guided` (102/102 unit tests, 206/206
    round-trip schedules, 70/70 golden snapshots, 0 golden diffs).

### 5.37 Wave 15: Aligned `(x, c, y)` CPU Pyramid Octave Layout & `FuseSubgraph` GPU-Lattice Refactor

- **Fix & refactor (2 implementation files + 1 unit test, 0 golden diffs)**:
  - `tactics/SchedulePyramid.cpp`: Fixed `propose_cpu_pyramid_octave_layout`
    from pixel-interleaved `(c, x, y)` (which turned `vectorize(x)` into strided
    gathers/scatters and used a hardcoded `<= 16` bound) to unit-stride
    row-interleaved `(x, c, y)` bounded by `small_rvar_unroll_product_cap`.
    Added `is_channel_outer_in_cpu_stage` and `reanchor_attached_cpu_children`
    so 3D `pyramid_octave >= 1` CPU roots whose channel axis was fused/outer
    (e.g. `interpolate` `downsampled_1`/`downsampled_2`, `bgu` octaves) jointly
    move `c` inside `y` with `(x, c, y)` storage, re-anchor attached producers
    and `clone_in` stagings without false sharing, and clear stale
    `fold_storage` factors after re-anchoring. Updated
    `phase2_pyramid_octave_rvar_cone_and_cascaded_chain` in
    `units/tactics_test.cpp` to assert `(x, c, y)` storage order.
  - `tactics/FuseSubgraph.cpp`: Extracted `try_fuse_gpu_producer_in_lattice`
    out of `sweep_subgraph_lattice` (~450 → ~330 lines, 0 golden diffs).
- **Full 17-app Apple M5 Max CPU results (25 s budget, 4 ABBA rounds, interface facts off)**:
  - **CPU (all-time record GeoMean & worst-case tail)**: **1.186x** vs manual
    (**9/17 wins**, **all 17/17 apps `>= 0.914x`**, **16/17 `>= 0.94x`**;
    previous best `1.170x` / `0.849x` tail). Highlights: `bgu` `3.942 ms`
    (**1.32x**, up from `1.17x`), `interpolate` `1.526 ms` (`0.96x`, up from
    `0.85x` — eliminated the last sub-0.90x CPU app), `unsharp` `0.514 ms`
    (**1.05x**, up from `0.98x`), `harris` `0.513 ms` (`0.95x`, up from
    `0.90x`), `nl_means` `35.038 ms` (**1.27x**), `max_filter` `13.870 ms`
    (**5.25x**), `iir_blur` `1.393 ms` (**1.56x**), `simple_blur` `0.465 ms`
    (**1.49x**), `hist` `0.459 ms` (**1.16x**), `stencil_chain` `4.556 ms`
    (**1.06x**), `bilateral_grid` `1.460 ms` (**1.05x**), `conv_layer`
    `8.404 ms` (`0.99x`), `lens_blur` `1.243 ms` (`0.97x`), `camera_pipe`
    `0.789 ms` (`0.91x`, min `0.752 ms`).
  - **Metal**: Unchanged (**1.636x** raw / **~1.72x** working manual, **12/17
    wins**, all 16 working-manual apps `>= 0.93x`, 0 golden diffs). Across the
    combined 33 working-manual CPU + Metal benchmarks, **all 33/33 are now
    `>= 0.91x`**.
  - Verified 9/9 `ctest -L profile_guided` (102/102 unit tests, 206/206
    round-trip schedules, 70/70 golden snapshots, 0 golden diffs).

### 5.38 Full Windows Ryzen 9 5950X CPU & RTX 3070 Ti CUDA Sweeps (Post-Wave 15, `d568db407`)

- **Build & test verification (Windows MSVC 19.51, Ninja Release, `WITH_SERIALIZATION=ON`)**:
  - Verified **10/10** `ctest --test-dir build -L profile_guided` passing in
    347.8 s (`profile_guided_demo_rungen`, `profile_guided_roundtrip_rungen`,
    `profile_guided_test_units`, `profile_guided_test_units_host_perf`,
    `profile_guided_test_end_to_end`, `profile_guided_test_fuzz`,
    `profile_guided_test_gpu`, `profile_guided_test_py`,
    `profile_guided_test_golden`, `profile_guided_test_schedule_roundtrip` with
    206/206 emitted `.schedule.h` headers and 70/70 golden snapshots).
- **Full 17-app Ryzen 9 5950X CPU sweep (`--target host`, `--budget-sec 30`, `--repeats 4`, `--interface-facts off`)**:
  - **Completion**: **17/17** PGAS, 17/17 Manual.
  - **GeoMean vs Handwritten**: **0.849x** (up from **0.825x** in §5.18;
    **10/17 wins**, worst-case tail `0.267x`). Strong gains over §5.18 on
    `harris` (`0.82x → 1.76x`), `depthwise_separable_conv` (`0.33x → 1.04x`),
    `conv_layer` (`0.83x → 1.06x`), `interpolate` (`0.80x → 1.01x`),
    `stencil_chain` (`0.89x → 1.01x`), `bilateral_grid` (`0.56x → 0.74x`),
    `camera_pipe` (`0.36x → 0.64x`), and `lens_blur` (`0.37x → 0.46x`).

  | App                        | Manual (ms) | PGAS (ms) | PGAS vs Manual (range) | Cold Tune (s) | Warm Hit (ms) |
  | :------------------------- | ----------: | --------: | ---------------------: | ------------: | ------------: |
  | `bgu`                      |      10.171 |    10.099 |     1.01x (0.97–1.09) |         50.75 |           N/A |
  | `bilateral_grid`           |       3.512 |     4.752 |     0.74x (0.69–0.76) |         32.17 |        1422.9 |
  | `camera_pipe`              |       0.919 |     1.441 |     0.64x (0.59–0.65) |         34.46 |        2706.6 |
  | `compositing`              |       0.288 |     1.019 |     0.28x (0.27–0.30) |         59.41 |        2433.7 |
  | `conv_layer`               |      24.758 |    23.102 |     1.06x (0.96–1.11) |         11.06 |         208.4 |
  | `depthwise_separable_conv` |       0.177 |     0.175 |     1.04x (0.96–1.06) |         32.02 |        1474.9 |
  | `harris`                   |       1.465 |     0.844 |     1.76x (1.67–1.88) |         29.90 |        1036.1 |
  | `hist`                     |       1.721 |     1.427 |     1.23x (1.16–1.26) |         29.31 |         568.1 |
  | `iir_blur`                 |      17.374 |    16.099 |     1.14x (0.96–1.17) |         30.68 |         475.9 |
  | `interpolate`              |      10.393 |    10.606 |     1.01x (0.94–1.13) |         49.74 |           N/A |
  | `lens_blur`                |       6.893 |    14.651 |     0.46x (0.44–0.53) |         73.09 |           N/A |
  | `local_laplacian`          |      24.669 |    26.843 |     0.92x (0.88–0.94) |         67.18 |           N/A |
  | `max_filter`               |     102.338 |    67.520 |     1.51x (1.50–1.55) |         42.63 |        3023.7 |
  | `nl_means`                 |      45.363 |   170.873 |     0.27x (0.26–0.27) |         37.42 |           N/A |
  | `simple_blur`              |       5.086 |     4.586 |     1.12x (1.08–1.14) |         25.90 |        1024.5 |
  | `stencil_chain`            |       6.095 |     6.048 |     1.01x (0.99–1.06) |         27.29 |        1444.3 |
  | `unsharp`                  |       3.421 |     4.033 |     0.85x (0.84–0.92) |         29.99 |        1119.5 |

- **Full 17-app RTX 3070 Ti CUDA sweep (`--target host-cuda-cuda_capability_80`, `--budget-sec 30`, `--repeats 4`, `--interface-facts off`)**:
  - **Completion**: **17/17** PGAS, 16/17 Manual (manual `camera_pipe` fails
    `cuLaunchKernel` with `CUDA_ERROR_INVALID_VALUE` when `interface_facts=off`;
    PGAS succeeds at `0.741 ms`).
  - **GeoMean vs Handwritten**: **0.882x** across the 16 working-manual apps
    (up from **0.850x** in §5.11 and **0.597x** pre-§5.18; **5/16 wins**,
    worst-case tail `0.372x`). Major gains over §5.11 on `compositing`
    (`3.28x → 4.22x`), `lens_blur` (`0.53x → 0.88x`), `nl_means`
    (`0.49x → 0.72x`), `hist` (`0.97x → 1.18x`), `interpolate`
    (`0.41x → 0.57x`), and `unsharp` (`0.85x → 0.93x`).

  | App                        | Manual (ms) | PGAS (ms) | PGAS vs Manual (range) | Cold Tune (s) | Warm Hit (ms) |
  | :------------------------- | ----------: | --------: | ---------------------: | ------------: | ------------: |
  | `bgu`                      |       0.598 |     0.587 |     1.02x (1.01–1.03) |         35.98 |        4904.8 |
  | `bilateral_grid`           |       0.288 |     0.230 |     1.25x (1.24–1.37) |         33.44 |        1912.7 |
  | `camera_pipe`              |        FAIL |     0.741 |                    N/A |         34.39 |        3218.1 |
  | `compositing`              |       0.482 |     0.114 |     4.22x (3.85–4.34) |         29.38 |         686.7 |
  | `conv_layer`               |       1.002 |     1.248 |     0.81x (0.77–0.82) |         29.23 |        1040.5 |
  | `cuda_mat_mul`             |       0.190 |     0.238 |     0.80x (0.79–0.88) |         30.88 |        2133.3 |
  | `depthwise_separable_conv` |       0.047 |     0.125 |     0.37x (0.36–0.60) |         31.23 |        1329.8 |
  | `harris`                   |       0.127 |     0.234 |     0.54x (0.54–0.54) |         31.14 |         776.3 |
  | `hist`                     |       0.334 |     0.283 |     1.18x (0.82–1.22) |         32.81 |         795.3 |
  | `iir_blur`                 |       2.187 |     1.368 |     1.60x (1.60–1.61) |         30.09 |         516.8 |
  | `interpolate`              |       0.542 |     0.952 |     0.57x (0.57–0.57) |         42.07 |           N/A |
  | `lens_blur`                |       0.470 |     0.546 |     0.88x (0.82–0.92) |         66.34 |           N/A |
  | `local_laplacian`          |       1.283 |     1.818 |     0.71x (0.70–0.71) |         45.66 |           N/A |
  | `max_filter`               |       6.986 |     8.644 |     0.81x (0.80–0.81) |         32.60 |        1284.2 |
  | `nl_means`                 |      10.447 |    14.486 |     0.72x (0.72–0.73) |         38.29 |        1681.1 |
  | `stencil_chain`            |       1.411 |     2.685 |     0.53x (0.52–0.53) |         39.22 |           N/A |
  | `unsharp`                  |       0.222 |     0.238 |     0.93x (0.93–0.94) |         33.08 |        1401.8 |

- **Wave 16 action items identified from emitted `.schedule.h` diagnostics**:
  1. **`nl_means` CPU (`0.27x`)**: `sum` (`740.6 MB`) remained at `compute_root()`
     instead of fusing into the sliding-window ring under `non_local_means`
     (`49%` of profiled runtime, only 7 candidates compiled in 30 s).
  2. **`compositing` CPU (`0.28x`)**: `blended.update(0)` unrolled both `r29_x`
     (5) and `r29_y` (5) alongside `StageOperand:RVarSlice`, inflating compile
     time to `59.4 s` (`5` candidates evaluated).
  3. **`stencil_chain` CUDA (`0.53x`)**: `mode=budget_fallback` shipped an
     unmeasured rank-0 `StageOperand:ChainDoubleStageRegister` schedule with a
     `30x6 = 180`-thread block (not a 32-thread warp multiple).
  4. **`harris` CUDA (`0.54x`)**: `gray` (`15.0 MB`, `58%` of runtime) stayed at
     `compute_root()` with non-power-of-two `align_storage(x, 20)` on
     `input_im.in(gray)` instead of fusing into `GPUShared` inside `output`.

### 5.39 Wave 16: Hardware-Parametric Cross-Arch Physics, Legality Fixes & Compile-Rate Budgeting

- **Zero changes to `Config.{h,cpp}` / `configs/default_config.json`** — every
  fix derives from `HardwareModel`/`HardwareProfile` physics or live measured
  compile rates so ARM64 and Metal defaults remain untouched:
  - `hardware/Model.{h,cpp}` + `synthesis/ReductionCPU.cpp`: Added
    `compute_cpu_narrow_simd_mult`, bounding narrow-SIMD widening on heavily
    unrolled/mux-folded CPU `RVar` updates by `max_acc_regs / (min_live_values
    * promo_regs)`. Preserves `2x` widening on 32-reg ARM64 NEON / AVX-512 and
    non-unrolled `gemm_i8`/`gemm_f16`, while capping 16-reg AVX2 `compositing`
    `blended.update(0)` to `16` lanes (cutting compile time `18.6 s → 9.0 s`).
  - `hardware/Profile.{h,cpp}` + `pruner/Capacity.cpp`: Added
    `GPUInfo::max_threadgroup_dim_z = 64` and per-kernel-stage combined
    `(max_tx * max_ty * max_tz)` GPU threadgroup validation (keeping distinct
    stages of multi-stage `ComputeRoot` Funcs as separate kernels while
    combining nested `ComputeAt` stages and `WrapEdge` wrappers). Checked in
    probed [`targets/amd_ryzen9_5950x.json`](../targets/amd_ryzen9_5950x.json)
    and [`targets/nvidia_rtx3070ti_cuda.json`](../targets/nvidia_rtx3070ti_cuda.json).
  - `synthesis/Legality.cpp` + `tactics/StageOperand.cpp` +
    `tactics/TacticHelpers.cpp`: Dropped stale `bound_extents` when a producer
    has nested/indirect read sites outside its `compute_at` host (fixing
    `nl_means` `sum$1` lowering failures); validated `SplitCone` consumer
    nesting in `sanitize_virtual_node` (fixing `unsharp` `gray_clone_in_blur_y$0`
    failures); required true cross-thread spatial/RVar reuse in GPU
    `StageOperand:EdgeOperand` (stopping zero-reuse RGB channel staging
    `input_im(x,y,0..2) -> gray` that pinned `harris` `gray` at `ComputeRoot`);
    restricted non-power-of-two `align_storage` on `WrapEdge` to vectorized
    panels; and added an additive warp-aligned `(load_bx, eff_by)` sibling
    alongside halo-shrunk `ChainSharedStaging` when `(eff_bx * eff_by) % warp != 0`.
  - `tactics/FuseSubgraph.cpp` + `synthesis/TilingCPU.cpp` +
    `schedule/Directives.cpp`: Added single-row (`rbox[1] <= 1`) L2 fallback
    fusing `nl_means` `sum` (`740.6 MB → 13.4 KB` at `non_local_means.pg_yi`);
    added 3-dim outer parallel fusion when `two_dim_tasks < eff_threads`
    (`bilateral_grid` `blury` 24 vs 32 SMT threads); and deduplicated
    `CUDAMaxRegisters` emission in `Directives.cpp`.
  - `search/Search.cpp`: Added online `observed_sec_per_func` compile-rate
    budgeting in `screen_isolated_subgraphs` (aborting doomed isolated batches
    on slow-compile hosts, guaranteeing whole-pipeline `graft_budget` when
    `!has_measured_best`, and trimming to top-2 lean grafts under severe
    compile contention so `stencil_chain` CUDA compiles its fused graft instead
    of timing out).
- **Paired ABBA verification vs Wave 15 (`d568db407`, 30 s budget, 4 rounds, `interface_facts=off`)**:
  - **Ryzen 9 5950X CPU**: **`compositing` 3.402x** (`1.051 → 0.304 ms`,
    **0.94x** manual), **`lens_blur` 1.076x** (`15.223 → 14.189 ms`),
    **`unsharp` 1.073x** (`3.520 → 3.291 ms`, **0.95x** manual),
    **`nl_means` 1.055x** (`185.14 → 177.25 ms`, `sum` fused to `13.4 KB`;
    Wave 17 follow-up: rank `CoupledRVarCone` into top-4 for `r92_x` fusion),
    **`bilateral_grid` 1.033x** (`4.676 → 4.498 ms`), `camera_pipe` `0.999x`.
  - **RTX 3070 Ti CUDA**: **`stencil_chain` 1.447x** (`2.626 → 1.821 ms`,
    **0.76x** manual), **`harris` 1.128x–1.768x** (`0.300 → 0.171 ms` 1-kernel
    `GPUShared` `gray` in Batch A; `0.250 → 0.233 ms` in Wave 16 AB),
    **`max_filter` 1.008x** (`8.485 → 8.417 ms`), **`cuda_mat_mul` 1.004x**
    (`0.245 → 0.232 ms`, **0.93x** manual), `depthwise_separable_conv` `1.001x`
    (`1.152x` in Batch A), `local_laplacian` `0.993x`.
- **Full 17-app Wave 16 Ryzen 9 5950X CPU sweep (`--target host`, `--budget-sec 30`, `--repeats 4`, `--interface-facts off`)**:
  - **Completion**: **17/17** PGAS, 17/17 Manual.
  - **GeoMean vs Handwritten (new Windows CPU record)**: **0.926x** (up from
    **0.849x** in §5.38 and **0.825x** in §5.18; **10/17 wins**, **13/17
    `>= 0.94x`**, **1.035x** GeoMean across the 16 non-`nl_means` apps).

  | App                        | Manual (ms) | PGAS (ms) | PGAS vs Manual (range) | Cold Tune (s) | Warm Hit (ms) |
  | :------------------------- | ----------: | --------: | ---------------------: | ------------: | ------------: |
  | `bgu`                      |      10.994 |     8.468 |     1.27x (1.24–1.31) |         70.26 |           N/A |
  | `bilateral_grid`           |       3.578 |     4.712 |     0.77x (0.75–0.80) |         32.03 |        1261.3 |
  | `camera_pipe`              |       0.872 |     1.331 |     0.65x (0.62–0.69) |         34.41 |        2635.2 |
  | `compositing`              |       0.286 |     0.303 |     0.94x (0.94–0.95) |         38.66 |        2753.0 |
  | `conv_layer`               |      24.122 |    17.838 |     1.37x (1.34–1.37) |         11.80 |         289.4 |
  | `depthwise_separable_conv` |       0.181 |     0.170 |     1.06x (1.04–1.10) |         31.19 |        1263.7 |
  | `harris`                   |       1.420 |     0.769 |     1.78x (1.61–2.09) |         30.91 |         505.6 |
  | `hist`                     |       1.732 |     1.419 |     1.22x (1.16–1.26) |         30.44 |         753.6 |
  | `iir_blur`                 |      17.835 |    16.470 |     1.07x (0.94–1.16) |         31.83 |         475.3 |
  | `interpolate`              |      10.441 |    10.285 |     1.00x (0.97–1.10) |         47.44 |           N/A |
  | `lens_blur`                |       6.965 |    15.350 |     0.45x (0.43–0.48) |         70.87 |           N/A |
  | `local_laplacian`          |      24.305 |    21.573 |     1.13x (1.08–1.16) |         66.93 |           N/A |
  | `max_filter`               |     104.099 |    72.682 |     1.41x (1.17–1.45) |         33.89 |        2741.9 |
  | `nl_means`                 |      44.504 |   273.009 |     0.16x (0.15–0.17) |         37.01 |           N/A |
  | `simple_blur`              |       4.978 |     4.206 |     1.18x (1.16–1.26) |         29.32 |        1152.8 |
  | `stencil_chain`            |       5.760 |     5.875 |     0.98x (0.97–1.02) |         27.07 |        1413.6 |
  | `unsharp`                  |       3.217 |     3.211 |     0.99x (0.98–1.02) |         33.34 |        2164.6 |

- **Full 17-app Wave 16 RTX 3070 Ti CUDA sweep (`--target host-cuda-cuda_capability_80`, `--budget-sec 30`, `--repeats 4`, `--interface-facts off`)**:
  - **Completion**: **17/17** PGAS, 16/17 Manual (handwritten `camera_pipe`
    fails `cuLaunchKernel` with `CUDA_ERROR_INVALID_VALUE`; PGAS completes in
    `0.706 ms`).
  - **GeoMean vs Handwritten (new Windows CUDA record)**: **0.902x** across the
    16 working-manual apps (up from **0.882x** in §5.38 and **0.850x** in
    §5.11; **5/16 wins**, worst-case tail `0.370x`).

  | App                        | Manual (ms) | PGAS (ms) | PGAS vs Manual (range) | Cold Tune (s) | Warm Hit (ms) |
  | :------------------------- | ----------: | --------: | ---------------------: | ------------: | ------------: |
  | `bgu`                      |       0.584 |     0.576 |     1.01x (1.01–1.02) |         36.27 |        4876.5 |
  | `bilateral_grid`           |       0.281 |     0.205 |     1.37x (1.29–1.37) |         33.08 |        1513.6 |
  | `camera_pipe`              |        FAIL |     0.706 |                    N/A |         33.23 |        2180.2 |
  | `compositing`              |       0.462 |     0.092 |     5.02x (3.73–5.23) |         29.91 |         624.6 |
  | `conv_layer`               |       0.968 |     1.290 |     0.75x (0.74–0.76) |         27.92 |         710.8 |
  | `cuda_mat_mul`             |       0.217 |     0.263 |     0.83x (0.74–0.93) |         32.93 |        2088.4 |
  | `depthwise_separable_conv` |       0.073 |     0.140 |     0.52x (0.27–0.56) |         33.52 |        1330.6 |
  | `harris`                   |       0.139 |     0.196 |     0.76x (0.63–0.78) |         31.90 |         780.8 |
  | `hist`                     |       0.318 |     0.328 |     1.04x (0.83–1.17) |         29.11 |         798.8 |
  | `iir_blur`                 |       2.143 |     1.339 |     1.60x (1.58–1.62) |         31.28 |         518.2 |
  | `interpolate`              |       0.547 |     1.476 |     0.37x (0.37–0.38) |         41.88 |           N/A |
  | `lens_blur`                |       0.476 |     0.530 |     0.87x (0.67–0.90) |         72.79 |           N/A |
  | `local_laplacian`          |       1.268 |     1.772 |     0.71x (0.71–0.74) |         48.41 |           N/A |
  | `max_filter`               |       6.830 |     8.486 |     0.80x (0.80–0.82) |         32.87 |        1303.9 |
  | `nl_means`                 |      10.215 |    12.151 |     0.84x (0.84–0.84) |         31.89 |        1933.2 |
  | `stencil_chain`            |       1.385 |     2.633 |     0.53x (0.53–0.53) |         40.03 |           N/A |
  | `unsharp`                  |       0.229 |     0.268 |     0.83x (0.76–0.98) |         31.46 |        1264.2 |

- **Tests**: Added 3 focused regression unit tests (`hardware_test.cpp`,
  `pruner_test.cpp`, `tactics_test.cpp`); verified **10/10** `ctest -L
  profile_guided` (105/105 unit tests, 70/70 golden snapshots with 0
  unintended ARM64/Metal diffs, 205/205 round-trip schedules).




