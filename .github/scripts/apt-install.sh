#!/usr/bin/env bash
# Install apt packages on GitHub-hosted Ubuntu runners with index-refresh
# retries and removal of Microsoft's flaky apt source list.
set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

sudo rm -f \
    /etc/apt/sources.list.d/microsoft-prod.list \
    /etc/apt/sources.list.d/microsoft-prod.sources

"${script_dir}/retry.sh" sudo apt-get update

if (($# == 0)); then
    exit 0
fi

for attempt in 1 2 3; do
    if sudo apt-get install -y -o Acquire::Retries=5 "$@"; then
        exit 0
    fi
    if ((attempt == 3)); then
        exit 1
    fi
    echo "apt-get install failed (attempt ${attempt}/3), refreshing index and retrying in 10s..." >&2
    sleep 10
    "${script_dir}/retry.sh" sudo apt-get update
done
