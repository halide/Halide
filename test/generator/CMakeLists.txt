cmake_minimum_required(VERSION 3.28)
project(Halide_generator_tests)

# These tests can also be built as a standalone project against an installed
# Halide, which is how they are cross-compiled (see "Cross compiling" in
# doc/HalideCMakePackage.md).
if (PROJECT_IS_TOP_LEVEL)
    enable_testing()
    find_package(Halide REQUIRED)
    cmake_path(SET Halide_SOURCE_DIR NORMALIZE "${CMAKE_CURRENT_SOURCE_DIR}/../..")
    list(APPEND CMAKE_MODULE_PATH "${Halide_SOURCE_DIR}/cmake")
    include(HalideTestHelpers)
    option(WITH_AUTOSCHEDULERS "Build tests that use the Halide autoschedulers" ON)
endif ()

##
# Convenience methods for defining test cases in this directory.
##

##
# Some tests are not available when compiling for WASM.
##

if (Halide_TARGET MATCHES "wasm")
    set(_USING_WASM 1)
else ()
    set(_USING_WASM 0)
endif ()

function(add_wasm_executable TARGET)
    set(options)
    set(oneValueArgs)
    set(multiValueArgs SRCS DEPS INCLUDES OPTIONS ENABLE_IF)
    cmake_parse_arguments(args "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    if (args_ENABLE_IF AND NOT (${args_ENABLE_IF}))
        return()
    endif ()

    # Conceptually, we want something like this:
    # add_executable(${TARGET} ${args_SRCS})
    # if (args_INCLUDES)
    #     target_include_directories("${TARGET}" PRIVATE ${args_INCLUDES})
    # endif()
    # if (args_DEPS)
    #     target_link_libraries(${TARGET} PRIVATE ${args_DEPS})
    # endif ()

    find_program(EMCXX em++ REQUIRED PATH_SUFFIXES upstream/emscripten HINTS ENV EMSDK)

    # TODO: this is currently hardcoded to settings that are sensible for most of Halide's
    # internal purposes. Consider adding ways to customize this as appropriate.
    set(EMCC_FLAGS
        -O3
        -std=c++17
        -Wall
        -Wcast-qual
        -Werror
        -Wignored-qualifiers
        -Wno-comment
        -Wno-psabi
        -Wno-unknown-warning-option
        -Wno-unused-function
        -Wsign-compare
        -Wsuggest-override
        -s
        ASSERTIONS=1
        -s
        ALLOW_MEMORY_GROWTH=1
        -s
        ENVIRONMENT=node
        -s
        STACK_SIZE=98304
        ${args_OPTIONS}
    )

    if ("${Halide_TARGET}" MATCHES "webgpu")
        set(EMCC_FLAGS ${EMCC_FLAGS} -s USE_WEBGPU=1 -s ASYNCIFY)
    endif ()

    set(SRCS)
    foreach (S IN LISTS args_SRCS)
        list(APPEND SRCS "${CMAKE_CURRENT_SOURCE_DIR}/${S}")
    endforeach ()

    set(INCLUDES)
    foreach (I IN LISTS args_INCLUDES)
        list(APPEND INCLUDES "-I${I}")
    endforeach ()

    set(DEPS)
    foreach (D IN LISTS args_DEPS)
        list(APPEND DEPS $<TARGET_FILE:${D}>)
    endforeach ()

    add_custom_command(
        OUTPUT
            "${TARGET}.wasm"
            "${TARGET}.js"
        COMMAND ${EMCXX} ${EMCC_FLAGS} ${INCLUDES} ${SRCS} ${DEPS} -o "${TARGET}.js"
        DEPENDS ${EMCXX} ${SRCS} ${DEPS}
        VERBATIM
    )

    add_custom_target("${TARGET}" ALL DEPENDS "${TARGET}.wasm" "${TARGET}.js")

endfunction()

function(add_wasm_halide_test TARGET)
    set(options)
    set(oneValueArgs)
    set(multiValueArgs GROUPS ENABLE_IF)
    cmake_parse_arguments(args "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    if (args_ENABLE_IF AND NOT (${args_ENABLE_IF}))
        return()
    endif ()

    find_package(NodeJS 16.13 REQUIRED)
    add_halide_test(
        "${TARGET}"
        GROUPS ${args_GROUPS}
        COMMAND
        "${NodeJS_EXECUTABLE}" "${Halide_SOURCE_DIR}/tools/launch_wasm_test.js"
        "${CMAKE_CURRENT_BINARY_DIR}/${TARGET}.js" "${Halide_TARGET}"
    )
endfunction()

# Emit two halide_library targets, one with the default backend with the given name,
# and (optionally) one with the C++ backend with the name NAME_cpp. (The CPP one defaults to being
# emitted, but can be skipped if OMIT_C_BACKEND is specified.)

# Arguments are (mostly) identical to add_halide_library(), except:
# - OMIT_C_BACKEND option to skip the CPP backend
# - We always generate FUNCTION_INFO_HEADER
#
function(_add_halide_libraries TARGET)
    set(options GRADIENT_DESCENT OMIT_C_BACKEND)
    set(oneValueArgs
        FROM GENERATOR_NAME FUNCTION_NAME NAMESPACE USE_RUNTIME AUTOSCHEDULER REGISTRATION
    )
    set(multiValueArgs ENABLE_IF TARGETS FEATURES PARAMS PLUGINS EXTERNS)
    cmake_parse_arguments(args "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    if (args_ENABLE_IF AND NOT (${args_ENABLE_IF}))
        return()
    endif ()

    # Passing on a no-value arg in CMake is unpleasant
    if (args_GRADIENT_DESCENT)
        set(GRADIENT_DESCENT_OPT "GRADIENT_DESCENT")
    else ()
        set(GRADIENT_DESCENT_OPT "")
    endif ()

    # REGISTRATION is one of add_halide_library's "extra output" args, which warns if passed
    # with an empty value (as opposed to NAMESPACE/USE_RUNTIME/AUTOSCHEDULER/etc., which are
    # fine empty) -- so only pass it through when actually requested.
    if (args_REGISTRATION)
        set(REGISTRATION_OPT REGISTRATION "${args_REGISTRATION}")
    else ()
        set(REGISTRATION_OPT "")
    endif ()

    # Fill in default values for some arguments, as needed
    if (NOT args_FROM)
        add_halide_generator("${TARGET}.generator" SOURCES "${TARGET}_generator.cpp")
        set(args_FROM "${TARGET}.generator")
    endif ()
    if (NOT args_GENERATOR_NAME)
        set(args_GENERATOR_NAME "${TARGET}")
    endif ()
    if (NOT args_FUNCTION_NAME)
        set(args_FUNCTION_NAME "${TARGET}")
    endif ()

    set(TARGET_CPP "${TARGET}_cpp")

    add_halide_library(
        ${TARGET} ${GRADIENT_DESCENT_OPT}
        FROM "${args_FROM}"
        GENERATOR "${args_GENERATOR_NAME}"
        FUNCTION_NAME "${args_FUNCTION_NAME}"
        NAMESPACE "${args_NAMESPACE}"
        USE_RUNTIME "${args_USE_RUNTIME}"
        AUTOSCHEDULER "${args_AUTOSCHEDULER}"
        TARGETS "${args_TARGETS}"
        FEATURES "${args_FEATURES}"
        PARAMS "${args_PARAMS}"
        PLUGINS "${args_PLUGINS}"
        FUNCTION_INFO_HEADER function_info_header_out
        ${REGISTRATION_OPT}
    )
    if (args_REGISTRATION)
        set(${args_REGISTRATION} "${${args_REGISTRATION}}" PARENT_SCOPE)
    endif ()
    if (args_EXTERNS)
        target_link_libraries(${TARGET} INTERFACE ${args_EXTERNS})
    endif ()

    if (NOT args_OMIT_C_BACKEND)
        # The C backend basically ignores TARGETS (it emits a warning that the sources
        # will be compiled with the current CMake toolchain)... but making matters worse,
        # if you specify multiple targets here, you'll fail in compile_multitarget() because
        # it wants object file to be generated. We'll just dodge all that by deliberately
        # omitting the TARGETS argument here entirely.
        add_halide_library(
            ${TARGET_CPP} C_BACKEND
            ${GRADIENT_DESCENT_OPT}
            FROM "${args_FROM}"
            GENERATOR "${args_GENERATOR_NAME}"
            FUNCTION_NAME "${args_FUNCTION_NAME}"
            NAMESPACE "${args_NAMESPACE}"
            AUTOSCHEDULER "${args_AUTOSCHEDULER}"
            USE_RUNTIME "${args_USE_RUNTIME}"
            # No: see comment above
            # TARGETS "${args_TARGETS}"
            FEATURES "${args_FEATURES}"
            PARAMS "${args_PARAMS}"
            PLUGINS "${args_PLUGINS}"
            FUNCTION_INFO_HEADER function_info_header_cpp_out
        )
        if (args_EXTERNS)
            target_link_libraries(${TARGET_CPP} INTERFACE ${args_EXTERNS})
        endif ()
        # This is a bit subtle: we end up emitting NAME.h and NAME_cpp.h header files;
        # these are *identical* in content (aside from the guard macro and the filename).
        # For convenience, we use the NAME.h variant in all cases downstream (even when linking
        # with the NAME_cpp.a output), but to make that reliable, we must ensure that TARGET
        # is always generated before TARGET_CPP (so that anything depending on TARGET_CPP can rely
        # on NAME.h already being generated.) This is a bit suboptimal, but it is arguably better
        # that having conditionalized #includes in all the downstream test targets.
        add_dependencies(${TARGET_CPP} ${TARGET})
    endif ()
endfunction()

function(_add_one_aot_test TARGET)
    set(options LINK_TO_GPU)
    set(oneValueArgs "")
    set(multiValueArgs SRCS DEPS GROUPS INCLUDES DEFINES)
    cmake_parse_arguments(args "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    add_executable("${TARGET}" ${args_SRCS})
    target_compile_definitions("${TARGET}" PRIVATE ${args_DEFINES})
    target_include_directories(
        "${TARGET}"
        PRIVATE
        ${args_INCLUDES}
        "${Halide_SOURCE_DIR}/test/common"
        "${Halide_SOURCE_DIR}/tools"
    )
    target_link_libraries("${TARGET}" PRIVATE ${args_DEPS})
    # TODO(#4938): remove need for these definitions
    if ("${Halide_TARGET}" MATCHES "opencl")
        target_compile_definitions("${TARGET}" PRIVATE TEST_OPENCL)
    endif ()
    if ("${Halide_TARGET}" MATCHES "metal")
        target_compile_definitions("${TARGET}" PRIVATE TEST_METAL)
    endif ()
    if ("${Halide_TARGET}" MATCHES "cuda")
        target_compile_definitions("${TARGET}" PRIVATE TEST_CUDA)
    endif ()
    if ("${Halide_TARGET}" MATCHES "d3d12compute")
        target_compile_definitions("${TARGET}" PRIVATE TEST_D3D12COMPUTE)
    endif ()
    if ("${Halide_TARGET}" MATCHES "vulkan")
        target_compile_definitions("${TARGET}" PRIVATE TEST_VULKAN)
    endif ()
    if ("${Halide_TARGET}" MATCHES "webgpu")
        target_compile_definitions("${TARGET}" PRIVATE TEST_WEBGPU)
        target_include_directories(
            "${TARGET}"
            PRIVATE
            ${args_INCLUDES}
            "${Halide_SOURCE_DIR}/src/runtime"
        )
        if ("${Halide_TARGET}" MATCHES "wasmrt")
            # nothing
        else ()
            # TODO: Remove this once Emscripten and Dawn agree with each other.
            target_compile_definitions("${TARGET}" PRIVATE WITH_DAWN_NATIVE)
        endif ()
    endif ()
    if (args_LINK_TO_GPU)
        if (Halide_TARGET MATCHES "cuda")
            if (NOT TARGET CUDA::cuda_driver)
                find_package(CUDAToolkit REQUIRED)
            endif ()
            target_link_libraries("${TARGET}" PRIVATE CUDA::cuda_driver CUDA::cudart)
        endif ()
        if (Halide_TARGET MATCHES "opencl")
            if (NOT TARGET OpenCL::OpenCL)
                find_package(OpenCL REQUIRED)
            endif ()
            target_link_libraries("${TARGET}" PRIVATE OpenCL::OpenCL)
        endif ()
    endif ()
    add_halide_test("${TARGET}" GROUPS generator ${args_GROUPS})
endfunction()

function(_add_halide_aot_tests NAME)
    set(options OMIT_C_BACKEND LINK_TO_GPU)
    set(oneValueArgs "")
    set(multiValueArgs ENABLE_IF GROUPS INCLUDES HALIDE_LIBRARIES HALIDE_RUNTIME DEPS SRCS)
    cmake_parse_arguments(args "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    if (args_ENABLE_IF AND NOT (${args_ENABLE_IF}))
        return()
    endif ()

    if (args_LINK_TO_GPU)
        set(_LINK_TO_GPU LINK_TO_GPU)
    else ()
        set(_LINK_TO_GPU "")
    endif ()

    # If HALIDE_LIBRARIES is omitted, assume we want just a single halide_library target
    # with a matching name
    if (NOT args_HALIDE_LIBRARIES)
        set(args_HALIDE_LIBRARIES "${NAME}")
    endif ()

    # If no Halide runtime specified, use one from the first halide_library in the list
    if (NOT args_HALIDE_RUNTIME)
        list(GET args_HALIDE_LIBRARIES 0 HR)
        set(args_HALIDE_RUNTIME "${HR}.runtime")
    endif ()

    if (NOT args_SRCS)
        set(args_SRCS "${NAME}_aottest.cpp")
    endif ()

    set(TARGET "generator_aot_${NAME}")
    set(TARGET_CPP "generator_aotcpp_${NAME}")

    if (${_USING_WASM})
        # for runtime, mini_webgpu.h
        list(APPEND args_INCLUDES "${Halide_SOURCE_DIR}/src/runtime")
        if ("${Halide_TARGET}" MATCHES "webgpu")
            set(OPTIONS "-DTEST_WEBGPU")
        endif ()
        add_wasm_executable(
            "${TARGET}"
            SRCS "${args_SRCS}"
            DEPS ${args_HALIDE_LIBRARIES} ${args_HALIDE_RUNTIME} ${args_DEPS}
            OPTIONS "${OPTIONS}"
            INCLUDES
            ${args_INCLUDES}
            "${Halide_BINARY_DIR}/include"
            "${Halide_SOURCE_DIR}/test/common"
            "${Halide_SOURCE_DIR}/tools"
            "${CMAKE_CURRENT_BINARY_DIR}"
        )
        add_wasm_halide_test("${TARGET}" GROUPS generator "${args_GROUPS}")
    else ()
        _add_one_aot_test(
            "${TARGET}"
            SRCS "${args_SRCS}"
            DEPS ${args_HALIDE_LIBRARIES} ${args_HALIDE_RUNTIME} ${args_DEPS}
            INCLUDES ${args_INCLUDES}
            GROUPS ${args_GROUPS} ${_LINK_TO_GPU}
        )
        if (NOT args_OMIT_C_BACKEND)
            set(HALIDE_LIBRARIES_CPP "")
            foreach (hl IN LISTS args_HALIDE_LIBRARIES)
                list(APPEND HALIDE_LIBRARIES_CPP "${hl}_cpp")
            endforeach ()
            _add_one_aot_test(
                "${TARGET_CPP}"
                SRCS "${args_SRCS}"
                DEPS ${HALIDE_LIBRARIES_CPP} ${args_HALIDE_RUNTIME} ${args_DEPS}
                INCLUDES ${args_INCLUDES}
                GROUPS ${args_GROUPS} ${_LINK_TO_GPU}
            )
        endif ()
    endif ()
endfunction()

##
# Create targets for the AOT tests
##

# acquire_release_aottest.cpp
# acquire_release_generator.cpp
_add_halide_libraries(acquire_release)
_add_halide_aot_tests(acquire_release LINK_TO_GPU)

# configure_jittest.cpp
# example_jittest.cpp
# registration_test.cpp
# rungen_test.cpp
# These depend on generator/library targets (blur2x2, cxx_mangling, pyramid, example,
# configure) that aren't defined until later in this file; see the bottom of this file,
# just after the stubuser block, for where they're actually wired up.

# alias_aottest.cpp
# alias_generator.cpp
set(EXTRA_ALIAS_LIBS alias_with_offset_42 alias_Adams2019 alias_Li2018 alias_Mullapudi2016)
_add_halide_libraries(alias)
foreach (LIB IN LISTS EXTRA_ALIAS_LIBS)
    _add_halide_libraries(
        ${LIB}
        ENABLE_IF WITH_AUTOSCHEDULERS
        FROM alias.generator
        GENERATOR_NAME ${LIB}
        PLUGINS Halide::Adams2019 Halide::Li2018 Halide::Mullapudi2016
    )
endforeach ()
_add_halide_aot_tests(
    alias
    ENABLE_IF WITH_AUTOSCHEDULERS
    HALIDE_LIBRARIES alias ${EXTRA_ALIAS_LIBS}
    GROUPS multithreaded
)

# all_type_names_aottest.cpp
# all_type_names_generator.cpp
_add_halide_libraries(all_type_names)
_add_halide_aot_tests(all_type_names)

# argvcall_aottest.cpp
# argvcall_generator.cpp
_add_halide_libraries(argvcall)
_add_halide_aot_tests(argvcall)

# async_parallel_aottest.cpp
# async_parallel_generator.cpp
_add_halide_libraries(async_parallel FEATURES user_context)
_add_halide_aot_tests(
    async_parallel
    # Requires threading support, not yet available for wasm tests
    ENABLE_IF NOT ${_USING_WASM}
    GROUPS multithreaded
)

# autograd_aottest.cpp
# autograd_generator.cpp
_add_halide_libraries(autograd)
_add_halide_libraries(
    autograd_grad
    ENABLE_IF WITH_AUTOSCHEDULERS
    GRADIENT_DESCENT
    FROM autograd.generator
    GENERATOR_NAME autograd
    FUNCTION_NAME autograd_grad
    AUTOSCHEDULER Halide::Mullapudi2016
    PLUGINS Halide::Mullapudi2016
)
_add_halide_aot_tests(
    autograd
    ENABLE_IF WITH_AUTOSCHEDULERS AND NOT ${_USING_WASM}
    HALIDE_LIBRARIES autograd autograd_grad
    GROUPS multithreaded
)

# abstractgeneratortest_aottest.cpp
# abstractgeneratortest_generator.cpp
_add_halide_libraries(abstractgeneratortest)
_add_halide_aot_tests(abstractgeneratortest)

# bit_operations_aottest.cpp
# bit_operations_generator.cpp
_add_halide_libraries(bit_operations)
_add_halide_aot_tests(bit_operations)

# blur2x2_aottest.cpp
# blur2x2_generator.cpp
_add_halide_libraries(blur2x2 REGISTRATION blur2x2_registration_cpp)
_add_halide_aot_tests(blur2x2)

# buffer_copy_aottest.cpp
# buffer_copy_generator.cpp
_add_halide_libraries(buffer_copy)
_add_halide_aot_tests(buffer_copy)

# can_use_target_aottest.cpp
# can_use_target_generator.cpp
_add_halide_libraries(can_use_target)
_add_halide_aot_tests(can_use_target)

# cleanup_on_error_aottest.cpp
# cleanup_on_error_generator.cpp
_add_halide_libraries(cleanup_on_error)
_add_halide_aot_tests(
    cleanup_on_error
    # Alas, this test requires direct access to
    # internal header runtime/device_interface.h
    INCLUDES "${Halide_SOURCE_DIR}/src/runtime"
)

# configure_aottest.cpp
# configure_generator.cpp
_add_halide_libraries(configure)
_add_halide_aot_tests(configure)
add_halide_stub(configure.stub FROM configure.generator GENERATOR configure)

# sever_aottest.cpp
# sever_generator.cpp
_add_halide_libraries(sever)
_add_halide_libraries(
    sever_dequantize
    FROM sever.generator
    GENERATOR_NAME sever
    PARAMS direction=dequantize
)
_add_halide_aot_tests(sever HALIDE_LIBRARIES sever sever_dequantize)

# TODO: this could be made to work under wasm with some tweaking, it's just build-rule complexity
if (NOT ${_USING_WASM})
    # cxx_mangling_externs.cpp
    add_library(cxx_mangling_externs STATIC cxx_mangling_externs.cpp)

    # cxx_mangling_aottest.cpp
    # cxx_mangling_generator.cpp
    _add_halide_libraries(
        cxx_mangling
        FUNCTION_NAME HalideTest::AnotherNamespace::cxx_mangling
        FEATURES c_plus_plus_name_mangling
        EXTERNS cxx_mangling_externs
        REGISTRATION cxx_mangling_registration_cpp
    )
    _add_halide_aot_tests(cxx_mangling)
    if ("NVPTX" IN_LIST Halide_LLVM_COMPONENTS AND Halide_TARGET MATCHES "cuda")
        add_halide_library(
            cxx_mangling_gpu
            FROM cxx_mangling.generator
            GENERATOR cxx_mangling
            FUNCTION_NAME HalideTest::cxx_mangling_gpu
            FEATURES c_plus_plus_name_mangling cuda
        )
        target_link_libraries(generator_aot_cxx_mangling PRIVATE cxx_mangling_gpu)
        target_link_libraries(generator_aotcpp_cxx_mangling PRIVATE cxx_mangling_gpu)
    endif ()

    # cxx_mangling_define_extern_externs.cpp
    add_library(cxx_mangling_define_extern_externs STATIC cxx_mangling_define_extern_externs.cpp)
    # Ensure that cxx_mangling.h is available for cxx_mangling_define_extern_externs
    target_link_libraries(cxx_mangling_define_extern_externs PRIVATE cxx_mangling)
    add_dependencies(cxx_mangling_define_extern_externs cxx_mangling)

    # cxx_mangling_define_extern_aottest.cpp
    # cxx_mangling_define_extern_generator.cpp
    _add_halide_libraries(
        cxx_mangling_define_extern
        FUNCTION_NAME "HalideTest::cxx_mangling_define_extern"
        FEATURES c_plus_plus_name_mangling user_context
        EXTERNS cxx_mangling_define_extern_externs cxx_mangling
    )
    _add_halide_aot_tests(
        cxx_mangling_define_extern
        HALIDE_LIBRARIES cxx_mangling_define_extern cxx_mangling
    )
endif ()  # (NOT ${_USING_WASM})

# define_extern_opencl_aottest.cpp
# define_extern_opencl_generator.cpp
_add_halide_libraries(define_extern_opencl)
_add_halide_aot_tests(define_extern_opencl LINK_TO_GPU)

# embed_image_aottest.cpp
# embed_image_generator.cpp
_add_halide_libraries(embed_image)
_add_halide_aot_tests(embed_image)

# error_codes_aottest.cpp
# error_codes_generator.cpp
_add_halide_libraries(error_codes)
_add_halide_aot_tests(error_codes)

# example_aottest.cpp
# example_generator.cpp
_add_halide_libraries(example REGISTRATION example_registration_cpp)
_add_halide_aot_tests(example GROUPS multithreaded)

# extern_output_aottest.cpp
# extern_output_generator.cpp
_add_halide_libraries(extern_output)
_add_halide_aot_tests(extern_output GROUPS multithreaded)

# float16_t_aottest.cpp
# float16_t_generator.cpp
_add_halide_libraries(float16_t)
_add_halide_aot_tests(float16_t)

# gpu_multi_context_threaded_aottest.cpp
# gpu_multi_context_threaded_generator.cpp
# (Doesn't build/link properly under wasm, and isn't useful there anyway)
# (Vulkan doesn't build/link properly and adding custom context creation is too much effort)
if ((NOT ${_USING_WASM}) AND (NOT Halide_TARGET MATCHES "vulkan"))
    add_halide_generator(
        gpu_multi_context_threaded.generator
        SOURCES gpu_multi_context_threaded_generator.cpp
    )
    _add_halide_libraries(
        gpu_multi_context_threaded_add
        FROM gpu_multi_context_threaded.generator
        FEATURES user_context
    )
    _add_halide_libraries(
        gpu_multi_context_threaded_mul
        FROM gpu_multi_context_threaded.generator
        FEATURES user_context
    )
    _add_halide_aot_tests(
        gpu_multi_context_threaded
        HALIDE_LIBRARIES gpu_multi_context_threaded_add gpu_multi_context_threaded_mul
        LINK_TO_GPU
        GROUPS multithreaded
    )
endif ()

# gpu_object_lifetime_aottest.cpp
# gpu_object_lifetime_generator.cpp
_add_halide_libraries(gpu_object_lifetime FEATURES debug)
_add_halide_aot_tests(gpu_object_lifetime)

# gpu_only_aottest.cpp
# gpu_only_generator.cpp
_add_halide_libraries(gpu_only)
_add_halide_aot_tests(gpu_only)

# gpu_texture_aottest.cpp
# gpu_texture_generator.cpp
_add_halide_libraries(gpu_texture)
_add_halide_aot_tests(gpu_texture)

# image_from_array_aottest.cpp
# image_from_array_generator.cpp
_add_halide_libraries(image_from_array)
_add_halide_aot_tests(image_from_array)

# mandelbrot_aottest.cpp
# mandelbrot_generator.cpp
_add_halide_libraries(mandelbrot)
_add_halide_aot_tests(mandelbrot GROUPS multithreaded)

# memory_profiler_mandelbrot_aottest.cpp
# memory_profiler_mandelbrot_generator.cpp
# Requires profiler support (which requires threading), not yet available for wasm tests or the C backend
# (https://github.com/halide/Halide/issues/7272)
_add_halide_libraries(
    memory_profiler_mandelbrot
    ENABLE_IF NOT ${_USING_WASM}
    OMIT_C_BACKEND
    FEATURES profile
)
_add_halide_aot_tests(
    memory_profiler_mandelbrot
    ENABLE_IF NOT ${_USING_WASM}
    OMIT_C_BACKEND
    GROUPS multithreaded
)

# profiler_instances_aottest.cpp
# profiler_instances_generator.cpp
# Requires profiler support (which requires threading), not yet available for wasm tests or the C backend
# (https://github.com/halide/Halide/issues/7272)
_add_halide_libraries(
    profiler_instances
    ENABLE_IF NOT ${_USING_WASM}
    OMIT_C_BACKEND
    FEATURES profile
)
_add_halide_aot_tests(
    profiler_instances
    ENABLE_IF NOT ${_USING_WASM}
    OMIT_C_BACKEND
    GROUPS multithreaded
)

# metadata_tester_aottest.cpp
# metadata_tester_generator.cpp
set(metadata_tester_params
    input.type=uint8 input.dim=3 dim_only_input_buffer.type=uint8 untyped_input_buffer.type=uint8
    untyped_input_buffer.dim=3 output.type=float32,float32 output.dim=3 input_not_nod.type=uint8
    input_not_nod.dim=3 input_nod.dim=3 input_not.type=uint8 array_input.size=2 array_i8.size=2
    array_i16.size=2 array_i32.size=2 array_h.size=2 buffer_array_input2.dim=3
    buffer_array_input3.type=float32 buffer_array_input4.dim=3 buffer_array_input4.type=float32
    buffer_array_input5.size=2 buffer_array_input6.size=2 buffer_array_input6.dim=3
    buffer_array_input7.size=2 buffer_array_input7.type=float32 buffer_array_input8.size=2
    buffer_array_input8.dim=3 buffer_array_input8.type=float32 buffer_f16_untyped.type=float16
    untyped_scalar_input.type=uint8 array_outputs.size=2 array_outputs7.size=2 array_outputs8.size=2
    array_outputs9.size=2
)

# Note that metadata_tester (but not metadata_tester_ucon) is built as "multitarget" to verify that
# the metadata names are correctly emitted.
if (${_USING_WASM})
    # wasm doesn't support multitargets
    # TODO: currently, Halide_CMAKE_TARGET == Halide_HOST_TARGET when building for Emscripten; we should fix this
    set(MDT_TARGETS ${Halide_TARGET})
elseif (Halide_CMAKE_TARGET MATCHES ";")
    # multiarch doesn't support multitargets
    set(MDT_TARGETS cmake)
else ()
    set(MDT_TARGETS cmake-no_bounds_query cmake)
endif ()

_add_halide_libraries(metadata_tester PARAMS ${metadata_tester_params} TARGETS ${MDT_TARGETS})
_add_halide_libraries(
    metadata_tester_ucon
    FROM metadata_tester.generator
    GENERATOR_NAME metadata_tester
    FEATURES user_context
    PARAMS ${metadata_tester_params}
)
_add_halide_aot_tests(metadata_tester HALIDE_LIBRARIES metadata_tester metadata_tester_ucon)

# metal_completion_handler_override_aottest.cpp
# metal_completion_handler_override_generator.cpp
_add_halide_libraries(metal_completion_handler_override FEATURES user_context)
_add_halide_aot_tests(metal_completion_handler_override)

# msan_aottest.cpp
# msan_generator.cpp
if ("${Halide_TARGET}" MATCHES "webgpu")
    message(WARNING "Test generator_aot_msan is not supported under WebGPU")
else ()
    _add_halide_libraries(
        msan
        FEATURES msan
        # Broken for C++ backend (https://github.com/halide/Halide/issues/7273)
        OMIT_C_BACKEND
    )
    _add_halide_aot_tests(msan OMIT_C_BACKEND GROUPS multithreaded)
endif ()

# (Doesn't build/link properly on windows / under wasm)
if (
    NOT Halide_TARGET MATCHES "windows"
    AND NOT CMAKE_SYSTEM_NAME MATCHES "Windows"
    AND NOT ${_USING_WASM}
)
    # sanitizercoverage_aottest.cpp
    # sanitizercoverage_generator.cpp
    _add_halide_libraries(
        sanitizercoverage
        # sanitizercoverage relies on LLVM-specific hooks, so it will never work with the C backend
        OMIT_C_BACKEND
        FEATURES sanitizer_coverage
    )
    _add_halide_aot_tests(sanitizercoverage OMIT_C_BACKEND)
endif ()

# multitarget and wasm don't mix well
if (NOT _USING_WASM AND NOT Halide_CMAKE_TARGET MATCHES ";")
    # multitarget_aottest.cpp
    # multitarget_generator.cpp
    _add_halide_libraries(
        multitarget
        # ... or to the C backend
        OMIT_C_BACKEND
        TARGETS cmake-no_bounds_query cmake
        FEATURES c_plus_plus_name_mangling
        FUNCTION_NAME HalideTest::multitarget
    )

    # Note that we make two tests here so that we can run it two ways,
    # to ensure that both target paths are taken.
    _add_halide_aot_tests(
        multitarget_0
        SRCS multitarget_aottest.cpp
        HALIDE_LIBRARIES multitarget
        OMIT_C_BACKEND
    )
    set_tests_properties(
        generator_aot_multitarget_0
        PROPERTIES
        ENVIRONMENT "HL_MULTITARGET_TEST_USE_NOBOUNDSQUERY_FEATURE=0"
    )

    _add_halide_aot_tests(
        multitarget_1
        SRCS multitarget_aottest.cpp
        HALIDE_LIBRARIES multitarget
        OMIT_C_BACKEND
    )
    set_tests_properties(
        generator_aot_multitarget_1
        PROPERTIES
        ENVIRONMENT "HL_MULTITARGET_TEST_USE_NOBOUNDSQUERY_FEATURE=1"
    )
endif ()

# arm_i8mm_multitarget_aottest.cpp
# arm_i8mm_multitarget_generator.cpp
# This replaces the runtime's CPU feature detection to simulate CPUs with and
# without arm_i8mm, so it only makes sense on 64-bit ARM hosts.
if (NOT _USING_WASM AND Halide_CMAKE_TARGET MATCHES "^arm-64-(linux|macos|osx)$")
    _add_halide_libraries(arm_i8mm_multitarget OMIT_C_BACKEND TARGETS cmake-arm_i8mm cmake)
    _add_halide_libraries(
        armv86a_multitarget
        FROM arm_i8mm_multitarget.generator
        GENERATOR_NAME arm_i8mm_multitarget
        USE_RUNTIME arm_i8mm_multitarget.runtime
        OMIT_C_BACKEND
        TARGETS cmake-armv86a cmake
    )
    foreach (have_i8mm IN ITEMS 0 1)
        _add_halide_aot_tests(
            arm_i8mm_multitarget_${have_i8mm}
            SRCS arm_i8mm_multitarget_aottest.cpp
            HALIDE_LIBRARIES arm_i8mm_multitarget armv86a_multitarget
            INCLUDES "${Halide_SOURCE_DIR}/src/runtime"
            OMIT_C_BACKEND
        )
        set_tests_properties(
            generator_aot_arm_i8mm_multitarget_${have_i8mm}
            PROPERTIES
            ENVIRONMENT "HL_TEST_HAVE_ARM_I8MM=${have_i8mm}"
        )
    endforeach ()
endif ()

# nested_externs_aottest.cpp
# nested_externs_generator.cpp
add_halide_generator(nested_externs.generator SOURCES nested_externs_generator.cpp)
set(NESTED_EXTERNS_LIBS
    nested_externs_root nested_externs_inner nested_externs_combine nested_externs_leaf
)
foreach (LIB IN LISTS NESTED_EXTERNS_LIBS)
    _add_halide_libraries(
        ${LIB}
        FROM nested_externs.generator
        GENERATOR_NAME ${LIB}
        FEATURES user_context c_plus_plus_name_mangling
    )
endforeach ()
_add_halide_aot_tests(nested_externs HALIDE_LIBRARIES ${NESTED_EXTERNS_LIBS} GROUPS multithreaded)

# opencl_runtime_aottest.cpp
# opencl_runtime_generator.cpp
_add_halide_libraries(opencl_runtime)
_add_halide_aot_tests(opencl_runtime)

# output_assign_aottest.cpp
# output_assign_generator.cpp
_add_halide_libraries(output_assign)
_add_halide_aot_tests(output_assign)

# pyramid_aottest.cpp
# pyramid_generator.cpp
_add_halide_libraries(pyramid PARAMS levels=10 REGISTRATION pyramid_registration_cpp)
_add_halide_aot_tests(pyramid GROUPS multithreaded)

# rdom_input_aottest.cpp
# rdom_input_generator.cpp
_add_halide_libraries(rdom_input)
_add_halide_aot_tests(rdom_input)

# runtime_prefixes_iso_aottest.cpp
# runtime_prefixes_iso_generator.cpp
#
# Builds three variants of the same pipeline -- with both the LLVM and the C
# backend -- each linked against a runtime with a distinct symbol namespace,
# links them all into one program, and checks that each runtime's state (the
# custom allocator, thread count, and error handler) stays independent. The test
# runs host objects directly, so it is skipped for wasm.
if (NOT ${_USING_WASM})
    add_halide_generator(runtime_prefixes_iso.generator SOURCES runtime_prefixes_iso_generator.cpp)

    # none: the stock halide_ runtime.
    add_halide_runtime(rniso_rt_none)
    add_halide_library(
        rniso_none
        FROM runtime_prefixes_iso.generator
        GENERATOR runtime_prefixes_iso
        FUNCTION_NAME pipe_none
        USE_RUNTIME rniso_rt_none
    )
    add_halide_library(
        rniso_none_c C_BACKEND
        FROM runtime_prefixes_iso.generator
        GENERATOR runtime_prefixes_iso
        FUNCTION_NAME pipe_none_c
    )

    # a: export/import prefix "runtime_a_", internal prefix "runtime_ai_".
    add_halide_runtime(
        rniso_rt_a
        PARAMS runtime_prefixes.export=runtime_a_ runtime_prefixes.internal=runtime_ai_
    )
    add_halide_library(
        rniso_a
        FROM runtime_prefixes_iso.generator
        GENERATOR runtime_prefixes_iso
        FUNCTION_NAME pipe_a
        USE_RUNTIME rniso_rt_a
        PARAMS runtime_prefixes.import=runtime_a_ runtime_prefixes.internal=runtime_ai_
    )
    add_halide_library(
        rniso_a_c C_BACKEND
        FROM runtime_prefixes_iso.generator
        GENERATOR runtime_prefixes_iso
        FUNCTION_NAME pipe_a_c
        PARAMS runtime_prefixes.import=runtime_a_ runtime_prefixes.internal=runtime_ai_
    )

    # b: export/import prefix "runtime_b_", internal prefix "runtime_bi_".
    add_halide_runtime(
        rniso_rt_b
        PARAMS runtime_prefixes.export=runtime_b_ runtime_prefixes.internal=runtime_bi_
    )
    add_halide_library(
        rniso_b
        FROM runtime_prefixes_iso.generator
        GENERATOR runtime_prefixes_iso
        FUNCTION_NAME pipe_b
        USE_RUNTIME rniso_rt_b
        PARAMS runtime_prefixes.import=runtime_b_ runtime_prefixes.internal=runtime_bi_
    )
    add_halide_library(
        rniso_b_c C_BACKEND
        FROM runtime_prefixes_iso.generator
        GENERATOR runtime_prefixes_iso
        FUNCTION_NAME pipe_b_c
        PARAMS runtime_prefixes.import=runtime_b_ runtime_prefixes.internal=runtime_bi_
    )

    _add_one_aot_test(
        generator_aot_runtime_prefixes_iso
        SRCS runtime_prefixes_iso_aottest.cpp
        DEPS rniso_none rniso_a rniso_b rniso_none_c rniso_a_c rniso_b_c
    )
endif ()

# string_param_aottest.cpp
# string_param_generator.cpp
_add_halide_libraries(string_param PARAMS "rpn_expr=5 y * x +")
_add_halide_aot_tests(string_param)

# stubtest_aottest.cpp
# stubtest_generator.cpp
# stubtest_jittest.cpp
add_halide_generator(stubtest.generator SOURCES stubtest_generator.cpp)
add_halide_stub(stubtest.stub FROM stubtest.generator GENERATOR stubtest)

if (NOT ${_USING_WASM} AND TARGET Halide::Halide)
    add_executable(generator_jit_stubtest stubtest_jittest.cpp stubtest_generator.cpp)
    target_link_libraries(generator_jit_stubtest PRIVATE Halide::Test stubtest.stub)
    add_halide_test(generator_jit_stubtest GROUPS generator)
endif ()

_add_halide_libraries(
    stubtest
    FROM stubtest.generator
    PARAMS
        untyped_buffer_input.type=uint8
        untyped_buffer_input.dim=3
        simple_input.type=float32
        array_input.type=float32
        array_input.size=2
        int_arg.size=2
        tuple_output.type=float32,float32
        vectorize=true
    OMIT_C_BACKEND
)
_add_halide_aot_tests(stubtest OMIT_C_BACKEND)

# stubuser_aottest.cpp
# stubuser_generator.cpp
add_halide_generator(
    stubuser.generator
    SOURCES
        stubuser_generator.cpp
        stubtest_generator.cpp
        configure_generator.cpp
    LINK_LIBRARIES configure.stub stubtest.stub
)
_add_halide_libraries(stubuser FROM stubuser.generator OMIT_C_BACKEND)
_add_halide_libraries(
    stubuser_auto
    ENABLE_IF WITH_AUTOSCHEDULERS
    FROM stubuser.generator
    GENERATOR_NAME stubuser
    FUNCTION_NAME stubuser_auto
    AUTOSCHEDULER Halide::Mullapudi2016
    PLUGINS Halide::Mullapudi2016
    OMIT_C_BACKEND
)
_add_halide_aot_tests(
    stubuser
    ENABLE_IF WITH_AUTOSCHEDULERS AND NOT ${_USING_WASM}
    HALIDE_LIBRARIES stubuser stubuser_auto
    OMIT_C_BACKEND
)

# configure_jittest.cpp
# (configure.stub was already created FROM configure.generator, above, for stubuser)
if (NOT ${_USING_WASM} AND TARGET Halide::Halide)
    add_executable(generator_jit_configure configure_jittest.cpp configure_generator.cpp)
    target_link_libraries(generator_jit_configure PRIVATE Halide::Test configure.stub)
    add_halide_test(generator_jit_configure GROUPS generator)
endif ()

# example_jittest.cpp
if (NOT ${_USING_WASM} AND TARGET Halide::Halide)
    add_halide_stub(example.stub FROM example.generator GENERATOR example)
    add_executable(generator_jit_example example_jittest.cpp example_generator.cpp)
    target_link_libraries(generator_jit_example PRIVATE Halide::Test example.stub)
    add_halide_test(generator_jit_example GROUPS generator)
endif ()

if (NOT ${_USING_WASM})
    # rungen_test.cpp
    #
    # Exercises Halide::RunGen::RunGen directly (rather than via the RunGenMain driver), using
    # the plain (non-extra-key-value) registration.cpp for "example" to verify that the argv/
    # metadata registration hook fires with the expected function pointers.
    add_executable(rungen_test rungen_test.cpp "${example_registration_cpp}")
    target_link_libraries(rungen_test PRIVATE example example.runtime Halide::ImageIO Halide::Tools)
    add_halide_test(rungen_test GROUPS generator)

    # registration_test.cpp
    #
    # Tests the registration mechanism (independent of RunGen) by linking three filters'
    # registration.cpp files, each compiled to call a per-filter
    # halide_register_extra_key_value_pairs_<name>() hook (defined by the test itself), and
    # checking that halide_register_argv_and_metadata() is invoked once per filter with the
    # expected argv/metadata/key-value-pairs.
    add_executable(
        registration_test
        registration_test.cpp
        "${blur2x2_registration_cpp}"
        "${cxx_mangling_registration_cpp}"
        "${pyramid_registration_cpp}"
    )
    set_source_files_properties(
        "${blur2x2_registration_cpp}"
        PROPERTIES
        COMPILE_DEFINITIONS
            HALIDE_REGISTER_EXTRA_KEY_VALUE_PAIRS_FUNC=halide_register_extra_key_value_pairs_blur2x2
    )
    set_source_files_properties(
        "${cxx_mangling_registration_cpp}"
        PROPERTIES
        COMPILE_DEFINITIONS
            HALIDE_REGISTER_EXTRA_KEY_VALUE_PAIRS_FUNC=halide_register_extra_key_value_pairs_cxx_mangling
    )
    set_source_files_properties(
        "${pyramid_registration_cpp}"
        PROPERTIES
        COMPILE_DEFINITIONS
            HALIDE_REGISTER_EXTRA_KEY_VALUE_PAIRS_FUNC=halide_register_extra_key_value_pairs_pyramid
    )
    target_link_libraries(registration_test PRIVATE blur2x2 cxx_mangling pyramid blur2x2.runtime)
    add_halide_test(registration_test GROUPS generator)
endif ()

# shuffler_aottest.cpp
# shuffler_generator.cpp
_add_halide_libraries(shuffler)
_add_halide_aot_tests(shuffler)

# templated_aottest.cpp
# templated_generator.cpp
_add_halide_libraries(templated)
_add_halide_aot_tests(templated)

# thread_pool_keep_awake_aottest.cpp
# thread_pool_keep_awake_generator.cpp
_add_halide_libraries(
    thread_pool_keep_awake
    # Requires threading support, not yet available for wasm tests
    ENABLE_IF NOT ${_USING_WASM}
)
_add_halide_aot_tests(
    thread_pool_keep_awake
    # Requires threading support, not yet available for wasm tests
    ENABLE_IF NOT ${_USING_WASM}
    GROUPS multithreaded
)

# thread_pool_empty_tasks_aottest.cpp
# thread_pool_empty_tasks_generator.cpp
_add_halide_libraries(
    thread_pool_empty_tasks
    # Requires threading support, not yet available for wasm tests
    ENABLE_IF NOT ${_USING_WASM}
)
_add_halide_aot_tests(
    thread_pool_empty_tasks
    # Requires threading support, not yet available for wasm tests
    ENABLE_IF NOT ${_USING_WASM}
    GROUPS multithreaded
)

# thread_pool_lost_wakeup_aottest.cpp
# thread_pool_lost_wakeup_generator.cpp
_add_halide_libraries(
    thread_pool_lost_wakeup
    # Requires threading support, not yet available for wasm tests
    ENABLE_IF NOT ${_USING_WASM}
)
_add_halide_aot_tests(
    thread_pool_lost_wakeup
    # Requires threading support, not yet available for wasm tests
    ENABLE_IF NOT ${_USING_WASM}
    GROUPS multithreaded
)

# tiled_blur_aottest.cpp
# tiled_blur_generator.cpp
_add_halide_libraries(tiled_blur)
_add_halide_aot_tests(tiled_blur HALIDE_LIBRARIES tiled_blur blur2x2)

# user_context_aottest.cpp
# user_context_generator.cpp
_add_halide_libraries(user_context FEATURES user_context)
_add_halide_aot_tests(user_context GROUPS multithreaded)

# user_context_insanity_aottest.cpp
# user_context_insanity_generator.cpp
_add_halide_libraries(user_context_insanity FEATURES user_context)
_add_halide_aot_tests(user_context_insanity GROUPS multithreaded)

# variable_num_threads_aottest.cpp
# variable_num_threads_generator.cpp
_add_halide_libraries(
    variable_num_threads
    # Requires threading support, not yet available for wasm tests
    ENABLE_IF NOT ${_USING_WASM}
)
_add_halide_aot_tests(
    variable_num_threads
    # Requires threading support, not yet available for wasm tests
    ENABLE_IF NOT ${_USING_WASM}
    GROUPS multithreaded
)
