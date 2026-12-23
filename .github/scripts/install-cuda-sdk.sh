#!/usr/bin/env bash
# Download and assemble a minimal CUDA 12.9.1 SDK (headers, stub driver lib,
# cudart, and cuBLAS shared libraries -- no nvcc binaries or static archives)
# from NVIDIA's official redistributable archives for hosted CI GPU bundle builds.
#
# Usage: install-cuda-sdk.sh <linux|windows> <dest-dir>

set -euo pipefail

if (($# != 2)); then
    echo "Usage: $0 <linux|windows> <dest-dir>" >&2
    exit 2
fi

platform="$1"
dest="$2"

readonly CUDA_BASE_URL="https://developer.download.nvidia.com/compute/cuda/redist"
readonly CUDA_VERSION="12.9.1"

case "${platform}" in
    linux)
        cudart_path="cuda_cudart/linux-x86_64/cuda_cudart-linux-x86_64-12.9.79-archive.tar.xz"
        cudart_sha256="1f6ad42d4f530b24bfa35894ccf6b7209d2354f59101fd62ec4a6192a184ce99"
        nvcc_path="cuda_nvcc/linux-x86_64/cuda_nvcc-linux-x86_64-12.9.86-archive.tar.xz"
        nvcc_sha256="7a1a5b652e5ef85c82b721d10672fc9a2dbaab44e9bd3c65a69517bf53998c35"
        cccl_path="cuda_cccl/linux-x86_64/cuda_cccl-linux-x86_64-12.9.27-archive.tar.xz"
        cccl_sha256="8b1a5095669e94f2f9afd7715533314d418179e9452be61e2fde4c82a3e542aa"
        cublas_path="libcublas/linux-x86_64/libcublas-linux-x86_64-12.9.1.4-archive.tar.xz"
        cublas_sha256="546addc4a9d82b8f23aa9ba9274b6bc0429a63008a31c759884ac24880796057"
        ;;
    windows)
        cudart_path="cuda_cudart/windows-x86_64/cuda_cudart-windows-x86_64-12.9.79-archive.zip"
        cudart_sha256="179e9c43b0735ffe67207b3da556eb5a0c50f3047961882b7657d3b822d34ef8"
        nvcc_path="cuda_nvcc/windows-x86_64/cuda_nvcc-windows-x86_64-12.9.86-archive.zip"
        nvcc_sha256="227b109663b5e57d2718bcabb24a4ba0d9d4e52d958e327dc476f7c28691be85"
        cccl_path="cuda_cccl/windows-x86_64/cuda_cccl-windows-x86_64-12.9.27-archive.zip"
        cccl_sha256="17aaa7c6b8f94a417d8f3261780b7e34b9cbdfab7513bce86768623b06aa28b5"
        cublas_path="libcublas/windows-x86_64/libcublas-windows-x86_64-12.9.1.4-archive.zip"
        cublas_sha256="d534d98b0b453a98914dbf3adf47d7e84b55037abf02f87466439e1dcef581ed"
        ;;
    *)
        echo "ERROR: unsupported platform '${platform}' (expected 'linux' or 'windows')" >&2
        exit 2
        ;;
esac

tmp_root="$(mktemp -d "${RUNNER_TEMP:-/tmp}/cuda-sdk-XXXXXX")"
cleanup() {
    rm -rf "${tmp_root}"
}
trap cleanup EXIT

download_and_extract() {
    local rel_path="$1"
    local expected_sha="$2"
    local out_dir="$3"
    local archive="${tmp_root}/${rel_path##*/}"

    curl --fail --show-error --location --retry 3 --retry-delay 5 \
        "${CUDA_BASE_URL}/${rel_path}" -o "${archive}"
    echo "${expected_sha}  ${archive}" | sha256sum --check --strict -

    mkdir -p "${out_dir}"
    (cd "${out_dir}" && cmake -E tar xf "${archive}")
    rm -f "${archive}"
}

