# Profile-Guided Autoscheduler (PGAS) for Halide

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
   decomposition with skew-aware standalone micro-benchmarking reduces candidate
   evaluation from $O(V^M)$ to $O(V)$ runs.
5. **Simplicity, Clarity, and Readability**: Favor plain value types, small
   single-responsibility functions, explicit dataflow between phases, and
   existing Halide compiler primitives over intricate template metaprogramming,
   custom pointer graphs, or opaque abstractions.

______________________________________________________________________

## 2. System Architecture & `GenGen` Interface

### 2.1 Plugin, CLI & `AutoschedulerParams`

PGAS compiles as a standalone Halide plugin module
(`libautoschedule_profileguided.so` on Linux and macOS,
`autoschedule_profileguided.dll` on Windows) exported as CMake target
`Halide::ProfileGuided`, alongside a lightweight sandbox runner executable
(`halide_profile_guided_worker`). Configuration flows through
`AutoschedulerParams::extra` (`autoscheduler.<key>=<value>`);
[`README.md`](../README.md) lists every parameter with its default, CMake and
generator usage, and the diagnostic experiments.

### 2.2 End-to-End Execution Pipeline

PGAS executes in six sequential phases (Phases 0–5). `ProfileGuided.cpp` runs
Phases 0–1 and the final application and emission; `run_search`
(`search/Search.cpp`) runs Phase 2 and then the four measured stage functions in
`search/Search.h` (`screen_subgraph_groups`, `merge_tactical_groups`,
`run_bottleneck_cegar`, `guard_and_confirm`), which read a read-only
`SearchInputs` and update a mutable `SearchState`. When the target cannot run
locally and there is no `exec_hook`, `run_search` returns the grafted rank-0
Roofline candidates without measuring. If the budget runs out before any whole
pipeline is timed, it emits the same graft, with each subgraph's isolated
screening winner in place of its rank-0 candidate where one was measured.

[`HOW_IT_WORKS.md`](HOW_IT_WORKS.md) walks through each phase step by step.

______________________________________________________________________

## 3. Core Technical Decisions & Justifications

### Decision 1: Three-Tier Telemetry (Proxy Trace + Exact Runtime Counters + Un-Profiled Wall-Clock)

- **Choice**:
  1. Run `TraceLoads`/`TraceStores`/`TraceRealizations`/`TraceBoundsRequired`
     **once** on minimum-legal downscaled proxy inputs in Phase 1.
  2. Use `Target::Profile` (`ProfilerScope` + `halide_profiler_func_stats`)
     during Phase 3 subgraph screening to collect per-`Func` sampled times
     **and** exact symbolically hoisted counters (`bytes_loaded`,
     `bytes_stored`, `vector_loads`, `scalar_loads`, `gathers`, `vector_stores`,
     `scatters`, `points_computed`, `points_required_at_root`,
     `points_required_at_production`, `points_required_inwards`,
     `parallel_tasks`, and `copy_to_host`/`copy_to_device`).
  3. Measure grafted pipelines and Phase 4 finalists **without**
     `Target::Profile` using exactly the ground-truth protocol of `RunGen`:
     Halide's adaptive `Halide::Tools::benchmark` loop over back-to-back calls
     (each followed by a device sync) until the best and third-best samples
     agree within 3% (`search.timing_min_sec`, default 0.1 s; GPU targets use
     `search.gpu_timing_min_sec`, default 0.5 s, because GPU clocks idle down
     during compile gaps and shorter windows measured the same `bgu` schedule
     0.62–3.79 ms), on inputs sized like `RunGen --estimate_all` (estimate box
     unioned with the bounds query).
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
- **Roofline ranking** (`estimates/Roofline.cpp` & `search/Pruner.cpp`): each
  feasible Phase 2 candidate is ranked by $\\max(\\text{FLOPs}/\\text{PeakFLOPs}
  \+ T\_{\\text{inline}},\\; \\text{DRAM}/\\text{BW}\_{\\text{DRAM}}) +
  T\_{\\text{imbalance}}$, where a realized Func's own reads are charged once on
  the DRAM side and $T\_{\\text{imbalance}}$ adds parallel tail imbalance,
  barrier or kernel launch overhead, and per-call allocation of stored
  intermediates (`alloc_ns_per_byte`). GPU `ComputeAt` `MemoryType::Register`
  stages inherit their enclosing root host's `GPUThread`/`GPULane` execution
  context so they are not penalized as scalar warp code. $T\_{\\text{inline}}$
  is the cost of inlined Funcs: each is re-evaluated `recompute_rho` times per
  point (compounding through chains of inlined Funcs), repeating its loads as
  well as its arithmetic, so it is charged ALU ops plus loads at the measured
  stencil rate (`sustained_alu_ops_per_ns`). Counting those loads keeps
  resampling chains such as image pyramids from looking free to inline
  (`PROGRESS.md`).   Exact GPU Roofline ties are broken by full-warp X coalescing and actual
  Stage-0 `GPUThread`/`GPULane` threadgroup occupancy
  (`compute_gpu_block_tiebreak_score`), quantized on-chip traffic, and a
  name-free topological hash before falling back to `structural_hash`. Pass-1
  archetype diversity only promotes fused archetypes ahead of multi-kernel
  roots when their Roofline is within `3.0×` of `feasible[0].roofline_ns`.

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
- **Probing rules** (from the macOS port, `PROGRESS.md`): every field describes
  what Halide's generated code uses, not the most capable unit the chip has.
  `performance_cores` counts every core class Halide's thread pool runs at full
  speed (Apple `hw.perflevel<N>` levels are classified by name, so M5 Max's
  "Super" and "Performance" levels are both performance cores, setting
  `heterogeneous_perf_cores = true` so 1D/non-`SlidingRing` stages emit
  $4\\times$ task slack for dynamic work-stealing while 1-wave 2D `SlidingRing`
  grids stay intact); cache sizes come from the performance class with the least
  cache per core, and Apple Silicon System-Level Cache (`slc_or_l3_bytes`, e.g.,
  `48 MiB` on M5 Max) is estimated from memory-bus topology when Darwin hides
  `hw.l3cachesize`; `vector_bits` is the NEON/SVE/AVX width ordinary loops use,
  never the SME streaming length (instead, when `Target::SME2` is enabled,
  `Candidates` emits explicit `.sme_streaming(var)` candidate variants at
  `sme_streaming_vector_bits()` alongside 128-bit NEON on compute-dense stages
  so empirical timing selects between cluster-shared SME2 units and per-core
  NEON units); GPU core counts and limits come from the driver (CUDA, OpenCL) or
  IORegistry + live `MTLDevice` queries on macOS (`maxThreadgroupMemoryLength`,
  `maxThreadsPerThreadgroup`, `hasUnifiedMemory`, and `MTLGPUFamilyApple9`+
  `dynamic_caching`). Getting these wrong cost more than any tuning threshold:
  planning for 6 of 18 threads put M5 Max at 0.82x of handwritten instead of
  0.94x. Checked-in profiles for specific machines live in `targets/`, and
  `HL_DEBUG_AUTOSCHEDULE=1` prints the probed one.

### Decision 4: Soft Subgraph Partitioning, Skew-Aware Isolation, & Layout-Coordinated Grafting

- **Choice**:
  1. Partition the DAG in Phase 1 into initial evaluation subgraphs using **Hard
     Cuts** only where Halide semantics require a buffer boundary (pipeline
     outputs, `define_extern` stages, and full-domain scatters), while treating
     multi-consumer fan-out and multi-scale resolution boundaries as **Soft Cut
     Seeds** that Phase 2/4 can dissolve whenever slice-scoped footprints fit in
     L2/`GPUShared` (e.g., slice-independent `(z, c)` pyramids or bounded 1D LUT
     gathers `LUT(g(x, y))` whose image input `g` is pointwise).
  2. Co-align boundary buffer memory layouts (`reorder_storage`) across subgraph
     cuts with downstream consumer lane axes, summing profiler `time` and
     device-copy entries across all `Func`s in each subgraph (accounting for
     `compute_inline` folding producer work into consumers).
  3. Automatically switch starved subgraphs to **Standalone Subgraph Profiling**
     (materializing upstream cut buffers once and benchmarking
     `Pipeline(subgraph_outputs)` directly) whenever runtime skew across
     subgraphs exceeds $10\\times$ or when isolating a failing composite batch.
  4. For large multi-subgraph DAGs (`isolated_subgraph_min_func_graph_nodes`),
     compile and time Phase 3 screening batches on **Synthetic-Boundary Isolated
     Sub-Pipelines** (`try_build_isolated_subpipeline`): upstream external
     `ComputeRoot` producers are replaced by synthetic `ImageParam` + pure
     `Func` stand-ins (supporting `Tuple` outputs and `.in(consumer)` staging)
     while preserving exact full-DAG `root_bounds` on subgraph outputs so LLVM /
     device codegen compiles only the local $2\\text{--}6$ `Func`s of $G_m$.
     `screen_isolated_subgraphs` also tracks an online compile-rate estimate
     (`observed_sec_per_func`) from completed/timed-out batches so slow-compile
     hosts abort doomed isolated batches early and reserve enough wall-clock
     headroom (and lean top-2 graft batches) for whole-pipeline measurement.
- **Justification**: Structural cuts decouple independent sub-pipelines from
  $O(V^M)$ to $O(V)$ runs, standalone fallback prevents heavy stages from
  starving lightweight downstream stages of profiler ticks, and synthetic
  boundary isolation eliminates $O(|V|)$ whole-DAG recompilation overhead per
  subgraph candidate.

### Decision 5: Persistent Parallel Worker Pool with Suspended-Timing Isolation

