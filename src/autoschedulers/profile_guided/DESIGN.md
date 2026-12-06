# Profile-Guided, Model-Free Autoscheduler (PGAS) for Halide

| Field                  | Value                                                                                |
| :--------------------- | :----------------------------------------------------------------------------------- |
| **Status**             | Implemented Architecture & Engineering Specification                                 |
| **Target Integration** | `Pipeline::add_autoscheduler` / `GenGen` / `Halide::ProfileGuided`                   |
| **Domain Scope**       | Production CPU & GPU Imaging and Tensor Pipelines                                    |
| **Cost Model**         | Zero-Training Analytical Bounds + Hybrid Online `SurrogateModel` & Closed-Loop CEGAR |

## 1. Executive Summary & Design Goals

Halide's learned autoschedulers (`Adams2019` for CPU, `Anderson2021` for GPU)
pair static IR featurization with pre-trained neural cost models. In production
imaging and vision environments, learned cost models exhibit three structural
weaknesses:

1. **Training Corpus Scarcity**: Generating synthetic DAGs that faithfully
   represent raw camera ISPs, multi-scale pyramids, bilateral grids, lookup
   tables, and sparse histograms is difficult and expensive.
2. **Compiler Stack Drift**: Updates to Halide's lowering passes or LLVM's
   vectorizer, instruction scheduler, register allocator, and target cost tables
   invalidate pre-trained weights.
3. **Static Blind Spots**: Data-dependent branch probabilities, dynamic `RDom`
   extents, failed sliding-window optimizations, and cache/TLB thrashing across
   multi-channel tensors are routinely mispredicted without execution telemetry.

**Core Thesis**: Replace offline learned cost models with a hardware-parametric,
rule-based canonical schedule generator pruned by physical lower bounds and
driven directly by:

- Single-pass proxy tracing (`TraceRealizations`, `TraceLoads`, `TraceStores`,
  `TraceBoundsRequired`),
- Halide's exact per-`Func` runtime profiler counters
  (`halide_profiler_func_stats` via `Target::Profile` and `ProfilerScope`), and
- Un-instrumented wall-clock verification (`halide_current_time_ns`) preserving
  asynchronous GPU kernel overlap and zero-overhead CPU execution.

### Primary Design Goals

1. **Zero Offline Training**: No neural networks, external Python/ONNX runtimes,
   or pre-trained `.weights` files to maintain across Halide and LLVM revisions.
2. **Drop-In CMake & `GenGen` Compatibility**: Built via
   `add_autoscheduler(NAME ProfileGuided ...)` as `Halide::ProfileGuided`
   (`autoschedule_profileguided`), invoked via `-p` and
   `autoscheduler=ProfileGuided`.
3. **Cross-Platform Production Reliability**: Out-of-process worker isolation
   across Windows, macOS, and Linux (plus low-latency in-process fallback),
   deterministic content-addressed caching with in-memory schedule replay,
   strict compile/run timeouts, and numerical equivalence verification.
4. **Scalability to 100+ Stage DAGs**: Two-tier structural subgraph
   decomposition with skew-aware standalone micro-benchmarking reduces
   tournament evaluation from $O(V^M)$ to $O(V)$ runs.
5. **Simplicity, Clarity, and Readability**: Favor plain value types, small
   single-responsibility functions, explicit dataflow between phases, and
   existing Halide compiler primitives over intricate template metaprogramming,
   custom pointer graphs, or opaque abstractions.

______________________________________________________________________

## 2. System Architecture & `GenGen` Interface

### 2.1 CLI, CMake, & `AutoschedulerParams` Contract

PGAS compiles as a standalone Halide plugin module
(`libautoschedule_profileguided.so` / `.dylib` /
`autoschedule_profileguided.dll`) exported as CMake target
`Halide::ProfileGuided`, alongside a lightweight sandbox runner executable
(`halide_pgas_worker`). Configuration flows through
`AutoschedulerParams::extra`:

```shell
./isp_pipeline.generator \
    -g isp_pipeline \
    -o ./build \
    -f isp_pipeline \
    -p ./libautoschedule_profileguided.dylib \
    -e static_library,c_header,schedule \
    target=arm-64-macos \
    autoscheduler=ProfileGuided \
    autoscheduler.hw_profile=targets/apple_m_series.json \
    autoscheduler.budget_sec=45 \
    autoscheduler.profile_runs=5 \
    autoscheduler.warmup_runs=2 \
    autoscheduler.input_spec=fixtures/raw_bayer_4k.json \
    autoscheduler.cache_dir=/var/cache/halide_pgas \
    autoscheduler.sandbox_mode=worker \
    autoscheduler.strict_determinism=1
```

In CMake consumer projects:

```cmake
add_halide_library(
    isp_pipeline
    FROM isp_pipeline.generator
    GENERATOR isp_pipeline
    AUTOSCHEDULER Halide::ProfileGuided
    PARAMS
        autoscheduler.budget_sec=45
        autoscheduler.cache_dir=${CMAKE_BINARY_DIR}/pgas_cache
)
```

| Parameter            | Default                          | Purpose                                                                                            |
| :------------------- | :------------------------------- | :------------------------------------------------------------------------------------------------- |
| `mode`               | `auto`                           | `auto`, `full`, `partial` (lock user anchors), `refine` (recursive tuning), or `retarget`.         |
| `hw_profile`         | Auto-probed host / target        | Path to JSON hardware specification (`HardwareProfile`).                                           |
| `config`             | `default_config.json`            | Optional `PGASTuningConfig` JSON file overriding DAG, grammar, pruner, and search thresholds.      |
| `schedule_in`        | Empty                            | Optional `ScheduleTree` JSON file to replay directly (`<1 ms`) or seed `partial`/`refine` modes.   |
| `schedule_out`       | Empty                            | Optional output path to persist the winning canonical `ScheduleTree` JSON alongside `.schedule.h`. |
| `budget_sec`         | `60`                             | Hard wall-clock ceiling (seconds) for the entire autoscheduling pass.                              |
| `profile_runs`       | `5`                              | Timed outer repetitions per candidate in tournament and verification rounds.                       |
| `warmup_runs`        | `2`                              | Unmeasured warm-up iterations prior to profiler/timer measurement.                                 |
| `num_candidates`     | `24`                             | Seed tournament population size ($K$) per subgraph after analytical pruning.                       |
| `input_spec`         | Synthetic multi-regime           | Representative input tensors (`.raw` / `.npy` / JSON) or generator estimates.                      |
| `sandbox_mode`       | `worker` (`in_process` fallback) | `worker` for isolated `halide_pgas_worker` subprocesses; `in_process` for `ProfilerScope`.         |
| `exec_hook`          | Empty (local execution)          | Cross-compilation deployment command/script for remote target execution.                           |
| `cache_dir`          | Disabled                         | Content-addressed disk cache directory for canonical JSON `ScheduleTree` + `.schedule.h` bodies.   |
| `strict_determinism` | `0`                              | Require explicit `hw_profile`, fixed PRNG `seed`, and deterministic analytical tie-breaking.       |
| `seed`               | `1337`                           | Deterministic PRNG seed for synthetic inputs and tie-breaking.                                     |

### 2.2 End-to-End Execution Pipeline

PGAS executes in six sequential phases (Phases 0–5):

```mermaid
flowchart TD
    A["GenGen / Pipeline::apply_autoscheduler(target, params)"] --> P0
    P0["Phase 0: Schedule Input, Cache Lookup & HardwareProfile Resolution<br/>Optional schedule_in JSON replay OR SHA-256(Version, Target, Topology, IR, Params)<br/>Hit: parse ScheduleTree JSON, apply to live Pipeline & set schedule_source (&lt;1 ms)"]
    P0 -- Cache Miss --> P1
    P1["Phase 1: Static Bounds Analysis, Proxy Trace & Structural Partitioning<br/>Propagate ArgumentEstimates -> infer minimum-legal proxy dims (pyramid/weight safe)<br/>Single trace run -> footprints, dynamic RDoms, L2-aware multi-octave cuts"]
    P1 --> P2
    P2["Phase 2: Configurable Algebraic Spanning Grammar & Box-Inference CSP<br/>Lift partial/seed locks -> synthesize IR/HW/2D-core/Jacobian splits &amp; RVar scopes<br/>2D/3D register micro-kernels, GPUShared Func::in() staging, folded L1/L2 segments"]
    P2 --> P3
    P3["Phase 3: Isolated Subgraph Tournament & Grafting<br/>halide_pgas_worker / ProfilerScope runs K=24 candidates (&gt;=150 samples + LLC scrub)<br/>Extract time + exact halide_profiler_func_stats counters; standalone fallback on &gt;10x skew<br/>Graft top subgraph schedules & verify end-to-end wall-clock without -profile"]
    P3 --> P4
    P4["Phase 4: Hybrid Online SurrogateModel &amp; Closed-Loop CEGAR<br/>Fit scale-invariant prior-anchored surrogate (RooflineMax + PairwiseRank + 4D GP)<br/>Diagnose Symptom A/B/C profiler anomalies -> screen &amp; verify top repairs"]
    P4 --> P5
    P5["Phase 5: Numerical Equivalence Verification, JSON Persistence &amp; Emission<br/>Verify bit-exact ints &amp; reduction-scaled FP tolerances against baseline<br/>Apply ScheduleTree to Pipeline, save JSON cache / schedule_out &amp; emit .schedule.h"]
```

______________________________________________________________________

## 3. Core Technical Decisions & Justifications

### Decision 1: Three-Tier Telemetry (Proxy Trace + Exact Runtime Counters + Un-Profiled Wall-Clock)

- **Choice**:
  1. Run `TraceLoads`/`TraceStores`/`TraceRealizations`/`TraceBoundsRequired`
     **once** on minimum-legal downscaled proxy inputs in Phase 1.
  2. Use `Target::Profile` (`ProfilerScope` + `halide_profiler_func_stats`)
     during Phase 3 subgraph tournaments to collect per-`Func` sampled times
     **and** exact symbolically hoisted counters (`bytes_loaded`,
     `bytes_stored`, `vector_loads`, `scalar_loads`, `gathers`, `vector_stores`,
     `scatters`, `points_computed`, `points_required_at_root`,
     `points_required_at_production`, `points_required_inwards`,
     `parallel_tasks`, and `copy_to_host`/`copy_to_device`).
  3. Measure grafted pipelines and Phase 4 finalists **without**
     `Target::Profile` using high-resolution wall-clock timers
     (`halide_current_time_ns`).
- **Justification**: Full-resolution load/store tracing adds
  $10\\text{--}100\\times$ overhead and distorts caches, whereas a single proxy
  pass captures data-dependent access patterns and dynamic `RDom` bounds.
  Halide's `Profiling.cpp` hoists exact load/store/recompute counters out of
  inner loops with minimal CPU overhead, giving Phase 3 and Phase 4 ground-truth
  vectorization, gather, and sliding-window diagnostics. Finally, because
  `Target::Profile` injects synchronous `halide_device_sync` calls after every
  GPU kernel launch, un-profiled wall-clock timing is essential to preserve
  asynchronous GPU stream/queue overlap in final ranking.

### Decision 2: Analytical Lower-Bound Pruning + Ephemeral Online `SurrogateModel`

- **Choice**: Eliminate offline ML weights. Prune hardware-infeasible schedule
  trees algebraically before compilation, and fit a lightweight online
  `SurrogateModel` (`LinearNNLS`, `RooflineMax`, `PairwiseRank`, or default
  `Hybrid` combining Roofline-Max, Pairwise-Rank, and a per-stage 4D Matérn-5/2
  Gaussian Process) anchored via Tikhonov ($L_2$) regularization to a physical
  Roofline prior $\\beta_0$ derived from `HardwareProfile`.
