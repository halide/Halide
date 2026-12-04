# Profile-Guided, Model-Free Autoscheduler (PGAS) for Halide

| Field                  | Value                                                                                    |
| :--------------------- | :--------------------------------------------------------------------------------------- |
| **Status**             | Proposed Architecture & Engineering Specification                                        |
| **Target Integration** | `Pipeline::add_autoscheduler` / `GenGen` / `Halide::ProfileGuided`                       |
| **Domain Scope**       | Production CPU & GPU Imaging and Tensor Pipelines                                        |
| **Cost Model**         | Zero-Training Analytical Bounds + Empirical Runtime Counters & Roofline-Regularized NNLS |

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

| Parameter            | Default                          | Purpose                                                                                      |
| :------------------- | :------------------------------- | :------------------------------------------------------------------------------------------- |
| `hw_profile`         | Auto-probed host / target        | Path to JSON hardware specification (`HardwareProfile`).                                     |
| `budget_sec`         | `60`                             | Hard wall-clock ceiling (seconds) for the entire autoscheduling pass.                        |
| `profile_runs`       | `5`                              | Timed outer repetitions per candidate in tournament and verification rounds.                 |
| `warmup_runs`        | `2`                              | Unmeasured warm-up iterations prior to profiler/timer measurement.                           |
| `num_candidates`     | `24`                             | Seed tournament population size ($K$) per subgraph after analytical pruning.                 |
| `input_spec`         | Synthetic multi-regime           | Representative input tensors (`.raw` / `.npy` / JSON) or generator estimates.                |
| `sandbox_mode`       | `worker` (`in_process` fallback) | `worker` for isolated `halide_pgas_worker` subprocesses; `in_process` for `ProfilerScope`.   |
| `exec_hook`          | Empty (local execution)          | Cross-compilation deployment command/script for remote target execution.                     |
| `cache_dir`          | Disabled                         | Content-addressed disk cache directory for serialized `ScheduleTree` + `.schedule.h` bodies. |
| `strict_determinism` | `0`                              | Require explicit `hw_profile`, fixed PRNG `seed`, and deterministic analytical tie-breaking. |
| `seed`               | `1337`                           | Deterministic PRNG seed for synthetic inputs and tie-breaking.                               |

### 2.2 End-to-End Execution Pipeline

PGAS executes in six sequential phases (Phases 0–5):

