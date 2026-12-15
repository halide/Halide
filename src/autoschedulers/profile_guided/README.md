# Profile-Guided Autoscheduler (`PGAS`)

`Halide::ProfileGuided` (`autoschedule_profileguided`), abbreviated PGAS in
these docs, is a zero-training, hardware-parametric, profile-guided
autoscheduler for CPU and GPU Halide pipelines. Instead of relying on static IR
featurization and offline neural network weights, it combines:

1. **Target-Free Program Algebra & Bounds Firewall (`ProgramAlgebra`,
   `Analyzer`, shared producer-box queries)**: Extracts stage traits
   (`StageAlgebra`: contractions, scatters, scans, modular phase periods,
   branch-folding predicates) and composable `AccessRelation`s (`compose` /
   `unify`) once in Phase 1, isolating all downstream passes from raw Halide
   ASTs,
2. **Declarative Hardware Capabilities & Cost Model (`HardwareProfile`,
   `HardwareModel`, `TargetDirective`)**: Separates physical execution units
   (SIMD, narrow `dotprod`/`VNNI`, ARM `SME2`, `MemoryType::Tile` `CUDA WMMA` /
   `Intel AMX` / `Apple Silicon simdgroup_matrix`, `cp.async`, hardware atomics)
   and N-tier memory capacities from Roofline cost parameters (including live
   startup-probed `measured_dram_bw_gbps`, `sustained_stencil_gops`,
   `alloc_ns_per_byte`, and `gpu_launch_ns`),
3. **Unified `ScheduleState`, Lock-Aware `PrimitiveRewrites` &
   `TacticRegistry`**: Evaluates loop extents, `RVar` slices, and topological
   `GPUShared` liveness intervals through a single `ScheduleState` oracle while
   synthesizing candidates from composable Level-A primitives and Level-B
   hardware-parametric tactics,
4. **Group-and-Measure `SearchPipeline` (`GroupEvaluator` + `IsoSearch`)**:
   Measures isolated fusion groups inside persistent, parallel-compiling worker
   processes (`halide_profile_guided_worker --serve`), reuses unchanged group
   timings in $O(1)$ via pre-lowering structural hashes, and merges groups
   iteratively with per-group `Target::Profile` bottleneck attribution, and
5. **Closed-Loop CEGAR, Online `SurrogateModel` & `EquivalenceVerifier`**:
   Repairs measured bottleneck stages (`TacticRegistry::default_registry()` with
   `TacticTrigger::Cegar`)
   screened by a Roofline-regularized hybrid surrogate, verifies un-profiled
   `RunGen`-equivalent wall-clock speedups, caches canonical `ScheduleTree` JSON
   by SHA-256, and checks numerical equivalence.

See [`docs/HOW_IT_WORKS.md`](docs/HOW_IT_WORKS.md) for a concise step-by-step
walkthrough of how PGAS schedules a pipeline; [`docs/DESIGN.md`](docs/DESIGN.md)
for the complete architecture, pruning equations, schedule grammar, and
evaluation criteria; and [`docs/PROGRESS.md`](docs/PROGRESS.md) for current
status, benchmark results, the backlog, and iteration history.

## Architecture Layers