- **Justification**: Fitting online absorbs the exact codegen characteristics of
  the active Halide + LLVM/GPU toolchain, while anchoring to $\\beta_0$
  guarantees well-conditioned predictions even when candidate counts are small,
  features are collinear, `budget_sec` expires early, or cross-compilation runs
  without a connected `exec_hook` device.

### Decision 3: Explicit `HardwareProfile` Replacing 3-Scalar `MachineParams`

- **Choice**: Replace `(parallelism, last_level_cache_size, balance)` with a
  structured JSON specification covering P/E core counts, SMT topology, vector
  width and register file size, native narrow arithmetic (`fp16`,
  `dot_product_i8`), L1D/L2/LLC capacities, page size and TLB entries, sustained
  DRAM bandwidth, peak GFLOPs, and GPU compute unit / warp / shared-memory
  limits.
- **Justification**: Rule-based schedule generation and analytical pruning
  require concrete physical boundaries to prevent register-spilling unroll
  factors, L1-thrashing tile heights, per-tile heap allocations, and
  TLB-thrashing planar channel loops.

### Decision 4: Two-Tier Subgraph Decomposition, Skew-Aware Standalone Profiling, & Layout-Locked Grafting

- **Choice**:
  1. Partition the DAG in Phase 1 only at **Structural Cut Points** (pipeline
     outputs, `define_extern` stages, data-dependent/non-affine gathers or
     full-domain scatters, multi-scale pyramid resolution boundaries, and
     multi-consumer stages exceeding L2 capacity or having incompatible consumer
     loop domains). Optional `compute_root` vs.
     `compute_at`/`store_at`/`compute_inline` choices remain tunable *inside*
     each subgraph in Phase 2.
  2. Lock boundary buffer memory layouts (`reorder_storage`) across structural
     cuts during simultaneous composite runs, summing profiler `time` and
     device-copy entries across all `Func`s in each subgraph (accounting for
     `compute_inline` folding producer work into consumers).
  3. Automatically switch starved subgraphs to **Standalone Subgraph Profiling**
     (materializing upstream cut buffers once and benchmarking
     `Pipeline(subgraph_outputs)` directly) whenever runtime skew across
     subgraphs exceeds $10\\times$ or when isolating a failing composite batch.
  4. For large multi-subgraph DAGs (`isolated_subgraph_min_dag_nodes`), compile
     and time Phase 3 tournament batches on **Synthetic-Boundary Isolated
     Sub-Pipelines** (`try_build_isolated_subpipeline`): upstream external
     `ComputeRoot` producers are replaced by synthetic `ImageParam` + pure
     `Func` stand-ins (supporting `Tuple` outputs and `.in(consumer)` staging)
     while preserving exact full-DAG `root_bounds` on subgraph outputs so LLVM /
     device codegen compiles only the local $2\\text{--}6$ `Func`s of $G_m$.
- **Justification**: Structural cuts decouple independent sub-pipelines from
  $O(V^M)$ to $O(V)$ runs, standalone fallback prevents heavy stages from
  starving lightweight downstream stages of profiler ticks, and synthetic
  boundary isolation eliminates $O(|V|)$ whole-DAG recompilation overhead per
  subgraph candidate.

### Decision 5: Cross-Platform Worker Isolation + Parallel Wave Compilation + Calibrated Harness

- **Choice**:
  1. Execute untrusted candidates in a dedicated `halide_pgas_worker` child
     process spawned via `CreateProcess` + Windows Job Objects
     (`JOB_OBJECT_LIMIT_PROCESS_MEMORY`) on Windows and `posix_spawn` +
     `setrlimit` + watchdog timer on macOS/Linux, communicating via
     `Halide::serialize_pipeline` (`.hlpipe`) and compact binary/JSON result
     records. Provide an in-process `ProfilerScope` + bounded `custom_malloc`
     backend when `WITH_SERIALIZATION=OFF` or `sandbox_mode=in_process`.
  2. Overlap candidate compilation across $W$ parallel worker processes via a
     **Two-Phase `READY`/`GO` Barrier (`evaluate_batch_parallel_waves`)**: up to
     `parallel_compile_workers` workers compile their assigned schedules in
     parallel (`compile_jit`), signal `READY`, pause their execution watchdogs,
     and wait until the parent releases each worker **strictly one at a time**
     (`GO`) for uncontended sequential timing with $1\\times$ peak device/LLC
     footprint.
  3. Configure `halide_profiler_state::sleep_time` to $200;\\mu\\text{s}$ (with
     high-resolution OS timer period on Windows and optional
     `Target::ProfileByTimer` on POSIX) and calibrate iteration count $N$ so
     profiled runs collect $\\ge 150\\text{--}200$ samples, performing LLC
     cache-scrubbing sweeps ($1.5\\times \\text{LLC}$) **outside** the
     timed/profiled window.
- **Justification**: Raw `fork()` without `exec()` does not exist on Windows and
  crashes or deadlocks processes holding Metal, CUDA, GCD, or multithreaded LLVM
  ORC JIT state. Spawning `halide_pgas_worker` cleanly isolates segfaults, GPU
  hangs, and OOMs across all host OSes; two-phase wave compilation parallelizes
  LLVM/PTX compile latency without corrupting cache/GPU measurements; and
  $200;\\mu\\text{s}$ sampling + out-of-band LLC scrubbing eliminates 1 kHz
  quantization noise without polluting profiler buckets.

### Decision 6: Canonical JSON `ScheduleTree` Serialization, Cache Replay, & Schedule I/O

- **Choice**: Represent every candidate and winning schedule as a canonical JSON
  `ScheduleTree` document (`ScheduleTree::to_json()` / `parse_json()`, sharing
  PGAS's standalone RFC 8259 `JsonParser` with `HardwareProfile` and
  `PGASTuningConfig`), alongside Halide's C++ `schedule_source` body
  (`ScheduleEmitter`). Disk cache entries (`cache_dir`), worker IPC
  (`halide_pgas_worker`), and explicit `schedule_in` / `schedule_out` files all
  consume and emit canonical `ScheduleTree` JSON, replaying directives directly
  onto the live `Pipeline`'s `Func`s in $\<1;\\text{ms}$.
- **Justification**: While `GenGen -e schedule` requires C++ statements in
  `AutoSchedulerResults::schedule_source`, C++ source requires recompilation,
  cannot be `#include`d from Python (`halide.Pipeline`), and is brittle to parse
  or diff. Canonical JSON `ScheduleTree` serialization provides forward- and
  backward-compatible named fields as new scheduling directives are added,
  zero-compile replay in both C++ and Python, clean git diffs, and direct input
  seeding for `partial`, `refine`, and cross-silicon `retarget` workflows.

### Decision 7: Algebraic Spanning Grammar + Nine Domain-Independent Invariants + CEGAR

