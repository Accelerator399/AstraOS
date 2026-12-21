#include "arch.h"
#include "console.h"
#include "mm.h"
#include "proc.h"
#include "syscall.h"
#include "string.h"
#include "stats.h"

extern char _boot_pgtbl_va[];
extern char _kernel_end[];
extern const uint64_t _rv_secondary_start_pa;
extern void rv_trap_vector(void);

#define UART0_PA         0x10000000ULL
#define GOLDFISH_RTC_PA  0x101000ULL
#define SIFIVE_TEST_PA   0x100000ULL
#define RV_TIMEBASE_HZ   10000000ULL   /* 10 MHz on QEMU virt */
#define TICK_INTERVAL_NS 1000000ULL    /* 1 ms high-res tick (1000 Hz) */

/* Sv39 PTE bits */
#define RV_PTE_V    (1ULL << 0)
#define RV_PTE_R    (1ULL << 1)
#define RV_PTE_W    (1ULL << 2)
#define RV_PTE_X    (1ULL << 3)
#define RV_PTE_U    (1ULL << 4)
#define RV_PTE_G    (1ULL << 5)
#define RV_PTE_PROTNONE RV_PTE_G /* Software PROT_NONE marker (V=0, G=1; Linux RISC-V convention) */
#define RV_PTE_A    (1ULL << 6)
#define RV_PTE_D    (1ULL << 7)
#define RV_PTE_COW  (1ULL << 8)   /* RSW bit 0 */
#define RV_PTE_SH   (1ULL << 9)   /* RSW bit 1 */

static paddr_t  kernel_root_pa;
static uint64_t boot_ticks;

/* Per-CPU hardware ASID allocation table (1..rv_asid_max; 0 reserved for kernel_root_pa) */
#define RV_ASID_HT_SIZE SMP_ASID_HT_SZ
#define RV_ASID_HT_MASK (RV_ASID_HT_SIZE - 1U)
#define RV_ASID_CAP     SMP_ASID_CAP
static uint16_t rv_asid_max = 0;

static inline uint32_t rv_asid_hash(paddr_t pa) {
    uint64_t x = pa >> 12;
    x ^= x >> 11;
    return (uint32_t)(x & RV_ASID_HT_MASK);
}

static uint16_t rv_asid_lookup_cpu(cpu_local_t *cpu, paddr_t pa) {
    uint32_t idx = rv_asid_hash(pa);
    for (uint32_t step = 0; step < RV_ASID_HT_SIZE; step++) {
        paddr_t k = cpu->asid_pa[idx];
        if (k == pa) return cpu->asid_id[idx];
        if (k == 0) return 0;
        idx = (idx + 1U) & RV_ASID_HT_MASK;
    }
    return 0;
}

static void rv_asid_insert_cpu(cpu_local_t *cpu, paddr_t pa, uint16_t id) {
    uint32_t idx = rv_asid_hash(pa);
    for (uint32_t step = 0; step < RV_ASID_HT_SIZE; step++) {
        if (cpu->asid_pa[idx] == 0 || cpu->asid_pa[idx] == pa) {
            cpu->asid_pa[idx] = pa;
            cpu->asid_id[idx] = id;
            return;
        }
        idx = (idx + 1U) & RV_ASID_HT_MASK;
    }
}

static uint16_t rv_asid_remove_cpu(cpu_local_t *cpu, paddr_t pa) {
    uint32_t idx = rv_asid_hash(pa);
    for (uint32_t step = 0; step < RV_ASID_HT_SIZE; step++) {
        paddr_t k = cpu->asid_pa[idx];
        if (k == 0) return 0;
        if (k == pa) {
            uint16_t old_id = cpu->asid_id[idx];
            uint32_t hole = idx;
            uint32_t cur = (hole + 1U) & RV_ASID_HT_MASK;
            while (cpu->asid_pa[cur] != 0) {
                uint32_t home = rv_asid_hash(cpu->asid_pa[cur]);
                if (((cur - home) & RV_ASID_HT_MASK) >= ((cur - hole) & RV_ASID_HT_MASK)) {
                    cpu->asid_pa[hole] = cpu->asid_pa[cur];
                    cpu->asid_id[hole] = cpu->asid_id[cur];
                    hole = cur;
                }
                cur = (cur + 1U) & RV_ASID_HT_MASK;
            }
            cpu->asid_pa[hole] = 0;
            cpu->asid_id[hole] = 0;
            return old_id;
        }
        idx = (idx + 1U) & RV_ASID_HT_MASK;
    }
    return 0;
}

static uint16_t rv_asid_get_cpu(cpu_local_t *cpu, paddr_t root_pa) {
    uint16_t id = rv_asid_lookup_cpu(cpu, root_pa);
    if (id != 0) {
        if (__builtin_expect(cpu->asid_dirty[id] != 0, 0)) {
            asm volatile("sfence.vma zero, %0" :: "r"((uint64_t)id) : "memory");
            cpu->asid_dirty[id] = 0;
        }
        return id;
    }
    if (cpu->asid_next > rv_asid_max) {
        asm volatile("sfence.vma zero, zero" ::: "memory");
        memset(cpu->asid_pa, 0, sizeof(cpu->asid_pa));
        memset(cpu->asid_dirty, 0, sizeof(cpu->asid_dirty));
        cpu->asid_next = 1;
    }
    id = cpu->asid_next++;
    if (__builtin_expect(cpu->asid_dirty[id] != 0, 0)) {
        asm volatile("sfence.vma zero, %0" :: "r"((uint64_t)id) : "memory");
        cpu->asid_dirty[id] = 0;
    }
    rv_asid_insert_cpu(cpu, root_pa, id);
    return id;
}

static inline uint64_t sbi_call(uint64_t eid, uint64_t fid,
                                uint64_t a0, uint64_t a1, uint64_t a2) {
    register uint64_t r0 asm("a0") = a0;
    register uint64_t r1 asm("a1") = a1;
    register uint64_t r2 asm("a2") = a2;
    register uint64_t r6 asm("a6") = fid;
    register uint64_t r7 asm("a7") = eid;
    asm volatile("ecall"
                 : "+r"(r0), "+r"(r1)
                 : "r"(r2), "r"(r6), "r"(r7)
                 : "memory");
    return r0;
}

static inline uint64_t read_csr_time(void) {
    uint64_t v;
    asm volatile("rdtime %0" : "=r"(v));
    return v;
}

void arch_early_init(void) {
    cpu_local_t *cpu = cpu_this();
    kernel_root_pa = va_to_pa(_boot_pgtbl_va);
    cpu->cur_pgtbl_pa = kernel_root_pa;
    cpu->cur_asid = 0;
    /* Probe hardware-supported satp ASID width */
    uint64_t base_satp  = (8ULL << 60) | (kernel_root_pa >> 12);
    uint64_t probe_satp = base_satp | (0xFFFFULL << 44);
    uint64_t got_satp   = 0;
    asm volatile("csrw satp, %1\ncsrr %0, satp\ncsrw satp, %2\nsfence.vma zero, zero"
                 : "=r"(got_satp) : "r"(probe_satp), "r"(base_satp) : "memory");
    uint16_t mask = (uint16_t)((got_satp >> 44) & 0xFFFFULL);
    rv_asid_max = (mask > RV_ASID_CAP) ? RV_ASID_CAP : mask;

    boot_ticks = read_csr_time();
    /* Init NS16550A UART */
    volatile uint8_t *uart = (volatile uint8_t *)mmio_va(UART0_PA);
    uart[1] = 0x00; /* Disable UART IRQs */
    uart[3] = 0x03; /* 8N1 */
    uart[2] = 0x07; /* Enable & reset FIFO */
}