- **Choice**:
  1. Execute untrusted candidates in `halide_profile_guided_worker --serve`
     processes (`runner/WorkerPool.h/.cpp`): a pool of
     `parallel_compile_workers` (default 0 = auto: half the physical cores for
     GPU targets, a quarter for CPU targets, capped at half the physical cores;
     the CPU quarter is empirical, see `PROGRESS.md` "App-specific tuning
     notes") persistent children per autoscheduling run. On Windows they link
     with `/STACK:8388608` (matching POSIX 8 MiB stacks) and are spawned with
     `CreateProcess` into a kill-on-close Job Object
     (`JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION`, plus
     `JOB_OBJECT_LIMIT_PROCESS_MEMORY` at `memory_limit` + JIT headroom when a
     limit is set). On POSIX they are spawned with `fork` + `execve`; the child
     environment is built before `fork`, and the child joins its own process
     group and applies `setrlimit(RLIMIT_AS)` on Linux. On macOS, where
     `RLIMIT_AS` is a kernel no-op, workers watch their parent PID via
     `kqueue(EVFILT_PROC, NOTE_EXIT)` so suspended or crashed runs never leave
     orphaned processes, and both `worker_main` and `CandidateRunner` enforce
     `memory_limit_bytes` via XNU `task_info(TASK_VM_INFO)` `phys_footprint`.
     Termination (`terminate_and_reap` in `runner/Process.cpp`) sends `SIGKILL`
     to the worker's process group and to its PID, then `SIGCONT` to the group
     so a worker stopped by `SIGSTOP` actually dies, then reaps it with
     `waitpid`. Workers talk to the plugin over stdin/stdout with
     length-prefixed frames (`runner/Protocol.h/.cpp`: `LOAD`/`EVAL`/`GO`/`SKIP`
     -> `LOADED`/`READY`/`RESULT`, shared request encoding and parsing on both
     sides). Workers keep deserialized pipelines, `FuncGraph` analysis and bound
     inputs keyed by pipeline identity, so consecutive batches skip process
     start-up, the 150 MB `Halide` library load, GPU context creation and
     input-bounds inference. An in-process `ProfilerScope` + bounded
     `custom_malloc` backend remains for `WITH_SERIALIZATION=OFF` or
     `sandbox_mode=in_process`; it has no crash isolation, so a candidate that
     faults takes the generator down with it.
  2. Every idle worker compiles the next candidate concurrently. When one
     reports `READY`, all still-compiling workers are suspended
     (`NtSuspendProcess` on Windows, `SIGSTOP` to the process group on POSIX)
     while it is timed, then resumed (`NtResumeProcess` / `SIGCONT`), so
     measurements never compete with compilation for cores, caches or memory
     bandwidth and no compile work is discarded.
  3. Compile-cost-aware admission: a new compile starts only while the median
     compile time observed for that pipeline fits in the batch budget; a compile
     already running may finish past it, bounded by the run deadline
     (`begin_worker_pool_run(budget_sec)`). Compiles killed at the run deadline
     still report their elapsed time as a lower bound. Every result carries its
     measured `compile_sec`, which later budget decisions consume.
- **Justification**: Lowering and LLVM/PTX codegen dominate candidate cost on
  deep pipelines (5–28 s per candidate; spike S1). Per-batch processes with a
  fixed per-candidate watchdog serialized compilation on Windows and killed
  every candidate whose compile exceeded the watchdog, leaving 14 of 34 baseline
  configurations with zero measured candidates. Persistent parallel workers
  raise compile throughput by the pool width, suspension keeps timing clean
  without wave barriers, and cost-aware admission spends the budget only on
  compiles that can finish.

### Decision 6: Canonical JSON `ScheduleTree` Serialization, Cache Replay, & Schedule I/O

- **Choice**: Represent every candidate and winning schedule as a canonical JSON
  `ScheduleTree` document (`ScheduleTree::to_json()` / `parse_json()`, sharing
  PGAS's standalone RFC 8259 `JsonParser` with `HardwareProfile` and
  `TuningConfig`), alongside Halide's C++ `schedule_source` body formatted by a
  single-path `ScheduleExecutionLog`-driven `Emitter` (`emit_schedule_source`
  formats the exact operations recorded by `ScheduleTree::apply_to_pipeline`
  without re-simulating handles or hoist loops). Disk cache entries
  (`cache_dir`), worker IPC (`halide_profile_guided_worker`), and explicit
  `schedule_in` / `schedule_out` files all consume and emit canonical
  `ScheduleTree` JSON, replaying directives directly onto the live `Pipeline`'s
  `Func`s in $\<1;\\text{ms}$.
- **Justification**: While `GenGen -e schedule` requires C++ statements in
  `AutoSchedulerResults::schedule_source`, C++ source requires recompilation,
  cannot be `#include`d from Python (`halide.Pipeline`), and is brittle to parse
  or diff. Canonical JSON `ScheduleTree` serialization provides forward- and
  backward-compatible named fields as new scheduling directives are added,
  zero-compile replay in both C++ and Python, clean git diffs, and direct input
  seeding for `partial`, `refine`, and cross-silicon `retarget` workflows.
- **Explained schedules**: with `explain=1` (default), `ScheduleExplainer`
  writes a short plain-language reason for each `Func` into its
  `FuncScheduleSpec::reason`, which `ScheduleEmitter` prints as a comment above
  the `Func`'s directives and which the JSON tree and decision report keep.
  Reasons are derived from the final schedule, not recorded from the rules that
  produced it, so they always describe the code as emitted: buffer sizes against
  the cache hierarchy, where a `Func` is computed and stored, parallel task
  counts against hardware threads, vector widths against native widths, and
  measured runtime shares. A `Func` inlined by the recompute-or-store model
  (Decision 12) gets its own comment comparing the estimated recompute time with
  the cost of storing it at root; other inlined `Func`s are listed once. The
  emitter itself adds the `hoist_storage` note, only when it emits that
  directive. The same facts drive `Check:` notes on decisions that look wrong:
  too few tasks, narrow vectors, GPU blocks that are not whole warps, large
  single-consumer intermediates, and root buffers read through a data-dependent
  index where computing the few values needed per consumer point (looking
  through inlined pointwise `Func`s) would do less work.

### Decision 7: The Five Universal Scheduling Laws (Replacing Motif Heuristics)

- **Choice**: Strictly separate **legality and completeness** (the schedule
  grammar) from **optimality** (empirical `Target::Profile` measurement +
  counterexample-guided repair) by collapsing all placement, staging, tiling,
  vectorization, unrolling, layout, software-pipelining, and refinement rules
  into **five universal, domain-independent compiler laws**—eliminating
  `StageMotif` enums, node-level cut flags, and separate CPU/GPU staging code:

  1. **Law 1 — Memory Placement & Staging Law *(Where Every Edge Lives)***:
     Evaluate every directed read edge $e = (u \\to v)$—whether $u$ is a `Func`,
     an `ImageParam`, or an `.in()` wrapper—per *edge* (never per node) along
     the consumer loop hierarchy $\\text{Root/DRAM} \\supset \\text{L2} \\supset
     \\text{L1/Shared} \\supset \\text{Register}$ using one Roofline objective:
     $$\\text{Cost}(u @ L) = N\_{\\text{eval}}(L) \\cdot C\_{\\text{ALU}}(u,
     \\mathcal{B}(e, L)) + \\frac{|\\mathcal{B}(e,
     L)|}{\\text{BW}(\\text{Mem}(L))}, \\qquad |\\mathcal{B}(e, L)| \\le
     \\text{Cap}(\\text{Mem}(L))$$

     - *Zero-growth hoisting*: $\\Delta\\mathcal{B}(e, L) = 0$ automatically
       hoists scalars, matrices, 1D LUTs, and broadcast slices above $L$ without
       blocking pointwise sibling edges (`LUT(g(x, y))` keeps `g` fused).
     - *Recursive staging*: High reuse or sublinear window growth (`floor(x/s)`,
       bilateral grids, boundary-clamp wrappers) stages `u.in(v)` in `GPUShared`
       / L1 `Stack`; applying the *exact same* operator once more (`Shared/L1`
       $\\to$ `Register`) synthesizes two-level `.in().in()` register load
       panels and `MemoryType::Register` accumulators.
     - *Multi-consumer & slice cones*: Compares $\\sum_j \\text{Cost}(u @ G_j)$
       against $\\text{Cost}(u @ \\text{root})$ to choose `Func::clone_in()` or
       fuse entire multi-octave pyramids inside slice-independent outer batch
       loops ($\\Delta\\mathcal{B}\_{\\text{batch}} = 1$).

  2. **Law 2 — Loop Tiling & Vector Lane Law *(How `Vars` and `RVars` Map to
     Hardware)***: Treat `PureVars` and `RVars` uniformly as a single iteration
     space $\\mathcal{I} = \\text{Vars} \\times \\text{RVars}$ partitioned
     across three hardware tiers: **`Grid/Parallel` $\\supset$
     `Tile/L1/Shared (ro)` $\\supset$ `Register/SIMD (ri)`** (a pure stage is
     simply $|\\text{RVars}| = 0$):

     - *Reuse-optimal lane axis*: Select the parallelizable axis (`SIMD` on CPU
       at narrowest AST operand width $|T|/b\_{\\min}$; `GPULane` / inner
       `GPUThread` on GPU at `max_vector_load_bytes`) that maximizes
       `coalesced_loads × broadcast_operands`, commuting inside any
       control-invariant `RVar`.
     - *2D/3D register & shared contraction blocking*: Tile pure axes into
       `(BlockTile, ThreadRegTile)` while placing outer reduction step `ro` in
       the middle `Tile/Shared` tier (*above* `gpu_threads` / SIMD) and `ri` in
       the `Register` tier, so staged operand panels at `ro` serve all threads
       and accumulators stay in registers.

  3. **Law 3 — Constant-Folding Unroll Law *(When Unrolling Simplifies Code)***:
     Specialize (`.specialize(min == M).specialize(extent == E)`) and unroll any
     small-extent axis (`Var`, `RVar`, or specialized clone) by factor $k$ iff
     constant-folding $k$ iterations collapses modular/branch structure (`Mod`
     phase periods $P_d = \\operatorname{lcm}$, `Select`, `mux` interpreters,
     `RDom::where` predicates) or increases FMA-to-load reuse within the
     live-SSA register and instruction-cache AST budgets.

  4. **Law 4 — Storage Layout & Ring Overlap Law *(How Buffers Align and
     Pipeline)***: Configure every materialized or staged buffer with two
     orthogonal properties—**spatial layout** and **temporal ring depth $K$**:

     - *Conflict-free layout*: Permute `reorder_storage` so the stride-1 storage
       axis matches the dominant consumer's lane axis, and pad multi-row inner
       strides via `align_storage` so $\\gcd(\\text{RowStride},
       N\_{\\text{banks/sets}}) = 1$.
     - *Ring folding & async overlap*: Apply `fold_storage(L, K)` with $K =
       \\text{span} + 1$ for spatial sliding windows and $K = 2$
       (double-buffering) when overlapping producer–consumer stages via
       `MemoryType::GPUSharedAsync` (`cp.async`), strictly guarded CPU
       `.async()`, or streaming CPU `.prefetch()`, while merging co-staged
       sibling loops and barriers via `Func::compute_with`.

  5. **Law 5 — Composable Rewrite & Single-Oracle Search Law *(How Schedules
     Evolve)***: Express Phase 3/4 candidate generation, soft-cut dissolution,
     and multi-coordinate crossover as small, pure
     `ScheduleTree -> ScheduleTree` rewrite operators—`StepLCA(u, ±1)`,
     `StageEdge(e, tier)`, `FuseSiblings(u, w, L)` (`compute_with`),
     `AlignStorage(u)` (`reorder_storage`), and `TuneOccupancy(u, R)`
     (`.gpu_max_registers`)—all validated by **one** shared `Legalize` +
     `Pruner` oracle.

| Universal Law                            | Subsumed Legacy Rules & New $>2\\times$ Capabilities                                                                                                           |
| :--------------------------------------- | :------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| **1. Memory Placement & Staging Law**    | $\\Delta\\text{box}=0$ hoisting, per-edge LUT pass-through, `.in()` / `.in().in()`, sublinear bricks, clamp amortization, `clone_in`, slice pyramids.          |
| **2. Loop Tiling & Vector Lane Law**     | Reuse-matrix `SIMD`/`GPULane` selection, narrow-SIMD widening, `Var`/`RVar` commutation, 2-level `(Block, RegTile)` + `ro`-above-threads GEMM/conv.            |
| **3. Constant-Folding Unroll Law**       | `.specialize()` small-channel inner unrolling, Bayer/phase $P_d = \\operatorname{lcm}$ unrolling, constant-`RDom` `mux` collapse, live-SSA/AST caps.           |
| **4. Storage Layout & Ring Overlap Law** | Consumer-aligned `reorder_storage`, coprime bank/set padding, sliding `fold_storage`, double-buffered `cp.async` / `.async()` / `.prefetch()`, `compute_with`. |
| **5. Composable Rewrite & Search Law**   | Per-node LCA stepping, soft-cut dissolution (`ComputeRoot` $\\leftrightarrow$ `StoreAtComputeAt`), cross-cut layout tuning, surrogate crossover.               |

To surpass legacy handwritten `apps/` schedules by **$>2\\times$** without
introducing motif heuristics, the five laws expose five simple, composable
capabilities:

- **Smart Cut Cloning & Reduction Slicing *(Law 1)***: Treats multi-consumer and
  large-DAG partition boundaries as **soft cuts** (`is_hard_semantic_cut` only
  on true semantic barriers), allowing low-arithmetic-intensity producers to
  clone per consumer (`Func::clone_in`) instead of streaming
  $60\\text{--}125;\\text{MB}$ through DRAM, slicing `RVar`-indexed producers at
  outer reduction chunks (`ComputeAt(consumer, ro)` + `.bound_extent`) even when
  output bounds are symbolic, and fusing multi-octave pyramids inside unsplit
  outer `(z, c)` slice loops.

- **Wide Async Staging, Thread Coarsening, & Multi-Stage Consolidation *(Laws 1
  & 2)***: Flattens cooperative `.in()` shared-memory copies across all
  workgroup threads at 128-bit vector widths (`GPUSharedAsync` `cp.async` /
  vectorized `GPUShared`), attaches two-level `.in().in()` shared $\\to$
  register prefetch across both coarsened stencils and reductions, emits
  vectorized GPU global epilogue stores when no direct register hazard exists,
  and consolidates deep multi-update `ComputeRoot` chains ($\\ge 4$ stages)
  under a single parallel `.in()` tile wrapper to eliminate $K$ thread-pool
  barriers.

- **Guarded Specialization & Clean Loops *(Law 3)***: Uses runtime-guarded
  `.specialize()` clauses on small symbolic channel extents and vector-aligned
  inner extents to unlock inner channel unrolling (`.unroll(ci)`), hoists
  loop-invariant `RDom::where` predicates outside SIMD loops, and applies
  profile-guided `.never_partition_all()` to eliminate $3\\times 3$ clamped
  stencil loop splitting.

- **Shared Atomics, Streaming Prefetch, & Register Tuning *(Law 4)***:
  Privatizes data-dependent histogram/grid scatters across coalesced GPU warp
  lanes (`.atomic()` + `GPUShared` / `GPULane` on backends supporting hardware
  atomics, including `CUDA`, `Metal`, `Vulkan`, `D3D12Compute`, and `OpenCL`),
  emits non-faulting CPU `.prefetch()` across streaming spatial loops, and
  sweeps `.gpu_max_registers()` occupancy caps on top CUDA kernels.

- **Bottleneck-Focused Boundary Rewrites *(Law 5)***: Uses per-`Func`
  `Target::Profile` attribution in Phase 4 to focus rewrite operators—soft-cut
  `CloneCut` (`clone_in`), `BottleneckInline`, `DissolveSoftCut`,
  `ConsolidateUpdates`, `ToggleNeverPartition`, and `InjectPrefetch`—directly on
  the 1–2 stages dominating end-to-end latency.

- **Justification**: A bag of `if/else` motif rules fails on novel DAG
  topologies and duplicates legality checks across passes. Reducing the entire
  compiler grammar to five orthogonal laws shrinks rule complexity while
  unlocking schedules—such as double-buffered `cp.async`, `compute_with` diamond
  fusion, and slice-fused pyramids—that even expert handwritten schedules rarely
  write by hand.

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

### Decision 9: Externalized JSON Rule Configuration (`TuningConfig`) and Named Constants

- **Choice**: Externalize the tunable `func_graph` partitioning, `grammar`,
  `pruner` (including `HardwareModel` bandwidth ratios, compute-unit throughput
  multipliers, fallback tier capacities, and archetype thresholds), `search`,
  and `tactics` thresholds into `TuningConfig` (built-in defaults, mirrored by
  `configs/default_config.json`, overridable via
  `autoscheduler.config=<path.json>`), and place physical target/device limits
  (such as `max_vector_load_bytes` and `max_vector_lanes`) in `HardwareProfile`
  (`targets/*.json`). One field list per section (`Config.cpp`) drives parsing,
  validation, and `to_json`. Override files may be partial; unknown sections and
  keys are logged at `aslog(1)` and ignored. Avoid hardcoded numeric thresholds
  or `constexpr` policy literals in tactics, pruning, or hardware modeling code.
- **Justification**: Separating structural compiler mechanisms from numeric
  policy parameters keeps every scheduling pass transparent and testable, allows
  domain- or target-specific tuning without recompiling `Halide_ProfileGuided`,
  and automatically incorporates active configuration state into the SHA-256
  `ScheduleCache` key. Some passes still build a default `TuningConfig` or
  `PrunerConfig` internally instead of using the user's (see `PROGRESS.md`
  "Known issues & search-changing backlog"), so not every knob is honored
  everywhere yet.