- **Choice**: Strictly separate **legality and completeness** (the schedule
  grammar) from **optimality** (empirical `Target::Profile` measurement +
  counterexample-guided repair) via **nine domain-independent compiler
  invariants**—zero motif-specific `if/else` heuristics or special code paths:
  01. **Footprint-Invariance Hoisting ($\\Delta\\text{box}(u, L) = 0$)**: Along
      any consumer LCA loop path, hoist producer $u$ outward across every loop
      $L$ where `Internal::box_required` does not shrink ($|\\text{box}(u, L)| =
      |\\text{box}(u, \\text{parent}(L))|$, including promoting to
      `compute_root` when $|\\text{box}(u, L\_{\\text{par}})| \\ge
      |\\text{box}(u, \\text{root})|$ across $>1$ parallel tasks/blocks). One
      law subsumes 0D scalars, small matrices, 1D LUTs, and outer-tile-invariant
      patch slices.
  02. **Uniform Edge Staging (`Call::Image` $\\equiv$ `Call::Halide`) &
      `MemoryType::Register` Promotion**: Evaluate reuse $\\text{evals}(v, L) /
      |\\text{box}(u, L)|$ identically on input buffer wrappers and intermediate
      `Func` edges to synthesize `.in(v)` staging panels (`GPUShared` / L1
      `Stack`), and promote block- or thread-scoped producers with
      constant-extent per-thread subtiles (`bound_extent`) directly to
      `MemoryType::Register` (`PromoteGPURegisters`).
  03. **Pure Byte-Capacity Placement (Zero Stage/Update Count Gates)**: Govern
      sliding-window segments, multi-stage subtile/scanline fusion, register
      residency, and multi-scale pyramid cuts strictly by exact `box_required`
      bytes $\\le C\_{\\text{reg/L1/L2/Shared}}$ and coordinate constancy—never
      by stage counts or `num_update_definitions()`.
  04. **Variance-Guided Loop Commutation (`Var` $\\leftrightarrow$ `RVar`) &
      AST-Bounded Unrolling**: Separate cross-coordinate sequential recurrences
      from pointwise order-sensitive reductions; commute stride-1 SIMD `Var`
      loops *inside* `RVar` loops whenever `RDom::where` predicates or `Select`
      (`mux`) selectors depend on `RVar`s and not on the SIMD `Var`, unrolling
      constant `RVar`s up to an instruction-cache AST budget.
  05. **Semantics-Preserving `.specialize()` & Per-Node LCA Coordinate Search**:
      Emit chained single-equality `.specialize(dim.min() == M)` /
      `.specialize(dim.extent() == E)` fast paths on symbolic small axes from
      Phase 1 bounds, and step individual producers independently up and down
      their consumer LCA loop chain in Phase 4 using per-`Func` profiler
      counters.
  06. **Multi-Consumer Cone Splitting (`Func::clone_in`)**: When a producer
      feeds disjoint consumer loop trees ($\\text{LCA}(C) = \\text{root}$),
      partition $C$ into connected LCA cones ${G_j}$ via `.clone_in()` whenever
      Roofline recompute cost $\\sum_j T\_{\\text{ALU}}(u, G_j) \<
      T\_{\\text{ALU}}(u, \\text{root}) +
      2|\\text{Bytes}_{\\text{DRAM}}(u)|/\\text{BW}_{\\text{DRAM}}$ and each
      cone fits in L1/Shared.
  07. **Coprime Stride Padding ($\\gcd(\\text{RowStride},
      N\_{\\text{banks/sets}}) = 1$)**: Pad `GPUShared` panel strides and
      multi-row CPU ring/tile strides by one alignment quantum via
      `.align_storage()` whenever row stride aliases `gpu.shared_memory_banks`
      or `cache_hierarchy.l1d_set_stride_bytes`, eliminating GPU bank conflicts
      and CPU cache-set thrashing number-theoretically.
  08. **Hardware-Parametric Vectorized Staging & Warp-Lane Mapping
      (`GPULane`)**: Split contiguous GPU `.in()` staging axes by $v = \\max(1,
      \\lfloor \\text{gpu.max_vector_load_bytes} / |T| \\rfloor)$ when panel
      width $\\ge v \\cdot N\_{\\text{threads}}$ (adapting automatically across
      GPU architectures' widest coalesced load/store widths), and bind
      warp-width contiguous dimensions/reductions to `gpu_lanes`
      (`gpu.warp_or_simdgroup_width`) so Halide lowers intra-warp reductions to
      register shuffles.
  09. **Boundary-Clamp Amortization in Edge Staging**: Include eliminated
      boundary-clamp/select ALU ops ($\\text{taps} \\times \\text{ops}(u)$) in
      the edge-staging Roofline inequality so multi-tap `BoundaryConditions`
      wrappers stage once per tile in L1/`GPUShared` instead of evaluating clamp
      branches at every stencil tap.
  10. **Operand Reuse-Matrix Axis Selection & Two-Level `.in().in()` Register
      Staging**: Construct the pure-axis $\\times$ `RVar`-operand incidence
      matrix $M[d, e]$ to identify outer-product contractions where one operand
      is stride-1 along $d$ and another is invariant along $d$
      (`preferred_reuse_lane_dim`), permute internal producer `storage_order` to
      match, and chain `.in(consumer).in()` register vector load wrappers on
      unrolled contractions.
  11. **AST Modular Phase Alignment ($P_d = \\operatorname{lcm}$) &
      Narrow-Integer SIMD Widening**: Extract modular phase periods $P_d =
      \\operatorname{lcm}\_k p_k \\le P\_{\\max}$ (`v % p`, `(v + c) % p`) and
      minimum AST operand/cast byte width $b\_{\\min}$, widening natural SIMD
      lanes by $|T| / b\_{\\min}$ on mixed-width integer stages and unrolling
      inner phase-aligned loops by $P_d$ so `UnrollLoops` + `Simplify` fold away
      per-pixel phase branches.
  12. **Symbolic Finite-Difference Sublinear Brick Staging**: Probe producer
      required box growth across interior consumer windows $W \\in \\{32,
      128\\}$ via `Internal::box_required`; whenever $0 \<
      \\Delta\\text{ext}\_p(128) / \\Delta\\text{ext}\_p(32) \\le 2.5$
      (capturing `cast<int>(floor(x / s))`, rational pyramids, and 3D bilateral
      grids without pattern matching), cut at the coarse source and
      cooperatively stage its compact per-tile brick into `GPUShared` / L1
      `Stack` across subgraphs.
  13. **Hardware Software Pipelining (`GPUSharedAsync` `cp.async`, Guarded CPU
      `.async()`, `.prefetch()`, & `.gpu_max_registers()`)**: Upgrade
      cooperative `GPUShared` panels on `sm_80+` to `MemoryType::GPUSharedAsync`
      (`cp.async`) when all 10 PTX unpredicated bare-load invariants hold; emit
      CPU `.async()` strictly on non-hoisted, forward-folded (`factor >= 2`)
      `StoreAtComputeAt` producers whose non-inline upstream dependencies reside
      outside `store_at`; emit CPU `.prefetch()` on streaming `ComputeRoot`
      inputs; and sweep `.gpu_max_registers(DeviceAPI::CUDA, R)` occupancy
      targets during Phase 4 coordinate descent.
- **Justification**: A bag of `if/else` heuristics fails silently on novel DAG
  topologies (5D contractions, transposed scans, custom `extern`s) and encodes
  hidden LLVM assumptions. An algebraic spanning set constrained by physical
  invariants guarantees semantic equivalence and candidate coverage, while CEGAR
  self-corrects unexpected compiler/hardware pathologies.

### Decision 8: Partial Schedules, Recursive Multi-Pass Refinement, & Hardware Retargeting (`autoscheduler.mode`)

- **Choice**: Extend `ScheduleTree` into a bidirectional IR representation via
  `ScheduleTree::lift_from_pipeline(pipeline)` and per-`Func`
  `ScheduleLockFlags` (`LockPlacement`, `LockStorage`, `LockStages`,
  `LockSplitFactors`), making PGAS a **monotonic schedule refinement operator**
  $\\text{PGAS}: \\text{Pipeline}\_{\\text{in}} \\to
  \\text{Pipeline}\_{\\text{out}}$ with $T(\\text{out}) \\le T(\\text{in})$
  across four composable modes
  (`autoscheduler.mode=auto|full|partial|refine|retarget`):
  1. **`partial` (Anchor / "Sketch + Autoschedule" Mode)**: Preserves all
     user-authored placements, storage layouts, and stage directives as locked
     anchors while spanning placements, splits, and storage across untouched
     stages (allowing unscheduled producers to legally `compute_at` / `store_at`
     user-defined loop `Var`s).
  2. **`refine` (Recursive Refinement Mode, $\\text{PGAS}^k$)**: Lifts an
     existing complete schedule (handwritten or from a prior PGAS pass) as Seed
     Candidate #0, profiles it first to collect exact per-`Func` counters and
     baseline wall-clock latency, freezes cold stages ($\<5\\%$ runtime share),
     and concentrates the entire budget on sub-lattice exploration and CEGAR
     repairs over the top bottleneck stages.
  3. **`retarget` (Cross-Silicon Retargeting Mode)**: Locks existing
     `compute_at` / `store_at` / `compute_root` placement skeletons while
     unlocking split, vector, and unroll factors to re-synthesize
     hardware-optimal parameters for a new CPU/GPU `HardwareProfile`.
  4. **`auto` *(default)***: Automatically selects `full` when no user schedule
     directives are present, `partial` when a proper subset of stages is
     scheduled, and `refine` when all non-trivial stages already carry schedule
     directives.
- **Justification**: Existing Halide autoschedulers (`Mullapudi2016`, `Li2018`,
  `Adams2019`) reject partially or previously scheduled pipelines. Supporting
  partial anchors, recursive multi-pass tuning, and cross-silicon retargeting
  turns PGAS into an interactive human-in-the-loop and iterative fixed-point
  optimizer without sacrificing safety or monotonicity.

### Decision 9: Externalized JSON Rule Configuration (`PGASTuningConfig`) — Zero Hardcoded Literals

- **Choice**: Externalize all tunable rule, DAG partitioning, grammar, pruner,
  and search thresholds into `PGASTuningConfig` (`default_config.json`,
  overridable via `autoscheduler.config=<path.json>`), forbidding hardcoded
  threshold literals inside rule implementations (`DAGAnalyzer`, `Rule*`,
  `AnalyticalPruner`, `TournamentSearch`).
- **Justification**: Separating structural compiler mechanisms from numeric
  policy parameters keeps every rule subroutine transparent and testable, allows
  domain- or target-specific tuning without recompiling `Halide_ProfileGuided`,
  and automatically incorporates active configuration state into the SHA-256
  `ScheduleCache` key.

______________________________________________________________________

## 4. Detailed Subsystem Design

### 4.1 `HardwareProfile` Schema & Analytical Pruning Equations

```json
{
  "arch_family": "arm64",
  "core_topology": {
    "performance_cores": 6,
    "efficiency_cores": 4,
    "smt_threads_per_core": 1,
    "thread_stack_bytes": 524288,
    "scheduler_policy": "p_cores_only"
  },
  "simd": {
    "vector_bits": 128,
    "fp16_native": true,
    "dot_product_i8": true,
    "num_vector_registers": 32
  },
  "cache_hierarchy": {
    "l1d_bytes_per_core": 65536,
    "l1d_set_stride_bytes": 8192,
    "l2_bytes_per_core": 4194304,
    "l2_shared_across_cluster": true,
    "slc_or_l3_bytes": 16777216,
    "cache_line_bytes": 64,
    "tlb_entries": 1024,
    "page_size_bytes": 16384
  },
  "memory_system": {
    "sustained_dram_bw_gbps": 68.0,
    "peak_fp32_gflops": 1200.0,
    "ridge_point_flops_per_byte": 17.6
  },
  "gpu": {
    "present": true,
    "compute_units": 16,
    "warp_or_simdgroup_width": 32,
    "max_threads_per_threadgroup": 1024,
    "threadgroup_memory_bytes": 32768,
    "max_registers_per_thread": 255,
    "max_vector_load_bytes": 16,
    "shared_memory_banks": 32,
    "shared_bank_width_bytes": 4
  }
}
```

Five algebraic pruning rules filter candidate `ScheduleTree`s before LLVM/device
compilation:

1. **L1D & Per-Thread OS Stack Working-Set Cap**:
   $$\\text{WorkingSet}\_{L1}(T_x, T_y) \\le 0.75 \\times
   \\text{l1d_bytes_per_core}, \\qquad \\text{Alloc}\_{\\text{Stack}} \\le
   \\min(\\text{stack_alloc_max_bytes},\\; \\text{stack_thread_fraction} \\times
   \\text{thread_stack_bytes})$$ where `thread_stack_bytes` is probed
   dynamically from the host OS/ABI (`GetCurrentThreadStackLimits` on Windows,
   `pthread_attr_getstacksize` on macOS/Linux) with per-target OS defaults
   (`1 MiB` Windows/Android, `512 KiB` macOS/iOS worker pthreads, `8 MiB` Linux,
   `256 KiB` Wasm/Hexagon).
2. **Cluster-Shared L2 Line/Tile-Buffer Cap**: $$\\text{WorkingSet}_{L2}(T_x,
   T_y) \\le \\frac{0.75 \\times
   \\text{l2_capacity}}{N_{\\text{shared_threads}}}$$ where
   $\\text{l2_capacity}$ is cluster-shared L2 when `l2_shared_across_cluster` is
   true ($N\_{\\text{shared_threads}} = \\text{active_threads_in_cluster}$) and
   per-core L2 otherwise ($N\_{\\text{shared_threads}} =
   \\text{smt_threads_per_core}$).
3. **Span-Aware TLB Page Thrashing Guard** (injects outer channel or $x$-strip
   split on violation): $$\\text{Pages}_{\\text{plane}}(T_x, T_y) =
   \\min!\\left(\\left\\lceil \\frac{\\text{RowStrideBytes} \\cdot
   \\text{ActiveRows}}{\\text{page_size_bytes}} \\right\\rceil,;
   \\text{ActiveRows} \\cdot \\left(\\left\\lceil
   \\frac{\\text{TileSpanBytes}(T_x)}{\\text{page_size_bytes}} \\right\\rceil +
   1\\right)\\right)$$ $$\\text{ActivePages}(T_x, T_y, C) = \\sum_{b \\in
   \\text{buffers}} \\sum\_{c=1}^{C_b} \\text{Pages}\_{\\text{plane}, b, c}(T_x,
   T_y) \\le 0.80 \\times \\text{tlb_entries}$$
4. **Live-Range SSA Vector Register Cap**: $$\\text{MaxUnroll}(s) =
   \\max!\\left(1,; \\left\\lfloor \\frac{0.75 \\times
   N\_{\\text{vec_regs}}}{N\_{\\text{live_SSA}}(s)} \\right\\rfloor\\right)$$
   where $N\_{\\text{live_SSA}}(s)$ counts distinct live SSA `Let` and `Call`
   vector values in stage $s$'s Halide IR.
5. **Exact `boxes_required` Footprints & Strict Pareto Dominance**: Candidate
   allocation sizes $B(f, l)$ at loop level $l$ are computed via Halide's
   `Internal::boxes_required` interval analyzer. A feasible candidate $c_1$
   prunes $c_2$ prior to compilation **only under strict physical Pareto
   dominance** ($\\text{FLOPs}(c_1) \\le \\text{FLOPs}(c_2)$,
   $\\text{Bytes}\_{\\text{DRAM}}(c_1) < \\text{Bytes}\_{\\text{DRAM}}(c_2)$,
   and $T\_{\\text{sync}}(c_1) \\le T\_{\\text{sync}}(c_2)$); all non-dominated
   points along the compute-vs.-bandwidth Pareto frontier advance to empirical
   `Target::Profile` selection.

### 4.2 Algebraic Spanning `ScheduleTree` Grammar & IR-Driven Generators

Rather than heuristic `if/else` pattern guesses, PGAS generates a **spanning set
of provably legal `ScheduleTree` ASTs** constrained by exact interval/box
feasibility (`Internal::boxes_required`, `can_prove`, `prove_associativity`):

1. **IR-Divisor, Hardware-Boundary, & 2D Core-Grid Split Synthesis**: Candidate
   split factors for an axis of extent $E$ and element size $|T|$ are derived
   dynamically from the union of vector-lane multiples $k \\cdot V$ ($k \\le
   k\_{\\max}$), cache-line and page boundaries ($\\text{cache_line_bytes}/|T|$,
   $\\text{page_size_bytes}/\\text{row_stride_bytes}$), 1D core-wave partition
   divisors $\\lceil E / (m N\_{\\text{threads}}) \\rceil$, 2D aspect-balanced
   core-grid divisors $\\lceil E / \\sqrt{m N\_{\\text{cores}}} \\rceil$
   (minimizing stencil apron surface-to-volume ratio), exact integer divisors of
   $E$ near hardware boundaries, and bracketing powers of two snapped to
   rational scaling denominators $q$.
2. **Producer–Consumer Dominance Lattice & Nine Unified Algebraic Invariants**:
   For each producer $P$ and the lowest common ancestor loop path
   $\\text{LCA}(C_1, \\dots, C_n) = [L_0, L_1, \\dots, L_m]$ of its effective
   consumer stages, valid placements form a finite lattice bounded below by
   `compute_inline` (including sparse-domain work-reducing inlining whenever
   $\\sum_c T_c P\_{\\text{root}}(c) \\le \\tau\_{\\text{work}}
   P\_{\\text{root}}(P)$) and above by `compute_root`, governed by nine
   domain-independent laws:
   - **Footprint-Invariance Hoisting ($\\Delta B(P, L) = 0$)**: Any candidate
     loop $L_k$ with $|B(P, L_k)| = |B(P, L\_{k-1})|$ hoists outward to
     $L\_{k-1}$ (and to `compute_root` when $|B(P, L_0)| \\ge |B(P,
     \\text{root})|$ across $N\_{\\text{tasks}} > 1$), eliminating redundant
     recomputation of loop-invariant scalars, matrices, LUTs, and outer-tile
     slices.
   - **Uniform Edge Staging (`Call::Image` $\\equiv$ `Call::Halide`) & Boundary
     Clamp Amortization**: Every read edge $e=(P \\to C)$—whether $P$ is an
     input buffer wrapper, a `BoundaryConditions` clamp wrapper, or a computed
     `Func`—evaluates Roofline benefit across both DRAM byte reuse and
     eliminated multi-tap boundary-clamp ALU ops ($\\text{taps} \\times
     \\text{ops}(P)$) to stage reused panels via `P.in(C)` (`GPUShared` on GPU;
     aligned L1 `Stack` on CPU), while promoting coarsened block/thread
     accumulators with `.bound_extent()` to `MemoryType::Register`.
   - **Pure Byte-Capacity Fusion (Zero Stage/Update Count Proxies)**: Sliding
     segments, multi-update `Func` fusion, and pyramid cuts check only exact
     live bytes $\\sum\_{f \\in \\text{Active}(l)} |B(f, l)| \\le
     C\_{\\text{cache}}(l)$ and coordinate constancy—fusing 35-update per-thread
     matrices into registers, full narrow ISP chains into L1D, and L2-resident
     coarse pyramid tails without stage-count or octave-modulo heuristics.
   - **Variance-Guided Loop Commutation**: Updates without cross-coordinate
     self-dependencies (`!has_sequential_self_dep && !has_scatter_store`)
     commute stride-1 SIMD loops *inside* `RVar`s whenever `RDom::where`
     predicates or `Select` (`mux`) conditions are invariant to the SIMD axis,
     unrolling constant `RVar`s up to an I-cache AST op budget.
   - **Guarded `.specialize()` Fast Paths**: Output stages emit chained
     single-equality `.specialize(dim.min() == M).specialize(dim.extent() == E)`
     clauses for small symbolic axes observed in Phase 1, enabling
     `SimplifySpecializations` constant substitution while preserving exact
     runtime fallback.
   - **Multi-Consumer Cone Splitting (`Func::clone_in`)**: When consumers $C$
     span disjoint `compute_root` loop trees ($\\text{LCA}(C) = \\text{root}$),
     splits $C$ into connected LCA cones via `P.clone_in(C_j)` whenever total
     Roofline recompute cost is strictly lower than global DRAM write + read
     round-trip latency and each cone fits in L1/`GPUShared`.
   - **Coprime Stride Padding ($\\gcd(\\text{RowStride},
     N\_{\\text{banks/sets}}) = 1$)**: Pads internal multi-row `GPUShared`
     panels and CPU ring/tile buffers by one alignment quantum via
     `.align_storage()` whenever row stride aliases `gpu.shared_memory_banks` or
     `cache_hierarchy.l1d_set_stride_bytes`, preventing shared-memory bank
     serialization and L1D cache-set conflict misses.
   - **Hardware-Parametric Vectorized Staging & `GPULane` Mapping**: Splits
     contiguous GPU `.in()` staging axes by $v = \\max(1, \\lfloor
     \\text{gpu.max_vector_load_bytes} / |T| \\rfloor)$ (adapting to each GPU
     architecture's widest coalesced vector transaction width) and binds
     warp-width (`gpu.warp_or_simdgroup_width`) contiguous reductions/loops to
     `gpu_lanes` (`LowerWarpShuffles`).

| Brittle Heuristic (Avoided)                    | Formal IR-Driven Generator (Implemented)                                                                                                                                                                                                                                |
| :--------------------------------------------- | :---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| *"If `c` is 3 or 4, reorder/bound `c`."*       | **Symbolic Stride-1 Discovery & Guarded `.specialize()`**: Votes on $\\partial\\text{addr}/\\partial d = 1$ for $d^\*$, emits 2D L1 transpose tiles on crossed axes, and chains `.specialize(min == M).specialize(extent == E)` on small symbolic axes.                 |
| *"If LUT or small matrix, `compute_root`."*    | **Footprint-Invariance Hoisting ($\\Delta B = 0$)**: Hoists any producer across consumer loops (up to `compute_root`) whenever `Internal::box_required` stops shrinking—handling 0D scalars, $4\\times 3$ matrices, $1024$-entry LUTs, and outer-tile slices uniformly. |
| *"If pyramid, cut every 2nd octave."*          | **Rational Jacobian ($p/q$) & Pure L2 Capacity Cuts**: Snaps splits to $\\text{lcm}(q)$ and cuts multi-scale downsampling stages only when `estimated_root_bytes` exceeds L2 share, fusing entire geometric $\\sum 4^{-k}$ coarse pyramid tails in L2.                  |
| *"Special-case GEMM / conv / Cholesky."*       | **Uniform `.in()` Edge Staging & `MemoryType::Register` Promotion**: Stages high-reuse input/producer edges via `.in(consumer)` (`GPUShared` / L1 `Stack`) and promotes constant-subtile (`bound_extent`) multi-stage reductions/solvers to `MemoryType::Register`.     |
| *"Fuse fixed $N$ stages; cap `RVar` product."* | **Byte-Capacity Segments & Variance-Guided Commutation**: Bounds sliding segments strictly by L1D/L2 bytes, commutes SIMD loops inside `Var`-invariant `where`/`mux` `RVar`s, and bounds constant `RVar` unrolling by total unrolled AST ops.                           |

```mermaid
flowchart LR
    DAG["Subgraph DAG + Exact boxes_required<br/>(Reverse Topo Order)"] --> R1
    R1["Rule 1: Dominance Lattice<br/>compute_inline &prec; compute_at(l_in)<br/>&prec; store_at(l_out)+compute_at(l_in)<br/>&prec; compute_at(l_out) &prec; compute_root"] --> R2
    R2["Rule 2: Algebraic Split Synthesis<br/>IR Divisors &cup; k&middot;V &cup; CacheLine/Page<br/>Rational Jacobian q-alignment &amp; Transpose Tiles"] --> R3
    R3["Rule 3: Parallelism-Deficit RDom<br/>P_pure &lt; 2&middot;N_cores &rArr; prove_associativity + .rfactor()<br/>Scatter .atomic() | Recurrence orthogonal SIMD"] --> R4
    R4["Rule 4: Dependency &amp; Resource CSP<br/>Stride-1 d* binding, Live-SSA Register Cap,<br/>.never_partition_all(), Equivalence-by-Construction"]
```

Key Halide semantic legality and hard resource invariants enforced by
construction (see [`HalideSchedulingGuide.md`](HalideSchedulingGuide.md)):

- **Capacity-Driven Dominance-Lattice Cut Boundaries**: Rather than hardcoded
  stage-hop limits, reverse-topological lattice traversal accumulates exact
  box-inferred working-set bytes $\\sum |B(f, l)|$ and substituted AST
  complexity at each enclosing loop $l$; a producer promotes to `compute_root()`
  strictly when adding $B(P, l)$ would violate $C\_{L1}$ /
  $C\_{L2,\\text{thread}}$ or exceed the compiler AST tractability cap.
- **Dependency-Preserving Permutations & Stride-1 Binding**: Loop reorderings,
  fusions, vectorizations, and `.rfactor()` reductions are emitted only after
  verifying dependency legality (`can_prove` on loop-carried self-reads and
  `prove_associativity` on `RDom` updates). Non-stride-1 pure axes enumerate
  both inner-to-consumer and outer-to-consumer placements in the spanning set
  without domain-specific channel-count guesses.
- **Stage-Specific `TailStrategy`**: Pure stages use `ShiftInwards` when
  provably in-bounds; update stages (`f.update(k)`), `RVar` splits, and
  constrained dimensions use `GuardWithIf`.
- **Zero Per-Tile Heap Allocations**: Any `compute_at` / `store_at` producer
  nested inside a `parallel` loop either fits constant bounds in
  `MemoryType::Stack` ($\\le 12;\\text{KB}$) or emits `.hoist_storage()` to
  hoist allocation outside the parallel task loop, paired with `.fold_storage()`
  for monotonic sliding windows and `.align_storage()` to vector/cache-line
  multiples.
- **GPU Unified Dispatch & Portable Workgroup Legality**: GPU `compute_root()`
  kernels emit `.never_partition_all()`, bind `d^\*` and constant-extent inner
  loops inside `(tx, ty)` `GPUThread` loops (avoiding hidden threadgroup
  barriers), clamp workgroup products to $\\le T\_{\\max}$ ($256$ on portable
  OpenCL/Vulkan/WebGPU), and stage block-level producers in
  `MemoryType::GPUShared` without nested `gpu_blocks`.
- **Tuple, Wrapper & Sequential Recurrence Handling**: Multi-output Tuple
  `Func`s share unified loop/storage schedules; sibling stages with matching
  domains fuse via `compute_with`; non-associative sequential `RDom`
  self-dependencies keep their `RVar` serial while vectorizing and tiling
  orthogonal pure axes (emitting 2D L1 transpose tiles when stride-1 axes
  cross).

### 4.3 Online Surrogate Cost Modeling, Available Options, & CEGAR

#### 4.3.1 Roofline-Regularized Ephemeral NNLS Explained

**Roofline-Regularized Ephemeral NNLS** is an online, single-build surrogate
cost model that ranks candidate schedule mutations inside PGAS without offline
training data while preventing physically impossible predictions when sample
counts are small ($N \\approx 15\\text{--}50$). Its three functional mechanisms
address distinct failure modes of learned autoschedulers:

- **NNLS (Non-Negative Least Squares)**: Models stage execution time as a
  non-negative linear combination of physical hardware work metrics ($\\beta_k
  \\ge 0$), enforcing the physical invariant that adding instructions, memory
  traffic, or barriers can never reduce predicted runtime.
- **Ephemeral**: Initializes weights from `HardwareProfile`, fits exclusively on
  the $15\\text{--}50$ profiler observations gathered during the active
  compilation, and discards them when the build completes—eliminating staleness
  across Halide or LLVM revisions.
- **Roofline-Regularized**: With $6$ features and $15\\text{--}30$ observations,
  unregularized least squares overfits collinear features (e.g.,
  $x\_{\\text{ALU}}$ scaling alongside $x\_{L1}$). Prior-centered Ridge
  regularization shrinks $\\beta$ toward the target's analytical Roofline
  reciprocal-throughput vector $\\beta_0$ rather than toward zero.

For each profiled stage observation $i \\in {1, \\dots, N\\}$, PGAS pairs the
measured exclusive runtime $y_i$ (`halide_profiler_func_stats`) with a
6-component non-negative physical work vector $x_i \\in \\mathbb{R}\_{\\ge
0}^6$:

1. $x\_{i,1}$: Effective vector/scalar ALU operations ($\\text{points_computed}
   \\times \\text{ops_per_point} / \\text{simd_lanes}$),
2. $x\_{i,2}$: L1-resident load/store bytes,
3. $x\_{i,3}$: L2-resident tile/ring-buffer bytes,
4. $x\_{i,4}$: DRAM + host$\\leftrightarrow$device transfer bytes
   (`bytes_loaded + bytes_stored` at root + `copy_to_host`/`copy_to_device`),
5. $x\_{i,5}$: Parallel task / kernel launch & heap allocation count
   (`parallel_tasks` + `num_allocs`),
6. $x\_{i,6}$: Scalarization & non-unit-stride penalty
   (`scalar_loads + scalar_stores + 4 * (gathers + scatters)`).

PGAS solves the **prior-centered, scale-invariant, relative-error weighted
NNLS** quadratic program in $< 0.1;\\text{ms}$ via matrix augmentation and
active-set Lawson–Hanson NNLS (~40 lines of dependency-free C++):

$$\\min\_{\\beta \\ge 0} \\sum\_{i=1}^{N} w_i \\left(x_i^\\top \\beta -
y_i\\right)^2 + \\lambda(N) \\left| D(\\beta - \\beta_0) \\right|\_2^2 ;=;
\\min\_{\\beta \\ge 0} \\left| \\begin{bmatrix} W^{1/2} X \\\\
\\sqrt{\\lambda(N)}\\, D \\end{bmatrix} \\beta - \\begin{bmatrix} W^{1/2} y \\\\
\\sqrt{\\lambda(N)}\\, D \\beta_0 \\end{bmatrix} \\right|\_2^2$$

where:

- **Relative-Error Weighting ($w_i = 1 / \\max(y\_{\\text{floor}}, y_i)^2$)**:
  Minimizes relative percentage error rather than raw nanosecond error so a
  single $20;\\text{ms}$ stage cannot drown out twenty $0.5;\\text{ms}$ stages.
- **Roofline Hardware Prior ($\\beta_0 \\in \\mathbb{R}\_{>0}^6$)**: $\\beta_0 =
  \\left\[\\frac{1}{\\text{PeakFLOPs}}, \\frac{1}{\\text{BW}_{L1}},
  \\frac{1}{\\text{BW}_{L2}}, \\frac{1}{\\text{BW}_{\\text{DRAM}}},
  \\tau_{\\text{task}}, \\tau\_{\\text{gather}}\\right\]^\\top$ from
  `HardwareProfile`.
- **Scale-Invariant Normalization ($D = \\text{diag}(\\beta_0^{-1})$)**:
  Penalizes fractional deviations $(\\beta_k - \\beta\_{0,k})/\\beta\_{0,k}$
  uniformly across heterogeneous units ($\\text{ns/byte}$ vs. $\\text{ns/op}$).
- **Sample-Adaptive Regularization ($\\lambda(N) = \\lambda_0 / \\max(1, N)$)**:
  Stays anchored to $\\beta_0$ at small sample counts ($N \\le 15$) and adapts
  smoothly to the active Halide + LLVM backend as observations accumulate.

| Failure Mode in Online Autoscheduling | Standard OLS / Zero-Centered Ridge                                                                                      | Roofline-Regularized Ephemeral NNLS                                                                                         |
| :------------------------------------ | :---------------------------------------------------------------------------------------------------------------------- | :-------------------------------------------------------------------------------------------------------------------------- |
| **Negative Cost Hallucinations**      | Collinear features ($x\_{\\text{ALU}}$ vs. $x\_{L1}$) yield $\\beta_k < 0$, tricking search into adding redundant work. | $\\beta \\ge 0$ enforces physical monotonicity: extra work never reduces predicted latency.                                 |
| **Zero-Shrinkage Bias**               | $\\lambda \|\\beta\|\_2^2$ shrinks unobserved features (e.g., DRAM spills when seeds fit in L2) toward $0$.             | $\\lambda \|D(\\beta - \\beta_0)\|\_2^2$ keeps unobserved subsystem costs anchored at physical Roofline latency $\\beta_0$. |
| **Compiler & LLVM Drift**             | Offline MLP weights encode stale LLVM vectorization/spill quirks across upgrades.                                       | Ephemeral single-build fitting adapts $\\beta$ live to the active compiler binary in $< 0.1;\\text{ms}$.                    |

Inside Phase 4, the surrogate drives a three-step **Fit $\\rightarrow$ Screen
$\\rightarrow$ Rank & Verify** loop:

1. **Fit**: After Phase 3 profiles $K$ tournament candidates, extract $(x_i,
   y_i)$ across all measured stages and solve for $\\hat{\\beta}$.
2. **Screen**: Generate $60\\text{--}100$ candidate mutations on the top
   bottleneck `Func`s (tile splits, unroll factors, `compute_at` / `store_at`
   lattice moves, CEGAR repairs) and compute their analytical feature vectors
   $x\_{\\text{cand}}$ without invoking LLVM.
3. **Rank & Verify**: Score all mutations with $\\hat{T}(x\_{\\text{cand}})$,
   compile and benchmark only the top predicted winners, and append newly
   measured $(x\_{\\text{new}}, y\_{\\text{new}})$ pairs to refit
   $\\hat{\\beta}$.

#### 4.3.2 Candidate Online Surrogate Options: Pros, Cons, & Hybrid Strategy

In a single-build compilation loop with $N \\approx 15\\text{--}60$ profiled
evaluations, high-capacity models overfit or add excessive solver latency,
whereas structured low-parameter models offer complementary strengths:

1. **Linear Roofline-Regularized NNLS (`surrogate_mode = "nnls"`)**
   - *Pros*: Ultra-fast ($< 0.1;\\text{ms}$), convex with a unique global
     optimum, zero external dependencies, strictly monotonic ($\\beta \\ge 0$),
     and well-conditioned down to $N = 0$ via $\\beta_0$.
   - *Cons*: Assumes resource costs sum additively ($x^\\top \\beta$), which
     over-predicts latency when out-of-order CPU/GPU execution overlaps ALU work
     with memory prefetching, and cannot model non-monotonic cache cliffs.
2. **Piecewise-Linear Roofline Max-Bottleneck
   (`surrogate_mode = "roofline_max"`)** $$\\hat{T}\_{\\text{roofline}}(x) =
   \\max!\\left(\\beta\_{\\text{ALU}} x\_{\\text{ALU}},; \\beta\_{L1} x\_{L1},;
   \\beta\_{L2} x\_{L2},; \\beta\_{\\text{DRAM}} x\_{\\text{DRAM}}\\right) +
   \\beta\_{\\text{sync}} x\_{\\text{sync}} + \\beta\_{\\text{gather}}
   x\_{\\text{gather}}$$
   - *Pros*: Directly models out-of-order compute/memory overlap and the sharp
     Roofline knee (avoiding wasted unroll mutations on DRAM-starved stages);
     convex piecewise-linear structure fits in $< 0.5;\\text{ms}$ via
     alternating active-subsystem assignment + NNLS while $\\beta_0$ anchors
     inactive subsystems.
   - *Cons*: Slightly less smooth when a stage straddles two nearly tied
     subsystems ($x\_{\\text{ALU}}\\beta\_{\\text{ALU}} \\approx
     x\_{L2}\\beta\_{L2}$), and still monotonic in tile coordinates.
3. **Within-`Func` Pairwise Ranking Hinge (`surrogate_mode = "pairwise_rank"`)**
   $$\\min\_{\\beta \\ge 0} \\sum\_{(A, B) \\in
   \\mathcal{P}\_{\\text{same_func}}} \\max!\\left(0,; 1 - \\text{sign}(y_B -
   y_A)\\,\\frac{(x_B - x_A)^\\top \\beta}{|y_B - y_A|}\\right)^2 +
   \\lambda(N)|D(\\beta - \\beta_0)|\_2^2$$
   - *Pros*: Optimizes relative ordering $\\hat{T}(x_A) < \\hat{T}(x_B)$
     directly within the same `Func`, cancelling per-stage constant baseline
     offsets and cross-stage scale distortion ($10;\\mu\\text{s}$ vs.
     $10;\\text{ms}$) in $< 0.2;\\text{ms}$.
   - *Cons*: Requires $\\ge 2$ distinct measured variants of the same `Func` to
     form pairs, and predicts relative cost differences rather than calibrated
     absolute wall-clock time on unseen stages.
4. **Per-Stage 4D Matérn-5/2 Gaussian Process (`MaternGP4D` in `"hybrid"`)**
   - *Pros*: Captures non-monotonic L1/L2/hardware-prefetcher sweet spots over
     the 4D log-parameter vector $z = \[\\log_2 T_x, \\log_2 T_y, \\log_2
     U\_{\\text{inner}}, \\text{depth}\]$ and balances exploration vs.
     exploitation via closed-form **Expected Improvement ($\\text{EI}$)**; exact
     $O(N^3)$ Cholesky for $N \\le 32$ runs in $< 0.05;\\text{ms}$.
   - *Cons*: Poorly suited to discrete cross-stage tree edits (`compute_inline`
     vs. `compute_root` vs. `.rfactor()`) and suffers from the curse of
     dimensionality above $\\sim 6$ dimensions.
5. **Online Gradient-Boosted Decision Trees / Random Forests *(Omitted)***
   - *Pros*: Naturally handles mixed discrete and continuous schedule features.
   - *Cons*: Step-function leaves cannot extrapolate outside observed tile
     sizes, overfit severely at $N < 50$, violate physical monotonicity, and
     incur $5\\text{--}20;\\text{ms}$ fitting overhead.
6. **Online Neural Network / MLP *(Omitted)***
   - *Pros*: Expressive on large offline corpora (`Adams2019`).
   - *Cons*: Requires $N > 500$ samples to generalize, adds
     $50\\text{--}500;\\text{ms}$ training latency, and reintroduces the sample
     starvation and instability PGAS is designed to eliminate.

| Online Surrogate Model          | Best Use Case                                          | Sample Efficiency ($N < 30$) | Solver Overhead              | Verdict                                                            |
| :------------------------------ | :----------------------------------------------------- | :--------------------------- | :--------------------------- | :----------------------------------------------------------------- |
| **Roofline-Regularized NNLS**   | Fast global screening across all stages                | Very High                    | $< 0.1;\\text{ms}$           | **Implemented (`nnls`)** — simplest deterministic baseline.        |
| **Roofline Max-Bottleneck**     | Stages mixing heavy compute & memory prefetch          | Very High                    | $< 0.5;\\text{ms}$           | **Implemented (`roofline_max`)** — fixes additive overlap bias.    |
| **Pairwise Rank-NNLS**          | Ordering top-$k$ mutations within the same `Func`      | Very High                    | $< 0.2;\\text{ms}$           | **Implemented (`pairwise_rank`)** — aligns loss with ranking.      |
| **Per-Stage 4D Matérn GP**      | Non-monotonic $(T_x, T_y, U)$ sweet spots on hot stage | High (in $\\le 4\\text{D}$)  | $< 0.05;\\text{ms}$          | **Implemented (in `hybrid`)** — scoped to hot-stage numeric sweep. |
| **Online GBDT / Random Forest** | Discrete + continuous hybrid trees                     | Moderate–Low                 | $5\\text{--}20;\\text{ms}$   | **Skipped** — cannot extrapolate; overfits $N < 50$.               |
| **Online Neural Network (MLP)** | High-dimensional DAG embeddings                        | Poor ($N > 500$)             | $50\\text{--}500;\\text{ms}$ | **Skipped** — sample-starved in single-build loops.                |

**Recommended Default (`search.surrogate_mode = "hybrid"`)**: PGAS combines the
first four mechanisms without external dependencies—fitting the **Roofline
Max-Bottleneck** model (with $w_i = 1/y_i^2$ and $D =
\\text{diag}(\\beta_0^{-1})$), refining $\\beta$ via **Pairwise Rank** loss over
same-`Func` tournament pairs, and activating the **4D Matérn-5/2 GP
($\\text{EI}$)** on the dominant bottleneck stage's numeric $(T_x, T_y,
U\_{\\text{inner}}, \\text{depth})$ candidates when sufficient local
observations exist.

#### 4.3.3 Counterexample-Guided Schedule Repair (CEGAR)

Phase 4 pairs the hybrid surrogate with a closed-loop **CEGAR** engine over the
top bottleneck stages, diagnosing measured profiler anomalies and synthesizing
targeted structural repairs:

- **Symptom A — Low Thread Utilization ($\\eta_i =
  \\text{avg_active_threads}/N\_{\\text{threads}} < 0.5$ despite
  `.parallel()`)**: Load imbalance, task starvation, or cache-line false sharing
  $\\rightarrow$ inject finer `split` granularity on the parallel axis, switch
  pure-stage `TailStrategy` from `GuardWithIf` to `ShiftInwards`, fuse outer
  independent axes, or pad `.rfactor()` / internal storage to cache-line
  multiples (`64 B`).
- **Symptom B — High Exclusive Time + High ALU/Byte Ratio (or zero vector
  loads/stores)**: Scalarized vector loop or LLVM register spilling
  $\\rightarrow$ halve inner unroll factor, snap inner SIMD split to exact
  `natural_vector_size(T)`, or hoist `compute_at` outward out of scalarized
  inner loops.
- **Symptom C — High Exclusive Time + Low ALU/Byte Ratio**: Cache or TLB miss
  stall on intermediate buffers $\\rightarrow$ tighten `compute_at` one level
  deeper along the dominance lattice (guided by `points_required_inwards`) or
  inject an outer 2D L2 tile split.
- **Excess Recompute / Strided Gathers**: High
  `points_computed / points_required_at_root` promotes `compute_at`
  $\\rightarrow$ `store_at + compute_at` (`fold_storage`) or `compute_root`;
  non-zero inner `gathers`/`scatters` swap to the symbolic stride-1 dimension.
- **Per-Node Consumer LCA Ancestor-Chain Search**: Decouples individual
  producers from subgraph-uniform placement enums by walking each bottleneck or
  high-traffic producer independently across every legal scope along its
  consumer LCA loop path (`xi/tx` $\\leftrightarrow$ `xo/xti` $\\leftrightarrow$
  `yi` $\\leftrightarrow$ `rvar/ro` $\\leftrightarrow$ `par/bx`
  $\\leftrightarrow$ `root`), discovering mixed multi-level schedules (e.g.,
  outer-tile producer reuse paired with inner-vector consumer accumulation)
  directly from per-`Func` profiler attribution.

### 4.4 Legality Alignment with `libHalide`, Resource Invariants, & Equivalence

Re-implementing Halide's lowering rules inside a standalone "shadow compiler"
inevitably drifts as `ScheduleFunctions`, `BoundsInference`, `SlidingWindow`,
`StorageFolding`, and GPU codegen evolve. PGAS guarantees exact alignment with
the Halide compiler—and enforces hard resource invariants—through **four
concentric verification layers**:

```mermaid
flowchart LR
    L1["Layer 1: libHalide Internal Provers<br/>can_be_inlined(), can_parallelize_rvar(),<br/>prove_associativity(), box_required()"] --> L2
    L2["Layer 2: Structural Grammar Invariants<br/>LCA dominance, constant Vectorize/Unroll,<br/>GuardWithIf on ComputeAt/update/RVar,<br/>&le;3 GPUBlock/GPUThread dims"] --> L3
    L3["Layer 3: Static CSP &amp; Runtime Sandbox<br/>L1D/L2/GPUShared/TLB/Live-SSA caps +<br/>halide_pgas_worker / custom_malloc<br/>memory_limit &amp; timeout isolation"] --> L4
    L4["Layer 4: Compiler &amp; Equivalence Oracles<br/>Real libHalide lower()/compile_jit() gate,<br/>Phase 5 reference comparison,<br/>CI 1D-5D prime-extent DAG fuzzing"]
```

1. **Layer 1 — Direct Delegation to `libHalide`'s Own Provers (Single Source of
   Truth)**:
   - *Inlining & hazard analysis*: Calls `Function::can_be_inlined()` and
     `Internal::can_parallelize_rvar()` directly rather than approximating stage
     purity.
   - *Reductions*: Calls `Internal::prove_associativity()`
     (`Associativity.cpp`)—the exact prover invoked by `Stage::rfactor()` and
     `AddAtomicMutex`—ensuring non-commutative associative reductions preserve
     outer `RVar` splits while `.atomic()` requires both associativity and
     commutativity.
   - *Allocation footprints*: Calls `Internal::box_required()` (`Bounds.cpp`)
     and unions update `boxes_provided` along non-pure LHS axes, matching
     `BoundsInference` allocation sizing directly.
