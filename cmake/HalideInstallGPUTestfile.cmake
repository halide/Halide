##
# Install-time script invoked by cmake/HalideGPUTestBundle.cmake via
# `install(CODE ... COMPONENT Halide_GPUTests EXCLUDE_FROM_ALL)`.
#
# Queries `ctest --show-only=json-v1 -L "^gpu$"` against the build tree and
# generates a self-contained, relocatable `CTestTestfile.cmake` in
# `${CMAKE_INSTALL_PREFIX}` referencing `bin/<exe>` and honoring ambient
# `HL_TARGET` / `HL_JIT_TARGET` overrides at runtime.
#
# Expected input variables set by the caller:
#   _Halide_gpu_ctest           Path to the ctest executable
#   _Halide_gpu_source_dir      Top-level CMake source directory
#   _Halide_gpu_binary_dir      Top-level CMake binary directory
#   _Halide_gpu_default_target  Default HL_JIT_TARGET when unset in ENV
#   _Halide_gpu_registered_bins Semicolon-separated list of installed bin/<exe>
#                               filenames registered via halide_register_gpu_target()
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

set(_ctest_args
    --test-dir "${_Halide_gpu_binary_dir}" -L "^gpu$" -LE "^no_gpu_bundle$" --show-only=json-v1
)
if (DEFINED CMAKE_INSTALL_CONFIG_NAME AND NOT "${CMAKE_INSTALL_CONFIG_NAME}" STREQUAL "")
    list(APPEND _ctest_args -C "${CMAKE_INSTALL_CONFIG_NAME}")
endif ()

execute_process(
    COMMAND "${_Halide_gpu_ctest}" ${_ctest_args}
    OUTPUT_VARIABLE _json
    ERROR_VARIABLE _stderr
    RESULT_VARIABLE _rc
)
if (NOT _rc EQUAL 0)
    message(FATAL_ERROR "Failed to query GPU tests with ctest (exit ${_rc}):\n${_stderr}")
endif ()

set(_lines "# Relocatable CTestTestfile generated for Halide_GPUTests.\n")
string(APPEND _lines "set(_halide_jit_target \"${_Halide_gpu_default_target}\")\n")
string(APPEND _lines "if (NOT \"\$ENV{HL_JIT_TARGET}\" STREQUAL \"\")\n")
string(APPEND _lines "    set(_halide_jit_target \"\$ENV{HL_JIT_TARGET}\")\n")
string(APPEND _lines "endif ()\n")
string(APPEND _lines "set(_halide_target \"\${_halide_jit_target}\")\n")
string(APPEND _lines "if (NOT \"\$ENV{HL_TARGET}\" STREQUAL \"\")\n")
string(APPEND _lines "    set(_halide_target \"\$ENV{HL_TARGET}\")\n")
string(APPEND _lines "endif ()\n\n")

set(_real_images_dir "")
if (DEFINED _Halide_gpu_source_dir AND EXISTS "${_Halide_gpu_source_dir}/images")
    file(REAL_PATH "${_Halide_gpu_source_dir}/images" _real_images_dir)
endif ()

