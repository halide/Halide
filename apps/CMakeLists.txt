##
# Test apps from the perspective of a consuming project.
##

cmake_minimum_required(VERSION 3.28)
project(Halide_apps)

enable_testing()

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/bin")
file(COPY "${CMAKE_CURRENT_SOURCE_DIR}/images" DESTINATION "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")

if (CMAKE_SYSTEM_NAME MATCHES "Windows" AND VCPKG_APPLOCAL_DEPS)
    # vcpkg's z-applocal deployment tool can crash the build if it loses a race
    # against another process (e.g. an antivirus scanner) transiently holding a
    # shared dependency DLL open (see https://github.com/microsoft/vcpkg-tool/issues/2076).
    # This is more likely to happen with many targets linking in parallel, as here.
    # Ask vcpkg to serialize its deployment step across targets to reduce how often
    # this occurs.
    set(X_VCPKG_APPLOCAL_DEPS_SERIALIZED ON)
endif ()

if (WIN32)
    option(ENABLE_APPS_HANNK "Build apps/hannk" OFF)
else ()
    option(ENABLE_APPS_HANNK "Build apps/hannk" ON)
endif ()

function(_Halide_collect_subdirs dir out_var)
    set(_result "${dir}")
    get_directory_property(_subs DIRECTORY "${dir}" SUBDIRECTORIES)
    foreach (_sub IN LISTS _subs)
        _Halide_collect_subdirs("${_sub}" _nested)
        list(APPEND _result ${_nested})
    endforeach ()
    set(${out_var} "${_result}" PARENT_SCOPE)
endfunction()

# Add an example app subdirectory and apply Halide CI's test conventions
# (labels, default WORKING_DIRECTORY in bin/, Success!/[SKIP] regexes, and
# Halide_GPUTests target registration) without requiring boilerplate inside
# individual app CMakeLists.txt files.
function(add_app app_name)
    set(options NO_GPU EXIT_CODE_ONLY)
    cmake_parse_arguments(ARG "${options}" "" "" ${ARGN})

    string(TOUPPER "ENABLE_APPS_${app_name}" opt)
    option(${opt} "Build apps/${app_name}" ON)
    if (NOT ${opt})
        return()
    endif ()

    add_subdirectory(${app_name})

    _Halide_collect_subdirs("${CMAKE_CURRENT_SOURCE_DIR}/${app_name}" _app_dirs)
    foreach (_dir IN LISTS _app_dirs)
        get_directory_property(_tests DIRECTORY "${_dir}" TESTS)
        foreach (_test IN LISTS _tests)
            get_property(_labels TEST "${_test}" DIRECTORY "${_dir}" PROPERTY LABELS)
            if (NOT "${app_name}" IN_LIST _labels)
                set_property(TEST "${_test}"
                    DIRECTORY "${_dir}"
                    APPEND
                    PROPERTY LABELS "${app_name}"
                )
            endif ()
            if (NOT ARG_NO_GPU AND NOT "gpu" IN_LIST _labels)
                set_property(TEST "${_test}" DIRECTORY "${_dir}" APPEND PROPERTY LABELS gpu)
            endif ()

            get_property(_wd TEST "${_test}" DIRECTORY "${_dir}" PROPERTY WORKING_DIRECTORY)
            if (NOT _wd)
                set_property(TEST "${_test}"
                    DIRECTORY "${_dir}"
                    PROPERTY WORKING_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
                )
            endif ()

            get_property(
                _skip_re
                TEST "${_test}"
                DIRECTORY "${_dir}"
                PROPERTY SKIP_REGULAR_EXPRESSION
            )
            if (NOT _skip_re)
                set_property(TEST "${_test}"
                    DIRECTORY "${_dir}"
                    PROPERTY SKIP_REGULAR_EXPRESSION "\\[SKIP\\]"
                )
            endif ()

            if (NOT ARG_EXIT_CODE_ONLY)
                get_property(
                    _pass_re
                    TEST "${_test}"
                    DIRECTORY "${_dir}"
                    PROPERTY PASS_REGULAR_EXPRESSION
                )
                if (NOT _pass_re)
                    set_property(TEST "${_test}"
                        DIRECTORY "${_dir}"
                        PROPERTY PASS_REGULAR_EXPRESSION "Success!|BEST_TIME_MSEC_PER_ITER"
                    )
                endif ()
            endif ()
        endforeach ()

        if (NOT ARG_NO_GPU AND COMMAND halide_register_gpu_target)
            get_directory_property(_targets DIRECTORY "${_dir}" BUILDSYSTEM_TARGETS)
            foreach (_target IN LISTS _targets)
                get_target_property(_target_type "${_target}" TYPE)
                if (NOT _target_type STREQUAL "EXECUTABLE")
                    continue()
                endif ()
                get_target_property(_link_libs "${_target}" LINK_LIBRARIES)
                if ("Halide::Generator" IN_LIST _link_libs)
                    continue()
                endif ()
                halide_register_gpu_target("${_target}")
            endforeach ()
        endif ()
    endforeach ()
endfunction()

# TODO: most of the apps need to be smartened to be crosscompilable under wasm.
find_package(Halide REQUIRED)
message(STATUS "Found Halide: ${Halide_DIR} (found version \"${Halide_VERSION}\")")
message(STATUS "Halide_TARGET: ${Halide_TARGET}")
if (Halide_TARGET MATCHES "wasm")
    message(WARNING "Skipping apps when building under wasm")
    return()
endif ()

if (EXISTS "${CMAKE_CURRENT_LIST_DIR}/../cmake/HalideGPUTestBundle.cmake")
    list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_LIST_DIR}/../cmake")
    include(HalideGPUTestBundle)
    install(
        DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/images"
        DESTINATION .
        COMPONENT Halide_GPUTests
        EXCLUDE_FROM_ALL
    )
endif ()

# keep-sorted start case=no ignore_prefixes=#
add_app(bgu)
add_app(bilateral_grid)
add_app(blur)
add_app(c_backend NO_GPU)
add_app(camera_pipe)
add_app(compositing)
add_app(conv_layer)
add_app(cuda_mat_mul)
add_app(depthwise_separable_conv)
add_app(fft NO_GPU)
add_app(gaussian_blur)
add_app(hannk NO_GPU EXIT_CODE_ONLY)
add_app(harris)
# add_app(HelloAndroid)  # don't build HelloAndroid here because it is driven by gradle
# add_app(HelloBaremetal)  # cross-compiles for a bare-metal ARM target; see apps/HelloBaremetal/README.md
# add_app(HelloiOS)  # don't build HelloiOS here because it isn't universal.
add_app(HelloPyTorch NO_GPU)
# add_app(HelloWasm)  # driven by its own super-build; see apps/HelloWasm/README.md
add_app(hexagon_benchmarks NO_GPU)
add_app(hexagon_dma NO_GPU)
add_app(hist)
add_app(iir_blur)
add_app(interpolate)
add_app(lens_blur)
add_app(linear_algebra NO_GPU)
add_app(linear_blur NO_GPU)
add_app(local_laplacian)
add_app(max_filter)
add_app(nl_means)
add_app(onnx NO_GPU)
add_app(resize NO_GPU)
add_app(resnet_50 NO_GPU)
add_app(simplifier_rule_verifier NO_GPU)
add_app(stencil_chain)
add_app(unsharp)
add_app(wavelet NO_GPU)
# keep-sorted end