2. **Layer 2 — Structural Grammar Preconditions (`RuleLegality`)**:
   - Simulates exact pre- and post-fuse loop nests (`simulate_stage_loops`) to
     verify Lowest Common Ancestor (`LCA`) scope dominance (`store_at` strictly
     dominates `compute_at` with no unordered parallel loop in between),
     constant inner extents on `Vectorize`/`Unroll`, `GuardWithIf` on nested
     `ComputeAt`, update, and `RVar` splits (preventing `ShiftInwards` underflow
     on sub-vector tiles), outermost CPU `.parallel()` placement, and $\\le 3$
     `GPUBlock`/`GPUThread` dimensions without nested `gpu_blocks`.
3. **Layer 3 — Static Resource CSP + Runtime Sandbox Enforcement
   (`AnalyticalPruner` & `SandboxedRunner`)**:
   - *Compile-time CSP*: Rejects candidates violating $C\_{L1}$ /
     $C\_{\\text{shared}}$, per-thread cluster $C\_{L2}$,
     `max_threads_per_threadgroup`, span-aware TLB page limits, or live-SSA
     vector register unroll bounds.
   - *Runtime enforcement*: Because static bounds rely on `ArgumentEstimates`
     (which data-dependent scatter/gather stages can exceed at runtime),
     `halide_pgas_worker` (OS `JobObject` / `rlimit`) and `custom_malloc`
     enforce hard runtime `memory_limit_bytes` caps and per-candidate timeouts,
     turning OOMs or driver faults into clean candidate rejections.