### Decision 10: Five Orthogonal `>2x` Compiler Modules (`Staging`, `Fusion`, `TensorTiler`, `IsoSearch`, `GuardSynthesizer`)

- **Choice**: Eliminate remaining structural expressiveness, partitioning,
  dimensionality, search-throughput, and symbolic-boundary ceilings via five
  self-contained, heuristic-free compiler modules:
  1. **`Staging` *(Recursive Staging IR)***: Promotes `.in(v)` (`WrapEdge` and
     explicit-consumer `SelfWrapRoot` `f.in(consumers)` compatible with
     `deep_copy`-cloned pipelines), `.clone_in(v)` (`SplitCone`), and
     `.rfactor(rv, u)` (`FactorReduction`) into first-class `StagingSpec` nodes
     carrying explicit `StageScheduleSpec` `wrapper_stages` (`"$d"` / `"$rN"`
     stage plans replayed via `WrapperDriver` + `replay_wrapper_stage_plan`) and
     recursive $N$-hop `nested_stagings` (`.in().in()` chains such as
     `DRAM → Stack → Register` or `DRAM → GPUShared → Register`), unlocking
     privatized L1 `Stack` / `GPUShared` `.rfactor()` and `f.in()` histograms
     (`hist`, `bilateral_grid`, `bgu`), multi-consumer shared tile staging
     (`lens_blur`, `harris`, `nl_means`), N-D flattened cooperative `GPUShared`
     loads, and fused `SelfWrapRoot` (`MemoryType::Tile` → `GPUShared` bridge)
     single-kernel cooperative matrix epilogues (`cuda_mat_mul`, `conv_layer`,
     `resnet_50`).
  2. **`Fusion` *(Rule-Based Structural Cuts)***: `solve_fusion_cuts` makes one
     reverse-topological pass of named cut rules over the DAG: semantic
     boundaries Halide requires (pipeline outputs, `extern` stages, global
     scatters, pure-dim-free recurrences), data-dependent gathers, multi-scale
     pyramid boundaries, coarse upsample sources, tiny invariant tables,
     contraction-epilogue cuts (`mark_contraction_epilogue_cuts`, splitting deep
     multi-contraction graphs at pointwise epilogue sinks using
     `FuncGraphConfig::{contraction_partition_min_stages, max_contraction_epilogue_hops}`
     so 500+ Func neural networks partition cleanly per operator block),
     unsupported 64-bit device types (`CutReason::HostOnlyType` when
     `!HardwareCapabilities::supports_device_type(t)`, keeping small `Float(64)`
     / `Int(64)` precomputations on host CPU for 32-bit GPU targets such as
     Metal, D3D12Compute, WebGPU, and baseline Vulkan), and a large-graph
     compile-budget cut, followed on GPU by capacity-driven splitting of
     oversized subgraphs (Dynamic Caching / Metal targets).
     `should_checkpoint_trapezoid_by_roofline` compares the recompute and tile
     memory time of keeping a producer fused against the DRAM round trip and
     launch overhead saved, and `can_stage_bounded_gather_halo` admits shared
     halo staging for bounded random gathers (`lens_blur`). `GPUShared` usage is
     accounted with topological `[birth, last_consumer_read]` liveness intervals
     matching `FuseGPUThreadLoops.cpp`.
  3. **`TensorTiler` *(Rank-Agnostic 4-Tier $N$-D & Cooperative-Matrix
     Tiler)***: Generalizes 2D `Tiling`/`Reduction` into a 4-tier affine tiling
     solver ($\\text{Grid} \\supset \\text{CTA/L2 Tile }(r_o, w_x \\times
     w_y\\text{ warps}) \\supset \\text{Warp/SIMD/}\\texttt{MemoryType::Tile}
     \\supset \\text{Register Micro-Tile }(r_i)$) maximizing operational
     intensity $\\prod_d b_d \\big/ \\sum_e |\\text{Proj}\_e(b)|$ across
     arbitrary $N$-D tensor subspaces (`(d, x, y, b)`), synthesizing multi-warp
     $8 \\times 8$ / 64-register GPU CTA contractions (`cuda_mat_mul`,
     `conv_layer`, `depthwise_separable_conv`, with exact odd-extent warp
     divisors and both `GPUShared`-staged `BlockRegisterAccumulator` and
     zero-barrier `BlockRegisterDirect` cache-load variants), channel-outer
     NEON/AVX2 contractions with exact-divisor L1D weight-panel packing
     (`WeightPanelPack`) and partial-wave parallel fusion (`conv_layer`,
     `resnet_50` CPU), 2D and 3D `MemoryType::Tile` cooperative matrix bindings
     (CUDA WMMA, x86 AMX, and Metal `simdgroup_matrix<float, 8, 8>` for both
     `1x1` and `GPUShared`-padded `3x3` convolutions with fused `GPUShared`
     epilogues), $\\ge 64\\text{ B}$ / $128\\text{ B}$ cache-line transpose and
     `rfactor` strips (`iir_blur`), and thread-private 4-channel
     `MemoryType::Register` accumulators (`nl_means`).
  4. **`IsoSearch` *(Subgraph Isomorphism Deduplication)***: Groups subgraphs
     that are isomorphic modulo extent (same op profiles, stage ranks, edge
     footprints, spatial extents, and L1/L2/DRAM residency tier) so repeated
     structures (32 stencil stages, 8–10 pyramid octaves, ResNet blocks) are
     timed once per class in descending work order (up to
     `SearchConfig::contraction_max_isolated_subgraphs`), with isolated GPU
     subgraphs batching `SearchConfig::gpu_isolated_sync_batch` back-to-back
     async launches per `device_sync()` so per-command-buffer sync latency does
     not mask kernel compute differences (whole-pipeline timing always uses 1
     for RunGen parity), then transfers the representative's winner to each peer
     by matching normalized schedule traits
     (`transfer_isomorphic_winner_variant`).
  5. **`GuardSynthesizer` *(Estimate-Driven `.specialize()` & Polymorphic
     Execution Envelopes)***: Synthesizes conjunctive `.specialize(cond)` fast
     paths from structural parameter estimates (small scalar integer parameters,
     small input buffer dims, unit-extent stride collapse
     `extent_0 == 1 => stride_1 == 1`, and inner extents that are multiples of
     16\) while preserving an exact unspecialized fallback. When
     `GrammarConfig::enable_polymorphic_envelopes` is enabled on CPU outputs,
     `synthesize_polymorphic_envelope` extends these guards with symbolic
     `SymbolicSplitKind::{WorkGatedParallel, WaveBalanced}` outer splits
     (collapsing the outer parallel loop to 1 inline iteration when runtime work
     falls below the `HardwareModel` barrier payoff threshold, with zero IR
     duplication and full compatibility with `compute_with` and `.async()`) and
     flat 1-level `StageSpecialization` overrides (`GuardAtom` predicates for
     planar vs. interleaved `HWC` on unconstrained 3D `W x H x C` interfaces, or
     width-tiered `DimAtLeast` `ShiftInwards` vs. `GuardWithIf` — varying only
     `StageSchedule` directives because `Func::specialize` returns a `Stage`
     rather than a `Func`), verified in a single worker compile across
     `[EstimatePlanar, EstimateInterleavedHWC, TinyROI_17x19]` by rebinding
     runtime buffer strides and extents in memory
     (`confirm_polymorphic_schedule_regimes`).