| Layer                          | Directory & Modules                                                                                                                                                                                                                                                | Responsibility                                                                                                                                                                                                                                                  |
| :----------------------------- | :----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | :-------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| **Plugin & Config**            | `ProfileGuided.cpp`, `Config.{h,cpp}`, `configs/default_config.json`                                                                                                                                                                                               | Registers `ProfileGuided`, parses options (including `allowed_directives`) and `TuningConfig` (`FuncGraphConfig`, `GrammarConfig`, `PrunerConfig`, `SearchConfig`, `TacticsConfig`), and orchestrates Phases 0–5.                                               |
| **1. Analysis & Algebra**      | `analysis/`: `Algebra`, `Analyzer`, `Dataflow`, `Fusion`, `Recompute`, `ProxyTrace`                                                                                                                                                                                | Target-free `StageAlgebra` & `AccessRelation` extraction, Func-graph queries & schedule-independent work bounds, rule-based structural cuts, recompute-or-store marking, and the downscaled proxy trace.                                                        |
| **2. Hardware Model**          | `hardware/`: `Profile`, `Model`, `Calibration`                                                                                                                                                                                                                     | Probed or loaded `HardwareProfile`; `HardwareCapabilities` (`SIMD`, `SME2`, `CUDA WMMA`, `x86 AMX`, `Metal simdgroup_matrix`, atomics), `MemoryHierarchy`, `CostModelParams`, and startup JIT micro-benchmarks.                                                 |
| **3. Schedule Representation** | `schedule/`: `Schedule`, `Directives`, `Staging`, `Guards`, `State`, `Emitter`, `Explainer`, `Cache`                                                                                                                                                               | `ScheduleTree` data model, JSON v3, `TacticAttribution` provenance, and `Pipeline` lowering; `TargetDirectiveRegistry`; staging specs; `.specialize()` guards; `ScheduleState` oracle; `.schedule.h` emission and generic tactic-aware explanations; SHA-256 disk cache. |
| **4. Synthesis, Tactics & Pruning** | `synthesis/`: `CandidateConfig`, `Candidates`, `StorageGPU`, `Tiling{,CPU,GPU}`, `Reduction{,CPU,GPU}`, `TensorTiler`, `Rewrites`, `Legality`; `tactics/`: `Tactics`, `Registry`, `TacticHelpers`, `BeamSearch`, and 10 verb-noun tactics; `pruner/`: `Pruner`, `Footprint`, `Capacity`, `Roofline` | Canonical seeds, loop/RDom/MMA/GPU-staging builders, Level-A lock-aware rewrites, 10 trigger-filtered Level-B tactics in a unified `TacticRegistry::default_registry()` + analytical `BeamSearch`, legality & `allowed_directives` enforcement, `ConstraintRuleRegistry`, non-mutating TLB repair, and Roofline ranking. |
| **5. Runner & IPC**            | `runner/`: `Runner`, `Dispatch`, `WorkerPool`, `Protocol`, `Process`, `Bindings`, `RemoteHook`, `worker_main.cpp`                                                                                                                                                  | Persistent `halide_profile_guided_worker --serve` pool, in-process and `exec_hook` dispatch, parameter/buffer bindings, RunGen-equivalent timing and profiler counters.                                                                                         |
| **6. Search & Verification**   | `search/`: `Search`, `Groups`, `Surrogate`, `Verifier`, `Diagnostics`                                                                                                                                                                                              | `run_search` and the 4-stage Group-and-Measure search (`screen_subgraph_groups` → `merge_tactical_groups` → `run_bottleneck_cegar` → `guard_and_confirm`), `GroupEvaluator`, online surrogate, numerical equivalence checks, decision reports, and experiments. |
| **Utilities**                  | `util/`: `BudgetTimer`, `FnvHash`, `Format`, `Json`, `Sha256`, `SaturatingMath`, `ScalarType`                                                                                                                                                                      | Monotonic search budget timer, 64-bit FNV-1a hasher, shared unit/list formatting helpers, RFC 8259 JSON parser/writer, SHA-256 hasher, saturating integer math, and typed scalar load/store/binding helpers.                                                    |

