#!/usr/bin/env bash
# Install apt packages on GitHub-hosted Ubuntu runners with index-refresh
# retries, per-attempt timeouts, and removal of Microsoft's flaky apt source.
set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

sudo rm -f \
    /etc/apt/sources.list.d/microsoft-prod.list \
    /etc/apt/sources.list.d/microsoft-prod.sources

apt_opts=(
    -o Acquire::Retries=5
    -o Acquire::http::Timeout=30
    -o Acquire::https::Timeout=30
)

"${script_dir}/retry.sh" sudo env DEBIAN_FRONTEND=noninteractive \
    timeout --kill-after=30 180 apt-get "${apt_opts[@]}" update

if (($# == 0)); then
    exit 0
fi

for attempt in 1 2 3; do
    if sudo env DEBIAN_FRONTEND=noninteractive \
        timeout --kill-after=30 300 apt-get "${apt_opts[@]}" install -y "$@"; then
        exit 0
    fi
    if ((attempt == 3)); then
        exit 1
    fi
    echo "apt-get install failed (attempt ${attempt}/3), refreshing index and retrying in 10s..." >&2
    sleep 10
    "${script_dir}/retry.sh" sudo env DEBIAN_FRONTEND=noninteractive \
        timeout --kill-after=30 180 apt-get "${apt_opts[@]}" update
done