- **Justification**: Each module replaces ad-hoc special cases with one clean
  algebraic invariant, allowing PGAS to surpass handwritten `apps/` schedules by
  $>2\\times$ without domain-specific heuristics.

### Decision 11: Measure What Ships, Within the Budget

- **Choice**:
  1. **Fidelity**: candidates are timed with the same protocol and problem
     instance `RunGen --estimate_all` uses (Decision 1), and the emitted
     schedule -- the winner after re-legalization and `GuardSynthesizer` /
     polymorphic-envelope `.specialize()` guards (plus
     `confirm_polymorphic_schedule_regimes` on host-JIT CPU targets) -- is timed
     against the measured winner with its specializations compiled in
     (`compile_specializations`); the faster one ships. No unmeasured
     post-search transformation can make the result slower.
  2. **Compile-neutral tail canonicalization**: on Funcs whose over-compute can
     never widen a pipeline input or output region (`FuncNode::round_up_safe`:
     every upstream input access is clamped or boundary-conditioned), pure-stage
     `ShiftInwards` tails become `RoundUp`. Both compute the same $\\lceil
     E/F\\rceil F$ points, but RoundUp avoids the clamped min/max chains that
     make sliding-window, storage-folding and allocation bounds inference
     dominate lowering (2–4x faster lowering on deep CPU pipelines).
     Update-stage tails stay guarded: their extents are unknown at this point,
     so RoundUp would not be compute-neutral there.
  3. **Budget contract**: Phase 4 repeats bottleneck-directed rounds around the
     current best (re-profiling it on CPU after each improvement) until no
     unmeasured neighbor remains or only one compile is left for confirmation.
     Phase 5 equivalence verification always runs for race-condition directives;
     otherwise it runs only when four full-pipeline compiles at the observed
     compile time fit in the remaining budget, since Halide schedules preserve
     semantics by construction. If no whole pipeline is ever timed (common when
     full compiles take most of the budget), PGAS emits the grafted rank-0
     Roofline candidates, with each subgraph's isolated screening winner in
     place of its rank-0 candidate where one was measured.
- **Justification**: Spikes S1 and S3 showed that the binding constraints were
  compile throughput and measurement fidelity, not search strategy: the harness
  under-sized inputs whose region depends on their own extent (bilateral-grid
  splat bound as 1x1x1, timing bgu 5x too fast), and fixed-count GPU epochs
  never left idle clocks (Spearman rank correlation with ground truth -0.06;
  0.93 with the benchmark loop). A search can only be as good as its objective.

### Decision 12: Group-and-Measure Search

- **Problem**: the remaining gaps to handwritten schedules are structural. The
  candidate layer emits whole-subgraph templates (a dominance-lattice level ×
  tile ladder × fixed micro-tiles), while the decisions that make the
  handwritten `apps/` schedules fast are per `Func` and per edge
  (`local_laplacian` inlines `gPyramid[0]` into the two levels its consumer
  gathers and `clone_in`s it for the downsample; `lens_blur` computes its whole
  pyramid inside one `(z, c)` slice loop; `stencil_chain` roots every 11th
  stage). Measuring is also too expensive: 5–28 s whole-pipeline compiles leave
  5–40 measurements per 30 s on exactly the deep pipelines with the largest
  gaps.
- **Choice**: drive production search exclusively through Group-and-Measure: the
  **fusion group** is the unit of search: one `Func` realized at root (its sink)
  plus everything computed inside its loop nest; inlined `Func`s join every
  group that reads them (`partition_into_groups`). Pipeline cost is the sum of
  isolated group times (`measure_grouping`, with $O(1)$ pre-lowering structural
  hash reuse in `GroupEvaluator`) plus per-call intermediate allocation
  (`alloc_ns_per_byte`) and extra GPU kernel launches (`gpu_launch_ns`). Groups
  are formed by `screen_subgraph_groups` (isolated per-subgraph measurement,
  `IsoSearch` peer transfer, and multi-subgraph crossover) followed by
  `merge_tactical_groups` (`TacticRegistry::default_registry()` across the 4
  stratified decision trees: `Inline`, tile `ComputeAt` / `GPUShared`, CPU
  `StoreAtComputeAt` sliding windows, multi-output root `compute_with` up to
  `TacticsConfig::max_output_compute_with_peers`, per-edge gather
  `SplitConsumers`, 4D `(z, c)` `SchedulePyramid`, `ParallelizeReduction`, and
  `TileReduction`), with per-group bottleneck attribution
  (`measure_group_profile_metrics`) feeding `run_bottleneck_cegar` when
  whole-pipeline `Target::Profile` is disabled (GPU, `SME2`, or `>= 22`-node CPU
  graphs).
- **Measurement facts the model must include** (spike G1, `PROGRESS.md`):
  1. A sink that is an intermediate of the full pipeline is realized there in a
     padded allocation: `RoundUp` tails compute past the required region, so an
     isolated group's output buffer is sized by `round_up_computed_extents`.
  2. A `compute_root` intermediate is allocated on every call. On the Windows
     dev host this costs ~160 ns/KB in first-touch page faults (1.31 ms for 8.4
     MB, 9x the 0.15 ms to compute it), measured per target by
     `intermediate_alloc_ns_per_byte`. On macOS (Apple M5 Max) `malloc` reuses
     freed large regions (`~0`), and Halide's Metal runtime pools intermediate
     `MTLBuffer`s when `halide_reuse_device_allocations` is active while caching
     `MTLComputePipelineState`s per compiled `MTLLibrary` (leaving one
     `gpu_kernel_launch_ns` dispatch per root stage).
  3. Gather selectivity: `EdgeFootprint::data_dependent_dims` /
     `distinct_index_exprs_per_dim` record how many values a data-dependent
     index reads per consumer point, so recomputing a gathered producer is
     costed as `consumer points × values read`, not its full extent
     (`WorkModel::GatherWork`).
- **Recompute or store** (`RecomputeOrStore`, CPU and GPU): for every inlinable
  single-stage `Func` that is not a structural cut or pyramid level,
  `mark_cheaper_to_recompute` compares inlining it into all consumers
  (`Σ call sites × consumer evaluations × ops / sustained ops/ns`, visiting
  consumers first so inlined chains multiply) against computing it once at root
  (`points × ops / ops/ns + gpu_launch_ns + bytes × alloc ns/byte`, plus a
  DRAM/VRAM round trip on discrete GPUs or when intermediates exceed CPU
  LLC/Apple Silicon SLC). Host/device probes (`intermediate_alloc_ns_per_byte`,
  `gpu_kernel_launch_ns`, `sustained_stencil_gops`) populate
  `HardwareProfile::memory_system` at startup; on GPU, DRAM-spilling
  (`bytes > SLC`) zero-spatial-halo LUT volumes use the sustained GPU ALU rate
  (`gpu_sustained_peak_fraction * peak_fp32_gflops`) rather than the
  memory-bound stencil probe rate, while multi-consumer pure Funcs reading
  computed (non-boundary-wrapper) producers and feeding multi-stage reductions
  remain eligible for nested L1/L2 fusion. Funcs where recomputing wins
  (`FuncNode::prefer_inline`) are not cut when shared across subgraphs, and
  `generate_baseline_schedule` / `build_canonical_tactical_seeds`
  (`synthesis/Candidates.cpp`) inline them via `inline_cheaper_to_recompute`
  while keeping `legalize_schedule` pure so deliberate `ComputeRoot` proposals
  are preserved.
- **Targets**: per app, at least
  `min(2x handwritten, 85% of the bandwidth roofline)` (`scripts/ceilings.py`;
  several handwritten CPU schedules already run at the DRAM roofline, so 2x is
  not physically reachable there), reported at 30 s and 120 s budgets, with
  generator interface facts both on and off (`interface_facts`,
  `eval_apps.py --interface-facts both`).

### Decision 13: Four-Layer Decoupled Algebra, Hardware Model, Schedule State & Tactical Search

- **Problem**: Coupling AST pattern matching (`node.func.*`), hardware ISA
  checks (`Target::*` / `has_gpu_feature()`), loop-footprint simulation, and
  schedule mutations inside monolithic passes made adding new hardware units or
  customizing search phases invasive and hard to unit-test in isolation.
- **Choice**: enforce strict four-layer separation across
  `src/autoschedulers/profile_guided/`:
  1. **Layer 1 (`ProgramAlgebra`, `FuncId` & `GraphWalk` combinators)**:
     extracts `StageAlgebra` (including `ScatterTrait::injective_rvar_mask` for
     provably disjoint `RVar` scatter tiling), `AccessRelation` (`reuse_ratio`,
     `has_crossed_stride1`, `is_dim_decoupled`), and pre-resolved dense `FuncId`
     adjacency once in `Analyzer::analyze_program_graph`, exposing stack-inline
     `FuncBitSet` cone/topological folds (`for_each_in_producer_cone`,
     `for_each_in_consumer_cone`, `fold_topological`, `has_directed_path`,
     `share_upstream_producer`) and `for_each_effective_read_edge` (composing
     `AccessRelation` across `ComputeInline` and `SplitCone` hops once).
     Downstream passes never traverse `Func` ASTs directly.
  2. **Layer 2 (`HardwareModel`, `ExecutionHierarchy` & `TargetDirective`)**:
     maps `Target` and `HardwareProfile` into declarative `ExecutionHierarchy`
     (grid/subgroup/lane annotations, fast/shared/outer memory tiers, occupancy
     clamping, and coalesced load widths), `HardwareCapabilities`
     (`ComputeUnitSpec` with accumulator/staging residency and transition costs,
     `TransferEngineSpec`, `supported_atomic_types`, `supports_device_type`),
     N-tier `MemoryHierarchy` (`MemoryTierId::ThreadFastHeap`), and
     `CostModelParams` (explicitly decoupling `structural_dram_bw_bytes_per_ns`
     and `peak_compute_ops_per_ns` from startup-probed `dram_bw_bytes_per_ns`).
     Only lowering (`schedule/Schedule.cpp`, `schedule/Staging.cpp`) queries
     `Target::has_feature`; target intrinsics travel as `TargetDirective`
     records (`SMEStreaming`, `CUDAMaxRegisters`, `StoreInTile`,
     `VNNISplitStorage`).
  3. **Layer 3 (`schedule/RealizationTree` + `estimates/CostAlgebra` +
     `proposals/` + `synthesis/` + `tactics/`)**: `schedule/RealizationTree`
     unifies group-sink resolution (`resolve_canonical_group_sinks`),
     `origin_dim_mask`-provenance `LoopLevelNode` trees, sliding-ring footprint
     propagation (`RealizationTree::compute_footprints`, delegated to by
     `Footprint`), real and recursive `nested_stagings` `StageInstanceNode`s,
     composed `ResolvedEdgeNode`s, `visit_realization_tree`, and `ScheduleQuery`
     caching; `estimates/CostAlgebra` provides single-source `StageCostTerms`
     shared across `Roofline`, `Estimates`, `Recompute`, `Fusion`, `Pruner`
     on-chip traffic tie-breaking, and `SurrogateModel`; `proposals/` owns
     `DecisionCursor` and transactional `EditOp` scripts; `synthesis/` owns
     unified `ScopeTilePlan` solvers over `ExecutionHierarchy` (including 2D/3D
     multi-tile `2×2`/`4×2` `MemoryType::Tile` MMA blocking, 3D
     channel-innermost GPU register contractions, and CPU TLB strip splits) and
     5-pass modular `Legalize`; and `tactics/` exposes the 4 stratified decision
     trees (`TopologyTree`, `ResidencyTree`, `MappingTree`, `EnvelopeTree`).
  4. **Layer 4 (`search/`)**: `search/Capacity` runs pure, non-mutating
     `check_subgraph_capacities` returning structured `CapacityViolation`s (with
     TLB strip/channel repair isolated in `try_repair_subgraph_tlb_pages` and
     kernel-wide `WrapEdge`/`SplitCone` `wrapper_stages`/`nested_stagings` + 3D
     `GPUThread` caps enforced in both `Legalize` and `Capacity`), `Pruner`
     ranks ties by quantized `onchip_traffic_ns` and name-free topological
     hashes, and `search/Search` feeds Phase 3 group-telemetry observations into
     `SurrogateModel` so Phase 4 CEGAR starts warm with `MaternGP4D` active.
