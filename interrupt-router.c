#include "qemu/osdep.h"
#include <linux/kvm.h>

#include "system/system.h"

#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/host-utils.h"
#include "qemu/timer.h"
#include "migration/migration.h"
#include "migration/qemu-file.h"

#if 0
#include "hw/i386/apic.h"
#include "hw/intc/ioapic.h"
#include "hw/i386/kvm/clock.h"
#endif
#include "hw/core/cpu.h"

#include "include/system/memory.h"
#include "system/address-spaces.h"

#include "interrupt-router.h"
#include "qom/object_interfaces.h"
#include "hw/boards.h"
#include "migration/rdma.h"

#define ROUTER_BUFFER_SIZE 1024

/* TCP */
#define ROUTER_HOST_LOCALHOST "127.0.0.1"
#define ROUTER_DEFAULT_PORT 40000
#define ROUTER_MAX_INDEX 63
#define CPU_INDEX_ANY -1

typedef enum RouterBackend {
    ROUTER_BACKEND_TCP,
    ROUTER_BACKEND_RDMA,
} RouterBackend;

static RouterBackend router_backend = ROUTER_BACKEND_TCP;
static char **router_hosts = NULL;
static uint32_t router_hosts_num = 0;
static char **dsm_hosts = NULL;
static uint32_t dsm_hosts_num = 0;

static QEMUFile **req_files = NULL;
static QEMUFile **rsp_files = NULL;
static QEMUFile **listen_req_files = NULL;
static QEMUFile **listen_rsp_files = NULL;

QemuMutex ipi_mutex;
QemuMutex io_forwarding_mutex;
static bool io_router_ready;

static uint8_t *riscv_ext_irq_levels;
static uint64_t *riscv_ipi_send_counts;
static uint64_t riscv_ext_irq_send_count;
static uint64_t riscv_ext_irq_recv_count;

#define RISCV_HSM_READY_TIMEOUT_US (5 * G_USEC_PER_SEC)
#define RISCV_HSM_READY_POLL_US    1000
#define RISCV_CLOCK_SYNC_INTERVAL_US (10 * G_USEC_PER_SEC)
#define RISCV_CLOCK_SYNC_POLL_US     (100 * 1000)
#define RISCV_CLOCK_SYNC_SAMPLES     5

static QemuThread riscv_clock_sync_thread;
static bool riscv_clock_sync_thread_started;

static void *riscv_periodic_clock_sync_loop(void *opaque);

static int parse_iplist(const char *iplist, char ***hosts, uint32_t *hosts_num)
{
    GPtrArray *parsed;
    g_auto(GStrv) tokens = NULL;

    if (!iplist || !*iplist || !hosts || !hosts_num) {
        return -EINVAL;
    }

    parsed = g_ptr_array_new_with_free_func(g_free);
    tokens = g_strsplit_set(iplist, " \t\r\n", -1);
    for (int i = 0; tokens[i]; i++) {
        const char *token = tokens[i];

        if (!*token) {
            continue;
        }
        for (int j = 0; token[j]; j++) {
            if (!g_ascii_isdigit(token[j]) && token[j] != '.') {
                g_ptr_array_free(parsed, true);
                return -EINVAL;
            }
        }
        g_ptr_array_add(parsed, g_strdup(token));
    }
    if (!parsed->len) {
        g_ptr_array_free(parsed, true);
        return -EINVAL;
    }

    *hosts_num = parsed->len;
    *hosts = (char **)g_ptr_array_free(parsed, false);
    return 0;
}

int parse_cluster_iplist(const char *cluster_iplist)
{
    return parse_iplist(cluster_iplist, &router_hosts, &router_hosts_num);
}

int parse_dsm_cluster_iplist(const char *cluster_iplist)
{
    if (!cluster_iplist) {
        return 0;
    }
    return parse_iplist(cluster_iplist, &dsm_hosts, &dsm_hosts_num);
}

int parse_io_router_backend(const char *backend)
{
    if (!backend || !strcmp(backend, "tcp")) {
        router_backend = ROUTER_BACKEND_TCP;
        return 0;
    }
    if (!strcmp(backend, "rdma")) {
#ifdef CONFIG_RDMA
        router_backend = ROUTER_BACKEND_RDMA;
        return 0;
#else
        return -ENOTSUP;
#endif
    }
    return -EINVAL;
}

char **get_cluster_iplist(uint32_t *len)
{
    *len = router_hosts_num;
    return router_hosts;
}

char **get_dsm_cluster_iplist(uint32_t *len)
{
    if (dsm_hosts) {
        *len = dsm_hosts_num;
        return dsm_hosts;
    }

    *len = router_hosts_num;
    return router_hosts;
}



enum forward_type {
    PIO = 1,
    MMIO,
    LAPIC,
    SPECIAL_INT,
    SIPI,
    X2APIC,
    APIC_BASE,
    INIT_LEVEL_DEASSERT,
    FIXED_INT,
    IOAPIC_INI,
    IOAPIC,
    KVMCLOCK,
    INI_ROUTER,
    /* IO_ROUTER_EXIT */
    SHUTDOWN,
    RESET,
    EXIT,
    RISCV_IPI,
    RISCV_HSM_START,
    RISCV_EXT_IRQ,
    RISCV_CLOCK_SYNC,
};

enum rdma_role {
    RDMA_LISTEN,
    RDMA_LISTEN_REVERSE,
    RDMA_CONNECT,
    RDMA_CONNECT_REVERSE,
};

static void kvm_handle_remote_io(uint16_t port, MemTxAttrs attrs, void *data, int direction,
                          int size, uint32_t count)
{
    int i;
    uint8_t *ptr = data;

    for (i = 0; i < count; i++) {
        address_space_rw(&address_space_io, port, attrs,
                         ptr, size,
                         direction == KVM_EXIT_IO_OUT);
        ptr += size;
    }
}

