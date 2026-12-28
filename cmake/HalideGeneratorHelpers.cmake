cmake_minimum_required(VERSION 3.28)

option(Halide_NO_DEFAULT_FLAGS
    "When enabled, suppresses recommended flags in add_halide_generator" OFF
)

include(${CMAKE_CURRENT_LIST_DIR}/HalideTargetHelpers.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/TargetExportScript.cmake)

##
# Generator compile cache (opt-in via the HL_CACHE_DIR environment variable or
# -DHalide_CACHE_DIR). When set, generators serialize their pipeline and reuse
# previously emitted artifacts from this directory instead of recompiling. See
# the HL_CACHE_DIR docs for details.
##

set(Halide_CACHE_DIR "$ENV{HL_CACHE_DIR}"
    CACHE PATH
    "Directory for the Halide generator compile cache; empty disables it (see HL_CACHE_DIR)."
)

# Produce the command prefix used to invoke a generator executable target. When
# a cache directory or environment is configured, the invocation is wrapped in
# `cmake -E env ... --` so the values reach the generator process,
# and the executable is referenced by file (a bare target name only
# auto-resolves as the first token of a COMMAND). When neither is configured
# the bare target is returned, so the emitted command is identical to before.
# In both cases the caller is responsible for listing the target in DEPENDS.
function(_Halide_generator_invocation OUT_VAR GEN_TARGET)
    cmake_parse_arguments(PARSE_ARGV 2 ARG "" "" "ENVIRONMENT")
    set(env_assignments ${ARG_ENVIRONMENT})
    if (Halide_CACHE_DIR)
        list(PREPEND env_assignments "HL_CACHE_DIR=${Halide_CACHE_DIR}")
    endif ()
    if (env_assignments)
        set(${OUT_VAR}
            ${CMAKE_COMMAND} -E env ${env_assignments} -- "$<TARGET_FILE:${GEN_TARGET}>"
            PARENT_SCOPE
        )
    else ()
        set(${OUT_VAR} "${GEN_TARGET}" PARENT_SCOPE)
    endif ()
endfunction()

define_property(  # nolint
    TARGET
    PROPERTY Halide_RT_TARGETS
    BRIEF_DOCS "On a Halide runtime target, lists the targets the runtime backs"
    FULL_DOCS "On a Halide runtime target, lists the targets the runtime backs"
)

define_property(  # nolint
    TARGET
    PROPERTY Halide_GENERATOR_HAS_POST_BUILD
    BRIEF_DOCS "On a Halide generator target, true if Halide.dll copy command has already been added."
    FULL_DOCS "On a Halide generator target, true if Halide.dll copy command has already been added."
)

define_property(  # nolint
    TARGET
    PROPERTY Halide_PYTHON_GENERATOR_SOURCE
    BRIEF_DOCS "Used to store the source file(s) for a Python Generator"
    FULL_DOCS "Used to store the source file(s) for a Python Generator"
)

define_property(  # nolint
    TARGET
    PROPERTY Halide_LIBRARY_RUNTIME_TARGET
    BRIEF_DOCS "On a Halide library target, the runtime it uses."
    FULL_DOCS "On a Halide library target, the runtime it uses."
)

define_property(  # nolint
    TARGET
    PROPERTY Halide_LIBRARY_PYTHON_EXTENSION_CPP
    BRIEF_DOCS "On a Halide library target, the .py.cpp generated for it (absent if none)."
    FULL_DOCS "On a Halide library target, the .py.cpp generated for it (absent if none)."
)

define_property(  # nolint
    TARGET
    PROPERTY Halide_LIBRARY_FUNCTION_NAME
    BRIEF_DOCS "On a Halide library target, the FUNCTION_NAME used."
    FULL_DOCS "On a Halide library target, the FUNCTION_NAME used."
)

##
# Function to simplify writing the CMake rules for creating a generator executable
# that follows our recommended cross-compiling workflow.
##