4. **Layer 4 — `libHalide` Lowering Gate, Phase 5 Equivalence, & Continuous DAG
   Fuzzing**:
   - *Ground-truth compiler oracle*: Every surviving candidate is lowered and
     JIT-compiled by **`libHalide` itself** inside an isolated `JITUserContext`
     / worker; any subtle multi-pass rejection (`StorageFolding`,
     `SlidingWindow`, `CodeGen_GPU_Dev`) is caught cleanly and discarded without
     aborting `GenGen`.
   - *Phase 5 numerical equivalence*: Compares winning outputs against an
     unscheduled `compute_root()` reference—bit-exact for integers/booleans, and
     `NaN`/`Inf` sign parity plus $|y\_{\\text{cand}} - y\_{\\text{ref}}| \\le
     \\text{atol} + \\text{rtol}\\cdot |y\_{\\text{ref}}|$ (scaled by
     $\\sqrt{N\_{\\text{reduction}}}$ for IEEE-754 reduction reassociation) for
     floating-point types.
   - *CI drift detection (`profile_guided_test_fuzz`)*: Continuously fuzzes the
     grammar, pruner, and legality engine against randomized 1D–5D DAGs
     (non-power-of-two/prime extents, unclamped inputs, rational resampling,
     transposes, associative & sequential `RDom`s, `BoundaryConditions`, and
     `Tuple` outputs), asserting **zero lowering assertions** (`compile_jit`)
     and **100% numerical equivalence** across every generated `ScheduleTree`.