static void *io_router_loop(void *arg)
{
    printf("enter router_loop\n");
    fflush(stdout);
    uint16_t type;
    int cpu_index;
    int ret;
    Error *err = NULL;

    /* PIO */
    uint16_t port;
    MemTxAttrs attrs;
    int direction;
    int size;
    uint32_t count;

    /* MMIO */
    hwaddr addr;
    bool is_write;
    int len;

    /* Interrupts */
    uint32_t val; /* LAPIC */
    uint32_t val2;
    uint32_t dest_id;
    int mask; /* SPECIAL_INT */
    int vector_num; /* SIPI & FIXED_INT */
    int trigger_mode; /* FIXED_INT */
    int isrv; /* IOAPIC */

    struct kvm_dsm_riscv_ipi riscv_ipi;
    struct kvm_dsm_riscv_hsm riscv_hsm;
#if 0
    uint64_t kvmclock;
    __u64 x2data;

    int host;
    uint32_t base_index;
    __u64 base_data;
#endif

    void *data;
    struct io_router_loop_arg *argp = (struct io_router_loop_arg *)arg;
    QEMUFile *req_file = argp->req_file;
    QEMUFile *rsp_file = argp->rsp_file;

    while(1) {
        type = qemu_get_be16(req_file);
        if(!type) {
            printf("router loop exit: type=0 err=%d\n",
                   qemu_file_get_error(req_file));
            fflush(stdout);
            break;
        }

        cpu_index = qemu_get_sbe32(req_file);
        if (cpu_index != CPU_INDEX_ANY) {
            current_cpu = qemu_get_cpu(cpu_index);
        }
        switch(type)
        {
            case PIO:
                /* AP forward to BSP */

                /*
                 * indicate which cpu we are currently operating on, especially
                 * for apic_mem_readl / apic_mem_writel => cpu_get_current_apic
                 */
                port = qemu_get_be16(req_file);
                qemu_get_buffer(req_file, (uint8_t *)&attrs, sizeof(attrs));
                direction = qemu_get_sbe32(req_file);
                size = qemu_get_sbe32(req_file);
                count = qemu_get_be32(req_file);
                data = malloc(count * size);
                qemu_get_buffer(req_file, data, count * size);

                kvm_handle_remote_io(port, attrs, data, direction, size, count);

                if (direction == KVM_EXIT_IO_IN) {
                    qemu_put_buffer(rsp_file, data, count * size);
                    qemu_fflush(rsp_file);
                }
                free(data);
                break;

            case MMIO:
                /* AP forward to BSP */
                addr = qemu_get_be64(req_file);
                qemu_get_buffer(req_file, (uint8_t *)&attrs, sizeof(attrs));
                len = qemu_get_sbe32(req_file);
                is_write = qemu_get_sbe32(req_file) ? true : false;
                data = malloc(len);
                qemu_get_buffer(req_file, data, len);

                address_space_rw(&address_space_memory, addr, attrs, data, len, is_write);

               if (!is_write) {
                    qemu_put_buffer(rsp_file, data, len);
                    qemu_fflush(rsp_file);
                }

                free(data);
                break;

            case LAPIC:
#if 0
                /* Any CPU broadcast to others */
                addr = qemu_get_be64(req_file);
                val = qemu_get_be32(req_file);
                apic_lapic_write(current_cpu, addr, val);
#endif
                break;
            case SPECIAL_INT:
                /* Any CPU send to target CPUs of a multicast/broadcast of SMI/NMI/INIT */
                mask = qemu_get_sbe32(req_file);
                cpu_interrupt(current_cpu, mask);
                break;
            case X2APIC:
#if 0
                x2data = qemu_get_be64(req_file);
                ret = kvm_x2apic_handle(cpu_index, x2data);
                if (ret < 0) {
                    printf("KVM DSM x2apic fail");
                    fflush(stdout);
                }
#endif
                break;
            case SIPI:
#if 0
                /* Any CPU send to target CPUs of a multicast/broadcast of SIPI */
                val = qemu_get_sbe32(req_file);
                val2 = qemu_get_sbe32(req_file);
                dest_id = qemu_get_be32(req_file);
                ret = kvm_dipi_forwarding(cpu_index, val, val2, dest_id);
                if (ret < 0) {
                    printf("KVM DSM IPI fail");
                    fflush(stdout);
                }
                // apic_startup(current_cpu, vector_num);
#endif
                break;
            case RISCV_IPI:
                riscv_ipi.vcpu_id = cpu_index;
                riscv_ipi.pad = 0;
                riscv_ipi.hart_mask = qemu_get_be64(req_file);
                riscv_ipi.hart_base = qemu_get_be64(req_file);
                ret = kvm_riscv_dsm_ipi_handle(&riscv_ipi);
                if (ret < 0) {
                    printf("KVM DSM RISC-V IPI fail");
                    fflush(stdout);
                }
                break;
            case RISCV_HSM_START:
            {
                CPUState *target_cpu;
                uint64_t master_guest_cycles;
                uint64_t source_frequency;
                uint64_t rtt_ns;
                uint64_t rtt_ticks;
                uint32_t target_host_cycles_low;
                uint64_t ipi_count_before = 0;
                bool target_ready = false;
                int clock_ret;

                riscv_hsm.vcpu_id = cpu_index;
                riscv_hsm.target_vcpu_id = qemu_get_be32(req_file);
                riscv_hsm.source_dsm_id = qemu_get_be32(req_file);
                riscv_hsm.pad = 0;
                riscv_hsm.start_addr = qemu_get_be64(req_file);
                riscv_hsm.opaque = qemu_get_be64(req_file);
                riscv_hsm.guest_cycles = qemu_get_be64(req_file);
                printf("RISC-V HSM start source=%u target=%u source_node=%u "
                       "start=0x%" PRIx64 " opaque=0x%" PRIx64
                       " guest_cycles=%" PRIu64 "\n",
                       riscv_hsm.vcpu_id, riscv_hsm.target_vcpu_id,
                       riscv_hsm.source_dsm_id,
                       (uint64_t)riscv_hsm.start_addr,
                       (uint64_t)riscv_hsm.opaque,
                       (uint64_t)riscv_hsm.guest_cycles);
                fflush(stdout);
                target_cpu = qemu_get_cpu(riscv_hsm.target_vcpu_id);

                /*
                 * The HSM request carries a timer snapshot taken before the
                 * request crossed the inter-QEMU router.  Re-read the master
                 * Guest timer and compensate for half of the query RTT before
                 * rebasing the target timer.  This mirrors the clock handoff
                 * used by the x86 and Arm GiantVM ports.
                 */
                clock_ret = riscv_clock_sync_fetching(
                    riscv_hsm.vcpu_id, &master_guest_cycles,
                    &source_frequency, &rtt_ns,
                    &target_host_cycles_low);
                if (!clock_ret && source_frequency <= UINT32_MAX) {
                    rtt_ticks = muldiv64(rtt_ns,
                                         (uint32_t)source_frequency,
                                         2 * NANOSECONDS_PER_SECOND);
                    printf("RISC-V clock sync source_cpu=%u target_cpu=%u "
                           "master_cycles=%" PRIu64
                           " frequency=%" PRIu64 " rtt_ns=%" PRIu64
                           " rtt_ticks=%" PRIu64 " adjusted=%" PRIu64
                           "\n",
                           riscv_hsm.vcpu_id, riscv_hsm.target_vcpu_id,
                           master_guest_cycles, source_frequency, rtt_ns,
                           rtt_ticks,
                           master_guest_cycles + rtt_ticks);
                    riscv_hsm.guest_cycles = master_guest_cycles + rtt_ticks;
                    /*
                     * The kernel synchronizes the remote HSM page before it
                     * applies guest_cycles.  Preserve the target host counter
                     * sampled with this estimate so the kernel can add that
                     * local processing delay without changing the ABI size.
                     */
                    riscv_hsm.pad = target_host_cycles_low;
                } else {
                    if (!clock_ret && source_frequency > UINT32_MAX) {
                        clock_ret = -EOVERFLOW;
                    }
                    printf("RISC-V clock sync unavailable ret=%d; "
                           "using HSM snapshot=%" PRIu64 "\n",
                           clock_ret, (uint64_t)riscv_hsm.guest_cycles);
                }
                fflush(stdout);

                if (target_cpu && riscv_ipi_send_counts) {
                    ipi_count_before = __atomic_load_n(
                        &riscv_ipi_send_counts[riscv_hsm.target_vcpu_id],
                        __ATOMIC_ACQUIRE);
                }
                ret = kvm_riscv_dsm_hsm_start_handle(&riscv_hsm);
                printf("RISC-V HSM start ioctl ret=%d\n", ret);
                fflush(stdout);
                if (ret < 0) {
                    printf("KVM DSM RISC-V HSM start fail");
                    fflush(stdout);
                } else {
                    printf("RISC-V HSM start target_cpu=%p\n", target_cpu);
                    fflush(stdout);
                    if (target_cpu) {
                        int64_t deadline;

                        cpu_resume(target_cpu);
                        qemu_cpu_kick(target_cpu);

                        /*
                         * Linux publishes cpu_online() and completes the CPU-up
                         * handshake before sending the wakeup IPI to the boot
                         * CPU. Keep the source HSM call blocked until that IPI
                         * has crossed the router. This supplies the ordering a
                         * coherent interconnect normally gives between the
                         * secondary's memory stores and its completion IPI.
                         */
                        deadline = g_get_monotonic_time() +
                                   RISCV_HSM_READY_TIMEOUT_US;
                        while (g_get_monotonic_time() < deadline) {
                            uint64_t ipi_count = __atomic_load_n(
                                &riscv_ipi_send_counts[
                                    riscv_hsm.target_vcpu_id],
                                __ATOMIC_ACQUIRE);

                            if (ipi_count != ipi_count_before) {
                                target_ready = true;
                                break;
                            }
                            g_usleep(RISCV_HSM_READY_POLL_US);
                        }
                    }
                }
                printf("RISC-V HSM start ready target=%u ready=%u\n",
                       riscv_hsm.target_vcpu_id, target_ready);
                fflush(stdout);
                qemu_put_sbe32(rsp_file, ret);
                qemu_put_be32(rsp_file, target_ready);
                qemu_fflush(rsp_file);
                break;
            }
            case RISCV_CLOCK_SYNC:
            {
                CPUState *clock_cpu = qemu_get_cpu(cpu_index);
                struct kvm_dsm_riscv_clock clock = {};

                if (!clock_cpu || !clock_cpu->local) {
                    ret = -EINVAL;
                } else {
                    ret = kvm_riscv_dsm_clock_get(&clock);
                }
                qemu_put_sbe32(rsp_file, ret);
                qemu_put_be64(rsp_file, clock.guest_cycles);
                qemu_put_be64(rsp_file, clock.frequency);
                qemu_fflush(rsp_file);
                break;
            }
            case RISCV_EXT_IRQ: {
                uint32_t level = qemu_get_be32(req_file);
                uint64_t recv_count;

                ret = kvm_riscv_dsm_ext_irq_handle(cpu_index, level);
                recv_count = __sync_add_and_fetch(&riscv_ext_irq_recv_count,
                                                  1);
                if (recv_count <= 16 || !(recv_count & (recv_count - 1))) {
                    printf("RISC-V external IRQ receive target=%d level=%u "
                           "count=%" PRIu64 " ret=%d\n",
                           cpu_index, level, recv_count, ret);
                    fflush(stdout);
                }
                if (ret < 0) {
                    error_report("failed to inject forwarded RISC-V external "
                                 "interrupt target-vcpu=%d level=%u: %s",
                                 cpu_index, level, strerror(-ret));
                }
                break;
            }
            case APIC_BASE:
#if 0
                host = qemu_get_sbe32(req_file);
                base_index = qemu_get_be32(req_file);
                base_data = qemu_get_be64(req_file);
                ret = kvm_apic_base_handle(cpu_index, host, base_index, base_data);
                if (ret < 0) {
                    printf("KVM DSM APIC_BASE fail");
                    fflush(stdout);
                }
#endif
                break;
            case INIT_LEVEL_DEASSERT:
#if 0
                /* Any CPU send to target CPUs of a multicast/broadcast of INIT Level De-assert */
                apic_init_level_deassert(current_cpu);
#endif
                break;
            case FIXED_INT:
#if 0
                /* Any CPU send to target CPU(s) a lowest-priority/multicast/broadcast interrupt */
                vector_num = qemu_get_sbe32(req_file);
                trigger_mode = qemu_get_sbe32(req_file);
                apic_set_irq_detour(current_cpu, vector_num, trigger_mode);
#endif
                break;
            case IOAPIC_INI:
#if 0
                val = qemu_get_sbe32(req_file);
                val2 = qemu_get_sbe32(req_file);
                kvm_ioapic_irq_handle(val, val2);
#endif
                break;
            case IOAPIC:
#if 0
                /* AP forward to BSP */
                isrv = qemu_get_sbe32(req_file);
                ioapic_eoi_broadcast(isrv);
#endif
                break;

            case INI_ROUTER:
                /* BSP forward to AP */
                uint32_t nr = qemu_get_be32(req_file);
                uint32_t flags = qemu_get_be32(req_file);

                struct kvm_irq_routing *routing = malloc(sizeof(*routing) + nr * sizeof(struct kvm_irq_routing_entry));
                routing->nr = nr;
                routing->flags = flags;

                for (int i = 0; i < nr; i++) {
                    struct kvm_irq_routing_entry *entry = &(routing->entries[i]);
                    entry->gsi = qemu_get_be32(req_file);
                    entry->type = qemu_get_be32(req_file);
                    entry->flags = qemu_get_be32(req_file);
                    entry->pad = qemu_get_be32(req_file);

                    switch (entry->type) {
                    case KVM_IRQ_ROUTING_IRQCHIP: {
                        entry->u.irqchip.irqchip = qemu_get_be32(req_file);
                        entry->u.irqchip.pin = qemu_get_be32(req_file);
                        break;
                        }
                    case KVM_IRQ_ROUTING_MSI: {
                        entry->u.msi.address_lo = qemu_get_be32(req_file);
                        entry->u.msi.address_hi = qemu_get_be32(req_file);
                        entry->u.msi.data = qemu_get_be32(req_file);
                        entry->u.msi.pad = qemu_get_be32(req_file);
                        break;
                        }
                    default:
                        printf("unknown router type[%u]\n", entry->type);
                        exit(1);
                    }
                }
                kvm_ioapic_router_handle(routing);
                qemu_put_be32(rsp_file, 99);
                qemu_fflush(rsp_file);
                free(routing);
                break;

            case KVMCLOCK:
#if 0
                kvmclock = kvmclock_getclock();
                qemu_put_be64(rsp_file, kvmclock);
                qemu_fflush(rsp_file);
#endif
                break;

            case SHUTDOWN:
                qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
                break;
            case RESET:
                qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
                break;
            case EXIT:
                exit(0);
                break;

            default:
                printf("unknown type[%u]\n", type);
                exit(1);
        }

        if (type == SHUTDOWN || type == RESET) {
            break;
        }
    }
    if (argp->channel) {
        qio_channel_close(argp->channel, &err);
    }
    return NULL;
}

