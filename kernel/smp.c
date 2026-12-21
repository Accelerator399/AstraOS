#include "smp.h"
#include "arch.h"
#include "proc.h"
#include "console.h"
#include "string.h"

cpu_local_t       g_cpus[MAX_CPUS];
volatile uint32_t g_smp_online_cpus = 1U;
volatile uint32_t g_smp_online_mask = 1U;
volatile uint32_t g_klock_word      = 0U;
volatile uint32_t g_klock_rt_want   = 0U;
volatile uint32_t g_klock_waiters   = 0U;

#if defined(ARCH_LOONGARCH64)
extern void arch_klock_wait_la(cpu_local_t *cpu);
#elif defined(ARCH_RISCV64)
extern void arch_klock_wait_rv(cpu_local_t *cpu);
#endif

void smp_init_bsp(uint64_t boot_hartid) {
    for (int i = 0; i < MAX_CPUS; i++) {
        memset(&g_cpus[i], 0, sizeof(g_cpus[i]));
        g_cpus[i].cpu_id    = i;
        g_cpus[i].asid_next = 1;
    }
    g_cpus[0].hartid = boot_hartid;
    g_cpus[0].online = 1U;
    g_smp_online_cpus = 1U;
    g_smp_online_mask = 1U;
}

void klock_wake_waiters(int self_id) {
    int other_id = self_id ^ 1;
    uint32_t bit = 1U << other_id;
    if (__atomic_fetch_and(&g_klock_waiters, ~bit, __ATOMIC_ACQ_REL) & bit) {
        arch_send_ipi(other_id, IPI_KLOCK);
    }
}

void klock_acquire_slow(cpu_local_t *cpu) {
    for (;;) {
        uint32_t spins = 0;
        while (__atomic_load_n(&g_klock_rt_want, __ATOMIC_RELAXED) != 0U ||
               __atomic_load_n(&g_klock_word, __ATOMIC_RELAXED) != 0U) {
            if (__builtin_expect(__atomic_load_n(&cpu->tlb_req, __ATOMIC_ACQUIRE) != 0U, 0)) {
                arch_tlb_service_shootdown();
            }
#if defined(ARCH_LOONGARCH64) || defined(ARCH_RISCV64)
            if (++spins >= 64U && __atomic_load_n(&g_klock_word, __ATOMIC_RELAXED) != 0U) {
                uint32_t bit = 1U << cpu->cpu_id;
                __atomic_fetch_or(&g_klock_waiters, bit, __ATOMIC_SEQ_CST);
                if (__atomic_load_n(&g_klock_word, __ATOMIC_SEQ_CST) != 0U &&
                    __atomic_load_n(&cpu->tlb_req, __ATOMIC_ACQUIRE) == 0U) {
#if defined(ARCH_LOONGARCH64)
                    arch_klock_wait_la(cpu);
#else
                    arch_klock_wait_rv(cpu);
#endif
                }
                __atomic_fetch_and(&g_klock_waiters, ~bit, __ATOMIC_RELAXED);
                spins = 0;
                continue;
            }
#else
            (void)spins;
#endif
            arch_cpu_relax();
        }
        if (__atomic_exchange_n(&g_klock_word, 1U, __ATOMIC_ACQUIRE) == 0U) {
            cpu->klock_held = 1U;
            return;
        }
    }
}

