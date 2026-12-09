# PGAS Architecture Review & Decoupling Options

> **Historical design record.** This review describes the code as it was before
> the Approach 4 refactor (2026-12, ~46.2K LOC); file names, sizes, and
> couplings below are those of that time. See [Current status](#current-status)
> for what has changed since, [`DESIGN.md`](DESIGN.md) for the architecture as
> built, and [`PROGRESS.md`](PROGRESS.md) Section 3 for the remaining work.

## Current status

How the four couplings diagnosed in Section 2 stand after Approach 4
(PROGRESS.md Sections 5.15–5.16) and the code cleanup (PROGRESS.md Section 2):

- **Coupling 1 (expression matching and AST leakage)**: largely addressed.
  `ProgramAlgebra` uses `IRMatcher`, `find_intrinsics`, `is_monotonic`, and
  `solve_expression`; `analyze_program_graph` no longer calls `Fusion` or
  `RecomputeOrStore`; scheduling passes read Func ASTs only through the shared
  producer-box queries. Legacy `StageAnalysis` flags and op counts still
  duplicate `StageAlgebra` and can disagree with it.
- **Coupling 2 (scattered hardware checks, conflated costs)**: partly addressed.
  Target and ISA checks moved into `HardwareModel` / `HardwareCapabilities`
  (only lowering in `ScheduleTree.cpp` and `VirtualNodes.cpp` tests `Target`
  features directly). The synthetic DRAM bandwidth formula is still used by the
  legacy thresholds, and some passes still build a default `TuningConfig`
  instead of the user's.
- **Coupling 3 (duplicated simulators and Roofline formulas)**: partly
  addressed. `Legality`, `SurrogateModel`, and `ScheduleExplainer` use
  `ScheduleState`, but `Placement` and `Pruner` keep their own footprint
  simulators, and Roofline-style formulas now live in five places (`Fusion`,
  `RecomputeOrStore`, `Pruner`, `SurrogateModel`, `GroupEval`) rather than one.
- **Coupling 4 (monolithic search, uniform templates)**: addressed for search
  structure. `TournamentSearch.cpp` is gone (now `SearchDriver.cpp` with
  `run_search` and four stage functions in `SearchPipeline.cpp`); GroupEval's
  duplicate builders were replaced by tactics. Phase 2 candidates are still
  subgraph-uniform templates, and Phase 4 CEGAR placement moves still edit specs
  directly instead of composing Level-A primitives.
- **Monolithic files**: `Pruner.cpp` was split into footprint, capacity, TLB,
  Roofline, and ranking files; `SandboxedRunner.cpp`, `TraceAnalyzer.cpp`, and
  `GroupEval.cpp` were split; `Helpers.cpp` was distributed to the modules that
  own each helper (Func/graph queries in `FuncQueries.cpp`); the longest
  functions (up to 867 lines) were broken into named steps. `Placement.cpp`
  remains the largest file.
- **`TargetDirective` registry (Section 3)**: not implemented as described; it
  is a fixed enum interpreted by `switch`es, and SME streaming and CUDA
  max-registers are also stored as dedicated fields.

This document reviews the architecture of `Halide::ProfileGuided`
(`src/autoschedulers/profile_guided/`, ~46.2K LOC) and evaluates architectural
options for decoupling:

1. The **algebra of expressions and access relations** that characterizes
   computation patterns,
2. **Hardware capabilities, memory hierarchies, and cost/priority models**,
3. **Schedule synthesis and target-specific directives** for current and future
   hardware features, and
4. **Analysis passes and empirical search strategies**.

See [`APPROACH_4_DESIGN.md`](APPROACH_4_DESIGN.md) for the detailed
specification of the selected architecture (Approach 4),
[`DESIGN.md`](DESIGN.md) for the baseline system specification, and
[`PROGRESS.md`](PROGRESS.md) for benchmark history across CPU and GPU `apps/`.

______________________________________________________________________

## 1. Executive Summary

PGAS has achieved **100% (`34/34`) end-to-end reliability** across all 17 CPU
and 17 GPU `apps/` pipelines with zero offline ML weights, persistent parallel
worker isolation (`WorkerPool`), `RunGen`-equivalent benchmarking, bidirectional
JSON v2 `ScheduleTree` persistence, and plain-language schedule explanations
(`ScheduleExplainer`).

Across iterative tuning, however, implementation complexity concentrated in four
multi-thousand-line translation units:

| File                                                                         |   LOC | Primary Entanglement                                                                                                                                                |
| :--------------------------------------------------------------------------- | ----: | :------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `TournamentSearch.cpp`                                                       | 4,696 | Combines `legacy` and `groups` search loops, 15+ CEGAR/neighbor mutators, budget heuristics, and numerical buffer verification                                      |
| `Placement.cpp`                                                              | 3,692 | Interleaves AST inspection, `GPUShared` liveness simulation, backend ISA checks (`cp.async`), Roofline heuristics, and `VirtualStageSpec` emission                  |
| `Pruner.cpp`                                                                 | 3,521 | Re-simulates loop footprints, L1/L2/`GPUShared`/TLB working sets, TLB schedule repair, and an independent Roofline lower-bound model                                |
| `Analyzer.cpp`                                                               | 2,515 | Mixes procedural `Expr` visitors with target/hardware-dependent `Fusion` cuts and `RecomputeOrStore` cost decisions                                                 |
| `Helpers` + `Candidates` + `Tiling` + `Reduction` + `Legality` + `GroupEval` | 8,648 | Subgraph-uniform `CPUCandidateConfig`/`GPUCandidateConfig` templates, backend feature checks, a third loop/footprint simulator, and duplicated group-merge builders |

Candidate generation is steered by ~5,000 branches and 108 `TuningConfig` keys.
Most notably, physical hardware facts and heuristic policy thresholds are
coupled tightly enough that replacing the synthetic per-core DRAM-bandwidth
formula with true measured STREAM bandwidth regresses `local_laplacian` and
`lens_blur` on both x86-64 and Apple M5 Max (`PROGRESS.md` Sections 7.6 and
8.2).

______________________________________________________________________

## 2. Diagnosis: The Four Structural Couplings

```mermaid
flowchart TD
    subgraph Coupled["Current Coupled Flow (~46.2K LOC)"]
        A["Analyzer.cpp (2.5K LOC)<br/>Hand-rolled AST visitors + Target/HW<br/>calls Fusion + RecomputeOrStore"] --> FN["FuncNode (~35 ad-hoc flags)<br/>+ 108 TuningConfig thresholds"]
        FN --> C["Candidates / Tiling / Reduction<br/>Subgraph-uniform CPU/GPU templates<br/>+ scattered SME2 / CUDA / Metal checks"]
        FN --> P["Placement.cpp (3.7K LOC)<br/>Re-inspects AST + simulates boxes<br/>+ PTX cp.async / Stack / SplitCone"]
        C --> L["Legality.cpp (1.3K LOC)<br/>2nd loop/footprint simulator"]
        P --> PR["Pruner.cpp (3.5K LOC)<br/>3rd loop/footprint simulator<br/>+ 3rd Roofline cost model"]
        PR --> TS["TournamentSearch.cpp (4.7K LOC)<br/>Legacy + Groups + 15 CEGAR mutators<br/>+ EquivalenceVerifier"]
        FN --> GE["GroupEval.cpp (1.2K LOC)<br/>Duplicates mini Placement/Tiling/SplitCone"]
    end
```

### 2.1 Coupling 1: Procedural Expression Matching & AST Leakage

1. **Hand-rolled AST visitors instead of `libHalide` algebra**:
   - Prior to refactoring, PGAS had zero uses of `IRMatch.h` (`IRMatcher` /
     `expr_match`), `FindIntrinsics.h` (`find_intrinsics`), `Monotonic.h`
     (`is_monotonic`, `derivative_bounds`), or `Solve.h` (`solve_expression`).
   - `Analyzer.cpp` instead implemented bespoke visitors (`match_linear_coord`,
     `extract_ast_phase_periods_and_min_bytes`, `detect_rvar_mux_branch_factor`,
     `analyze_stage_operand_reuse_matrix`) that match brittle syntactic shapes
     and flatten results into ~35 ad-hoc `FuncNode` / `StageAnalysis` /
     `EdgeFootprint` flags.
   - `TensorTiler.cpp` (`is_narrow_matrix_contraction`) inferred matrix/dot
     eligibility from
     `pure_dims >= 2 && !rvars.empty() && min_ast_elem_bytes <= 2` without
     checking whether the reduction is a bilinear multiply-accumulate versus a
     narrow `min`/`max` filter.
2. **AST inspection leaks into scheduling and cut passes**:
   - `Placement.cpp` (`try_upgrade_to_gpu_shared_async`) inspects
     `node.func.definition().values()[0].as<Call>()` to check raw `Call::Image`
     identity wrappers for CUDA `cp.async`.
   - `Fusion.cpp` (`solve_fusion_cuts`) walks `node.func.updates()` LHS `Expr`s
     to detect `spatially_pure_scatter`.
   - `Analyzer.cpp` clears `ef.has_data_dependent_gather = false` in place when
     3D+ producers have 2 affine spatial dimensions, conflating a mathematical
     edge property with a root-cut policy decision.
3. **`analyze_func_graph` embeds target and hardware policy**:
   - Calling `solve_fusion_cuts(target, hw, ...)` and
     `mark_cheaper_to_recompute(target, hw, ...)` inside `analyze_func_graph`
     prevents analyzing a pipeline's intrinsic algebra once and evaluating it
     across multiple targets or hardware profiles.

### 2.2 Coupling 2: Scattered Hardware Checks & Conflated Costs

1. **ISA/backend checks scattered across 12+ files (400+ sites)**:
   - Adding ARM `SME2` touched 7 files (`ScheduleTree`, `Candidates`,
     `Legality`, `Pruner`, `SandboxedRunner`, `ScheduleEmitter`,
     `ScheduleExplainer`) and embedded an inline `st_alu_ops < 12` heuristic in
     `Candidates.cpp`.
   - GPU capabilities are split across `Reduction.cpp`
     (`supports_gpu_atomic_type`), `Helpers.cpp` (`target_supports_gpu_lanes`,
     `shader_vec4_cap`), `Placement.cpp` (`cuda_capability >= 80`), and
     `TensorTiler.cpp` (`cuda_capability >= 75`).
2. **Physical hardware measurements mixed with heuristic weights**:
   - `Fusion`, `Placement`, `Pruner`, and `SurrogateModel` consume
     `HardwareProfile::sustained_dram_bw_gbps` alongside uncalibrated constants,
     forcing `HardwareProfile` to retain a synthetic per-core bandwidth formula
     instead of true measured DRAM bandwidth.

### 2.3 Coupling 3: Duplicated Loop/Footprint Simulators & Roofline Formulas

- **Three loop/footprint simulators** interpret `ScheduleTree` separately:
  `Placement.cpp` (`init_root_tile_box`, `compute_gpu_per_thread_consumer_box`),
  `Legality.cpp` (`footprint_inside_loop`), and `Pruner.cpp`
  (`compute_subgraph_footprints`).
- **Four Roofline cost formulas** estimate overlapping compute/bandwidth terms:
  `RecomputeOrStore.cpp`, `Fusion.cpp`, `Pruner.cpp`, and `SurrogateModel.cpp`.

### 2.4 Coupling 4: Monolithic Search & Subgraph-Uniform Templates

- `CPUCandidateConfig` and `GPUCandidateConfig` apply uniform lattice levels and
  tile sizes across whole subgraphs, blocking heterogeneous per-`Func` and
  per-edge decisions (`local_laplacian`, `lens_blur`).
- `GroupEval.cpp` (`generate_group_structural_candidates`) works per edge/group
  but re-implements custom inline, `ComputeAt`, `StoreAtComputeAt`, `SplitCone`,
  and 4D `(z, c)` slice-pyramid schedule builders separately from `Placement`
  and Phase 4 CEGAR.

______________________________________________________________________

## 3. Decoupling Pillars

```mermaid
flowchart LR
    P1["1. ProgramAlgebra<br/>(Target-free AccessRelation<br/>+ IRMatcher StageAlgebra)"] --> P3
    P2["2. HardwareModel<br/>(ComputeUnitSpecs + MemoryTiers<br/>+ Calibrated CostModelParams)"] --> P3
    P3["3. ScheduleState &amp; Tactics<br/>(Single Footprint/Cost Oracle<br/>+ Primitive &amp; Macro-Tactics)"] --> P4
    P4["4. Modular SearchPipeline<br/>(Analytical / Surrogate /<br/>MemoizedGroup / FullPipeline)"]
```

1. **Simple, Composable, Testable Expression Algebra (`ProgramAlgebra`)**:
   - Canonicalize stage `Expr` copies via
     `find_intrinsics(simplify(unfold_small_lets(e)))`.
   - Summarize edges as **`AccessRelation`s** (`Invariant`, `Affine(p/q)`,
     `Monotone`, `BoundedGather`, `UnboundedGather`) closed under
     **`AccessRelation::compose(R_uv, R_vw)`** (exact algebra of inlining `v`)
     and **`unify(R_1, R_2)`**.
   - Summarize stages via stateless `IRMatcher` + `prove_associativity` +
     `is_monotonic` rules (`OpSpectrum`, `ContractionTrait`, `ScatterTrait`,
     `ScanTrait`, `BranchFoldTrait`), unit-testable in `<1 ms` on standalone
     `Expr`s with zero `Target` or `HardwareProfile` dependencies.
2. **Declarative Hardware Capabilities & Calibrated Costs (`HardwareModel`)**:
   - Separate discrete **`HardwareCapabilities`** (`ComputeUnitSpec`s for SIMD,
     `dotprod`, `SME2`, `MemoryType::Tile` CUDA WMMA / x86 AMX, and future
     matrix units; `AsyncCopySpec`; `supported_atomic_types`), an ordered N-tier
     **`MemoryHierarchy`**, and **`CostModelParams`** (separating true probed
     DRAM bandwidth from explicit AST/compile fusion penalties).
   - Generalize per-ISA schedule fields into a 4-method **`TargetDirective`**
     registry (`apply`, `emit_cpp`, `explain`, `validate_legality`).
3. **Single `ScheduleState` Oracle & Modular Search**:
   - Consolidate loop simulation, LCA dominance, `BoxQueryCache` `box_required`
     queries, `[birth, death]` `GPUShared` liveness intervals, legality, and
     Roofline costing into one `ScheduleState` service.
   - Share one library of `ScheduleOperator` / `ScheduleTactic` plugins across
     seeding, `groups` merges, and Phase 4 CEGAR, backed by `<0.05 ms`
     pre-lowering group-hash memoization in `MemoizedGroupEvaluator`.

______________________________________________________________________

## 4. Comparison of Candidate Architectural Approaches

### Approach 1: Layered Value-Type C++ Pipeline + C++ Tactic Registry

- **Idea**: Refactor in place into 4 strict C++ value-struct layers
  (`ProgramAlgebra -> HardwareModel -> ScheduleState + Tactics -> SearchPipeline`),
  keeping `TuningConfig` JSON strictly for numeric priors/caps.
- **Pros**: 100% idiomatic Halide C++; straightforward `lldb` debugging; safe
  incremental strangler-fig migration; `<1 ms` unit tests per layer.
- **Cons**: Adding new structural tactics requires C++ recompilation; retains
  macro-tactics unless paired with fine-grained primitive rewrites.

### Approach 2: External Data-Driven Rule & Cost DSL (JSON / TableGen)

- **Idea**: Express pattern matchers, hardware mappings, priorities, and
  schedule templates in external JSON/table files interpreted by a C++ engine.
- **Pros**: Zero-recompile hardware/priority tuning; enforces AST decoupling by
  construction; amenable to automated offline parameter sweeps.
- **Cons**: Hits a severe expressiveness cliff on symbolic `Box` queries, LCA
  dominance, coprime stride padding, and `GPUShared` liveness packing; harder to
  debug and validate statically.

### Approach 3: Pure Algebraic Term-Rewriting / Schedule-Algebra Search

- **Idea**: Replace template generators with ~12 primitive verified
  `ScheduleTree -> ScheduleTree` rewrite rules explored directly by MCTS / beam
  search over `Analytical -> Surrogate -> GroupEval` evaluators.
- **Pros**: Reaches arbitrary heterogeneous per-`Func`/per-edge schedules;
  smallest trusted core; clean separation between legality, cost, and search.
- **Cons**: Deep 15–25-step horizons (e.g., multi-warp GPU contractions with
  `cp.async` + `.in().in()` + `compute_with`) waste 30 s compile budgets on
  incomplete intermediate states without macro-tactics.

### Approach 4 (Selected): Target-Free `ProgramAlgebra` + Declarative `HardwareCapabilities` + Two-Level Tactical Rewrites

- **Idea**: Combine target-free `ProgramAlgebra` (`AccessRelation::compose` +
  `IRMatcher`), JSON-serializable `HardwareCapabilities` + `MemoryHierarchy` +
  `CostModelParams`, a single `ScheduleState` oracle, and a **two-level rewrite
  hierarchy** (~12 verified Level-A primitive rewrites composed by ~12
  hardware-parametric Level-B macro-tactics) driven by pre-lowering
  group-memoized search.
- **Pros**: Combines `<1 ms` testable algebra, 1-file future-hardware tactics,
  per-edge expressiveness, fast 30 s convergence, and strangler-fig migration
  safety.
- **Cons**: Requires enforcing a clean compile-time boundary so tactics consume
  only `ProgramAlgebra` + `ScheduleState` rather than raw `Halide::Function`
  ASTs.

| Dimension                                       | Approach 1: Layered C++ | Approach 2: External DSL  | Approach 3: Pure Rewrites | **Approach 4: Algebra + Capabilities + Two-Level Tactics** |
| :---------------------------------------------- | :---------------------: | :-----------------------: | :-----------------------: | :--------------------------------------------------------: |
| **Algebra simplicity & `<1 ms` testability**    |          High           |          Medium           |           High            |  **Very High** (`AccessRelation::compose` + `IRMatcher`)   |
| **Future HW extensibility (WMMA/AMX/SME2/RVV)** |          High           | High (simple) / Low (DMA) |          Medium           |  **Very High** (1 `ComputeUnitSpec` + 1 ~100-LOC Tactic)   |
| **Per-`Func` / per-edge expressiveness**        |         Medium          |        Low–Medium         |         Very High         |   **Very High** (Level-A primitives + group memoization)   |
| **Convergence within 30 s compile budget**      |          High           |           High            |        Low–Medium         | **Very High** (Level-B macro-tactics + $O(1)$ group cache) |
| **Debuggability & `CLAUDE.md` alignment**       |        Very High        |            Low            |        Medium–High        |       **Very High** (plain structs, zero DSL magic)        |
| **Incremental migration safety (`34/34` apps)** |        Very High        |            Low            |            Low            |           **Very High** (strangler-fig refactor)           |
