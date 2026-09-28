#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

export GUEST_APPEND_EXTRA="${GUEST_APPEND_EXTRA:-rdinit=/bin/sh}"

exec "${SCRIPT_DIR}/start-dsm-node0.sh"
