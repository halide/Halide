include(FindPackageHandleStandardArgs)

##
# Find the Hexagon SDK root

# We use the presence of the hexagon toolchain file to determine the SDK
# root. Other files have names that are too generic (like readme.txt) or
# are platform-specific (like setup_sdk_env.source) to and so can't be
# used to autodetect the path. Plus, we need to find this file anyway.

find_path(HEXAGON_SDK_ROOT build/cmake/hexagon_toolchain.cmake HINTS ENV HEXAGON_SDK_ROOT)

##
# Detect the installed Hexagon tools version

if (NOT DEFINED HEXAGON_TOOLS_VER AND DEFINED ENV{HEXAGON_TOOLS_VER})
    set(HEXAGON_TOOLS_VER "$ENV{HEXAGON_TOOLS_VER}")
endif ()

if (NOT DEFINED HEXAGON_TOOLS_VER AND HEXAGON_SDK_ROOT)
    # No other way to list a directory; no need for CONFIGURE_DEPENDS here
    # since this is just used to initialize a cache variable.
    file(GLOB tools_versions  # nolint
        RELATIVE "${HEXAGON_SDK_ROOT}/tools/HEXAGON_Tools"
        "${HEXAGON_SDK_ROOT}/tools/HEXAGON_Tools/*"
    )
    if (NOT tools_versions STREQUAL "")
        list(GET tools_versions 0 HEXAGON_TOOLS_VER)
    endif ()
endif ()

set(HEXAGON_TOOLS_VER "${HEXAGON_TOOLS_VER}" CACHE STRING "Version of the Hexagon tools to use")

set(HEXAGON_TOOLS_ROOT "${HEXAGON_SDK_ROOT}/tools/HEXAGON_Tools/${HEXAGON_TOOLS_VER}")

##
# Find Hexagon toolchain and QAIC compiler

find_file(
    HEXAGON_TOOLCHAIN
    NAMES hexagon_toolchain.cmake
    HINTS "${HEXAGON_SDK_ROOT}/build/cmake"
    NO_DEFAULT_PATH
)

find_program(
    HEXAGON_QAIC
    NAMES qaic
    HINTS "${HEXAGON_SDK_ROOT}/ipc/fastrpc/qaic"
    PATH_SUFFIXES bin Ubuntu Ubuntu16
)

##
# Find Android NDK

find_path(
    ANDROID_NDK_ROOT
    NAMES build/cmake/android.toolchain.cmake
    HINTS ENV ANDROID_NDK_ROOT ENV ANDROID_NDK_HOME
    PATHS "${HEXAGON_SDK_ROOT}/tools/android-ndk-r19c"
    NO_DEFAULT_PATH
)

find_file(
    ANDROID_NDK_TOOLCHAIN
    NAMES android.toolchain.cmake
    HINTS "${ANDROID_NDK_ROOT}/build/cmake"
    NO_DEFAULT_PATH
)

##
# Find ISS wrapper library and headers

find_library(
    HEXAGON_ISS_WRAPPER_LIBRARY
    NAMES wrapper
    HINTS "${HEXAGON_TOOLS_ROOT}"
    PATH_SUFFIXES Tools/lib/iss lib/iss iss
)

find_path(
    HEXAGON_ISS_WRAPPER_INCLUDE_DIRECTORY
    NAMES HexagonWrapper.h
    HINTS "${HEXAGON_TOOLS_ROOT}"
    PATH_SUFFIXES Tools/include/iss include/iss iss
)

##
# Validate we found everything correctly

find_package_handle_standard_args(
    HexagonSDK
    REQUIRED_VARS
        HEXAGON_SDK_ROOT
        HEXAGON_TOOLS_ROOT
        HEXAGON_TOOLCHAIN
        HEXAGON_QAIC
        HEXAGON_ISS_WRAPPER_LIBRARY
        HEXAGON_ISS_WRAPPER_INCLUDE_DIRECTORY
        ANDROID_NDK_ROOT
        ANDROID_NDK_TOOLCHAIN
    HANDLE_COMPONENTS
)

##
# Create imported targets

if (HexagonSDK_FOUND AND NOT TARGET HexagonSDK::wrapper)
    add_library(HexagonSDK::wrapper UNKNOWN IMPORTED)
    set_target_properties(HexagonSDK::wrapper
        PROPERTIES
        IMPORTED_LOCATION "${HEXAGON_ISS_WRAPPER_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${HEXAGON_ISS_WRAPPER_INCLUDE_DIRECTORY}"
    )
endif ()
