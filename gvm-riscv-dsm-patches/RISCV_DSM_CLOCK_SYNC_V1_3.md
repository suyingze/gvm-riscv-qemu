# RISC-V GiantVM DSM clock synchronization v1.3

Validated on 2026-11-20 with two Milk-V Titan hosts and the RVCK RDMA DSM
backend.

## Paired branches

- QEMU: `suyingze/gvm-riscv-qemu`, branch `riscv-dsm-clock-sync-v1.3`
- RVCK: `suyingze/rvck-gvm-riscv`, branch `riscv-dsm-clock-sync-v1.3`

The QEMU and KVM changes must be deployed together.  The old KVM/QEMU pair
must not be used with the non-isolated default because cross-host virtual-time
jumps can cause false systemd timeouts.

## Default launch policy

The managed launch scripts now default to:

```text
DSM_ISOLATE_REMOTE_CPUS=0
DSM_PIN_IRQS_TO_LOCAL_CPUS=0
```

This lets the Guest scheduler use CPU0-3 and leaves the kernel default IRQ
affinity mask at all four vCPUs.  Set `DSM_ISOLATE_REMOTE_CPUS=1` and
`DSM_PIN_IRQS_TO_LOCAL_CPUS=1` together to reproduce the old
`isolcpus=2-3 irqaffinity=0-1` setup for controlled experiments.  The two
switches can also be changed independently for ablation tests.

Both the RDMA and TCP profiles select the clock-sync v1.3 QEMU by default and
allow an explicit `DSM_QEMU_PATH_OVERRIDE`.

## Validation summary

With clock-sync v1.3 and no `isolcpus`:

- two runs reached the serial login prompt in approximately 4-5 minutes;
- an interactive run completed login and cloud-init;
- `multi-user.target`, `graphical.target`, and `cloud-init.target` were active;
- CPU0-3 were online, the isolated CPU list was empty, and `nproc` returned 4;
- tasks explicitly pinned to each CPU succeeded;
- `stress-ng --cpu 4 --timeout 10s` passed all four workers;
- the interactive validation run reported no soft lockup, RCU stall, Oops, or
  panic after the stress check;
- Guest poweroff completed and both QEMU processes exited with status 0.

One earlier background run reported a recoverable CPU0 soft lockup before
cloud-init completed.  More repeated boots are required before claiming that
every non-isolated boot is warning-free.

The only failed systemd unit in the interactive run was
`fwupd-refresh.service`; the three main boot targets were active and no jobs
remained queued.

An additional run removed both `isolcpus` and `irqaffinity` while keeping all
other variables unchanged.  It reached the login prompt in approximately
4 minutes 54 seconds, completed cloud-init, reported `systemd` as `running`,
and had no failed units or queued jobs.  The default IRQ mask was `f`; timer
interrupts were distributed over CPU0-3, while the PLIC-backed virtio and
serial interrupts remained on CPU0.  Four individually pinned `stress-ng`
workers completed successfully, no kernel warning was detected, and both
QEMU processes exited with status 0 after Guest poweroff.

## Validated artifacts

```text
QEMU SHA-256: a38ddbc92c6c93c0df485ee156b0841a8f01f33b533cc3cd147a6e9299902212
KVM  SHA-256: cdba0c02d882c9158f8027f5878fd1726de6aa45f2d74ddf0ca83bc15e5d6908
Host kernel:  6.6.158-rvck-dsm-rdma-cleanup-v1.2
Guest kernel: 6.17.0-35-generic
```

The two-host managed RDMA `--check-only` preflight passed after deployment.