#ifdef CONFIG_RDMA
/* TODO: Do real router address resolve */
static int get_rdma_router_address(int target, int role, struct router_address *addr)
{
    int host;
    int port;
    int qemu_index;
    MachineState *ms = MACHINE(qdev_get_machine());

    if (addr == NULL) {
        return -EINVAL;
    }

    if (target < 0 || target > ROUTER_MAX_INDEX) {
        return -EINVAL;
    }

    qemu_index = ms->local_cpu_start_index / ms->local_cpus;

    switch (role) {
        case RDMA_LISTEN:
            host = qemu_index;
            port = ms->qemu_nums * qemu_index * 2 + target * 2;
            break;
        case RDMA_CONNECT_REVERSE:
            host = qemu_index;
            port = ms->qemu_nums * qemu_index * 2 + target * 2 + 1;
            break;
        case RDMA_CONNECT:
            host = target;
            port = ms->qemu_nums * target * 2 + qemu_index * 2;
            break;
        case RDMA_LISTEN_REVERSE:
            host = target;
            port = ms->qemu_nums * target * 2 + qemu_index * 2 + 1;
            break;
        default:
            printf("get_rdma_router_address failed. role %d is illegal\n", role);
            return -EINVAL;
    }

    sprintf(addr->host, "%s", router_hosts[host]);
    sprintf(addr->port, "%d", ROUTER_DEFAULT_PORT + port);
    addr->target = target;
    return 0;
}

