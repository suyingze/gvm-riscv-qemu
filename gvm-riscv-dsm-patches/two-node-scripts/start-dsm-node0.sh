#!/usr/bin/env bash
set -euo pipefail

source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/start-common.sh"

qemu_args+=(
    -global virtio-blk-pci.ioeventfd=off
    -local-cpu "cpus=2,start=0,iplist=${CLUSTER_IPLIST},dsm-iplist=${DSM_CLUSTER_IPLIST},router=${IO_ROUTER_BACKEND}"
)

exec "${QEMU_PATH}" "${qemu_args[@]}"
