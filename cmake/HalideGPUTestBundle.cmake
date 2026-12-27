##
# Helpers for installing a self-contained, relocatable GPU test bundle
# under the `Halide_GPUTests` CMake install component (EXCLUDE_FROM_ALL).
#
# Usage:
#   cmake --build <build-dir> --target build_gpu
#   cmake --install <build-dir> --component Halide_GPUTests --prefix <bundle-dir>
#   HL_JIT_TARGET=host-cuda ctest --test-dir <bundle-dir> --output-on-failure
##

# Emit a CMake bracket-quoted string literal so paths and backslashes survive
# round-tripping into install(CODE ...) verbatim.
function(_Halide_gpu_bundle_quote OUTVAR VALUE)
    set(_eq "==")
    while (VALUE MATCHES "\\]${_eq}\\]")
        string(APPEND _eq "=")
    endwhile ()
    set(${OUTVAR} "[${_eq}[${VALUE}]${_eq}]" PARENT_SCOPE)
endfunction()

# Register a GPU executable target for inclusion in the `build_gpu` meta-target
# and the `Halide_GPUTests` install component. All CTest entries labeled `gpu`
# are automatically exported into a relocatable `CTestTestfile.cmake` at
# install time via `ctest --show-only=json-v1`.
function(halide_register_gpu_target TARGET_NAME)
    if (NOT TARGET "${TARGET_NAME}")
        return()
    endif ()

    get_target_property(_target_type "${TARGET_NAME}" TYPE)
    if (NOT _target_type STREQUAL "EXECUTABLE")
        return()
    endif ()

    if (NOT TARGET build_gpu)
        add_custom_target(build_gpu)
    endif ()
    add_dependencies(build_gpu "${TARGET_NAME}")

    if (NOT CMAKE_INSTALL_RPATH AND NOT WIN32)
        if (APPLE)
            set(_rbase "@loader_path")
        else ()
            set(_rbase "$ORIGIN")
        endif ()
        set_target_properties("${TARGET_NAME}"
            PROPERTIES
            INSTALL_RPATH "${_rbase};${_rbase}/../lib"
            INSTALL_RPATH_USE_LINK_PATH FALSE
        )
    endif ()

    install(
        TARGETS "${TARGET_NAME}"
        RUNTIME_DEPENDENCY_SET Halide_GPUTests_deps
        RUNTIME DESTINATION bin COMPONENT Halide_GPUTests EXCLUDE_FROM_ALL
    )

    set_property(GLOBAL APPEND PROPERTY _Halide_gpu_bundle_targets "${TARGET_NAME}")

    get_property(_finalizer_registered GLOBAL PROPERTY _Halide_gpu_bundle_finalizer_registered)
    if (NOT _finalizer_registered)
        set_property(GLOBAL PROPERTY _Halide_gpu_bundle_finalizer_registered TRUE)
        cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _Halide_finalize_gpu_test_bundle)
    endif ()
endfunction()

