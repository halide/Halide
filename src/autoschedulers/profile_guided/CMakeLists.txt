##
# Build rules for the ProfileGuided (PGAS) autoscheduler plugin and worker
##

add_autoscheduler(
    NAME ProfileGuided
    SOURCES
    AlgebraUtils.cpp
    Analyzer.cpp
    CandidateRanking.cpp
    Candidates.cpp
    DecisionLog.cpp
    EquivalenceVerifier.cpp
    Fusion.cpp
    GroupEval.cpp
    GroupExperiments.cpp
    GuardSynthesizer.cpp
    HardwareCalibration.cpp
    HardwareModel.cpp
    HardwareProfile.cpp
    Helpers.cpp
    IsoSearch.cpp
    JsonParser.cpp
    Legality.cpp
    Options.cpp
    PipelineIO.cpp
    Placement.cpp
    PrimitiveRewrites.cpp
    ProfileGuided.cpp
    ProgramAlgebra.cpp
    ProxyTrace.cpp
    Pruner.cpp
    PrunerCapacityRules.cpp
    PrunerFootprint.cpp
    PrunerRoofline.cpp
    RecomputeOrStore.cpp
    Reduction.cpp
    RemoteHook.cpp
    SandboxedRunner.cpp
    ScheduleCache.cpp
    ScheduleEmitter.cpp
    ScheduleExplainer.cpp
    ScheduleIRUtils.cpp
    ScheduleState.cpp
    ScheduleTree.cpp
    SearchDriver.cpp
    SearchPipeline.cpp
    Sha256Hasher.cpp
    SurrogateModel.cpp
    Tactics.cpp
    TensorTiler.cpp
    Tiling.cpp
    TlbRepair.cpp
    TuningConfig.cpp
    VirtualNodes.cpp
    WorkModel.cpp
    WorkerPool.cpp
)

target_include_directories(
    Halide_ProfileGuided
    PRIVATE
    "${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided"
    "${Halide_SOURCE_DIR}/tools"
)

add_executable(
    halide_profile_guided_worker
    AlgebraUtils.cpp
    Analyzer.cpp
    Fusion.cpp
    GuardSynthesizer.cpp
    HardwareModel.cpp
    HardwareProfile.cpp
    Helpers.cpp
    JsonParser.cpp
    Options.cpp
    PipelineIO.cpp
    ProgramAlgebra.cpp
    RecomputeOrStore.cpp
    RemoteHook.cpp
    SandboxedRunner.cpp
    ScheduleIRUtils.cpp
    ScheduleTree.cpp
    Sha256Hasher.cpp
    TuningConfig.cpp
    VirtualNodes.cpp
    WorkerPool.cpp
    worker_main.cpp
)

target_include_directories(
    halide_profile_guided_worker
    PRIVATE
    "${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided"
    "${Halide_SOURCE_DIR}/tools"
)

target_link_libraries(halide_profile_guided_worker PRIVATE Halide::Plugin)

add_dependencies(Halide_ProfileGuided halide_profile_guided_worker)