static void qemu_io_router_thread_run_rdma(void)
{
    int ret;
    struct router_address addr;
    int i = 0;
    int done = 0;

    MachineState *ms = MACHINE(qdev_get_machine());

    // we build 2x connection since the connection is simplex
    for (i = 0; i < ms->qemu_nums; i++) {
        if (i == ms->local_cpu_start_index / ms->local_cpus) {
            continue;
        }
        ret = get_rdma_router_address(i, RDMA_LISTEN, &addr);
        if (ret) {
            printf("get_router_address failed, ret: %d\n", ret);
            return;
        }
        printf("QEMU %d wait for RDMA connection on %s:%s\n", i, addr.host, addr.port);

        listen_rsp_files[i] = qemu_rdma_build_incoming_file(&addr);
        ret = get_rdma_router_address(i, RDMA_CONNECT_REVERSE, &addr);
        if (ret) {
            printf("get_router_address failed, ret: %d\n", ret);
            return;
        }
        rsp_files[i] = qemu_rdma_build_incoming_file(&addr);
        printf("QEMU %d wait for RDMA connection on %s:%s\n", i, addr.host, addr.port);
    }

    while (done < ms->qemu_nums - 1) {
        for (i = 0; i < ms->qemu_nums; i++) {
            if (listen_req_files[i]) {
                struct io_router_loop_arg *arg = (struct io_router_loop_arg *)g_malloc0(sizeof(struct io_router_loop_arg));
                memset(arg, 0, sizeof(struct io_router_loop_arg));
                arg->req_file = listen_rsp_files[i];
                arg->rsp_file = listen_req_files[i];

                QemuThread *thread = g_malloc0(sizeof(QemuThread));
                qemu_thread_create(thread, "io-router-connection", io_router_loop,
                           arg, QEMU_THREAD_JOINABLE);
                listen_req_files[i] = NULL;
                done++;
            }
        }
    }
}

static void connect_io_router_rdma(void)
{
    struct router_address addr;
    int ret;
    int i = 0;
    int done = 0;
    MachineState *ms = MACHINE(qdev_get_machine());
    int local_index = ms->local_cpu_start_index / ms->local_cpus;

    // we build 2x connection since the connection is simplex
    for (i = 0; i < ms->qemu_nums; i ++) {
        if (i == local_index) {
            continue;
        }
        ret = get_rdma_router_address(i, RDMA_CONNECT, &addr);
        if (ret) {
            printf("get_router_address failed, ret: %d\n", ret);
            return;
        }
        req_files[i] = qemu_rdma_build_outcoming_file(&addr);
        printf("QEMU %d connect to %d %s:%s success\n", local_index, i, addr.host, addr.port);
        printf("req_files[%d] connect to %s:%s success\n", i, addr.host, addr.port);

        ret = get_rdma_router_address(i, RDMA_LISTEN_REVERSE, &addr);
        if (ret) {
            printf("get_router_address failed, ret: %d\n", ret);
            return;
        }
        listen_req_files[i] = qemu_rdma_build_outcoming_file(&addr);
        printf("QEMU %d connect to QEMU %d %s:%s success\n", local_index, i, addr.host, addr.port);
    }

    bool *done_list = (bool *)g_malloc0(ms->qemu_nums * sizeof(bool));

    while (done < ms->qemu_nums - 1) {
        for (i = 0; i < ms->qemu_nums; i++) {
            if (rsp_files[i] && !done_list[i]) {
                done_list[i] = true;
                done++;
                printf("connect io router %d done\n", i);
            }
        }
    }
    free(done_list);
}

#endif /* CONFIG_RDMA */

static int get_router_address(int target, struct router_address *addr)
{
    if (addr == NULL) {
        return -EINVAL;
    }

    if (target < 0 || target > ROUTER_MAX_INDEX) {
        return -EINVAL;
    }
    memcpy(addr->host, router_hosts[target], strlen(router_hosts[target]));
    sprintf(addr->port, "%d", ROUTER_DEFAULT_PORT + target);
    addr->target = target;
    return 0;
}

static gboolean io_router_accept_connection(QIOChannel *ioc,
                                                 GIOCondition condition,
                                                 gpointer user_data)
{
    QIOChannelSocket *sioc;
    QIOChannel *channel;
    Error *err = NULL;

    sioc = qio_channel_socket_accept(QIO_CHANNEL_SOCKET(ioc),
                                     &err);
    if (!sioc) {
        error_report("could not accept io router connection (%s)",
                     error_get_pretty(err));
        exit(1);
    }


    channel = QIO_CHANNEL(sioc);
    qio_channel_set_name(channel, "io-router-connection-channel");

    QemuThread *thread = g_malloc0(sizeof(QemuThread));
    struct io_router_loop_arg *arg = (struct io_router_loop_arg *)g_malloc0(sizeof(struct io_router_loop_arg));
    memset(arg, 0, sizeof(struct io_router_loop_arg));
    arg->req_file = qemu_file_new_input(channel);
    arg->rsp_file = qemu_file_get_return_path(arg->req_file);
    arg->channel = channel;

    qemu_thread_create(thread, "io-router-connection", io_router_loop,
               arg, QEMU_THREAD_JOINABLE);

    return true;
}

static void connect_io_router_single(int index)
{
    QIOChannel *channel;
    SocketAddress *connect_addr;
    Error *err = NULL;

    connect_addr = g_new0(SocketAddress, 1);

    int ret;
    struct router_address addr;
    memset(&addr, 0, sizeof(addr));

    ret = get_router_address(index, &addr);
    if (ret) {
        printf("get_router_address failed, ret: %d\n", ret);
        return;
    }
    connect_addr->type = SOCKET_ADDRESS_TYPE_INET;
    connect_addr->u.inet = (InetSocketAddress) {
        .host = g_strdup(addr.host),
        .port = g_strdup(addr.port), /* NULL == Auto-select */
        .has_ipv4 = true,
        .ipv4 =true,
    };
    printf("connecting %s:%s\n", addr.host, addr.port);

    channel = QIO_CHANNEL(qio_channel_socket_new());
    qio_channel_set_name(QIO_CHANNEL(channel), "io-send");

    while (true) {
        if (qio_channel_socket_connect_sync(QIO_CHANNEL_SOCKET(channel),
                                            connect_addr,
                                            &err) == 0) {
            break;
        }
        err = NULL;
        usleep(100000);
    }

    qio_channel_set_delay(channel, false);
    req_files[index] = qemu_file_new_output(channel);
    rsp_files[index] = qemu_file_get_return_path(req_files[index]);
    printf("connecting io router done\n");
}

static void *qemu_io_router_thread_run(void *arg)
{
    IORouter *router = arg;
    router->thread_id = qemu_get_thread_id();

#ifdef CONFIG_RDMA
    if (router_backend == ROUTER_BACKEND_RDMA) {
        qemu_io_router_thread_run_rdma();
        return NULL;
    }
#endif

    int ret;
    SocketAddress *listen_addr;
    QIOChannelSocket *lioc;
    Error *local_err = NULL;
    listen_addr = g_new0(SocketAddress, 1);
    MachineState *ms = MACHINE(qdev_get_machine());
    int index = ms->local_cpu_start_index / ms->local_cpus;

    struct router_address addr;
    memset(&addr, 0, sizeof(addr));

    ret = get_router_address(index, &addr);
    if (ret) {
        printf("get_router_address failed, ret: %d\n", ret);
        return NULL;
    }
    listen_addr->type = SOCKET_ADDRESS_TYPE_INET;
    listen_addr->u.inet = (InetSocketAddress) {
        .host = g_strdup(addr.host),
        .port = g_strdup(addr.port), /* NULL == Auto-select */
        .has_ipv4 = true,
        .ipv4 =true,
    };
    printf("QEMU %d listen on TCP socket %s:%s\n", index, addr.host, addr.port);

    lioc = qio_channel_socket_new();
    qio_channel_set_name(QIO_CHANNEL(lioc), "io-router-listener-channel");

    if (qio_channel_socket_listen_sync(lioc, listen_addr, 1, &local_err) < 0) {
        printf("io-router listen error, exit...");
        object_unref(OBJECT(lioc));
        qapi_free_SocketAddress(listen_addr);
        exit(1);
    }

    qio_channel_add_watch(QIO_CHANNEL(lioc),
                          G_IO_IN,
                          io_router_accept_connection,
                          lioc,
                          (GDestroyNotify)object_unref);

    qapi_free_SocketAddress(listen_addr);
    return NULL;
}