function(add_halide_generator TARGET)
    set(options "")
    set(oneValueArgs PACKAGE_NAME PACKAGE_NAMESPACE EXPORT_FILE PYSTUB)
    set(multiValueArgs SOURCES LINK_LIBRARIES)
    cmake_parse_arguments(ARG "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    if (NOT ARG_PACKAGE_NAME)
        set(ARG_PACKAGE_NAME "${PROJECT_NAME}-halide_generators")
    endif ()

    if (NOT ARG_PACKAGE_NAMESPACE)
        set(ARG_PACKAGE_NAMESPACE "${PROJECT_NAME}::halide_generators::")
    endif ()

    if (NOT ARG_EXPORT_FILE)
        file(MAKE_DIRECTORY "${PROJECT_BINARY_DIR}/cmake")
        set(ARG_EXPORT_FILE "${PROJECT_BINARY_DIR}/cmake/${ARG_PACKAGE_NAME}Config.cmake")
    endif ()

    if (NOT ARG_SOURCES)
        set(ARG_SOURCES "${ARG_UNPARSED_ARGUMENTS}")
    endif ()

    _Halide_try_load_generators("${ARG_PACKAGE_NAME}")

    # Communicate found information to the caller
    set(${ARG_PACKAGE_NAME}_FOUND "${${ARG_PACKAGE_NAME}_FOUND}" PARENT_SCOPE)

    set(gen "${ARG_PACKAGE_NAMESPACE}${TARGET}")
    if (NOT TARGET "${gen}")
        if (NOT TARGET "${ARG_PACKAGE_NAME}")
            add_custom_target("${ARG_PACKAGE_NAME}")
            set_property(TARGET "${ARG_PACKAGE_NAME}" PROPERTY FOLDER "Halide Internal")
        endif ()

        if (ARG_SOURCES MATCHES ".py$")
            if (ARG_LINK_LIBRARIES)
                message(
                    FATAL_ERROR "You cannot specify LINK_LIBRARIES in conjunction with Python source code."
                )
            endif ()
            if (ARG_PYSTUB)
                message(
                    FATAL_ERROR "You cannot specify PYSTUB in conjunction with Python source code (only C++ Generators can produce PyStubs)."
                )
            endif ()

            list(LENGTH ARG_SOURCES len)
            if (NOT len EQUAL 1)
                message(FATAL_ERROR "Python Generators must specify exactly one source file.")
            endif ()

            # Make a fake target here that we can attach the Python source to,
            # so that we can extract 'em in add_halide_library()
            add_custom_target(${TARGET} ALL)
            set_property(TARGET ${TARGET}
                PROPERTY Halide_PYTHON_GENERATOR_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/${ARG_SOURCES}"
            )

            # TODO: what do we need to do for PACKAGE_NAME PACKAGE_NAMESPACE EXPORT_FILE in this case?
        else ()
            add_executable(${TARGET} ${ARG_SOURCES})
            add_executable(${gen} ALIAS ${TARGET})

            if (NOT TARGET Halide::Generator)
                find_package(HalideCompiler REQUIRED)
            endif ()

            list(LENGTH Halide_CMAKE_TARGET num_platforms)
            get_property(is_imported TARGET Halide::Generator PROPERTY IMPORTED)
            if (
                APPLE
                AND (num_platforms GREATER 1
                    OR (is_imported
                        AND CMAKE_SYSTEM_NAME STREQUAL "Darwin"
                        AND NOT Halide_CMAKE_TARGET STREQUAL Halide_HOST_TARGET))
                AND Halide_HOST_TARGET MATCHES "^(arm|x86)-64-macos(-arm64e(_x1)?)?$"
            )
                _Halide_set_osx_arch("${TARGET}" "${Halide_HOST_TARGET}")
            endif ()

            target_link_libraries(${TARGET} PRIVATE Halide::Generator ${ARG_LINK_LIBRARIES})

            _Halide_place_dll(${TARGET})

            if (NOT ARG_NO_DEFAULT_FLAGS AND NOT Halide_NO_DEFAULT_FLAGS)
                # For crosscompiling builds, the Halide headers will be included using -isystem,
                # which will cause all warnings to be ignored. This is not helpful, since
                # we *want* deprecation warnings to be propagated. So we must set
                # NO_SYSTEM_FROM_IMPORTED in order for it to be seen.
                set_target_properties(${TARGET} PROPERTIES NO_SYSTEM_FROM_IMPORTED YES)
                target_compile_options(
                    ${TARGET}
                    PRIVATE
                    $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wdeprecated-declarations>
                    $<$<CXX_COMPILER_ID:MSVC>:/w14996>  # 4996: deprecated decl
                )

                if (CMAKE_GENERATOR STREQUAL "Xcode")
                    set_target_properties(${TARGET}
                        PROPERTIES
                        XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED NO
                        XCODE_ATTRIBUTE_PROVISIONING_PROFILE_REQUIRED NO
                    )
                    add_custom_command(
                        TARGET ${TARGET}
                        POST_BUILD
                        COMMAND codesign --sign - $<TARGET_FILE:${TARGET}>
                        COMMENT "Ad-hoc signing ${TARGET}"
                    )
                endif ()
            endif ()

            add_dependencies("${ARG_PACKAGE_NAME}" ${TARGET})
            export(
                TARGETS ${TARGET}
                NAMESPACE ${ARG_PACKAGE_NAMESPACE}
                APPEND
                FILE "${ARG_EXPORT_FILE}"
            )
        endif ()
    endif ()

    if (ARG_PYSTUB)
        set(GEN_NAME ${ARG_PYSTUB})
        set(MODULE_NAME ${ARG_PYSTUB}_pystub)
        # Generate a small C++ file that includes the boilerplate code needed to
        # register a PyInit function that has the stub glue code.
        string(CONCAT stub_text
            "#include <Python.h>\n"
            "#include \"Halide.h\"\n"
            "HALIDE_GENERATOR_PYSTUB(${GEN_NAME}, ${MODULE_NAME})\n"
        )

        set(stub_file
            "${CMAKE_CURRENT_BINARY_DIR}/${TARGET}.${GEN_NAME}.${MODULE_NAME}.py_stub_generated.cpp"
        )
        file(CONFIGURE OUTPUT "${stub_file}" CONTENT "${stub_text}" @ONLY)

        find_package(Python 3.12 REQUIRED COMPONENTS Interpreter Development.SABIModule)
        if (
            NOT Python_INTERPRETER_ID STREQUAL "Python"
            OR Python_SOABI MATCHES "(cpython-|cp)[0-9]+t"
        )
            message(
                FATAL_ERROR "Halide Python stubs require regular (GIL-enabled) CPython 3.12 or newer."
            )
        endif ()
        Python_add_library(
            ${TARGET}_pystub
            MODULE
            USE_SABI 3.12
            WITH_SOABI "${stub_file}" ${ARG_SOURCES}
        )
        set_target_properties(${TARGET}_pystub
            PROPERTIES
            CXX_VISIBILITY_PRESET hidden
            VISIBILITY_INLINES_HIDDEN ON
            POSITION_INDEPENDENT_CODE ON
        )

        if (NOT TARGET Halide::PyStubs)
            find_package(HalideCompiler REQUIRED COMPONENTS Python)
        endif ()
        target_link_libraries(
            ${TARGET}_pystub
            PRIVATE Halide::PyStubs Halide::Halide ${ARG_LINK_LIBRARIES}
        )
        set_target_properties(${TARGET}_pystub PROPERTIES OUTPUT_NAME ${MODULE_NAME})
        _Halide_target_export_single_symbol(${TARGET}_pystub "PyInit_${MODULE_NAME}")
        _Halide_place_dll(${TARGET}_pystub)
    endif ()
endfunction()

function(_Halide_try_load_generators package_name)
    # Don't repeatedly run the search for the tools package.
    if (NOT DEFINED ${package_name}_FOUND)
        # Some toolchains, like Emscripten, try to disable finding packages
        # outside their sysroots, but we always want to find the native
        # generators. Setting CMAKE_FIND_ROOT_PATH_BOTH here overrides
        # the toolchain search preference. This is okay since a user can
        # always override this call by setting ${package_name}_ROOT.
        find_package(${package_name} QUIET CMAKE_FIND_ROOT_PATH_BOTH)

        # Communicate found information to the caller
        set(${package_name}_FOUND "${${package_name}_FOUND}" PARENT_SCOPE)

        if (
            NOT ${package_name}_FOUND
            AND CMAKE_CROSSCOMPILING
            AND NOT CMAKE_CROSSCOMPILING_EMULATOR
        )
            message(
                WARNING "'${package_name}' was not found and it looks like you "
                "are cross-compiling without an emulator. This is likely to "
                "fail. Please set -D${package_name}_ROOT=... at the CMake "
                "command line to the build directory of a host-built ${PROJECT_NAME}."
            )
        endif ()
    endif ()
endfunction()

function(_Halide_library_from_generator TARGET)
    cmake_parse_arguments(
        PARSE_ARGV 1 ARG "INTERNAL"
        "FILE_BASE_NAME;FUNCTION_NAME;GENERATOR;GRADIENT_DESCENT;OUTPUT_DIR;TYPE;USE_RUNTIME"
        "COMMAND;DEPENDS;EXTRA_OUTPUTS;PARAMS;PLUGINS;TARGETS"
    )

    if (NOT ARG_FILE_BASE_NAME)
        set(ARG_FILE_BASE_NAME "${TARGET}")
    endif ()

    # OUTPUT_DIR is an absolute path. Compute a relative prefix for
    # add_custom_command OUTPUT paths to avoid Xcode .rule file collisions.
    cmake_path(SET ARG_OUTPUT_DIR "${ARG_OUTPUT_DIR}")
    cmake_path(ABSOLUTE_PATH ARG_OUTPUT_DIR BASE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" NORMALIZE)
    cmake_path(RELATIVE_PATH ARG_OUTPUT_DIR
        BASE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
        OUTPUT_VARIABLE output_prefix
    )
    if (output_prefix)
        string(APPEND output_prefix "/")
    endif ()

    ## "hash table" of extra outputs to extensions
    # Keep in sync with Module.cpp
    # keep-sorted start ignore_prefixes=#
    set(assembly_extension ".s")
    set(bitcode_extension ".bc")
    # set(c_header_extension ".h")  # handled specially
    set(c_source_extension ".halide_generated.cpp")
    set(conceptual_stmt_extension ".conceptual.stmt")
    set(conceptual_stmt_html_extension ".conceptual.stmt.html")
    # set(cpp_stub_extension ".stub.h")  # handled by add_halide_stub()
    set(device_code_extension ".device_code")
    set(featurization_extension ".featurization")
    set(function_info_header_extension ".function_info.h")
    set(hlpipe_extension ".hlpipe")
    set(llvm_assembly_extension ".ll")
    # set(object_extension (is_windows_coff ? ".obj" : ".o"))  # handled specially
    set(python_extension_extension ".py.cpp")
    set(pytorch_wrapper_extension ".pytorch.h")
    set(registration_extension ".registration.cpp")
    set(schedule_extension ".schedule.h")
    # set(static_library_extension (is_windows_coff ? ".lib" : ".a"))  # handled specially
    set(stmt_extension ".stmt")
    set(stmt_html_extension ".stmt.html")
    # keep-sorted end

    ## Validate TYPE
    if (NOT ARG_TYPE MATCHES "^(c_source|static_library|object)$")
        message(FATAL_ERROR "`${ARG_TYPE}` not among: c_source, object, static_library")
    endif ()

    ## Validate plugins, lazily loading autoscheduler plugins that live in
    # their own package (e.g. when named directly via PLUGINS instead of the
    # add_halide_library(... AUTOSCHEDULER ...) convenience keyword).
    foreach (plugin IN LISTS ARG_PLUGINS)
        if (NOT TARGET "${plugin}" AND "${plugin}" MATCHES "::")
            find_package(HalideAutoschedulers QUIET HINTS "${_Halide_AUTOSCHEDULERS_DIR}")
        endif ()
        if (NOT TARGET "${plugin}")
            message(FATAL_ERROR "Plugin `${plugin}` is not a target.")
        endif ()
    endforeach ()

    ## Always omit the runtime
    list(TRANSFORM ARG_TARGETS APPEND "-no_runtime")

    ## Resolve plugins
    if (ARG_PLUGINS)
        list(TRANSFORM ARG_PLUGINS REPLACE "(.+)" "$<TARGET_FILE:\\1>" OUTPUT_VARIABLE plugins_args)
        list(JOIN plugins_args "," plugins_args)
        list(PREPEND plugins_args -p)
    else ()
        set(plugins_args "")
    endif ()

    ## Gather platform information
    _Halide_get_platform_extensions(object_extension static_library_extension "${ARG_TARGETS}")

    macro(_Halide_add_output type base_name)  # nolint
        list(APPEND outputs "${type}")
        list(APPEND output_files "${base_name}${${type}_extension}")
    endmacro()

    ## Check the type to determine outputs
    set(outputs c_header)
    set(output_files "${output_prefix}${ARG_FILE_BASE_NAME}.h")

    list(LENGTH ARG_TARGETS num_targets)
    if (ARG_TYPE STREQUAL "object" AND num_targets GREATER 1)
        foreach (t IN LISTS ARG_TARGETS)
            _Halide_add_output("${ARG_TYPE}" "${output_prefix}${ARG_FILE_BASE_NAME}-${t}")
        endforeach ()
        _Halide_add_output("${ARG_TYPE}" "${output_prefix}${ARG_FILE_BASE_NAME}_wrapper")
    else ()
        # c_source, static_library, or object with one target
        _Halide_add_output("${ARG_TYPE}" "${output_prefix}${ARG_FILE_BASE_NAME}")
    endif ()

    foreach (output IN LISTS ARG_EXTRA_OUTPUTS)
        if (output STREQUAL "c_source" AND ARG_TYPE STREQUAL "c_source")
            # Skip this as it was handled above
        else ()
            _Halide_add_output("${output}" "${output_prefix}${ARG_FILE_BASE_NAME}")
        endif ()
    endforeach ()

    ## Run the generator
    add_custom_command(
        OUTPUT ${output_files}
        COMMAND
            ${ARG_COMMAND}
            -n "${ARG_FILE_BASE_NAME}"
            -d "$<BOOL:${ARG_GRADIENT_DESCENT}>"
            -g "${ARG_GENERATOR}"
            -f "${ARG_FUNCTION_NAME}"
            -e "$<LOWER_CASE:$<JOIN:$<REMOVE_DUPLICATES:${outputs}>,$<COMMA>>>"
            ${plugins_args}
            -o "${ARG_OUTPUT_DIR}"
            "target=$<JOIN:${ARG_TARGETS},$<COMMA>>"
            ${ARG_PARAMS}
        DEPENDS ${ARG_DEPENDS} ${ARG_PLUGINS}
        VERBATIM
    )

    ## Populate output variables
    list(TRANSFORM output_files PREPEND "${CMAKE_CURRENT_BINARY_DIR}/")

    foreach (out IN LISTS outputs)
        set("local_out_${out}" "")
    endforeach ()

    foreach (out file IN ZIP_LISTS outputs output_files)
        list(APPEND "local_out_${out}" "${file}")
        if (NOT ARG_INTERNAL)
            list(APPEND "OUT_${out}" "${file}")
        endif ()
    endforeach ()

    if (NOT ARG_INTERNAL)
        foreach (out IN LISTS outputs)
            set("OUT_${out}" "${OUT_${out}}" PARENT_SCOPE)
        endforeach ()
    endif ()

    # Create the filter's library target
    if (ARG_TYPE STREQUAL "static_library")
        add_library("${TARGET}" STATIC IMPORTED GLOBAL)
        set_target_properties("${TARGET}" PROPERTIES IMPORTED_LOCATION "${local_out_${ARG_TYPE}}")
    else ()
        add_library("${TARGET}" STATIC ${local_out_${ARG_TYPE}})
        set_property(TARGET "${TARGET}" PROPERTY POSITION_INDEPENDENT_CODE ON)
        set_property(TARGET "${TARGET}" PROPERTY LINKER_LANGUAGE CXX)
        if (ARG_TYPE STREQUAL "c_source")
            set_source_files_properties("${local_out_${ARG_TYPE}}" PROPERTIES SKIP_LINTING ON)
        endif ()

        if (NOT Halide_NO_DEFAULT_FLAGS)
            # Silence many useless warnings in generated C++ code compilation
            target_compile_options(
                "${TARGET}"
                PRIVATE $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wno-psabi>
            )
        endif ()
        _Halide_fix_xcode("${TARGET}")
    endif ()

    add_custom_target("${TARGET}.update" DEPENDS ${output_files})
    set_property(TARGET "${TARGET}.update" PROPERTY FOLDER "Halide Internal")
    add_dependencies("${TARGET}" "${TARGET}.update")

    target_link_libraries("${TARGET}" INTERFACE "${ARG_USE_RUNTIME}")
    add_dependencies("${TARGET}" "${ARG_USE_RUNTIME}")

    if (NOT ARG_TYPE STREQUAL "c_source")
        _Halide_add_targets_to_runtime("${ARG_USE_RUNTIME}" TARGETS ${ARG_TARGETS})
    endif ()

    if (NOT ARG_INTERNAL)
        target_sources(
            "${TARGET}"
            INTERFACE
            FILE_SET HEADERS BASE_DIRS "${ARG_OUTPUT_DIR}" FILES "${local_out_c_header}"
        )
    endif ()
endfunction()

function(_Halide_lipo)
    cmake_parse_arguments(PARSE_ARGV 0 ARG "OVERWRITE" "TARGET" "INPUTS")

    set(merged_libs ${ARG_INPUTS})

    list(TRANSFORM merged_libs
        REPLACE "^(.+)$" "$<TARGET_FILE:\\1>"
        OUTPUT_VARIABLE merged_libs_files
    )

    if (ARG_OVERWRITE)
        list(APPEND merged_libs_files "$<TARGET_FILE:${ARG_TARGET}>")
    endif ()

    find_program(LIPO lipo REQUIRED)
    add_custom_command(
        TARGET "${ARG_TARGET}"
        POST_BUILD
        COMMAND "${LIPO}" -create ${merged_libs_files} -output "$<TARGET_FILE:${ARG_TARGET}>"
        VERBATIM
    )

    list(TRANSFORM merged_libs
        REPLACE "^(.+)$" "$<COMPILE_ONLY:\\1>"
        OUTPUT_VARIABLE merged_libs_targets
    )
    target_link_libraries("${ARG_TARGET}" INTERFACE ${merged_libs_targets})

    ## Visual Studio and Xcode lack any way to specify that the link step of
    # building a target has dependencies outside the object files that go inside
    # the target. CMake models this with LINK_DEPENDS, which only has an effect
    # on the Ninja and Makefile generators. However, it does not consider static
    # libraries to have a link step! So instead, we create a dummy file and use
    # OBJECT_DEPENDS (subject to the same generator restrictions).

    if (NOT CMAKE_GENERATOR MATCHES "Ninja|Make")
        message(
            WARNING "Generator ${CMAKE_GENERATOR} does not support OBJECT_DEPENDS! "
            "${ARG_TARGET} will not be rebuilt accurately in incremental builds."
        )
    endif ()

    set(sources "")
    foreach (lib IN LISTS merged_libs)
        get_property(lib_sources TARGET "${lib}" PROPERTY SOURCES)
        foreach (source IN LISTS lib_sources)
            cmake_path(ABSOLUTE_PATH source BASE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
            list(APPEND sources ${source})
        endforeach ()
    endforeach ()

    string(MAKE_C_IDENTIFIER "Halide_lipo_dummy_symbol_${ARG_TARGET}" dummy_symbol)
    set(dep_src "${CMAKE_CURRENT_BINARY_DIR}/${dummy_symbol}.cpp")
    file(CONFIGURE
        OUTPUT "${dep_src}"
        CONTENT [[
    /* suppresses warning from ranlib */
    void @dummy_symbol@() {}
    ]]
        @ONLY
    )
    target_sources("${ARG_TARGET}" PRIVATE "${dep_src}")
    set_source_files_properties("${dep_src}" PROPERTIES OBJECT_DEPENDS "${sources}")
endfunction()

function(_Halide_compute_generator_cmd)
    cmake_parse_arguments(PARSE_ARGV 0 ARG "" "FROM;OUT_COMMAND;OUT_DEPENDS" "ENVIRONMENT")

    if (NOT ARG_FROM)
        message(FATAL_ERROR "Missing FROM argument specifying a Halide generator target")
    endif ()

    if (NOT TARGET "${ARG_FROM}")
        # FROM is usually an unqualified name; if we are crosscompiling, we might need a
        # fully-qualified name, so add the default package name and retry
        set(FQ_ARG_FROM "${PROJECT_NAME}::halide_generators::${ARG_FROM}")
        if (NOT TARGET "${FQ_ARG_FROM}")
            message(FATAL_ERROR "Unable to locate FROM as either ${ARG_FROM} or ${FQ_ARG_FROM}")
        endif ()

        set(ARG_FROM "${FQ_ARG_FROM}")
    endif ()

    get_property(py_src TARGET "${ARG_FROM}" PROPERTY Halide_PYTHON_GENERATOR_SOURCE)
    if (NOT py_src)
        _Halide_generator_invocation(gen_cmd "${ARG_FROM}" ENVIRONMENT ${ARG_ENVIRONMENT})
        set("${ARG_OUT_COMMAND}" ${gen_cmd} PARENT_SCOPE)
        set("${ARG_OUT_DEPENDS}" "${ARG_FROM}" PARENT_SCOPE)
        return()
    endif ()

    # TODO: Python Generators need work to support crosscompiling (https://github.com/halide/Halide/issues/7014)
    if (NOT TARGET Halide::Python)
        message(
            FATAL_ERROR "Missing Halide::Python. Load the Python component "
            "in find_package() or set WITH_PYTHON_BINDINGS=ON if in tree."
        )
    endif ()

    if (NOT TARGET Python::Interpreter)
        message(FATAL_ERROR "Missing Python::Interpreter. Missing call to find_package(Python 3)?")
    endif ()

    set(cache_env_assign "")
    if (Halide_CACHE_DIR)
        set(cache_env_assign "HL_CACHE_DIR=${Halide_CACHE_DIR}")
    endif ()

    set("${ARG_OUT_COMMAND}"
        ${CMAKE_COMMAND} -E env
        "PYTHONPATH=$<PATH:NORMAL_PATH,$<TARGET_FILE_DIR:Halide::Python>/..>" ${cache_env_assign}
        ${ARG_ENVIRONMENT} -- ${Halide_PYTHON_LAUNCHER} "$<TARGET_FILE:Python::Interpreter>"
        $<SHELL_PATH:${py_src}> PARENT_SCOPE
    )
    set("${ARG_OUT_DEPENDS}" ${ARG_FROM} Halide::Python ${py_src} PARENT_SCOPE)
endfunction()

function(_Halide_set_osx_arch TARGET TRIPLE)
    if (APPLE)
        if (TRIPLE MATCHES "^arm-64-(macos|osx|ios)([0-9]+(\\.[0-9]+)*)?$")
            set_property(TARGET "${TARGET}" PROPERTY OSX_ARCHITECTURES "arm64")
        elseif (TRIPLE MATCHES "^arm-64-(macos|osx|ios)([0-9]+(\\.[0-9]+)*)?-arm64e$")
            set_property(TARGET "${TARGET}" PROPERTY OSX_ARCHITECTURES "arm64e")
        elseif (TRIPLE MATCHES "^arm-64-(macos|osx|ios)([0-9]+(\\.[0-9]+)*)?-arm64e_x1$")
            set_property(TARGET "${TARGET}" PROPERTY OSX_ARCHITECTURES "arm64e.x1")
        elseif (TRIPLE MATCHES "^x86-64-(macos|osx|ios)([0-9]+(\\.[0-9]+)*)?$")
            set_property(TARGET "${TARGET}" PROPERTY OSX_ARCHITECTURES "x86_64")
        else ()
            message(FATAL_ERROR "Could not set OSX_ARCHITECTURES for ${TRIPLE}")
        endif ()
    endif ()
endfunction()

##
# Function to generate a C++ stub header from a Halide generator.
#
# Stubs allow one Generator to compose another at Halide compile time by
# inlining the sub-generator's pipeline definition. The stub header provides
# a type-safe C++ interface (Inputs, Outputs, GeneratorParams structs and a
# static generate() method) for the sub-generator.
#
# The generated <name>.stub.h must be available when compiling the composite
# generator, and the composite generator executable must link the component
# generators' sources so that their HALIDE_REGISTER_GENERATOR factory
# functions are present at link time.
#
# Usage:
#   add_halide_stub(<target> FROM <generator_target>
#                   [GENERATOR <name>]
#                   [OUTPUT_DIR <dir>])
#
# The GENERATOR name defaults to TARGET and controls both the -g flag and the
# output filename (<GENERATOR>.stub.h).
##

function(add_halide_stub TARGET)
    set(options "")
    set(oneValueArgs FROM GENERATOR OUTPUT_DIR)
    set(multiValueArgs "")
    cmake_parse_arguments(ARG "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    if (NOT ARG_FROM)
        message(FATAL_ERROR "add_halide_stub requires FROM specifying a generator target")
    endif ()

    if (NOT ARG_GENERATOR)
        set(ARG_GENERATOR "${TARGET}")
    endif ()

    if (NOT ARG_OUTPUT_DIR)
        set(ARG_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}")
    endif ()

    cmake_path(SET ARG_OUTPUT_DIR "${ARG_OUTPUT_DIR}")
    cmake_path(ABSOLUTE_PATH ARG_OUTPUT_DIR BASE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" NORMALIZE)

    _Halide_compute_generator_cmd(
        FROM "${ARG_FROM}"
        OUT_COMMAND generator_cmd
        OUT_DEPENDS generator_cmd_deps
    )

    # Absolute path to the generated stub header.
    cmake_path(SET stub_file NORMALIZE "${ARG_OUTPUT_DIR}/${ARG_GENERATOR}.stub.h")

    # Relative path for add_custom_command OUTPUT (avoids Xcode .rule file collisions).
    cmake_path(RELATIVE_PATH stub_file
        BASE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
        OUTPUT_VARIABLE stub_file_rel
    )

    add_custom_command(
        OUTPUT "${stub_file_rel}"
        COMMAND
            ${generator_cmd}
            -g "${ARG_GENERATOR}"
            -n "${ARG_GENERATOR}"
            -o "${ARG_OUTPUT_DIR}"
            -e cpp_stub
        DEPENDS ${generator_cmd_deps}
        VERBATIM
    )

    add_library("${TARGET}" INTERFACE)
    add_custom_target("${TARGET}.update" DEPENDS "${stub_file}")
    set_property(TARGET "${TARGET}.update" PROPERTY FOLDER "Halide Internal")
    add_dependencies("${TARGET}" "${TARGET}.update")
    target_sources(
        "${TARGET}"
        INTERFACE
        FILE_SET HEADERS BASE_DIRS "${ARG_OUTPUT_DIR}" FILES "${stub_file}"
    )
endfunction()

##
# Function to simplify writing the CMake rules for invoking a generator executable
# and getting a usable CMake library out of it.
##

function(add_halide_library TARGET)
    ##
    # Set up argument parsing for extra outputs.
    ##

    # See Module.cpp for list of extra outputs. The following outputs intentionally do not appear:
    # - `c_header` is always generated
    # - `cpp_stub` is handled by add_halide_stub()
    # - `object` is selected for CMake-target-compile
    # - `static_library` is selected for cross-compile
    set(extra_output_names
        # keep-sorted start
        ASSEMBLY
        BITCODE
        COMPILER_LOG
        CONCEPTUAL_STMT
        CONCEPTUAL_STMT_HTML
        C_SOURCE
        DEVICE_CODE
        FEATURIZATION
        FUNCTION_INFO_HEADER
        HLPIPE
        LLVM_ASSEMBLY
        PYTHON_EXTENSION
        PYTORCH_WRAPPER
        REGISTRATION
        SCHEDULE
        STMT
        STMT_HTML
        # keep-sorted end
    )

    ##
    # Parse the arguments and set defaults for missing values.
    ##

    set(features_args FEATURES)
    foreach (arch IN ITEMS x86 arm powerpc hexagon wasm riscv)
        foreach (bits IN ITEMS 32 64)
            foreach (os IN ITEMS
                linux
                windows
                macos
                osx
                android
                ios
                qurt
                noos
                fuchsia
                wasmrt
                freebsd
            )
                list(APPEND features_args "FEATURES[${arch}-${bits}-${os}]")
            endforeach ()
        endforeach ()
    endforeach ()
    foreach (os IN ITEMS ios macos osx)
        list(APPEND features_args "FEATURES[arm-64-${os}-arm64e]")
        list(APPEND features_args "FEATURES[arm-64-${os}-arm64e_x1]")
    endforeach ()

    set(options C_BACKEND GRADIENT_DESCENT)
    set(oneValueArgs
        FILE_BASE_NAME FROM GENERATOR FUNCTION_NAME NAMESPACE OUTPUT_DIR USE_RUNTIME AUTOSCHEDULER
        HEADER ${extra_output_names} NO_THREADS NO_DL_LIBS
    )
    set(multiValueArgs DEPENDS ENVIRONMENT TARGETS PARAMS PLUGINS ${features_args})
    cmake_parse_arguments(ARG "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    if (NOT "${ARG_UNPARSED_ARGUMENTS}" STREQUAL "")
        message(
            AUTHOR_WARNING "Arguments to add_halide_library were not recognized: ${ARG_UNPARSED_ARGUMENTS}"
        )
    endif ()

    set(nonEmptyArgs ${oneValueArgs})
    list(REMOVE_ITEM nonEmptyArgs AUTOSCHEDULER FUNCTION_NAME GENERATOR NAMESPACE USE_RUNTIME)
    foreach (name IN LISTS ARG_KEYWORDS_MISSING_VALUES)
        if (name IN_LIST nonEmptyArgs)
            message(AUTHOR_WARNING "The argument ${name} passed to add_halide_library is undefined")
        endif ()
    endforeach ()

    if (ARG_C_BACKEND AND ARG_TARGETS)
        message(
            AUTHOR_WARNING "The C backend sources will be compiled with the current CMake toolchain."
        )
    endif ()

    if (NOT ARG_FILE_BASE_NAME)
        set(ARG_FILE_BASE_NAME "${TARGET}")
    endif ()

    if (NOT ARG_GENERATOR)
        set(ARG_GENERATOR "${TARGET}")
    endif ()

    if (NOT ARG_FUNCTION_NAME)
        set(ARG_FUNCTION_NAME "${TARGET}")
    endif ()

    cmake_path(SET ARG_OUTPUT_DIR "${ARG_OUTPUT_DIR}")
    cmake_path(ABSOLUTE_PATH ARG_OUTPUT_DIR BASE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" NORMALIZE)
    file(MAKE_DIRECTORY "${ARG_OUTPUT_DIR}")

    if (ARG_NAMESPACE)
        set(ARG_FUNCTION_NAME "${ARG_NAMESPACE}::${ARG_FUNCTION_NAME}")
    endif ()

    # If no TARGETS argument, use Halide_TARGET instead
    if (NOT ARG_TARGETS)
        set(ARG_TARGETS "${Halide_TARGET}")
    endif ()

    # If still no TARGET, try to use host, but if that would
    # cross-compile, then default to 'cmake' and warn.
    if (NOT ARG_TARGETS)
        if (Halide_HOST_TARGET STREQUAL Halide_CMAKE_TARGET)
            set(ARG_TARGETS host)
        else ()
            message(
                AUTHOR_WARNING "Targets must be manually specified to add_halide_library when cross-compiling. "
                "The default 'host' target ${Halide_HOST_TARGET} differs from the active CMake "
                "target ${Halide_CMAKE_TARGET}. Using ${Halide_CMAKE_TARGET} to compile ${TARGET}. "
                "This might result in performance degradation from missing arch flags (eg. avx)."
            )
            set(ARG_TARGETS cmake)
        endif ()
    endif ()

    _Halide_validate_multitarget(common_triple ${ARG_TARGETS})

    _Halide_is_crosscompiling(is_crosscompiling "${common_triple}")
    _Halide_get_platform_extensions(object_extension static_library_extension "${common_triple}")

    ##
    # Set up the runtime library, if needed
    ##

    if (ARG_C_BACKEND)
        # The C backend does not provide a runtime, so just supply headers.
        if (ARG_USE_RUNTIME)
            message(AUTHOR_WARNING "The C backend does not use a runtime.")
        endif ()
        set(ARG_USE_RUNTIME Halide::Runtime)
    elseif (NOT ARG_USE_RUNTIME)
        # If we're not using an existing runtime, create one.
        set(runtime_args "")
        if (DEFINED ARG_NO_THREADS)
            list(APPEND runtime_args NO_THREADS "${ARG_NO_THREADS}")
        endif ()
        if (DEFINED ARG_NO_DL_LIBS)
            list(APPEND runtime_args NO_DL_LIBS "${ARG_NO_DL_LIBS}")
        endif ()

        add_halide_runtime(
            "${TARGET}.runtime"
            FILE_BASE_NAME "${ARG_FILE_BASE_NAME}.runtime"
            OUTPUT_DIR "${ARG_OUTPUT_DIR}"
            NO_DEFAULT_TARGETS
            TARGETS ${ARG_TARGETS} ${runtime_args}
        )

        set(ARG_USE_RUNTIME "${TARGET}.runtime")
    elseif (NOT TARGET ${ARG_USE_RUNTIME})
        message(FATAL_ERROR "Invalid runtime target ${ARG_USE_RUNTIME}")
    endif ()

    ##
    # Determine which outputs the generator call will emit.
    ##

    if (ARG_C_BACKEND)
        set(library_type c_source)
    elseif (is_crosscompiling)
        set(library_type static_library)
    else ()
        set(library_type object)
    endif ()

    # Add in extra outputs using the table defined at the start of this function
    set(extra_outputs "")
    foreach (out IN LISTS extra_output_names)
        if (ARG_${out})
            string(TOLOWER "${out}" out)
            list(APPEND extra_outputs ${out})
        endif ()
    endforeach ()

    ##
    # Attach an autoscheduler if the user requested it
    ##

    if (ARG_AUTOSCHEDULER)
        if ("${ARG_AUTOSCHEDULER}" MATCHES "::")
            # Autoscheduler plugins are compiled targets that live in their own
            # HalideAutoschedulers package; lazily load it if it hasn't already
            # been (e.g. while cross-compiling).
            if (NOT TARGET "${ARG_AUTOSCHEDULER}")
                find_package(HalideAutoschedulers REQUIRED HINTS "${_Halide_AUTOSCHEDULERS_DIR}")
            endif ()
            if (NOT TARGET "${ARG_AUTOSCHEDULER}")
                message(FATAL_ERROR "Autoscheduler ${ARG_AUTOSCHEDULER} does not exist.")
            endif ()

            # Convention: if the argument names a target like "Namespace::Scheduler" then
            # it is assumed to be a MODULE target providing a scheduler named "Scheduler".
            list(APPEND ARG_PLUGINS "${ARG_AUTOSCHEDULER}")
            string(REGEX REPLACE ".*::(.*)" "\\1" ARG_AUTOSCHEDULER "${ARG_AUTOSCHEDULER}")
        elseif (NOT ARG_PLUGINS)
            message(
                AUTHOR_WARNING "AUTOSCHEDULER set to a scheduler name but no plugins were loaded"
            )
        endif ()
        list(PREPEND ARG_PARAMS "autoscheduler=${ARG_AUTOSCHEDULER}")
    endif ()

    ##
    # Main library target for filter.
    ##

    foreach (assignment IN LISTS ARG_ENVIRONMENT)
        if (NOT assignment MATCHES "^[A-Za-z_][A-Za-z0-9_]*=")
            message(
                FATAL_ERROR "ENVIRONMENT entries must have the form VAR=value, got: ${assignment}"
            )
        endif ()
    endforeach ()
    _Halide_compute_generator_cmd(
        FROM "${ARG_FROM}"
        ENVIRONMENT ${ARG_ENVIRONMENT}
        OUT_COMMAND generator_cmd
        OUT_DEPENDS generator_cmd_deps
    )

    set(generator_args
        COMMAND ${generator_cmd}  #
        DEPENDS ${generator_cmd_deps} ${ARG_DEPENDS}  #
        EXTRA_OUTPUTS ${extra_outputs}  #
        FUNCTION_NAME "${ARG_FUNCTION_NAME}"  #
        GENERATOR "${ARG_GENERATOR}"  #
        GRADIENT_DESCENT "${ARG_GRADIENT_DESCENT}"  #
        OUTPUT_DIR "${ARG_OUTPUT_DIR}"  #
        PARAMS ${ARG_PARAMS}  #
        PLUGINS ${ARG_PLUGINS}  #
        TYPE "${library_type}"  #
        USE_RUNTIME "${ARG_USE_RUNTIME}"  #
    )

    list(JOIN ARG_FEATURES "-" ARG_FEATURES)

    # Clear output lists
    foreach (output IN LISTS extra_outputs)
        set(OUT_${output} "")
    endforeach ()

    _Halide_cmake_deployment_target(cmake_min_os "${common_triple}" "${is_crosscompiling}")

    list(LENGTH Halide_CMAKE_TARGET num_platforms)
    if (common_triple STREQUAL "cmake" AND num_platforms GREATER 1)
        set(merged_base "")
        set(merged_libs "")
        set(have_public_outputs FALSE)

        foreach (triple IN LISTS Halide_CMAKE_TARGET)
            set(features_arch "ARG_FEATURES[${triple}]")
            set(features_arch "${${features_arch}}")
            if (features_arch)
                list(TRANSFORM features_arch PREPEND "${triple}-" OUTPUT_VARIABLE targets_arch)
            else ()
                set(targets_arch "${triple}")
            endif ()

            list(TRANSFORM targets_arch APPEND "-${ARG_FEATURES}")
            list(TRANSFORM targets_arch REPLACE "-$" "")
            _Halide_apply_min_os(targets_arch "${cmake_min_os}" ${targets_arch})

            set(slice_args "")
            if (NOT merged_base AND NOT ARG_C_BACKEND)
                set(this_lib "${TARGET}")
                set(merged_base "${this_lib}")
            else ()
                set(this_lib "${TARGET}-${triple}")
                list(APPEND merged_libs "${this_lib}")
            endif ()

            if (NOT have_public_outputs)
                set(file_base_name "${ARG_FILE_BASE_NAME}")
                set(have_public_outputs TRUE)
            else ()
                set(file_base_name "${ARG_FILE_BASE_NAME}-${triple}")
                list(APPEND slice_args INTERNAL)
            endif ()

            # Appends to OUT_c_header, OUT_<extra-output>, etc.
            _Halide_library_from_generator(
                "${this_lib}" ${generator_args}
                FILE_BASE_NAME "${file_base_name}"
                TARGETS ${targets_arch} ${slice_args}
            )
            _Halide_set_osx_arch("${this_lib}" "${triple}")
        endforeach ()

        if (ARG_C_BACKEND)
            add_library("${TARGET}" STATIC)
            _Halide_lipo(TARGET "${TARGET}" INPUTS ${merged_libs})
        else ()
            _Halide_lipo(TARGET "${merged_base}" INPUTS ${merged_libs} OVERWRITE)
        endif ()
    else ()
        list(TRANSFORM ARG_TARGETS REPLACE "cmake" "${Halide_CMAKE_TARGET}")
        if (ARG_FEATURES)
            list(TRANSFORM ARG_TARGETS APPEND "-${ARG_FEATURES}")
        endif ()
        _Halide_apply_min_os(ARG_TARGETS "${cmake_min_os}" ${ARG_TARGETS})

        # Appends to OUT_c_header, OUT_<extra-output>, etc.
        _Halide_library_from_generator(
            "${TARGET}" ${generator_args}
            FILE_BASE_NAME "${ARG_FILE_BASE_NAME}"
            TARGETS ${ARG_TARGETS}
        )
    endif ()

    # Save metadata on the library target for downstream helpers.
    set_property(DIRECTORY APPEND PROPERTY Halide_BUILDSYSTEM_TARGETS "${TARGET}") # nolint
    set_property(TARGET "${TARGET}" PROPERTY Halide_LIBRARY_RUNTIME_TARGET "${ARG_USE_RUNTIME}")
    set_property(TARGET "${TARGET}" PROPERTY Halide_LIBRARY_FUNCTION_NAME "${ARG_FUNCTION_NAME}")
    set_property(TARGET "${TARGET}" PROPERTY Halide_LIBRARY_TARGETS "${ARG_TARGETS}")
    set_property(TARGET "${TARGET}" PROPERTY Halide_LIBRARY_FILE_BASE_NAME "${ARG_FILE_BASE_NAME}")
    set_property(TARGET "${TARGET}" PROPERTY Halide_LIBRARY_OUTPUT_DIR "${ARG_OUTPUT_DIR}")
    if ("python_extension" IN_LIST extra_outputs)
        list(GET OUT_python_extension 0 py_ext_cpp) # These files should always be identical
        set_property(TARGET "${TARGET}"
            PROPERTY Halide_LIBRARY_PYTHON_EXTENSION_CPP "${py_ext_cpp}"
        )
    endif ()

    # Propagate outputs
    if (ARG_HEADER)
        set(${ARG_HEADER} "${OUT_c_header}")
    endif ()

    foreach (output IN LISTS extra_outputs)
        string(TOUPPER "ARG_${output}" outvar_arg)
        if (${outvar_arg})
            set("${${outvar_arg}}" ${OUT_${output}} PARENT_SCOPE)
        endif ()
    endforeach ()
endfunction()

function(_Halide_validate_multitarget OUT_TRIPLE)
    list(LENGTH ARGN len)
    if (len LESS 1)
        message(FATAL_ERROR "Must supply at least one target")
    endif ()

    set(triple "")
    set(all_features "")
    foreach (target IN LISTS ARGN)
        if (target MATCHES "^(host|cmake|[^-]+-[^-]+-[^-]+)((-[^-]+)*)$")
            set(this_triple "${CMAKE_MATCH_1}")
            set(rest "${CMAKE_MATCH_2}")
            if (this_triple MATCHES "^arm-64-(macos|osx|ios)([0-9]+(\\.[0-9]+)*)?$")
                if (rest MATCHES "-arm64e_x1($|-)")
                    string(APPEND this_triple "-arm64e_x1")
                    string(REGEX REPLACE "-arm64e_x1($|-)" "\\1" rest "${rest}")
                    string(REGEX REPLACE "-arm64e($|-)" "\\1" rest "${rest}")
                elseif (rest MATCHES "-arm64e($|-)")
                    string(APPEND this_triple "-arm64e")
                    string(REGEX REPLACE "-arm64e($|-)" "\\1" rest "${rest}")
                endif ()
            endif ()
            list(APPEND all_features ${rest})
            if (NOT triple)
                set(triple "${this_triple}")
            elseif (NOT this_triple STREQUAL triple)
                message(
                    FATAL_ERROR "Multi-target entry `${target}` does not match earlier triple `${triple}`"
                )
            endif ()
        else ()
            message(FATAL_ERROR "TARGET `${target}` is malformed")
        endif ()
    endforeach ()

    list(LENGTH Halide_CMAKE_TARGET num_platforms)
    if (num_platforms GREATER 1)
        if (triple STREQUAL "host" AND "${Halide_HOST_TARGET}" IN_LIST Halide_CMAKE_TARGET)
            set(triple "cmake")
        endif ()
        if (triple STREQUAL "cmake" AND NOT all_features STREQUAL "")
            message(
                FATAL_ERROR "Multiarch builds cannot include features in the target list. "
                "Use FEATURES[arch] instead. "
                "Halide_CMAKE_TARGET=${Halide_CMAKE_TARGET} and saw TARGETS ${ARGN}."
            )
        endif ()
    endif ()

    set(${OUT_TRIPLE} "${triple}" PARENT_SCOPE)
endfunction()

function(add_halide_python_extension_library TARGET)
    set(options "")
    set(oneValueArgs MODULE_NAME)
    set(multiValueArgs HALIDE_LIBRARIES)
    cmake_parse_arguments(ARG "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    if (NOT ARG_MODULE_NAME)
        set(ARG_MODULE_NAME "${TARGET}")
    endif ()

    if (NOT ARG_HALIDE_LIBRARIES)
        message(FATAL_ERROR "HALIDE_LIBRARIES must be specified")
    endif ()

    _Halide_generator_invocation(genrt_cmd Halide::GenRT)

    set(runtimes "")
    set(pycpps "")
    set(function_names "")  # space-separated X-macros
    foreach (lib IN LISTS ARG_HALIDE_LIBRARIES)
        if (NOT TARGET "${lib}")
            message(FATAL_ERROR "${lib} is not a valid target")
        endif ()

        get_property(runtime_used TARGET ${lib} PROPERTY Halide_LIBRARY_RUNTIME_TARGET)
        if (NOT runtime_used)
            message(FATAL_ERROR "${lib} does not appear to have a Halide Runtime specified")
        endif ()
        list(APPEND runtimes ${runtime_used})

        get_property(function_name TARGET ${lib} PROPERTY Halide_LIBRARY_FUNCTION_NAME)
        if (NOT function_name)
            message(FATAL_ERROR "${lib} does not appear to have a Function name specified")
        endif ()
        # Strip C++ namespace(s), if any
        string(REGEX REPLACE ".*::(.*)" "\\1" function_name "${function_name}")
        string(APPEND function_names " X(${function_name})")

        get_property(pycpp TARGET ${lib} PROPERTY Halide_LIBRARY_PYTHON_EXTENSION_CPP)
        if (NOT pycpp)
            message(
                FATAL_ERROR "${lib} must be built with PYTHON_EXTENSION specified in order to use it with add_halide_python_extension_library()"
            )
        endif ()
        list(APPEND pycpps ${pycpp})
    endforeach ()

    list(REMOVE_DUPLICATES runtimes)
    list(LENGTH runtimes len)
    if (NOT len EQUAL 1)
        message(
            FATAL_ERROR "${TARGET} requires all libraries to use the same Halide Runtime, but saw ${len}: ${runtimes}"
        )
    endif ()

    set(pyext_runtime_name ${TARGET}_module_definition)
    set(pyext_module_definition_src "${CMAKE_CURRENT_BINARY_DIR}/${pyext_runtime_name}.py.cpp")

    add_custom_command(
        OUTPUT ${pyext_module_definition_src}
        COMMAND
            ${genrt_cmd} -r "${pyext_runtime_name}" -e python_extension -o "${CMAKE_CURRENT_BINARY_DIR}"
            target=host
        DEPENDS Halide::GenRT
        VERBATIM
    )

    find_package(Python 3.12 REQUIRED COMPONENTS Interpreter Development.SABIModule)
    if (NOT Python_INTERPRETER_ID STREQUAL "Python" OR Python_SOABI MATCHES "(cpython-|cp)[0-9]+t")
        message(
            FATAL_ERROR "Halide Python extensions require regular (GIL-enabled) CPython 3.12 or newer."
        )
    endif ()
    Python_add_library(
        ${TARGET}
        MODULE
        USE_SABI 3.12
        WITH_SOABI ${pycpps} ${pyext_module_definition_src}
    )
    target_link_libraries(${TARGET} PRIVATE ${ARG_HALIDE_LIBRARIES})
    # Generated modules expose halide.runtime.Kernel objects. Keep an in-tree
    # runtime module available for tests; installed consumers satisfy this as a
    # Python package dependency instead of a native link dependency.
    if (TARGET Halide_PythonRuntime)
        add_dependencies(${TARGET} Halide_PythonRuntime)
    endif ()
    target_compile_definitions(
        ${TARGET}
        PRIVATE
        # Skip the default module-definition code in each file
        HALIDE_PYTHON_EXTENSION_OMIT_MODULE_DEFINITION
        # Gotta explicitly specify the module name and function(s) for this mode
        HALIDE_PYTHON_EXTENSION_MODULE_NAME=${ARG_MODULE_NAME}
        "HALIDE_PYTHON_EXTENSION_FUNCTIONS=${function_names}"
    )
    target_compile_features(${TARGET} PRIVATE cxx_std_17)
    set_target_properties(${TARGET} PROPERTIES OUTPUT_NAME ${ARG_MODULE_NAME})
    _Halide_target_export_single_symbol(${TARGET} "PyInit_${ARG_MODULE_NAME}")
endfunction()

##
# Function for ensuring that Halide.dll is visible to the generator
##

function(_Halide_place_dll GEN)
    if (NOT WIN32)
        return()
    endif ()

    # Short circuit so that Halide::Halide isn't checked when importing a generator from another CMake project
    get_property(is_imported TARGET ${GEN} PROPERTY IMPORTED)
    if (is_imported)
        return()
    endif ()

    get_property(has_post_build TARGET ${GEN} PROPERTY Halide_GENERATOR_HAS_POST_BUILD)
    if (has_post_build)
        return()
    endif ()

    # Here GEN is not IMPORTED, which means that it must be linked
    # to Halide::Halide and therefore Halide::Halide must exist.
    get_property(halide_type TARGET Halide::Halide PROPERTY TYPE)
    if (NOT halide_type STREQUAL "SHARED_LIBRARY")
        return()
    endif ()

    add_custom_command(
        TARGET ${GEN}
        POST_BUILD
        COMMAND
            powershell -NoProfile -ExecutionPolicy Bypass
            -File "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/MutexCopy.ps1"
            -src "$<TARGET_FILE:Halide::Halide>"
            -dstDir "$<TARGET_FILE_DIR:${GEN}>"
        VERBATIM
    )
    set_property(TARGET ${GEN} PROPERTY Halide_GENERATOR_HAS_POST_BUILD 1)
endfunction()

##
# Function for creating a standalone runtime from a generator.
##

function(add_halide_runtime RT)
    set(options NO_DEFAULT_TARGETS)
    set(oneValueArgs FILE_BASE_NAME NO_THREADS NO_DL_LIBS OUTPUT_DIR)
    set(multiValueArgs TARGETS PARAMS)
    cmake_parse_arguments(ARG "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    if (NOT ARG_FILE_BASE_NAME)
        set(ARG_FILE_BASE_NAME "${RT}")
    endif ()

    _Halide_generator_invocation(genrt_cmd Halide::GenRT)

    # OUTPUT_DIR is an absolute path. Compute a relative prefix for
    # add_custom_command OUTPUT paths to avoid Xcode .rule file collisions.
    cmake_path(SET ARG_OUTPUT_DIR "${ARG_OUTPUT_DIR}")
    cmake_path(ABSOLUTE_PATH ARG_OUTPUT_DIR BASE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" NORMALIZE)
    cmake_path(RELATIVE_PATH ARG_OUTPUT_DIR
        BASE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
        OUTPUT_VARIABLE output_prefix
    )
    if (output_prefix)
        string(APPEND output_prefix "/")
    endif ()

    # If no TARGETS argument, use Halide_TARGET instead
    if (NOT ARG_TARGETS)
        set(ARG_TARGETS "${Halide_TARGET}")
    endif ()

    # The default of NO_THREADS/NO_DL_LIBS is OFF unless Halide_RUNTIME_NO_THREADS/NO_DL_LIBS is defined globally
    if (NOT DEFINED ARG_NO_THREADS)
        set(ARG_NO_THREADS ${Halide_RUNTIME_NO_THREADS})
    endif ()
    if (NOT DEFINED ARG_NO_DL_LIBS)
        set(ARG_NO_DL_LIBS ${Halide_RUNTIME_NO_DL_LIBS})
    endif ()

    _Halide_validate_multitarget(common_triple ${ARG_TARGETS})

    _Halide_is_crosscompiling(is_crosscompiling "${common_triple}")
    _Halide_get_platform_extensions(object_extension static_library_extension "${common_triple}")

    # We defer reading the list of targets for which to generate a common
    # runtime to CMake _generation_ time. This prevents issues where a lower
    # GCD is required by a later Halide library linking to this runtime.
    set(target_list "$<TARGET_GENEX_EVAL:${RT},$<TARGET_PROPERTY:${RT},Halide_RT_TARGETS>>")

    # Remove features that should not be attached to a runtime
    # TODO: The fact that removing profile fixes a duplicate symbol linker error on Windows smells like a bug.
    set(target_list
        "$<LIST:TRANSFORM,${target_list},REPLACE,-(user_context|no_asserts|no_bounds_query|no_runtime|profile),>"
    )

    _Halide_cmake_deployment_target(cmake_min_os "${common_triple}" "${is_crosscompiling}")

    if (is_crosscompiling)
        set(GEN_OUTS "${output_prefix}${ARG_FILE_BASE_NAME}${static_library_extension}")
        add_custom_command(
            OUTPUT "${GEN_OUTS}"
            COMMAND
                ${genrt_cmd} -r "${ARG_FILE_BASE_NAME}" -o "${ARG_OUTPUT_DIR}"
                "target=$<JOIN:$<REMOVE_DUPLICATES:${target_list}>,$<COMMA>>"
                ${ARG_PARAMS}
            DEPENDS Halide::GenRT
            VERBATIM
        )
        add_custom_target("${RT}.update" DEPENDS "${GEN_OUTS}")
        set_property(TARGET "${RT}.update" PROPERTY FOLDER "Halide Internal")

        add_library("${RT}" STATIC IMPORTED GLOBAL)
        add_dependencies("${RT}" "${RT}.update")

        set_target_properties("${RT}"
            PROPERTIES
            IMPORTED_LOCATION "${CMAKE_CURRENT_BINARY_DIR}/${GEN_OUTS}"
        )
    else ()
        list(LENGTH Halide_CMAKE_TARGET num_platforms)
        if (common_triple STREQUAL "cmake" AND num_platforms GREATER 1)
            set(base_rt "")
            set(arch_rt "")
            foreach (triple IN LISTS Halide_CMAKE_TARGET)
                _Halide_apply_min_os(triple_with_min_os "${cmake_min_os}" "${triple}")
                string(REGEX
                    REPLACE "^([^-]+-[^-]+-(macos|osx|ios))($|-)"
                    "\\1([0-9]+([.][0-9]+)*)?\\3"
                    triple_pattern
                    "${triple}"
                )
                set(arch_target_list
                    "$<LIST:TRANSFORM,${target_list},REPLACE,cmake,${triple_with_min_os}>"
                )
                set(arch_target_list
                    "$<FILTER:${arch_target_list},INCLUDE,^${triple_pattern}($|-)>"
                )
                if (NOT triple MATCHES "-arm64e(_x1)?$")
                    set(arch_target_list "$<FILTER:${arch_target_list},EXCLUDE,-arm64e(_x1)?($|-)>")
                elseif (NOT triple MATCHES "-arm64e_x1$")
                    set(arch_target_list "$<FILTER:${arch_target_list},EXCLUDE,-arm64e_x1($|-)>")
                endif ()

                if (NOT base_rt)
                    set(this_rt "${RT}")
                    set(base_rt "${this_rt}")
                else ()
                    set(this_rt "${RT}-${triple}")
                    list(APPEND arch_rt "${this_rt}")
                endif ()

                add_custom_command(
                    OUTPUT "${output_prefix}${this_rt}${object_extension}"
                    COMMAND
                        ${genrt_cmd} -r "${this_rt}" -o "${ARG_OUTPUT_DIR}" -e object
                        "target=$<JOIN:$<REMOVE_DUPLICATES:${arch_target_list}>,$<COMMA>>"
                        ${ARG_PARAMS}
                    DEPENDS Halide::GenRT
                    VERBATIM
                )

                add_library("${this_rt}" STATIC "${ARG_OUTPUT_DIR}/${this_rt}${object_extension}")
                set_target_properties("${this_rt}" PROPERTIES LINKER_LANGUAGE CXX)
                _Halide_fix_xcode("${this_rt}")
                _Halide_set_osx_arch("${this_rt}" "${triple}")
            endforeach ()

            _Halide_lipo(TARGET "${base_rt}" INPUTS ${arch_rt} OVERWRITE)
        else ()
            _Halide_apply_min_os(
                cmake_target_with_min_os "${cmake_min_os}" "${Halide_CMAKE_TARGET}"
            )
            set(target_list
                "$<LIST:TRANSFORM,${target_list},REPLACE,cmake,${cmake_target_with_min_os}>"
            )
            add_custom_command(
                OUTPUT "${output_prefix}${ARG_FILE_BASE_NAME}${object_extension}"
                COMMAND
                    ${genrt_cmd} -r "${ARG_FILE_BASE_NAME}" -o "${ARG_OUTPUT_DIR}" -e object
                    "target=$<JOIN:$<REMOVE_DUPLICATES:${target_list}>,$<COMMA>>"
                    ${ARG_PARAMS}
                DEPENDS Halide::GenRT
                VERBATIM
            )
            add_library("${RT}" STATIC "${ARG_OUTPUT_DIR}/${ARG_FILE_BASE_NAME}${object_extension}")
            set_target_properties("${RT}" PROPERTIES LINKER_LANGUAGE CXX)
            _Halide_fix_xcode("${RT}")
        endif ()
    endif ()

    # Take care of the runtime/toolchain which doesn't have Threads or DL libs
    target_link_libraries("${RT}" INTERFACE Halide::Runtime)
    if (NOT ARG_NO_THREADS)
        find_package(Threads REQUIRED)
        target_link_libraries("${RT}" INTERFACE Threads::Threads)
    endif ()
    if (NOT ARG_NO_DL_LIBS)
        target_link_libraries("${RT}" INTERFACE ${CMAKE_DL_LIBS})
    endif ()

    if (NOT ARG_NO_DEFAULT_TARGETS)
        _Halide_apply_min_os(rt_default_targets "${cmake_min_os}" ${ARG_TARGETS})
        _Halide_add_targets_to_runtime("${RT}" TARGETS ${rt_default_targets})
    endif ()
endfunction()

function(_Halide_cmake_deployment_target OUT_VER COMMON_TRIPLE IS_CROSSCOMPILING)
    set(result "")
    if (APPLE AND CMAKE_SYSTEM_NAME MATCHES "^(Darwin|iOS)$" AND CMAKE_OSX_DEPLOYMENT_TARGET)
        if (NOT IS_CROSSCOMPILING OR COMMON_TRIPLE IN_LIST Halide_CMAKE_TARGET)
            string(STRIP "${CMAKE_OSX_DEPLOYMENT_TARGET}" result)
        endif ()
    endif ()
    set("${OUT_VER}" "${result}" PARENT_SCOPE)
endfunction()

function(_Halide_apply_min_os OUT_TARGETS MIN_OS)
    if (NOT MIN_OS)
        set("${OUT_TARGETS}" ${ARGN} PARENT_SCOPE)
        return()
    endif ()

    if (CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        set(cmake_os "macos")
    elseif (CMAKE_SYSTEM_NAME STREQUAL "iOS")
        set(cmake_os "ios")
    else ()
        set("${OUT_TARGETS}" ${ARGN} PARENT_SCOPE)
        return()
    endif ()

    set(updated "")
    foreach (t IN LISTS ARGN)
        if (t MATCHES "(^|-)(macos|osx|ios)[0-9]+(\\.[0-9]+)*($|-)" OR t MATCHES "^cmake($|-)")
            list(APPEND updated "${t}")
        elseif (t MATCHES "^[^-]+-[^-]+-(macos|osx|ios)($|-)")
            string(REGEX REPLACE "^([^-]+-[^-]+-(macos|osx|ios))($|-)" "\\1${MIN_OS}\\3" t "${t}")
            list(APPEND updated "${t}")
        elseif (t MATCHES "^host($|-)")
            list(APPEND updated "${t}-${cmake_os}${MIN_OS}")
        else ()
            list(APPEND updated "${t}")
        endif ()
    endforeach ()
    set("${OUT_TARGETS}" ${updated} PARENT_SCOPE)
endfunction()

function(_Halide_is_crosscompiling OUT_XC triple)
    if (triple STREQUAL "host")
        set(triple "${Halide_HOST_TARGET}")
    endif ()

    string(REGEX
        REPLACE "^([^-]+-[^-]+-(macos|osx|ios))[0-9]+(\\.[0-9]+)*" "\\1" triple "${triple}"
    )

    if (triple STREQUAL "cmake" OR triple STREQUAL "${Halide_CMAKE_TARGET}")
        set("${OUT_XC}" 0 PARENT_SCOPE)
    else ()
        set("${OUT_XC}" 1 PARENT_SCOPE)
    endif ()
endfunction()

function(_Halide_get_platform_extensions OUT_OBJ OUT_STATIC triple)
    if (triple MATCHES "host")
        set(triple "${Halide_HOST_TARGET}")
    endif ()

    if (triple MATCHES "cmake")
        set(triple "${Halide_CMAKE_TARGET}")
    endif ()

    if (triple MATCHES "windows")
        set("${OUT_OBJ}" ".obj" PARENT_SCOPE)
        set("${OUT_STATIC}" ".lib" PARENT_SCOPE)
    else ()
        # All other OSes use .a
        set("${OUT_OBJ}" ".o" PARENT_SCOPE)
        set("${OUT_STATIC}" ".a" PARENT_SCOPE)
    endif ()
endfunction()

##
# Utility for finding GPU libraries that are needed by
# the runtime when listed in the Halide target string.
##

function(_Halide_add_targets_to_runtime TARGET)
    cmake_parse_arguments(PARSE_ARGV 1 ARG "" "" "TARGETS")

    if (NOT TARGET "${TARGET}")
        message(FATAL_ERROR "not a target: ${TARGET}")
    endif ()

    get_property(aliased TARGET "${TARGET}" PROPERTY ALIASED_TARGET)
    if (aliased)
        set(TARGET "${aliased}")
    endif ()

    set_property(TARGET "${TARGET}" APPEND PROPERTY Halide_RT_TARGETS "${ARG_TARGETS}")
    _Halide_target_link_gpu_libs(${TARGET} INTERFACE ${ARG_TARGETS})
endfunction()

function(_Halide_target_link_gpu_libs TARGET VISIBILITY)
    if ("${ARGN}" MATCHES "metal")
        find_library(FOUNDATION_LIBRARY Foundation REQUIRED)
        find_library(METAL_LIBRARY Metal REQUIRED)
        target_link_libraries(
            "${TARGET}"
            "${VISIBILITY}" "${FOUNDATION_LIBRARY}" "${METAL_LIBRARY}"
        )  # nolint
    endif ()

    if ("${ARGN}" MATCHES "webgpu" AND NOT "${ARGN}" MATCHES "wasm")
        find_package(Halide_WebGPU REQUIRED)
        target_link_libraries("${TARGET}" "${VISIBILITY}" Halide::WebGPU)  # nolint
    endif ()
endfunction()

##
# Function for working around Xcode backend bugs
##

function(_Halide_fix_xcode TARGET)
    if (CMAKE_GENERATOR STREQUAL "Xcode")
        # Xcode generator requires at least one source file to work correctly.
        set(empty_file "${CMAKE_CURRENT_BINARY_DIR}/Halide_${TARGET}_empty.cpp")
        file(CONFIGURE OUTPUT "${empty_file}" CONTENT "")
        target_sources("${TARGET}" PRIVATE "${empty_file}")
    endif ()
endfunction()

function(_Halide_target_export_single_symbol TARGET SYMBOL)
    file(CONFIGURE
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${TARGET}.${SYMBOL}.ldscript.apple"
        CONTENT "_${SYMBOL}\n"
    )

    file(CONFIGURE
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${TARGET}.${SYMBOL}.ldscript"
        CONTENT "{ global: ${SYMBOL}; local: *; };\n"
    )

    target_export_script(
        ${TARGET}
        APPLE_LD "${CMAKE_CURRENT_BINARY_DIR}/${TARGET}.${SYMBOL}.ldscript.apple"
        GNU_LD "${CMAKE_CURRENT_BINARY_DIR}/${TARGET}.${SYMBOL}.ldscript"
    )
endfunction()

##
# Create an XCFramework bundling Halide-generated libraries for multiple Apple platforms.
##

function(_Halide_targets_to_apple_platform OUT_PLATFORM)
    # Parse the arch-bits-os triple and check for "simulator" among features.
    # Input: one or more Halide target strings (e.g. "arm-64-ios-simulator-metal-user_context").
    list(GET ARGN 0 first_target)
    if (NOT first_target MATCHES "^[^-]+-[^-]+-([^-]+)")
        message(FATAL_ERROR "Cannot parse Halide target: ${first_target}")
    endif ()

    set(os "${CMAKE_MATCH_1}")
    if (NOT os MATCHES "^ios([0-9]+(\\.[0-9]+)*)?$")
        message(
            FATAL_ERROR "Unsupported Apple OS '${os}' in target '${first_target}'. "
            "add_halide_xcframework currently supports iOS targets only."
        )
    endif ()

    if ("${ARGN}" MATCHES "simulator")
        set(${OUT_PLATFORM} "iphonesimulator" PARENT_SCOPE)
    else ()
        set(${OUT_PLATFORM} "iphoneos" PARENT_SCOPE)
    endif ()
endfunction()

function(add_halide_xcframework TARGET)
    set(options "")
    set(oneValueArgs "")
    set(multiValueArgs LIBRARIES)
    cmake_parse_arguments(ARG "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    if (NOT ARG_LIBRARIES)
        message(FATAL_ERROR "add_halide_xcframework requires LIBRARIES")
    endif ()

    if (ARG_LIBRARIES STREQUAL "ALL")
        get_directory_property(ARG_LIBRARIES Halide_BUILDSYSTEM_TARGETS)
        if (NOT ARG_LIBRARIES)
            message(
                FATAL_ERROR "add_halide_xcframework: LIBRARIES ALL but no Halide targets found in this directory"
            )
        endif ()
    endif ()

    # Collect per-platform information from library target properties.
    set(all_platforms "")
    foreach (lib IN LISTS ARG_LIBRARIES)
        get_property(targets TARGET "${lib}" PROPERTY Halide_LIBRARY_TARGETS)
        get_property(base_name TARGET "${lib}" PROPERTY Halide_LIBRARY_FILE_BASE_NAME)
        get_property(output_dir TARGET "${lib}" PROPERTY Halide_LIBRARY_OUTPUT_DIR)

        if (NOT targets)
            message(
                FATAL_ERROR "Target '${lib}' is missing Halide_LIBRARY_TARGETS. "
                "Was it created with add_halide_library?"
            )
        endif ()

        _Halide_targets_to_apple_platform(platform ${targets})

        if (NOT platform IN_LIST all_platforms)
            list(APPEND all_platforms "${platform}")
        endif ()

        # Accumulate per-platform data in list variables.
        list(APPEND libs_${platform} "${output_dir}/${base_name}.a")
        list(APPEND libs_${platform} "${output_dir}/${base_name}.runtime.a")
        list(APPEND hdrs_${platform} "${output_dir}/${base_name}.h")
    endforeach ()

    # Locate Halide runtime headers.
    set(halide_inc "$<TARGET_PROPERTY:Halide::Runtime,INTERFACE_INCLUDE_DIRECTORIES>")

    set(staging "${CMAKE_CURRENT_BINARY_DIR}/_xcfw_staging")
    set(xcfw "${CMAKE_CURRENT_BINARY_DIR}/${TARGET}.xcframework")

    set(xcfw_commands COMMAND ${CMAKE_COMMAND} -E rm -rf "${staging}" "${xcfw}")
    set(xcfw_create_args "")

    foreach (platform IN LISTS all_platforms)
        list(APPEND xcfw_commands
            COMMAND ${CMAKE_COMMAND} -E make_directory "${staging}/${platform}/Headers"
        )

        # Copy generated kernel headers.
        foreach (hdr IN LISTS hdrs_${platform})
            cmake_path(GET hdr FILENAME hdr_name)
            list(APPEND xcfw_commands
                COMMAND ${CMAKE_COMMAND} -E copy "${hdr}"
                "${staging}/${platform}/Headers/${hdr_name}"
            )
        endforeach ()

        # Copy Halide runtime headers.
        foreach (hdr_name IN ITEMS
            HalideBuffer.h
            HalideRuntime.h
            HalideRuntimeCuda.h
            HalideRuntimeD3D12Compute.h
            HalideRuntimeHexagonDma.h
            HalideRuntimeHexagonHost.h
            HalideRuntimeMetal.h
            HalideRuntimeOpenCL.h
            HalideRuntimeQurt.h
            HalideRuntimeVulkan.h
            HalideRuntimeWebGPU.h
        )
            list(APPEND xcfw_commands
                COMMAND ${CMAKE_COMMAND} -E copy "${halide_inc}/${hdr_name}"
                "${staging}/${platform}/Headers/${hdr_name}"
            )
        endforeach ()

        # Merge all static libraries for this platform into one.
        list(APPEND xcfw_commands
            COMMAND libtool -static -o "${staging}/${platform}/lib${TARGET}.a" ${libs_${platform}}
        )

        list(APPEND xcfw_create_args
            -library "${staging}/${platform}/lib${TARGET}.a" -headers
            "${staging}/${platform}/Headers"
        )
    endforeach ()

    add_custom_target(${TARGET} ALL
        ${xcfw_commands}
        COMMAND xcodebuild -create-xcframework ${xcfw_create_args} -output "${xcfw}"
        DEPENDS ${ARG_LIBRARIES}
        COMMENT "Packaging ${TARGET}.xcframework"
    )
    set_property(TARGET ${TARGET} PROPERTY FOLDER "Halide Internal")
endfunction()