bool arch_smp_boot_secondary(int cpu_idx) {
    if (cpu_idx <= 0 || cpu_idx >= MAX_CPUS) return false;
    paddr_t start_pa = (paddr_t)_rv_secondary_start_pa;
    uint64_t opaque  = (uint64_t)(uintptr_t)&g_cpus[cpu_idx];
    /* OpenSBI HSM extension: eid = 0x48534D ("HSM"), fid = 0 (hart_start) */
    return sbi_call(0x48534DULL, 0, g_cpus[cpu_idx].hartid, start_pa, opaque) == 0ULL;
}

void arch_smp_finish_boot(void) {
    /* Clear temporary L2[2] identity mapping now that all CPUs are in high-half */
    uint64_t *pt = (uint64_t *)_boot_pgtbl_va;
    pt[2] = 0;
    asm volatile("sfence.vma zero, zero" ::: "memory");
    if (g_smp_online_cpus > 1U) {
        smp_tlb_shootdown_other(TLB_REQ_ALL, 0, 0);
    }
}

void arch_init_secondary(int cpu_idx) {
    cpu_local_t *cpu = &g_cpus[cpu_idx];
    cpu->cur_pgtbl_pa = kernel_root_pa;
    cpu->cur_asid     = 0;
    cpu->asid_next    = 1;
    arch_init_trap();
    arch_init_timer();
}

void arch_send_ipi(int target_cpu, uint32_t reason) {
    if (target_cpu < 0 || target_cpu >= MAX_CPUS) return;
    cpu_local_t *dst = &g_cpus[target_cpu];
    if (!__atomic_load_n(&dst->online, __ATOMIC_ACQUIRE)) return;
    __atomic_fetch_or(&dst->ipi_pending, reason, __ATOMIC_RELEASE);
    /* OpenSBI sPI extension: eid = 0x735049 ("sPI"), fid = 0 (send_ipi) */
    sbi_call(0x735049ULL, 0, 1ULL, dst->hartid, 0);
}

void arch_klock_wait_rv(cpu_local_t *cpu) {
    uint64_t saved_sstatus, saved_sie;
    asm volatile("csrrci %0, sstatus, 2" : "=r"(saved_sstatus) :: "memory");
    asm volatile("csrr %0, sie" : "=r"(saved_sie));
    /* Enable only SSIE (bit 1) while parked in wfi so STIE does not bounce wait */
    asm volatile("csrw sie, %0" :: "r"(1ULL << 1) : "memory");
    if (__atomic_load_n(&g_klock_word, __ATOMIC_SEQ_CST) != 0U &&
        __atomic_load_n(&cpu->tlb_req, __ATOMIC_ACQUIRE) == 0U) {
        asm volatile("wfi" ::: "memory");
    }
    asm volatile("csrc sip, %0" :: "r"(1ULL << 1) : "memory");
    uint32_t reasons = __atomic_exchange_n(&cpu->ipi_pending, 0U, __ATOMIC_ACQ_REL);
    if (reasons & IPI_STOP) {
        for (;;) asm volatile("wfi");
    }
    if ((reasons & IPI_TLB) || __atomic_load_n(&cpu->tlb_req, __ATOMIC_ACQUIRE) != 0U) {
        arch_tlb_service_shootdown();
    }
    if ((reasons & IPI_RESCHED) && cpu->current) {
        cpu->current->need_resched = true;
    }
    asm volatile("csrw sie, %0" :: "r"(saved_sie) : "memory");
    if (saved_sstatus & 2ULL) {
        asm volatile("csrsi sstatus, 2" ::: "memory");
    }
}

void arch_tlb_service_shootdown(void) {
    cpu_local_t *cpu = cpu_this();
    uint32_t req = __atomic_load_n(&cpu->tlb_req, __ATOMIC_ACQUIRE);
    if (req == TLB_REQ_NONE) return;
    paddr_t pa = cpu->tlb_req_pa;
    vaddr_t va = cpu->tlb_req_va;
    if (req == TLB_REQ_ALL) {
        asm volatile("sfence.vma zero, zero" ::: "memory");
    } else if (req == TLB_REQ_DROP_MM) {
        if (cpu->cur_pgtbl_pa == pa) {
            cpu->cur_pgtbl_pa = kernel_root_pa;
            cpu->cur_asid = 0;
            uint64_t satp = (8ULL << 60) | (kernel_root_pa >> 12);
            asm volatile("csrw satp, %0" :: "r"(satp) : "memory");
        }
        asm volatile("sfence.vma zero, zero" ::: "memory");
    } else if (req == TLB_REQ_MM) {
        if (rv_asid_max) {
            uint16_t a = (pa == cpu->cur_pgtbl_pa) ? cpu->cur_asid : rv_asid_lookup_cpu(cpu, pa);
            if (a != 0 || pa == kernel_root_pa) {
                asm volatile("sfence.vma zero, %0" :: "r"((uint64_t)a) : "memory");
            }
        } else if (pa == cpu->cur_pgtbl_pa) {
            asm volatile("sfence.vma zero, zero" ::: "memory");
        }
    } else if (req == TLB_REQ_VA) {
        if (rv_asid_max) {
            uint16_t a = (pa == cpu->cur_pgtbl_pa) ? cpu->cur_asid : rv_asid_lookup_cpu(cpu, pa);
            if (a != 0 || pa == kernel_root_pa) {
                asm volatile("sfence.vma %0, %1" :: "r"(va), "r"((uint64_t)a) : "memory");
            }
        } else if (pa == cpu->cur_pgtbl_pa) {
            asm volatile("sfence.vma %0, zero" :: "r"(va) : "memory");
        }
    }
    __atomic_store_n(&cpu->tlb_req, TLB_REQ_NONE, __ATOMIC_RELEASE);
}

void arch_mem_regions(paddr_t *start0, paddr_t *end0, paddr_t *start1, paddr_t *end1) {
    paddr_t kend = PAGE_ALIGN_UP(va_to_pa(_kernel_end));
    *start0 = kend;
    /* Reserve up to 512 MiB (safe for both -m 512 and -m 1024) */
    *end0   = 0xA0000000ULL;
    *start1 = 0;
    *end1   = 0;
}

void arch_putc(char c) {
    volatile uint8_t *uart = (volatile uint8_t *)mmio_va(UART0_PA);
    while ((uart[5] & 0x20) == 0) {}
    uart[0] = (uint8_t)c;
}

int arch_getc(void) {
    volatile uint8_t *uart = (volatile uint8_t *)mmio_va(UART0_PA);
    if (uart[5] & 0x01) {
        return (int)uart[0];
    }
    return -1;
}

uint64_t arch_time_freq(void) {
    return RV_TIMEBASE_HZ;
}

uint64_t arch_time_ticks(void) {
    return read_csr_time();
}

uint64_t arch_time_ns(void) {
    uint64_t dt = read_csr_time() - boot_ticks;
    /* 10 MHz => 1 tick = 100 ns */
    return dt * 100ULL;
}

static bool     g_rtc_cached = false;
static uint64_t g_rtc_base_wall_ns = 0;
static uint64_t g_rtc_base_mono_ns = 0;
static uint64_t g_rtc_cached_sec = 0;
static uint64_t g_rtc_next_sec_ns = 0;

