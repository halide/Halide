##
# Build rules for the ProfileGuided (PGAS) autoscheduler plugin and worker
##

# PGAS sources are compiled once into two object libraries and linked into the plugin, the
# out-of-process worker, and the tests. `pgas_worker_core` is the subset the worker needs to load
# a pipeline, apply a ScheduleTree, and run it; `pgas_core` is the rest of the search.
add_library(
    pgas_worker_core
    OBJECT
    AlgebraUtils.cpp
    Analyzer.cpp
    CandidateRunner.cpp
    FuncQueries.cpp
    Fusion.cpp
    GuardSynthesizer.cpp
    HardwareModel.cpp
    HardwareProfile.cpp
    JsonParser.cpp
    Options.cpp
    PipelineIO.cpp
    ProcessUtil.cpp
    ProgramAlgebra.cpp
    RecomputeOrStore.cpp
    ScheduleIRUtils.cpp
    ScheduleTree.cpp
    TuningConfig.cpp
    VirtualNodes.cpp
    WorkerRequest.cpp
)

add_library(
    pgas_core
    OBJECT
    CandidateRanking.cpp
    Candidates.cpp
    DecisionLog.cpp
    EquivalenceVerifier.cpp
    EvaluationDispatch.cpp
    GroupEval.cpp
    GroupExperiments.cpp
    HardwareCalibration.cpp
    IsoSearch.cpp
    Legality.cpp
    Placement.cpp
    PrimitiveRewrites.cpp
    ProxyTrace.cpp
    Pruner.cpp
    PrunerCapacityRules.cpp
    PrunerFootprint.cpp
    PrunerRoofline.cpp
    Reduction.cpp
    RemoteHook.cpp
    ScheduleCache.cpp
    ScheduleEmitter.cpp
    ScheduleExplainer.cpp
    ScheduleState.cpp
    SearchDriver.cpp
    SearchPipeline.cpp
    Sha256Hasher.cpp
    SurrogateModel.cpp
    Tactics.cpp
    TensorTiler.cpp
    Tiling.cpp
    TlbRepair.cpp
    WorkModel.cpp
    WorkerPool.cpp
)

foreach (lib IN ITEMS pgas_worker_core pgas_core)
    # Compile exactly as add_autoscheduler() compiles plugin sources, since these objects end up
    # in the plugin. On MSVC, Halide_EXPORTS makes HALIDE_EXPORT expand to dllexport here, so the
    # worker and the tests that link these objects reference libHalide the same way the plugin does.
    target_compile_definitions(${lib} PRIVATE Halide_EXPORTS)
    target_include_directories(${lib} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(${lib} PUBLIC Halide::Plugin Halide::Tools)
    set_target_properties(${lib} PROPERTIES POSITION_INDEPENDENT_CODE ON)
    set_halide_compiler_warnings(${lib})
endforeach ()

add_autoscheduler(NAME ProfileGuided SOURCES ProfileGuided.cpp)
target_link_libraries(Halide_ProfileGuided PRIVATE pgas_worker_core pgas_core)

add_executable(halide_profile_guided_worker worker_main.cpp)
target_link_libraries(halide_profile_guided_worker PRIVATE pgas_worker_core)

add_dependencies(Halide_ProfileGuided halide_profile_guided_worker)