[`docs/DESIGN.md`](docs/DESIGN.md) §5 lists every source file.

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
| `config`              | Built-in defaults | Optional `TuningConfig` JSON file overriding `func_graph`, `grammar`, `pruner`, and `search` thresholds.                   |
| `schedule_in`         | *(empty)*         | Optional canonical `ScheduleTree` JSON file to replay directly (`<1 ms`) or seed `partial`/`refine`/`retarget` modes.      |
| `schedule_out`        | *(empty)*         | Optional output path to save the winning canonical `ScheduleTree` JSON alongside `.schedule.h`.                            |
| `report_out`          | *(empty)*         | Optional output path for the JSON decision report (phases, cuts, batches, per-Func winner choices).                        |
| `budget_sec`          | `60`              | Wall-clock time budget in seconds.                                                                                         |
| `profile_runs`        | `5`               | Profiled (`Target::Profile`) epochs per candidate; wall-clock ranking uses Halide's adaptive benchmark loop instead.       |
| `warmup_runs`         | `2`               | Unmeasured warmup runs before timing/profiling (also surfaces runtime errors before measurement).                          |
| `num_candidates`      | `24`              | Seed tournament candidates evaluated per subgraph.                                                                         |
| `input_spec`          | Synthetic         | Optional representative input specification JSON.                                                                          |
| `sandbox_mode`        | `worker`          | `worker` (`halide_profile_guided_worker`) or `in_process`.                                                                 |
| `exec_hook`           | *(empty)*         | Cross-compilation remote execution wrapper script.                                                                         |
| `cache_dir`           | *(disabled)*      | Content-addressed disk cache directory (keyed by pipeline, target, options, and the plugin binary's hash).                 |
| `strict_determinism`  | `0`               | Skip host hardware and startup cost probes (use `hw_profile` or a target-derived profile); winners are still measured.     |
| `seed`                | `1337`            | Deterministic PRNG seed.                                                                                                   |
| `memory_limit`        | `0`               | Optional per-candidate allocation cap in bytes.                                                                            |
| `worker_path`         | Searched          | `halide_profile_guided_worker` path; else `HL_PROFILE_GUIDED_WORKER`, then next to the plugin or host executable.          |
| `explain`             | `1`               | Comment each `Func` in the emitted schedule with why its directives were chosen (also the `reason` field in JSON/reports). |
| `experiment`          | *(empty)*         | Diagnostic run instead of a search: `work`, `time`, or `group_additivity` (see `docs/DESIGN.md` §2.1).                     |
| `experiment_rounds`   | `3`               | Interleaved timing rounds for `time` / `group_additivity`; the fastest round is kept.                                      |
| `experiment_variants` | `0`               | Extra regroupings of the `schedule_in` tree measured by `group_additivity`.                                                |
| `experiment_out`      | *(empty)*         | JSON output path for the experiment's results (required with `experiment`).                                                |

## Hardware Profiles

Without `hw_profile`, PGAS probes the host
(`HardwareProfile::probe_for_target`); run a generator with
`HL_DEBUG_AUTOSCHEDULE=1` to print the probed profile. [`targets/`](targets)
holds checked-in profiles that reproduce the probe of a specific machine, for
cross-compiling to it or for `strict_determinism=1`:

| File                                                                 | Machine                                                                                                      |
| :------------------------------------------------------------------- | :----------------------------------------------------------------------------------------------------------- |
| [`targets/apple_m5_max.json`](targets/apple_m5_max.json)             | Apple M5 Max CPU (6 Super + 12 Performance cores, 128-bit NEON + `arm_dot_prod` + 512-bit `SME2`, 48 MB SLC) |
| [`targets/apple_m5_max_metal.json`](targets/apple_m5_max_metal.json) | Apple M5 Max GPU (`target=...-metal`, 40 GPU cores, 32 KB threadgroup memory, `simdgroup_matrix` + atomics)  |
| [`targets/amd_ryzen9_5950x.json`](targets/amd_ryzen9_5950x.json)     | AMD Ryzen 9 5950X CPU (16C/32T Zen 3, 256-bit AVX2/FMA/F16C, 32 KB L1D, 512 KB L2/core, 64 MB L3)            |
| [`targets/nvidia_rtx3070ti_cuda.json`](targets/nvidia_rtx3070ti_cuda.json) | NVIDIA GeForce RTX 3070 Ti GPU (`target=...-cuda-cuda_capability_80`, 48 SMs, 48 KB shared, `cp.async` + WMMA) |

[`scripts/roofline_probe.cpp`](scripts/roofline_probe.cpp) measures a machine's
DRAM and cache bandwidth for [`scripts/ceilings.py`](scripts/ceilings.py), and
[`scripts/eval_apps.py`](scripts/eval_apps.py) `--hw-profile` runs a sweep with
a fixed profile.

## Regression Testing

- `profile_guided_test_units` runs the per-module unit tests in
  `test/autoschedulers/profile_guided/units/` (`<module>_test.cpp`, registered
  with `PGAS_TEST`); pass test-name substrings to run a subset.
- `profile_guided_test_golden` (CTest label `golden`) snapshots the
  deterministic phases (analysis, candidate enumeration, pruning and ranking,
  analytical seeding, tactic proposals) of named fixtures on fixed targets with
  checked-in hardware profiles into
  `test/autoschedulers/profile_guided/golden/`. After an intended change, rerun
  it with `PGAS_UPDATE_GOLDEN=1` and review the snapshot diff.
- `profile_guided_test_schedule_roundtrip` checks that each emitted
  `.schedule.h` lowers to the same Stmt as applying its `ScheduleTree`
  in-process.
- `eval_apps.py --schedulers pgas@before=<old plugin>,pgas@after=<new plugin>`
  tunes and times two plugin builds in the same interleaved rounds and reports
  their paired speedup. The schedule cache key includes the plugin binary's
  hash, so one build never replays another's cached schedules.
