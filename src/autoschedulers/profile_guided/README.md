# Profile-Guided Autoscheduler (`PGAS`)

`Halide::ProfileGuided` (`autoschedule_profileguided`), abbreviated PGAS in
these docs, is a zero-training, hardware-parametric, profile-guided
autoscheduler for CPU and GPU Halide pipelines. Instead of offline-trained cost
models, it analyzes the pipeline once, synthesizes hardware-parametric candidate
schedules across 4 stratified decision trees, prunes them with analytical
capacity and Roofline bounds, and measures the survivors on the target in
isolated worker processes, refining measured bottlenecks while the budget lasts.

- [`docs/HOW_IT_WORKS.md`](docs/HOW_IT_WORKS.md) walks through the pipeline step
  by step.
- [`docs/DESIGN.md`](docs/DESIGN.md) explains the design decisions, pruning
  equations, schedule grammar, and evaluation criteria.
- [`docs/PROGRESS.md`](docs/PROGRESS.md) has current status, benchmark results,
  and the backlog.

## Architecture Layers

| Layer                                            | Directory & Modules                                                                                                                                                                                                                                                                                                                                                                                    | Responsibility                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| :----------------------------------------------- | :----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | :-------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| **Plugin & Config**                              | `ProfileGuided.cpp`, `Config.{h,cpp}`, `configs/default_config.json`                                                                                                                                                                                                                                                                                                                                   | Registers `ProfileGuided`, parses options (including `allowed_directives`) and `TuningConfig` (`FuncGraphConfig`, `GrammarConfig`, `PrunerConfig`, `SearchConfig`, `TacticsConfig`), and orchestrates Phases 0–5.                                                                                                                                                                                                                                                                       |
| **1. Analysis & Algebra**                        | `analysis/`: `Algebra`, `Analyzer`, `Dataflow`, `Fusion`, `Recompute`, `ProxyTrace`                                                                                                                                                                                                                                                                                                                    | Target-free `StageAlgebra` & `AccessRelation` extraction, pre-resolved `FuncId` graph adjacency, `FuncBitSet` cone/topological `GraphWalk` combinators, rule-based structural cuts, recompute-or-store marking, and the downscaled proxy trace.                                                                                                                                                                                                                                         |
| **2. Hardware Model**                            | `hardware/`: `Profile`, `Model`, `Calibration`                                                                                                                                                                                                                                                                                                                                                         | Probed or loaded `HardwareProfile`; declarative `ExecutionHierarchy`, `HardwareCapabilities` (`SIMD`, `SME2`, `CUDA WMMA`, `x86 AMX`, `Metal simdgroup_matrix`, `TransferEngineSpec`, atomics), `MemoryHierarchy`, `CostModelParams` (decoupled structural vs. probed DRAM BW), and startup JIT micro-benchmarks.                                                                                                                                                                       |
| **3. Schedule Representation**                   | `schedule/`: `Schedule`, `RealizationTree`, `Directives`, `Staging`, `Guards`, `Simulation`, `Emitter`, `Explainer`, `Cache`                                                                                                                                                                                                                                                                           | `ScheduleTree` data model, JSON v4, `for_each_effective_read_edge` semiring composition, and `Pipeline` lowering (`ScheduleExecutionLog`); canonical `RealizationTree` (`visit_realization_tree` overload-lambda visitor & lazy `ScheduleQuery`); `TargetDirectiveRegistry`; staging specs; polymorphic envelope `Guards`; `simulate_schedule` oracle (`origin_dim_mask` loop provenance); single-path `.schedule.h` `Emitter` and `Explainer`; SHA-256 disk cache.                     |
| **4. Estimates, Synthesis, Proposals & Tactics** | `estimates/`: `CostAlgebra`, `Estimates`, `Footprint`, `Roofline`; `synthesis/`: `Synthesis`, `Candidates`, `StorageGPU`, `Tiling{,CPU,GPU}`, `Reduction{,CPU,GPU}`, `TensorTiler`, `Rewrites`, `Legalize`; `proposals/`: `Proposals`, `Builders`, `{Topology,Residency,Mapping,Envelope}Proposals`; `tactics/`: `Tactics`, `TacticSupport`, `BeamSearch`, `{Topology,Residency,Mapping,Envelope}Tree` | Single-source `StageCostTerms` (`CostAlgebra`) unifying Roofline, recompute, and surrogate features; schedule-dependent `Estimates` & loop-name-free `Footprint`; `ExecutionHierarchy`-driven tiling, 3D channel-innermost contractions, MMA/GPU-staging synthesis, $O(1)$ `FuncBitSet` anchor queries, and modular `Legalize` passes; transactional `EditOp` scripts & `DecisionCursor`; 4 stratified decision trees (`TopologyTree`, `ResidencyTree`, `MappingTree`, `EnvelopeTree`). |
| **5. Runner & IPC**                              | `runner/`: `Runner`, `Dispatch`, `WorkerPool`, `Protocol`, `Process`, `Bindings`, `RemoteHook`, `worker_main.cpp`                                                                                                                                                                                                                                                                                      | Persistent `halide_profile_guided_worker --serve` pool, in-process and `exec_hook` dispatch, parameter/buffer bindings, RunGen-equivalent timing and profiler counters.                                                                                                                                                                                                                                                                                                                 |
| **6. Search, Pruning & Verification**            | `search/`: `Search`, `Pruner`, `Capacity`, `FusionGroups`, `Surrogate`, `Verifier`, `Diagnostics`                                                                                                                                                                                                                                                                                                      | `run_search` and the 4-stage Group-and-Measure search (`screen_subgraph_groups` → `merge_tactical_groups` → `run_bottleneck_cegar` → `guard_and_confirm`), pure read-only `check_subgraph_capacities` (`CapacityViolation`) + isolated TLB repair, archetype-diverse top-K pruning, `GroupEvaluator`, group-telemetry-fed online `SurrogateModel` (`MaternGP4D`), numerical equivalence checks, decision reports, and experiments.                                                      |
| **Utilities**                                    | `util/`: `BudgetTimer`, `FnvHash`, `Format`, `FuncBitSet`, `Json`, `Sha256`, `SaturatingMath`, `ScalarType`                                                                                                                                                                                                                                                                                            | Monotonic search budget timer, 64-bit FNV-1a hasher, shared unit/list formatting helpers, stack-inline 576-bit `FuncBitSet` (`FuncId`), RFC 8259 JSON parser/writer, SHA-256 hasher, saturating integer math, and typed scalar load/store/binding helpers.                                                                                                                                                                                                                              |

