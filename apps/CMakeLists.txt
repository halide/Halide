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
    string(TOUPPER "ENABLE_APPS_${app_name}" opt)
    option(${opt} "Build apps/${app_name}" ON)
    if (${opt})
        add_subdirectory(${app_name})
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
add_app(c_backend)
add_app(camera_pipe)
add_app(compositing)
add_app(conv_layer)
add_app(cuda_mat_mul)
add_app(depthwise_separable_conv)
add_app(fft)
add_app(gaussian_blur)
add_app(hannk)
add_app(harris)
# add_app(HelloAndroid)  # don't build HelloAndroid here because it is driven by gradle
# add_app(HelloBaremetal)  # cross-compiles for a bare-metal ARM target; see apps/HelloBaremetal/README.md
# add_app(HelloiOS)  # don't build HelloiOS here because it isn't universal.
add_app(HelloPyTorch)
# add_app(HelloWasm)  # driven by its own super-build; see apps/HelloWasm/README.md
add_app(hexagon_benchmarks)
add_app(hexagon_dma)
add_app(hist)
add_app(iir_blur)
add_app(interpolate)
add_app(lens_blur)
add_app(linear_algebra)
add_app(linear_blur)
add_app(local_laplacian)
add_app(max_filter)
add_app(nl_means)
add_app(onnx)
add_app(resize)
add_app(resnet_50)
add_app(simplifier_rule_verifier)
add_app(stencil_chain)
add_app(unsharp)
add_app(wavelet)
# keep-sorted end