uint64_t arch_rtc_epoch_sec(void) {
    if (!g_rtc_cached) {
        volatile uint32_t *rtc = (volatile uint32_t *)mmio_va(GOLDFISH_RTC_PA);
        uint32_t lo = rtc[0];
        uint32_t hi = rtc[1];
        g_rtc_base_wall_ns = ((uint64_t)hi << 32) | lo;
        g_rtc_base_mono_ns = arch_time_ns();
        g_rtc_cached_sec   = g_rtc_base_wall_ns / 1000000000ULL;
        g_rtc_next_sec_ns  = g_rtc_base_mono_ns + (1000000000ULL - (g_rtc_base_wall_ns % 1000000000ULL));
        g_rtc_cached = true;
        return g_rtc_cached_sec;
    }
    uint64_t now_ns = arch_time_ns();
    if (now_ns < g_rtc_next_sec_ns) {
        return g_rtc_cached_sec;
    }
    uint64_t elapsed = (now_ns >= g_rtc_base_mono_ns) ? (now_ns - g_rtc_base_mono_ns) : 0;
    uint64_t total = g_rtc_base_wall_ns + elapsed;
    g_rtc_cached_sec  = total / 1000000000ULL;
    g_rtc_next_sec_ns = now_ns + (1000000000ULL - (total % 1000000000ULL));
    return g_rtc_cached_sec;
}

uint32_t g_rv_has_cboz = 0;
uint32_t g_rv_has_sstc = 0;
extern int rv_probe_cboz(void *buf64);
extern int rv_probe_sstc(uint64_t val);

void arch_timer_set_next(uint64_t delta_ns) {
    uint64_t delta_ticks = delta_ns / 100ULL;
    if (delta_ticks < 50) delta_ticks = 50; /* 5 us floor at 10 MHz */
    uint64_t target = read_csr_time() + delta_ticks;
    if (__builtin_expect(g_rv_has_sstc != 0, 1)) {
        asm volatile("csrw 0x14d, %0" :: "r"(target)); /* Sstc stimecmp */
        return;
    }
    sbi_call(0x54494D45ULL, 0, target, 0, 0); /* SBI TIME extension */
}

void arch_init_trap(void) {
    asm volatile("csrw stvec, %0" :: "r"((uintptr_t)rv_trap_vector));
}

void arch_init_timer(void) {
    if (cpu_id() == 0) {
        /* Runtime-probe Zicboz (cbo.zero 64B cache-block zeroing) safely via trap fixup */
        static uint8_t cboz_probe[64] __attribute__((aligned(64)));
        memset(cboz_probe, 0xAA, sizeof(cboz_probe));
        if (rv_probe_cboz(cboz_probe) && cboz_probe[0] == 0 && cboz_probe[63] == 0) {
            g_rv_has_cboz = 1;
        }
        /* Runtime-probe Sstc (S-mode stimecmp CSR 0x14D) to bypass M-mode SBI ecall */
        uint64_t probe_t = read_csr_time() + 10000000ULL;
        if (rv_probe_sstc(probe_t)) {
            g_rv_has_sstc = 1;
        }
    }
    arch_timer_set_next(TICK_INTERVAL_NS);
    /* Enable STIE (bit 5) and SSIE (bit 1, for SMP IPIs) in sie */
    uint64_t sie = (1ULL << 5) | (1ULL << 1);
    asm volatile("csrs sie, %0" :: "r"(sie));
}

void arch_enable_irq(void) {
    asm volatile("csrs sstatus, %0" :: "r"(1ULL << 1));
}

void arch_disable_irq(void) {
    asm volatile("csrc sstatus, %0" :: "r"(1ULL << 1));
}

bool arch_irq_enabled(void) {
    uint64_t s;
    asm volatile("csrr %0, sstatus" : "=r"(s));
    return (s & (1ULL << 1)) != 0;
}

void arch_user_access_begin(void) {
    /* Persistent sstatus.SUM=1 is enabled at boot and preserved across traps */
}

void arch_user_access_end(void) {
}

void arch_shutdown(void) {
    /* Try OpenSBI SRST shutdown first */
    sbi_call(0x53525354ULL, 0, 0, 0, 0);
    /* Fallback: SiFive test finisher */
    volatile uint32_t *fin = (volatile uint32_t *)mmio_va(SIFIVE_TEST_PA);
    *fin = 0x5555;
    for (;;) {
        asm volatile("wfi");
    }
}

/* ==================== Sv39 Page Table HAL ==================== */

void arch_tlb_flush_local_all(void) {
    cpu_local_t *cpu = cpu_this();
    asm volatile("sfence.vma zero, zero" ::: "memory");
    memset(cpu->asid_dirty, 0, sizeof(cpu->asid_dirty));
}

void arch_tlb_flush_all(void) {
    asm volatile("sfence.vma zero, zero" ::: "memory");
    if (__builtin_expect(g_smp_online_cpus > 1U, 0)) {
        int other_id = cpu_id() ^ 1;
        cpu_local_t *other = &g_cpus[other_id];
        if (__atomic_load_n(&other->online, __ATOMIC_ACQUIRE)) {
            if (__atomic_load_n(&other->idle, __ATOMIC_ACQUIRE) && other->current == NULL) {
                __atomic_store_n(&other->tlb_flush_all, 1U, __ATOMIC_RELEASE);
            } else {
                smp_tlb_shootdown_other(TLB_REQ_ALL, 0, 0);
            }
        }
    }
}

void arch_tlb_flush_va(vaddr_t va) {
    cpu_local_t *cpu = cpu_this();
    if (rv_asid_max) {
        asm volatile("sfence.vma %0, %1" :: "r"(va), "r"((uint64_t)cpu->cur_asid) : "memory");
    } else {
        asm volatile("sfence.vma %0, zero" :: "r"(va) : "memory");
    }
}

static void rv_tlb_notify_other(paddr_t root_pa, vaddr_t va, bool single_va) {
    if (__builtin_expect(g_smp_online_cpus <= 1U, 1)) return;
    int other_id = cpu_id() ^ 1;
    cpu_local_t *other = &g_cpus[other_id];
    if (!__atomic_load_n(&other->online, __ATOMIC_ACQUIRE)) return;

    if (other->cur_pgtbl_pa == root_pa) {
        if (__atomic_load_n(&other->idle, __ATOMIC_ACQUIRE) && other->current == NULL) {
            __atomic_store_n(&other->tlb_flush_all, 1U, __ATOMIC_RELEASE);
        } else {
            smp_tlb_shootdown_other(single_va ? TLB_REQ_VA : TLB_REQ_MM, root_pa, va);
        }
    } else if (rv_asid_max) {
        uint16_t oa = rv_asid_lookup_cpu(other, root_pa);
        if (oa != 0) {
            other->asid_dirty[oa] = 1;
        }
    }
}

void arch_tlb_flush_mm(paddr_t root_pa) {
    cpu_local_t *cpu = cpu_this();
    if (!root_pa) {
        arch_tlb_flush_all();
        return;
    }
    if (!rv_asid_max) {
        if (root_pa == cpu->cur_pgtbl_pa) {
            asm volatile("sfence.vma zero, zero" ::: "memory");
        }
    } else {
        uint16_t a = (root_pa == cpu->cur_pgtbl_pa) ? cpu->cur_asid : rv_asid_lookup_cpu(cpu, root_pa);
        if (a != 0 || root_pa == kernel_root_pa) {
            asm volatile("sfence.vma zero, %0" :: "r"((uint64_t)a) : "memory");
        }
    }
    rv_tlb_notify_other(root_pa, 0, false);
}

void arch_tlb_flush_mm_va(paddr_t root_pa, vaddr_t va) {
    cpu_local_t *cpu = cpu_this();
    if (root_pa == cpu->cur_pgtbl_pa) {
        arch_tlb_flush_va(va);
    } else if (rv_asid_max) {
        uint16_t a = rv_asid_lookup_cpu(cpu, root_pa);
        if (a != 0) {
            asm volatile("sfence.vma %0, %1" :: "r"(va), "r"((uint64_t)a) : "memory");
        }
    }
    rv_tlb_notify_other(root_pa, va, true);
}