# Deferred finalizer invoked at the end of CMake configuration so runtime
# dependency scanning and relocatable CTestTestfile.cmake generation run after
# every GPU target has been registered with install(TARGETS ...).
function(_Halide_finalize_gpu_test_bundle)
    set(_default_target "host")
    if (DEFINED Halide_TARGET AND NOT Halide_TARGET STREQUAL "")
        string(REGEX REPLACE "^cmake" "${Halide_CMAKE_TARGET}" _default_target "${Halide_TARGET}")
    endif ()

    get_property(_targets GLOBAL PROPERTY _Halide_gpu_bundle_targets)
    set(_registered_bins "")
    foreach (_t IN LISTS _targets)
        list(APPEND _registered_bins "$<TARGET_FILE_NAME:${_t}>")
    endforeach ()

    _Halide_gpu_bundle_quote(_q_ctest "${CMAKE_CTEST_COMMAND}")
    _Halide_gpu_bundle_quote(_q_source_dir "${CMAKE_SOURCE_DIR}")
    _Halide_gpu_bundle_quote(_q_binary_dir "${CMAKE_BINARY_DIR}")
    _Halide_gpu_bundle_quote(_q_default_target "${_default_target}")
    _Halide_gpu_bundle_quote(_q_registered_bins "${_registered_bins}")
    _Halide_gpu_bundle_quote(
        _q_script "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/HalideInstallGPUTestfile.cmake"
    )
    set(_install_code
        "set(_Halide_gpu_ctest ${_q_ctest})\nset(_Halide_gpu_source_dir ${_q_source_dir})\nset(_Halide_gpu_binary_dir ${_q_binary_dir})\nset(_Halide_gpu_default_target ${_q_default_target})\nset(_Halide_gpu_registered_bins ${_q_registered_bins})\ninclude(${_q_script})\n"
    )
    install(CODE "${_install_code}" COMPONENT Halide_GPUTests EXCLUDE_FROM_ALL)

    # Install non-system, non-driver runtime libraries (libHalide, vcpkg DLLs,
    # cudart/cublas) alongside the GPU test executables while explicitly
    # excluding OS libraries and GPU driver libraries so the target machine's
    # native driver is always loaded at runtime.
    set(_search_dirs "")
    if (TARGET Halide::Halide)
        list(APPEND _search_dirs "$<TARGET_FILE_DIR:Halide::Halide>")
    endif ()
    if (CMAKE_RUNTIME_OUTPUT_DIRECTORY)
        list(APPEND _search_dirs "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    if (DEFINED CUDAToolkit_LIBRARY_DIR)
        list(APPEND _search_dirs "${CUDAToolkit_LIBRARY_DIR}")
    endif ()
    if (DEFINED CUDAToolkit_BIN_DIR)
        list(APPEND _search_dirs "${CUDAToolkit_BIN_DIR}")
    endif ()
    # find_package(CUDAToolkit) is often called inside a subdirectory (such as
    # apps/cuda_mat_mul), where non-cache CUDAToolkit_LIBRARY_DIR is not visible
    # at top-level scope. Fall back to the cache library paths it records.
    foreach (_cuda_cache_var IN ITEMS CUDA_CUDART CUDA_cublas_LIBRARY CUDA_cublasLt_LIBRARY)
        if (DEFINED ${_cuda_cache_var} AND EXISTS "${${_cuda_cache_var}}")
            cmake_path(GET ${_cuda_cache_var} PARENT_PATH _cuda_lib_dir)
            list(APPEND _search_dirs "${_cuda_lib_dir}")
        endif ()
    endforeach ()
    list(REMOVE_DUPLICATES _search_dirs)

    option(Halide_BUNDLE_CUDA_LIBS
        "Bundle CUDA runtime shared libraries (cudart, cublas, cublasLt) into Halide_GPUTests" ON
    )

    cmake_policy(PUSH)
    if (POLICY CMP0207)
        cmake_policy(SET CMP0207 NEW)
    endif ()

    if (WIN32)
        # CMake's file(GET_RUNTIME_DEPENDENCIES) uses KWSys regexes, which do
        # not support inline (?i) modifiers -- use explicit character classes for
        # case-insensitive DLL matching (same as POST_EXCLUDE_REGEXES below).
        set(_win_pre_exclude
            "^[Aa][Pp][Ii]-[Mm][Ss]-.*"
            "^[Ee][Xx][Tt]-[Mm][Ss]-.*"
            "^[Hh][Vv][Ss][Ii][Ff][Ii][Ll][Ee][Tt][Rr][Uu][Ss][Tt]\\.[Dd][Ll][Ll]$"
            "^[Pp][Dd][Mm][Uu][Tt][Ii][Ll][Ii][Tt][Ii][Ee][Ss]\\.[Dd][Ll][Ll]$"
            "^([Nn][Vv][Cc][Uu][Dd][Aa]|[Oo][Pp][Ee][Nn][Cc][Ll]|[Vv][Uu][Ll][Kk][Aa][Nn]-1|[Dd]3[Dd]12|[Dd][Xx][Gg][Ii])\\.[Dd][Ll][Ll]$"
            "^([Vv][Cc][Rr][Uu][Nn][Tt][Ii][Mm][Ee]|[Mm][Ss][Vv][Cc][Pp]|[Uu][Cc][Rr][Tt][Bb][Aa][Ss][Ee]|[Cc][Oo][Nn][Cc][Rr][Tt]).*\\.[Dd][Ll][Ll]$"
        )
        if (NOT Halide_BUNDLE_CUDA_LIBS)
            list(APPEND _win_pre_exclude
                "^([Cc][Uu][Dd][Aa][Rr][Tt]|[Cc][Uu][Bb][Ll][Aa][Ss]|[Cc][Uu][Bb][Ll][Aa][Ss][Ll][Tt])64_.*\\.[Dd][Ll][Ll]$"
            )
        endif ()

        install(
            RUNTIME_DEPENDENCY_SET Halide_GPUTests_deps
            PRE_EXCLUDE_REGEXES ${_win_pre_exclude}
            POST_EXCLUDE_REGEXES
                ".*[/\\\\][Ww][Ii][Nn][Dd][Oo][Ww][Ss][/\\\\][Ss][Yy][Ss][Tt][Ee][Mm]32[/\\\\].*"
                ".*[/\\\\][Ww][Ii][Nn][Dd][Oo][Ww][Ss][/\\\\][Ww][Ii][Nn][Ss][Xx][Ss][/\\\\].*"
            DIRECTORIES ${_search_dirs}
            RUNTIME DESTINATION bin COMPONENT Halide_GPUTests EXCLUDE_FROM_ALL
            LIBRARY DESTINATION bin COMPONENT Halide_GPUTests EXCLUDE_FROM_ALL
        )

        # cublas64_*.dll can load cublasLt64_*.dll dynamically at runtime, so
        # install it explicitly whenever bundling CUDA runtime libraries.
        if (
            Halide_BUNDLE_CUDA_LIBS
            AND Halide_TARGET MATCHES "cuda"
            AND DEFINED CUDA_cublasLt_LIBRARY
            AND DEFINED CUDAToolkit_BIN_DIR
        )
            find_file(
                _halide_cublas_lt_dll
                NAMES cublasLt64_13.dll cublasLt64_12.dll cublasLt64_11.dll
                HINTS "${CUDAToolkit_BIN_DIR}"
                NO_DEFAULT_PATH
            )
            if (_halide_cublas_lt_dll)
                install(
                    FILES "${_halide_cublas_lt_dll}"
                    DESTINATION bin
                    COMPONENT Halide_GPUTests
                    EXCLUDE_FROM_ALL
                )
            endif ()
        endif ()

        # D3D12Compute SM 6.5 dynamically loads dxcompiler.dll (and dxil.dll)
        # via LoadLibrary at runtime, so runtime dependency scanning cannot
        # discover them automatically.
        set(_bundle_dxc_default OFF)
        if (DEFINED Halide_TARGET AND Halide_TARGET MATCHES "d3d12compute")
            set(_bundle_dxc_default ON)
        endif ()
        option(Halide_BUNDLE_DXCOMPILER
            "Bundle dxcompiler.dll and dxil.dll into Halide_GPUTests on Windows"
            ${_bundle_dxc_default}
        )
        if (Halide_BUNDLE_DXCOMPILER)
            set(_dxc_hints "")
            if (DEFINED Halide_DXCOMPILER_DIR)
                list(APPEND _dxc_hints "${Halide_DXCOMPILER_DIR}")
            endif ()
            find_program(_halide_dxc_exe NAMES dxc HINTS ENV WindowsSdkVerBinPath PATH_SUFFIXES x64)
            if (_halide_dxc_exe)
                cmake_path(GET _halide_dxc_exe PARENT_PATH _dxc_bin_dir)
                list(APPEND _dxc_hints "${_dxc_bin_dir}")
            endif ()
            find_file(
                _halide_dxcompiler_dll
                NAMES dxcompiler.dll
                HINTS ${_dxc_hints} ENV WindowsSdkVerBinPath
                PATH_SUFFIXES x64
            )
            find_file(
                _halide_dxil_dll
                NAMES dxil.dll
                HINTS ${_dxc_hints} ENV WindowsSdkVerBinPath
                PATH_SUFFIXES x64
            )
            if (_halide_dxcompiler_dll AND _halide_dxil_dll)
                install(
                    FILES
                        "${_halide_dxcompiler_dll}"
                        "${_halide_dxil_dll}"
                    DESTINATION bin
                    COMPONENT Halide_GPUTests
                    EXCLUDE_FROM_ALL
                )
            else ()
                message(
                    WARNING "Halide_BUNDLE_DXCOMPILER is ON, but dxcompiler.dll / dxil.dll were not found; "
                    "set Halide_DXCOMPILER_DIR to include them in Halide_GPUTests."
                )
            endif ()
        endif ()
    elseif (APPLE)
        install(
            RUNTIME_DEPENDENCY_SET Halide_GPUTests_deps
            PRE_EXCLUDE_REGEXES "^/System/Library/.*" "^/usr/lib/.*"
            POST_EXCLUDE_REGEXES "^/System/Library/.*" "^/usr/lib/.*"
            DIRECTORIES ${_search_dirs}
            LIBRARY DESTINATION lib COMPONENT Halide_GPUTests EXCLUDE_FROM_ALL
            FRAMEWORK DESTINATION lib COMPONENT Halide_GPUTests EXCLUDE_FROM_ALL
        )
    else ()
        set(_linux_pre_exclude
            ".*libcuda\\.so.*"
            ".*libnvidia-.*"
            ".*libOpenCL\\.so.*"
            ".*libvulkan\\.so.*"
            ".*libGL.*"
            ".*libEGL.*"
            ".*libdrm.*"
            ".*ld-linux.*"
            ".*libc\\.so.*"
            ".*libm\\.so.*"
            ".*libdl\\.so.*"
            ".*libpthread\\.so.*"
            ".*librt\\.so.*"
            ".*libstdc\\+\\+\\.so.*"
            ".*libgcc_s\\.so.*"
        )
        set(_linux_post_include ".*libHalide\\.so.*")
        if (Halide_BUNDLE_CUDA_LIBS)
            list(APPEND _linux_post_include
                ".*libcudart\\.so.*"
                ".*libcublas\\.so.*"
                ".*libcublasLt\\.so.*"
            )
        else ()
            list(APPEND _linux_pre_exclude
                ".*libcudart\\.so.*"
                ".*libcublas\\.so.*"
                ".*libcublasLt\\.so.*"
            )
        endif ()

        install(
            RUNTIME_DEPENDENCY_SET Halide_GPUTests_deps
            PRE_EXCLUDE_REGEXES ${_linux_pre_exclude}
            POST_INCLUDE_REGEXES ${_linux_post_include}
            POST_EXCLUDE_REGEXES
                "^/lib/.*"
                "^/lib64/.*"
                "^/usr/lib/.*"
                "^/usr/lib64/.*"
            DIRECTORIES ${_search_dirs}
            LIBRARY DESTINATION lib COMPONENT Halide_GPUTests EXCLUDE_FROM_ALL
        )
    endif ()
    cmake_policy(POP)
endfunction()
