# GVM RISC-V DSM QEMU 补丁与双机脚本归档

本目录保存 RISC-V GVM DSM 的 QEMU 补丁和双机启动脚本。源码的权威版本
是本仓库的 `riscv-dsm` 分支；补丁用于离线归档、审阅和从指定基线重建。

## 版本关系

- 仓库：`git@github.com:suyingze/gvm-riscv-qemu.git`
- 原始 shared-memory 补丁基线：`2cb13bb5b`
- round12 DSM 快照：`b8d57aecefaf`
- 双机 round13 源码提交：`29c93ddfb`
- round13 源码 tree：`f9cb9a313c8b78b90f5e8dc949557469bce6115f`

推荐直接检出完整分支：

```bash
git switch riscv-dsm
```

## 补丁顺序

| 类型 | 文件 | 作用 |
| --- | --- | --- |
| 必需 1 | `0001-qemu-riscv-enable-minimal-kvm-dsm.patch` | QEMU DSM 主体，并已包含 PLIC 外部中断跨节点转发 |
| 仅供审阅 | `0002-qemu-riscv-forward-plic-external-irqs.patch` | `0001` 中外部中断部分的独立摘录，不得在 `0001` 之后再次应用 |
| 必需 2 | `0003-qemu-fix-remote-vcpu-shutdown.patch` | 修复 remote vCPU teardown 的 BQL 和完成条件同步 |
| 必需 3 | `0004-riscv-order-remote-HSM-startup-across-DSM-nodes.patch` | 传递源节点/Guest cycles，并等待目标 vCPU ready IPI 后再回复源节点 |

正确的完整补丁链是 `0001 -> 0003 -> 0004`，明确跳过 `0002`：

```bash
PATCH_DIR=/absolute/path/to/gvm-riscv-dsm-patches
git checkout 2cb13bb5b
git apply "$PATCH_DIR/0001-qemu-riscv-enable-minimal-kvm-dsm.patch"
git apply "$PATCH_DIR/0003-qemu-fix-remote-vcpu-shutdown.patch"
git apply "$PATCH_DIR/0004-riscv-order-remote-HSM-startup-across-DSM-nodes.patch"
```

上述补丁链已在临时 worktree 中实际应用；重建后的 tree 与
`29c93ddfb` 完全一致。

注意：当前 `riscv-shared-memory` 分支已经包含后续外部中断修复，直接在该
分支上重放旧 `0001` 会发生重复冲突。需要补丁重建时应使用上面的精确提交；
日常使用则直接检出 `riscv-dsm`。

## round13 的关键变化

- HSM 路由消息携带源 `dsm_id` 和源节点 Guest cycle 样本。
- 目标 QEMU 调用 KVM 启动远端 vCPU 后，等待该 vCPU 的 ready IPI 跨节点发出。
- 源 QEMU 收到目标节点 ACK 后才让原始 SBI HSM 调用继续执行。
- 与 Linux `0003` 共同建立启动页、CPU 上线通知和 Guest timer 的跨节点顺序。

QEMU `linux-headers/linux/kvm.h` 中的 `struct kvm_dsm_riscv_hsm` 必须与
Linux UAPI 同步，不能只更新其中一个仓库。

## 双机脚本

`two-node-scripts/` 中保存验证时使用的脚本：

- `start-common.sh`：统一 QEMU、Guest 镜像、CPU 隔离和集群 IP 参数；
- `start-dsm-node0.sh`、`start-dsm-node1.sh`：完整 systemd 启动；
- `start-dsm-quick-node0.sh`、`start-dsm-quick-node1.sh`：使用 `rdinit=/bin/sh` 的快速启动；
- `start-baseline-4vcpu.sh`：单机四 vCPU 对照组；
- `gvm-dsm-kvm.modules-load.conf`：测试宿主持久加载 KVM 模块的配置片段。

默认 DSM 直连地址为 `172.31.255.1 172.31.255.2`，默认将 Guest CPU2-3
标记为远端 CPU。镜像路径、CPU 数、内存和 IP 均可通过脚本顶部对应环境变量覆盖。

## 已验证部署快照

2026-09-28 两台服务器部署目录中的产物哈希一致：

| 产物 | SHA-256 |
| --- | --- |
| `kvm.ko` | `9ce74f41597bb534a05aeabb0f5f14428227b5593207ce73b30ddfcdf085543e` |
| `qemu-system-riscv64` | `e6f4d1a07ce2101fde63c1e0de94fe014aacd47757373d6fbebfaae9011062b4` |

验证范围包括双机 TCP 直连、四个 Guest CPU 上线、完整 systemd 启动、终端
登录以及短时 CPU/OpenSSL 负载。该归档属于研究原型，不代表生产可用性结论。