/* Local-only TLB update for demand faults / RO->RW in-place upgrades / spurious faults. */
void arch_tlb_update_va(paddr_t root_pa, vaddr_t va, pte_t even_pte, pte_t odd_pte) {
    (void)even_pte;
    (void)odd_pte;
    cpu_local_t *cpu = cpu_this();
    if (root_pa == cpu->cur_pgtbl_pa) {
        arch_tlb_flush_va(va);
    } else if (rv_asid_max) {
        uint16_t a = rv_asid_lookup_cpu(cpu, root_pa);
        if (a != 0) {
            asm volatile("sfence.vma %0, %1" :: "r"(va), "r"((uint64_t)a) : "memory");
        }
    }
}

void arch_icache_flush(void) {
    asm volatile("fence.i" ::: "memory");
}

paddr_t arch_pgtbl_create(void) {
    paddr_t pa = pmm_alloc_page();
    if (!pa) return 0;
    uint64_t *pt = (uint64_t *)pa_to_va(pa);
    uint64_t *kpt = (uint64_t *)pa_to_va(kernel_root_pa);
    memset(pt, 0, 256 * sizeof(uint64_t));
    memcpy(&pt[256], &kpt[256], 256 * sizeof(uint64_t));
    return pa;
}

static void free_pgtbl_level(paddr_t pa, int level) {
    uint64_t *pt = (uint64_t *)pa_to_va(pa);
    int limit = (level == 2) ? 256 : 512;
    for (int i = 0; i < limit; i++) {
        uint64_t e = pt[i];
        if (!(e & (RV_PTE_V | RV_PTE_PROTNONE))) continue;
        paddr_t child_pa = ((e >> 10) & 0xFFFFFFFFFFFULL) << 12;
        bool is_leaf = (e & (RV_PTE_R | RV_PTE_W | RV_PTE_X | RV_PTE_PROTNONE)) != 0;
        if (is_leaf || level == 0) {
            pmm_ref_dec(child_pa);
        } else {
            free_pgtbl_level(child_pa, level - 1);
        }
        pt[i] = 0;
        if (level == 1) sched_cond_resched_rt();
    }
    pmm_free_page(pa);
}

void arch_pgtbl_destroy(paddr_t root_pa) {
    cpu_local_t *cpu = cpu_this();
    if (!root_pa || root_pa == kernel_root_pa) return;
    if (cpu->cur_pgtbl_pa == root_pa) {
        arch_pgtbl_switch(kernel_root_pa);
    }
    if (rv_asid_max) {
        uint16_t old_asid = rv_asid_remove_cpu(cpu, root_pa);
        if (old_asid != 0) {
            asm volatile("sfence.vma zero, %0" :: "r"((uint64_t)old_asid) : "memory");
            cpu->asid_dirty[old_asid] = 0;
        }
    }
    if (__builtin_expect(g_smp_online_cpus > 1U, 0)) {
        cpu_local_t *other = &g_cpus[cpu->cpu_id ^ 1];
        if (__atomic_load_n(&other->online, __ATOMIC_ACQUIRE)) {
            if (rv_asid_max) {
                uint16_t oa = rv_asid_remove_cpu(other, root_pa);
                if (oa != 0) other->asid_dirty[oa] = 1;
            }
            if (other->cur_pgtbl_pa == root_pa) {
                smp_tlb_shootdown_other(TLB_REQ_DROP_MM, root_pa, 0);
            }
        }
    }
    free_pgtbl_level(root_pa, 2);
}

void arch_pgtbl_switch(paddr_t root_pa) {
    cpu_local_t *cpu = cpu_this();
    if (!root_pa) root_pa = kernel_root_pa;
    if (rv_asid_max) {
        uint16_t asid = (root_pa == kernel_root_pa) ? 0 : rv_asid_get_cpu(cpu, root_pa);
        if (root_pa == cpu->cur_pgtbl_pa && asid == cpu->cur_asid) return;
        cpu->cur_pgtbl_pa = root_pa;
        cpu->cur_asid = asid;
        uint64_t satp = (8ULL << 60) | ((uint64_t)asid << 44) | (root_pa >> 12);
        asm volatile("csrw satp, %0" :: "r"(satp) : "memory");
    } else {
        if (root_pa == cpu->cur_pgtbl_pa) return;
        cpu->cur_pgtbl_pa = root_pa;
        uint64_t satp = (8ULL << 60) | (root_pa >> 12);
        asm volatile("csrw satp, %0\nsfence.vma zero, zero" :: "r"(satp) : "memory");
    }
}

paddr_t arch_pgtbl_current(void) {
    return cpu_this()->cur_pgtbl_pa;
}

bool arch_pte_is_valid(pte_t pte) {
    return (pte & (RV_PTE_V | RV_PTE_PROTNONE)) != 0;
}

paddr_t arch_pte_to_pa(pte_t pte) {
    return ((pte >> 10) & 0xFFFFFFFFFFFULL) << 12;
}

uint32_t arch_pte_to_flags(pte_t pte) {
    uint32_t f = 0;
    if (pte & RV_PTE_R) f |= PTE_FLAG_R;
    if (pte & RV_PTE_W) f |= PTE_FLAG_W;
    if (pte & RV_PTE_X) f |= PTE_FLAG_X;
    if (pte & RV_PTE_U) f |= PTE_FLAG_U;
    if (pte & RV_PTE_COW) f |= PTE_FLAG_COW;
    if (pte & RV_PTE_SH) f |= PTE_FLAG_SHARED;
    return f;
}

pte_t arch_make_pte(paddr_t pa, uint32_t flags) {
    if (!(flags & (PTE_FLAG_R | PTE_FLAG_W | PTE_FLAG_X))) {
        /* Sv39 prohibits V=1 leaf PTEs without R/W/X; encode PROT_NONE with V=0, PROTNONE=1 */
        uint64_t pte = ((pa >> 12) << 10) | RV_PTE_PROTNONE;
        if (flags & PTE_FLAG_U) pte |= RV_PTE_U;
        if (flags & PTE_FLAG_COW) pte |= RV_PTE_COW;
        if (flags & PTE_FLAG_SHARED) pte |= RV_PTE_SH;
        return pte;
    }
    uint64_t pte = ((pa >> 12) << 10) | RV_PTE_V | RV_PTE_A | RV_PTE_D;
    if (flags & PTE_FLAG_R) pte |= RV_PTE_R;
    if (flags & PTE_FLAG_W) pte |= RV_PTE_W;
    if (flags & PTE_FLAG_X) pte |= RV_PTE_X;
    if (flags & PTE_FLAG_U) pte |= RV_PTE_U;
    if (flags & PTE_FLAG_COW) pte |= RV_PTE_COW;
    if (flags & PTE_FLAG_SHARED) pte |= RV_PTE_SH;
    return pte;
}

pte_t *arch_mmu_walk(paddr_t root_pa, vaddr_t va, bool alloc) {
    uint64_t *pt = (uint64_t *)pa_to_va(root_pa);
    for (int level = 2; level > 0; level--) {
        uint64_t idx = (va >> (12 + 9 * level)) & 0x1FF;
        uint64_t e = pt[idx];
        if (e & RV_PTE_V) {
            if (e & (RV_PTE_R | RV_PTE_W | RV_PTE_X)) return NULL; /* Megapage */
            pt = (uint64_t *)pa_to_va(((e >> 10) & 0xFFFFFFFFFFFULL) << 12);
        } else {
            if (!alloc) return NULL;
            paddr_t np = pmm_alloc_page();
            if (!np) return NULL;
            arch_zero_page(pa_to_va(np));
            pt[idx] = ((np >> 12) << 10) | RV_PTE_V;
            pt = (uint64_t *)pa_to_va(np);
        }
    }
    uint64_t idx0 = (va >> 12) & 0x1FF;
    return &pt[idx0];
}