- **Status**: `ScopeTilePlan` over `ExecutionHierarchy`, unified
  `StageSpecialization` guards (with automatic legacy JSON upgrade), first-class
  `StagingSpec::{wrapper_stages, nested_stagings}`, `RealizationTree`
  sliding-ring footprints, scalar/buffer `ArgumentEstimates` substitution,
  name-free `Pruner` tie-breaking, and shared `prepare_schedule_for_measurement`
  across worker and `exec_hook` are all unified and verified across 10/10 CTest
  suites (138 unit tests, 70 goldens, 239 round-trips) and 34/34 macOS CPU/Metal
  plus 34/34 Windows CPU/CUDA corpus apps.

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
    "scheduler_policy": "p_cores_only",
    "heterogeneous_perf_cores": false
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
    "ridge_point_flops_per_byte": 17.6,
    "alloc_ns_per_byte": 0.149,
    "sustained_gops": 304.4,
    "gpu_launch_ns": 12000.0
  },
  "gpu": {
    "present": true,
    "compute_units": 16,
    "warp_or_simdgroup_width": 32,
    "max_threads_per_threadgroup": 1024,
    "max_threadgroup_dim_z": 64,
    "max_threads_per_sm": 1024,
    "max_blocks_per_sm": 32,
    "registers_per_sm": 65536,
    "threadgroup_memory_bytes": 32768,
    "max_registers_per_thread": 255,
    "max_vector_load_bytes": 16,
    "max_vector_lanes": 4,
    "shared_memory_banks": 32,
    "shared_bank_width_bytes": 4,
    "supports_fp64": false,
    "supports_int64": true,
    "unified_memory": true,
    "dynamic_caching": true
  }
}
```

`alloc_ns_per_byte` (per-call cost of a fresh heap intermediate beyond writing
it), `sustained_gops` (ops/ns of vectorized, parallel stencil code),
`gpu_launch_ns`, and `measured_dram_bw_gbps` (STREAM-scale DRAM bandwidth over a
working set exceeding LLC/SLC) are optional; on host-JIT targets with a probed
profile they are measured at startup and rounded to 2^(k/4) steps.
`HardwareModel::from_profile` routes `measured_dram_bw_gbps` into
`CostModelParams::dram_bw_bytes_per_ns` while keeping structural ridge-point
priors
(`CostModelParams::{structural_dram_bw_bytes_per_ns, peak_compute_ops_per_ns, ridge_point_ops_per_byte}`
from `sustained_dram_bw_gbps` / `peak_fp32_gflops` /
`ridge_point_flops_per_byte`) decoupled so true probed DRAM bandwidth (~345 GB/s
on Apple M5 Max CPU, ~447 GB/s on Metal) never distorts `RecomputeOrStore`
cone-splitting or AST complexity cutoffs.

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

### 4.2 Algebraic Spanning `ScheduleTree` Grammar & The Five Universal Laws

Rather than heuristic `if/else` pattern guesses, PGAS generates a **spanning set
of provably legal `ScheduleTree` ASTs** from the **Five Universal Scheduling
Laws** (Decision 7) constrained by exact interval/box feasibility
(`Internal::boxes_required`, `can_prove`, `prove_associativity`):

1. **Law 1 — Memory Placement & Staging
   (`DRAM -> L2 -> L1/Shared -> Register`)**: Evaluates each read edge $e=(P
   \\to C)$ per edge along $\\text{LCA}(C_1, \\dots, C_n) = [L_0, \\dots, L_m]$.
   Edges with $\\Delta\\mathcal{B}(e, L)=0$ hoist automatically (keeping
   pointwise sibling edges fused past bounded LUT gathers); sublinear or
   multi-tap reused edges stage `.in(C)` in `GPUShared` / L1 `Stack`, and
   recursive application from `Shared/L1 -> Register` yields `.in().in()` vector
   load panels and `MemoryType::Register` accumulators; multi-consumer and
   batch-sliced pyramids compare cone recomputation (`clone_in` / outer-slice
   fusion) against `root` DRAM round-trips.
2. **Law 2 — Unified 3-Tier Loop Tiling & Vector Lanes
   (`Grid ⊃ Tile/ro ⊃ Register/ri`)**: Partitions `PureVars × RVars` across
   hardware tiers using IR-divisor, cache/page-boundary, and 2D core-grid
   splits; picks the `SIMD`/`GPULane` axis maximizing `coalesced × broadcast`
   reuse at narrowest AST element width across both pure and associative
   reduction update stages (commuting inside control-invariant `RVar`s,
   weighting CPU micro-tile selection by exact spatial overlap efficiency
   `ext / ceil_mult(ext, u)`, keeping standalone CPU contractions without staged
   `RVar` producers contiguous with `2×` inner `RVar` unrolling when
   `ud * ux * uy + ud + 2 <= num_vec_regs`, and gating SME2 streaming
   transitions on `vec_extent >= sme_lanes` and
   `total_points >= min_parallel_work_ops`); and places outer reduction tiles
   `ro` (`rvar_stage_chunk_size` and `2x`) in the `Tile/Shared` tier above
   `gpu_threads` with hardware-budgeted 2D `(rx × ry)` per-thread register
   micro-tiles (`gpu_thread_local_max_bytes / elem_bytes`) inside.
3. **Law 3 — Constant-Folding Unrolling & Specialization**: Emits
   `.specialize(dim.min() == M).specialize(dim.extent() == E)` on small symbolic
   axes, semantics-preserving phase-parity `.specialize()` guards
   (`min % P == 0 && extent >= P && extent % P == 0` via
   `Guards::synthesize_phase_parity_specializations`) when a subgraph has
   modular phase period `P >= 2`, and unrolls inner `Var`s, `RVar`s, or
   specialized channel/phase loops (including subgraph 2D 1-tap `phase_y`
   scanline unrolling tagged `+py` on CPU while preserving exact full-extent
   small-channel unrolls) whenever constant folding collapses
   `Mod`/`Select`/`mux`/`RDom::where` branches or raises FMA-to-load reuse
   within live-SSA and I-cache budgets.
4. **Law 4 — Storage Layout, Coprime Padding, & Ring Overlap**: Aligns producer
   `reorder_storage` stride-1 axes with consumer lanes (including `(x, c, y)`
   row-interleaved layout on internal 3D CPU roots whose trailing channel/level
   axis runs inside `y` — with `SchedulePyramid:CpuOctaveLayout` jointly moving
   outer-parallel channel axes inside `y` and re-anchoring attached children so
   `(x, c, y)` storage never pairs with outer-`c` false sharing — accounted as a
   single contiguous active TLB plane in `Capacity`), pads CPU and
   constant-extent GPU panel strides so $\\gcd(\\text{RowStride},
   N\_{\\text{banks/sets}}) = 1$ while restricting symbolic `GPUShared` stencil
   tiles to power-of-two `align_storage` moduli (avoiding lowered 32-bit `/ m`
   divisions and `2*m` padded strides), folds sliding rings by $K = \\text{span}
   \+ 1$ and software-pipelined rings by $K = 2$ (`GPUSharedAsync` `cp.async`,
   guarded CPU `.async()`, streaming `.prefetch()`), clones inlined
   multi-consumer producers into local CPU sliding windows for dense stencil
   consumers (`SplitCone` / `.clone_in()`), and merges co-staged sibling loops
   via `Func::compute_with`.
5. **Law 5 — Composable `ScheduleTree` Rewrites & Single Legality Oracle**:
   Applies orthogonal rewrites (`StepLCA`, `StageEdge`, `FuseSiblings`,
   `AlignStorage`, `TuneOccupancy`, and AST-bounded Phase 4
   `PlaceFunc:BottleneckInline`) filtered by one shared `Legalize` + `Pruner`
   pass (pruning redundant same-anchor CPU `WrapEdge` copies and resynchronizing
   nested `GPUShared` children's cooperative thread shapes via
   `resync_gpu_shared_children` whenever `TuneLoops` mutates a GPU host tile or
   unroll factor).

| Brittle Heuristic (Avoided)                    | Unified Law Mechanism                                                                                                                                      |
| :--------------------------------------------- | :--------------------------------------------------------------------------------------------------------------------------------------------------------- |
| *"If `c` is 3 or 4, reorder/bound `c`."*       | **Laws 2 & 3**: Reuse-optimal lane selection + `.specialize(min == M, extent == E)` with inner constant-folding unroll.                                    |
| *"If LUT or small matrix, `compute_root`."*    | **Law 1**: Per-edge $\\Delta\\mathcal{B}(e, L) = 0$ hoists `LUT`/matrix while keeping pointwise sibling image edges fused in the same kernel/strip.        |
| *"If pyramid, cut every 2nd octave."*          | **Laws 1 & 5**: Batch/slice-independent pyramids ($\\Delta\\mathcal{B}\_B = 1$) fuse in L2/`Shared`; soft cuts dissolve empirically via `StepLCA`.         |
| *"Special-case GEMM / conv / bilateral."*      | **Laws 1, 2, & 4**: Recursive `StageEdge` (`.in()` / `.in().in()`), 3-tier `(Block, ro, RegTile)` tiling, and double-buffered `cp.async` + `compute_with`. |
| *"Fuse fixed $N$ stages; cap `RVar` product."* | **Laws 1 & 3**: Exact byte-capacity residency across tiers + AST constant-folding shrinkage & live-SSA unroll bounds.                                      |

```mermaid
flowchart LR
    DAG["DAG Edges + Exact box_required<br/>(Only extern / scatter hard-cut)"] --> L1
    L1["Law 1: Memory Placement &amp; Staging<br/>DRAM &rarr; L2 &rarr; L1/Shared &rarr; Register<br/>&Delta;B=0 hoist, .in()/.in().in(), clone_in"] --> L2
    L2["Law 2: Loop Tiling &amp; Vector Lanes<br/>Grid &sup; Tile/ro &sup; Register/ri<br/>Reuse-matrix lanes &amp; RVar commutation"] --> L3
    L3["Law 3: Constant-Folding Unroll<br/>.specialize() + Mod/Select/mux collapse<br/>within Live-SSA &amp; I-Cache budgets"] --> L4
    L4["Law 4 &amp; 5: Layout, Ring Overlap &amp; Rewrites<br/>Coprime stride, fold_storage(K), cp.async/.async,<br/>compute_with + Single Legality Oracle"]