static void connect_io_router(void)
{
    printf("connect_io_router...\n");

#ifdef CONFIG_RDMA
    if (router_backend == ROUTER_BACKEND_RDMA) {
        connect_io_router_rdma();
        printf("connect RDMA io router done\n");
        return;
    }
#endif

    MachineState *ms = MACHINE(qdev_get_machine());
    int index = ms->local_cpu_start_index / ms->local_cpus;

    int i;
    for (i = 0; i < ms->qemu_nums; i++) {
        if (i != index) {
            connect_io_router_single(i);
        }
    }
    printf("connect_io_router done\n");

}

void disconnect_io_router(void)
{
    MachineState *ms = MACHINE(qdev_get_machine());

    qatomic_set(&io_router_ready, false);
    if (riscv_clock_sync_thread_started) {
        qemu_thread_join(&riscv_clock_sync_thread);
        riscv_clock_sync_thread_started = false;
    }
    if (ms->local_cpus == ms->smp.cpus) {
        return;
    }

    QEMUFile *io_connect_file;
    QEMUFile *io_connect_return_file;

    int i;
    for (i = 0; i < ms->qemu_nums; i++) {
        io_connect_file = req_files[i];
        io_connect_return_file = rsp_files[i];

        if (io_connect_file && io_connect_return_file) {
            qemu_file_shutdown(io_connect_file);
            qemu_file_shutdown(io_connect_return_file);
        }
        g_free(router_hosts[i]);
    }
    for (i = 0; i < dsm_hosts_num; i++) {
        g_free(dsm_hosts[i]);
    }
    g_free(req_files);
    g_free(rsp_files);
    g_free(listen_req_files);
    g_free(listen_rsp_files);
    g_free(router_hosts);
    g_free(dsm_hosts);
    router_hosts = NULL;
    router_hosts_num = 0;
    dsm_hosts = NULL;
    dsm_hosts_num = 0;
    g_free(riscv_ext_irq_levels);
    riscv_ext_irq_levels = NULL;
    g_free(riscv_ipi_send_counts);
    riscv_ipi_send_counts = NULL;
}

void start_io_router(void)
{
    IORouter router;
    router.thread_id = -1;
    int size;

    MachineState *ms = MACHINE(qdev_get_machine());
    qemu_mutex_init(&io_forwarding_mutex);
    qemu_mutex_init(&ipi_mutex);
    qatomic_set(&io_router_ready, false);
    if (ms->local_cpus == ms->smp.cpus) {
        return;
    }

    if (router_hosts_num != ms->qemu_nums) {
        error_report("invalid number of cluster iplist");
        exit(1);
    }
    if (dsm_hosts && dsm_hosts_num != ms->qemu_nums) {
        error_report("invalid number of dsm-iplist entries");
        exit(1);
    }

    info_report("QEMU IO router backend: %s",
                router_backend == ROUTER_BACKEND_RDMA ? "RDMA" : "TCP");

    size = ms->qemu_nums * sizeof(QEMUFile *);
    req_files = (QEMUFile **)g_malloc0(size);
    rsp_files = (QEMUFile **)g_malloc0(size);
    listen_req_files = (QEMUFile **)g_malloc0(size);
    listen_rsp_files = (QEMUFile **)g_malloc0(size);
    riscv_ext_irq_levels = g_new0(uint8_t, ms->smp.cpus);
    riscv_ipi_send_counts = g_new0(uint64_t, ms->smp.cpus);


    qemu_thread_create(&(router.thread), "io-router-listener", qemu_io_router_thread_run,
                   &router, QEMU_THREAD_JOINABLE);

    connect_io_router();
    qatomic_set(&io_router_ready, true);
    if (ms->local_cpu_start_index) {
        qemu_thread_create(&riscv_clock_sync_thread,
                           "riscv-clock-sync",
                           riscv_periodic_clock_sync_loop, NULL,
                           QEMU_THREAD_JOINABLE);
        riscv_clock_sync_thread_started = true;
    }
}

/*
 * Currently we put all devices on QEMU 0, so we only need to forward PIOs on
 * APs to BSP. (except for PIOs to PCI configuration space)
 * TODO: support the conceptial "Virtual PCI-e Bus". @jinzhang
 */
void pio_forwarding(uint16_t port, MemTxAttrs attrs, void *data, int direction,
                          int size, uint32_t count, bool broadcast)
{
    qemu_mutex_lock(&io_forwarding_mutex);

    QEMUFile *io_connect_file;
    QEMUFile *io_connect_return_file;

    MachineState *ms = MACHINE(qdev_get_machine());

    if (broadcast) {
        int i;
        for (i = 0; i < ms->qemu_nums; i++) {
            io_connect_file = req_files[i];
            io_connect_return_file = rsp_files[i];

            if (io_connect_file && io_connect_return_file) {
                qemu_put_be16(io_connect_file, PIO);
                /*
                 * indicate which cpu we are currently operating on, especially
                 * for apic_mem_readl / apic_mem_writel => cpu_get_current_apic
                 */
                qemu_put_sbe32(io_connect_file, CPU_INDEX_ANY);
                qemu_put_be16(io_connect_file, port);
                qemu_put_buffer(io_connect_file, (uint8_t *)&attrs, sizeof(attrs));
                qemu_put_sbe32(io_connect_file, direction);
                qemu_put_sbe32(io_connect_file, size);
                qemu_put_be32(io_connect_file, count);
                qemu_put_buffer(io_connect_file, data, count * size);

                qemu_fflush(io_connect_file);

                if (direction == KVM_EXIT_IO_IN) {
                    qemu_get_buffer(io_connect_return_file, data, count * size);
                }

            }
        }
    } else {
        /* @unicast: AP -> BSP (i.e. QEMU[0]) */
        io_connect_file = req_files[0];
        io_connect_return_file = rsp_files[0];

        qemu_put_be16(io_connect_file, PIO);
        /*
         * indicate which cpu we are currently operating on, especially for
         * apic_mem_readl / apic_mem_writel => cpu_get_current_apic
         */
        qemu_put_sbe32(io_connect_file, current_cpu->cpu_index);
        qemu_put_be16(io_connect_file, port);
        qemu_put_buffer(io_connect_file, (uint8_t *)&attrs, sizeof(attrs));
        qemu_put_sbe32(io_connect_file, direction);
        qemu_put_sbe32(io_connect_file, size);
        qemu_put_be32(io_connect_file, count);
        qemu_put_buffer(io_connect_file, data, count * size);

        qemu_fflush(io_connect_file);

        if (direction == KVM_EXIT_IO_IN) {
            qemu_get_buffer(io_connect_return_file, data, count * size);
        }
    }

    qemu_mutex_unlock(&io_forwarding_mutex);
}

/*
 * @unicast: AP -> BSP (i.e. QEMU[0])
 *
 * Currently we put all devices on QEMU 0, so we only need to forward MMIOs on APs to BSP.
 * TODO: support the conceptial "Virtual PCI-e Bus". @jinzhang
 */