vaddr_t arch_mmu_next_mapped(paddr_t root_pa, vaddr_t va, vaddr_t end) {
    va = PAGE_ALIGN_DOWN(va);
    uint64_t *pt2 = (uint64_t *)pa_to_va(root_pa);
    while (va < end) {
        uint64_t i2 = (va >> 30) & 0x1FF;
        uint64_t e2 = pt2[i2];
        if (!(e2 & RV_PTE_V) || (e2 & (RV_PTE_R | RV_PTE_W | RV_PTE_X))) {
            vaddr_t next = ((va >> 30) + 1ULL) << 30;
            if (next <= va || next >= end) return end;
            va = next;
            continue;
        }
        uint64_t *pt1 = (uint64_t *)pa_to_va(((e2 >> 10) & 0xFFFFFFFFFFFULL) << 12);
        uint64_t i1 = (va >> 21) & 0x1FF;
        uint64_t e1 = pt1[i1];
        if (!(e1 & RV_PTE_V) || (e1 & (RV_PTE_R | RV_PTE_W | RV_PTE_X))) {
            vaddr_t next = ((va >> 21) + 1ULL) << 21;
            if (next <= va || next >= end) return end;
            va = next;
            continue;
        }
        uint64_t *pt0 = (uint64_t *)pa_to_va(((e1 >> 10) & 0xFFFFFFFFFFFULL) << 12);
        uint64_t i0 = (va >> 12) & 0x1FF;
        while (i0 < 512 && va < end) {
            if (pt0[i0] & (RV_PTE_V | RV_PTE_PROTNONE)) return va;
            i0++;
            va += PAGE_SIZE;
        }
    }
    return end;
}

vaddr_t arch_mmu_check_user_range(paddr_t root_pa, vaddr_t start, vaddr_t end, bool need_write) {
    uint64_t req = RV_PTE_V | (need_write ? RV_PTE_W : RV_PTE_R);
    uint64_t *pt2 = (uint64_t *)pa_to_va(root_pa);
    vaddr_t va = start;
    while (va < end) {
        uint64_t e2 = pt2[(va >> 30) & 0x1FF];
        if (!(e2 & RV_PTE_V) || (e2 & (RV_PTE_R | RV_PTE_W | RV_PTE_X))) return va;
        uint64_t *pt1 = (uint64_t *)pa_to_va(((e2 >> 10) & 0xFFFFFFFFFFFULL) << 12);
        uint64_t e1 = pt1[(va >> 21) & 0x1FF];
        if (!(e1 & RV_PTE_V) || (e1 & (RV_PTE_R | RV_PTE_W | RV_PTE_X))) return va;
        uint64_t *pt0 = (uint64_t *)pa_to_va(((e1 >> 10) & 0xFFFFFFFFFFFULL) << 12);
        uint64_t i0 = (va >> 12) & 0x1FF;
        while (i0 < 512 && va < end) {
            if ((pt0[i0] & req) != req) return va;
            i0++;
            va += PAGE_SIZE;
        }
    }
    return end;
}

int arch_mmu_map(paddr_t root_pa, vaddr_t va, paddr_t pa, uint32_t flags) {
    pte_t *pte = arch_mmu_walk(root_pa, va, true);
    if (!pte) return -1;
    *pte = arch_make_pte(pa, flags);
    arch_tlb_flush_mm_va(root_pa, va);
    return 0;
}

int arch_mmu_unmap(paddr_t root_pa, vaddr_t va, paddr_t *old_pa) {
    pte_t *pte = arch_mmu_walk(root_pa, va, false);
    if (!pte || !(*pte & (RV_PTE_V | RV_PTE_PROTNONE))) return -1;
    if (old_pa) *old_pa = arch_pte_to_pa(*pte);
    *pte = 0;
    arch_tlb_flush_mm_va(root_pa, va);
    return 0;
}

void arch_mmu_unmap_range(paddr_t root_pa, vaddr_t start, vaddr_t end) {
    if (!root_pa) return;
    vaddr_t va = PAGE_ALIGN_DOWN(start);
    end = PAGE_ALIGN_UP(end);
    if (end <= va) return;

    uint64_t *pt2 = (uint64_t *)pa_to_va(root_pa);
    vaddr_t only_va = 0;
    size_t unmapped = 0;

    while (va < end) {
        uint64_t i2 = (va >> 30) & 0x1FF;
        uint64_t e2 = pt2[i2];
        if (!(e2 & RV_PTE_V) || (e2 & (RV_PTE_R | RV_PTE_W | RV_PTE_X))) {
            vaddr_t next = ((va >> 30) + 1ULL) << 30;
            if (next <= va || next >= end) break;
            va = next;
            continue;
        }
        uint64_t *pt1 = (uint64_t *)pa_to_va(((e2 >> 10) & 0xFFFFFFFFFFFULL) << 12);
        uint64_t i1 = (va >> 21) & 0x1FF;
        uint64_t e1 = pt1[i1];
        if (!(e1 & RV_PTE_V) || (e1 & (RV_PTE_R | RV_PTE_W | RV_PTE_X))) {
            vaddr_t next = ((va >> 21) + 1ULL) << 21;
            if (next <= va || next >= end) break;
            va = next;
            continue;
        }
        uint64_t *pt0 = (uint64_t *)pa_to_va(((e1 >> 10) & 0xFFFFFFFFFFFULL) << 12);
        uint64_t i0 = (va >> 12) & 0x1FF;
        while (i0 < 512 && va < end) {
            uint64_t e0 = pt0[i0];
            if (e0 & (RV_PTE_V | RV_PTE_PROTNONE)) {
                paddr_t pa = ((e0 >> 10) & 0xFFFFFFFFFFFULL) << 12;
                pt0[i0] = 0;
                pmm_ref_dec(pa);
                if (unmapped == 0) only_va = va;
                unmapped++;
            }
            i0++;
            va += PAGE_SIZE;
        }
    }

    if (unmapped == 0) return;
    if (unmapped == 1) {
        arch_tlb_flush_mm_va(root_pa, only_va);
    } else {
        /* QEMU RISC-V executes full SoftMMU tlb_flush on every sfence.vma;
         * batching multi-page unmaps into one flush avoids N full TLB flushes. */
        arch_tlb_flush_mm(root_pa);
    }
}

