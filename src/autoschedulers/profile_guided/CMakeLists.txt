##
# Build rules for the ProfileGuided (PGAS) autoscheduler plugin and worker
##

add_autoscheduler(
    NAME ProfileGuided
    SOURCES
    AnalyticalPruner.cpp
    DAGAnalyzer.cpp
    FusionDP.cpp
    GuardSynthesizer.cpp
    GroupEval.cpp
    HardwareProfile.cpp
    IsoSearch.cpp
    JsonParser.cpp
    DecisionLog.cpp
    Options.cpp
    ProfileGuided.cpp
    RecomputeOrStore.cpp
    TuningConfig.cpp
    RemoteHook.cpp
    RuleGenerator.cpp
    RuleHelpers.cpp
    RuleLegality.cpp
    RulePlacement.cpp
    RuleReduction.cpp
    RuleTiling.cpp
    SandboxedRunner.cpp
    ScheduleCache.cpp
    ScheduleEmitter.cpp
    ScheduleExplainer.cpp
    ScheduleGraph.cpp
    ScheduleTree.cpp
    Sha256Hasher.cpp
    SurrogateModel.cpp
    TensorTiler.cpp
    TournamentSearch.cpp
    TraceAnalyzer.cpp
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
    DAGAnalyzer.cpp
    FusionDP.cpp
    GuardSynthesizer.cpp
    HardwareProfile.cpp
    JsonParser.cpp
    Options.cpp
    RecomputeOrStore.cpp
    TuningConfig.cpp
    RemoteHook.cpp
    RuleHelpers.cpp
    SandboxedRunner.cpp
    ScheduleGraph.cpp
    ScheduleTree.cpp
    Sha256Hasher.cpp
    TraceAnalyzer.cpp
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