```

Key Halide semantic legality and hard resource invariants enforced by
construction:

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
  `MemoryType::Stack` ($\\le 12;\\text{KB}$, including `PlaceFunc:InwardFusion`
  moves whose shrunk inner-loop footprint fits `CPUStack`) or emits
  `.hoist_storage()` to hoist allocation outside the parallel task loop, paired
  with `.fold_storage()` for monotonic sliding windows, exact core-count
  factorized 2D chunk grids (`choose_balanced_tile_grid`) on deep CPU stencil
  chains, and `.align_storage()` to vector/cache-line multiples.
- **GPU Unified Dispatch & Portable Workgroup Legality**: GPU `compute_root()`
  kernels emit `.never_partition_all()`, bind `d^\*` and constant-extent inner
  loops inside `(tx, ty)` `GPUThread` loops (keeping uniform per-channel loops
  serial on spatially coarsened `cx * cy >= 2` stages unless `mux` or
  cross-channel reads benefit from unrolling), clamp per-stage and kernel-wide
  `FuseGPUThreadLoops` component-wise workgroup products
  (`sanitize_gpu_kernel_threadgroup_caps`, across 3D root stages, nested
  `ComputeAt` stages, `SelfWrapRoot` bridges, and `WrapEdge`/`SplitCone` `.in()`
  wrappers) to $\\le T\_{\\max}$ (`max_gpu_workgroup_threads`, $256$ on portable
  OpenCL/Vulkan/WebGPU and $1024$ on Metal/CUDA), and stage block-level
  producers in `MemoryType::GPUShared` without nested `gpu_blocks`. When a
  `GPUShared` tile fits cleanly in one warp-aligned wave (such as on a
  halo-shrunk phase-coarsened CTA without multi-octave resampling or boundary
  clamps), `TilingGPU` binds `gpu_threads(x, y)` directly without outer
  `GuardWithIf` tile loops while `Capacity` accounts for static `GuardWithIf` /
  `RoundUp` / `ShiftInwards` inner split factors and `Legalize` downgrades
  `GPULane` to `GPUThread` whenever any nested producer widens `__thread_id_x`
  past `warp_width`. `Pruner` diversity preserves distinct multi-kernel GPU
  strategies (`gpu_multi_kernel_deep_shared_reg`,
  `gpu_multi_kernel_deep_shared`, `gpu_multi_kernel_shared`,
  `gpu_multi_kernel_inline`, `gpu_multi_kernel`) alongside single-kernel
  archetypes, while `StageOperand` enumerates both outermost and innermost
  serial `RVar` slice anchors on GPU so multi-dimensional patch-reduction cones
  fit in `GPUShared`. `Footprint` evaluates 1-tap coordinate interleaves and
  2D→3D channel `mux` selections at unit recompute ratio
  (`eff_pts_ratio = 1.0`).
- **Tuple, Wrapper & Sequential Recurrence Handling**: Multi-output Tuple
  `Func`s share unified loop/storage schedules; sibling stages with matching
  domains fuse via `compute_with`; non-associative sequential `RDom`
  self-dependencies keep their `RVar` serial while vectorizing and tiling
  orthogonal pure axes (emitting 2D L1 transpose tiles when stride-1 axes
  cross). The lanes are a scan's only parallelism, so each two-cache-line strip
  is cut into at most 4 unrolled vector chains, widening each chain past the
  native width when the strip holds more than 4 native vectors (128-byte lines
  with 128-bit NEON).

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

1. **Fit**: After Phase 3 profiles $K$ screened candidates, extract $(x_i, y_i)$
   across all measured stages and solve for $\\hat{\\beta}$.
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
same-`Func` screening pairs, and activating the **4D Matérn-5/2 GP
($\\text{EI}$)** on the dominant bottleneck stage's numeric $(T_x, T_y,
U\_{\\text{inner}}, \\text{depth})$ candidates when sufficient local
observations exist.

Phase 3 screening feeds `SurrogateModel` directly even without `Target::Profile`
counters: `SurrogateModel::record_subgraph_wall_observation` pairs every timed
isolated subgraph batch, single-subgraph candidate, and uncached
`GroupEvaluator` fusion group with its analytical
`StageCostTerms::to_surrogate_features()` vector and primary sink
`NumericCoords4D` (`derive_roofline_prior_weights` guarantees
`Surrogate(x, beta_0) == Roofline(x)` at $N = 0$), so Phase 4 CEGAR Round 0
starts with 10–50+ hardware observations and activates `MaternGP4D` Expected
Improvement (`gp_predictions`) on hot stages immediately.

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
    L3["Layer 3: Static CSP &amp; Runtime Sandbox<br/>L1D/L2/GPUShared/TLB/Live-SSA caps +<br/>halide_profile_guided_worker / custom_malloc<br/>memory_limit &amp; timeout isolation"] --> L4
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
2. **Layer 2 — Structural Grammar Preconditions (`Legalize`)**:
   - Simulates exact pre- and post-fuse loop nests (`simulate_stage_loops`) to
     verify Lowest Common Ancestor (`LCA`) scope dominance (`store_at` strictly
     dominates `compute_at` with no unordered parallel loop in between),
     constant inner extents on `Vectorize`/`Unroll`, `GuardWithIf` on nested
     `ComputeAt`, update, and `RVar` splits (preventing `ShiftInwards` underflow
     on sub-vector tiles), outermost CPU `.parallel()` placement, and $\\le 3$
     `GPUBlock`/`GPUThread` dimensions without nested `gpu_blocks`.
3. **Layer 3 — Static Resource CSP + Runtime Sandbox Enforcement (`Pruner` &
   `CandidateRunner` / worker)**:
   - *Compile-time CSP*: Rejects candidates violating $C\_{L1}$ /
     $C\_{\\text{shared}}$, per-thread cluster $C\_{L2}$,
     `max_threads_per_threadgroup`, span-aware TLB page limits, or live-SSA
     vector register unroll bounds.
   - *Runtime enforcement*: Because static bounds rely on `ArgumentEstimates`
     (which data-dependent scatter/gather stages can exceed at runtime),
     `halide_profile_guided_worker` (Windows Job Object, Linux `rlimit`, macOS
     `phys_footprint` watchdog) and `custom_malloc` enforce hard runtime
     `memory_limit_bytes` caps and per-candidate timeouts, turning OOMs or
     driver faults into clean candidate rejections.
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
  `Placement`'s reverse-topological LCA walk so unscheduled producers can
  legally attach via `compute_at` / `store_at` to user-created loop `Var`s,
  while locked `ComputeAt` / `StoreAtComputeAt` allocations are charged against
  `Pruner`'s L1D/L2/GPUShared budgets.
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
(`version: 4`) for disk caching, worker IPC, and user-facing `schedule_in` /
`schedule_out` files. Each struct's `visit_fields` list in
`schedule/Schedule.cpp` drives the writer, the reader, and `structural_hash`
(estimate and explanation fields such as `est_*`, `tile_*`, and `reason` are
serialized but not hashed). Compact inline fields encode polymorphic and
per-loop behavior without parallel sidecar arrays: `SplitDirective` carries
`SymbolicSplitKind` (`Constant`, `WorkGatedParallel`, `WaveBalanced`),
`LoopBinding` carries per-loop `Partition` (`Auto`, `Never`, `Always` — enabling
`.partition(x, Partition::Always)` on clamped vectorized update stages where
`Function::define_update` defaults to `Partition::Never`),
`BoundExtentSpec::storage_only` selects `.bound_storage` vs. `.bound_extent` so
dynamic-extent tile buffers promote to `MemoryType::Stack` without
over-computing, `StagingSpec` carries optional first-class `wrapper_stages`
(`StageScheduleSpec` plans using `"$d"` / `"$rN"` wrapper variables) and
recursive `nested_stagings` (`.in().in()` chains), and
`FuncScheduleSpec::stage_specializations` is the single specialization
representation (`GuardAtom` conjunction + optional `StageScheduleSpec`
override). Missing fields keep their defaults. Version 2–4 files with legacy
`sme_streaming_var`, `gpu_max_registers`, `specializations`, or `param_guards`
fields still load seamlessly (upgrading automatically into `target_directives`
and `stage_specializations`), and version 1 files (`shared_stage_in` /
`clone_in`) are rejected with an error. Abridged example:

```json
{
  "format": "halide_pgas_schedule_tree",
  "version": 4,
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
      "stagings": [
        {
          "kind": "SplitCone",
          "consumer_funcs": ["out"],
          "anchor_func": "out",
          "compute_at_var": "pg_yi",
          "memory_type": "Auto",
          "vec_lanes": 8,
          "wrapper_stages": [],
          "nested_stagings": []
        }
      ],
      "stage_specializations": [
        {
          "stage_index": 0,
          "guards": [
            { "kind": "DimEq", "param_name": "", "dim_index": 2, "min_val": 0, "value": 4, "check_min_modulus": false }
          ],
          "stage_override": null
        }
      ],
      "target_directives": [
        { "kind": "StoreInTile", "var_name": "", "int_value": 0 }
      ],
      "tile_x": 64,
      "tile_y": 32,
      "tile_extents": [64, 32],
      "stages": [
        {
          "stage_index": 0,
          "splits": [
            { "old_var": "x", "outer_var": "pg_xo", "inner_var": "pg_xi", "factor": 8, "tail": "ShiftInwards", "is_rvar": false }
          ],
          "reorder_vars": ["pg_xi", "pg_xo", "y"],
          "bindings": [
            { "var": "pg_xi", "annotation": "Vectorize", "is_rvar": false }
          ],
          "target_directives": [
            { "kind": "SMEStreaming", "var_name": "y", "int_value": 512 }
          ]
        }
      ]
    }
  ]
}
```

______________________________________________________________________

## 5. Implementation Outline (`src/autoschedulers/profile_guided/`)

[`README.md`](../README.md) maps every directory and module.

### How `estimates/`, `proposals/`, `synthesis/`, `tactics/`, and `search/` Work Together

These directories enforce a clean **Estimate → Propose → Synthesize →
Constrain** and **mechanism vs. strategy vs. policy** boundary so adding a new
metric, proposal rule, hardware unit, resource check, or search algorithm stays
localized to one layer:

```mermaid
flowchart LR
    S["search/<br/>(Orchestration, Pruning &amp; Policy)<br/>Search, Pruner, Capacity, FusionGroups, Surrogate, Verifier"]
    E["schedule/RealizationTree + estimates/<br/>(Canonical Nest &amp; CostAlgebra)<br/>RealizationTree, ScheduleQuery, CostAlgebra, Estimates, Footprint, Roofline"]
    T["tactics/<br/>(4 Stratified Decision Trees &amp; Beam)<br/>{Topology,Residency,Mapping,Envelope}Tree, TacticRegistry, BeamSearch"]
    P["proposals/<br/>(DecisionCursor &amp; EditOp Scripts)<br/>Proposals, Builders, {Topology,Residency,Mapping,Envelope}Proposals"]
    Y["synthesis/<br/>(ExecutionHierarchy Mechanics &amp; Legalize)<br/>Rewrites, Tiling, Reduction, TensorTiler, StorageGPU, Legalize, Candidates"]
    RN["runner/<br/>(Compile &amp; Hardware Timing)"]

    S -- "1. Request moves<br/>(TacticContext + TacticTrigger)" --> T
    T -- "2. Stage 1: Estimate<br/>(ScheduleEstimate + StageCostTerms)" --> E
    T -- "3. Stage 2: Propose<br/>(DecisionCursor -> plain-data EditOp scripts)" --> P
    P -- "4. Stage 3: Synthesize<br/>(transactional lock-safe Rewrites)" --> Y
    Y -- "5. Stage 4: Constrain<br/>(5-pass Legalize, deduped ScheduleMoves)" --> S
    S -- "6. Phase 2: filter_and_rank_candidates()<br/>(pure Capacity + CostAlgebra/Roofline + diversity)" --> E
    S -- "7. Surrogate-rank, compile &amp; benchmark" --> RN
    RN -- "8. Group/subgraph wall times<br/>&amp; bottleneck telemetry" --> S