int arch_mmu_clone_cow_range(paddr_t src_root, paddr_t dst_root,
                             vaddr_t start, vaddr_t end,
                             bool is_shared, bool vma_writable,
                             bool *src_modified, uint64_t *pages_shared,
                             struct vnode *shared_vn, off_t vma_file_off,
                             vaddr_t vma_start) {
    if (!src_root || !dst_root) return -1;
    vaddr_t va = PAGE_ALIGN_DOWN(start);
    end = PAGE_ALIGN_UP(end);
    if (end <= va) return 0;

    uint64_t *src_pt2 = (uint64_t *)pa_to_va(src_root);
    uint64_t *dst_pt2 = (uint64_t *)pa_to_va(dst_root);
    uint64_t shared_cnt = 0;

    while (va < end) {
        uint64_t i2 = (va >> 30) & 0x1FF;
        uint64_t se2 = src_pt2[i2];
        if (!(se2 & RV_PTE_V) || (se2 & (RV_PTE_R | RV_PTE_W | RV_PTE_X))) {
            vaddr_t next = ((va >> 30) + 1ULL) << 30;
            if (next <= va || next >= end) break;
            va = next;
            continue;
        }
        uint64_t *src_pt1 = (uint64_t *)pa_to_va(((se2 >> 10) & 0xFFFFFFFFFFFULL) << 12);
        uint64_t i1 = (va >> 21) & 0x1FF;
        uint64_t se1 = src_pt1[i1];
        if (!(se1 & RV_PTE_V) || (se1 & (RV_PTE_R | RV_PTE_W | RV_PTE_X))) {
            vaddr_t next = ((va >> 21) + 1ULL) << 21;
            if (next <= va || next >= end) break;
            va = next;
            continue;
        }
        uint64_t *src_pt0 = (uint64_t *)pa_to_va(((se1 >> 10) & 0xFFFFFFFFFFFULL) << 12);
        uint64_t *dst_pt0 = NULL;
        uint64_t i0 = (va >> 12) & 0x1FF;

        while (i0 < 512 && va < end) {
            uint64_t e0 = src_pt0[i0];
            if (e0 & (RV_PTE_V | RV_PTE_PROTNONE)) {
                if (!dst_pt0) {
                    uint64_t de2 = dst_pt2[i2];
                    uint64_t *dst_pt1;
                    if (de2 & RV_PTE_V) {
                        dst_pt1 = (uint64_t *)pa_to_va(((de2 >> 10) & 0xFFFFFFFFFFFULL) << 12);
                    } else {
                        paddr_t np1 = pmm_alloc_page();
                        if (!np1) return -1;
                        arch_zero_page(pa_to_va(np1));
                        dst_pt2[i2] = ((np1 >> 12) << 10) | RV_PTE_V;
                        dst_pt1 = (uint64_t *)pa_to_va(np1);
                    }
                    uint64_t de1 = dst_pt1[i1];
                    if (de1 & RV_PTE_V) {
                        dst_pt0 = (uint64_t *)pa_to_va(((de1 >> 10) & 0xFFFFFFFFFFFULL) << 12);
                    } else {
                        paddr_t np0 = pmm_alloc_page();
                        if (!np0) return -1;
                        arch_zero_page(pa_to_va(np0));
                        dst_pt1[i1] = ((np0 >> 12) << 10) | RV_PTE_V;
                        dst_pt0 = (uint64_t *)pa_to_va(np0);
                    }
                }
                paddr_t pa = ((e0 >> 10) & 0xFFFFFFFFFFFULL) << 12;
                pmm_ref_inc(pa);
                if (!is_shared && ((e0 & RV_PTE_W) || vma_writable)) {
                    uint64_t cow_e = (e0 & ~RV_PTE_W) | RV_PTE_COW;
                    if (!(cow_e & (RV_PTE_R | RV_PTE_X))) {
                        cow_e = (cow_e & ~(RV_PTE_V | RV_PTE_A | RV_PTE_D)) | RV_PTE_PROTNONE;
                    }
                    if (cow_e != e0) {
                        src_pt0[i0] = cow_e;
                        if (src_modified) *src_modified = true;
                    }
                    dst_pt0[i0] = cow_e;
                    shared_cnt++;
                } else {
                    dst_pt0[i0] = e0;
                    if (shared_vn) {
                        mm_shared_file_page_inc(shared_vn, vma_file_off + (off_t)(va - vma_start), pa);
                    }
                }
            }
            i0++;
            va += PAGE_SIZE;
        }
        if (__builtin_expect(g_rt_timer_earliest_ns != 0, 0)) {
            if (arch_time_ns() >= g_rt_timer_earliest_ns) {
                if (src_modified && *src_modified) {
                    arch_tlb_flush_mm(src_root);
                }
                sched_cond_resched_rt();
            }
        }
    }
    if (pages_shared) *pages_shared += shared_cnt;
    return 0;
}

size_t arch_mmu_loan_pages(paddr_t root_pa, vaddr_t va, size_t npages,
                           paddr_t *out_pas, bool *src_modified) {
    if (!root_pa || !npages || (va & (PAGE_SIZE - 1))) return 0;
    uint64_t *pt2 = (uint64_t *)pa_to_va(root_pa);
    size_t done = 0;
    bool modified = false;
    vaddr_t cur = va;
    while (done < npages) {
        uint64_t se2 = pt2[(cur >> 30) & 0x1FF];
        if (!(se2 & RV_PTE_V) || (se2 & (RV_PTE_R | RV_PTE_W | RV_PTE_X))) goto fail;
        uint64_t *pt1 = (uint64_t *)pa_to_va(((se2 >> 10) & 0xFFFFFFFFFFFULL) << 12);
        uint64_t se1 = pt1[(cur >> 21) & 0x1FF];
        if (!(se1 & RV_PTE_V) || (se1 & (RV_PTE_R | RV_PTE_W | RV_PTE_X))) goto fail;
        uint64_t *pt0 = (uint64_t *)pa_to_va(((se1 >> 10) & 0xFFFFFFFFFFFULL) << 12);
        uint64_t i0 = (cur >> 12) & 0x1FF;
        while (i0 < 512 && done < npages) {
            uint64_t e0 = pt0[i0];
            if ((e0 & (RV_PTE_V | RV_PTE_R | RV_PTE_U)) != (RV_PTE_V | RV_PTE_R | RV_PTE_U)) {
                goto fail;
            }
            if (e0 & RV_PTE_W) {
                pt0[i0] = (e0 & ~RV_PTE_W) | RV_PTE_COW;
                modified = true;
            }
            paddr_t pa = ((e0 >> 10) & 0xFFFFFFFFFFFULL) << 12;
            pmm_ref_inc(pa);
            out_pas[done++] = pa;
            i0++;
            cur += PAGE_SIZE;
        }
    }
    if (modified) {
        arch_tlb_flush_mm(root_pa);
        if (src_modified) *src_modified = true;
    }
    return done;
fail:
    if (modified) arch_tlb_flush_mm(root_pa);
    for (size_t i = 0; i < done; i++) pmm_ref_dec(out_pas[i]);
    return 0;
}

int arch_mmu_adopt_pages(paddr_t root_pa, vaddr_t va, size_t npages,
                         const paddr_t *pas, uint32_t pte_flags) {
    if (!root_pa || !npages || (va & (PAGE_SIZE - 1))) return -1;
    uint64_t *pt2 = (uint64_t *)pa_to_va(root_pa);
    /* Pass 1: ensure all L1/L0 page tables exist so Pass 2 cannot fail mid-way */
    vaddr_t cur = va;
    size_t rem = npages;
    while (rem > 0) {
        uint64_t i2 = (cur >> 30) & 0x1FF;
        uint64_t de2 = pt2[i2];
        uint64_t *pt1;
        if (de2 & RV_PTE_V) {
            if (de2 & (RV_PTE_R | RV_PTE_W | RV_PTE_X)) return -1;
            pt1 = (uint64_t *)pa_to_va(((de2 >> 10) & 0xFFFFFFFFFFFULL) << 12);
        } else {
            paddr_t np1 = pmm_alloc_page();
            if (!np1) return -1;
            arch_zero_page(pa_to_va(np1));
            pt2[i2] = ((np1 >> 12) << 10) | RV_PTE_V;
            pt1 = (uint64_t *)pa_to_va(np1);
        }
        uint64_t i1 = (cur >> 21) & 0x1FF;
        uint64_t de1 = pt1[i1];
        if (de1 & RV_PTE_V) {
            if (de1 & (RV_PTE_R | RV_PTE_W | RV_PTE_X)) return -1;
        } else {
            paddr_t np0 = pmm_alloc_page();
            if (!np0) return -1;
            arch_zero_page(pa_to_va(np0));
            pt1[i1] = ((np0 >> 12) << 10) | RV_PTE_V;
        }
        size_t span = 512 - (size_t)((cur >> 12) & 0x1FF);
        if (span > rem) span = rem;
        cur += span * PAGE_SIZE;
        rem -= span;
    }

    /* Pass 2: atomic PTE installation / identity fast-path */
    uint64_t base_flags = arch_make_pte(0, pte_flags);
    bool need_flush = false;
    cur = va;
    size_t done = 0;
    while (done < npages) {
        uint64_t de2 = pt2[(cur >> 30) & 0x1FF];
        uint64_t *pt1 = (uint64_t *)pa_to_va(((de2 >> 10) & 0xFFFFFFFFFFFULL) << 12);
        uint64_t de1 = pt1[(cur >> 21) & 0x1FF];
        uint64_t *pt0 = (uint64_t *)pa_to_va(((de1 >> 10) & 0xFFFFFFFFFFFULL) << 12);
        uint64_t i0 = (cur >> 12) & 0x1FF;
        while (i0 < 512 && done < npages) {
            paddr_t pa = pas[done++];
            uint64_t new_e = ((pa >> 12) << 10) | base_flags;
            uint64_t old_e = pt0[i0];
            if (old_e == new_e) {
                pmm_ref_dec(pa);
            } else {
                if (old_e & (RV_PTE_V | RV_PTE_PROTNONE)) {
                    pmm_ref_dec(((old_e >> 10) & 0xFFFFFFFFFFFULL) << 12);
                    need_flush = true;
                }
                pt0[i0] = new_e;
            }
            i0++;
            cur += PAGE_SIZE;
        }
    }
    if (need_flush) {
        arch_tlb_flush_mm(root_pa);
    }
    return 0;
}

