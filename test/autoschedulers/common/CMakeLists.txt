# When test/ is built standalone against an installed Halide package, recreate
# the internal Halide::ASLog and Halide::Plugin helper targets locally from the
# Halide source tree so autoscheduler internal unit tests can link against them.
if (NOT TARGET Halide::Plugin)
    set(_as_common_dir "${Halide_SOURCE_DIR}/src/autoschedulers/common")

    add_library(Halide_ASLog STATIC)
    add_library(Halide::ASLog ALIAS Halide_ASLog)
    target_sources(
        Halide_ASLog
        PRIVATE "${_as_common_dir}/ASLog.cpp"
        PUBLIC
        FILE_SET HEADERS BASE_DIRS "${_as_common_dir}" FILES "${_as_common_dir}/ASLog.h"
    )
    set_property(TARGET Halide_ASLog PROPERTY POSITION_INDEPENDENT_CODE YES)

    add_library(Halide_Plugin INTERFACE)
    add_library(Halide::Plugin ALIAS Halide_Plugin)
    target_sources(
        Halide_Plugin
        INTERFACE
        FILE_SET HEADERS
        BASE_DIRS "${_as_common_dir}"
        FILES
        "${_as_common_dir}/HalidePlugin.h"
        "${_as_common_dir}/ParamParser.h"
        "${_as_common_dir}/cmdline.h"
        "${_as_common_dir}/PerfectHashMap.h"
    )
    target_link_libraries(Halide_Plugin INTERFACE Halide::Halide Halide::ASLog)
endif ()

# test_perfect_hash_map (moved from src/autoschedulers/common)

add_executable(test_perfect_hash_map test_perfect_hash_map.cpp)
target_link_libraries(test_perfect_hash_map PRIVATE Halide::Plugin)

add_halide_test(test_perfect_hash_map GROUPS autoschedulers_cpu)
