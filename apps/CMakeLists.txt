##
# Test apps from the perspective of a consuming project.
##

cmake_minimum_required(VERSION 3.28)
project(Halide_apps)

enable_testing()

if (CMAKE_SYSTEM_NAME MATCHES "Windows")
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/bin")
endif ()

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

function(add_app app_name)
    set(options NO_GPU EXIT_CODE_ONLY)
    cmake_parse_arguments(ARG "${options}" "" "" ${ARGN})

    string(TOUPPER "ENABLE_APPS_${app_name}" opt)
    option(${opt} "Build apps/${app_name}" ON)
    if (NOT ${opt})
        return()
    endif ()

    set(_Halide_current_app_name "${app_name}")
    if (ARG_NO_GPU)
        set(_Halide_current_app_is_gpu FALSE)
    else ()
        set(_Halide_current_app_is_gpu TRUE)
    endif ()
    set(_Halide_current_app_exit_code_only "${ARG_EXIT_CODE_ONLY}")
    set_property(GLOBAL PROPERTY _Halide_current_app_test_dirs "")
    set_property(GLOBAL PROPERTY _Halide_current_app_test_names "")

    add_subdirectory(${app_name})

    # Re-ensure the gpu label survives even if an app explicitly called
    # set_tests_properties(... PROPERTIES LABELS ...).
    if (_Halide_current_app_is_gpu)
        get_property(_test_dirs GLOBAL PROPERTY _Halide_current_app_test_dirs)
        get_property(_test_names GLOBAL PROPERTY _Halide_current_app_test_names)
        foreach (_test_dir _test_name IN ZIP_LISTS _test_dirs _test_names)
            get_property(_labels TEST "${_test_name}" DIRECTORY "${_test_dir}" PROPERTY LABELS)
            if (NOT "gpu" IN_LIST _labels)
                set_property(TEST "${_test_name}"
                    DIRECTORY "${_test_dir}"
                    APPEND
                    PROPERTY LABELS gpu
                )
            endif ()
        endforeach ()
    endif ()
endfunction()

# Mea culpa: wrap CMake's built-in add_test() so individual app CMakeLists.txt
# files stay self-contained, nothing-up-my-sleeves examples with bare add_test()
# calls (referencing relative paths like `images/rgb.png`), while top-level
# apps/ centrally stages referenced `apps/images/*` files once into the build
# root, defaults test WORKING_DIRECTORY there, and applies Halide CI's test
# conventions (labels, Success!/[SKIP] regexes, missing-image guards, and
# Halide_GPUTests bundle registration). Apps that need custom test properties
# (e.g. WORKING_DIRECTORY, ENVIRONMENT, FIXTURES, or a custom
# PASS_REGULAR_EXPRESSION) can still pass WORKING_DIRECTORY to add_test() or
# call set_tests_properties() afterward to override the defaults set here.
function(add_test)
    cmake_parse_arguments(
        ARG
        "COMMAND_EXPAND_LISTS"
        "NAME;WORKING_DIRECTORY"
        "COMMAND;CONFIGURATIONS"
        ${ARGN}
    )

    if (NOT ARG_NAME OR NOT ARG_COMMAND)
        _add_test(${ARGN})
        return()
    endif ()

    cmake_path(SET _images_dir NORMALIZE "${Halide_apps_SOURCE_DIR}/images")
    cmake_path(SET _staged_images_dir NORMALIZE "${Halide_apps_BINARY_DIR}/images")
    set(_bundle_args "")
    list(LENGTH ARG_COMMAND _cmd_len)
    if (_cmd_len GREATER 1)
        list(SUBLIST ARG_COMMAND 1 -1 _raw_args)
    else ()
        set(_raw_args "")
    endif ()

    foreach (_token IN LISTS _raw_args)
        if (_token MATCHES "^images/([^/]+)$")
            set(_img_name "${CMAKE_MATCH_1}")
            set(_src_image "${_images_dir}/${_img_name}")
            if (NOT EXISTS "${_src_image}")
                return()
            endif ()
            if (NOT _images_dir STREQUAL _staged_images_dir)
                file(MAKE_DIRECTORY "${_staged_images_dir}")
                file(CREATE_LINK "${_src_image}" "${_staged_images_dir}/${_img_name}" COPY_ON_ERROR)
            endif ()
            list(APPEND _bundle_args "${_src_image}")
        else ()
            list(APPEND _bundle_args "${_token}")
        endif ()
    endforeach ()

    _add_test(${ARGN})

    set(_labels "${_Halide_current_app_name}")
    set(_is_rungen_benchmark FALSE)
    if ("--benchmarks=all" IN_LIST ARG_COMMAND AND "--parsable_output" IN_LIST ARG_COMMAND)
        set(_is_rungen_benchmark TRUE)
        list(APPEND _labels benchmark_apps)
    endif ()
    if (_Halide_current_app_is_gpu)
        list(APPEND _labels gpu)
    endif ()

    set_tests_properties(
        "${ARG_NAME}"
        PROPERTIES
        LABELS "${_labels}"
        SKIP_REGULAR_EXPRESSION "\\[SKIP\\]"
    )

    if (NOT ARG_WORKING_DIRECTORY)
        set_tests_properties("${ARG_NAME}" PROPERTIES WORKING_DIRECTORY "${Halide_apps_BINARY_DIR}")
    endif ()

    if (_is_rungen_benchmark)
        set_tests_properties(
            "${ARG_NAME}"
            PROPERTIES
            PASS_REGULAR_EXPRESSION "BEST_TIME_MSEC_PER_ITER"
        )
    elseif (NOT _Halide_current_app_exit_code_only)
        set_tests_properties("${ARG_NAME}" PROPERTIES PASS_REGULAR_EXPRESSION "Success!")
    endif ()

    set_property(GLOBAL APPEND PROPERTY _Halide_current_app_test_dirs "${CMAKE_CURRENT_SOURCE_DIR}")
    set_property(GLOBAL APPEND PROPERTY _Halide_current_app_test_names "${ARG_NAME}")

    if (_Halide_current_app_is_gpu AND COMMAND halide_register_gpu_test)
        list(GET ARG_COMMAND 0 _target)
        halide_register_gpu_test(NAME "${ARG_NAME}" TARGET "${_target}" ARGS ${_bundle_args})
    endif ()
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