void arch_fpu_activate(struct proc *p) {
    if (!p || !p->tf) return;
    cpu_local_t *cpu = cpu_this();
    if (cpu->fpu_owner == p && p->fpu_cpu == cpu->cpu_id) {
        if ((p->tf->sstatus & (3ULL << 13)) == 0) {
            p->tf->sstatus |= (2ULL << 13); /* FS = Clean */
        }
    } else {
        p->tf->sstatus &= ~(3ULL << 13); /* FS = Off */
    }
}

void arch_fpu_flush(struct proc *p) {
    if (!p) return;
    cpu_local_t *cpu = cpu_this();
    if (cpu->fpu_owner == p && p->fpu_cpu == cpu->cpu_id) {
        if (!p->tf || (p->tf->sstatus & (3ULL << 13)) == (3ULL << 13)) {
            arch_fpu_save(p->fpu_state);
            if (p->tf) {
                p->tf->sstatus = (p->tf->sstatus & ~(3ULL << 13)) | (2ULL << 13); /* Clean */
            }
        }
    }
}

void arch_fpu_drop(struct proc *p) {
    if (!p) return;
    if (p->fpu_cpu >= 0 && p->fpu_cpu < MAX_CPUS) {
        if (g_cpus[p->fpu_cpu].fpu_owner == p) {
            g_cpus[p->fpu_cpu].fpu_owner = NULL;
        }
        p->fpu_cpu = -1;
    }
    cpu_local_t *cpu = cpu_this();
    if (cpu->fpu_owner == p) {
        cpu->fpu_owner = NULL;
    }
    if (p->tf) {
        p->tf->sstatus &= ~(3ULL << 13);
    }
}

void arch_fpu_reset(void) {
    cpu_local_t *cpu = cpu_this();
    if (cpu->fpu_owner) {
        cpu->fpu_owner->fpu_cpu = -1;
        cpu->fpu_owner = NULL;
    }
}

void arch_init_user_tf(trapframe_t *tf, vaddr_t entry, vaddr_t user_sp, vaddr_t kernel_sp) {
    memset(tf, 0, sizeof(*tf));
    tf->sepc = entry;
    tf->regs[2] = user_sp;
    tf->kernel_sp = kernel_sp;
    /* SPP=0 (U-mode), SPIE=1 (bit 5), SUM=1 (bit 18), FS=Off (lazy FPU restore) */
    tf->sstatus = (1ULL << 5) | (1ULL << 18);
}

/* ==================== Trap Dispatch ==================== */

/* Verify proc_t & cpu_local_t hot-field offsets used by assembly in entry.S */
_Static_assert(offsetof(proc_t, pid) == 0, "proc_t.pid offset");
_Static_assert(offsetof(proc_t, tgid) == 4, "proc_t.tgid offset");
_Static_assert(offsetof(proc_t, ppid) == 8, "proc_t.ppid offset");
_Static_assert(offsetof(proc_t, tracer_pid) == 12, "proc_t.tracer_pid offset");
_Static_assert(offsetof(proc_t, sig_pending) == 16, "proc_t.sig_pending offset");
_Static_assert(offsetof(proc_t, has_saved_sigmask) == 24, "proc_t.has_saved_sigmask offset");
_Static_assert(offsetof(proc_t, syscall_restart) == 25, "proc_t.syscall_restart offset");
_Static_assert(offsetof(proc_t, need_resched) == 26, "proc_t.need_resched offset");
_Static_assert(offsetof(proc_t, _hot_pad) == 27, "proc_t._hot_pad offset");
_Static_assert(offsetof(cpu_local_t, current) == 0, "cpu_local_t.current offset");
_Static_assert(offsetof(cpu_local_t, kstack_top) == 8, "cpu_local_t.kstack_top offset");
_Static_assert(offsetof(cpu_local_t, uaccess_fixup_pc) == 16, "cpu_local_t.uaccess_fixup_pc offset");
_Static_assert(offsetof(cpu_local_t, scratch_sp) == 24, "cpu_local_t.scratch_sp offset");

