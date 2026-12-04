# Comprehensive Halide Scheduling Guide

Halide separates **what** a pipeline computes (the **algorithm**) from **how,
when, and where** those values are computed and stored (the **schedule**). For a
given algorithm and input, changing the schedule preserves the mathematical
result (up to floating-point reassociation and overflow behavior), while moving
three primary performance levers:

1. **Execution order** (locality, parallelism, SIMD vectorization, GPU
   block/thread mapping).
2. **Redundant recomputation** (caching shared intermediates vs. trading cheap
   recompute for bandwidth).
3. **Temporary storage** (working-set footprint, cache residency, stack vs. heap
   vs. shared memory).

This guide combines Halide's foundational scheduling model with practical CPU,
GPU, compile-time, and algorithm–schedule co-design recipes and pitfalls
observed across production imaging, filtering, geometry, reduction, and
rasterization pipelines.

______________________________________________________________________

## Table of Contents

1. [Foundations: Bounds, Placement, and Storage](#1-foundations-bounds-placement-and-storage)
2. [The Measurement, Profiling, and Inspection Loop](#2-the-measurement-profiling-and-inspection-loop)
3. [Scheduling for CPUs](#3-scheduling-for-cpus)
4. [Scheduling for GPUs and Portable Backends](#4-scheduling-for-gpus-and-portable-backends)
5. [Recipes and Algorithm–Schedule Co-Design](#5-recipes-and-algorithmschedule-co-design)
6. [Pitfalls and Anti-Patterns](#6-pitfalls-and-anti-patterns)
7. [Pre-Flight Checklist and Directive Reference](#7-pre-flight-checklist-and-directive-reference)

______________________________________________________________________

## 1. Foundations: Bounds, Placement, and Storage

### 1.1 Demand-Driven Bounds Inference

Halide infers all loop extents and intermediate buffer allocations top-down from
the region requested at the final output `Func`. When an expression reads
`input(x - 1) + input(x + 1)` for output `[0, W - 1]`, bounds inference
automatically widens `input`'s required region to `[-1, W]`.

- **Use `BoundaryConditions` at pipeline inputs** (`repeat_edge`,
  `mirror_interior`, `constant_exterior`) whenever stencils read out-of-bounds
  offsets, instead of leaving callers to allocate padded buffers or writing
  ad-hoc clamps that obscure bounds from Halide.
- **Avoid opaque index helpers** or hidden abstractions that prevent Halide's
  interval analyzer from simplifying coordinate bounds; symbolic or
  data-dependent index expressions can force Halide to allocate or evaluate a
  wider region than intended.
- **Set explicit bounds when composing pipelines** (`output.set_bounds(...)` /
  `bound(c, 0, channels)`) so downstream stages know fixed extents (such as
  channel counts) at compile time.

### 1.2 The Three Compute Placements

Every `Func` in a pipeline lands in one of three states:

1. **Inlined (default for pure `Func`s):** No memory allocation and no separate
   loop nest; the expression substitutes directly into each consumer. Ideal for
   cheap elementwise arithmetic, type casts, coordinate transforms, and final
   combines.
2. **`f.compute_at(consumer, var)`:** Computes only the slice of `f` needed for
   each iteration of `consumer`'s loop `var`, keeping intermediates in cache or
   registers inside the consumer's parallel region. Ideal for producers reused
   within a stencil window or per-row/per-tile pass.
3. **`f.compute_root()`:** Materializes all of `f` once before its consumers
   run. Ideal for multi-consumer stages with divergent footprints, small lookup
   tables (0-D/1-D), or periodic checkpoints breaking long stencil chains.

**Rule of thumb:** Schedule as few `Func`s as possible. If a `Func` has a single
consumer and no spatial reuse across consumer iterations, leave it inlined. Do
not double-cache: if `A` is cached for `3x3` reuse in
`B(x, y) = sum(A(x + r.x, y + r.y))` and `C` reads `B(x, y)` pointwise, `A`
deserves `compute_at`, while `B` should normally inline into `C`.

### 1.3 Separating Storage from Compute

Compute level and allocation level are independent:

- **`f.store_at(consumer, var)` / `f.store_root()`:** Allocates `f`'s buffer at
  an outer loop `var` while `f.compute_at(consumer, inner)` computes one slice
  per iteration of `inner`. This enables **sliding windows**, where previously
  computed rows stay in the buffer and only newly entering rows are evaluated.
  Combine with **`f.fold_storage(dim, K)`** to fold the allocation into a
  `K`-slot circular buffer (power-of-2 sizes turn index modulo into bitmasks).
  Note that `store_at(g, v).compute_at(g, v)` at the *same* loop does nothing;
  `store_at` must be strictly coarser than `compute_at`.
- **`f.hoist_storage(consumer, var)`:** Moves allocation outward to skip
  repeated `malloc`/`free` inside an inner loop without enabling sliding-window
  reuse. **Never hoist storage outside a `parallel` loop**—doing so shares one
  buffer across concurrent threads and causes a data race.
- **`f.store_in(MemoryType::Stack)` / `MemoryType::GPUShared`:** Targets stack
  scratch or GPU shared/threadgroup memory for small fixed-size buffers.

### 1.4 Loop Reshaping and Execution Types

- **`split(old, outer, inner, factor, tail)`**,
  **`tile(x, y, xo, yo, xi, yi, tx, ty, tail)`**,
  **`fuse(inner, outer, fused)`** (must be adjacent), and
  **`reorder(v_inner, ..., v_outer)`**. Remember: **`reorder` is
  innermost-first**; the *last* argument is the outermost loop.
- **`parallel(v)`**, **`vectorize(v, width)`**, **`unroll(v, width)`**, and
  **`serial(v)`** set execution semantics. Note that the factor forms
  `vectorize(v, n)` and `unroll(v, n)` split `v` and type the *inner* half,
  whereas `parallel(v, n)` splits `v` and types the *outer* half (grouping `n`
  iterations per task).
- **Pure vs. update stages:** Directives on `f` schedule only the pure
  definition `s0`. Every update stage (`RDom` accumulation, scatter, or
  multi-pass stage) must be scheduled explicitly via `f.update(i)...` (or
  intentionally acknowledged with `f.update(i).unscheduled()`).

______________________________________________________________________

## 2. The Measurement, Profiling, and Inspection Loop

Never guess at schedules. Follow a strict empirical loop:

> **Baseline (Release, clean) $\\rightarrow$ Profile $\\rightarrow$ Diagnose
> hottest bottleneck $\\rightarrow$ Form hypothesis & edit $\\rightarrow$ Verify
> correctness & zero warnings $\\rightarrow$ Measure clean $\\rightarrow$ Accept
> or reject**

### 2.1 Measurement Discipline

1. **Always measure Release builds with profiling disabled.** Debug builds
   disable optimizations and distort inlining/vectorization costs; `-profile`
   builds inject instrumentation overhead into every stage.
2. **Initialize the thread pool before timing.** If a benchmark driver calls a
   kernel once before setting `halide_set_num_threads(1)` (or
   `HL_NUM_THREADS=1`), the runtime pool may already be initialized at full core
   count, making "1-thread" measurements run multithreaded.
3. **Run serially on an idle machine.** Running multiple timed binaries in
   parallel (such as parallel test runners) or running alongside background
   compilations invalidates timings.
4. **Warm up and compare 1-thread vs. N-thread scaling.** If `1T -> NT` scaling
   is sublinear on compute-heavy work, check for thread starvation,
   non-outermost parallel loops, or memory-bandwidth saturation.
5. **Compute the speed-of-light roofline.** For memory-bound kernels, compare
   against a parallel same-layout `memcpy` moving the same input + output byte
   count: $$\\text{Achieved Bandwidth} = \\frac{\\text{Bytes Read} +
   \\text{Bytes Written}}{t\_{\\text{median}}}$$ Once a memory-bound kernel
   reaches the copy bandwidth roofline, further micro-optimizing arithmetic
   yields little gain; only **fusion** (eliminating DRAM round-trips) or
   reducing touched bytes helps.
6. **Guard against microbenchmark drift.** Alternate before/after runs, preserve
   raw sample distributions with confidence intervals, and verify that
   small-image (`16x16`–`64x64`) edge cases do not regress when optimizing `4K`
   throughput.

### 2.2 Reading the Halide Profiler

Enable profiling by adding `Target::Profile` (e.g., `HL_TARGET=host-profile`),
and optionally export structured JSON via
`HL_PROFILER_JSON_OUTPUT=profile.json`. Triage the per-`Func` report in strict
priority order:

| Priority | Profiler Signal                                               | Likely Cause                                                                                         | Fix                                                                                                         |
| -------: | ------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------- |
|        1 | Pipeline `parallel loops > 1`                                 | Unfused `compute_root` stages or `parallel()` not on the outermost loop                              | Move producers `compute_at` inside output's parallel loop, or `reorder` / `fuse` so `parallel` is outermost |
|        2 | `recompute ratio >> 1.0` (e.g., `> 2x`)                       | Producer `compute_at` placed inside an axis that grows its footprint, or inside an `RDom`            | Hoist `compute_at` to a coarser loop (`yo` instead of `yi` or `x`), or use `store_at` + `compute_at`        |
|        3 | High `peak heap` (`>>` L3 cache)                              | Over-eager `compute_root` on full-resolution intermediate                                            | Inline cheap stages, `compute_at` per strip, or `clone_in` + sliding window                                 |
|        4 | High `free` time with `active threads = 1`                    | Single-threaded teardown of large `compute_root` heap buffer                                         | Same as #3; keep per-task scratch under stack/L1/L2 limits                                                  |
|        5 | Hot `Func` with low `active threads`                          | `parallel tasks < cores`, or `parallel` inner to a serial loop                                       | Reduce strip/tile height, fuse `(c, yo)` when independent, or check loop nesting                            |
|        6 | *"more vector gathers than dense vector loads"* (or scatters) | Runtime/symbolic stride, inlined boundary clamp inside gather, or vectorizing a non-unit-stride axis | Pin constant strides via `specialize()`, precompute `BoundaryConditions` per strip, or `reorder_storage`    |
|        7 | *"performs no vector loads or stores"*                        | `compute_at` inside vectorized loop (scalarizing reduction) or unvectorized update stage             | Move `compute_at` outside vectorized loop or vectorize the reduction/`Func` itself                          |

### 2.3 Inspecting Loop Nests, `.stmt` IR, and Assembly

When the profile looks clean (1 parallel region, `recompute ≈ 1.0`, full thread
utilization) yet throughput lags expectations:

- **`func.print_loop_nest()`**: Confirms exact loop hierarchy, placement of
  `store` / `produce` / `consume`, elided extent-1 loops, and loop execution
  types (`parallel`, `vectorized`, `unrolled`, `gpu_block`, `gpu_thread`).
- **Lowered `.stmt` file**: Inspect vector shapes directly:
  - Desired: `buf[ramp(base, 1, N)] = ...` (unit-stride vector load/store at
    `N = natural_vector_size<T>()`).
  - Red flags: `ramp(base, stride != 1, N)` (strided gather/scatter),
    `buf[index_vec]` (data-dependent gather/scatter), `halide_do_par_for`
    appearing multiple times or inside loops, or `min(..., w - 1)` inside inner
    store indices preventing `memset`/SIMD lowering.
- **Disassembly (`objdump -d` / `otool -tV` / `dumpbin`)**: Verify LLVM actually
  emitted the target hardware instructions (e.g., widening integer
  `uqadd`/`sqadd`/`vabd`, de-interleaving `vld3`/`vst3`, AVX2 `vmovups` vs.
  `vpgatherdd`, or register spills on 16-register x86-64).
- **Compiler diagnostics (`HL_DEBUG_CODEGEN=1`)**: Identifies slow lowering
  passes (`skip_stages`, `partition_loops`, `bounds_inference`) when generator
  compile times spike.
- **Native GPU profilers**: The Halide host profiler does **not** measure GPU
  kernel occupancy, shared-memory bank conflicts, register spills, memory
  coalescing, or barrier stalls. Always use native GPU profilers (Nsight
  Compute/Systems, Xcode Metal System Trace, PIX, or OpenCL/Vulkan vendor tools)
  for device bottlenecks.

______________________________________________________________________

## 3. Scheduling for CPUs

### 3.1 The Canonical Fast CPU Shape

Most fast CPU pipelines converge on one fused parallel region with SIMD
vectorization along the contiguous stride-1 dimension:

```cpp
const int vec = natural_vector_size<float>();
Var x("x"), y("y"), c("c"), yo("yo"), yi("yi");

output.split(y, yo, yi, 16, TailStrategy::GuardWithIf)
      .reorder(c, x, yi, yo)       // c inside parallel loop; x stride-1 vectorized
      .bound(c, 0, channels)       // known constant extent enables unroll
      .unroll(c)
      .vectorize(x, vec, TailStrategy::GuardWithIf)
      .parallel(yo);

// Intermediates compute inside the parallel region:
stage_a.compute_at(output, yo).vectorize(x, vec, TailStrategy::GuardWithIf);
```

Key properties:

- **One outer parallel loop (`yo`)**, giving `parallel loops: 1`.
- **Vectorized stride-1 axis (`x`)** sized from `natural_vector_size<T>()`.
- **Small fixed axes (`c`)** bounded and unrolled inside the parallel loop
  rather than left outside (which would relaunch the thread pool once per
  channel) or vectorized across 2–4 lanes (which performs poorly on SIMD
  hardware).

### 3.2 Task Granularity and Parallel Gating

Thread-pool dispatch is not free (typically tens of microseconds across 16–64
cores, and lock contention—such as Windows `SRWLOCK` contention in
`halide_default_do_par_for`—can add 35–55 µs when dispatching 64+ tiny tasks):

- **Gate parallelism on small inputs:** Unconditionally running `.parallel(y)`
  on small images (`<= 64x64`) or short matrices (`<= 32` rows) can make
  execution 10–40x slower than single-threaded SIMD. Specialize on output extent
  or total work:
  ```cpp
  Expr need_parallel = output_buf.dim(1).extent() > min_parallel_rows &&
                       (output_buf.dim(0).extent() * output_buf.dim(1).extent()) > min_parallel_pixels;
  output.specialize(need_parallel).parallel(yo);
  ```
- **Target 1x–4x tasks per core for evenly balanced work.** Adjust strip height
  by workload cost and element byte width:
  - Bandwidth-bound `uint8` kernels running in L3 cache benefit from coarser
    strips (e.g., 64–128 rows) to avoid dispatch overhead, while wider `float32`
    / multi-channel DRAM-streaming or compute-heavy stencils prefer finer strips
    (e.g., 16–32 rows) so each strip stays within L1/L2 cache.
- **Solve task starvation on downsampled or narrow outputs:** Downsampling
  (e.g., 2x pyramid decimation) halves output height, leaving high-core-count
  CPUs underutilized if only `yo` is parallelized. When channels are independent
  and storage is planar (never packed!), fuse `(c, yo)` into one parallel loop:
  ```cpp
  output.split(y, yo, yi, strip)
        .reorder(x, yi, c, yo)
        .fuse(c, yo, task)
        .parallel(task);
  ```
  Each task processes a full-width strip of a single plane inside L1 cache with
  zero cross-channel contention.

### 3.3 Layout Specialization and the Runtime-Stride Gather Trap

Relaxing the innermost stride (`input.dim(0).set_stride(Expr())`) allows one
compiled kernel to accept both planar (`CHW`) and interleaved/packed (`HWC`)
layouts. **The trap:** because the stride is now symbolic at compile time,
Halide cannot prove contiguity and lowers `vectorize(x)` to **vector gathers and
scatters** instead of dense vector loads and stores—often cutting memory-bound
throughput in half. Calling `.unroll(c)` alone does *not* fix this.

**The fix:** Specialize on compile-time-constant strides for every hot layout,
pinning **all** relevant strides, extents, and channel minima:

```cpp
auto ob = output.output_buffer();
in.dim(0).set_stride(Expr());
ob.dim(0).set_stride(Expr());

// Base CPU schedule
output.split(y, yo, yi, strip, TailStrategy::GuardWithIf)
      .vectorize(x, vec, TailStrategy::GuardWithIf);

for (int ch = 1; ch <= 4; ch++) {
    // 1. Planar: x is stride-1 (dense loads/stores)
    Expr is_planar = (in.dim(0).stride() == 1 && ob.dim(0).stride() == 1 &&
                      in.dim(2).min() == 0 && ob.dim(2).min() == 0 &&
                      in.dim(2).extent() == ch && ob.dim(2).extent() == ch);
    Stage sp_pl = output.specialize(is_planar);
    // See 3.4 for c placement (outside yi for independent ops; inside+unroll for cross-channel ops)
    sp_pl.reorder(x, yi, c, yo).parallel(yo);

    // 2. Interleaved / Packed (HWC): BOTH channel stride == 1 AND pixel stride == ch!
    // Pinning only dim(2).stride() == 1 is NOT enough; dim(0).stride() stays symbolic and gathers.
    if (ch > 1) {
        Expr is_packed = (in.dim(2).stride() == 1 && in.dim(0).stride() == ch &&
                          ob.dim(2).stride() == 1 && ob.dim(0).stride() == ch &&
                          in.dim(2).min() == 0 && ob.dim(2).min() == 0 &&
                          in.dim(2).extent() == ch && ob.dim(2).extent() == ch);
        Stage sp_pk = output.specialize(is_packed)
                            .reorder(c, x, yi, yo)
                            .unroll(c)
                            .parallel(yo);
    }
}
```

Important refinements:

- **Pin `dim(2).min() == 0` as well as `extent() == ch`.** Without `min() == 0`,
  Halide cannot constant-fold `select(c == 0, ..., c == 1, ...)` across unrolled
  channel iterations, leaving branches inside the vector loop.
- **Prune unreachable `ch == 1` packed branches.** When `ch == 1`,
  `dim(0).stride() == 1` already covers single-channel buffers in the planar
  specialization.
- **Broadcast (`1 -> N`) and mixed-layout (`planar <-> packed`) ops:** For
  `1 -> N` broadcast copies, the 1-channel input always has
  `dim(0).stride() == 1` even when the output is packed
  (`ob.dim(2).stride() == 1 && ob.dim(0).stride() == ch`). Checking
  `in.dim(0).stride() == ch` would fail to match and silently fall back to
  scalar gathers. Similarly, for `CHW <-> HWC` tensor transposes, specialize
  `2..4`-channel constant-stride cross-layout pairs separately from high-channel
  transposes.

### 3.4 Channel Ordering by Workload

Where `c` sits in the loop nest depends on **both** memory layout and data
sharing across channels:

1. **Packed / Interleaved (`(c, x, y)`):** Always place `c` **innermost and
   unrolled** (`reorder(c, x, yi, yo).unroll(c)`). This lets LLVM emit
   de-interleaving SIMD loads/stores (e.g., `vld3`/`vst3`, `vld4`/`vst4`) and
   guarantees each thread owns complete pixels. **Never** fuse `c` into a
   parallel outer loop on packed data—concurrent threads writing adjacent bytes
   of the same pixels cause severe cache-line false sharing.
2. **Planar (`(x, y, c)`), independent per-channel work** (elementwise
   arithmetic, thresholds, bitwise, independent 2D convolutions, morphology):
   Place `c` **outside `yi`** (`reorder(x, yi, c, yo)`). Streaming one plane at
   a time uses a single contiguous hardware-prefetch stream rather than 3–4
   competing plane streams (~15–25% higher memory bandwidth) and avoids
   unrolling heavy stencil reductions.
3. **Planar (`(x, y, c)`), cross-channel shared work** (color-space conversions,
   geometric warps sharing coordinates/weights, polar/Cartesian transforms):
   Place `c` **innermost and unrolled** (`reorder(c, x, yi, yo).unroll(c)`).
   Because all output channels share the same input pixels or
   coordinate/transcendental math, keeping `c` outside `yi` recomputes the
   shared math `K` times per pixel. Innermost unrolling CSEs shared terms across
   channels once per pixel.

### 3.5 Register Pressure and Architecture-Aware Vectorization

- **Account for register file width:** x86-64 SSE/AVX2 (and WASM SIMD128) have
  **16** architectural vector registers, whereas ARM64 NEON and AVX-512 have
  **32**. Multiplying `natural_vector_size<uint8_t>()` by `4x` (64 lanes) or
  unrolling complex kernels across multiple rows can spill YMM registers heavily
  on 16-register targets while running smoothly on 32-register targets. Keep
  vector factors at `1x–2x` `natural_vector_size` on 16-register targets for
  wide/multi-stage pipelines.
- **Beware multi-row vertical unrolling (`unroll(y, 4)`):** Unrolling across
  multiple vertical rows inside a vectorized loop creates 4 concurrent vertical
  prefetch streams per `x` step, which can reduce hardware prefetcher efficiency
  compared to a single wider contiguous `x` sweep.
- **Do not vectorize `c` with `vectorize(c, 3)` on packed 3-channel `uint8`:**
  Non-power-of-2 byte vectors force awkward lane shuffling; use `unroll(c)` +
  `vectorize(x, vec)` instead. (Power-of-2 `vectorize(c, 2)` or
  `vectorize(c, 4)` can work well for whole-pixel data-dependent gathers.)

### 3.6 Tail Strategies

| Strategy                     | Behavior                                                                  | When to Use                                                                                                                                                                                                                                                                   |
| ---------------------------- | ------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `TailStrategy::ShiftInwards` | Overlaps the last vector/tile inward to stay in bounds. (Halide default.) | Fast on pure `Func`s when extent `>=` vector width. **Danger:** If extent `<` vector width, shifts read out of bounds unless guarded; with masked non-dense gathers on AVX2, `GuardWithIf` can trigger heavy shuffle-mask spills that `ShiftInwards` avoids when `dw >= vec`. |
| `TailStrategy::GuardWithIf`  | Emits an `if` guard around tail lanes/iterations.                         | **Safest general default.** Handles arbitrary extents down to `1x1` without out-of-bounds reads, at negligible cost for large images.                                                                                                                                         |
| `TailStrategy::RoundUp`      | Overshoots extent to full vector/tile multiple.                           | Fastest inner loop (zero guards/overlap), **only valid when producer is padded/clamped past extent** (e.g., via `BoundaryConditions` or GPU tile bounds).                                                                                                                     |

______________________________________________________________________

## 4. Scheduling for GPUs and Portable Backends

Setting a GPU target (`cuda`, `metal`, `opencl`, `vulkan`, `d3d12`, `webgpu`)
does not move computation to the device until loops are explicitly mapped onto
blocks and threads via `gpu_tile`, `gpu_blocks`, `gpu_threads`, and `gpu_lanes`.

### 4.1 Mapping Grid, Threadgroups, and Workgroup Limits

- **Match hardware warp/SIMD-group multiples:** Choose 2D threadblock sizes that
  are multiples of 32/64 threads (e.g., `32x8` or `16x16` = 256 threads; `32x4`
  = 128 threads for register-heavy stencils).
- **Clamp workgroup sizes dynamically for portability:** Metal/CUDA often allow
  512–1024 threads per block, whereas many OpenCL, Vulkan, and WebGPU runtimes
  cap workgroups at **256** threads (failing at launch with
  `CL_INVALID_WORK_GROUP_SIZE` or validation errors if exceeded). Clamp
  `(tile_x, tile_y)` by halving `tile_y` then `tile_x` until
  `tile_x * tile_y <= max_workgroup`.
- **Discrete vs. unified-memory GPUs:** Discrete GPUs with high DRAM bandwidth
  and strict L1/register budgets often benefit from narrower tiles (e.g.,
  `32x8`, `256`-thread blocks, `16x16` transpose tiles, lower pixel thresholds
  for shared-memory staging), whereas unified-memory GPUs often tolerate `32x16`
  tiles and higher shared-memory crossover thresholds.

### 4.2 Channel Placement and Avoiding Hidden Threadgroup Barriers

On GPU, placing `c` *between* `GPUThread` (`tx, ty`) and `GPUBlock` (`x, y`)
causes `FuseGPUThreadLoops` to insert `threadgroup_barrier` stalls and duplicate
per-pixel coordinate/math work across channels. Likewise, mapping `c` to
`gpu_blocks(..., z)` on a 2D pointwise kernel can regress packed bandwidth
compared to processing all channels per thread:

```cpp
// GOOD: c is innermost inside GPUThread loops (tx, ty)
output.gpu_tile(x, y, tx, ty, gtx, gty, TailStrategy::GuardWithIf)
      .reorder(c, tx, ty, x, y)
      .bound(c, 0, ch)
      .unroll(c)
      .never_partition_all();
```

### 4.3 Preventing `PartitionLoops` from Splitting GPU Kernels

By default, Halide's `PartitionLoops` pass splits `GPUBlock` loops around
boundary-clamped stencil regions into **3 separate GPU kernel launches per
call** (prologue, steady-state, epilogue). On GPU, the extra kernel launches and
synchronization barriers almost always outweigh saving a few boundary clamp
instructions in the steady-state interior.

Add **`.never_partition_all()`** to GPU output stages so the entire image runs
in a single unified GPU kernel dispatch.

### 4.4 Shared Memory Staging and Spatial Thread-Blocking

- **Inline pure pointwise chains:** Never `compute_root()` intermediate
  pointwise stages on GPU—keep them inlined so everything stays in registers
  inside a single kernel.
- **Stage overlapping stencils in `MemoryType::GPUShared`:** For medium/large
  separable stencils (`7x7`, `9x9`) on high-resolution images, compute the
  intermediate pass at the consumer's block level
  (`producer.compute_at(consumer, x).gpu_threads(x, y)`) so the whole
  threadblock cooperatively loads the apron once into shared memory. Note that
  for small kernels (`3x3`, `5x5`), shared-memory staging + barriers can be
  slower than inlining or spatial thread-blocking!
- **Spatial thread-blocking (`2x2` or `4x1` per thread):** Splitting `x` (e.g.,
  `split(x, x, xi, 4, TailStrategy::ShiftInwards)`) or `(x, y)` (`2x2`) *inside*
  `tx, ty` lets each GPU thread reuse vertical stencil sums or neighbor fetches
  in registers across 2–4 adjacent output pixels:
  ```cpp
  output.split(x, x, xi, 4, TailStrategy::ShiftInwards)
        .gpu_tile(x, y, tx, ty, gtx, gty, TailStrategy::GuardWithIf)
        .reorder(xi, c, tx, ty, x, y)
        .unroll(xi)
        .never_partition_all();
  ```
- **Horizontal vectorization on discrete GPUs:** For `<= 16`-bit
  elementwise/broadcast ops on discrete GPUs,
  `split(x, x, xi, vec_x, TailStrategy::RoundUp)` followed by `.vectorize(xi)`
  inside `(tx, ty)` issues wide 32-bit/64-bit coalesced global memory
  transactions per thread.

### 4.5 GPU Reductions and Histograms

- **Coalesced 2D `rfactor` for row reductions:** A naive 1D row reduction
  `row_partial(y) += in(r.x, y)` maps `y` to GPU threads, causing threads in a
  warp to read across different rows at stride `W` (uncoalesced DRAM traffic)
  and launching too few threadgroups. Factor `r.x` across warp-width horizontal
  lanes (`16` or `32`) and tile `(lane, y)` in 2D threadgroups:
  ```cpp
  RDom r(0, width);
  row_partial(y) = 0;
  row_partial(y) += in(r.x, y);

  RVar rxo("rxo"), rxi("rxi");
  Var lane("lane"), lo("lo"), li("li"), yo("yo"), yi("yi");
  Func lane_partials = row_partial.update()
      .split(r.x, rxo, rxi, warp_size, TailStrategy::GuardWithIf)
      .rfactor(rxi, lane);

  Func staged = lane_partials.in();
  staged.compute_root()
        .gpu_tile(lane, y, lo, yo, li, yi, warp_size, rows_per_block, TailStrategy::GuardWithIf)
        .never_partition_all();
  lane_partials.compute_at(staged, li);

  row_partial.compute_root()
             .gpu_tile(y, yo, yi, row_tile, TailStrategy::GuardWithIf)
             .never_partition_all();
  row_partial.update()
             .gpu_tile(y, yo, yi, row_tile, TailStrategy::GuardWithIf)
             .never_partition_all();
  ```
  Each warp now reads contiguous elements along `x` (100% coalesced), then
  merges the `warp_size` lanes into `row_partial`. For packed multi-channel
  reductions, put `c` inside the lane loop (`reorder(c, ...)` or
  `lanes.update().reorder(c, rxo)`) so a multi-channel buffer streams through
  DRAM once instead of `C` times.
- **Local window reductions:** Keep small per-pixel window `RDom`s (e.g., `5x5`
  filter) **serial** inside each pixel's GPU thread; parallelize only `(x, y)`
  via `gpu_tile` on both pure and update stages.
- **GPU histograms via `.atomic()` row strips:** Compute private 2D strip
  histograms in parallel across `(x, y)` using `hist.update().atomic()` on
  `Int(32)` bins (coalesced across `x` threads), then combine strip histograms
  on GPU.

### 4.6 Portable Backend Constraints and Dispatch Hygiene

When writing schedules across diverse GPU backends (`CUDA`, `Metal`, `OpenCL`,
`Vulkan`, `D3D12`, `WebGPU`):

1. **Respect scalar capability limits:** Many GPU targets lack native `float64`
   (Metal, default D3D12 SM 5.1, WebGPU, some OpenCL/Vulkan devices), `int64`
   (Metal, WebGPU, baseline Vulkan without `vk_int64`), or native `float16`
   arithmetic. Avoid `int64_t` index modulo when bounded arithmetic fits in
   `uint32_t` (e.g., twiddle indices `< 2^22`), and use compensated float pairs
   or bounded precision when `float64` is absent.
2. **Audit for silent host fallbacks:** Leaving a reduction update or small
   stage unscheduled on a GPU pipeline forces a GPU$\\rightarrow$host copy, CPU
   execution, and host$\\rightarrow$GPU copy. Either map every stage onto the
   GPU (`gpu_tile` / `gpu_single_thread`) or explicitly verify and document any
   intentional host stage via `update().unscheduled()`.
3. **Amortize host-side launch and driver overhead:** In AOT and embedded GPU
   runtimes:
   - Reuse the device's **primary context** rather than creating/switching
     contexts per call, and avoid redundant context push/pop or context-wide
     stalls where stream synchronization suffices.
   - Cache compiled module/function handles and compute pipelines
     (`(module, kernel_name)` / pipeline state objects) rather than recompiling
     shaders or looking up symbols on every dispatch.
   - Short-circuit empty **0-block grid launches** (`gridDim == 0`) in custom
     launch wrappers for bounded `RDom` updates (e.g., off-screen ROI draws) so
     drivers do not error on zero-sized grids.
   - Cache host-side shape/parameter evaluation pipelines where runtime wrappers
     otherwise re-run JIT evaluation on every call.

______________________________________________________________________

## 5. Recipes and Algorithm–Schedule Co-Design

### 5.1 Sliding Windows and Line Buffers

Use when a consumer reads a producer across multiple rows along its strip axis
(separable filters, vertical-then-horizontal stencils):

```cpp
const int vec = natural_vector_size<float>();
Var yo("yo"), yi("yi");

output.split(y, yo, yi, 32, TailStrategy::GuardWithIf)
      .vectorize(x, vec, TailStrategy::GuardWithIf)
      .parallel(yo);

producer.store_at(output, yo)
        .compute_at(output, yi)
        .fold_storage(y, 8)         // circular buffer of power-of-2 rows
        .vectorize(x, vec, TailStrategy::GuardWithIf);
```

- **L1-resident 1-row line buffers:** For separable resamplers/filters where a
  `compute_at(output, yo)` intermediate would exceed L1/L2 (or Windows LFH
  `16 KB` heap threshold per task), hoist small 1D coordinate tables to
  `compute_root()` and keep the horizontal intermediate computed per output
  scanline (`compute_at(output, yi)` + `store_at(output, yo)` + `fold_storage`)
  so the active working set stays in L1 cache.

### 5.2 Tiling and Storage Layout for Data-Dependent Gathers

When a downstream stage reads a 3D/4D lookup grid or volume using a
**data-dependent index** (e.g., bilateral grids, trilinear LUTs), axes indexed
by *data* should sit innermost in memory so adjacent lookup offsets share cache
lines:

```cpp
// grid(x, y, z, c) where z is indexed by cast<int>(pixel_val * K)
grid.reorder_storage(c, z, x, y);
```

For high-channel transposes (e.g., converting large `CHW <-> HWC` tensors with
`C > 4`), tile `(x, c)` into small `8x8` or `16x16` stack-allocated tiles
(`store_in(MemoryType::Stack)`) rather than emitting scalarized channel loops or
massive unrolled register blocks.

### 5.3 Multi-Resolution Pyramids and Long Stencil Chains

- **Pyramids:**
  - *Downsample chain (`base -> down[1] -> down[2] -> ...`):* Each level
    `l >= 1` has two consumers (level `l + 1` and the upsample path).
    `compute_root()` levels whose materialized size fits comfortably in cache;
    for the full-resolution base, inline if cheap or `clone_in` + sliding window
    for the first downsample consumer.
  - *Upsample chain (`up[L-1] -> ... -> output`):* Single-consumer path; fuse
    into the output's parallel strip via `compute_at(output, yo)` to avoid DRAM
    round-trips.
  - *Decouple 2x upsampling instead of zero-injecting:* Never implement 2x
    upsampling by injecting zeros into a `2W x 2H` grid and running a `5x5`
    stencil with runtime `% 2` branches (which wastes 75% of taps and obscures
    bounds). Split into two direct 1D stages—horizontal expansion
    (`even = src(x-1) + 6*src(x) + src(x+1)`, `odd = 4*(src(x) + src(x+1))`)
    followed by vertical expansion—and replace modulo border reflections with
    closed affine border expressions (`select(y == 0, 1, y - 1)`). This lets
    bounds inference prove exact strip windows and eliminates `% 2` branching.
- **Long stencil chains (`>= 8` stages):** Fusing 8+ sequential stencils causes
  per-strip halo overlap to grow quadratically. Break the chain every
  `K = 8..12` stages with a `compute_root()` checkpoint, and use sliding windows
  inside each `K`-stage segment.

### 5.4 Unified Multi-Term Window Reductions

In normalized filters (bilateral filter, normalized box blur, local moments),
never write two separate `sum()` calls over the same window `RDom r`—each
`sum()` generates an independent reduction loop, evaluating all neighbor loads,
differences, and weights twice:

```cpp
// GOOD: Single 2-Tuple reduction Func evaluates window taps once
Func accum("accum");
accum(x, y, c) = {cast(accum_t, 0), cast(accum_t, 0)};
accum(x, y, c) = {
    accum(x, y, c)[0] + w * neighbor,
    accum(x, y, c)[1] + w
};
Expr result = accum(x, y, c)[0] / accum(x, y, c)[1];

accum.compute_at(output, x); // or computed at tile/strip and vectorized over x
```

Note on CPU: if `accum` is scheduled at `(output, x)` *inside* `vectorize(x)`,
`accum` runs as a scalar loop! To vectorize the reduction across `x`, vectorize
`accum.compute_at(output, yi)` with `.vectorize(x, vec)` on both pure and update
stages, or unroll small constant-diameter windows (`<= 5x5`) directly in C++
into a pure expression with `def.bounded.compute_at(output, yo)` so all taps
become dense in-bounds vector loads.

### 5.5 Sparse Coordinate Compaction (Decoupled Row Count + Prefix + Per-Row Scan)

For compaction/extraction kernels (finding non-zero coordinates or contour
points), materializing a global `W x H` `int32` prefix-sum buffer wastes tens of
megabytes of DRAM and causes `free` stalls. Decouple into three lightweight
stages:

1. **`row_count(y)` (`H` elements):** Parallelized across rows and
   SIMD-vectorized via branch-local `rfactor` into stack-bounded lane
   accumulators.
2. **`row_prefix(y)` (`H` elements):** Tiny serial cumulative sum over
   `row_count` (`< 4K` elements, microseconds).
3. **Per-row `row_scan(x, y)` inside output scatter
   (`compute_at(coords, r.y)`):** Allocates only a `1D` line buffer of size `W`
   in L1/stack per row, cutting peak heap by >95%. Clamp output trace/index
   writes to `max(total_pts - 1, 0)` and guard output scatter updates with
   `r_pt.where(r_pt < total_pts)` so unused buffer capacity is not faulted in.

### 5.6 Sibling Fusion (`compute_with`)

When two sibling `Func`s share an upstream producer and identical loop structure
down to loop `v` (e.g., `dx` and `dy` derivatives reading `gray`),
`dy.compute_with(dx, v)` fuses their loops so `gray` stays hot in
cache/registers:

- **Match loop nests down to `v`:** Same loop count, same `Var`/`RVar` kinds,
  and same loop types/devices.
- **Check direct consumers first:** Do not blindly `compute_with` siblings that
  have *different* downstream consumers if doing so changes realization order
  and extends a large intermediate buffer's lifetime across unrelated stages
  (spiking peak heap).
- **Avoid fusing across mismatched `split`/`tile` structures** or specialized
  siblings (the Func calling `compute_with` must have no `.specialize()`
  branches).

### 5.7 Safe In-Place Generator Buffers (`Output<Buffer<>>` + `undef`)

When a kernel updates an existing caller buffer sparsely (drawing primitives,
selective ROI overlays) without copying untouched background pixels:

```cpp
// In a Halide Generator:
Output<Buffer<>> output{"output", 3};

// Pure stage: undef(type) / Expr() emits NO full-buffer initialization loop,
// while preserving Halide's domain, interval analysis, and stage coordination.
output(x, y, c) = undef(output.type());

// Subsequent RDom updates read/write output safely at bare RVar coordinates:
RDom r(x0, span_x, y0, span_y);
output(r.x, r.y, c) = select(hit(r.x, r.y), fg(c), output(r.x, r.y, c));
```

**Critical rule:** Self-reads inside the update must use bare `RVar` coordinates
(`output(r.x, r.y, c)`). Wrapping `r.x` or `r.y` in `unsafe_promise_clamped`
hides purity from Halide and causes `reorder` / `gpu_tile` to fail with
`"can't reorder RVars"`.

### 5.8 Sparse In-Place Row Spans

For CPU rasterization or sparse interval fills over per-row intervals
`[a(y), b(y)]`:

1. **Clamp interval bounds once outside the inner loop:** Never put
   `min(a + chunk, w - 1)` inside `output(...)`'s store index—it defeats LLVM
   `LoopIdiomRecognize` (`memset`) and SIMD vectorization. Clamp `a_c`, `b_c`
   once outside `chunk`, guard `r.where(a <= b && chunk <= b_c - a_c)`, and
   index with `xmin + unsafe_promise_clamped(a_c + chunk, 0, max(w - 1, 0))`.
2. **Use `W = 1` linear stores rather than wide `ShiftInwards` masked
   read-modify-writes** on thin spans: reading, masking, and writing a 16- or
   32-pixel vector for a 2-pixel stroke turns a contiguous write-only fill into
   millions of vector scatters.
3. **Rebase per-piece row loops to 0** (`ry = lo(k) + ry_off`,
   `r.where(ry_off <= hi(k) - lo(k))`) and express any per-row helper `Func` as
   a **pure** definition using `Call::if_then_else` (zero update stages) with
   monotone upper bounds (`piece <= select(skip, 0, max_piece)`) so `TrimNoOps`
   shrinks both loops to exact active bounds.
4. **Layout-specific channel placement:** Place `c` *inside* `chunk`
   (`.unroll(c)`) for packed `HWC` and *outside* `chunk` (`.unroll(c)`) for
   planar `CHW` so each planar channel compiles into its own contiguous
   `memset`/SIMD fill.

### 5.9 Algorithm–Schedule Co-Design

Sometimes the schedule alone hits an algorithmic wall; small representation
changes unlock orders-of-magnitude schedule wins:

- **Native-width integer SIMD idioms:** Never route 8/16-bit saturating integer
  arithmetic or differences through `Float(32)` (which forces
  `ucvtf`/`fadd`/`fcvt` and misses integer SIMD). Widen to 2x integer width
  (`saturating_cast<uint8_t>(cast<uint16_t>(a) + cast<uint16_t>(b))`
  $\\rightarrow$ `uqadd`/`sqadd`), use `Halide::absd(a, b)` ($\\rightarrow$
  `vabd`), and accumulate small stencils (`3x3` box/Sobel) in
  `int16_t`/`uint16_t` or `int32_t` rather than `float` (halving strip buffer
  sizes so they stay in L1 cache).
- **Eliminate runtime modulo and division in inner loops:**
  - For periodic tiling or concatenation, `split(x, xo, xi, W)` lets Halide
    prove `x < W` on tile 0 and `x >= W` on tile 1, dead-code eliminating
    `(x % W)` and turning copies into contiguous `memcpy` streams.
  - Precompute constant divisors/reciprocals (`1.0f / norm`, `1.0 / radius`) and
    spatial weights (`exp(-d^2 / 2*sigma^2)`) in 0-D/1-D `compute_root()`
    `Func`s or C++ constants, or factor grid weights algebraically ($w_2 =
    w_1^2$, $w_4 = w_2^2$, etc.).
- **Separable scans & bounded search:** For 1D directional recurrences
  (`f(r, y) = min(f(r, y), f(r - 1, y) + w)`), parallelize the *non-recursive*
  axis (`parallel(y)` for horizontal pass, `parallel(x)` for vertical pass) and
  vectorize orthogonally (`vectorize(x, vec)` on the vertical pass). For exact
  2D Euclidean distance transforms, bounding horizontal parabola search by the
  row-max Manhattan distance (with exterior sentinel padding on the vertical
  pass so `col2(x + rx, y)` uses dense unit-stride loads without `clamp`)
  eliminates `O(W)` work on typical inputs while keeping full-width exactness.
- **Branchless IEEE float bit tests:** When testing floats for exact zero while
  preserving `NaN`/`Inf` as nonzero without expensive `strict_float` flags, mask
  out the sign bit in integer representation
  (`(reinterpret<uint32_t>(v) & 0x7fffffffu) != 0`).

______________________________________________________________________

## 6. Pitfalls and Anti-Patterns

### 6.1 Parallel Loop Not Outermost

`f.parallel(xo)` marks `xo` parallel *in place*; it does not hoist it. If `yo`
sits outside `xo` in `reorder(xi, yi, c, xo, yo)`, the thread pool relaunches on
every iteration of `yo`. Always make the parallel variable the **last** argument
of `reorder` (or `fuse` outer axes first).

### 6.2 Lost Directives Across Sibling `.specialize()` Branches

`Stage Stage::specialize(cond)` returns a *new* branch handle. Calling
`f.specialize(cond1).parallel(yo)` and later calling `f.specialize(cond2)` on
`f` creates an independent branch that **does not inherit** `.parallel(yo)` from
`cond1`—silently running `cond2` single-threaded! Apply shared
`.split`/`.vectorize`/`.parallel` directives to the base `Stage` *before*
branching, or repeat all required directives on every returned `Stage` handle.

### 6.3 Non-Positive Dynamic `.split()` Factors

Halide's generated prologue validates dynamic `.split(..., factor)` positivity
**before** buffer rank/extent checks and before empty loops short-circuit. If
`factor` comes from a buffer extent or runtime parameter (e.g.,
`select(small, src.height(), strip)`), an empty `0`-height ROI or a lower-rank
descriptor whose unused `dim[k].extent == 0` fails with
`halide_error_split_factor_not_positive` (`-46`) instead of executing an empty
no-op or reporting `bad_dimensions`. Always clamp the *entire* dynamic factor
expression:

```cpp
Expr strip = Halide::max(1, select(is_small, src.height(), configured_strip));
```

Prefer compile-time integer constants (`std::max(1, strip)`) whenever runtime
dependence is unnecessary.

### 6.4 Unconditional `compute_at` on Branching `select()` ASTs

If `output(x, y) = select(cond, fast_path(x, y), slow_path(x, y))` and an
expensive producer `P` used only by `slow_path` is scheduled
`P.compute_at(output, y)`, Halide places `P` in `output`'s loop nest and
evaluates `P` on **every row** even inside `.specialize(cond)`! **Fix:** Isolate
the branches into separate intermediate `Func`s (`fast_fn`, `slow_fn`), schedule
`P.compute_at(slow_fn, ...)` (or `compute_at` `output` only after splitting or
replacing the definition value directly inside the specialized `Stage`—e.g.
`Stage s = output.specialize(cond); /* overwrite s definition without referencing P */`).

### 6.5 Hidden Reduction `Func`s from Inline `sum()` with `clone_in`

Calling inline `Halide::sum(...)` creates a hidden anonymous reduction `Func`
that `clone_in()` does **not** clone. If two specializations (e.g., a cached GPU
path and an uncached fallback) realize that hidden reducer at different GPU loop
levels under the same name, `FuseGPUThreadLoops` can fail with mismatched
register allocations. Either expose the reduction explicitly or
`clone_in({consumer_a, consumer_b}).compute_root()` the normalized buffer and
replace the specialized definition directly instead of `select()`.

### 6.6 `RDom` and `TrimNoOps` Traps

- **Bounds inference ignores `RDom::where()` predicates:** A `Func` scheduled
  `compute_at` inside a predicated `RDom` loop is realized over the entire
  unpredicated `RDom` rectangle.
- **Impure `RDom` helpers block `TrimNoOps`:** Giving a per-row helper even a
  1-element `RDom` update marks its `produce` node impure, preventing
  `TrimNoOps` from shrinking an outer `ry_off` loop down to active rows
  `[0, hi - lo]`. Keep per-row helpers pure using nested `Call::if_then_else`.
- **Disjunctive predicates block loop trimming:** `piece == 0 || !skip` cannot
  be inverted to `[0, max]`; write monotone `piece <= select(skip, 0, max)`
  instead.
- **Unclamped bit-unpacked `int32` bounds delete update stores:** Unpacking
  `cast<int32_t>(packed_u64 & 0xffffffff)` into `RDom::where(rx <= hi - lo)`
  gives interval analysis `[-2^31, 2^31 - 1]`; `hi - lo` can overflow signed
  `int32`, and `TrimNoOps` may treat it as undefined and **delete the entire
  update store (`Evaluate::make(0)`)** in non-profiled Release builds! Always
  explicitly clamp unpacked endpoints to `[0, width]` and `[-1, width - 1]`.
- **`RVar` `split` lacks `GuardWithIf`:** Splitting an `RVar` by `N` runs the
  full rounded-up rectangle; if the input lacks boundary clamping, out-of-bounds
  reads occur on non-multiple extents.

### 6.7 `MemoryType::Stack` Ceilings and Missing `.bound_extent`

- Halide promotes `MemoryType::Stack` allocations exceeding its internal
  thresholds (`> 16 KB` unconditional, `> 32 KB` conditional) to heap
  `halide_malloc` (which can also break `-no_runtime` builds expecting prefixed
  allocators or cause LFH heap stalls). Keep stack tables compact (`<= 12 KB`)
  and route unbounded inputs to a separate heap-backed fallback.
- When scheduling a small strip buffer
  `compute_at(output, yo).store_in(MemoryType::Stack)` under layout
  specializations with `GuardWithIf`, always keep `.bound_extent(var, strip)`
  explicit; otherwise Halide may expand symbolic `min`/`max` expressions
  exponentially across branches trying to prove a constant stack bound.

### 6.8 Compile-Time Explosions in `specialize()` and `skip_stages`

- **Cross-product `specialize()` blowup:** Nesting specializations across radii
  $\\times$ layouts $\\times$ edge modes multiplies complete lowered pipeline
  bodies and LLVM compile time. Merge equivalent branches, prune unreachable
  single-channel packed branches, and avoid symbolic `Expr` split factors where
  compile-time `int` factors suffice.
- **Floating-point predicates in `.specialize()` / `RDom::where()`:** Complex
  `double` inequalities (margins, chord errors, curvature thresholds) inside
  `.specialize()` or `RDom::where()` across multi-layout branches can cause
  `skip_stages` / `can_prove` to fuzz counterexamples tens of thousands of
  times, hanging generator builds for tens of minutes. Formulate eligibility
  predicates in exact `int64_t` integer arithmetic (cross-multiplying rational
  bounds) or evaluate runtime flags once into a tiny scalar `Stack` `Func`.
- **`BoundaryConditions::constant_exterior` feeding full-window `min`/`max`:**
  Using `constant_exterior` sentinels around a full rectangular structuring
  element forces `PartitionLoops` to explode loop variants. When the window is a
  full rectangle containing the anchor, `repeat_edge` produces the identical
  result and compiles several times faster.

### 6.9 Silent Scalar Fallbacks and Schedule Oversights

- **Unscheduled `compute_root()`:** Calling `f.compute_root()` with no
  `.parallel()` / `.vectorize()` runs all of `f` **single-threaded and scalar**.
- **Unscheduled `.update(i)`:** `f.vectorize(x, vec).parallel(y)` schedules only
  `f`'s pure initialization. Update stages stay scalar and serial unless
  scheduled explicitly (`f.update(0)...`).
- **`.vectorize(r.x, N)` on an `RDom` accumulation:** Often silently falls back
  to scalar code. Use `.rfactor(r.x, u)` to convert the reduction axis into a
  vectorizable pure `Var`.
- **Missing `.bound(c, 0, N)` before `.unroll(c)`:** Without a known constant
  extent, unrolling fails (`"Can only unroll for loops over a constant extent"`)
  or leaves dynamic loops.
- **Vectorize width larger than extent:** Produces scalar tail loops when extent
  `<` vector width; guard or pick `min`/extent-appropriate widths.
- **Using `unroll` instead of `vectorize`:** `unroll` repeats scalar
  instructions; `vectorize` emits SIMD instructions.
- **Re-reading shared inputs in `clone_in`:** `f.clone_in(g)` duplicates `f`,
  but still reads `f`'s original producers—meaning `p.compute_at(f, ...)`
  becomes illegal because `g`'s clone also reads `p`. Clone the producers too if
  needed, and note that a `Func` can only be cloned/wrapped cleanly through
  direct consumers (and only once per distinct target).

### 6.10 Correctness & Harness Traps While Optimizing

- **16-bit sentinel aliasing:** Narrowing an intermediate buffer (e.g.,
  `int32 -> uint16` with `65535` as infinity) passes small tests (`512x512`) but
  corrupts outputs on tall images (`>= 65535` pixels) when real distances
  collide with the sentinel.
- **Float reassociation / FMA / lane-width rounding:** Changing vector width or
  tail shape can flip boundary rounding ties by 1 ULP even with identical
  arithmetic expressions; verify numerical contracts across tie boundaries,
  signed zero (`-0.0`), `NaN`, and `Inf`.
- **Stale GPU host buffers across runtimes:** Reusing a device-allocated input
  buffer without freeing device allocations and restoring `host_dirty` state
  causes silent stale/zero reads in harnesses. Always synchronize device outputs
  before reading host memory.

______________________________________________________________________

## 7. Pre-Flight Checklist and Directive Reference

### 7.1 Pre-Flight Checklist

1. **Algorithm & Bounds:**
   - Are `BoundaryConditions` applied at stencil inputs?
   - Are fixed extents (e.g., channels) exposed via `bound` / `set_bounds`?
   - Are dynamic `.split()` factors and chunk divisors clamped with
     `max(1, ...)`?
   - Are arithmetic idioms using native integer widening/saturation instead of
     unnecessary float round-trips?
2. **Profiler & Loop Nest (`Target::Profile`, `print_loop_nest()`):**
   - Pipeline `parallel loops == 1` (unless intentionally checkpointed for long
     stencil chains or global reductions)?
   - `recompute ratio` near `1.0` for all hot `Func`s?
   - `peak heap` bounded below L3 cache (no bloated `compute_root` intermediates
     or single-threaded `free` spikes)?
   - `active threads` near hardware thread count (1x–4x cores in
     `parallel tasks`, gated off for tiny images)?
   - Zero *"more vector gathers than dense vector loads"* warnings on dense
     memory-bound stages?
   - Zero compiler/generator warnings (`unscheduled()` only where dependency
     analysis justifies keeping a small serial default)?
3. **Lowered `.stmt` IR & Hardware Execution:**
   - Hot stores and loads are unit-stride
     `ramp(base, 1, natural_vector_size<T>())`?
   - Every `.update(i)` stage is explicitly scheduled (CPU
     vectorized/parallelized or GPU tiled)?
   - On GPU: `.never_partition_all()` applied, `c` unrolled *inside* `(tx, ty)`,
     workgroup size clamped `<=` backend maximum, zero unintended host
     fallbacks?
4. **Validation & Clean Benchmarking:**
   - Verified on edge shapes (`1x1`, `1xN`, `Nx1`, odd/prime sizes, non-zero
     buffer `min`, padded strides, and both planar & packed layouts)?
   - Benchmarked in Release, profiling off, serially, after warm-up, with thread
     count set before first kernel call?

### 7.2 Compact Directive & Tail-Strategy Cheatsheet

| Category        | Directive                                      | Effect                                                                         |
| --------------- | ---------------------------------------------- | ------------------------------------------------------------------------------ |
| **Placement**   | `f.compute_root()`                             | Compute all of `f` once before any consumer                                    |
|                 | `f.compute_at(g, var)`                         | Compute needed slice of `f` inside `g`'s `var` loop                            |
|                 | `f.compute_inline()`                           | Reset `f` to inline default                                                    |
| **Storage**     | `f.store_at(g, var)` / `store_root()`          | Allocate at outer loop `var` (enables sliding windows with inner `compute_at`) |
|                 | `f.hoist_storage(g, var)`                      | Reuse allocation across iterations (never hoist above a `parallel` loop)       |
|                 | `f.fold_storage(dim, K)`                       | Circular `K`-slot buffer along `dim`                                           |
|                 | `f.store_in(MemoryType::Stack / GPUShared)`    | Allocate on stack or GPU shared memory                                         |
| **Loop Shape**  | `f.split(x, xo, xi, factor[, tail])`           | Split `x` into outer `xo` and inner `xi` (`0..factor-1`)                       |
|                 | `f.tile(x, y, xo, yo, xi, yi, tx, ty[, tail])` | Split `x, y` and reorder `(xi, yi, xo, yo)`                                    |
|                 | `f.fuse(inner, outer, fused)`                  | Merge two adjacent loops into `fused`                                          |
|                 | `f.reorder(v_in, ..., v_out)`                  | Permute loops (**innermost first, outermost last**)                            |
|                 | `f.reorder_storage(d_in, ..., d_out)`          | Permute memory layout (**stride-1 dim first**)                                 |
|                 | `f.bound(x, min, extent)`                      | Promise compile-time bounds `[min, min + extent)`                              |
| **Loop Type**   | `f.parallel(v[, task_size])`                   | Parallelize `v` across CPU threads                                             |
|                 | `f.vectorize(v[, factor, tail])`               | Vectorize `v` via SIMD (prefer `natural_vector_size<T>()`)                     |
|                 | `f.unroll(v[, factor])`                        | Unroll `v` (stays scalar; good for small fixed channels)                       |
|                 | `f.serial(v)`                                  | Reset `v` to serial execution                                                  |
|                 | `f.gpu_tile(...)`, `gpu_blocks/threads/lanes`  | Map loops to GPU blocks, threads, and warp lanes                               |
|                 | `f.never_partition_all()`                      | Prevent `PartitionLoops` from splitting GPU/CPU boundary loops                 |
| **Restructure** | `f.in(g)` / `f.clone_in(g)`                    | Wrapper reading `f`, or independent recomputed clone for `g`                   |
|                 | `f.update(n).rfactor(rv, v)`                   | Factor associative reduction `rv` into parallelizable pure `Var` `v`           |
|                 | `b.compute_with(a, var)`                       | Fuse sibling stages down to loop `var`                                         |
|                 | `f.specialize(cond)` / `specialize_fail(msg)`  | Runtime-selected schedule variant / error fallback                             |
|                 | `f.update(n).atomic()`                         | Atomic accumulation for parallel GPU/CPU scatters                              |
| **Tails**       | `TailStrategy::ShiftInwards`                   | Overlap final tile inward (fast; unsafe if extent `<` factor)                  |
|                 | `TailStrategy::GuardWithIf`                    | Guard tail iterations with `if` (safest for arbitrary sizes)                   |
|                 | `TailStrategy::RoundUp`                        | Round loop up (requires producer valid past extent)                            |
