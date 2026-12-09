# Profile-Guided, Model-Free Autoscheduler (`ProfileGuided`)

`Halide::ProfileGuided` (`autoschedule_profileguided`), abbreviated PGAS in
these docs, is a zero-training, hardware-parametric, profile-guided
autoscheduler for CPU and GPU Halide pipelines. Instead of relying on static IR
featurization and offline neural network weights, it combines:

1. Explicit physical hardware bounds (`HardwareProfile` JSON or automatic host
   probing),
2. Single-pass proxy tracing and static bounds analysis to identify footprints,
   dynamic `RDom` extents, and structural DAG cut points,
3. Algebraic Spanning `ScheduleTree` Grammar (synthesizing split factors from IR
   divisors, SIMD/cache-line/page boundaries, and rational scaling Jacobians
   $p/q$, and enumerating the producer–consumer dominance lattice) filtered by
   hard physical invariants (`Internal::box_required` L1D/L2 capacity,
   span-aware TLB, and live-SSA register bounds),
4. Empirical subgraph tournaments using Halide's exact per-`Func` runtime
   profiler counters (`halide_profiler_func_stats`) and `RunGen`-equivalent
   wall-clock benchmarks inside a pool of persistent, parallel-compiling worker
   processes (`halide_profile_guided_worker --serve`) or in-process
   `ProfilerScope` harnesses, and
5. Counterexample-Guided Schedule Repair (CEGAR) paired with
   Roofline-regularized online NNLS, un-profiled wall-clock verification,
   content-addressed caching, and numerical equivalence checks.

See [`docs/DESIGN.md`](docs/DESIGN.md) for the complete architecture, pruning
equations, schedule grammar, and evaluation criteria;
[`docs/PROGRESS.md`](docs/PROGRESS.md) for benchmark results and iteration
history; [`docs/ARCHITECTURE_REVIEW.md`](docs/ARCHITECTURE_REVIEW.md) and
[`docs/APPROACH_4_DESIGN.md`](docs/APPROACH_4_DESIGN.md) for the decoupled
expression-algebra, hardware-capability, and tactical-search architecture; and
[`HalideSchedulingGuide.md`](HalideSchedulingGuide.md) for the production CPU,
GPU, and profiler-triage scheduling guide integrated into PGAS's grammar,
pruner, and coordinate-descent rules.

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

| Key                  | Default                                      | Description                                                                                                                |
| :------------------- | :------------------------------------------- | :------------------------------------------------------------------------------------------------------------------------- |
| `mode`               | `auto`                                       | `auto`, `full` (from scratch), `partial` (lock user-scheduled anchors), `refine` (recursive monotonic tuning), `retarget`. |
| `engine`             | `legacy`                                     | Search engine (`legacy` or `groups`; alias `search_engine`, matching `search.engine` in `TuningConfig` JSON).              |
| `hw_profile`         | Auto-probed                                  | Path to explicit `HardwareProfile` JSON file.                                                                              |
| `config`             | [`default_config.json`](default_config.json) | Optional `TuningConfig` JSON file overriding `func_graph`, `grammar`, `pruner`, and `search` thresholds.                   |
| `schedule_in`        | *(empty)*                                    | Optional canonical `ScheduleTree` JSON file to replay directly (`<1 ms`) or seed `partial`/`refine`/`retarget` modes.      |
| `schedule_out`       | *(empty)*                                    | Optional output path to save the winning canonical `ScheduleTree` JSON alongside `.schedule.h`.                            |
| `budget_sec`         | `60`                                         | Wall-clock time budget in seconds.                                                                                         |
| `profile_runs`       | `5`                                          | Profiled (`Target::Profile`) epochs per candidate; wall-clock ranking uses Halide's adaptive benchmark loop instead.       |
| `warmup_runs`        | `2`                                          | Unmeasured warmup runs before timing/profiling (also surfaces runtime errors before measurement).                          |
| `num_candidates`     | `24`                                         | Seed tournament candidates evaluated per subgraph.                                                                         |
| `input_spec`         | Synthetic                                    | Optional representative input specification JSON.                                                                          |
| `sandbox_mode`       | `worker`                                     | `worker` (`halide_profile_guided_worker`) or `in_process`.                                                                 |
| `exec_hook`          | *(empty)*                                    | Cross-compilation remote execution wrapper script.                                                                         |
| `cache_dir`          | *(disabled)*                                 | Content-addressed disk cache directory.                                                                                    |
| `strict_determinism` | `0`                                          | Enforce deterministic seed, tie-breaking, and profile.                                                                     |
| `seed`               | `1337`                                       | Deterministic PRNG seed.                                                                                                   |
| `memory_limit`       | `0`                                          | Optional per-candidate allocation cap in bytes.                                                                            |
| `explain`            | `1`                                          | Comment each `Func` in the emitted schedule with why its directives were chosen (also the `reason` field in JSON/reports). |

## Hardware Profiles

Without `hw_profile`, PGAS probes the host
(`HardwareProfile::probe_for_target`); run a generator with
`HL_DEBUG_AUTOSCHEDULE=1` to print the probed profile. [`targets/`](targets)
holds checked-in profiles that reproduce the probe of a specific machine, for
cross-compiling to it or for `strict_determinism=1`:

| File                                                                 | Machine                                                                       |
| :------------------------------------------------------------------- | :---------------------------------------------------------------------------- |
| [`targets/apple_m5_max.json`](targets/apple_m5_max.json)             | Apple M5 Max CPU (6 Super + 12 Performance cores, 128-bit NEON)               |
| [`targets/apple_m5_max_metal.json`](targets/apple_m5_max_metal.json) | Apple M5 Max GPU (`target=...-metal`, 40 GPU cores, 32 KB threadgroup memory) |

[`scripts/roofline_probe.cpp`](scripts/roofline_probe.cpp) measures a machine's
DRAM and cache bandwidth for [`scripts/ceilings.py`](scripts/ceilings.py), and
[`scripts/eval_apps.py`](scripts/eval_apps.py) `--hw-profile` runs a sweep with
a fixed profile.