```

| Layer                                                   | Question Answered                                                            | Owns                                                                                                                                                                                                                                                                                                                                                                                                                           | Does **Not** Own                                                                                    |
| :------------------------------------------------------ | :--------------------------------------------------------------------------- | :----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | :-------------------------------------------------------------------------------------------------- |
| **`schedule/RealizationTree` + `estimates/`** *(Model)* | *How fast, occupied, efficient, and cache-resident is a candidate tree?*     | Canonical `RealizationTree` (`visit_realization_tree` overload-lambda visitor, sliding-ring `compute_footprints`, lazy `ScheduleQuery`, `resolve_canonical_group_sinks`, recursive `nested_stagings` tiers), single-source `CostAlgebra` (`StageCostTerms`), `ScheduleEstimate` (`Estimates`), `Footprint` façade, and `Roofline` lower bounds.                                                                                | Mutating schedules, hard search rejections, or compiling/timing.                                    |
| **`synthesis/`** *(Mechanics)*                          | *How do we construct and legalize a valid schedule transformation?*          | Unified `ScopeTilePlan` over `ExecutionHierarchy`, lock-aware atomic rewrites & $O(V)$ `FuncBitSet` anchor masks (`Rewrites`), canonical root seed builders (`Candidates`), loop/reduction/3D-contraction/multi-tile MMA/GPU-staging builders (`Tiling*`, `Reduction*`, `TensorTiler`, `StorageGPU`), and 5-pass dirty-subgraph `Legalize`.                                                                                    | Search budgets, hardware benchmarking, telemetry, or choosing *which* high-level strategy to apply. |
| **`proposals/`** *(Intent & Pipeline)*                  | *What concrete schedule proposals should be emitted and materialized?*       | Plain-data `Proposal` holding transactional `EditOp` variant scripts, $O(1)$-indexed `DecisionCursor` (zero `ScheduleTree` copies during `Propose`), reusable `Builders`, `run_tactic_pipeline` (`Estimate → Propose → Synthesize → Constrain`), and the 4 `ExecutionHierarchy`-driven proposal modules (`TopologyProposals`, `ResidencyProposals`, `MappingProposals`, `EnvelopeProposals`).                                  | Search orchestration, benchmarking, or direct IR lowering.                                          |
| **`tactics/`** *(Declarative Strategy)*                 | *Which strategy triggers apply, and how are applied/missed moves explained?* | The 4 stratified `TacticDef` decision trees (`TopologyTree`, `ResidencyTree`, `MappingTree`, `EnvelopeTree` across `DecisionStage::{Topology, Residency, Mapping, Envelope}`), `TacticRegistry::default_registry()`, top-down round-robin `BeamSearch`, and `explain_applied` / `diagnose_missed`.                                                                                                                             | Low-level synthesis mechanics, compiling, timing, or budget management.                             |
| **`search/`** *(Pruning & Closed-Loop Policy)*          | *Which candidates are feasible, measured, accepted, and iterated on?*        | Phase 2 analytical gate (`Pruner::filter_and_rank_candidates`, pure read-only `check_subgraph_capacities`, quantized `onchip_traffic_ns` + name-free schedule hash tie-breaking, isolated TLB repair), end-to-end phase orchestration (`screen_subgraph_groups` → `merge_tactical_groups` → `run_bottleneck_cegar` → `guard_and_confirm`), `IsoSearch`, `FusionGroups`, group-fed `SurrogateModel`, and `EquivalenceVerifier`. | Low-level loop splitting rules, hardware MMA layouts, or ad-hoc schedule mutations.                 |

**Concrete lifecycle of a schedule (and where `estimates/` and `search/Pruner`
run):**

1. **Seeding (`search/` → `synthesis/Candidates` → `tactics/BeamSearch`)**: In
   Phase 2, `search/Search` calls `enumerate_subgraph_candidates` for each
   subgraph. `synthesis/Candidates` builds canonical root seeds using
   `Tiling*`/`Reduction*`, then calls `tactics/BeamSearch` to expand top-down
   across `TopologyTree → ResidencyTree → MappingTree → EnvelopeTree`
   (`TacticTrigger::Seed | TacticTrigger::GroupMerge`, interleaved round-robin
   by `tactic_name`) through `proposals/run_tactic_pipeline`
   (`Estimate → Propose → Synthesize → Constrain`), legalizing every move via
   `synthesis/Legalize`.
2. **Analytical pruning (`search/Search` → `search/Pruner`)**: Still in Phase 2
   — *before* any Halide lowering or worker compilation — `search/Search` passes
   each subgraph's raw pool into `filter_and_rank_candidates()`. `search/Pruner`
   deduplicates by `structural_hash`, runs `estimates/Footprint` and pure
   `check_subgraph_capacities` (attempting isolated TLB strip/channel repair on
   `TlbThrashing` and falling back to soft-bounded ranking if all fail), scores
   survivors with `CostAlgebra` / `Roofline`, and retains at most
   `options.num_candidates` (default 24) archetype-diverse winners per subgraph.
   (Outside search, `schedule/Explainer` queries `estimates/Estimates` to emit
   human-readable hardware-check notes in `.schedule.h`.)
3. **Group screening & cross-cut merges (`search/` → `runner/`)**:
   `search/Search` screens the pruned subgraph top-$K$ in parallel workers,
   grafts winners together, runs `default_registry()` at
   `TacticTrigger::GroupMerge` to fuse across soft cuts, and feeds every
   measured isolated subgraph, single-subgraph, and uncached `GroupEvaluator`
   timing into `SurrogateModel::record_subgraph_wall_observation` using
   `StageCostTerms::to_surrogate_features()`.
4. **Bottleneck-directed CEGAR (`search/` → `tactics/` → `proposals/` →
   `synthesis/`)**: `search/Search` reads per-Func or per-group telemetry, ranks
   the hottest Funcs as bottlenecks, queries
   `TacticRegistry::default_registry()` with `TacticTrigger::Cegar`, legalizes
   and prunes proposed neighbors, scores them with the warm `SurrogateModel`
   (`RooflineMax` + `PairwiseRank` + per-stage `MaternGP4D` Expected
   Improvement), benchmarks the top batch, and accepts only measured
   improvements.

### Stratified Hierarchical Decision-Tree Architecture

Rather than maintaining dozens of flat `propose_*` passes with ad-hoc ordering
priorities or eager `ScheduleTree` clones, PGAS organizes tactical synthesis
along two orthogonal axes:

1. **Vertical Stratification (`DecisionStage`)**: Outer structural choices
   establish the loop scopes and buffers that inner choices refine across four
   ordered stages—`Topology (0) → Residency (1) → Mapping (2) → Envelope (3)`.
   `BeamSearch` expands Stages `0 → 1 → 2` top-down (ranking within-stage
   siblings by real analytical `estimated_delta_ns`, with no magic priority
   constants), while `Envelope` runs on CUDA register caps, CEGAR rounds, and
   Phase 4b polymorphic envelope confirmation.
2. **Horizontal Algebraic Decision Trees (`DecisionCursor` + `EditOp`)**: Within
   each stage, plain recursive-descent C++ functions walk a lightweight
   `DecisionCursor` once per scope (with precomputed $O(1)$ `FuncBitSet`
   anchor/host masks), emit plain-data `Proposal` records carrying transactional
   `std::vector<EditOp>` `std::variant` scripts (materialized once on a single
   cloned `ScheduleTree` via `synthesis/Rewrites`), and record skipped-branch
   `DecisionLog` reasons during `Explainer` / diagnostic dry runs.

```mermaid
flowchart TD
    Entry["MappingTree: decide_stage_mapping(node, stage)<br/>(Checked once: !is_extern, !locked, simulated bounds)"] --> Alg{"StageAlgebra"}
    Alg -->|"Pure (|RVars| = 0)"| Pure["1D Scanline Strip vs. 2D Cache/CTA Tile, TlbStripSplit,<br/>+ Decoupled fuse(c,x) vs. Coupled unroll(c)"]
    Alg -->|"Scan (Sequential RVar)"| Scan["Vectorize/Strip Orthogonal Pure Axis<br/>(+ TxT Transpose Stage when has_crossed_stride1)"]
    Alg -->|"Contraction (Pure LHS, Assoc RVar)"| Con["MatrixTile (WMMA / simdgroup_matrix / AMX + Epilogue),<br/>3D+ ChannelInnerRegTile, 2-Level Reg-Chunked Col RVar,<br/>CTA/SIMD Reg-Blocked (+ SME2), or Starved .rfactor()"]
    Alg -->|"Scatter (RVar/Data LHS)"| Sct["injective_rvar_mask != 0 -> Tile/SIMD/GPU-Tile + allow_race_conditions;<br/>Colliding Assoc/Comm -> SelfWrapRoot Privatize or Coalesced .atomic()"]
