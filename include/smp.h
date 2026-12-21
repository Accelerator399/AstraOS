#ifndef ASTRA_SMP_H
#define ASTRA_SMP_H

#include "types.h"
#include "arch.h"

#define MAX_CPUS        2
#define SMP_ASID_HT_SZ  2048U
#define SMP_ASID_CAP    1023U

/* IPI reason flags (stored in cpu_local_t.ipi_pending) */
#define IPI_RESCHED     (1U << 0)
#define IPI_TLB         (1U << 1)
#define IPI_STOP        (1U << 2)
#define IPI_KLOCK       (1U << 3)

/* Synchronous TLB shootdown request kinds */
#define TLB_REQ_NONE    0U
#define TLB_REQ_ALL     1U
#define TLB_REQ_MM      2U
#define TLB_REQ_VA      3U
#define TLB_REQ_DROP_MM 4U

struct proc;

/*
 * Per-CPU state block (cache-line aligned).
 * IMPORTANT: Offsets 0, 8, 16, 24 are referenced directly from entry.S!
 */
typedef struct cpu_local {
    struct proc      *current;          /* +0  (8B): Currently running task on this CPU */
    uintptr_t         kstack_top;       /* +8  (8B): Kernel stack top for U-mode traps (RV64) */
    volatile uintptr_t uaccess_fixup_pc;/* +16 (8B): Active uaccess fault fixup PC */
    uintptr_t         scratch_sp;       /* +24 (8B): Temp user sp slot on RV64 trap entry */

    int               cpu_id;           /* Logical CPU index: 0 .. MAX_CPUS-1 */
    uint64_t          hartid;           /* Hardware hart / CPU ID */
    volatile uint32_t online;           /* 1 once secondary CPU finished early init */
    volatile uint32_t idle;             /* 1 while parked in sched_run() idle */
    volatile uint32_t ipi_pending;      /* Pending IPI reason bitmask */
    volatile uint32_t tlb_req;          /* Synchronous TLB shootdown request */
    volatile uint32_t tlb_flush_all;    /* Deferred full TLB flush for idle CPU */
    volatile paddr_t  tlb_req_pa;
    volatile vaddr_t  tlb_req_va;
    uint32_t          klock_held;       /* 1 while this CPU owns g_klock */
    uint64_t          next_timer_ns;    /* Per-CPU armed hardware timer deadline */
    context_t         sched_ctx;        /* Per-CPU scheduler idle context */
    struct proc      *prev_task;        /* Task just switched out; cleared post-switch */
    struct proc      *fpu_owner;        /* Task whose FP regs currently reside in this CPU */
    bool              la_fpu_enabled;   /* Cached CSR_EUEN.FPE state on LA64 */
    paddr_t           cur_pgtbl_pa;     /* Active page table root PA on this CPU */
    uint16_t          cur_asid;         /* Active hardware ASID on this CPU */
    uint16_t          asid_next;        /* Next free ASID in this CPU's ASID table */
    paddr_t           asid_pa[SMP_ASID_HT_SZ];
    uint16_t          asid_id[SMP_ASID_HT_SZ];
    uint8_t           asid_dirty[SMP_ASID_CAP + 1U];
} __attribute__((aligned(64))) cpu_local_t;

extern cpu_local_t       g_cpus[MAX_CPUS];
extern volatile uint32_t g_smp_online_cpus;
extern volatile uint32_t g_smp_online_mask;
extern volatile uint32_t g_klock_word;
extern volatile uint32_t g_klock_rt_want;
extern volatile uint32_t g_klock_waiters;

/* Fixed per-CPU register variable (zero-overhead 1-insn access & full GCC CSE):
 *   RV64: tp ($x4) = &g_cpus[cpu_id] in S-mode (swapped with sscratch on U-mode entry/exit)
 *   LA64: $r2 ($tp) = &g_cpus[cpu_id] in PLV0 (reloaded from CSR_SAVE1 on U-mode trap entry) */