### 4.5 Partial Schedules, Recursive Refinement ($\\text{PGAS}^k$), & Hardware Retargeting

PGAS lifts any pre-existing Halide `FuncSchedule` and `StageSchedule` state into
`ScheduleTree` prior to candidate enumeration
(`ScheduleTree::lift_from_pipeline`), recording fine-grained lock masks per
`FuncScheduleSpec`:

```mermaid
flowchart LR
    InPipe["Input Pipeline<br/>(Unscheduled, Partial, or Full)"] --> Lift
    Lift["ScheduleTree::lift_from_pipeline<br/>Inspect compute_level, store_level,<br/>storage_dims, StageSchedule::touched()"] --> Mode
    Mode{"autoscheduler.mode<br/>(auto | full | partial | refine | retarget)"}
    Mode -->|"partial"| Anchor["Lock User Stages as Anchors<br/>Span Unlocked Sub-Lattice<br/>(compute_at User Loop Vars)"]
    Mode -->|"refine"| Rec["Seed #0 = Lifted Schedule (T_out <= T_seed)<br/>Profile -> Freeze Cold (<5%) Stages<br/>Sub-Lattice + CEGAR on Hot Stages"]
    Mode -->|"retarget"| Ret["Lock Placement Skeleton<br/>Unlock Split / SIMD / Unroll Factors<br/>Re-Synthesize for New HardwareProfile"]
    Mode -->|"full"| Full["Unconstrained Algebraic Spanning<br/>+ Dominance Lattice"]
    Anchor --> Apply["Reset In-Place & Replay Winner<br/>+ Emit Standalone .schedule.h"]
    Rec --> Apply
    Ret --> Apply
    Full --> Apply
```

- **Schedule Lifting Invariants**:
  - `FuncSchedule::compute_level()`, `store_level()`, `hoist_storage_level()`,
    `memory_type()`, `storage_dims()` (reordering, constant `alignment`, and
    `fold_factor`), and `fuse_level()` (`compute_with`) map directly to
    `FuncScheduleSpec`.
  - `StageSchedule::splits()` (`SplitVar`, `FuseVars`, `RenameVar`) and
    `StageSchedule::dims()` (`ForType` annotations and post-split/post-fuse loop
    order) map directly to `StageScheduleSpec`, with `simulate_stage_loops`,
    `ScheduleTree::apply_to_pipeline`, and `ScheduleEmitter` handling both
    pre-fuse and post-fuse `reorder_vars` identically.
- **Anchor Scope & Capacity Accounting (`partial`)**: Locked consumer stages
  publish their exact simulated loop scopes (`stage_scopes[idx]`) into
  `RulePlacement`'s reverse-topological LCA walk so unscheduled producers can
  legally attach via `compute_at` / `store_at` to user-created loop `Var`s,
  while locked `ComputeAt` / `StoreAtComputeAt` allocations are charged against
  `AnalyticalPruner`'s L1D/L2/GPUShared budgets.