```mermaid
flowchart TD
    A["GenGen / Pipeline::apply_autoscheduler(target, params)"] --> P0
    P0["Phase 0: Cache Lookup & HardwareProfile Resolution<br/>SHA-256(Halide version, Target, HardwareProfile, Serialized IR + Estimates, Params)<br/>Hit: deserialize ScheduleTree, apply to live Pipeline & set schedule_source (&lt;5 ms)"]
    P0 -- Cache Miss --> P1
    P1["Phase 1: Static Bounds Analysis, Proxy Trace & Structural Partitioning<br/>Propagate ArgumentEstimates -> infer minimum-legal proxy dims (pyramid/weight safe)<br/>Single trace run -> footprints, dynamic RDoms, branch ratios & Structural Cut Points"]
    P1 --> P2
    P2["Phase 2: Canonical ScheduleTree Grammar & Analytical Pruning<br/>Bottom-up 4-rule enumeration (Placement, Tiling/Stack/Hoist, RDom, CPU/GPU Binding)<br/>Deduplicate via structural AST hash -> filter by L1D, L2, span-aware TLB, Regs & Roofline"]
    P2 --> P3
    P3["Phase 3: Isolated Subgraph Tournament & Grafting<br/>halide_pgas_worker / ProfilerScope runs K=24 candidates (&gt;=150 samples + LLC scrub)<br/>Extract time + exact halide_profiler_func_stats counters; standalone fallback on &gt;10x skew<br/>Graft top subgraph schedules & verify end-to-end wall-clock without -profile"]
    P3 --> P4
    P4["Phase 4: Roofline-Regularized NNLS & Coordinate Descent<br/>Fit 6-param ridge NNLS anchored to Roofline prior using exact runtime counters<br/>Guided mutations via points_required_inwards, sliding-window & gather stats -> HW verify"]
    P4 --> P5
    P5["Phase 5: Numerical Equivalence Verification, Cache Store & Emission<br/>Verify bit-exact ints & reduction-scaled FP tolerances against baseline<br/>Apply winning ScheduleTree to Pipeline, persist cache & emit schedule_source body"]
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

### Decision 2: Analytical Lower-Bound Pruning + Roofline-Regularized Ephemeral NNLS

- **Choice**: Eliminate offline ML weights. Prune hardware-infeasible schedule
  trees algebraically before compilation, and fit a 6-parameter active-set
  Non-Negative Least Squares (NNLS) model online with Tikhonov ($L_2$)
  regularization toward a physical Roofline prior $\\beta_0$ derived from
  `HardwareProfile`.
- **Justification**: Pure online NNLS absorbs the exact codegen characteristics
  of the active Halide + LLVM toolchain, while anchoring to $\\beta_0$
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
- **Justification**: Structural cuts decouple independent sub-pipelines from
  $O(V^M)$ to $O(V)$ runs, while standalone fallback prevents a heavy stage
  (e.g., a 3D bilateral grid taking 98% of runtime) from starving lightweight
  downstream stages of sampling profiler ticks.

### Decision 5: Cross-Platform Worker Isolation + High-Resolution Calibrated Loop Harness

- **Choice**:
  1. Execute untrusted candidates in a dedicated `halide_pgas_worker` child
     process spawned via `CreateProcess` + Windows Job Objects
     (`JOB_OBJECT_LIMIT_PROCESS_MEMORY`) on Windows and `posix_spawn` +
     `setrlimit` + watchdog timer on macOS/Linux, communicating via
     `Halide::serialize_pipeline` (`.hlpipe`) and compact binary/JSON result
     records. Provide an in-process `ProfilerScope` + bounded `custom_malloc`
     backend when `WITH_SERIALIZATION=OFF` or `sandbox_mode=in_process`.
  2. Configure `halide_profiler_state::sleep_time` to $200;\\mu\\text{s}$ (with
     high-resolution OS timer period on Windows and optional
     `Target::ProfileByTimer` on POSIX) and calibrate iteration count $N$ so
     profiled runs collect $\\ge 150\\text{--}200$ samples, performing LLC
     cache-scrubbing sweeps ($1.5\\times \\text{LLC}$) **outside** the
     timed/profiled window.
- **Justification**: Raw `fork()` without `exec()` does not exist on Windows and
  crashes or deadlocks processes holding Metal, CUDA, GCD, or multithreaded LLVM
  ORC JIT state. Spawning `halide_pgas_worker` cleanly isolates segfaults, GPU
  hangs, and OOMs across all host OSes, while $200;\\mu\\text{s}$ sampling +
  out-of-band LLC scrubbing eliminates 1 kHz quantization noise without
  polluting profiler buckets.

### Decision 6: In-Memory `ScheduleTree` Replay on Cache Hits

- **Choice**: Key disk cache entries by
  `SHA-256(Halide_version, Target, HardwareProfile, serialized_pipeline_IR, ArgumentEstimates, PGASOptions)`
  and store both the canonical `ScheduleTree` and the body-only C++
  `schedule_source`. On a Phase 0 cache hit, deserialize and **apply the
  `ScheduleTree` directly to the live `Pipeline`'s `Func`s** before returning
  `AutoSchedulerResults`.
- **Justification**: `GenGen` compiles the in-memory `Pipeline` immediately
  after `apply_autoscheduler()` returns, and `Module::compile` wraps
  `AutoSchedulerResults::schedule_source` inside `emit_schedule_file()`.
  Replaying the `ScheduleTree` in-memory guarantees scheduled `.o`/`.a` outputs
  on $\<5;\\text{ms}$ cache hits.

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
    "max_registers_per_thread": 255
  }
}
```

Five algebraic pruning rules filter candidate `ScheduleTree`s before LLVM/device
compilation:

1. **L1D Inner Working-Set Cap**: $$\\text{WorkingSet}\_{L1}(T_x, T_y) \\le 0.75
   \\times \\text{l1d_bytes_per_core}$$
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
4. **Vector / Thread Register Pressure Unroll Cap**: $$\\text{MaxUnroll} =
   \\max!\\left(1,; \\left\\lfloor \\frac{0.75 \\times
   \\text{num_vector_registers}}{\\text{LiveVectorsPerIter}}
   \\right\\rfloor\\right)$$