void mmio_forwarding(hwaddr addr, MemTxAttrs attrs, uint8_t *data, int len, bool is_write)
{
    qemu_mutex_lock(&io_forwarding_mutex);

    QEMUFile *io_connect_file = req_files[0];
    QEMUFile *io_connect_return_file = rsp_files[0];

    qemu_put_be16(io_connect_file, MMIO);
    /*
     * indicate which cpu we are currently operating on, especially for
     * apic_mem_readl / apic_mem_writel => cpu_get_current_apic
     */
    qemu_put_sbe32(io_connect_file, current_cpu->cpu_index);
    qemu_put_be64(io_connect_file, addr);
    qemu_put_buffer(io_connect_file, (uint8_t *)&attrs, sizeof(attrs));
    qemu_put_sbe32(io_connect_file, len);
    if (is_write) {
        qemu_put_sbe32(io_connect_file, 1);
    }
    else {
        qemu_put_sbe32(io_connect_file, 0);
    }
    qemu_put_buffer(io_connect_file, data, len);

    qemu_fflush(io_connect_file);


    if (!is_write) {
        qemu_get_buffer(io_connect_return_file, data, len);
    }

    qemu_mutex_unlock(&io_forwarding_mutex);
}

/* @broadcast */
void lapic_forwarding(int cpu_index, hwaddr addr, uint32_t val)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    QEMUFile *io_connect_file;

    MachineState *ms = MACHINE(qdev_get_machine());

    int i;
    for (i = 0; i < ms->qemu_nums; i++) {
        io_connect_file = req_files[i];
        if (io_connect_file) {
            qemu_put_be16(io_connect_file, LAPIC);
            /*
             * indicate which cpu we are currently operating on, especially for
             * apic_mem_readl / apic_mem_writel => cpu_get_current_apic
             */
            qemu_put_sbe32(io_connect_file, cpu_index);
            qemu_put_be64(io_connect_file, addr);
            qemu_put_be32(io_connect_file, val);
            qemu_fflush(io_connect_file);
        }
    }

    qemu_mutex_unlock(&io_forwarding_mutex);
}

/* @unicast: current CPU -> dest CPU (CPU No. cpu_index) */
void special_interrupt_forwarding(int cpu_index, int mask)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    MachineState *ms = MACHINE(qdev_get_machine());
    QEMUFile *io_connect_file = req_files[cpu_index / ms->local_cpus];

    qemu_put_be16(io_connect_file, SPECIAL_INT);
    /* Indicate which CPU we want to forward this interrupt to */
    qemu_put_sbe32(io_connect_file, cpu_index);
    qemu_put_sbe32(io_connect_file, mask);
    qemu_fflush(io_connect_file);

    qemu_mutex_unlock(&io_forwarding_mutex);
}

/* @unicast: current CPU -> dest CPU (CPU No. cpu_index) */
void startup_forwarding(int cpu_index, uint32_t val, uint32_t val2, uint32_t dest_id)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    MachineState *ms = MACHINE(qdev_get_machine());
    QEMUFile *io_connect_file;

      for (int i = 0; i < ms->qemu_nums; i++) {
        if (i == (cpu_index / ms->local_cpus)) {
            continue;
        }
        io_connect_file = req_files[i];
        if (io_connect_file) {
            qemu_put_be16(io_connect_file, SIPI);
            /* Indicate which CPU we want to forward this interrupt to */
            qemu_put_sbe32(io_connect_file, cpu_index);
            qemu_put_be32(io_connect_file, val);
            qemu_put_be32(io_connect_file, val2);
            qemu_put_be32(io_connect_file, dest_id);
            qemu_fflush(io_connect_file);
        }
    }

    qemu_mutex_unlock(&io_forwarding_mutex);
}

static bool riscv_ipi_targets_qemu(const struct kvm_dsm_riscv_ipi *ipi,
                                   MachineState *ms, int qemu_index)
{
    int first_vcpu_id = qemu_index * ms->local_cpus;
    int last_vcpu_id = first_vcpu_id + ms->local_cpus;

    if (last_vcpu_id > ms->smp.cpus) {
        last_vcpu_id = ms->smp.cpus;
    }

    if (ipi->hart_base == ~0ULL) {
        return true;
    }

    for (int cpu = first_vcpu_id; cpu < last_vcpu_id; cpu++) {
        uint64_t bit;

        if (cpu < ipi->hart_base) {
            continue;
        }

        bit = cpu - ipi->hart_base;
        if (bit >= 64) {
            continue;
        }

        if (ipi->hart_mask & (1ULL << bit)) {
            return true;
        }
    }

    return false;
}

void riscv_ipi_forwarding(const struct kvm_dsm_riscv_ipi *ipi)
{
    MachineState *ms = MACHINE(qdev_get_machine());
    bool forwarded = false;

    qemu_mutex_lock(&io_forwarding_mutex);

    for (int i = 0; i < ms->qemu_nums; i++) {
        QEMUFile *io_connect_file;

        if (i == (ipi->vcpu_id / ms->local_cpus)) {
            continue;
        }
        if (!riscv_ipi_targets_qemu(ipi, ms, i)) {
            continue;
        }

        io_connect_file = req_files[i];
        if (io_connect_file) {
            int err;

            qemu_put_be16(io_connect_file, RISCV_IPI);
            qemu_put_sbe32(io_connect_file, ipi->vcpu_id);
            qemu_put_be64(io_connect_file, ipi->hart_mask);
            qemu_put_be64(io_connect_file, ipi->hart_base);
            qemu_fflush(io_connect_file);
            err = qemu_file_get_error(io_connect_file);
            if (err) {
                printf("RISC-V IPI forward target_qemu=%d err=%d\n", i, err);
                fflush(stdout);
            } else {
                forwarded = true;
            }
        }
    }

    qemu_mutex_unlock(&io_forwarding_mutex);

    if (forwarded && riscv_ipi_send_counts &&
        ipi->vcpu_id < ms->smp.cpus) {
        __atomic_add_fetch(&riscv_ipi_send_counts[ipi->vcpu_id], 1,
                           __ATOMIC_RELEASE);
    }
}

void riscv_hsm_start_forwarding(const struct kvm_dsm_riscv_hsm *hsm)
{
    MachineState *ms = MACHINE(qdev_get_machine());
    int target_qemu = hsm->target_vcpu_id / ms->local_cpus;
    int local_qemu = ms->local_cpu_start_index / ms->local_cpus;
    QEMUFile *io_connect_file;
    QEMUFile *io_connect_return_file;

    printf("RISC-V HSM forward source=%u target=%u target_qemu=%d local_qemu=%d "
           "source_node=%u start=0x%" PRIx64 " opaque=0x%" PRIx64
           " guest_cycles=%" PRIu64 "\n",
           hsm->vcpu_id, hsm->target_vcpu_id, target_qemu, local_qemu,
           hsm->source_dsm_id,
           (uint64_t)hsm->start_addr, (uint64_t)hsm->opaque,
           (uint64_t)hsm->guest_cycles);
    fflush(stdout);

    if (target_qemu == local_qemu) {
        return;
    }

    qemu_mutex_lock(&io_forwarding_mutex);

    io_connect_file = req_files[target_qemu];
    io_connect_return_file = rsp_files[target_qemu];
    if (io_connect_file && io_connect_return_file) {
        int err;
        int ack_ret;
        uint32_t target_ready;

        printf("RISC-V HSM forward send target_qemu=%d\n", target_qemu);
        fflush(stdout);
        qemu_put_be16(io_connect_file, RISCV_HSM_START);
        qemu_put_sbe32(io_connect_file, hsm->vcpu_id);
        qemu_put_be32(io_connect_file, hsm->target_vcpu_id);
        qemu_put_be32(io_connect_file, hsm->source_dsm_id);
        qemu_put_be64(io_connect_file, hsm->start_addr);
        qemu_put_be64(io_connect_file, hsm->opaque);
        qemu_put_be64(io_connect_file, hsm->guest_cycles);
        qemu_fflush(io_connect_file);
        err = qemu_file_get_error(io_connect_file);
        printf("RISC-V HSM forward flushed target_qemu=%d err=%d\n",
               target_qemu, err);
        fflush(stdout);
        if (!err) {
            ack_ret = qemu_get_sbe32(io_connect_return_file);
            target_ready = qemu_get_be32(io_connect_return_file);
            err = qemu_file_get_error(io_connect_return_file);
            printf("RISC-V HSM forward ack target_qemu=%d ret=%d ready=%u "
                   "err=%d\n", target_qemu, ack_ret, target_ready, err);
            fflush(stdout);
        }
    } else {
        printf("RISC-V HSM forward missing channel target_qemu=%d\n",
               target_qemu);
        fflush(stdout);
    }

    qemu_mutex_unlock(&io_forwarding_mutex);
}