string(JSON _num_tests LENGTH "${_json}" tests)
if (_num_tests GREATER 0)
    math(EXPR _last_test "${_num_tests} - 1")
    foreach (_i RANGE 0 ${_last_test})
        string(JSON _name GET "${_json}" tests ${_i} name)

        string(JSON _cmd_type ERROR_VARIABLE _cmd_err TYPE "${_json}" tests ${_i} command)
        if (_cmd_err OR NOT _cmd_type STREQUAL "ARRAY")
            message(
                FATAL_ERROR "GPU test '${_name}' has no resolved executable in CTest output; "
                "build '--target build_gpu' before installing component Halide_GPUTests."
            )
        endif ()

        string(JSON _cmd_len LENGTH "${_json}" tests ${_i} command)
        if (_cmd_len EQUAL 0)
            message(FATAL_ERROR "GPU test '${_name}' has an empty command array.")
        endif ()

        set(_cmd_start 0)
        if (_cmd_len GREATER 2)
            string(JSON _cmd1 GET "${_json}" tests ${_i} command 1)
            if (_cmd1 MATCHES "audit_test_labels\\.py$")
                math(EXPR _last_idx "${_cmd_len} - 1")
                foreach (_k RANGE 2 ${_last_idx})
                    string(JSON _tok GET "${_json}" tests ${_i} command ${_k})
                    if (_tok STREQUAL "--")
                        math(EXPR _cmd_start "${_k} + 1")
                        break()
                    endif ()
                endforeach ()
            endif ()
        endif ()
        if (NOT _cmd_start LESS _cmd_len)
            message(FATAL_ERROR "GPU test '${_name}' has no executable after test launcher.")
        endif ()

        string(JSON _exe_path GET "${_json}" tests ${_i} command ${_cmd_start})
        cmake_path(GET _exe_path FILENAME _exe_name)

        if (NOT _exe_name IN_LIST _Halide_gpu_registered_bins)
            message(
                FATAL_ERROR "GPU test '${_name}' references '${_exe_name}', "
                "which was not registered via halide_register_gpu_target()."
            )
        endif ()

        _Halide_gpu_bundle_quote(_qname "${_name}")
        _Halide_gpu_bundle_quote(_qexe "bin/${_exe_name}")
        set(_cmd_line "add_test(${_qname} ${_qexe}")
        math(EXPR _first_arg "${_cmd_start} + 1")
        if (_first_arg LESS _cmd_len)
            math(EXPR _last_arg "${_cmd_len} - 1")
            foreach (_a RANGE ${_first_arg} ${_last_arg})
                string(JSON _arg GET "${_json}" tests ${_i} command ${_a})
                if (_real_images_dir)
                    cmake_path(IS_ABSOLUTE _arg _is_abs)
                    if (_is_abs AND EXISTS "${_arg}" AND NOT IS_DIRECTORY "${_arg}")
                        file(REAL_PATH "${_arg}" _real_arg)
                        cmake_path(IS_PREFIX _real_images_dir "${_real_arg}" NORMALIZE _in_images)
                        if (_in_images)
                            cmake_path(RELATIVE_PATH _real_arg
                                BASE_DIRECTORY "${_real_images_dir}"
                                OUTPUT_VARIABLE _rel_img
                            )
                            set(_arg "images/${_rel_img}")
                        endif ()
                    endif ()
                endif ()
                _Halide_gpu_bundle_quote(_qarg "${_arg}")
                string(APPEND _cmd_line " ${_qarg}")
            endforeach ()
        endif ()
        string(APPEND _cmd_line ")\n")
        string(APPEND _lines "${_cmd_line}")

        set(_props "")
        string(JSON _props_type ERROR_VARIABLE _props_err TYPE "${_json}" tests ${_i} properties)
        if (NOT _props_err AND _props_type STREQUAL "ARRAY")
            string(JSON _num_props LENGTH "${_json}" tests ${_i} properties)
            if (_num_props GREATER 0)
                math(EXPR _last_prop "${_num_props} - 1")
                foreach (_p RANGE 0 ${_last_prop})
                    string(JSON _pname GET "${_json}" tests ${_i} properties ${_p} name)

                    if (
                        _pname MATCHES
                            "^(LABELS|PASS_REGULAR_EXPRESSION|SKIP_REGULAR_EXPRESSION|FAIL_REGULAR_EXPRESSION|FIXTURES_SETUP|FIXTURES_REQUIRED|FIXTURES_CLEANUP)$"
                    )
                        string(JSON _vlen LENGTH "${_json}" tests ${_i} properties ${_p} value)
                        set(_items "")
                        if (_vlen GREATER 0)
                            math(EXPR _last_v "${_vlen} - 1")
                            foreach (_v RANGE 0 ${_last_v})
                                string(JSON _item GET "${_json}" tests ${_i} properties ${_p} value
                                    ${_v}
                                )
                                if (
                                    _pname MATCHES "^(PASS|FAIL)_REGULAR_EXPRESSION$"
                                    AND (_item STREQUAL "Halide test capability violation:"
                                        OR _item STREQUAL "Halide test launcher: successful exit")
                                )
                                    continue()
                                endif ()
                                list(APPEND _items "${_item}")
                            endforeach ()
                        endif ()
                        if (_items)
                            _Halide_gpu_bundle_quote(_qval "${_items}")
                            string(APPEND _props " ${_pname} ${_qval}")
                        endif ()
                    elseif (_pname MATCHES "^(WILL_FAIL|RUN_SERIAL)$")
                        string(JSON _val GET "${_json}" tests ${_i} properties ${_p} value)
                        if (_val)
                            string(APPEND _props " ${_pname} TRUE")
                        endif ()
                    elseif (_pname STREQUAL "TIMEOUT")
                        string(JSON _val GET "${_json}" tests ${_i} properties ${_p} value)
                        _Halide_gpu_bundle_quote(_qval "${_val}")
                        string(APPEND _props " TIMEOUT ${_qval}")
                    elseif (_pname STREQUAL "ENVIRONMENT")
                        string(JSON _vlen LENGTH "${_json}" tests ${_i} properties ${_p} value)
                        set(_out_env "")
                        if (_vlen GREATER 0)
                            math(EXPR _last_v "${_vlen} - 1")
                            foreach (_v RANGE 0 ${_last_v})
                                string(JSON _entry GET "${_json}" tests ${_i} properties ${_p} value
                                    ${_v}
                                )
                                if (_entry MATCHES "^HL_TARGET=")
                                    list(APPEND _out_env "HL_TARGET=\${_halide_target}")
                                elseif (_entry MATCHES "^HL_JIT_TARGET=")
                                    list(APPEND _out_env "HL_JIT_TARGET=\${_halide_jit_target}")
                                else ()
                                    string(REPLACE "\\" "\\\\" _esc "${_entry}")
                                    string(REPLACE "\"" "\\\"" _esc "${_esc}")
                                    string(REPLACE "\$" "\\\$" _esc "${_esc}")
                                    list(APPEND _out_env "${_esc}")
                                endif ()
                            endforeach ()
                        endif ()
                        if (_out_env)
                            string(JOIN ";" _env_joined ${_out_env})
                            string(APPEND _props " ENVIRONMENT \"${_env_joined}\"")
                        endif ()
                    elseif (_pname STREQUAL "ENVIRONMENT_MODIFICATION")
                        # Preserve non-PATH environment modifications (such as
                        # ASAN_OPTIONS) while stripping build-machine
                        # PATH/LD_LIBRARY_PATH prefixes that do not apply to
                        # the relocated bundle.
                        string(JSON _vlen LENGTH "${_json}" tests ${_i} properties ${_p} value)
                        set(_filtered_env_mod "")
                        if (_vlen GREATER 0)
                            math(EXPR _last_v "${_vlen} - 1")
                            foreach (_v RANGE 0 ${_last_v})
                                string(JSON _entry GET "${_json}" tests ${_i} properties ${_p} value
                                    ${_v}
                                )
                                if (NOT _entry MATCHES "^(PATH|LD_LIBRARY_PATH)=")
                                    list(APPEND _filtered_env_mod "${_entry}")
                                endif ()
                            endforeach ()
                        endif ()
                        if (_filtered_env_mod)
                            _Halide_gpu_bundle_quote(_qmod "${_filtered_env_mod}")
                            string(APPEND _props " ENVIRONMENT_MODIFICATION ${_qmod}")
                        endif ()
                    endif ()
                endforeach ()
            endif ()
        endif ()

        if (_props)
            string(APPEND _lines "set_tests_properties(${_qname} PROPERTIES${_props})\n")
        endif ()
    endforeach ()
endif ()

if (DEFINED CMAKE_INSTALL_CONFIG_NAME AND NOT "${CMAKE_INSTALL_CONFIG_NAME}" STREQUAL "")
    set(_gen_dir "${_Halide_gpu_binary_dir}/Halide_GPUTests/${CMAKE_INSTALL_CONFIG_NAME}")
else ()
    set(_gen_dir "${_Halide_gpu_binary_dir}/Halide_GPUTests")
endif ()
file(MAKE_DIRECTORY "${_gen_dir}")
set(_generated_testfile "${_gen_dir}/CTestTestfile.cmake")
file(WRITE "${_generated_testfile}" "${_lines}")
file(INSTALL DESTINATION "${CMAKE_INSTALL_PREFIX}" TYPE FILE FILES "${_generated_testfile}")