5. **Recompute- & Fanout-Aware Roofline Regime Filter**: Define Roofline
   lower-bound time for realization strategy $s \\in {\\text{root},
   \\text{fused}}$: $$T\_{\\text{LB}}(s) =
   \\max!\\left(\\frac{\\text{FLOPs}(s)}{\\text{PeakFLOPs}},;
   \\frac{\\text{Bytes}_{\\text{DRAM}}(s)}{\\text{BW}_{\\text{DRAM}}}\\right)$$
   Prune local `compute_root` in favor of fusion when $I =
   \\text{FLOPs}/\\text{Bytes} < 0.25 \\times I\_{\\text{ridge}}$ **and**
   $T\_{\\text{LB}}(\\text{fused}) \\le 1.05 \\times
   T\_{\\text{LB}}(\\text{root})$ (preventing catastrophic recomputation on
   high-fanout or wide-stencil producers).

### 4.2 Rule-Based Canonical `ScheduleTree` Grammar

Schedules are represented as explicit `ScheduleTree` ASTs distinguishing
`FuncPlacementSpec` (per-`Func` compute/store/memory/layout directives) and
`StageScheduleSpec` (per-stage pure `stage 0` and `update(k)` loop nests).
Isomorphic trees (e.g., splitting a loop by an extent $\\le$ split factor) are
canonicalized and deduplicated via 64-bit structural hashing prior to lowering.

```mermaid
flowchart LR
    DAG["Subgraph DAG<br/>(Reverse Topo Order)"] --> R1
    R1["Rule 1: Placement & Storage Lattice<br/>compute_inline (pointwise ops&lt;=16, low fanout)<br/>compute_at(tile) + Stack (&lt;=16KB)<br/>store_at(outer) + compute_at(inner) + hoist_storage + fold_storage<br/>local compute_root"] --> R2
    R2["Rule 2: Canonical Tiling Grammar<br/>Innermost contiguous Tx in {V, 2V, 4V, 8V}<br/>Spatial Ty in {1, 2, 4, 8, 16, 32, 64}<br/>Optional L2 super-tile; sibling compute_with"] --> R3
    R3["Rule 3: Reduction (RDom) Decomposition<br/>Separate init (stage 0) &amp; update(k) nests<br/>Small RDom (&lt;=9): inner unroll<br/>Large associative RDom (&gt;32): .rfactor() / GPU warp lanes<br/>Scatter/Histogram: .rfactor() privates or .atomic()<br/>Sequential recurrence (IIR/CDF): serial RVar + orthogonal SIMD/tile"] --> R4
    R4["Rule 4: Hardware Binding &amp; Legality<br/>CPU: vectorize(inner), parallel(outer_fused), legal TailStrategy<br/>GPU: gpu_blocks(tile_outer), gpu_threads(tile_inner), GPUShared<br/>Domain recognizers: Interleaved RGB reorder_storage, Pyramids"]
```

Key Halide legality and performance invariants (distilled in
[`HalideSchedulingGuide.md`](HalideSchedulingGuide.md)) enforced by the grammar:

- **Double-Cache Elimination & Bounded Transitive Inlining**: Single-consumer
  pointwise stages inline into their consumer to avoid redundant
  materialization, subject to an enclosing-stage cumulative AST op cap so
  chained algebraic solvers never trigger exponential LLVM compile times.
- **Multi-Hop Stencil Checkpointing**: Every placement archetype bounds
  cumulative stencil-hop depth (`<= 1` hop at inner vector chunks, `<= 6` hops
  on strip fusion, `8..11` hops on sliding-window ring buffers) with periodic
  `compute_root()` checkpoints so halos never grow quadratically.
- **Workload-Aware Channel & Cache-Line SIMD Binding**: Packed `(c, x, y)`
  stages unroll `c` innermost without parallelizing across channels (preventing
  cache-line false sharing); planar `(x, y, c)` stages evaluate both outer-`c`
  single-plane streaming (with `(c, yo)` parallel task fusion when task-starved)
  and inner-unrolled `c` (when cross-channel inputs CSE in registers), paired
  with `1x` and `2x` `natural_vector_size` cache-line SIMD widths and
  parallel-work gating on small pyramid octaves/LUTs.
- **Stage-Specific `TailStrategy`**: Pure stages use `ShiftInwards` (or
  `RoundUp` on internal allocations); update stages (`f.update(k)`), `RVar`
  splits, and constrained output dimensions use `GuardWithIf`.