#if defined(ARCH_RISCV64)
register cpu_local_t *g_tp_cpu __asm__("tp");
#elif defined(ARCH_LOONGARCH64)
register cpu_local_t *g_tp_cpu __asm__("$r2");
#endif

static inline cpu_local_t *cpu_this(void) {
    return g_tp_cpu;
}

static inline void cpu_this_reload_barrier(void) {
    asm volatile("" : "+r"(g_tp_cpu) :: "memory");
}

static inline int cpu_id(void) {
    return cpu_this()->cpu_id;
}

static inline void arch_cpu_relax(void) {
#if defined(ARCH_RISCV64)
    /* Zihintpause (encoded in FENCE space, safe NOP on all RV64, yields QEMU RR TCG) */
    asm volatile(".word 0x0100000f" ::: "memory");
#else
    asm volatile("" ::: "memory");
#endif
}

/* Simple spinlock for low-level subsystems (UART/console, etc.) */
typedef struct kspinlock {
    volatile uint32_t locked;
} kspinlock_t;

static inline void kspin_init(kspinlock_t *lk) {
    lk->locked = 0U;
}

static inline void kspin_lock(kspinlock_t *lk) {
    if (__builtin_expect(g_smp_online_cpus <= 1U, 1)) return;
    while (__atomic_exchange_n(&lk->locked, 1U, __ATOMIC_ACQUIRE) != 0U) {
        while (__atomic_load_n(&lk->locked, __ATOMIC_RELAXED) != 0U) {
            arch_cpu_relax();
        }
    }
}

static inline void kspin_unlock(kspinlock_t *lk) {
    if (__builtin_expect(g_smp_online_cpus <= 1U, 1)) return;
    __atomic_store_n(&lk->locked, 0U, __ATOMIC_RELEASE);
}

/* Global kernel lock (services pending TLB shootdowns while spinning to prevent deadlock) */
void klock_acquire_slow(cpu_local_t *cpu);
void klock_acquire_rt(void);
void klock_wake_waiters(int self_id);

static inline void klock_acquire(void) {
    if (__builtin_expect(g_smp_online_cpus <= 1U, 1)) return;
    cpu_local_t *cpu = cpu_this();
    if (__builtin_expect(__atomic_load_n(&g_klock_rt_want, __ATOMIC_RELAXED) == 0U &&
                         __atomic_exchange_n(&g_klock_word, 1U, __ATOMIC_ACQUIRE) == 0U, 1)) {
        cpu->klock_held = 1U;
        return;
    }
    klock_acquire_slow(cpu);
}

static inline void klock_release(void) {
    if (__builtin_expect(g_smp_online_cpus <= 1U, 1)) return;
    cpu_local_t *cpu = cpu_this();
    cpu->klock_held = 0U;
    __atomic_store_n(&g_klock_word, 0U, __ATOMIC_SEQ_CST);
    if (__builtin_expect(__atomic_load_n(&g_klock_waiters, __ATOMIC_RELAXED) != 0U, 0)) {
        klock_wake_waiters(cpu->cpu_id);
    }
}

static inline bool klock_is_held(void) {
    return cpu_this()->klock_held != 0U;
}

/* SMP bring-up, IPIs, and cross-CPU TLB shootdown */
void smp_init_bsp(uint64_t boot_hartid);
void smp_start_secondaries(void);
void kmain_secondary(int cpu_idx) __attribute__((noreturn));

bool arch_smp_boot_secondary(int cpu_idx);
void arch_smp_finish_boot(void);
void arch_init_secondary(int cpu_idx);
void arch_send_ipi(int target_cpu, uint32_t reason);
void arch_tlb_service_shootdown(void);
void arch_tlb_flush_local_all(void);
void smp_tlb_shootdown_other(uint32_t req, paddr_t root_pa, vaddr_t va);

#endif /* ASTRA_SMP_H */
