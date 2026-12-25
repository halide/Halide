#!/usr/bin/env bash
# Configure, build, install, and sanity-check a per-backend AOT Halide_GPUTests
# bundle (generator tests + GPU apps, plus Anderson2021 CUDA demos when backend
# is cuda). Reuses shared build-gpu-aot-test and build-gpu-aot-apps directories
# across backends so generators and vcpkg packages are only built once.
#
# Usage: build-gpu-aot-bundle.sh <linux|windows> <backend> <halide-target> <bundle-dir>
#
# Expected environment:
#   GITHUB_WORKSPACE         Halide source checkout root (with install/ extracted)
#   VCPKG_INSTALLATION_ROOT  vcpkg root directory
#   CUDA_SDK_DIR             Minimal CUDA SDK root (required when backend=cuda)

set -euo pipefail

if (($# != 4)); then
    echo "Usage: $0 <linux|windows> <backend> <halide-target> <bundle-dir>" >&2
    exit 2
fi

platform="$1"
backend="$2"
halide_target="$3"
bundle_dir="$4"

to_cmake_path() {
    if command -v cygpath >/dev/null 2>&1; then
        cygpath -m "$1"
    else
        printf '%s\n' "$1"
    fi
}

workspace="$(to_cmake_path "${GITHUB_WORKSPACE}")"
vcpkg_root="$(to_cmake_path "${VCPKG_INSTALLATION_ROOT}")"
bundle_cmake="$(to_cmake_path "${bundle_dir}")"

common_test_args=(
    -G Ninja
    -S test
    -B build-gpu-aot-test
    -DCMAKE_BUILD_TYPE=RelWithDebInfo
    "-DCMAKE_PREFIX_PATH=${workspace}/install"
    "-DCMAKE_TOOLCHAIN_FILE=${vcpkg_root}/scripts/buildsystems/vcpkg.cmake"
    "-DVCPKG_MANIFEST_DIR=${workspace}"
    -DVCPKG_MANIFEST_FEATURES=developer
    -DHalide_BUILDING_IN_CI=ON
    "-DHalide_TARGET=${halide_target}"
    -DWITH_TEST_GENERATOR=ON
    -DWITH_TEST_CORRECTNESS=OFF
    -DWITH_TEST_PERFORMANCE=OFF
    -DWITH_TEST_WARNING=OFF
    -DWITH_TEST_RUNTIME=OFF
    -DWITH_TEST_FUZZ=OFF
    -DWITH_TEST_DEBUGGER=OFF
)

common_apps_args=(
    -G Ninja
    -S apps
    -B build-gpu-aot-apps
    -DCMAKE_BUILD_TYPE=RelWithDebInfo
    "-DCMAKE_PREFIX_PATH=${workspace}/install"
    "-DCMAKE_TOOLCHAIN_FILE=${vcpkg_root}/scripts/buildsystems/vcpkg.cmake"
    "-DVCPKG_MANIFEST_DIR=${workspace}"
    -DVCPKG_MANIFEST_FEATURES=developer
    "-DHalide_TARGET=${halide_target}"
    -DENABLE_APPS_C_BACKEND=OFF
    -DENABLE_APPS_FFT=OFF
    -DENABLE_APPS_HANNK=OFF
    -DENABLE_APPS_HELLOPYTORCH=OFF
    -DENABLE_APPS_HEXAGON_BENCHMARKS=OFF
    -DENABLE_APPS_HEXAGON_DMA=OFF
    -DENABLE_APPS_LINEAR_ALGEBRA=OFF
    -DENABLE_APPS_LINEAR_BLUR=OFF
    -DENABLE_APPS_ONNX=OFF
    -DENABLE_APPS_RESIZE=OFF
    -DENABLE_APPS_RESNET_50=OFF
    -DENABLE_APPS_SIMPLIFIER_RULE_VERIFIER=OFF
    -DENABLE_APPS_WAVELET=OFF
)

if [[ ${backend} == "cuda" ]]; then
    cuda_root="$(to_cmake_path "${CUDA_SDK_DIR:?CUDA_SDK_DIR must be set for cuda backend}")"
    common_test_args+=(-DWITH_TEST_AUTO_SCHEDULE=ON "-DCUDAToolkit_ROOT=${cuda_root}")
    common_apps_args+=("-DCUDAToolkit_ROOT=${cuda_root}")
else
    common_test_args+=(-DWITH_TEST_AUTO_SCHEDULE=OFF)
fi

if [[ ${platform} == "windows" ]]; then
    common_test_args+=(-DVCPKG_USE_LEGACY_APPLOCAL=ON)
    common_apps_args+=(-DVCPKG_USE_LEGACY_APPLOCAL=ON)
    if [[ ${halide_target} == *d3d12compute* ]]; then
        common_test_args+=(-DHalide_BUNDLE_DXCOMPILER=ON)
        common_apps_args+=(-DHalide_BUNDLE_DXCOMPILER=ON)
    else
        common_test_args+=(-DHalide_BUNDLE_DXCOMPILER=OFF)
        common_apps_args+=(-DHalide_BUNDLE_DXCOMPILER=OFF)
    fi
fi

rm -rf "${bundle_dir}"

echo "=== Building AOT GPU tests for ${backend} (${halide_target}) ==="
cmake "${common_test_args[@]}"
cmake --build build-gpu-aot-test --target build_gpu
cmake --install build-gpu-aot-test --component Halide_GPUTests --prefix "${bundle_cmake}/test"

echo "=== Building AOT GPU apps for ${backend} (${halide_target}) ==="
cmake "${common_apps_args[@]}"
cmake --build build-gpu-aot-apps --target build_gpu
cmake --install build-gpu-aot-apps --component Halide_GPUTests --prefix "${bundle_cmake}/apps"

# Verify bundle integrity: never ship host GPU driver libraries.
driver_libs="$(find "${bundle_dir}" \( \
    -iname 'libcuda.so*' -o -iname 'libnvidia-*.so*' -o -iname 'libOpenCL.so*' -o -iname 'libvulkan.so*' \
    -o -iname 'nvcuda.dll' -o -iname 'opencl.dll' -o -iname 'vulkan-1.dll' -o -iname 'd3d12.dll' -o -iname 'dxgi.dll' \
    \) -print)"
if [[ -n ${driver_libs} ]]; then
    echo "ERROR: GPU driver libraries must not be bundled in Halide_GPUTests:" >&2
    echo "${driver_libs}" >&2
    exit 1
fi

if [[ ${backend} == "cuda" ]]; then
    if [[ ${platform} == "linux" ]]; then
        for req in \
            test/bin/anderson2021_demo_apps_autoscheduler \
            test/bin/anderson2021_demo_included_schedule_file \
            apps/bin/cuda_mat_mul \
            apps/lib/libcudart.so.12 \
            apps/lib/libcublas.so.12 \
            apps/lib/libcublasLt.so.12; do
            if [[ ! -e "${bundle_dir}/${req}" ]]; then
                echo "ERROR: expected '${req}' in CUDA AOT bundle ${bundle_dir}" >&2
                exit 1
            fi
        done
    else
        for req in \
            test/bin/anderson2021_demo_apps_autoscheduler.exe \
            test/bin/anderson2021_demo_included_schedule_file.exe \
            apps/bin/cuda_mat_mul.exe \
            apps/bin/cudart64_12.dll \
            apps/bin/cublas64_12.dll \
            apps/bin/cublasLt64_12.dll; do
            if [[ ! -e "${bundle_dir}/${req}" ]]; then
                echo "ERROR: expected '${req}' in CUDA AOT bundle ${bundle_dir}" >&2
                exit 1
            fi
        done
    fi
fi

if [[ ${platform} == "windows" && ${halide_target} == *d3d12compute* ]]; then
    for sub in test apps; do
        for dll in dxcompiler.dll dxil.dll; do
            if [[ ! -e "${bundle_dir}/${sub}/bin/${dll}" ]]; then
                echo "ERROR: expected '${sub}/bin/${dll}' in D3D12 AOT bundle ${bundle_dir}" >&2
                exit 1
            fi
        done
    done
fi

du -sh "${bundle_dir}"