- **Monotonic Fixed-Point Convergence (`refine`)**: Recursive invocations
  `p.apply_autoscheduler(target, {"ProfileGuided", {{"mode", "refine"}}})`
  evaluate the lifted input schedule as Seed Candidate #0, freeze stages
  accounting for $\<5\\%$ of profiled runtime, and accept a mutated candidate
  only if it passes Phase 5 numerical equivalence **and** achieves strictly
  lower (or equal) un-profiled wall-clock time ($T(\\text{out}) \\le
  T(\\text{seed})$). Before applying the winning `ScheduleTree` to the caller's
  `Pipeline`, PGAS resets mutable `FuncSchedule`/`StageSchedule` fields in-place
  (preserving `bounds()`, `estimates()`, and `requirements()`) so repeated
  in-memory passes are idempotent and never double-split variables.

### 4.6 Canonical `ScheduleTree` JSON Schema

`ScheduleTree` serializes to and from self-describing RFC 8259 JSON
(`version: 1`) for disk caching, worker IPC, and user-facing `schedule_in` /
`schedule_out` files (preserving backward compatibility with legacy text cache
entries):

```json
{
  "format": "halide_pgas_schedule_tree",
  "version": 1,
  "funcs": [
    {
      "func_index": 1,
      "func_name": "blur_x",
      "placement": "StoreAtComputeAt",
      "compute_at_func": "out",
      "compute_at_var": "pg_yi",
      "store_at_func": "out",
      "store_at_var": "pg_par",
      "hoist_storage": true,
      "memory_type": "Auto",
      "align_dim_var": "x",
      "align_modulus": 8,
      "bound_extents": [{ "dim_var": "c", "extent": 4 }],
      "fold_storage": { "dim_var": "y", "factor": 8, "fold_forward": true },
      "shared_stage_in": {
        "enabled": false,
        "memory_type": "GPUShared",
        "vec_lanes": 1,
        "align_modulus": 0
      },
      "clone_in": [
        { "consumer_func": "out", "compute_at_var": "pg_yi", "vec_lanes": 8 }
      ],
      "specializations": [
        { "dim_index": 2, "min_val": 0, "extent_val": 4 }
      ],
      "stages": [
        {
          "stage_index": 0,
          "splits": [
            { "old_var": "x", "outer_var": "pg_xo", "inner_var": "pg_xi", "factor": 8, "tail": "ShiftInwards", "is_rvar": false }
          ],
          "reorder_vars": ["pg_xi", "pg_xo", "y"],
          "bindings": [
            { "var": "pg_xi", "annotation": "Vectorize", "is_rvar": false }
          ]
        }
      ]
    }
  ]
}
```

______________________________________________________________________

## 5. Implementation Outline (`src/autoschedulers/profile_guided/`)

| Module                         | Source Files                                                                                                                                                    | Responsibilities                                                                                                                                                                                                                                                                                              |
| :----------------------------- | :-------------------------------------------------------------------------------------------------------------------------------------------------------------- | :------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| **1. Plugin & Options**        | `PGASPlugin.cpp`, `PGASOptions.h/.cpp`, `PGASTuningConfig.h/.cpp`, `default_config.json`                                                                        | Registers `ProfileGuided` via `REGISTER_AUTOSCHEDULER(ProfileGuided)`; parses `AutoschedulerParams::extra`, `schedule_in`/`schedule_out` JSON paths, and externalized JSON tuning thresholds (`autoscheduler.config`); manages wall-clock budget deadlines.                                                   |
| **2. Hardware Prober**         | `HardwareProfile.h/.cpp`, `JsonParser.h/.cpp`                                                                                                                   | Self-contained RFC 8259 `JsonParser` + host auto-prober (`GetLogicalProcessorInformationEx` on Windows, `sysctl` on macOS, `/sys/devices/system/cpu` on Linux, dynamic CUDA/DXGI/OpenCL GPU queries, and multi-backend `Target` presets).                                                                     |
| **3. DAG & Proxy Tracer**      | `DAGAnalyzer.h/.cpp`, `TraceAnalyzer.h/.cpp`                                                                                                                    | Extracts `Function` DAG, propagates `ArgumentEstimates`, records call-site multiplicities and `RVar`-bound producer edges, computes pyramid/weight-safe proxy sizes, runs single-pass `halide_trace`, and identifies L2-aware multi-octave structural cuts.                                                   |
| **4. Schedule Grammar**        | `ScheduleTree.h/.cpp`, `RuleGenerator.h/.cpp`, `RulePlacement.h/.cpp`, `RuleTiling.h/.cpp`, `RuleReduction.h/.cpp`, `RuleLegality.h/.cpp`, `RuleHelpers.h/.cpp` | Defines `ScheduleTree` AST, canonical JSON serialization, structural hashing, modular 4-rule CPU/GPU enumeration (`RVar` fusion, folded L1/L2 segments, 2D/3D register micro-kernels, `GPUShared` `Func::in()` staging, small-grid GPU blocks), and `Halide::Func` lowering.                                  |
| **5. Analytical Pruner**       | `AnalyticalPruner.h/.cpp`                                                                                                                                       | Implements L1D/GPUShared working-set bounds (with `RVar`-sliced footprints), cluster-shared L2 & memory caps, span-aware TLB guard, accumulator-aware register pressure caps, and recompute-aware Roofline lower-bound ranking.                                                                               |
| **6. Candidate Runner**        | `SandboxedRunner.h/.cpp`, `pgas_worker_main.cpp`, `RemoteHook.h/.cpp`                                                                                           | Cross-platform `halide_pgas_worker` isolation (Windows JobObject / POSIX `posix_spawn`+`rlimit` via `serialize_pipeline` + JSON `ScheduleTree` IPC), in-process `ProfilerScope` + `custom_malloc` fallback, `exec_hook` remote runner, $200;\\mu\\text{s}$ calibrated harness, and out-of-band LLC scrubbing. |
| **7. Search, Cache & Codegen** | `TournamentSearch.h/.cpp`, `SurrogateModel.h/.cpp`, `ScheduleCache.h/.cpp`, `Sha256Hasher.h/.cpp`, `ScheduleEmitter.h/.cpp`                                     | Simultaneous subgraph tournament, skew-triggered standalone subgraph fallback, grafting + un-profiled wall-clock timing, 4-mode `SurrogateModel` + CEGAR refinement, equivalence verifier, FIPS 180-4 SHA-256 JSON disk cache, and `.schedule.h` C++ emitter.                                                 |
| **8. Test & Evaluation Suite** | `scripts/eval_apps.py`, `test/autoschedulers/profile_guided/`                                                                                                   | Unit, end-to-end, multi-backend GPU codegen (`CUDA`/`Metal`/`Vulkan`/`D3D12`/`OpenCL`/`WebGPU`), Python bindings (`full`/`partial`/`refine`/`retarget`), 1D–5D DAG fuzzing, and sequential `apps/` CPU/GPU benchmarking.                                                                                      |

### Code Simplicity, Clarity & Readability Principles

Every module under `src/autoschedulers/profile_guided/` follows strict
simplicity and readability rules:

- **Plain Data & Linear Phase Boundaries**: Represent DAG metadata,
  `HardwareProfile`, `ScheduleTree` nodes, and profiler metrics as plain C++
  value `struct`s (`std::vector`, `std::optional`, `std::variant`) passed
  cleanly from phase to phase rather than shared mutable state or custom
  intrusive pointer webs.
- **Reuse Existing Halide Machinery**: Use Halide's built-in `visit_with` /
  `mutate_with`, `Bounds.cpp` interval analysis, `Function::deep_copy`,
  `ProfilerScope`, `ParamParser`, and `ASLog` rather than reimplementing IR
  visitors, string-based schedule parsers, or custom containers.
- **Direct 1-to-1 Rule Readability**: Express each grammar rule, pruning
  inequality, and coordinate-descent mutation as a short, self-contained,
  descriptively named function without macro magic or deep inheritance
  hierarchies so any Halide contributor can read and debug it linearly.
- **Minimal, Self-Contained Algorithms**: Keep internal helpers (such as the
  JSON reader, SHA-256 hasher, and ~80-line Lawson–Hanson NNLS solver) compact,
  dependency-free, and unit-tested in isolation.

### Implementation Milestones

1. **Milestone 1 (Design Spec, Skeleton, HardwareProfile, DAG/Tracer &
   Emitter)**: Land `DESIGN.md` and `README.md`, wire `Halide::ProfileGuided`
   into CMake/`Makefile`/packaging, and implement `HardwareProfile`,
   `DAGAnalyzer`, `TraceAnalyzer`, `ScheduleTree`, and `ScheduleEmitter`
   generating valid vectorized CPU/GPU baselines.
2. **Milestone 2 (Canonical Grammar & Analytical Pruner)**: Implement full
   4-rule `RuleGenerator` (including `hoist_storage`, `MemoryType::Stack`,
   `fold_storage`, `.rfactor()`, sequential recurrence tiling, `compute_with`,
   interleaved/pyramid recognizers, GPU shared/thread tiling) and
   `AnalyticalPruner`.
3. **Milestone 3 (Cross-Platform Worker, Profiler Counter Harness & Subgraph
   Tournament)**: Implement `halide_pgas_worker` + `ProfilerScope` runner,
   $200;\\mu\\text{s}$ calibrated loop harness with LLC scrubbing, exact
   `halide_profiler_func_stats` counter extraction, simultaneous subgraph
   tournament, standalone skew fallback, and un-profiled wall-clock grafting.
4. **Milestone 4 (NNLS Coordinate Descent, Cache, Remote Hook & Test Suite)**:
   Implement Roofline-regularized NNLS solver, counter-guided coordinate
   descent, SHA-256 `ScheduleCache`, `RemoteHook`, FP-aware
   `EquivalenceVerifier`, and unit/generator/integration tests under
   `test/autoschedulers/profile_guided/`.
5. **Milestone 5 (`apps/` Production Benchmarking & Schedule Tuning)**: Build
   the sequential `apps/` evaluation harness, benchmark PGAS head-to-head
   against every handwritten schedule and existing autoscheduler across CPU and
   GPU targets, close grammar/pruner gaps revealed by profiler counters, and
   verify production reliability and speedup targets.

______________________________________________________________________

## 6. Evaluation Methodology & Success Criteria

PGAS targets **production-grade reliability on complex imaging and tensor
DAGs**, with the north-star objective of **outperforming all handwritten
schedules in Halide's `apps/` directory by a wide margin** on contemporary CPU
and GPU hardware.

### 6.1 Benchmark Corpus (`apps/`)

Evaluation covers the full spectrum of Halide's production benchmark pipelines,
grouped by structural motif:

