##
# Build rules for the ProfileGuided (PGAS) autoscheduler plugin and worker
##

# PGAS sources are compiled once into two object libraries and linked into the plugin, the
# out-of-process worker, and the tests. `pgas_worker_core` is the subset the worker needs to load
# a pipeline, apply a ScheduleTree, and run it; `pgas_core` is the rest of the search.
add_library(
    pgas_worker_core OBJECT
    Config.cpp
    analysis/Algebra.cpp
    analysis/Analyzer.cpp
    analysis/Dataflow.cpp
    analysis/Fusion.cpp
    analysis/Recompute.cpp
    hardware/Model.cpp
    hardware/Profile.cpp
    runner/Bindings.cpp
    runner/Process.cpp
    runner/Protocol.cpp
    runner/Runner.cpp
    schedule/Directives.cpp
    schedule/Guards.cpp
    schedule/Schedule.cpp
    schedule/Staging.cpp
    util/Json.cpp
)

add_library(
    pgas_core OBJECT
    analysis/ProxyTrace.cpp
    estimates/Estimates.cpp
    estimates/Footprint.cpp
    estimates/Roofline.cpp
    hardware/Calibration.cpp
    proposals/Builders.cpp
    proposals/ExecutionProposals.cpp
    proposals/FusionProposals.cpp
    proposals/LoopProposals.cpp
    proposals/PlacementProposals.cpp
    proposals/Proposals.cpp
    proposals/PyramidProposals.cpp
    proposals/ReductionProposals.cpp
    proposals/SplitProposals.cpp
    proposals/StagingProposals.cpp
    runner/Dispatch.cpp
    runner/RemoteHook.cpp
    runner/WorkerPool.cpp
    schedule/Cache.cpp
    schedule/Emitter.cpp
    schedule/Explainer.cpp
    schedule/Simulation.cpp
    search/Capacity.cpp
    search/Diagnostics.cpp
    search/FusionGroups.cpp
    search/Pruner.cpp
    search/Search.cpp
    search/Surrogate.cpp
    search/Verifier.cpp
    synthesis/Candidates.cpp
    synthesis/Legalize.cpp
    synthesis/Reduction.cpp
    synthesis/ReductionCPU.cpp
    synthesis/ReductionGPU.cpp
    synthesis/Rewrites.cpp
    synthesis/StorageGPU.cpp
    synthesis/TensorTiler.cpp
    synthesis/Tiling.cpp
    synthesis/TilingCPU.cpp
    synthesis/TilingGPU.cpp
    tactics/BeamSearch.cpp
    tactics/FuseSubgraph.cpp
    tactics/ParallelizeReduction.cpp
    tactics/PlaceFunc.cpp
    tactics/ReorderStorage.cpp
    tactics/SchedulePyramid.cpp
    tactics/SplitConsumers.cpp
    tactics/StageOperand.cpp
    tactics/TacticSupport.cpp
    tactics/Tactics.cpp
    tactics/TileReduction.cpp
    tactics/TuneExecution.cpp
    tactics/TuneLoops.cpp
    util/Sha256.cpp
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

add_executable(halide_profile_guided_worker runner/worker_main.cpp)
target_link_libraries(halide_profile_guided_worker PRIVATE pgas_worker_core)

add_dependencies(Halide_ProfileGuided halide_profile_guided_worker)
