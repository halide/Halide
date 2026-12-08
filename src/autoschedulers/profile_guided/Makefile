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
	$(SRC)/AnalyticalPruner.cpp \
	$(SRC)/DAGAnalyzer.cpp \
	$(SRC)/FusionDP.cpp \
	$(SRC)/GuardSynthesizer.cpp \
	$(SRC)/GroupEval.cpp \
	$(SRC)/HardwareProfile.cpp \
	$(SRC)/IsoSearch.cpp \
	$(SRC)/JsonParser.cpp \
	$(SRC)/DecisionLog.cpp \
	$(SRC)/Options.cpp \
	$(SRC)/ProfileGuided.cpp \
	$(SRC)/RecomputeOrStore.cpp \
	$(SRC)/TuningConfig.cpp \
	$(SRC)/RemoteHook.cpp \
	$(SRC)/RuleGenerator.cpp \
	$(SRC)/RuleHelpers.cpp \
	$(SRC)/RuleLegality.cpp \
	$(SRC)/RulePlacement.cpp \
	$(SRC)/RuleReduction.cpp \
	$(SRC)/RuleTiling.cpp \
	$(SRC)/SandboxedRunner.cpp \
	$(SRC)/ScheduleCache.cpp \
	$(SRC)/ScheduleEmitter.cpp \
	$(SRC)/ScheduleExplainer.cpp \
	$(SRC)/ScheduleGraph.cpp \
	$(SRC)/ScheduleTree.cpp \
	$(SRC)/Sha256Hasher.cpp \
	$(SRC)/SurrogateModel.cpp \
	$(SRC)/TensorTiler.cpp \
	$(SRC)/TournamentSearch.cpp \
	$(SRC)/TraceAnalyzer.cpp \
	$(SRC)/WorkModel.cpp \
	$(SRC)/WorkerPool.cpp

PROFILE_GUIDED_WORKER_SRCS = \
	$(COMMON_DIR)/ASLog.cpp \
	$(SRC)/DAGAnalyzer.cpp \
	$(SRC)/FusionDP.cpp \
	$(SRC)/GuardSynthesizer.cpp \
	$(SRC)/HardwareProfile.cpp \
	$(SRC)/JsonParser.cpp \
	$(SRC)/Options.cpp \
	$(SRC)/RecomputeOrStore.cpp \
	$(SRC)/TuningConfig.cpp \
	$(SRC)/RemoteHook.cpp \
	$(SRC)/RuleHelpers.cpp \
	$(SRC)/SandboxedRunner.cpp \
	$(SRC)/ScheduleGraph.cpp \
	$(SRC)/ScheduleTree.cpp \
	$(SRC)/Sha256Hasher.cpp \
	$(SRC)/TraceAnalyzer.cpp \
	$(SRC)/WorkerPool.cpp \
	$(SRC)/worker_main.cpp

$(BIN)/libautoschedule_profileguided.$(PLUGIN_EXT): $(PROFILE_GUIDED_PLUGIN_SRCS) | $(LIB_HALIDE)
	@mkdir -p $(@D)
	$(CXX) -shared $(USE_EXPORT_DYNAMIC) -fPIC -fvisibility=hidden -fvisibility-inlines-hidden $(CXXFLAGS) $(OPTIMIZE) $^ -o $@ $(HALIDE_RPATH_FOR_LIB)

$(BIN)/halide_profile_guided_worker: $(PROFILE_GUIDED_WORKER_SRCS) | $(LIB_HALIDE)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(OPTIMIZE) $^ $(LIBHALIDE_LDFLAGS) -o $@ $(HALIDE_RPATH_FOR_BIN)