## CMake Usage

```cmake
add_halide_library(
    my_pipeline
    FROM my_pipeline.generator
    GENERATOR my_pipeline
    AUTOSCHEDULER Halide::ProfileGuided
    PARAMS
        autoscheduler.budget_sec=45
        autoscheduler.cache_dir=${CMAKE_BINARY_DIR}/pgas_cache
)
```

## Generator CLI Usage

```shell
./my_pipeline.generator \
    -g my_pipeline \
    -o ./build \
    -f my_pipeline \
    -p ./libautoschedule_profileguided.so \
    -e static_library,c_header,schedule \
    target=host \
    autoscheduler=ProfileGuided \
    autoscheduler.budget_sec=45 \
    autoscheduler.cache_dir=./pgas_cache
```

## Parameters (`autoscheduler.<key>=<value>`)

| Key                   | Default           | Description                                                                                                                |
| :-------------------- | :---------------- | :------------------------------------------------------------------------------------------------------------------------- |
| `mode`                | `auto`            | `auto`, `full` (from scratch), `partial` (lock user-scheduled anchors), `refine` (recursive monotonic tuning), `retarget`. |
| `hw_profile`          | Auto-probed       | Path to explicit `HardwareProfile` JSON file.                                                                              |
| `config`              | Built-in defaults | Optional `TuningConfig` JSON file overriding `func_graph`, `grammar`, `pruner`, `search`, and `tactics` thresholds.        |
| `schedule_in`         | *(empty)*         | Optional canonical `ScheduleTree` JSON file to replay directly (`<1 ms`) or seed `partial`/`refine`/`retarget` modes.      |
| `schedule_out`        | *(empty)*         | Optional output path to save the winning canonical `ScheduleTree` JSON alongside `.schedule.h`.                            |
| `report_out`          | *(empty)*         | Optional output path for the JSON decision report (phases, cuts, batches, per-Func winner choices).                        |
| `budget_sec`          | `60`              | Wall-clock time budget in seconds.                                                                                         |
| `profile_runs`        | `5`               | Profiled (`Target::Profile`) epochs per candidate; wall-clock ranking uses Halide's adaptive benchmark loop instead.       |
| `warmup_runs`         | `2`               | Unmeasured warmup runs before timing/profiling (also surfaces runtime errors before measurement).                          |
| `num_candidates`      | `24`              | Candidates kept per subgraph after analytical pruning and diversity selection, then measured.                              |
| `input_spec`          | Synthetic         | Optional representative input specification JSON.                                                                          |
| `sandbox_mode`        | `worker`          | `worker` (`halide_profile_guided_worker`) or `in_process`.                                                                 |
| `exec_hook`           | *(empty)*         | Cross-compilation remote execution wrapper script.                                                                         |
| `cache_dir`           | *(disabled)*      | Content-addressed disk cache directory (keyed by pipeline, target, options, and the plugin binary's hash).                 |
| `strict_determinism`  | `0`               | Skip host hardware and startup cost probes (use `hw_profile` or a target-derived profile); winners are still measured.     |
| `seed`                | `1337`            | Deterministic PRNG seed.                                                                                                   |
| `memory_limit`        | `0`               | Optional per-candidate allocation cap in bytes.                                                                            |
| `worker_path`         | Searched          | `halide_profile_guided_worker` path; else `HL_PROFILE_GUIDED_WORKER`, then next to the plugin or host executable.          |
| `explain`             | `1`               | Comment each `Func` in the emitted schedule with why its directives were chosen (also the `reason` field in JSON/reports). |
| `experiment`          | *(empty)*         | Diagnostic run instead of a search: `work`, `time`, or `group_additivity` (see [Experiments](#experiments)).               |
| `experiment_rounds`   | `3`               | Interleaved timing rounds for `time` / `group_additivity`; the fastest round is kept.                                      |
| `experiment_variants` | `0`               | Extra regroupings of the `schedule_in` tree measured by `group_additivity`.                                                |
| `experiment_out`      | *(empty)*         | JSON output path for the experiment's results (required with `experiment`).                                                |

[`configs/default_config.json`](configs/default_config.json) lists every
`TuningConfig` key with its built-in default (including
`grammar.enable_polymorphic_envelopes` for CPU `WorkGatedParallel` +
`StageSpecialization` envelopes and `tactics.max_output_compute_with_peers` for
multi-output root `compute_with`; a test keeps the two in sync), so it is a
template for `config` files rather than a file that is loaded by default.
Unknown sections and keys in a `config` file are logged at `aslog(1)` and
ignored; the
`pruner.{l1d_utilization_cap, l2_utilization_cap, l2_smt_contention_factor, register_unroll_utilization_cap}`
keys are accepted as deprecated aliases of
`grammar.{l1d_budget_fraction, l2_budget_fraction, l2_smt_sharer_factor, register_accum_utilization_cap}`.

`strict_determinism=1` fixes the inputs to the search, not its outcome: it
disables host probing (so the profile comes from `hw_profile` or from the target
alone) and the startup cost probes, and `seed` already fixes synthetic inputs
and tie-breaking. Winners are still chosen by measurement, so two cold searches
on a noisy machine can pick different schedules; a `cache_dir` or `schedule_in`
replay is what makes builds reproducible.

The Mullapudi2016 machine params (`parallelism`, `last_level_cache_size`,
`balance`) are accepted and ignored so scripts written for that autoscheduler
can switch to ProfileGuided unchanged.

### Experiments

The experiments are measurement tools for developing the cost model: `work`
writes schedule-independent work and compulsory I/O bytes; `time` times the
`schedule_in` tree on the whole pipeline and reports its root intermediate bytes
and estimated allocation time; and `group_additivity` times the tree whole and
as isolated fusion groups. `time` and `group_additivity` require `schedule_in`.

## Hardware Profiles

Without `hw_profile`, PGAS probes the host
(`HardwareProfile::probe_for_target`); run a generator with
`HL_DEBUG_AUTOSCHEDULE=1` to print the probed profile. [`targets/`](targets)
holds checked-in profiles that reproduce the probe of a specific machine, for
cross-compiling to it or for `strict_determinism=1`:

| File                                                                       | Machine                                                                                                        |
| :------------------------------------------------------------------------- | :------------------------------------------------------------------------------------------------------------- |
| [`targets/apple_m5_max.json`](targets/apple_m5_max.json)                   | Apple M5 Max CPU (6 Super + 12 Performance cores, 128-bit NEON + `arm_dot_prod` + 512-bit `SME2`, 48 MB SLC)   |
| [`targets/apple_m5_max_metal.json`](targets/apple_m5_max_metal.json)       | Apple M5 Max GPU (`target=...-metal`, 40 GPU cores, 32 KB threadgroup memory, `simdgroup_matrix` + atomics)    |
| [`targets/amd_ryzen9_5950x.json`](targets/amd_ryzen9_5950x.json)           | AMD Ryzen 9 5950X CPU (16C/32T Zen 3, 256-bit AVX2/FMA/F16C, 32 KB L1D, 512 KB L2/core, 64 MB L3)              |
| [`targets/nvidia_rtx3070ti_cuda.json`](targets/nvidia_rtx3070ti_cuda.json) | NVIDIA GeForce RTX 3070 Ti GPU (`target=...-cuda-cuda_capability_80`, 48 SMs, 48 KB shared, `cp.async` + WMMA) |

[`scripts/roofline_probe.cpp`](scripts/roofline_probe.cpp) measures a machine's
DRAM and cache bandwidth for [`scripts/ceilings.py`](scripts/ceilings.py), and
[`scripts/eval_apps.py`](scripts/eval_apps.py) `--hw-profile` runs a sweep with
a fixed profile.

## Regression Testing

- `profile_guided_test_units` runs the 129 per-module unit tests in
  `test/autoschedulers/profile_guided/units/` (`<module>_test.cpp`, registered
  with `PGAS_TEST`); pass test-name substrings to run a subset.
- `profile_guided_test_golden` (CTest label `golden`) snapshots the
  deterministic phases (analysis, candidate enumeration, pruning and ranking,
  analytical seeding, tactic proposals) of named fixtures on fixed targets with
  checked-in hardware profiles into `test/autoschedulers/profile_guided/golden/`
  (70 snapshots across 5 targets). After an intended change, rerun it with
  `PGAS_UPDATE_GOLDEN=1` and review the snapshot diff.
- `profile_guided_test_schedule_roundtrip` checks that all 236 emitted
  `.schedule.h` headers lower to the same `Stmt` as applying their
  `ScheduleTree`s in-process.
- `eval_apps.py --schedulers pgas@before=<old plugin>,pgas@after=<new plugin>`
  tunes and times two plugin builds in the same interleaved rounds and reports
  their paired speedup. The schedule cache key includes the plugin binary's
  hash, so one build never replays another's cached schedules. A single tuning
  is one sample of a search that can land on different schedules from run to run
  (`interpolate` CPU varies by up to 1.25x); `--tune-repeats N` tunes each build
  N times with separate caches and reports the median ratio with its range over
  tunings.
- `HL_PROFILE_GUIDED_DEBUG_TIMEOUT=<batch>:<index>[,...]` reports the given
  candidates of a measurement batch (a stage name from the report's `batches`,
  e.g. `groups_iso_sg_1:0`) as timed out, to reproduce compile-budget races.
