#!/usr/bin/env bash
# Run a command with retries (default: 3 attempts, 10s delay).
set -euo pipefail

attempts="${RETRY_ATTEMPTS:-3}"
delay="${RETRY_DELAY:-10}"

for ((attempt = 1; attempt <= attempts; attempt++)); do
    if "$@"; then
        exit 0
    fi
    if ((attempt == attempts)); then
        exit 1
    fi
    echo "Command failed (attempt ${attempt}/${attempts}), retrying in ${delay}s..." >&2
    sleep "${delay}"
done
