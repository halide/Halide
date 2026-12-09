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

# Every PGAS source except the worker's main().
PROFILE_GUIDED_PLUGIN_SRCS = \
	$(COMMON_DIR)/ASLog.cpp \
	$(filter-out $(SRC)/worker_main.cpp, $(sort $(wildcard $(SRC)/*.cpp)))

# The subset the worker needs (pgas_worker_core in CMakeLists.txt).
PROFILE_GUIDED_WORKER_SRCS = \
	$(COMMON_DIR)/ASLog.cpp \
	$(SRC)/AlgebraUtils.cpp \
	$(SRC)/Analyzer.cpp \
	$(SRC)/CandidateRunner.cpp \
	$(SRC)/FuncQueries.cpp \
	$(SRC)/Fusion.cpp \
	$(SRC)/GuardSynthesizer.cpp \
	$(SRC)/HardwareModel.cpp \
	$(SRC)/HardwareProfile.cpp \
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
