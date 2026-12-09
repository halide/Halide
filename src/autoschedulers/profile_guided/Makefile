THIS_MAKEFILE = $(realpath $(filter %Makefile, $(MAKEFILE_LIST)))
SRC = $(strip $(shell dirname $(THIS_MAKEFILE)))
HALIDE_ROOT = $(realpath $(SRC)/../../../)
COMMON_DIR = $(realpath $(SRC)/../common/)

HALIDE_DISTRIB_PATH ?= $(HALIDE_ROOT)/distrib
AUTOSCHEDULER =
include $(HALIDE_ROOT)/apps/support/Makefile.inc

ifeq ($(UNAME), Darwin)
HALIDE_RPATH_FOR_BIN = '-Wl,-rpath,@executable_path/../lib'
HALIDE_RPATH_FOR_LIB += '-Wl,-rpath,@loader_path'
else
HALIDE_RPATH_FOR_BIN = '-Wl,-rpath,$$ORIGIN/../lib'
HALIDE_RPATH_FOR_LIB += '-Wl,-rpath,$$ORIGIN'
endif

CXXFLAGS += -I$(COMMON_DIR) -I$(SRC) -I$(HALIDE_ROOT)/tools

PROFILE_GUIDED_PLUGIN_SRCS = \
	$(COMMON_DIR)/ASLog.cpp \
	$(SRC)/AlgebraUtils.cpp \
	$(SRC)/Analyzer.cpp \
	$(SRC)/CandidateRanking.cpp \
	$(SRC)/CandidateRunner.cpp \
	$(SRC)/Candidates.cpp \
	$(SRC)/DecisionLog.cpp \
	$(SRC)/EquivalenceVerifier.cpp \
	$(SRC)/EvaluationDispatch.cpp \
	$(SRC)/Fusion.cpp \
	$(SRC)/GroupEval.cpp \
	$(SRC)/GroupExperiments.cpp \
	$(SRC)/GuardSynthesizer.cpp \
	$(SRC)/HardwareCalibration.cpp \
	$(SRC)/HardwareModel.cpp \
	$(SRC)/HardwareProfile.cpp \
	$(SRC)/Helpers.cpp \
	$(SRC)/IsoSearch.cpp \
	$(SRC)/JsonParser.cpp \
	$(SRC)/Legality.cpp \
	$(SRC)/Options.cpp \
	$(SRC)/PipelineIO.cpp \
	$(SRC)/Placement.cpp \
	$(SRC)/PrimitiveRewrites.cpp \
	$(SRC)/ProcessUtil.cpp \
	$(SRC)/ProfileGuided.cpp \
	$(SRC)/ProgramAlgebra.cpp \
	$(SRC)/ProxyTrace.cpp \
	$(SRC)/Pruner.cpp \
	$(SRC)/PrunerCapacityRules.cpp \
	$(SRC)/PrunerFootprint.cpp \
	$(SRC)/PrunerRoofline.cpp \
	$(SRC)/RecomputeOrStore.cpp \
	$(SRC)/Reduction.cpp \
	$(SRC)/RemoteHook.cpp \
	$(SRC)/ScheduleCache.cpp \
	$(SRC)/ScheduleEmitter.cpp \
	$(SRC)/ScheduleExplainer.cpp \
	$(SRC)/ScheduleIRUtils.cpp \
	$(SRC)/ScheduleState.cpp \
	$(SRC)/ScheduleTree.cpp \
	$(SRC)/SearchDriver.cpp \
	$(SRC)/SearchPipeline.cpp \
	$(SRC)/Sha256Hasher.cpp \
	$(SRC)/SurrogateModel.cpp \
	$(SRC)/Tactics.cpp \
	$(SRC)/TensorTiler.cpp \
	$(SRC)/Tiling.cpp \
	$(SRC)/TlbRepair.cpp \
	$(SRC)/TuningConfig.cpp \
	$(SRC)/VirtualNodes.cpp \
	$(SRC)/WorkModel.cpp \
	$(SRC)/WorkerPool.cpp \
	$(SRC)/WorkerRequest.cpp

PROFILE_GUIDED_WORKER_SRCS = \
	$(COMMON_DIR)/ASLog.cpp \
	$(SRC)/AlgebraUtils.cpp \
	$(SRC)/Analyzer.cpp \
	$(SRC)/CandidateRunner.cpp \
	$(SRC)/Fusion.cpp \
	$(SRC)/GuardSynthesizer.cpp \
	$(SRC)/HardwareModel.cpp \
	$(SRC)/HardwareProfile.cpp \
	$(SRC)/Helpers.cpp \
	$(SRC)/JsonParser.cpp \
	$(SRC)/Options.cpp \
	$(SRC)/PipelineIO.cpp \
	$(SRC)/ProcessUtil.cpp \
	$(SRC)/ProgramAlgebra.cpp \
	$(SRC)/RecomputeOrStore.cpp \
	$(SRC)/ScheduleIRUtils.cpp \
	$(SRC)/ScheduleTree.cpp \
	$(SRC)/TuningConfig.cpp \
	$(SRC)/VirtualNodes.cpp \
	$(SRC)/WorkerRequest.cpp \
	$(SRC)/worker_main.cpp

$(BIN)/libautoschedule_profileguided.$(PLUGIN_EXT): $(PROFILE_GUIDED_PLUGIN_SRCS) | $(LIB_HALIDE)
	@mkdir -p $(@D)
	$(CXX) -shared $(USE_EXPORT_DYNAMIC) -fPIC -fvisibility=hidden -fvisibility-inlines-hidden $(CXXFLAGS) $(OPTIMIZE) $^ -o $@ $(HALIDE_RPATH_FOR_LIB)

$(BIN)/halide_profile_guided_worker: $(PROFILE_GUIDED_WORKER_SRCS) | $(LIB_HALIDE)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(OPTIMIZE) $^ $(LIBHALIDE_LDFLAGS) -o $@ $(HALIDE_RPATH_FOR_BIN)
