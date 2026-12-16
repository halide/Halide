# Proposal: Polymorphic Specialization & Vision/Imaging Tactics for PGAS

This document proposes general, config-driven architectural extensions and
scheduling tactics for `Halide::ProfileGuided` (**PGAS**) to match or outperform
expert hand-tuned Halide schedules across polymorphic ahead-of-time (AOT)
image-processing, computer-vision, signal-processing, and tensor pipelines.

- [1. Motivation & Scope](#1-motivation--scope)
- [2. Core Architectural & IR Extensions](#2-core-architectural--ir-extensions)
- [3. Proposed Scheduling Tactics](#3-proposed-scheduling-tactics)
- [4. Configuration & Hardware-Model Parameters](#4-configuration--hardware-model-parameters)
- [5. Implementation Roadmap & Validation](#5-implementation-roadmap--validation)

______________________________________________________________________

## 1. Motivation & Scope

PGAS's current `Estimate → Propose → Synthesize → Constrain` pipeline excels
when inputs, outputs, and strides match a single known `ArgumentEstimates`
operating point (for example, planar `CHW`/`NHWC` benchmarks evaluated at one
fixed resolution). Production AOT libraries, however, compile each generator
**once** to serve:

1. **Wide dynamic shape ranges**: tiny $32 \\times 32$ regions of interest
   (where thread-pool dispatch and barrier latency exceed total compute time by
   $3\\text{--}10\\times$) through $4\\text{K}+$/batch tensors (where
   wave-balanced parallelism and L1/L2 scratch caps dominate).
2. **Polymorphic memory layouts**: unconstrained `dim(0).stride()` inputs and
   outputs that may arrive at runtime as planar (`stride(0) == 1`), interleaved
   packed `HWC` (`dim(2).stride() == 1 && dim(0).stride() == C`), mixed
   planar-to-packed / packed-to-planar conversions, or arbitrary row/channel
   strides.
3. **Broader algorithmic motifs**: multi-output pipelines (`compute_with`),
   orthogonal column vs. row reductions, prefix-scan stream compaction,
   injective bounding-box/span scatters, iterative butterfly chains (FFT),
   multigrid/Laplacian pyramids with tiny coarse octaves, and separable 2D
   resampling/warping.

Closing these gaps requires five targeted extensions to PGAS's schedule IR,
legality oracle, and capacity model (Section 2), paired with six general,
algebra-driven tactics (Section 3).

______________________________________________________________________

## 2. Core Architectural & IR Extensions

### 2.1 Schedule-Divergent Runtime Specialization Trees (`schedule/Schedule.h`, `schedule/Guards.cpp`)

**Current limitation**: `Guards.cpp` (`synthesize_fast_path_guards`) only emits
a single conjunctive `f.specialize(conj_cond)` with an **empty** branch schedule
on pipeline outputs when `dag.subgraphs.size() <= 2` and `compute_with` is
unused. It relies solely on `SimplifySpecializations` constant-folding inside an
unchanged loop nest.

**Why that is insufficient**: Optimal loop order, vectorization axis, channel
unrolling, tail strategy, and parallelization change fundamentally across
runtime regimes:

- **Work-gated parallelism**: `.parallel(yo)` wins above a hardware-calibrated
  sample/byte threshold and loses badly below it. When serial, planar 3D loops
  should keep `c` outermost (`.reorder(x, yi, yo, c)`) so whole planes stream
  contiguously without strip-switching overhead.
- **Layout-dependent loop order & fusion**:
  - Planar (`stride(0) == 1`): `.reorder(x, yi, c, yo).vectorize(x, V)`.
  - Interleaved `HWC` (`dim(2).stride() == 1 && dim(0).stride() == C`, $C \\in
    {2, 3, 4}$): either `.reorder(c, x, yi, yo).fuse(c, x, cx).vectorize(cx, V)`
    (for channel-independent pointwise/row stages) or
    `.reorder(c, x, yi, yo).unroll(c).vectorize(x, V)` (for cross-channel stages
    to trigger hardware interleaving `ld2`/`ld3`/`ld4` and `st2`/`st3`/`st4`).
  - High-channel packed tensors ($C > 4$): vectorize `c` innermost
    (`.split(c, co, ci, V).vectorize(ci)`), whereas planar/mixed layouts
    vectorize `x` innermost.
- **Width-tiered tail strategies**: `TailStrategy::ShiftInwards` eliminates tail
  predicates and scalar cleanup loops when `extent(0) >= V`, but accesses out of
  bounds when `extent(0) < V`. Emitting `.specialize(extent >= V)` with
  `ShiftInwards` over a `GuardWithIf` fallback achieves peak SIMD throughput on
  normal widths while remaining safe down to 1-pixel widths.

**Proposed IR extension**:

```cpp
enum class GuardPredicateKind : uint8_t {
    WorkAtLeast = 0,         // product of extents * elem_bytes >= threshold
    DimAtLeast = 1,          // param.dim(d).extent() >= value
    DimModulus = 2,          // param.dim(d).min() % m == 0 && extent % m == 0
    PlanarLayout = 3,        // stride(0) == 1 [&& extent(c_dim) == C]
    InterleavedLayout = 4,   // stride(c_dim) == 1 && stride(0) == C && extent(c_dim) == C
    ZeroMinOrigin = 5,       // min(0) == 0 && ...
    ScalarParamRange = 6,    // scalar param == k or <= k
};

struct SpecializationBranchSpec {
    std::vector<GuardAtomSpec> conjunctive_guards;
    StageScheduleSpec stage_override;
    std::vector<SpecializationBranchSpec> nested_branches;
};
```

`FuncScheduleSpec` and `StageScheduleSpec` gain an optional list of
`SpecializationBranchSpec` nodes, lowered by `Schedule.cpp`, simulated by
`Simulation.cpp`, and emitted verbatim by `Emitter.cpp`. Producers computed
inside a specialized consumer (`compute_at(out, yi)`) can attach matching layout
specializations (for example, specializing a row-staged vertical blur buffer for
planar vs. `HWC` alongside `out`).

### 2.2 Symbolic Runtime Split Factors (`schedule/Schedule.h`, `schedule/Emitter.cpp`)

**Current limitation**: `SplitDirective::factor` is a compile-time `int`. When a
root stage uses `.compute_with(...)` or `.async()`, Halide disallows
`.specialize(...)` on the fused loop nest, preventing
`.specialize(need_parallel)` from gating thread-pool dispatch.

**Proposed extension**: Add an optional `SymbolicSplitKind` to `SplitDirective`:

- `WorkGatedStrip`: splits `yo` into `(yoo, yoi)` by
  `strips_per_task = select(work >= min_parallel_work, 1, total_strips)` and
  marks `yoo` `.parallel()`. When `work < min_parallel_work`, `yoo` has extent 1
  and Halide's runtime executes inline without waking worker threads, while
  remaining 100% compatible with `compute_with`.
- `WaveBalancedStrip`: splits `y` by
  `select(H >= large_h && H % target_tasks == 0, H / target_tasks, strip)`,
  eliminating partial tail waves on standard frame heights when `target_tasks`
  (`cpu_wave_tasks_per_thread * effective_threads`) divides `H`.

### 2.3 Branch-Scoped Producer Cloning (`StagingKind::SplitBranch`)

**Current limitation**: `StagingKind::SplitCone` (`f.clone_in(consumers)`) only
clones a producer across distinct consumer `Func`s in the static DAG. On GPUs
and CPUs with dynamic filter radii or wide image sizes, two mutually exclusive
`.specialize()` branches of the *same* output often require incompatible
producer placements (for example, `GPUShared` row caching when
`pixels >= min_shared_pixels` vs. direct `ComputeInline` on small images, or a
stack-resident tiny-image fast path vs. a tiled multi-stage pipeline).
Scheduling one `Func` at two GPU loop levels aborts lowering in
`FuseGPUThreadLoops` (`"Mismatched register allocations"`).

**Proposed extension**: Allow `StagingSpec` (`SplitBranch`) to clone a producer
chain into a branch-local helper `Func` referenced only by the specialized
branch definition, terminated cleanly when exhaustive via `specialize_fail`.

### 2.4 Per-Dimension `Partition` Policies & `bound_storage` (`schedule/Schedule.h`, `synthesis/Legalize.cpp`)

**Current limitation**:

1. PGAS only exposes `bool never_partition_all` at the `Func` level.
   - **Update-stage gather trap**: Halide does *not* auto-partition update
     stages (`Partition::Auto` defaults to `Never` on updates). When a sliding
     or box-filter update stage reads an inlined boundary clamp (`repeat_edge`
     or `constant_exterior`), failing to emit `.partition(x, Partition::Always)`
     leaves `clamp(x, 0, W - 1)` inside the inner vectorized loop and degrades
     contiguous SIMD loads into scalar/gather loads.
   - **2D partition code-bloat trap**: Conversely, leaving both `x` and `y`
     partitioned on deep multi-stage stencils/pyramids clones the loop body $3
     \\times 3 = 9\\times$ per stage, inflating compile time and I-cache
     footprint when only horizontal `x` partitioning matters for SIMD loads
     (`.never_partition(y)`).
2. PGAS models `bound_extent(dim, extent)` (which rounds up *computed* loop
   bounds) but not `.bound_storage(dim, cap)` (which caps only the *allocated*
   storage extent while keeping exact guarded loop trip counts) or
   `.align_bounds(...)`. Without `bound_storage`, tile buffers whose logical
   extent is `min(W, tile)` fail constant-size `MemoryType::Stack` promotion
   unless `bound_extent` over-computes past image boundaries.

**Proposed extension**:

- Add `std::vector<LoopPartitionSpec> partitions` (`{var, PartitionPolicy}`) to
  `StageScheduleSpec`, replacing ad-hoc `never_partition_all` where selective
  `Always` on vectorized update dims and `Never` on outer spatial dims are
  superior.
- Add `std::vector<BoundExtentSpec> bound_storages` to `FuncScheduleSpec`,
  synthesizing `.bound_storage(dim, cap)` whenever a `MemoryType::Stack` tile's
  loop bound is upper-bounded by `cap <= stack_alloc_max_bytes` but not
  statically constant.

### 2.5 Per-Thread Heap Decommit Cap & Multi-Regime Screening (`search/Capacity.cpp`, `runner/Runner.cpp`)

**Current limitation**:

1. `Capacity.cpp` caps `MemoryType::Stack` at `stack_alloc_max_bytes` (`12 KB`),
   but allows per-thread `MemoryType::Auto` / `Heap` `ComputeAt` strip buffers
   up to `l2_budget_per_thread` (hundreds of KB). Operating-system allocators
   (notably Windows Low-Fragmentation Heap above `16 KB` and macOS magazine
   thresholds) decommit or lock-serialize per-task heap blocks above `16–32 KB`,
   causing severe page-fault and VM-lock contention across threads.
2. `Runner` evaluates candidates only on dense planar buffers at the single
   estimate size, so layout-agnostic and small-ROI regressions are invisible.

**Proposed extension**:

- Add `PrunerConfig::per_thread_heap_soft_cap_bytes` in `Capacity.cpp`: when a
  parallel strip's `ComputeAt` scratch exceeds this cap, `TuneLoops` proposes
  splitting `x` into cache-bounded `scratch_tile_size` subtiles inside `yo` (or
  computing row stages at `yi` with `hoist_storage` at `yo`).
- Add an optional `SearchConfig::verify_polymorphic_layouts` screening pass in
  Phase 4 (`guard_and_confirm`) that times synthesized specialization trees on
  both planar and interleaved `HWC` strides when `dim(0).stride()` is
  unconstrained.

______________________________________________________________________

## 3. Proposed Scheduling Tactics

### 3.1 Multi-Output Root `compute_with` Fusion (`FuseSubgraph`, `synthesis/Legalize.cpp`)

- **Current gap**: `Legalize.cpp::is_eligible_for_compute_with` explicitly
  rejects pipeline outputs (`if (node.is_output ...) return false;`), forcing
  every multi-output pipeline (horizontal/vertical spatial gradients,
  magnitude/angle conversions, warp coordinate map pairs, multi-plane channel
  splits, mean/stddev pairs) to execute $N$ separate root passes and re-stream
  shared inputs from DRAM $N$ times.
- **Tactic**: Allow single-stage, non-extern, same-domain pipeline outputs that
  share upstream producers to co-tile with identical `(yo, yi, x)` (CPU) or
  `(bx, by, tx, ty)` (GPU) loop nests and fuse via
  `out_k.compute_with(out_0, yi_or_tx)` (emitting shared layout specializations
  across all fused outputs when unconstrained).

### 3.2 Polymorphic Layout, `(c, x)` Vector Fusion & `T × T` Tile Transposes (`ReorderStorage`, `TuneLoops`, `StageOperand`)

- **Channel-independent `HWC` `(c, x)` fusion**: When static `AccessRelation`
  analysis proves that pure stage `f(x, y, c)` has no cross-channel dependencies
  (`c` indexes every 3D buffer in lockstep) and `HWC` layout is active
  (`stride(2) == 1 && stride(0) == C`), propose
  `.reorder(c, x, yi, yo).fuse(c, x, cx).vectorize(cx, wide_vec)`. This turns
  3-channel and 4-channel interleaved loops into flat unit-stride SIMD loads and
  stores with zero de-interleave shuffles.
- **Cross-channel innermost `c` unrolling**: When `f(x, y, c)` shares per-pixel
  multi-channel expressions (color-space conversions, demosaicing, alpha
  compositing, bilateral weights), propose `.reorder(c, x, yi, yo).unroll(c)` on
  **both** `HWC` (enabling hardware `ld3`/`st3` instructions) and planar layouts
  (evaluating shared per-pixel arithmetic once in registers instead of $C$ times
  across planes).
- **Tiled `Stack` / `GPUShared` layout & spatial transposes**: When input and
  output stride axes are transposed (`Packed ↔ Planar`, or
  `out(x, y) = in(y, x)`), direct vectorization causes cache-line gather or
  scatter thrashing, especially for 8-bit and 16-bit elements. Propose staging a
  square `T × T` (`16 × 16` or `32 × 32`) tile in `MemoryType::Stack` (CPU, with
  `reorder_storage` + `bound_storage(T)`) or `MemoryType::GPUShared` (GPU, with
  coprime bank-conflict padding) so **both** global loads and global stores
  execute as unit-stride vectors.

### 3.3 Two-Level Register-Chunked Column Reductions & Unified-GPU Split `rfactor` (`TileReduction`, `ParallelizeReduction`)

- **Two-level register-chunked orthogonal reductions**: For reductions along a
  non-stride-1 axis (for example, reducing rows `ry` across columns `x`,
  `out(x, c) = sum(in(x, ry, c))`), splitting `x` only once either spills wide
  strip accumulators to L1/stack or starves thread parallelism. Propose a
  two-level split of `x` into `outer_chunk` (fused with `c` and parallelized,
  keeping unit-extent output dims *outside* the parallel loop) and
  `inner_chunk = V * U` (`reduced.compute_at(out, xo_inner)`), ordering `ry`
  outer to `x` inside `xo_inner`. Every `xo_inner` slice holds a compile-time
  constant `U`-vector accumulator array 100% in SIMD registers while streaming
  each input row contiguously.
- **Layout-specialized row `rfactor`**: For reductions along stride-1 `rx` over
  interleaved `HWC` inputs, keep `c` unrolled *inside* `lane_partial.update()`
  with `.reorder_storage(lane, c)` so a single streaming `ld3`/`ld4` pass
  reduces all channels simultaneously, and cap `lane` vector width when 8-bit
  inputs widen into 32-bit accumulators so $C \\times V$ lanes do not spill SIMD
  registers.
- **Unified-memory GPU split `rfactor`**: On unified-memory GPUs
  (`hw.gpu.unified_memory == true`), launching a second GPU kernel just to
  combine 16–32 warp partials per row costs more in dispatch latency than the
  reduction itself. Propose computing the `rfactor` lane-partial `Func.in()` as
  a single GPU kernel and leaving the tiny final `warp`-element combine on the
  CPU (`compute_root()`), while retaining the two-kernel / `GPUShared` reduction
  on discrete GPUs.

### 3.4 Injective / Row-Disjoint Scatter, Stream Compaction & Span RVar Tiling (`analysis/Algebra.cpp`, `ParallelizeReduction`, `StageOperand`)

- **Current gap**: `Algebra.cpp` classifies any update stage whose LHS args
  depend on `RVar`s or data loads as an unstructured `ScatterTrait`, restricting
  PGAS to `atomic()`, privatized `rfactor` histograms, or serial execution.
- **Algebraic refinement & tactic**: Partition `ScatterTrait` into colliding vs.
  **provably disjoint** scatters:
  1. **Row-disjoint stream compaction** (prefix-sum offset tables + per-row
     local scan writing `out(row_offset(ry) + local_idx, c)`): rows write
     strictly disjoint index intervals. Propose SIMD `rfactor` on the row-count
     pass, strip-hoisted `store_at(out, ryo).compute_at(out, ryi)` on the local
     row scan, and lock-free `.allow_race_conditions().parallel(ryo)` (CPU) or
     1D `gpu_tile` (GPU) on the compaction update.
  2. **Bounding-box & row-span updates** (`out(x0 + rx, y0 + ry, c) = ...` over
     injective spatial `RVar`s `(rx, ry)` and ordered primitive `RVar` `piece`):
     each `(rx, ry)` pixel is owned by a single thread/lane while `piece` stays
     serial to preserve compositing order. Propose `.allow_race_conditions()`
     with vectorized `rxi` + strip-parallel `ryo` (CPU) or 2D `gpu_tile(rx, ry)`
     (GPU), and stage RVar-invariant span/geometry bounds helpers in
     `MemoryType::Stack` at `ryo` or `piece`.

### 3.5 Coarse-Octave Pyramid Serialization & Pairwise Iterative Chain Fusion (`SchedulePyramid`, `FuseSubgraph`)

- **Coarse-octave serialization cutoff**: In multi-scale Gaussian/Laplacian and
  multigrid pyramids (`8–12` levels), parallelizing and loop-partitioning coarse
  octaves ($64 \\times 64$ down to $2 \\times 2$) causes back-to-back
  thread-pool barrier stalls and severe compile-time blowup. Extend
  `SchedulePyramid` so octaves whose estimated work falls below
  `min_parallel_work_ops` automatically drop `.parallel()`, remain single-thread
  L1-resident, and set `never_partition_all = true`.
- **Pairwise ("radix-4") fusion on iterative butterfly chains**: In $\\log_2 N$
  iterative stage chains (such as Stockham FFT passes or multi-pass morphology),
  inlining all stages explodes register live ranges as $2^k$, while
  `compute_root` on every stage doubles DRAM traffic and kernel launches. Extend
  `FuseSubgraph:CascadedChain` on GPU to materialize every *k*-th stage (default
  $k = 2$, fusing pairs of radix-2 passes into radix-4 kernels at bounded
  register pressure), and on CPU to compute all `0..k-2` passes inside the final
  pass's parallel strip in `MemoryType::Stack` via `bound_storage`.

### 3.6 Separable 1D Axis-Table Hoisting & Heterogeneous Precompute Placement (`StageOperand`, `PlaceFunc`)

- **1D axis-invariant table hoisting**: Geometric warps and arbitrary-ratio
  resamplers often evaluate expensive per-axis coordinate/weight math
  (`coord_x(x)`, `coord_y(y)`, `kernel_x(x, k)`) involving `Float(64)`, `sin`/
  `cos`, or `exp` inside a 2D `(x, y)` loop. When `Dataflow` detects 1D pure
  producers feeding a 2D/3D consumer:
  - On GPU: propose staging `coord_x` (`tx` threads) and `coord_y` (`ty`
    threads) into `MemoryType::GPUShared` at the consumer's `GPUBlock` loop
    (cutting $2 \\cdot t_x \\cdot t_y$ evaluations per block to $t_x + t_y$),
    and staging tiny constant parameter tables (such as $3 \\times 3$ transform
    matrices) into `GPUShared` once per block.
  - On CPU: propose `compute_root()` with SIMD vectorization (and tap-contiguous
    `reorder_storage(k, x)` when consumed by horizontal dot products), or
    `MemoryType::Stack` + `unroll` for tiny $\\le 16$-element parameter tables.
- **Heterogeneous host precompute for unsupported GPU types**: When a pipeline
  contains small precomputation or scalar normalization stages using `Float(64)`
  or `Int(64)` arithmetic on GPU targets lacking native 64-bit device support
  (`Metal`, `D3D12Compute`, `WebGPU`, baseline `Vulkan`), keep those small root
  tables scheduled on the host CPU (`compute_root()` without GPU bindings) while
  offloading the main 8/16/32-bit stages to the GPU.

______________________________________________________________________

## 4. Configuration & Hardware-Model Parameters

All thresholds and limits belong in `TuningConfig` (`Config.h` /
`configs/default_config.json`) and `HardwareProfile` (`hardware/Profile.h`),
with zero hardcoded magic constants in `proposals/` or `synthesis/`:

| Struct            | Parameter                              | Default | Purpose                                                                                       |
| :---------------- | :------------------------------------- | ------: | :-------------------------------------------------------------------------------------------- |
| `GrammarConfig`   | `enable_layout_specializations`        |  `true` | Emit planar / interleaved `HWC` / high-channel `.specialize()` branches when strides are open |
| `GrammarConfig`   | `enable_work_gated_parallel`           |  `true` | Gate `.parallel()` (or `WorkGatedStrip`) on runtime work / byte thresholds                    |
| `GrammarConfig`   | `enable_width_shift_inwards_guard`     |  `true` | Emit `.specialize(W >= vec)` `ShiftInwards` fast path over `GuardWithIf` fallback             |
| `GrammarConfig`   | `min_parallel_bytes`                   | `65536` | Minimum runtime bytes moved before parallelizing bandwidth-bound copies / conversions         |
| `GrammarConfig`   | `min_parallel_extent`                  |    `64` | Minimum outer spatial extent required before dispatching thread-pool tasks                    |
| `GrammarConfig`   | `max_interleaved_unroll_channels`      |     `4` | Maximum `HWC` channel count for full channel unrolling (`2..4`) before switching to `c`-SIMD  |
| `GrammarConfig`   | `transpose_tile_dim`                   |    `32` | Square `T × T` `Stack` / `GPUShared` tile extent for layout and spatial transposes            |
| `PrunerConfig`    | `per_thread_heap_soft_cap_bytes`       | `16384` | Per-worker heap scratch soft cap (OS page-decommit / LFH threshold) triggering `x` subtiling  |
| `TacticsConfig`   | `iterative_chain_gpu_fusion_stride`    |     `2` | Stage interval ($k = 2$ radix-4) for pairwise GPU fusion on deep butterfly/iterative chains   |
| `TacticsConfig`   | `max_output_compute_with_peers`        |     `4` | Maximum sibling root outputs fused into a single pass via `compute_with`                      |
| `HardwareProfile` | `gpu.supports_fp64` / `supports_int64` |  probed | Guides host-CPU retention of tiny 64-bit precompute tables on 32-bit-only GPU backends        |

______________________________________________________________________

## 5. Implementation Roadmap & Validation

### Wave 1 — Low-Risk High-Leverage Tactics (Existing IR)

1. **Multi-output root `compute_with`** (`Legalize.cpp`, `FusionProposals.cpp`):
   lift `!node.is_output` for compatible single-stage sibling outputs.
2. **Two-level register-chunked column reductions & unified-GPU split
   `rfactor`** (`ReductionProposals.cpp`, `TensorTiler.cpp`).
3. **Coarse-octave pyramid serialization & pairwise iterative chain fusion**
   (`PyramidProposals.cpp`, `FusionProposals.cpp`).
4. **1D axis-invariant `GPUShared` / `Stack` table hoisting & per-thread heap
   scratch subtiling** (`StagingProposals.cpp`, `LoopProposals.cpp`,
   `Capacity.cpp`).

### Wave 2 — Schedule IR Additions (`Partition`, `bound_storage`, Disjoint Scatters)

1. Add per-var `PartitionPolicy` (`Always` on clamped SIMD update dims, `Never`
   on outer stencil `y` dims) and `BoundStorageSpec` (`Schedule.h`,
   `Emitter.cpp`, `Simulation.cpp`, `Legalize.cpp`), plus round-trip
   `.schedule.h` coverage in `test_schedule_roundtrip`.
2. Refine `ScatterTrait` in `analysis/Algebra.cpp` to detect injective
   bounding-box and row-disjoint compaction updates, enabling lock-free
   `.allow_race_conditions()` RVar tiling in `ParallelizeReduction`.

### Wave 3 — Polymorphic Specialization Trees & Multi-Regime Screening

1. Add `SpecializationBranchSpec`, `SymbolicSplitKind`, and `SplitBranch`
   cloning to `ScheduleTree`, `Emitter.cpp`, and `Guards.cpp`.
2. Synthesize work-gated parallel, width-tiered `ShiftInwards`, and planar vs.
   `HWC` (`fuse(c, x)` / `unroll(c)`) branches automatically whenever input or
   output `dim(0).stride()` / extents are unconstrained.
3. Extend `eval_apps.py --verify` and `profile_guided_test_units` to test every
   compiled polymorphic schedule across small ROIs ($17 \\times 19$), odd tail
   sizes, planar buffers, and interleaved `HWC` buffers.
