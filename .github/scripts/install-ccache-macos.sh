#!/usr/bin/env bash
# Download and install the official universal (arm64 + x86_64) macOS ccache
# binary from GitHub Releases, avoiding Homebrew source builds on Intel runners.
#
# Usage: install-ccache-macos.sh <dest-bin-dir>

set -euo pipefail

if (($# != 1)); then
    echo "Usage: $0 <dest-bin-dir>" >&2
    exit 2
fi

dest="$1"

readonly CCACHE_VERSION="4.14.4"
readonly CCACHE_ARCHIVE="ccache-${CCACHE_VERSION}-darwin.tar.gz"
readonly CCACHE_URL="https://github.com/ccache/ccache/releases/download/v${CCACHE_VERSION}/${CCACHE_ARCHIVE}"
readonly CCACHE_SHA256="de1429cbcd37d761c5b01153aa99f6f7df7b9a6796d0bd6661bea72782954c72"

if command -v ccache >/dev/null 2>&1; then
    exit 0
fi

tmp_root="$(mktemp -d "${RUNNER_TEMP:-/tmp}/ccache-install-XXXXXX")"
cleanup() {
    rm -rf "${tmp_root}"
}
trap cleanup EXIT

archive="${tmp_root}/${CCACHE_ARCHIVE}"
curl --fail --show-error --location --retry 3 --retry-delay 5 \
    --output "${archive}" "${CCACHE_URL}"

echo "${CCACHE_SHA256}  ${archive}" | shasum -a 256 -c -

tar -xzf "${archive}" -C "${tmp_root}"
mkdir -p "${dest}"
install -m 0755 "${tmp_root}/ccache-${CCACHE_VERSION}-darwin/ccache" "${dest}/ccache"
