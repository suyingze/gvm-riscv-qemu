#!/usr/bin/env bash
set -euo pipefail

BASELINE_DIR="${BASELINE_DIR:-${HOME}/gvm-riscv-work/validated-dsm/baseline-4vcpu}"
QEMU_PATH="${QEMU_PATH:-${HOME}/gvm-riscv-work/qemu-10.1.2-dsm/build/qemu-system-riscv64}"
KERNEL_PATH="${KERNEL_PATH:-${HOME}/riscv/vmlinuz-6.17.0-35-generic}"
INITRD_PATH="${INITRD_PATH:-${HOME}/riscv/initrd.img-6.17.0-35-generic}"
ROOTFS_PATH="${ROOTFS_PATH:-${BASELINE_DIR}/baseline-4vcpu.qcow2}"
SEED_PATH="${SEED_PATH:-${HOME}/riscv/seed.img}"

for f in "${QEMU_PATH}" "${KERNEL_PATH}" "${INITRD_PATH}" \
         "${ROOTFS_PATH}" "${SEED_PATH}"; do
    if [[ ! -e "${f}" ]]; then
        echo "missing required file: ${f}" >&2
        exit 1
    fi
done

exec "${QEMU_PATH}" \
    -machine virt,accel=kvm \
    -cpu host \
    -m 2048 \
    -smp 4 \
    -nographic \
    -kernel "${KERNEL_PATH}" \
    -initrd "${INITRD_PATH}" \
    -append "root=LABEL=cloudimg-rootfs ro console=ttyS0 earlycon=sbi systemd.mask=plymouth-start.service systemd.mask=plymouth-quit.service systemd.mask=plymouth-quit-wait.service systemd.mask=systemd-networkd-wait-online.service module_blacklist=physmap isolcpus=2-3 irqaffinity=0-1" \
    -device virtio-blk-pci,drive=hd0 \
    -drive "file=${ROOTFS_PATH},format=qcow2,id=hd0,if=none" \
    -device virtio-blk-pci,drive=cidata \
    -drive "file=${SEED_PATH},format=raw,id=cidata,if=none,readonly=on" \
    -global virtio-blk-pci.ioeventfd=off