int riscv_clock_sync_fetching(uint32_t source_vcpu_id,
                              uint64_t *guest_cycles,
                              uint64_t *frequency, uint64_t *rtt_ns,
                              uint32_t *target_host_cycles_low)
{
    QEMUFile *io_connect_file;
    QEMUFile *io_connect_return_file;
    int64_t start_ns;
    int64_t end_ns;
    int ret;
    int err;

    if (!guest_cycles || !frequency || !rtt_ns ||
        !target_host_cycles_low) {
        return -EINVAL;
    }

    qemu_mutex_lock(&io_forwarding_mutex);
    io_connect_file = req_files[0];
    io_connect_return_file = rsp_files[0];
    if (!io_connect_file || !io_connect_return_file) {
        ret = -ENOTCONN;
        goto out_unlock;
    }

    start_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    qemu_put_be16(io_connect_file, RISCV_CLOCK_SYNC);
    qemu_put_sbe32(io_connect_file, source_vcpu_id);
    qemu_fflush(io_connect_file);
    err = qemu_file_get_error(io_connect_file);
    if (err) {
        ret = err;
        goto out_unlock;
    }

    ret = qemu_get_sbe32(io_connect_return_file);
    *guest_cycles = qemu_get_be64(io_connect_return_file);
    *frequency = qemu_get_be64(io_connect_return_file);
    *target_host_cycles_low = (uint32_t)cpu_get_host_ticks();
    end_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    err = qemu_file_get_error(io_connect_return_file);
    if (err) {
        ret = err;
        goto out_unlock;
    }

    *rtt_ns = end_ns - start_ns;

out_unlock:
    qemu_mutex_unlock(&io_forwarding_mutex);
    return ret;
}

static void *riscv_periodic_clock_sync_loop(void *opaque)
{
    uint64_t sequence = 0;

    (void)opaque;
    while (qatomic_read(&io_router_ready)) {
        struct kvm_dsm_riscv_clock clock = {};
        uint64_t best_guest_cycles = 0;
        uint64_t best_frequency = 0;
        uint64_t best_rtt_ns = UINT64_MAX;
        uint32_t best_target_host_cycles_low = 0;
        int ret = -EIO;

        for (int64_t waited = 0;
             waited < RISCV_CLOCK_SYNC_INTERVAL_US &&
             qatomic_read(&io_router_ready);
             waited += RISCV_CLOCK_SYNC_POLL_US) {
            g_usleep(RISCV_CLOCK_SYNC_POLL_US);
        }
        if (!qatomic_read(&io_router_ready)) {
            break;
        }

        /* Keep the lowest-RTT sample to minimize path-asymmetry error. */
        for (int i = 0; i < RISCV_CLOCK_SYNC_SAMPLES; i++) {
            uint64_t guest_cycles;
            uint64_t frequency;
            uint64_t rtt_ns;
            uint32_t target_host_cycles_low;
            int sample_ret;

            sample_ret = riscv_clock_sync_fetching(
                0, &guest_cycles, &frequency, &rtt_ns,
                &target_host_cycles_low);
            if (sample_ret) {
                ret = sample_ret;
                continue;
            }
            ret = 0;
            if (rtt_ns < best_rtt_ns) {
                best_guest_cycles = guest_cycles;
                best_frequency = frequency;
                best_rtt_ns = rtt_ns;
                best_target_host_cycles_low = target_host_cycles_low;
            }
        }

        if (best_rtt_ns == UINT64_MAX || best_frequency > UINT32_MAX) {
            printf("RISC-V periodic clock sync query failed ret=%d "
                   "frequency=%" PRIu64 "\n", ret, best_frequency);
            fflush(stdout);
            continue;
        }

        clock.guest_cycles = best_guest_cycles +
            muldiv64(best_rtt_ns, (uint32_t)best_frequency,
                     2 * NANOSECONDS_PER_SECOND);
        clock.frequency = best_frequency;
        clock.target_host_cycles_low = best_target_host_cycles_low;
        ret = kvm_riscv_dsm_clock_sync(&clock);
        sequence++;
        printf("RISC-V periodic clock sync sequence=%" PRIu64
               " ret=%d rtt_ns=%" PRIu64 " error_cycles=%" PRId64
               " applied_cycles=%" PRIu64 " applied=%u\n",
               sequence, ret, best_rtt_ns,
               (int64_t)clock.error_cycles,
               (uint64_t)clock.applied_cycles,
               !!(clock.flags & KVM_DSM_RISCV_CLOCK_APPLIED));
        fflush(stdout);
    }

    return NULL;
}

int riscv_ext_irq_forwarding(uint32_t target_vcpu_id, int level)
{
    MachineState *ms = MACHINE(qdev_get_machine());
    int local_qemu = ms->local_cpu_start_index / ms->local_cpus;
    int target_qemu = target_vcpu_id / ms->local_cpus;
    QEMUFile *io_connect_file;
    uint64_t count;
    int ret = 0;

    /* QEMU 0 owns the authoritative PLIC and all emulated devices. */
    if (local_qemu != 0 || !qatomic_read(&io_router_ready)) {
        return 0;
    }
    if (target_vcpu_id >= ms->smp.cpus || target_qemu >= ms->qemu_nums ||
        target_qemu == local_qemu || (level != 0 && level != 1)) {
        return -EINVAL;
    }

    qemu_mutex_lock(&io_forwarding_mutex);

    if (riscv_ext_irq_levels[target_vcpu_id] == level) {
        goto out;
    }

    io_connect_file = req_files[target_qemu];
    if (!io_connect_file) {
        ret = -ENOTCONN;
        goto out;
    }

    qemu_put_be16(io_connect_file, RISCV_EXT_IRQ);
    qemu_put_sbe32(io_connect_file, target_vcpu_id);
    qemu_put_be32(io_connect_file, level);
    qemu_fflush(io_connect_file);
    ret = qemu_file_get_error(io_connect_file);
    if (ret) {
        goto out;
    }

    riscv_ext_irq_levels[target_vcpu_id] = level;
    count = __sync_add_and_fetch(&riscv_ext_irq_send_count, 1);
    if (count <= 16 || !(count & (count - 1))) {
        printf("RISC-V external IRQ forward target=%u qemu=%d level=%d "
               "count=%" PRIu64 "\n",
               target_vcpu_id, target_qemu, level, count);
        fflush(stdout);
    }

out:
    qemu_mutex_unlock(&io_forwarding_mutex);
    return ret;
}

void x2apic_forwarding(int cpu_index, __u64 data)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    MachineState *ms = MACHINE(qdev_get_machine());
    QEMUFile *io_connect_file;

    for (int i = 0; i < ms->qemu_nums; i++) {
        if (i == (cpu_index / ms->local_cpus)) {
            continue;
        }
        io_connect_file = req_files[i];
        if (io_connect_file) {
        qemu_put_be16(io_connect_file, X2APIC);
        /* Indicate which CPU we want to forward this interrupt to */
        qemu_put_sbe32(io_connect_file, cpu_index);
        qemu_put_be64(io_connect_file, data);
        qemu_fflush(io_connect_file);
        }
    }

    qemu_mutex_unlock(&io_forwarding_mutex);
}

