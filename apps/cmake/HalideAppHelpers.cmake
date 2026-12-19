##
# Helper for registering Halide app CTests (and GPU test bundles).
#
# Usage:
#   include("${CMAKE_CURRENT_LIST_DIR}/../cmake/HalideAppHelpers.cmake")
#
#   add_app_test(
#       NAME unsharp_filter
#       COMMAND unsharp_filter @IMAGE_RGBA@ out.png
#       LABELS unsharp gpu
#   )
#
# Supported image placeholders (resolved under apps/images/):
#   @IMAGE_RGB@        -> apps/images/rgb.png
#   @IMAGE_RGBA@       -> apps/images/rgba.png
#   @IMAGE_GRAY@       -> apps/images/gray.png
#   @IMAGE_BAYER_RAW@  -> apps/images/bayer_raw.png
#   @IMAGE_RGB_SMALL@  -> apps/images/rgb_small.png
#
# If any placeholder image is missing from disk, the test is skipped cleanly.
# Pass USE_EXIT_CODE_ONLY (for example on benchmark_apps RunGen tests) to omit
# the default PASS_REGULAR_EXPRESSION ("Success!") and SKIP_REGULAR_EXPRESSION.
##

cmake_path(SET _Halide_apps_images_dir NORMALIZE "${CMAKE_CURRENT_LIST_DIR}/../images")

function(add_app_test)
    set(options USE_EXIT_CODE_ONLY)
    set(oneValueArgs NAME)
    set(multiValueArgs COMMAND LABELS)
    cmake_parse_arguments(ARG "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    if (NOT ARG_NAME OR NOT ARG_COMMAND)
        message(FATAL_ERROR "add_app_test requires NAME and COMMAND")
    endif ()

    set(_resolved_command "")
    set(_uses_image FALSE)
    foreach (_token IN LISTS ARG_COMMAND)
        set(_image_file "")
        if (_token STREQUAL "@IMAGE_RGB@")
            set(_image_file "${_Halide_apps_images_dir}/rgb.png")
        elseif (_token STREQUAL "@IMAGE_RGBA@")
            set(_image_file "${_Halide_apps_images_dir}/rgba.png")
        elseif (_token STREQUAL "@IMAGE_GRAY@")
            set(_image_file "${_Halide_apps_images_dir}/gray.png")
        elseif (_token STREQUAL "@IMAGE_BAYER_RAW@")
            set(_image_file "${_Halide_apps_images_dir}/bayer_raw.png")
        elseif (_token STREQUAL "@IMAGE_RGB_SMALL@")
            set(_image_file "${_Halide_apps_images_dir}/rgb_small.png")
        endif ()

        if (_image_file)
            if (NOT EXISTS "${_image_file}")
                return()
            endif ()
            set(_uses_image TRUE)
            list(APPEND _resolved_command "${_image_file}")
        else ()
            list(APPEND _resolved_command "${_token}")
        endif ()
    endforeach ()

    add_test(NAME "${ARG_NAME}" COMMAND ${_resolved_command})

    if (ARG_LABELS)
        set_tests_properties("${ARG_NAME}" PROPERTIES LABELS "${ARG_LABELS}")
    endif ()

    if (NOT ARG_USE_EXIT_CODE_ONLY)
        set_tests_properties(
            "${ARG_NAME}"
            PROPERTIES
            PASS_REGULAR_EXPRESSION "Success!"
            SKIP_REGULAR_EXPRESSION "\\[SKIP\\]"
        )
    endif ()

    if ("gpu" IN_LIST ARG_LABELS AND COMMAND halide_register_gpu_test)
        list(GET _resolved_command 0 _target)
        set(_args "")
        list(LENGTH _resolved_command _cmd_len)
        if (_cmd_len GREATER 1)
            list(SUBLIST _resolved_command 1 -1 _args)
        endif ()

        set(_workdir_opt "")
        if (_uses_image)
            set(_workdir_opt USE_WORK_DIR)
        endif ()

        halide_register_gpu_test(
            NAME "${ARG_NAME}"
            TARGET "${_target}"
            ARGS ${_args} ${_workdir_opt}
        )
    endif ()
endfunction()