static __attribute__((noinline)) void rv_trap_handler_slow(trapframe_t *tf, uint64_t scause) {
    bool is_irq = (scause >> 63) != 0;
    uint64_t code = scause & 0x7FFFFFFFFFFFFFFFULL;
    bool from_user = (tf->sstatus & (1ULL << 8)) == 0;

    if (from_user && g_current != NULL) {
        g_current->tf = tf;
    }

    if (is_irq) {
        if (code == 5) { /* Supervisor timer interrupt */
            g_stats.timer_irqs++;
            sched_tick(arch_time_ns());
            if (from_user && g_current && g_current->need_resched) {
                g_current->need_resched = false;
                sched_preempt();
            }
        } else if (code == 1) { /* Supervisor software interrupt (resched IPI) */
            if (from_user && g_current && g_current->need_resched) {
                g_current->need_resched = false;
                sched_preempt();
            }
        }
        if (from_user && g_current &&
            __builtin_expect(g_current->sig_pending != 0 ||
                             g_current->has_saved_sigmask ||
                             g_current->syscall_restart, 0)) {
            proc_check_signals(tf);
        }
        return;
    }

    /* Page faults: 12 = inst, 13 = load, 15 = store/AMO */
    if (code == 12 || code == 13 || code == 15) {
        bool is_exec = (code == 12);
        bool is_write = (code == 15);
        uintptr_t saved_fixup = g_uaccess_fixup_pc;
        g_uaccess_fixup_pc = 0;
        if (g_current && g_current->mm && tf->stval < USER_VA_MAX) {
            if (mm_handle_fault(g_current->mm, tf->stval, is_write, is_exec) == 0) {
                g_uaccess_fixup_pc = saved_fixup;
                if (from_user && g_current) {
                    if (__builtin_expect(g_rt_timer_earliest_ns != 0, 0)) {
                        sched_check_rt_preempt();
                    }
                    if (__builtin_expect(g_current->need_resched, 0)) {
                        g_current->need_resched = false;
                        sched_preempt();
                    }
                }
                return;
            }
        }
        if (!from_user && saved_fixup != 0 && tf->stval < USER_VA_MAX) {
            tf->sepc = saved_fixup;
            return;
        }
        if (from_user && g_current) {
            if (g_current->sig_actions[SIGSEGV].sa_handler == SIG_DFL) {
                kprintf("[RV64] SIGSEGV pid=%d (%s) scause=%lu stval=%p sepc=%p\n",
                        g_current->pid, g_current->comm, code, (void *)tf->stval, (void *)tf->sepc);
            }
            proc_send_signal_addr(g_current, SIGSEGV, 1 /* SEGV_MAPERR/ACCERR */, tf->stval);
            proc_check_signals(tf);
            return;
        }
    }

    /* Access faults during kernel uaccess copy (5 = load access, 7 = store access) */
    if (!from_user && (code == 5 || code == 7) && g_uaccess_fixup_pc != 0 && tf->stval < USER_VA_MAX) {
        tf->sepc = g_uaccess_fixup_pc;
        g_uaccess_fixup_pc = 0;
        return;
    }

    /* Boot-time ISA probe fixup (illegal instruction in S-mode with active fixup) */
    if (!from_user && code == 2 && g_uaccess_fixup_pc != 0) {
        tf->sepc = g_uaccess_fixup_pc;
        g_uaccess_fixup_pc = 0;
        return;
    }

    /* Lazy FPU activation: illegal instruction while sstatus.FS == Off */
    if (code == 2 && from_user && g_current && (tf->sstatus & (3ULL << 13)) == 0) {
        cpu_local_t *cpu = cpu_this();
        if (g_current->fpu_cpu >= 0 && g_current->fpu_cpu != cpu->cpu_id) {
            if (g_cpus[g_current->fpu_cpu].fpu_owner == g_current) {
                g_cpus[g_current->fpu_cpu].fpu_owner = NULL;
            }
        }
        if (cpu->fpu_owner && cpu->fpu_owner != g_current) {
            arch_fpu_save(cpu->fpu_owner->fpu_state);
            cpu->fpu_owner->fpu_cpu = -1;
        }
        arch_fpu_restore(g_current->fpu_state);
        cpu->fpu_owner = g_current;
        g_current->fpu_cpu = (int8_t)cpu->cpu_id;
        tf->sstatus = (tf->sstatus & ~(3ULL << 13)) | (2ULL << 13); /* FS = Clean */
        return;
    }

    if (from_user && g_current) {
        int s = (code == 2) ? SIGILL : SIGBUS;
        if (g_current->sig_actions[s].sa_handler == SIG_DFL) {
            kprintf("[RV64] User exception pid=%d (%s) scause=%lu stval=%p sepc=%p\n",
                    g_current->pid, g_current->comm, code, (void *)tf->stval, (void *)tf->sepc);
        }
        proc_send_signal_addr(g_current, s, 1, tf->stval);
        proc_check_signals(tf);
        return;
    }

    kpanic("Unhandled kernel trap on RV64 cpu=%d: scause=0x%lx stval=%p sepc=%p sp=%p",
           cpu_id(), scause, (void *)tf->stval, (void *)tf->sepc, (void *)tf->regs[2]);
}

static __attribute__((noinline)) void rv_trap_handler_smp(trapframe_t *tf, uint64_t scause) {
    bool is_irq = (scause >> 63) != 0;
    uint64_t code = scause & 0x7FFFFFFFFFFFFFFFULL;
    bool from_user = (tf->sstatus & (1ULL << 8)) == 0;
    cpu_local_t *cpu = cpu_this();

    /* Lock-free fast IPI handling (TLB shootdowns & idle wakeups) */
    if (is_irq && code == 1) {
        asm volatile("csrc sip, %0" :: "r"(1ULL << 1));
        uint32_t reasons = __atomic_exchange_n(&cpu->ipi_pending, 0U, __ATOMIC_ACQ_REL);
        if (reasons & IPI_STOP) {
            for (;;) asm volatile("wfi");
        }
        if ((reasons & IPI_TLB) || __atomic_load_n(&cpu->tlb_req, __ATOMIC_ACQUIRE) != 0U) {
            arch_tlb_service_shootdown();
        }
        if ((reasons & IPI_RESCHED) && cpu->current) {
            cpu->current->need_resched = true;
        }
        if (!from_user) {
            return;
        }
        if (!(reasons & IPI_RESCHED) &&
            !(cpu->current && (cpu->current->need_resched || cpu->current->sig_pending))) {
            return;
        }
    }

    /* Idle kernel timer interrupt (from wfi in sched_run): push timer out & return to sched_run */
    if (is_irq && code == 5 && !from_user && !cpu->klock_held && !cpu->current) {
        if (__atomic_load_n(&cpu->tlb_req, __ATOMIC_ACQUIRE) != 0U) {
            arch_tlb_service_shootdown();
        }
        uint64_t idle_ns = (g_rt_timer_earliest_ns == 0 && !sched_pm_qos_is_zero())
                         ? 1000000000ULL : 100000000ULL;
        arch_timer_set_next(idle_ns);
        cpu->next_timer_ns = arch_time_ns() + idle_ns;
        return;
    }

    bool took_klock = false;
    if (from_user || !cpu->klock_held) {
        bool is_rt_trap = (cpu->current && cpu->current->sched_priority > 0) ||
                          (is_irq && (code == 5 || code == 1) &&
                           __atomic_load_n(&g_rt_timer_earliest_ns, __ATOMIC_RELAXED) != 0ULL);
        if (__builtin_expect(is_rt_trap, 0)) {
            klock_acquire_rt();
        } else {
            klock_acquire();
        }
        took_klock = true;
    }

    if (__builtin_expect(scause == 8ULL, 1)) {
        proc_t *cur = g_current;
        if (__builtin_expect(cur != NULL, 1)) cur->tf = tf;
        tf->sepc += 4;
        syscall_dispatch(tf);
        cur = g_current;
        if (__builtin_expect(cur != NULL, 1)) {
            if (__builtin_expect(g_rt_timer_earliest_ns != 0, 0)) {
                sched_check_rt_preempt();
            }
            if (__builtin_expect(cur->sig_pending != 0 ||
                                 cur->has_saved_sigmask ||
                                 cur->syscall_restart, 0)) {
                proc_check_signals(tf);
            }
            if (__builtin_expect(cur->need_resched, 0)) {
                cur->need_resched = false;
                sched_preempt();
            }
        }
    } else {
        rv_trap_handler_slow(tf, scause);
    }

    if (took_klock) {
        klock_release();
    }
}

void rv_trap_handler(trapframe_t *tf) {
    uint64_t scause = tf->scause;
    if (__builtin_expect(g_smp_online_cpus > 1U, 0)) {
        rv_trap_handler_smp(tf, scause);
        return;
    }
    if (__builtin_expect(scause == 8ULL, 1)) {
        proc_t *cur = g_current;
        if (__builtin_expect(cur != NULL, 1)) cur->tf = tf;
        tf->sepc += 4;
        syscall_dispatch(tf);
        cur = g_current;
        if (__builtin_expect(cur != NULL, 1)) {
            if (__builtin_expect(g_rt_timer_earliest_ns != 0, 0)) {
                sched_check_rt_preempt();
            }
            if (__builtin_expect(cur->sig_pending != 0 ||
                                 cur->has_saved_sigmask ||
                                 cur->syscall_restart, 0)) {
                proc_check_signals(tf);
            }
            if (__builtin_expect(cur->need_resched, 0)) {
                cur->need_resched = false;
                sched_preempt();
            }
        }
        return;
    }
    rv_trap_handler_slow(tf, scause);
}