```

Operational cutoffs inside the four trees are derived directly from
`HardwareModel` physics rather than per-motif tuning constants:

- **Parallel-payoff inequality**: parallelizes work $W$ across $P$ workers iff
  $T\_{\\text{serial}}(W)(1 - 1/P) > \\tau\_{\\text{barrier}} + P \\cdot
  \\tau\_{\\text{task}}$, serializing tiny coarse pyramid octaves and gating
  `WorkGatedParallel` symbolic splits automatically.
- **Crossed-stride transpose tile $T$**: derived from cache-line / vector width
  and active tier capacity (`Stack` / `GPUShared`) whenever
  `has_crossed_stride1` holds (`in(y, x)`, `Planar ↔ HWC`).
- **Reuse-driven staging & horizon cuts**: `AccessRelation::reuse_ratio >= 2`
  stages 1D coordinate tables and small matrices within `l1_budget` (excluding
  boundary-clamp wrappers), while `Topology` cuts deep/butterfly chains at the
  $k$-hop `max_inlined_ast_ops` / `Stack` / `GPUShared` capacity horizon.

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

### Cross-Architecture Non-Regression Principles

Because PGAS targets heterogeneous CPUs (16-reg 256-bit AVX2, 32-reg 128-bit
NEON + SME2, 32-reg 512-bit AVX-512) and GPUs (CUDA, Metal, Vulkan, D3D12,
OpenCL, WebGPU) simultaneously, optimizations must avoid tuning one chip at the
expense of another:

1. **Derive Limits from Shared `HardwareModel` Physics**: Express register
   widening (`compute_cpu_narrow_simd_mult`), cross-thread staging reuse, and
   L2-vs.-DRAM placement invariants as physical equations over
   `HardwareProfile`/`MemoryHierarchy` rather than ad-hoc target thresholds.
2. **Keep `TuningConfig` Algorithm-Only; Put Chip Limits in `HardwareProfile`**:
   Never tune `configs/default_config.json` for a single machine. Hardware
   capabilities and limits (such as `GPUInfo::max_vector_lanes`,
   `GPUInfo::max_threadgroup_dim_z`, and probed bandwidth/launch rates) belong
   on `HardwareProfile` and checked-in `targets/*.json` profiles
   (`apple_m5_max*.json`, `amd_ryzen9_5950x.json`,
   `nvidia_rtx3070ti_cuda.json`).
3. **Adapt Search Budgets from Live Compile Rates**: Use online
   `observed_sec_per_func` measurements (`search/Search.cpp`) to abort doomed
   isolated batches and protect whole-pipeline grafts on slow-compile hosts
   (Windows LLVM / CUDA `ptxas`) without altering fast-compiling hosts.
4. **Additive-Only Variants + 5-Target Golden Gate**: Propose new schedule
   strategies as additive sibling candidates (e.g. warp-aligned alongside
   halo-shrunk GPU chain staging) rather than mutating an existing winning seed
   in place, and verify all 5 fixed-target golden suites (`arm64_osx_sme2`,
   `arm64_osx_metal`, `x86_64_linux_avx2`, `x86_64_linux_spr`, `cuda_sm80`) for
   zero unintended cross-target diffs before benchmarking.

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

1. **Contention-Free Interleaved Execution**: All benchmark binaries execute one
   at a time on quiesced hardware (never concurrently via parallel CTest jobs)
   using `RunGenMain` (`--benchmarks=all --estimate_all --parsable_output`) and
   each app's native `process`/`filter` harness. `scripts/eval_apps.py` builds
   every scheduler's binary for an app first, then launches them in balanced
   ABBA order (`--repeats`, default 4 launches each, one process per launch) so
   slow drift cancels; it reports the median time per scheduler and the median
   of per-round paired speedups with their min–max band. Separate launches of
   the same binary differ by up to ~20% on some CPU apps (`iir_blur`), so
   single-launch comparisons cannot resolve changes of that size.
2. **Baselines & Numerical Verification**: Every pipeline is compiled and timed
   across available configurations on identical inputs and `Target` flags:
   - **Handwritten Reference**: Expert manual schedule in
     `apps/<app>/<app>_generator.cpp`.
   - **Heuristic Baseline**: `Mullapudi2016` / `Li2018`.
   - **Learned Baseline**: `Adams2019` (CPU) and `Anderson2021` (GPU) with
     `baseline.weights`.
   - **External Framework Reference (`pytorch`)**: `scripts/bench_pytorch.py`
     times NHWC (`channels_last`) PyTorch equivalents (`resnet_50`,
     `conv_layer`, `depthwise_separable_conv`, `cuda_mat_mul`) in the same
     interleaved ABBA rounds (`cpu`, `mps`, `cuda`).
   - **PGAS (`Halide::ProfileGuided`)**: Evaluated in both cold-cache and
     warm-cache modes.
   - **End-to-End Numerical Verification (`--verify`, on by default)**:
     `scripts/eval_apps.py` runs each built Halide binary once on identical
     deterministic `mt19937_64` inputs (automatically falling back to bounded
     signed zero-mean `.npy` inputs when `[0, 1]` uniform random weights
     overflow `exp()` in deep networks like `resnet_50`), compares every `.npy`
     output buffer element-wise against the `manual` (or CPU `verify_ref`)
     reference, reports `Verify` in the scorecard, and fails on any mismatch or
     non-finite value.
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

| Criterion                                 | Mandatory Production Gate (Release Requirement)                                                                                                                                                        | Ideal / North-Star Target                                                                                                                                                                                                                                                                                                |
| :---------------------------------------- | :----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | :----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| **Pipeline Reliability**                  | **100% pass rate** across all eligible `apps/` generators on CPU & GPU: zero compiler assertions, invalid schedules, worker hangs, or unhandled OOMs.                                                  | **100% pass rate** across `apps/`, `hannk` ops, and randomized fuzz DAGs under arbitrary valid `ArgumentEstimates`.                                                                                                                                                                                                      |
| **Numerical Equivalence**                 | **100% verified**: bit-exact on integer/boolean pipelines; within reduction-scaled IEEE-754 tolerance + `NaN`/`Inf` parity on all FP pipelines.                                                        | **100% verified**, plus identical schedules across repeated runs when replayed from `cache_dir` / `schedule_in`.                                                                                                                                                                                                         |
| **Sandbox Containment**                   | **100% containment** of injected crash, timeout, and memory-limit violations inside `halide_profile_guided_worker` without aborting `GenGen`.                                                          | Zero orphaned worker processes or temp artifacts across Windows, macOS, and Linux.                                                                                                                                                                                                                                       |
| **Throughput vs. Handwritten `apps/`**    | $\\text{GeoMean}(S) \\ge \\mathbf{1.15\\times}$ over handwritten schedules; win/tie ($S_i \\ge 1.0\\times$) on $\\ge \\mathbf{85%}$ of apps; worst-case tail $\\min_i S_i \\ge \\mathbf{0.85\\times}$. | $\\text{GeoMean}(S) \\ge \\mathbf{2.00\\times}$ over handwritten schedules, and on every app a time no worse than $\\max(T\_{\\text{manual}}/2,; T\_{\\text{roofline}}/0.85)$ (`scripts/ceilings.py`): 2x where the bandwidth roofline allows it, 85% of the roofline where the handwritten schedule is already near it. |
| **Throughput vs. Learned Autoschedulers** | $\\text{GeoMean} \\ge \\mathbf{1.10\\times}$ over `Adams2019` (CPU) and `Anderson2021` (GPU) out-of-the-box weights, with zero training data.                                                          | $\\text{GeoMean} \\ge \\mathbf{1.25\\times}$ over `Adams2019` / `Anderson2021`, eliminating catastrophic outlier regressions on unseen motifs (`hist`, `iir_blur`, `bgu`).                                                                                                                                               |
| **Memory Footprint**                      | Peak heap + device memory $\\le \\mathbf{1.5\\times}$ handwritten schedule (and strictly $\\le$ `memory_limit` when specified); zero per-tile `halide_malloc`s inside parallel loops.                  | Peak memory $\\le \\mathbf{1.0\\times}$ handwritten schedule via `store_at` + `hoist_storage` + `fold_storage` and `MemoryType::Stack`.                                                                                                                                                                                  |
| **Tuning & Cache Latency**                | Cold-cache tuning adheres to `budget_sec` ($\\le 60;\\text{s}$ default, valid schedule guaranteed at `budget_sec=5`); warm-cache hit $< \\mathbf{5;\\text{ms}}$.                                       | Cold-cache convergence in $\\le \\mathbf{20;\\text{s}}$ for 10–30 stage pipelines and $\\le \\mathbf{60;\\text{s}}$ for 100+ stage DAGs (`resnet_50`); warm-cache hit $< \\mathbf{2;\\text{ms}}$.                                                                                                                        |

### 6.4 Results

Current results per platform are in [`PROGRESS.md`](PROGRESS.md) Section 1.1,
ResNet-50 scaling in Section 1.2, and the largest remaining gaps in Section 1.3.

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
- **Reproducible CI Builds**: Content-addressed caching + explicit
  `HardwareProfile` JSON yields $\<5;\\text{ms}$ incremental builds that replay
  the cached schedule. A cold search is measured, so it can pick a different
  winner on a noisy machine even with `strict_determinism=1`.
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

| Trade-off Dimension                       | Chosen Approach                                                                                                      | Alternative Rejected                                     | Rationale                                                                                                                                           |
| :---------------------------------------- | :------------------------------------------------------------------------------------------------------------------- | :------------------------------------------------------- | :-------------------------------------------------------------------------------------------------------------------------------------------------- |
| **Evaluation Fidelity vs. Build Speed**   | Multi-fidelity screening + SHA-256 disk cache with in-memory replay                                                  | Pure static cost model or exhaustive autotuning          | Cache amortizes tuning cost across incremental builds while preserving true hardware fidelity.                                                      |
| **Search Completeness vs. Combinatorics** | Structural AST hashing + two-tier `compute_root` cuts + standalone skew fallback                                     | Unconstrained random mutations or full Cartesian product | Subgraph factoring reduces $O(V^M)$ to $O(V)$ while preventing heavy subgraphs from starving small stages.                                          |
| **Process Safety vs. Portability**        | `halide_profile_guided_worker` (`CreateProcess` / `fork`+`execve` + `serialize_pipeline`) + `ProfilerScope` fallback | Forking the plugin process without `exec`                | The child `exec`s a fresh worker immediately, so it works on Windows, macOS (Metal/GCD), and Linux (CUDA/LLVM threads) without fork-safety crashes. |
| **Hardware & Surrogate Modeling**         | Explicit `HardwareProfile` JSON + Roofline-regularized online NNLS                                                   | Offline black-box neural weights                         | Physical bounds remain invariant across compiler updates and regularize small-sample online fits.                                                   |

______________________________________________________________________

## 8. Future Extensions

1. **Hardware PMU Counter Integration (`perf_event_open` / Apple `kpc` /
   CUPTI)**: Augment `Target::Profile` counters with hardware L1/L2 miss rates,
   TLB walks, branch mispredictions, and stalled-cycle counters.
2. **Multi-Regime Tournament Search (`Func::specialize()`)**: Beyond post-search
   `WorkGatedParallel` symbolic splits and single-compile
   `[Planar, InterleavedHWC, TinyROI_17x19]` envelope confirmation, run full
   proxy tracing and search tournaments across distinct input aspect-ratio or
   resolution regimes (e.g., 1080p preview vs. 48 MP capture) and emit
   `Param`-predicated schedule branches.
3. **Persistent Cross-Pipeline Surrogate Prior**: Optionally persist fitted NNLS
   weights $\\beta$ keyed by `(Halide_version, Target, HardwareProfile_hash)`
   inside `cache_dir` to warm-start Phase 2/3 ranking across pipelines.
4. **Dynamic Arena Coalescing Diagnostics**: Feed live buffer lifetime intervals
   from `TraceRealizations` and `hoist_storage` stats into post-scheduling
   memory-aliasing diagnostics for embedded targets.