rm -rf "${dest}"
mkdir -p "${dest}/bin" "${dest}/include" "${dest}/lib"

# 1. cuda_cudart: cuda.h, cuda_runtime.h, cuda_fp16.h, stubs/libcuda.so, cudart
download_and_extract "${cudart_path}" "${cudart_sha256}" "${tmp_root}/cudart"
cudart_dirs=("${tmp_root}"/cudart/*)
cp -a "${cudart_dirs[0]}/include/." "${dest}/include/"
cp -a "${cudart_dirs[0]}/lib/." "${dest}/lib/"
if [[ -d "${cudart_dirs[0]}/bin" ]]; then
    cp -a "${cudart_dirs[0]}/bin/." "${dest}/bin/"
fi
rm -rf "${tmp_root}/cudart"

# 2. cuda_nvcc: only crt/ host headers (needed by cuda_runtime.h); skip nvcc binaries
download_and_extract "${nvcc_path}" "${nvcc_sha256}" "${tmp_root}/nvcc"
nvcc_dirs=("${tmp_root}"/nvcc/*)
cp -a "${nvcc_dirs[0]}/include/." "${dest}/include/"
rm -rf "${tmp_root}/nvcc"

# 3. cuda_cccl: nv/target header (needed by cuda_fp16.h)
download_and_extract "${cccl_path}" "${cccl_sha256}" "${tmp_root}/cccl"
cccl_dirs=("${tmp_root}"/cccl/*)
cp -a "${cccl_dirs[0]}/include/." "${dest}/include/"
rm -rf "${tmp_root}/cccl"

# 4. libcublas: cublas_v2.h + shared/import libraries (drop bulky static archives)
download_and_extract "${cublas_path}" "${cublas_sha256}" "${tmp_root}/cublas"
cublas_dirs=("${tmp_root}"/cublas/*)
cp -a "${cublas_dirs[0]}/include/." "${dest}/include/"
cp -a "${cublas_dirs[0]}/lib/." "${dest}/lib/"
if [[ -d "${cublas_dirs[0]}/bin" ]]; then
    cp -a "${cublas_dirs[0]}/bin/." "${dest}/bin/"
fi
rm -rf "${tmp_root}/cublas"

# Strip static archives we never link against to keep the GHA cache compact.
find "${dest}/lib" -type f \( -name '*_static.a' -o -name '*_static.lib' -o -name 'libcudadevrt.a' -o -name 'cudadevrt.lib' \) -delete

# Sentinel file consumed by CMake's FindCUDAToolkit when nvcc is absent.
printf '{"cuda":{"version":"%s"}}\n' "${CUDA_VERSION}" >"${dest}/version.json"

if [[ ${platform} == "linux" ]]; then
    ln -sfn lib "${dest}/lib64"
    for req in include/cuda.h include/cuda_runtime.h include/crt/host_defines.h include/nv/target include/cublas_v2.h \
        lib64/libcudart.so lib64/stubs/libcuda.so lib64/libcublas.so; do
        if [[ ! -e "${dest}/${req}" ]]; then
            echo "ERROR: expected '${req}' in minimal CUDA SDK at ${dest}" >&2
            exit 1
        fi
    done
else
    # Normalize any DLLs unpacked under bin/x64/ into bin/ for FindCUDAToolkit.
    if [[ -d "${dest}/bin/x64" ]]; then
        cp -a "${dest}/bin/x64/." "${dest}/bin/"
    fi
    for req in include/cuda.h include/cuda_runtime.h include/crt/host_defines.h include/nv/target include/cublas_v2.h \
        lib/x64/cudart.lib lib/x64/cublas.lib bin/cudart64_12.dll bin/cublas64_12.dll bin/cublasLt64_12.dll; do
        if [[ ! -e "${dest}/${req}" ]]; then
            echo "ERROR: expected '${req}' in minimal CUDA SDK at ${dest}" >&2
            exit 1
        fi
    done
fi

du -sh "${dest}"
