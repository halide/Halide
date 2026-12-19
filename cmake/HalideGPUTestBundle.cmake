##
# Helpers for installing a self-contained, relocatable GPU test bundle
# under the `Halide_GPUTests` CMake install component (EXCLUDE_FROM_ALL).
#
# Usage:
#   cmake --build <build-dir> --target build_gpu
#   cmake --install <build-dir> --component Halide_GPUTests --prefix <bundle-dir>
#   HL_JIT_TARGET=host-cuda ctest --test-dir <bundle-dir> --output-on-failure
##

# Emit a CMake bracket-quoted string literal so regexes and backslashes
# survive round-tripping into the generated CTestTestfile.cmake verbatim.
function(_Halide_gpu_bundle_quote OUTVAR VALUE)
    set(_eq "==")
    while (VALUE MATCHES "\\]${_eq}\\]")
        string(APPEND _eq "=")
    endwhile ()
    set(${OUTVAR} "[${_eq}[${VALUE}]${_eq}]" PARENT_SCOPE)
endfunction()

# Register a GPU executable test for inclusion in the `Halide_GPUTests`
# install component and in the `build_gpu` meta-target.
#
# Arguments:
#   NAME <ctest-name>          CTest name registered in the current directory.
#   TARGET <exe-target>        CMake EXECUTABLE target for the test binary.
#   ARGS <arg>...              Optional arguments passed to the executable.
#                              Existing source-tree files (e.g. apps/images/*)
#                              are staged into `<bundle>/images/` and rewritten
#                              to `${CMAKE_CURRENT_LIST_DIR}/images/<name>`.
#   AMBIENT_JIT_TARGET         Rewrite `HL_TARGET`/`HL_JIT_TARGET` entries in
#                              the test's ENVIRONMENT to honor ambient runner
#                              environment overrides at CTest execution time.
#   USE_WORK_DIR               Give the test its own writable working directory
#                              under `<bundle>/work/<name>` (for apps that
#                              write relative output files such as `out.png`).
function(halide_register_gpu_test)
    set(options AMBIENT_JIT_TARGET USE_WORK_DIR)
    set(oneValueArgs NAME TARGET)
    set(multiValueArgs ARGS)
    cmake_parse_arguments(ARG "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    if (NOT ARG_NAME OR NOT ARG_TARGET)
        message(FATAL_ERROR "halide_register_gpu_test requires NAME and TARGET")
    endif ()

    if (NOT TARGET "${ARG_TARGET}")
        return()
    endif ()

    get_target_property(_target_type "${ARG_TARGET}" TYPE)
    if (NOT _target_type STREQUAL "EXECUTABLE")
        return()
    endif ()

    if (NOT TARGET build_gpu)
        add_custom_target(build_gpu)
    endif ()
    add_dependencies(build_gpu "${ARG_TARGET}")

    if (NOT CMAKE_INSTALL_RPATH AND NOT WIN32)
        if (APPLE)
            set(_rbase "@loader_path")
        else ()
            set(_rbase "$ORIGIN")
        endif ()
        set_target_properties("${ARG_TARGET}"
            PROPERTIES
            INSTALL_RPATH "${_rbase};${_rbase}/../lib"
            INSTALL_RPATH_USE_LINK_PATH FALSE
        )
    endif ()

    install(
        TARGETS "${ARG_TARGET}" RUNTIME_DEPENDENCY_SET Halide_GPUTests_deps
        RUNTIME DESTINATION bin COMPONENT Halide_GPUTests EXCLUDE_FROM_ALL
    )

    set(_rewritten_args "")
    get_property(_staged_data GLOBAL PROPERTY _Halide_gpu_bundle_data_files)
    foreach (_arg IN LISTS ARG_ARGS)
        if (EXISTS "${_arg}" AND NOT IS_DIRECTORY "${_arg}")
            file(REAL_PATH "${_arg}" _norm_arg)
            cmake_path(GET _norm_arg FILENAME _data_name)
            if (NOT _norm_arg IN_LIST _staged_data)
                install(
                    FILES "${_norm_arg}"
                    DESTINATION images
                    COMPONENT Halide_GPUTests
                    EXCLUDE_FROM_ALL
                )
                set_property(GLOBAL APPEND PROPERTY _Halide_gpu_bundle_data_files "${_norm_arg}")
                list(APPEND _staged_data "${_norm_arg}")
            endif ()
            list(APPEND _rewritten_args "@BUNDLE_ROOT@/images/${_data_name}")
        else ()
            list(APPEND _rewritten_args "${_arg}")
        endif ()
    endforeach ()

    if (ARG_USE_WORK_DIR)
        set(_keep_file "${CMAKE_BINARY_DIR}/Halide_GPUTests/work/${ARG_NAME}/.keep")
        file(WRITE "${_keep_file}" "")
        install(
            FILES "${_keep_file}"
            DESTINATION "work/${ARG_NAME}"
            COMPONENT Halide_GPUTests
            EXCLUDE_FROM_ALL
        )
    endif ()

    set_property(GLOBAL APPEND PROPERTY _Halide_gpu_bundle_tests "${ARG_NAME}")
    set_property(GLOBAL PROPERTY "_Halide_gpu_bundle_target_${ARG_NAME}" "${ARG_TARGET}")
    set_property(GLOBAL PROPERTY "_Halide_gpu_bundle_dir_${ARG_NAME}" "${CMAKE_CURRENT_SOURCE_DIR}")
    set_property(GLOBAL PROPERTY "_Halide_gpu_bundle_args_${ARG_NAME}" "${_rewritten_args}")
    set_property(GLOBAL PROPERTY
        "_Halide_gpu_bundle_ambient_${ARG_NAME}" "${ARG_AMBIENT_JIT_TARGET}"
    )
    set_property(GLOBAL PROPERTY "_Halide_gpu_bundle_workdir_${ARG_NAME}" "${ARG_USE_WORK_DIR}")

    get_property(_finalizer_registered GLOBAL PROPERTY _Halide_gpu_bundle_finalizer_registered)
    if (NOT _finalizer_registered)
        set_property(GLOBAL PROPERTY _Halide_gpu_bundle_finalizer_registered TRUE)
        cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _Halide_finalize_gpu_test_bundle)
    endif ()