- **Zero Per-Tile Heap Allocations**: Any `compute_at` / `store_at` producer
  nested inside a `parallel` loop either fits constant bounds in
  `MemoryType::Stack` ($\\le 12;\\text{KB}$) or emits `.hoist_storage()` to
  hoist allocation outside the parallel task loop, paired with `.fold_storage()`
  for sliding windows and `.align_storage()` to vector width.
- **GPU Unified Dispatch & Portable Workgroup Legality**: GPU `compute_root()`
  kernels emit `.never_partition_all()` (avoiding 3-way
  prologue/steady-state/epilogue kernel splits), unroll small channel axes
  *inside* `(tx, ty)` `GPUThread` loops (preventing hidden threadgroup
  barriers), clamp workgroup sizes to $\\le 256$ on OpenCL/Vulkan/WebGPU, and
  bind nested producers to `gpu_threads` / `gpu_lanes` and
  `MemoryType::GPUShared` without illegal nested `gpu_blocks`.
- **Tuple, Wrapper & Sequential Recurrence Handling**: Multi-output Tuple
  `Func`s share unified loop/storage schedules; sibling stages sharing identical
  loop bounds optionally fuse via `compute_with`; non-associative sequential
  `RDom` self-dependencies (causal/anti-causal IIR scans, prefix/CDF scans) keep
  their `RVar` serial while vectorizing, strip-tiling, or transposing orthogonal
  pure dimensions.

### 4.3 Runtime Counter Feature Vector & Roofline-Regularized NNLS

For each profiled subgraph/stage configuration $i$, PGAS extracts a 6-component
non-negative cost-driver vector $x_i \\in \\mathbb{R}\_{\\ge 0}^6$ directly from
`halide_profiler_func_stats` (normalized per run via `runs` and `billed_runs`)
and static op counts:

1. $x\_{i,1}$: Effective vector/scalar ALU operations ($\\text{points_computed}
   \\times \\text{ops_per_point}$),
2. $x\_{i,2}$: L1-resident vector load/store bytes,
3. $x\_{i,3}$: L2-resident tile/line-buffer bytes,
4. $x\_{i,4}$: DRAM + host$\\leftrightarrow$device transfer bytes
   (`bytes_loaded + bytes_stored` at root + `copy_to_host`/`copy_to_device`),
5. $x\_{i,5}$: Parallel task / kernel launch & barrier count (`parallel_tasks` +
   `num_allocs`),
6. $x\_{i,6}$: Scalarization & non-unit-stride penalty
   (`scalar_loads + scalar_stores + 4 * (gathers + scatters)`).

Phase 4 solves the ridge-regularized active-set NNLS problem: $$\\min\_{\\beta
\\ge 0} |X\\beta - y|_2^2 + \\lambda |\\beta - \\beta_0|_2^2$$ where $\\beta_0 =
\\left\[\\frac{1}{\\text{PeakFLOPs}}, \\frac{1}{\\text{BW}_{L1}},
\\frac{1}{\\text{BW}_{L2}}, \\frac{1}{\\text{BW}_{\\text{DRAM}}},
\\tau_{\\text{task}}, \\tau\_{\\text{gather}}\\right\]^\\top$ is the analytical
Roofline prior from `HardwareProfile`. Local coordinate descent then mutates the
top 3 bottleneck stages, prioritizing moves flagged directly by profiler
counters:

- High recompute ($\\text{points_computed} \\gg
  \\text{points_required_at_root}$) $\\rightarrow$ hoist `store_at` +
  `fold_storage` or promote to `compute_root`.
- Failed sliding window ($\\text{points_required_at_production} \\approx
  \\text{productions} \\times \\text{full_box}$) $\\rightarrow$ align
  split/reorder vars for monotonic producer consumption.
- Low inward recompute ($\\text{points_required_inwards} \\approx
  \\text{points_required_at_production}$) $\\rightarrow$ push `compute_at` one
  loop deeper to shrink working set into L1/registers.
- Non-zero `gathers` / `scatters` on inner loop $\\rightarrow$ swap inner
  vectorized dimension (`reorder` / `reorder_storage`).

### 4.4 Numerical Equivalence Verification

Before emitting the final schedule, Phase 5 compares outputs of the winning
schedule against an unscheduled (or conservative `compute_root` serial)
reference realization on proxy/representative inputs:

