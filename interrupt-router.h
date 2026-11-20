#ifndef INTERRUPT_ROUTER_H
#define INTERRUPT_ROUTER_H

#include "qemu/thread.h"
#include "exec/memattrs.h"
#include "io/channel-socket.h"
#include "exec/hwaddr.h"
#include "linux/kvm.h"

extern QemuMutex ipi_mutex;
extern QemuMutex io_forwarding_mutex;
extern int pr_debug_log;

int parse_cluster_iplist(const char *cluster_iplist);
int parse_dsm_cluster_iplist(const char *cluster_iplist);
int parse_io_router_backend(const char *backend);
char **get_cluster_iplist(uint32_t *len);
char **get_dsm_cluster_iplist(uint32_t *len);


typedef struct {
    Object parent_obj;
    QemuThread thread;
    int thread_id;
} IORouter;

struct io_router_loop_arg {
    QEMUFile *req_file;
    QEMUFile *rsp_file;
    QIOChannel *channel;
};

void start_io_router(void);

void mmio_forwarding(hwaddr addr, MemTxAttrs attrs, uint8_t *buf, int len, bool is_write);
void pio_forwarding(uint16_t port, MemTxAttrs attrs, void *data, int direction, int size, uint32_t count, bool broadcast);
void lapic_forwarding(int cpu_index, hwaddr addr, uint32_t val);
void special_interrupt_forwarding(int cpu_index, int mask);
void startup_forwarding(int cpu_index, uint32_t val, uint32_t val2, uint32_t dest_id);
void riscv_ipi_forwarding(const struct kvm_dsm_riscv_ipi *ipi);
void riscv_hsm_start_forwarding(const struct kvm_dsm_riscv_hsm *hsm);
int riscv_clock_sync_fetching(uint32_t source_vcpu_id,
                              uint64_t *guest_cycles,
                              uint64_t *frequency, uint64_t *rtt_ns,
                              uint32_t *target_host_cycles_low);
int riscv_ext_irq_forwarding(uint32_t target_vcpu_id, int level);
void x2apic_forwarding(int cpu_index, __u64 data);
void apic_base_forwarding(int cpu_index, bool host, uint32_t index, __u64 data);
void init_level_deassert_forwarding(int cpu_index);
void irq_forwarding(int cpu_index, int vector_num, int trigger_mode);
void ioapic_irq_forwarding(int irq, int level);
void ioapic_router_forwarding(struct kvm_irq_routing *routing);
void eoi_forwarding(int isrv);
void shutdown_forwarding(void);
void reset_forwarding(void);
void exit_forwarding(void);
void kvmclock_fetching(uint64_t *kvmclock);

void disconnect_io_router(void);

#endif /* INTERRUPT_ROUTER_H */
