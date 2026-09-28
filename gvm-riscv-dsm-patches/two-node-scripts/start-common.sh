#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

QEMU_PATH="${QEMU_PATH:-${HOME}/gvm-riscv-work/qemu-10.1.2-dsm/build/qemu-system-riscv64}"
KERNEL_PATH="${KERNEL_PATH:-${HOME}/riscv/vmlinuz-6.17.0-35-generic}"
INITRD_PATH="${INITRD_PATH:-${HOME}/riscv/initrd.img-6.17.0-35-generic}"
ROOTFS_PATH="${ROOTFS_PATH:-${HOME}/riscv/ubuntu-24.04-server-cloudimg-riscv64.img}"
SEED_PATH="${SEED_PATH:-${HOME}/riscv/seed.img}"

QEMU_MEM="${QEMU_MEM:-2048}"
QEMU_SMP="${QEMU_SMP:-4}"
CLUSTER_IPLIST="${CLUSTER_IPLIST:-172.31.255.1 172.31.255.2}"
DSM_REMOTE_CPUS="${DSM_REMOTE_CPUS:-2-3}"
DSM_IRQ_CPUS="${DSM_IRQ_CPUS:-0-1}"
GUEST_APPEND_EXTRA="${GUEST_APPEND_EXTRA:-}"

GUEST_APPEND_DEFAULT="root=LABEL=cloudimg-rootfs ro console=ttyS0 earlycon=sbi systemd.mask=plymouth-start.service systemd.mask=plymouth-quit.service systemd.mask=plymouth-quit-wait.service systemd.mask=systemd-networkd-wait-online.service module_blacklist=physmap isolcpus=${DSM_REMOTE_CPUS} irqaffinity=${DSM_IRQ_CPUS}"
GUEST_APPEND="${GUEST_APPEND:-${GUEST_APPEND_DEFAULT}}"
if [[ -n "${GUEST_APPEND_EXTRA}" ]]; then
    GUEST_APPEND+=" ${GUEST_APPEND_EXTRA}"
fi

if [[ ! -x "${QEMU_PATH}" ]]; then
    echo "missing executable QEMU_PATH=${QEMU_PATH}" >&2
    exit 1
fi

for f in "${KERNEL_PATH}" "${INITRD_PATH}" "${ROOTFS_PATH}" "${SEED_PATH}"; do
    if [[ ! -f "${f}" ]]; then
        echo "missing file: ${f}" >&2
        exit 1
    fi
done

qemu_args=(
    -machine virt,accel=kvm
    -cpu host
    -m "${QEMU_MEM}"
    -smp "${QEMU_SMP}"
    -nographic
    -kernel "${KERNEL_PATH}"
    -initrd "${INITRD_PATH}"
    -append "${GUEST_APPEND}"
    -device virtio-blk-pci,drive=hd0
    -drive "file=${ROOTFS_PATH},format=qcow2,id=hd0,if=none,file.locking=off"
    -device virtio-blk-pci,drive=cidata
    -drive "file=${SEED_PATH},format=raw,id=cidata,if=none,readonly=on,file.locking=off"
)