void apic_base_forwarding(int cpu_index, bool host, uint32_t index, __u64 data)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    MachineState *ms = MACHINE(qdev_get_machine());
    QEMUFile *io_connect_file;

    for (int i = 0; i < ms->qemu_nums; i++) {
        if (i == (cpu_index / ms->local_cpus)) {
            continue;
        }
        io_connect_file = req_files[i];
        if (io_connect_file) {
            qemu_put_be16(io_connect_file, APIC_BASE);
            /* Indicate which CPU we want to forward this interrupt to */
            qemu_put_sbe32(io_connect_file, cpu_index);
            qemu_put_sbe32(io_connect_file, (int)host);
            qemu_put_be32(io_connect_file, index);
            qemu_put_be64(io_connect_file, data);
            qemu_fflush(io_connect_file);
        }
    }

    qemu_mutex_unlock(&io_forwarding_mutex);
}

/* @unicast: current CPU -> dest CPU (CPU No. cpu_index) */
void init_level_deassert_forwarding(int cpu_index)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    MachineState *ms = MACHINE(qdev_get_machine());
    QEMUFile *io_connect_file = req_files[cpu_index / ms->local_cpus];

    qemu_put_be16(io_connect_file, INIT_LEVEL_DEASSERT);
    /* Indicate which CPU we want to forward this interrupt to */
    qemu_put_sbe32(io_connect_file, cpu_index);
    qemu_fflush(io_connect_file);

    qemu_mutex_unlock(&io_forwarding_mutex);
}

/* @unicast: current CPU -> dest CPU (CPU No. cpu_index) */
void irq_forwarding(int cpu_index, int vector_num, int trigger_mode)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    MachineState *ms = MACHINE(qdev_get_machine());
    QEMUFile *io_connect_file = req_files[cpu_index / ms->local_cpus];

    printf("cpu_index:%d ,vector:%d, trigger:%d\n", cpu_index, vector_num, trigger_mode);
    fflush(stdout);

    qemu_put_be16(io_connect_file, FIXED_INT);
    /* Indicate which CPU we want to forward this interrupt to */
    qemu_put_sbe32(io_connect_file, cpu_index);
    qemu_put_sbe32(io_connect_file, vector_num);
    qemu_put_sbe32(io_connect_file, trigger_mode);
    qemu_fflush(io_connect_file);

    qemu_mutex_unlock(&io_forwarding_mutex);
}

void ioapic_irq_forwarding(int irq, int level)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    QEMUFile *io_connect_file = req_files[0];
    MachineState *ms = MACHINE(qdev_get_machine());
    for (int i = 1; i < ms->qemu_nums; i++) {
        io_connect_file = req_files[i];
        if (io_connect_file) {
           qemu_put_be16(io_connect_file, IOAPIC_INI);
           qemu_put_sbe32(io_connect_file, CPU_INDEX_ANY);
           qemu_put_sbe32(io_connect_file, irq);
           qemu_put_sbe32(io_connect_file, level);
           qemu_fflush(io_connect_file);
        }
    }
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void ioapic_router_forwarding(struct kvm_irq_routing *routing) {
    qemu_mutex_lock(&io_forwarding_mutex);
    QEMUFile *io_connect_file = req_files[1];

    qemu_put_be16(io_connect_file, INI_ROUTER);
    qemu_put_sbe32(io_connect_file, CPU_INDEX_ANY);
    qemu_put_be32(io_connect_file, routing->nr);
    qemu_put_be32(io_connect_file, routing->flags);

    for (int i = 0; i < routing->nr; i++) {
        struct kvm_irq_routing_entry *entry = &(routing->entries[i]);

        qemu_put_be32(io_connect_file, entry->gsi);
        qemu_put_be32(io_connect_file, entry->type);
        qemu_put_be32(io_connect_file, entry->flags);
        qemu_put_be32(io_connect_file, entry->pad);

        switch (entry->type) {
            case KVM_IRQ_ROUTING_IRQCHIP: {
                struct kvm_irq_routing_irqchip *irq = &(entry->u.irqchip);
                qemu_put_be32(io_connect_file, irq->irqchip);
                qemu_put_be32(io_connect_file, irq->pin);
                break;
            }
            case KVM_IRQ_ROUTING_MSI: {
                struct kvm_irq_routing_msi *msi = &(entry->u.msi);
                qemu_put_be32(io_connect_file, msi->address_lo);
                qemu_put_be32(io_connect_file, msi->address_hi);
                qemu_put_be32(io_connect_file, msi->data);
                qemu_put_be32(io_connect_file, msi->pad);
                break;
            }
            default:
                fprintf(stderr, "Unsupported routing type: %d\n", entry->type);
                break;
        }
    }

    qemu_fflush(io_connect_file);
    io_connect_file = rsp_files[1];
    while(qemu_get_be32(io_connect_file) != 99) {
    }
    qemu_mutex_unlock(&io_forwarding_mutex);
}

/* @unicast: AP -> BSP (i.e. QEMU[0]) */
void eoi_forwarding(int isrv)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    QEMUFile *io_connect_file = req_files[0];

    qemu_put_be16(io_connect_file, IOAPIC);
    qemu_put_sbe32(io_connect_file, CPU_INDEX_ANY);
    qemu_put_sbe32(io_connect_file, isrv);
    qemu_fflush(io_connect_file);

    qemu_mutex_unlock(&io_forwarding_mutex);
}

/* @broadcast */
void shutdown_forwarding(void)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    QEMUFile *io_connect_file;

    MachineState *ms = MACHINE(qdev_get_machine());

    int i;
    for (i = 0; i < ms->qemu_nums; i++) {
        io_connect_file = req_files[i];
        if (io_connect_file) {
            qemu_put_be16(io_connect_file, SHUTDOWN);
            qemu_put_sbe32(io_connect_file, CPU_INDEX_ANY);
            qemu_fflush(io_connect_file);
        }
    }

    qemu_mutex_unlock(&io_forwarding_mutex);
}

/* @broadcast */
void reset_forwarding(void)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    QEMUFile *io_connect_file;

    MachineState *ms = MACHINE(qdev_get_machine());

    int i;
    for (i = 0; i < ms->qemu_nums; i++) {
        io_connect_file = req_files[i];
        if (io_connect_file) {
            qemu_put_be16(io_connect_file, RESET);
            qemu_put_sbe32(io_connect_file, CPU_INDEX_ANY);
            qemu_fflush(io_connect_file);
        }
    }

    qemu_mutex_unlock(&io_forwarding_mutex);
}

/* @broadcast */
void exit_forwarding(void)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    QEMUFile *io_connect_file;
    MachineState *ms = MACHINE(qdev_get_machine());

    int i;
    for (i = 0; i < ms->qemu_nums; i++) {
        io_connect_file = req_files[i];
        if (io_connect_file) {
            qemu_put_be16(io_connect_file, EXIT);
            qemu_put_sbe32(io_connect_file, CPU_INDEX_ANY);
            qemu_fflush(io_connect_file);
        }
    }

    qemu_mutex_unlock(&io_forwarding_mutex);
}

void kvmclock_fetching(uint64_t *kvmclock)
{
    qemu_mutex_lock(&io_forwarding_mutex);

    QEMUFile *io_connect_file = req_files[0];
    QEMUFile *io_connect_return_file = rsp_files[0];

    qemu_put_be16(io_connect_file, KVMCLOCK);
    qemu_put_sbe32(io_connect_file, CPU_INDEX_ANY);
    qemu_fflush(io_connect_file);

    *kvmclock = qemu_get_be64(io_connect_return_file);
    qemu_mutex_unlock(&io_forwarding_mutex);
}