void klock_acquire_rt(void) {
    if (__builtin_expect(g_smp_online_cpus <= 1U, 1)) return;
    cpu_local_t *cpu = cpu_this();
    if (__builtin_expect(__atomic_exchange_n(&g_klock_word, 1U, __ATOMIC_ACQUIRE) == 0U, 1)) {
        cpu->klock_held = 1U;
        return;
    }
    __atomic_fetch_add(&g_klock_rt_want, 1U, __ATOMIC_ACQ_REL);
    for (;;) {
        uint32_t spins = 0;
        while (__atomic_load_n(&g_klock_word, __ATOMIC_RELAXED) != 0U) {
            if (__builtin_expect(__atomic_load_n(&cpu->tlb_req, __ATOMIC_ACQUIRE) != 0U, 0)) {
                arch_tlb_service_shootdown();
            }
#if defined(ARCH_LOONGARCH64) || defined(ARCH_RISCV64)
            if (++spins >= 64U) {
                uint32_t bit = 1U << cpu->cpu_id;
                __atomic_fetch_or(&g_klock_waiters, bit, __ATOMIC_SEQ_CST);
                if (__atomic_load_n(&g_klock_word, __ATOMIC_SEQ_CST) != 0U &&
                    __atomic_load_n(&cpu->tlb_req, __ATOMIC_ACQUIRE) == 0U) {
#if defined(ARCH_LOONGARCH64)
                    arch_klock_wait_la(cpu);
#else
                    arch_klock_wait_rv(cpu);
#endif
                }
                __atomic_fetch_and(&g_klock_waiters, ~bit, __ATOMIC_RELAXED);
                spins = 0;
                continue;
            }
#else
            (void)spins;
#endif
            arch_cpu_relax();
        }
        if (__atomic_exchange_n(&g_klock_word, 1U, __ATOMIC_ACQUIRE) == 0U) {
            __atomic_fetch_sub(&g_klock_rt_want, 1U, __ATOMIC_RELEASE);
            cpu->klock_held = 1U;
            return;
        }
    }
}

void smp_tlb_shootdown_other(uint32_t req, paddr_t root_pa, vaddr_t va) {
    if (__builtin_expect(g_smp_online_cpus <= 1U, 1)) return;
    cpu_local_t *self = cpu_this();
    int other_id = self->cpu_id ^ 1;
    cpu_local_t *other = &g_cpus[other_id];
    if (!__atomic_load_n(&other->online, __ATOMIC_ACQUIRE)) return;

    other->tlb_req_pa = root_pa;
    other->tlb_req_va = va;
    __atomic_store_n(&other->tlb_req, req, __ATOMIC_RELEASE);
    arch_send_ipi(other_id, IPI_TLB);

    while (__atomic_load_n(&other->tlb_req, __ATOMIC_ACQUIRE) != 0U) {
        if (__builtin_expect(__atomic_load_n(&self->tlb_req, __ATOMIC_ACQUIRE) != 0U, 0)) {
            arch_tlb_service_shootdown();
        }
        arch_cpu_relax();
    }
}

void smp_start_secondaries(void) {
    if (MAX_CPUS <= 1) return;
    /* Hold g_klock_word directly while waking CPU 1 so AP waits until BSP finishes boot */
    g_cpus[0].klock_held = 1U;
    __atomic_store_n(&g_klock_word, 1U, __ATOMIC_RELEASE);

    g_cpus[1].hartid = g_cpus[0].hartid ^ 1ULL;
    if (arch_smp_boot_secondary(1)) {
        /* Wait up to ~100 ms for CPU 1 to report online (gracefully stays UP on -smp 1) */
        uint64_t deadline = arch_time_ns() + 100000000ULL;
        while (!__atomic_load_n(&g_cpus[1].online, __ATOMIC_ACQUIRE)) {
            if (arch_time_ns() >= deadline) {
                break;
            }
            arch_cpu_relax();
        }
    }
    arch_smp_finish_boot();

    if (__atomic_load_n(&g_cpus[1].online, __ATOMIC_ACQUIRE)) {
        kprintf("[AstraOS] SMP: %u CPUs online (BSP hart=%lu, AP hart=%lu)\n",
                g_smp_online_cpus, g_cpus[0].hartid, g_cpus[1].hartid);
    } else {
        kprintf("[AstraOS] SMP: secondary CPU not present, running single-core\n");
    }

    g_cpus[0].klock_held = 0U;
    __atomic_store_n(&g_klock_word, 0U, __ATOMIC_RELEASE);
}

void kmain_secondary(int cpu_idx) {
    arch_init_secondary(cpu_idx);
    cpu_local_t *cpu = &g_cpus[cpu_idx];
    cpu->current = NULL;
    cpu->idle    = 1U;
    __atomic_fetch_or(&g_smp_online_mask, (1U << cpu_idx), __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_smp_online_cpus, 1U, __ATOMIC_RELEASE);
    __atomic_store_n(&cpu->online, 1U, __ATOMIC_RELEASE);

    /* Enter dual-core SMP scheduler loop (never returns) */
    sched_run();
}
