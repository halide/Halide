##
# Build rules for the ProfileGuided (PGAS) autoscheduler plugin and worker
##

add_autoscheduler(
    NAME ProfileGuided
    SOURCES
    AlgebraUtils.cpp
    Analyzer.cpp
    CandidateRunner.cpp
    Candidates.cpp
    DecisionLog.cpp
    EquivalenceVerifier.cpp
    EvaluationDispatch.cpp
    Fusion.cpp
    GroupEval.cpp
    GuardSynthesizer.cpp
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
    ProcessUtil.cpp
    ProfileGuided.cpp
    ProgramAlgebra.cpp
    ProxyTrace.cpp
    Pruner.cpp
    RecomputeOrStore.cpp
    Reduction.cpp
    RemoteHook.cpp
    ScheduleCache.cpp
    ScheduleEmitter.cpp
    ScheduleExplainer.cpp
    ScheduleGraph.cpp
    ScheduleState.cpp
    ScheduleTree.cpp
    SearchPipeline.cpp
    Sha256Hasher.cpp
    SurrogateModel.cpp
    Tactics.cpp
    TensorTiler.cpp
    Tiling.cpp
    TournamentSearch.cpp
    TuningConfig.cpp
    WorkModel.cpp
    WorkerPool.cpp
    WorkerRequest.cpp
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
    CandidateRunner.cpp
    Fusion.cpp
    GuardSynthesizer.cpp
    HardwareModel.cpp
    HardwareProfile.cpp
    Helpers.cpp
    JsonParser.cpp
    Options.cpp
    PipelineIO.cpp
    ProcessUtil.cpp
    ProgramAlgebra.cpp
    RecomputeOrStore.cpp
    ScheduleGraph.cpp
    ScheduleTree.cpp
    TuningConfig.cpp
    WorkerRequest.cpp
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