| Motif Category                      | `apps/` Pipelines                                                                                | Stress-Tested Scheduling Capabilities                                                                                                       |
| :---------------------------------- | :----------------------------------------------------------------------------------------------- | :------------------------------------------------------------------------------------------------------------------------------------------ |
| **RAW ISP & Multi-Stage Color**     | `camera_pipe`, `unsharp`, `compositing`, `linear_blur`                                           | Bayer demosaicing, data-dependent branches, fixed $3\\times 4$ matrices, 1D LUT gathers, interleaved RGB `reorder_storage`.                 |
| **Multi-Scale Pyramids**            | `local_laplacian`, `interpolate`, `wavelet`                                                      | 8-octave decimation/upsampling, pyramid-safe proxy sizing, cross-octave structural cuts vs. intra-octave tile fusion.                       |
| **3D Grids, Histograms & Scatters** | `bilateral_grid`, `bgu`, `hist`                                                                  | Non-affine 3D histogram scatters (`.rfactor()` / `.atomic()`), serial CDF scans, trilinear slice gathers.                                   |
| **Deep & Wide Stencil Chains**      | `stencil_chain`, `harris`, `blur`, `gaussian_blur`, `max_filter`, `resize`                       | 32-stage deep fusion, `store_at` + `hoist_storage` + `fold_storage` ring buffers, multi-consumer diamond reuse, dynamic resampling kernels. |
| **Gather-Heavy & Patch Reductions** | `lens_blur`, `nl_means`                                                                          | Bokeh disk gathers, cost-volume sweeps, high-dimensional patch reductions, register/L1 pressure caps.                                       |
| **Sequential Recurrences**          | `iir_blur`, `fft`                                                                                | Causal/anti-causal `RDom` recurrences requiring orthogonal SIMD vectorization and tiled strip/transpose staging.                            |
| **Dense & Quantized Tensor DAGs**   | `conv_layer`, `depthwise_separable_conv`, `cuda_mat_mul`, `linear_algebra`, `resnet_50`, `hannk` | Register-blocked GEMM/conv, `int8`/`uint8` dot-product SIMD, GPU shared-memory tiling, and 100+ stage multi-subgraph scaling.               |

### 6.2 Measurement Protocol

1. **Contention-Free Sequential Execution**: All benchmark binaries execute
   strictly sequentially on quiesced hardware (never concurrently via parallel
   CTest jobs) using `RunGenMain`
   (`--benchmarks=all --estimate_all --parsable_output`) and each app's native
   `process`/`filter` harness.
2. **Baselines**: Every pipeline is compiled and timed in four configurations on
   identical inputs and `Target` flags:
   - **Handwritten Reference**: Expert manual schedule in
     `apps/<app>/<app>_generator.cpp`.
   - **Heuristic Baseline**: `Mullapudi2016` / `Li2018`.
   - **Learned Baseline**: `Adams2019` (CPU) and `Anderson2021` (GPU) with
     `baseline.weights`.
   - **PGAS (`Halide::ProfileGuided`)**: Evaluated in both cold-cache and
     warm-cache modes.
3. **Recorded Telemetry**:
   - Steady-state minimum and median frame latency ($\\text{ms}$, across $\\ge
     10$ epochs of $\\ge 100;\\text{ms}$ each after warmup, with explicit
     `device_sync()` on GPU).
   - Per-app speedup $S_i = T\_{\\text{manual}, i} / T\_{\\text{PGAS}, i}$,
     corpus-wide geometric mean speedup $\\text{GeoMean}(S)$, minimum
     (worst-case) speedup $\\min_i S_i$, and 10th-percentile speedup
     $P\_{10}(S)$.
   - Peak heap, stack, and device memory
     (`halide_profiler_pipeline_stats::memory_peak` and `halide_malloc_trace`).
   - Achieved fraction of `HardwareProfile` Roofline bound
     ($\\min(\\text{PeakFLOPs}, I \\cdot \\text{BW}\_{\\text{DRAM}})$).
   - Cold-cache tuning latency ($T\_{\\text{tune,cold}}$) and warm-cache replay
     latency ($T\_{\\text{tune,warm}}$).

### 6.3 Success Criteria & Release Gates

Why PGAS can surpass handwritten `apps/` schedules by a wide margin: most
handwritten schedules in `apps/` encode static split factors, vector widths, and
`compute_root` cuts tuned years ago for 4-core AVX2 CPUs (32 KB L1D, 256 KB L2)
or early GPUs without shared-memory staging or warp reductions. PGAS adapts tile
footprints, `hoist_storage` ring buffers, register unrolling, and GPU
`MemoryType::GPUShared` fusion to the exact cache sizes, register count, core
topology, and LLVM/driver codegen of the active target machine.

| Criterion                                 | Mandatory Production Gate (Release Requirement)                                                                                                                                                        | Ideal / North-Star Target                                                                                                                                                                                                                                                                                                                                                |
| :---------------------------------------- | :----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | :----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| **Pipeline Reliability**                  | **100% pass rate** across all eligible `apps/` generators on CPU & GPU: zero compiler assertions, invalid schedules, worker hangs, or unhandled OOMs.                                                  | **100% pass rate** across `apps/`, `hannk` ops, and randomized fuzz DAGs under arbitrary valid `ArgumentEstimates`.                                                                                                                                                                                                                                                      |
| **Numerical Equivalence**                 | **100% verified**: bit-exact on integer/boolean pipelines; within reduction-scaled IEEE-754 tolerance + `NaN`/`Inf` parity on all FP pipelines.                                                        | **100% verified**, plus bit-exact determinism across repeated runs with `strict_determinism=1`.                                                                                                                                                                                                                                                                          |
| **Sandbox Containment**                   | **100% containment** of injected crash, timeout, and memory-limit violations inside `halide_pgas_worker` without aborting `GenGen`.                                                                    | Zero orphaned worker processes or temp artifacts across Windows, macOS, and Linux.                                                                                                                                                                                                                                                                                       |
| **Throughput vs. Handwritten `apps/`**    | $\\text{GeoMean}(S) \\ge \\mathbf{1.15\\times}$ over handwritten schedules; win/tie ($S_i \\ge 1.0\\times$) on $\\ge \\mathbf{85%}$ of apps; worst-case tail $\\min_i S_i \\ge \\mathbf{0.85\\times}$. | $\\text{GeoMean}(S) \\ge \\mathbf{1.40\\times\\text{--}1.60\\times}$ over handwritten schedules; **$S_i > 1.15\\times$ on 100% of `apps/`** ($\\min_i S_i > 1.15\\times$), with **$\\ge 1.5\\times\\text{--}2.5\\times$** gains on deep/memory-bound imaging DAGs (`stencil_chain`, `local_laplacian`, `bgu`, `bilateral_grid`, `camera_pipe`, `lens_blur`, `nl_means`). |
| **Throughput vs. Learned Autoschedulers** | $\\text{GeoMean} \\ge \\mathbf{1.10\\times}$ over `Adams2019` (CPU) and `Anderson2021` (GPU) out-of-the-box weights, with zero training data.                                                          | $\\text{GeoMean} \\ge \\mathbf{1.25\\times}$ over `Adams2019` / `Anderson2021`, eliminating catastrophic outlier regressions on unseen motifs (`hist`, `iir_blur`, `bgu`).                                                                                                                                                                                               |
| **Memory Footprint**                      | Peak heap + device memory $\\le \\mathbf{1.5\\times}$ handwritten schedule (and strictly $\\le$ `memory_limit` when specified); zero per-tile `halide_malloc`s inside parallel loops.                  | Peak memory $\\le \\mathbf{1.0\\times}$ handwritten schedule via `store_at` + `hoist_storage` + `fold_storage` and `MemoryType::Stack`.                                                                                                                                                                                                                                  |
| **Tuning & Cache Latency**                | Cold-cache tuning adheres to `budget_sec` ($\\le 60;\\text{s}$ default, valid schedule guaranteed at `budget_sec=5`); warm-cache hit $< \\mathbf{5;\\text{ms}}$.                                       | Cold-cache convergence in $\\le \\mathbf{20;\\text{s}}$ for 10–30 stage pipelines and $\\le \\mathbf{60;\\text{s}}$ for 100+ stage DAGs (`resnet_50`); warm-cache hit $< \\mathbf{2;\\text{ms}}$.                                                                                                                                                                        |

______________________________________________________________________

## 7. Pros, Cons, and Architectural Trade-offs

### Strengths

- **Zero Compiler-Drift Staleness**: Schedules are ranked on real machine code
  generated by the active Halide + LLVM/GPU compiler stack.
- **No Training Infrastructure**: Eliminates synthetic dataset generation, GPU
  training jobs, and binary `.weights` maintenance.
- **Ground-Truth Bottleneck Visibility**: Exploits Halide's exact
  `halide_profiler_func_stats` counters to directly observe scalarization,
  gathers, host/device copies, failed sliding windows, and inward-fusion costs.
- **Deterministic & Reproducible CI Builds**: Content-addressed caching +
  explicit `HardwareProfile` JSON yields $\<5;\\text{ms}$ incremental builds and
  reproducible schedules.
- **Graceful Degradation**: Under tight `budget_sec` or offline
  cross-compilation without `exec_hook`, analytical pruning + the Roofline prior
  $\\beta_0$ still emit a verified, hardware-legal schedule.

### Limitations

- **Cold-Cache Tuning Latency**: Empirical compilation and profiling take
  $15\\text{--}60;\\text{s}$ on a cold cache compared to
  $1\\text{--}3;\\text{s}$ for static cost models.
- **Cross-Compilation Hardware Access**: Achieving full empirical accuracy when
  cross-compiling (e.g., x86-64 host $\\rightarrow$ Android ARM64/Adreno)
  requires an `exec_hook` target runner; otherwise PGAS falls back to
  `HardwareProfile` analytical Roofline ranking.
- **Loop-Amplified Micro-Pipelines**: Sub-$50;\\mu\\text{s}$ pipelines require
  multi-iteration harnesses, which can slightly alter DRAM prefetcher cadence
  despite out-of-band LLC scrubbing.

| Trade-off Dimension                       | Chosen Approach                                                                                        | Alternative Rejected                                     | Rationale                                                                                                  |
| :---------------------------------------- | :----------------------------------------------------------------------------------------------------- | :------------------------------------------------------- | :--------------------------------------------------------------------------------------------------------- |
| **Evaluation Fidelity vs. Build Speed**   | Multi-fidelity tournament + SHA-256 disk cache with in-memory replay                                   | Pure static cost model or exhaustive autotuning          | Cache amortizes tuning cost across incremental builds while preserving true hardware fidelity.             |
| **Search Completeness vs. Combinatorics** | Structural AST hashing + two-tier `compute_root` cuts + standalone skew fallback                       | Unconstrained random mutations or full Cartesian product | Subgraph factoring reduces $O(V^M)$ to $O(V)$ while preventing heavy subgraphs from starving small stages. |
| **Process Safety vs. Portability**        | `halide_pgas_worker` (`CreateProcess`/`posix_spawn` + `serialize_pipeline`) + `ProfilerScope` fallback | Raw POSIX `fork()`                                       | Works cleanly on Windows, macOS (Metal/GCD), and Linux (CUDA/LLVM threads) without fork-safety crashes.    |
| **Hardware & Surrogate Modeling**         | Explicit `HardwareProfile` JSON + Roofline-regularized online NNLS                                     | Offline black-box neural weights                         | Physical bounds remain invariant across compiler updates and regularize small-sample online fits.          |

______________________________________________________________________

## 8. Future Extensions

1. **Hardware PMU Counter Integration (`perf_event_open` / Apple `kpc` /
   CUPTI)**: Augment `Target::Profile` counters with hardware L1/L2 miss rates,
   TLB walks, branch mispredictions, and stalled-cycle counters.
2. **Multi-Input Regime Specialization (`Func::specialize()`)**: Run
   `TraceAnalyzer` and tournaments across multiple input regimes (e.g., 1080p
   preview vs. 48 MP capture) and emit `Param`-predicated `specialize()`
   branches.
3. **Persistent Cross-Pipeline Surrogate Prior**: Optionally persist fitted NNLS
   weights $\\beta$ keyed by `(Halide_version, Target, HardwareProfile_hash)`
   inside `cache_dir` to warm-start Phase 2/3 ranking across pipelines.
4. **Dynamic Arena Coalescing Diagnostics**: Feed live buffer lifetime intervals
   from `TraceRealizations` and `hoist_storage` stats into post-scheduling
   memory-aliasing diagnostics for embedded targets.
