##
# Tests for the ProfileGuided (PGAS) autoscheduler
##

# 1. AOT Generator + RunGen integration test
add_halide_generator(pgas_demo.generator SOURCES demo_generator.cpp)

add_halide_library(
    pgas_demo
    FROM pgas_demo.generator
    GENERATOR pgas_demo
    TARGETS cmake
    AUTOSCHEDULER Halide::ProfileGuided
    PARAMS autoscheduler.budget_sec=15 autoscheduler.num_candidates=6 autoscheduler.profile_runs=2
    SCHEDULE PGAS_DEMO_SCHEDULE_FILE
    REGISTRATION PGAS_DEMO_REGISTRATION_FILE
)

add_executable(profile_guided_demo_rungen ${PGAS_DEMO_REGISTRATION_FILE})
target_link_libraries(profile_guided_demo_rungen PRIVATE pgas_demo Halide::RunGenMain)

add_halide_test(
    profile_guided_demo_rungen
    COMMAND
        profile_guided_demo_rungen --benchmarks=all --benchmark_min_time=0.2 --estimate_all --success
    GROUPS profile_guided autoschedulers_cpu multithreaded
)

# 2. Live .schedule.h C++ round-trip test (compiles the emitted schedule header)
add_halide_generator(
    pgas_demo_roundtrip.generator
    SOURCES schedule_roundtrip_generator.cpp "${PGAS_DEMO_SCHEDULE_FILE}"
)
if (TARGET pgas_demo_roundtrip.generator)
    target_include_directories(pgas_demo_roundtrip.generator PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    add_dependencies(pgas_demo_roundtrip.generator pgas_demo.update)
endif ()

add_halide_library(
    pgas_demo_roundtrip
    FROM pgas_demo_roundtrip.generator
    GENERATOR pgas_demo_roundtrip
    TARGETS cmake
    REGISTRATION PGAS_DEMO_ROUNDTRIP_REGISTRATION_FILE
)

add_executable(profile_guided_roundtrip_rungen ${PGAS_DEMO_ROUNDTRIP_REGISTRATION_FILE})
target_link_libraries(
    profile_guided_roundtrip_rungen
    PRIVATE pgas_demo_roundtrip Halide::RunGenMain
)

add_halide_test(
    profile_guided_roundtrip_rungen
    COMMAND
        profile_guided_roundtrip_rungen --benchmarks=all --benchmark_min_time=0.2 --estimate_all
        --success
    GROUPS profile_guided autoschedulers_cpu multithreaded
)

# 3. Direct unit tests of PGAS subsystems
# Every PGAS source except the plugin entry point and the worker main.
set(PGAS_INTERNAL_SOURCES
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/AlgebraUtils.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Analyzer.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/CandidateRanking.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/CandidateRunner.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Candidates.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/DecisionLog.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/EquivalenceVerifier.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/EvaluationDispatch.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Fusion.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/GroupEval.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/GroupExperiments.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/GuardSynthesizer.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/HardwareCalibration.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/HardwareModel.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/HardwareProfile.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Helpers.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/IsoSearch.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/JsonParser.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Legality.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Options.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/PipelineIO.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Placement.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/PrimitiveRewrites.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/ProcessUtil.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/ProgramAlgebra.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/ProxyTrace.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Pruner.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/PrunerCapacityRules.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/PrunerFootprint.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/PrunerRoofline.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/RecomputeOrStore.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Reduction.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/RemoteHook.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/ScheduleCache.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/ScheduleEmitter.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/ScheduleExplainer.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/ScheduleIRUtils.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/ScheduleState.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/ScheduleTree.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/SearchDriver.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/SearchPipeline.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Sha256Hasher.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/SurrogateModel.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Tactics.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/TensorTiler.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Tiling.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/TlbRepair.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/TuningConfig.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/VirtualNodes.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/WorkModel.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/WorkerPool.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/WorkerRequest.cpp
)

add_library(profile_guided_internal OBJECT ${PGAS_INTERNAL_SOURCES})
target_include_directories(
    profile_guided_internal
    PUBLIC ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided
)
target_link_libraries(profile_guided_internal PUBLIC Halide::Plugin Halide::Tools)
set_halide_compiler_warnings(profile_guided_internal)

add_executable(profile_guided_test_units test_units.cpp)
target_link_libraries(profile_guided_test_units PRIVATE profile_guided_internal)

add_halide_test(profile_guided_test_units GROUPS profile_guided autoschedulers_cpu)

# 4. End-to-end plugin loading, worker/in-process sandboxing, cache replay & motif equivalence test
add_executable(profile_guided_test_end_to_end test_end_to_end.cpp)
target_link_libraries(
    profile_guided_test_end_to_end
    PRIVATE Halide::Halide Halide::Tools ${CMAKE_DL_LIBS}
)
add_dependencies(profile_guided_test_end_to_end Halide_ProfileGuided halide_profile_guided_worker)

add_halide_test(
    profile_guided_test_end_to_end
    COMMAND profile_guided_test_end_to_end $<TARGET_FILE:Halide_ProfileGuided>
    GROUPS profile_guided autoschedulers_cpu multithreaded
)

# 5. Property-based randomized 1D-5D FuncGraph fuzzer & metamorphic equivalence test
add_executable(
    profile_guided_test_fuzz
    test_fuzz.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/AlgebraUtils.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Analyzer.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/CandidateRanking.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Candidates.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Fusion.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/GuardSynthesizer.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/HardwareModel.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/HardwareProfile.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Helpers.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/IsoSearch.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/JsonParser.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Legality.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Options.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/PipelineIO.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Placement.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/PrimitiveRewrites.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/ProgramAlgebra.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/ProxyTrace.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Pruner.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/PrunerCapacityRules.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/PrunerFootprint.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/PrunerRoofline.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/RecomputeOrStore.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Reduction.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/ScheduleIRUtils.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/ScheduleState.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/ScheduleTree.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Sha256Hasher.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Tactics.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/TensorTiler.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/Tiling.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/TlbRepair.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/TuningConfig.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/VirtualNodes.cpp
    ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/WorkModel.cpp
)
target_include_directories(
    profile_guided_test_fuzz
    PRIVATE ${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided
)
target_link_libraries(profile_guided_test_fuzz PRIVATE Halide::Plugin)

add_halide_test(profile_guided_test_fuzz GROUPS profile_guided autoschedulers_cpu multithreaded)

# 6. Multi-backend GPU codegen (CUDA, Metal, Vulkan, D3D12Compute, OpenCL, WebGPU) & live GPU test
add_executable(profile_guided_test_gpu test_gpu.cpp)
target_link_libraries(profile_guided_test_gpu PRIVATE Halide::Halide Halide::Tools ${CMAKE_DL_LIBS})
add_dependencies(profile_guided_test_gpu Halide_ProfileGuided halide_profile_guided_worker)

add_halide_test(
    profile_guided_test_gpu
    COMMAND profile_guided_test_gpu $<TARGET_FILE:Halide_ProfileGuided>
    GROUPS profile_guided autoschedulers_cpu autoschedulers_gpu multithreaded
)

# 7. Python bindings test (full, JSON schedule_in/schedule_out replay, partial, and refine modes)
if (WITH_PYTHON_BINDINGS)
    if (Halide_TARGET MATCHES "webgpu")
        message(WARNING "profile_guided_test_py is not supported with WebGPU.")
    else ()
        find_package(Python 3.12 REQUIRED COMPONENTS Interpreter Development.Module)

        add_test(
            NAME profile_guided_test_py
            COMMAND
                ${Halide_PYTHON_LAUNCHER} "$<TARGET_FILE:Python::Interpreter>"
                "${CMAKE_CURRENT_SOURCE_DIR}/test.py" $<TARGET_FILE:Halide_ProfileGuided>
        )

        set(PGAS_PYTHONPATH "$<PATH:NORMAL_PATH,$<TARGET_FILE_DIR:Halide::Python>/..>")
        list(TRANSFORM PGAS_PYTHONPATH PREPEND "PYTHONPATH=path_list_prepend:")

        set_tests_properties(
            profile_guided_test_py
            PROPERTIES
            DEPENDS profile_guided_test_end_to_end
            LABELS "profile_guided;autoschedulers_cpu;autoschedulers_gpu;python"
            ENVIRONMENT_MODIFICATION "${PGAS_PYTHONPATH}"
        )
    endif ()
endif ()

# 8. Golden snapshots of the deterministic (timer-free) phases: analysis, candidate enumeration,
#    pruning/ranking, analytical seeding, and tactic proposals. PGAS_UPDATE_GOLDEN=1 rewrites them.
add_executable(profile_guided_test_golden test_golden.cpp)
target_compile_definitions(
    profile_guided_test_golden
    PRIVATE
    PGAS_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/golden"
    PGAS_SOURCE_DIR="${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided"
)
target_link_libraries(profile_guided_test_golden PRIVATE profile_guided_internal)

add_halide_test(profile_guided_test_golden GROUPS profile_guided golden autoschedulers_cpu)

# 9. Emitted .schedule.h round trip across fixtures and targets: pgas_roundtrip_emit writes one
#    schedule header per case (virtual nodes, rfactor, GPU, target directives, ...), and the test
#    checks that each lowers identically to applying the same ScheduleTree in-process.
add_executable(pgas_roundtrip_emit roundtrip_emit.cpp)
target_link_libraries(pgas_roundtrip_emit PRIVATE profile_guided_internal)

set(PGAS_RT_DIR "${CMAKE_CURRENT_BINARY_DIR}/schedule_roundtrip")
set(PGAS_GOLDEN_HW_PROFILES
    "${CMAKE_CURRENT_SOURCE_DIR}/golden/hw/cuda_sm80.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/golden/hw/x86_64_linux_avx2.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/golden/hw/x86_64_linux_spr.json"
    "${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/targets/apple_m5_max.json"
    "${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided/targets/apple_m5_max_metal.json"
)
add_custom_command(
    OUTPUT "${PGAS_RT_DIR}/pgas_rt_all.h"
    COMMAND
        pgas_roundtrip_emit "${PGAS_RT_DIR}" "${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided"
        "${CMAKE_CURRENT_SOURCE_DIR}/golden"
    DEPENDS pgas_roundtrip_emit ${PGAS_GOLDEN_HW_PROFILES}
    VERBATIM
)

add_executable(
    profile_guided_test_schedule_roundtrip
    test_schedule_roundtrip.cpp
    "${PGAS_RT_DIR}/pgas_rt_all.h"
)
target_include_directories(profile_guided_test_schedule_roundtrip PRIVATE "${PGAS_RT_DIR}")
target_compile_definitions(
    profile_guided_test_schedule_roundtrip
    PRIVATE
    PGAS_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/golden"
    PGAS_SOURCE_DIR="${Halide_SOURCE_DIR}/src/autoschedulers/profile_guided"
)
target_link_libraries(profile_guided_test_schedule_roundtrip PRIVATE profile_guided_internal)

add_halide_test(profile_guided_test_schedule_roundtrip GROUPS profile_guided autoschedulers_cpu)
