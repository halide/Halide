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
PROFILE_GUIDED_SUBDIRS = util hardware analysis estimates schedule synthesis proposals tactics runner search
PROFILE_GUIDED_PLUGIN_SRCS = \
	$(COMMON_DIR)/ASLog.cpp \
	$(filter-out $(SRC)/runner/worker_main.cpp, \
		$(sort $(wildcard $(SRC)/*.cpp) \
			$(foreach d,$(PROFILE_GUIDED_SUBDIRS),$(wildcard $(SRC)/$(d)/*.cpp))))

# The subset the worker needs (pgas_worker_core in CMakeLists.txt).
PROFILE_GUIDED_WORKER_SRCS = \
	$(COMMON_DIR)/ASLog.cpp \
	$(SRC)/Config.cpp \
	$(SRC)/analysis/Algebra.cpp \
	$(SRC)/analysis/Analyzer.cpp \
	$(SRC)/analysis/Dataflow.cpp \
	$(SRC)/analysis/Fusion.cpp \
	$(SRC)/analysis/Recompute.cpp \
	$(SRC)/hardware/Model.cpp \
	$(SRC)/hardware/Profile.cpp \
	$(SRC)/schedule/Directives.cpp \
	$(SRC)/schedule/Guards.cpp \
	$(SRC)/schedule/Schedule.cpp \
	$(SRC)/schedule/Staging.cpp \
	$(SRC)/runner/Bindings.cpp \
	$(SRC)/runner/Process.cpp \
	$(SRC)/runner/Protocol.cpp \
	$(SRC)/runner/Runner.cpp \
	$(SRC)/runner/worker_main.cpp \
	$(SRC)/util/Json.cpp

$(BIN)/libautoschedule_profileguided.$(PLUGIN_EXT): $(PROFILE_GUIDED_PLUGIN_SRCS) | $(LIB_HALIDE)
	@mkdir -p $(@D)
	$(CXX) -shared $(USE_EXPORT_DYNAMIC) -fPIC -fvisibility=hidden -fvisibility-inlines-hidden $(CXXFLAGS) $(OPTIMIZE) $^ -o $@ $(HALIDE_RPATH_FOR_LIB)

$(BIN)/halide_profile_guided_worker: $(PROFILE_GUIDED_WORKER_SRCS) | $(LIB_HALIDE)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(OPTIMIZE) $^ $(LIBHALIDE_LDFLAGS) -o $@ $(HALIDE_RPATH_FOR_BIN)