endfunction()

# Deferred finalizer invoked at the end of CMake configuration so every
# post-add_halide_test() property mutation (TIMEOUT, LABELS, ENVIRONMENT, etc.)
# is captured in the generated relocatable CTestTestfile.cmake.
function(_Halide_finalize_gpu_test_bundle)
    get_property(_tests GLOBAL PROPERTY _Halide_gpu_bundle_tests)
    if (NOT _tests)
        return()
    endif ()

    set(_default_target "host")
    if (DEFINED Halide_TARGET AND NOT Halide_TARGET STREQUAL "")
        string(REGEX REPLACE "^cmake" "${Halide_CMAKE_TARGET}" _default_target "${Halide_TARGET}")
    endif ()

    set(_lines "# Relocatable CTestTestfile generated for Halide_GPUTests.\n")
    string(APPEND _lines "set(_halide_jit_target \"${_default_target}\")\n")
    string(APPEND _lines "if (NOT \"\$ENV{HL_JIT_TARGET}\" STREQUAL \"\")\n")
    string(APPEND _lines "    set(_halide_jit_target \"\$ENV{HL_JIT_TARGET}\")\n")
    string(APPEND _lines "endif ()\n")
    string(APPEND _lines "set(_halide_target \"\${_halide_jit_target}\")\n")
    string(APPEND _lines "if (NOT \"\$ENV{HL_TARGET}\" STREQUAL \"\")\n")
    string(APPEND _lines "    set(_halide_target \"\$ENV{HL_TARGET}\")\n")
    string(APPEND _lines "endif ()\n\n")

    foreach (_name IN LISTS _tests)
        get_property(_target GLOBAL PROPERTY "_Halide_gpu_bundle_target_${_name}")
        get_property(_test_dir GLOBAL PROPERTY "_Halide_gpu_bundle_dir_${_name}")
        get_property(_args GLOBAL PROPERTY "_Halide_gpu_bundle_args_${_name}")
        get_property(_ambient GLOBAL PROPERTY "_Halide_gpu_bundle_ambient_${_name}")
        get_property(_use_workdir GLOBAL PROPERTY "_Halide_gpu_bundle_workdir_${_name}")

        if (_use_workdir)
            set(_rel_root "../../")
        else ()
            set(_rel_root "")
        endif ()

        set(_cmd_line "add_test(\"${_name}\" \"${_rel_root}bin/$<TARGET_FILE_NAME:${_target}>\"")
        foreach (_arg IN LISTS _args)
            if (_arg MATCHES "^@BUNDLE_ROOT@/(.*)$")
                string(APPEND _cmd_line " \"${_rel_root}${CMAKE_MATCH_1}\"")
            else ()
                _Halide_gpu_bundle_quote(_qarg "${_arg}")
                string(APPEND _cmd_line " ${_qarg}")
            endif ()
        endforeach ()
        string(APPEND _cmd_line ")\n")
        string(APPEND _lines "${_cmd_line}")

        set(_props "")

        foreach (_prop IN ITEMS
            LABELS
            PASS_REGULAR_EXPRESSION
            SKIP_REGULAR_EXPRESSION
            WILL_FAIL
            RUN_SERIAL
            TIMEOUT
        )
            get_property(_val TEST "${_name}" DIRECTORY "${_test_dir}" PROPERTY "${_prop}")
            if (DEFINED _val AND NOT "${_val}" STREQUAL "" AND NOT "${_val}" STREQUAL "NOTFOUND")
                _Halide_gpu_bundle_quote(_qval "${_val}")
                string(APPEND _props " ${_prop} ${_qval}")
            endif ()
        endforeach ()

        get_property(_env TEST "${_name}" DIRECTORY "${_test_dir}" PROPERTY ENVIRONMENT)
        if (DEFINED _env AND NOT "${_env}" STREQUAL "" AND NOT "${_env}" STREQUAL "NOTFOUND")
            set(_out_env "")
            foreach (_entry IN LISTS _env)
                if (_ambient AND _entry MATCHES "^HL_TARGET=")
                    list(APPEND _out_env "HL_TARGET=\${_halide_target}")
                elseif (_ambient AND _entry MATCHES "^HL_JIT_TARGET=")
                    list(APPEND _out_env "HL_JIT_TARGET=\${_halide_jit_target}")
                else ()
                    string(REPLACE "\\" "\\\\" _esc "${_entry}")
                    string(REPLACE "\"" "\\\"" _esc "${_esc}")
                    string(REPLACE "\$" "\\\$" _esc "${_esc}")
                    list(APPEND _out_env "${_esc}")
                endif ()
            endforeach ()
            string(JOIN ";" _env_joined ${_out_env})
            string(APPEND _props " ENVIRONMENT \"${_env_joined}\"")
        endif ()

        # Preserve non-PATH environment modifications (such as ASAN_OPTIONS) while
        # stripping build-machine PATH/LD_LIBRARY_PATH prefixes that do not apply
        # to the relocated bundle.
        get_property(
            _env_mod
            TEST "${_name}"
            DIRECTORY "${_test_dir}"
            PROPERTY ENVIRONMENT_MODIFICATION
        )
        if (
            DEFINED _env_mod
            AND NOT "${_env_mod}" STREQUAL ""
            AND NOT "${_env_mod}" STREQUAL "NOTFOUND"
        )
            set(_filtered_env_mod "")
            foreach (_entry IN LISTS _env_mod)
                if (NOT _entry MATCHES "^(PATH|LD_LIBRARY_PATH)=")
                    list(APPEND _filtered_env_mod "${_entry}")
                endif ()
            endforeach ()
            if (_filtered_env_mod)
                _Halide_gpu_bundle_quote(_qmod "${_filtered_env_mod}")
                string(APPEND _props " ENVIRONMENT_MODIFICATION ${_qmod}")
            endif ()
        endif ()

        if (_use_workdir)
            string(APPEND _props " WORKING_DIRECTORY \"work/${_name}\"")
        endif ()

        if (_props)
            string(APPEND _lines "set_tests_properties(\"${_name}\" PROPERTIES${_props})\n")
        endif ()
    endforeach ()

    set(_generated_testfile "${CMAKE_BINARY_DIR}/Halide_GPUTests/$<CONFIG>/CTestTestfile.cmake")
    file(GENERATE OUTPUT "${_generated_testfile}" CONTENT "${_lines}")

    install(FILES "${_generated_testfile}" DESTINATION . COMPONENT Halide_GPUTests EXCLUDE_FROM_ALL)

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

    if (WIN32)
        set(_pre_exclude
            "api-ms-.*"
            "ext-ms-.*"
            "^hvsifiletrust\\.dll$"
            "^pdmutilities\\.dll$"
            "(?i)^(nvcuda|opencl|vulkan-1|d3d12|dxgi)\\.dll$"
            "(?i)^(vcruntime|msvcp|ucrtbase|concrt).*\\.dll$"
        )
        set(_post_exclude
            ".*[/\\\\][Ww][Ii][Nn][Dd][Oo][Ww][Ss][/\\\\][Ss][Yy][Ss][Tt][Ee][Mm]32[/\\\\].*"
            ".*[/\\\\][Ww][Ii][Nn][Dd][Oo][Ww][Ss][/\\\\][Ww][Ii][Nn][Ss][Xx][Ss][/\\\\].*"
        )
        install(
            RUNTIME_DEPENDENCY_SET Halide_GPUTests_deps PRE_EXCLUDE_REGEXES ${_pre_exclude}
            POST_EXCLUDE_REGEXES ${_post_exclude} DIRECTORIES ${_search_dirs}
            RUNTIME DESTINATION bin COMPONENT Halide_GPUTests EXCLUDE_FROM_ALL
            LIBRARY DESTINATION bin COMPONENT Halide_GPUTests EXCLUDE_FROM_ALL
        )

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
        set(_mac_exclude "^/System/Library/.*" "^/usr/lib/.*")
        install(
            RUNTIME_DEPENDENCY_SET Halide_GPUTests_deps PRE_EXCLUDE_REGEXES ${_mac_exclude}
            POST_EXCLUDE_REGEXES ${_mac_exclude} DIRECTORIES ${_search_dirs}
            LIBRARY DESTINATION lib COMPONENT Halide_GPUTests EXCLUDE_FROM_ALL
            FRAMEWORK DESTINATION lib COMPONENT Halide_GPUTests EXCLUDE_FROM_ALL
        )
    else ()
        set(_pre_exclude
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
        set(_post_include
            ".*libHalide\\.so.*"
            ".*libcudart\\.so.*"
            ".*libcublas\\.so.*"
            ".*libcublasLt\\.so.*"
        )
        set(_post_exclude "^/lib/.*" "^/lib64/.*" "^/usr/lib/.*" "^/usr/lib64/.*")
        install(
            RUNTIME_DEPENDENCY_SET Halide_GPUTests_deps PRE_EXCLUDE_REGEXES ${_pre_exclude}
            POST_INCLUDE_REGEXES ${_post_include} POST_EXCLUDE_REGEXES ${_post_exclude} DIRECTORIES
            ${_search_dirs}
            LIBRARY DESTINATION lib COMPONENT Halide_GPUTests EXCLUDE_FROM_ALL
        )
    endif ()
endfunction()