- **Integer & Boolean Outputs**: Exact bit-for-bit equality across all elements.
- **Floating-Point Outputs (`float16`, `bfloat16`, `float32`, `float64`)**:
  Exact `NaN`/`Inf` sign parity and $|y\_{\\text{cand}} - y\_{\\text{ref}}| \\le
  \\text{atol} + \\text{rtol}\\cdot |y\_{\\text{ref}}|$, with $\\text{rtol}$
  scaled by $\\sqrt{N\_{\\text{reduction}}}$ when `.rfactor()` or vectorized
  reductions reorder IEEE-754 summation. Any candidate failing equivalence is
  discarded in favor of the next verified candidate.

______________________________________________________________________

## 5. Implementation Outline (`src/autoschedulers/profile_guided/`)

| Module                          | Source Files                                                                                                                                                    | Responsibilities                                                                                                                                                                                                                                                                                     |
| :------------------------------ | :-------------------------------------------------------------------------------------------------------------------------------------------------------------- | :--------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| **1. Plugin & Options**         | `PGASPlugin.cpp`, `PGASOptions.h/.cpp`, `PGASTuningConfig.h/.cpp`, `default_config.json`                                                                        | Registers `ProfileGuided` via `REGISTER_AUTOSCHEDULER(ProfileGuided)`; parses `AutoschedulerParams::extra` and externalized JSON tuning thresholds (`autoscheduler.config`); manages wall-clock budget deadlines.                                                                                    |
| **2. Hardware Prober**          | `HardwareProfile.h/.cpp`, `JsonParser.h/.cpp`                                                                                                                   | Self-contained RFC 8259 `JsonParser` + host auto-prober (`GetLogicalProcessorInformationEx` on Windows, `sysctl` on macOS, `/sys/devices/system/cpu` on Linux, Target SIMD/GPU queries).                                                                                                             |
| **3. DAG & Proxy Tracer**       | `DAGAnalyzer.h/.cpp`, `TraceAnalyzer.h/.cpp`                                                                                                                    | Extracts `Function` DAG, propagates `ArgumentEstimates`, computes pyramid/weight-safe proxy sizes via `infer_input_bounds`, runs single-pass in-memory `halide_trace`, and identifies structural cut points.                                                                                         |
| **4. Schedule Grammar**         | `ScheduleTree.h/.cpp`, `RuleGenerator.h/.cpp`, `RulePlacement.h/.cpp`, `RuleTiling.h/.cpp`, `RuleReduction.h/.cpp`, `RuleLegality.h/.cpp`, `RuleHelpers.h/.cpp` | Defines `ScheduleTree` AST, structural hashing, serialization, modular 4-rule CPU/GPU enumeration (placement, tiling, reductions, legality/sibling fusion), and `Halide::Func` lowering.                                                                                                             |
| **5. Analytical Pruner**        | `AnalyticalPruner.h/.cpp`                                                                                                                                       | Implements L1D/L2 working-set bounds, span-aware TLB guard (with strip-split injection), vector register pressure unroll cap, and recompute-aware Roofline lower-bound ranking.                                                                                                                      |
| **6. Candidate Runner**         | `SandboxedRunner.h/.cpp`, `pgas_worker_main.cpp`, `RemoteHook.h/.cpp`                                                                                           | Cross-platform `halide_pgas_worker` isolation (Windows JobObject / POSIX `posix_spawn`+`rlimit` via `serialize_pipeline`), in-process `ProfilerScope` + `custom_malloc` fallback, `exec_hook` remote runner, $200;\\mu\\text{s}$ calibrated harness, and out-of-band LLC scrubbing.                  |
| **7. Search, Cache & Codegen**  | `TournamentSearch.h/.cpp`, `NNLSSurrogate.h/.cpp`, `ScheduleCache.h/.cpp`, `Sha256Hasher.h/.cpp`, `ScheduleEmitter.h/.cpp`                                      | Simultaneous subgraph tournament, skew-triggered standalone subgraph fallback, grafting + un-profiled wall-clock timing, Roofline-regularized Lawson–Hanson NNLS coordinate descent, equivalence verifier, FIPS 180-4 SHA-256 disk cache with in-memory replay, and body-only `.schedule.h` emitter. |
| **8. `apps/` Evaluation Suite** | `scripts/eval_apps.py`, `test/autoschedulers/profile_guided/`                                                                                                   | Sequential AOT benchmark harness comparing PGAS against handwritten `apps/` schedules and learned autoschedulers across latency, memory, reliability, and Roofline utilization.                                                                                                                      |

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
