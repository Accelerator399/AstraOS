#include "arch.h"
#include "console.h"
#include "mm.h"
#include "proc.h"
#include "syscall.h"
#include "string.h"
#include "stats.h"

extern char _kernel_end_pa[];
extern char _zero_pt_pa[];
extern void la_trap_vector(void);

#define LA_UART0_PA      0x1FE001E0ULL
#define LA_GED_POWER_PA  0x100E001CULL
#define LA_LS7A_RTC_PA   0x100D0100ULL
#define TICK_INTERVAL_NS 1000000ULL  /* 1 ms high-res tick (1000 Hz) */

/* LoongArch64 IOCSR IPI / Mail registers */
#define LA_IOCSR_IPI_STATUS  0x1000U
#define LA_IOCSR_IPI_EN      0x1004U
#define LA_IOCSR_IPI_SET     0x1008U
#define LA_IOCSR_IPI_CLEAR   0x100cU
#define LA_IOCSR_IPI_SEND    0x1040U
#define LA_IOCSR_MAIL_SEND   0x1048U

/* LoongArch64 PTE bits (for hardware LDPTE) */
#define LA_PTE_V    (1ULL << 0)
#define LA_PTE_D    (1ULL << 1)   /* Dirty / Writable (0 => PME on write!) */
#define LA_PTE_PLV0 (0ULL << 2)
#define LA_PTE_PLV3 (3ULL << 2)
#define LA_PTE_MAT_CC (1ULL << 4) /* Coherent Cached */
#define LA_PTE_P    (1ULL << 7)   /* Software Present */
#define LA_PTE_W    (1ULL << 8)   /* Software Writable */
#define LA_PTE_COW  (1ULL << 9)   /* Software Copy-on-Write */
#define LA_PTE_SH   (1ULL << 10)  /* Software Shared */
#define LA_PTE_NR   (1ULL << 61)  /* Non-Readable */
#define LA_PTE_NX   (1ULL << 62)  /* Non-Executable */

static uint64_t la_freq_hz = 100000000ULL;
static uint64_t boot_ticks = 0;

/* Hardware ASID allocation table (per-CPU; 1..la_asid_max; 0 reserved for _zero_pt_pa) */
#define LA_ASID_HT_SIZE SMP_ASID_HT_SZ
#define LA_ASID_HT_MASK (LA_ASID_HT_SIZE - 1U)
#define LA_ASID_CAP     SMP_ASID_CAP
static uint16_t la_asid_max = LA_ASID_CAP;

static inline uint32_t iocsr_read32(uint32_t reg) {
    uint32_t val;
    asm volatile("iocsrrd.w %0, %1" : "=r"(val) : "r"(reg));
    return val;
}

static inline void iocsr_write32(uint32_t val, uint32_t reg) {
    asm volatile("iocsrwr.w %0, %1" :: "r"(val), "r"(reg) : "memory");
}

static inline void iocsr_write64(uint64_t val, uint32_t reg) {
    asm volatile("iocsrwr.d %0, %1" :: "r"(val), "r"(reg) : "memory");
}

static inline uint32_t la_asid_hash(paddr_t pa) {
    uint64_t x = pa >> 12;
    x ^= x >> 11;
    return (uint32_t)(x & LA_ASID_HT_MASK);
}

static uint16_t la_asid_lookup_cpu(cpu_local_t *cpu, paddr_t pa) {
    uint32_t idx = la_asid_hash(pa);
    for (uint32_t step = 0; step < LA_ASID_HT_SIZE; step++) {
        paddr_t k = cpu->asid_pa[idx];
        if (k == pa) return cpu->asid_id[idx];
        if (k == 0) return 0;
        idx = (idx + 1U) & LA_ASID_HT_MASK;
    }
    return 0;
}

static void la_asid_insert_cpu(cpu_local_t *cpu, paddr_t pa, uint16_t id) {
    uint32_t idx = la_asid_hash(pa);
    for (uint32_t step = 0; step < LA_ASID_HT_SIZE; step++) {
        if (cpu->asid_pa[idx] == 0 || cpu->asid_pa[idx] == pa) {
            cpu->asid_pa[idx] = pa;
            cpu->asid_id[idx] = id;
            return;
        }
        idx = (idx + 1U) & LA_ASID_HT_MASK;
    }
}

static uint16_t la_asid_remove_cpu(cpu_local_t *cpu, paddr_t pa) {
    uint32_t idx = la_asid_hash(pa);
    for (uint32_t step = 0; step < LA_ASID_HT_SIZE; step++) {
        paddr_t k = cpu->asid_pa[idx];
        if (k == 0) return 0;
        if (k == pa) {
            uint16_t old_id = cpu->asid_id[idx];
            uint32_t hole = idx;
            uint32_t cur = (hole + 1U) & LA_ASID_HT_MASK;
            while (cpu->asid_pa[cur] != 0) {
                uint32_t home = la_asid_hash(cpu->asid_pa[cur]);
                if (((cur - home) & LA_ASID_HT_MASK) >= ((cur - hole) & LA_ASID_HT_MASK)) {
                    cpu->asid_pa[hole] = cpu->asid_pa[cur];
                    cpu->asid_id[hole] = cpu->asid_id[cur];
                    hole = cur;
                }
                cur = (cur + 1U) & LA_ASID_HT_MASK;
            }
            cpu->asid_pa[hole] = 0;
            cpu->asid_id[hole] = 0;
            return old_id;
        }
        idx = (idx + 1U) & LA_ASID_HT_MASK;
    }
    return 0;
}

static uint16_t la_asid_get_cpu(cpu_local_t *cpu, paddr_t root_pa) {
    uint16_t id = la_asid_lookup_cpu(cpu, root_pa);
    if (id != 0) return id;
    if (cpu->asid_next > la_asid_max) {
        asm volatile("invtlb 0x0, $zero, $zero" ::: "memory");
        memset(cpu->asid_pa, 0, sizeof(cpu->asid_pa));
        memset(cpu->asid_dirty, 0, sizeof(cpu->asid_dirty));
        cpu->asid_next = 1;
    }
    id = cpu->asid_next++;
    la_asid_insert_cpu(cpu, root_pa, id);
    return id;
}

static inline uint64_t csrrd_u64(int csr) {
    /* Use specific inline wrappers below since csrrd takes immediate */
    (void)csr;
    return 0;
}

#define CSR_READ(csr) ({ \
    uint64_t __v; \
    asm volatile("csrrd %0, " #csr : "=r"(__v)); \
    __v; \
})

#define CSR_WRITE(csr, val) do { \
    uint64_t __v = (uint64_t)(val); \
    asm volatile("csrwr %0, " #csr : "+r"(__v) :: "memory"); \
} while (0)

static inline uint64_t read_rdtime(void) {
    uint64_t val, id;
    asm volatile("rdtime.d %0, %1" : "=r"(val), "=r"(id));
    return val;
}

static inline uint32_t read_cpucfg(uint32_t word) {
    uint32_t res;
    asm volatile("cpucfg %0, %1" : "=r"(res) : "r"(word));
    return res;
}

void arch_early_init(void) {
    /* Read stable counter frequency from CPUCFG words 4 & 5 */
    uint32_t cc_freq = read_cpucfg(4);
    uint32_t cc_mul_div = read_cpucfg(5);
    uint32_t mul = cc_mul_div & 0xFFFF;
    uint32_t div = (cc_mul_div >> 16) & 0xFFFF;
    if (cc_freq && mul && div) {
        la_freq_hz = ((uint64_t)cc_freq * mul) / div;
    } else {
        la_freq_hz = 100000000ULL;
    }
    boot_ticks = read_rdtime();
    cpu_local_t *cpu = cpu_this();
    cpu->cur_pgtbl_pa = (paddr_t)(uintptr_t)_zero_pt_pa;
    cpu->cur_asid = 0;
    cpu->la_fpu_enabled = true;
    uint32_t asidbits = (uint32_t)((CSR_READ(0x18) >> 16) & 0xFFU);
    if (asidbits >= 1 && asidbits <= 10) {
        uint32_t m = (1U << asidbits) - 1U;
        la_asid_max = (uint16_t)((m > LA_ASID_CAP) ? LA_ASID_CAP : m);
    } else {
        la_asid_max = LA_ASID_CAP;
    }

    /* Init NS16550A UART */
    volatile uint8_t *uart = (volatile uint8_t *)mmio_va(LA_UART0_PA);
    uart[1] = 0x00;
    uart[3] = 0x03;
    uart[2] = 0x07;

    /* Enable LS7A RTC counter so wall-clock time is live */
    volatile uint32_t *rtc = (volatile uint32_t *)mmio_va(LA_LS7A_RTC_PA);
    rtc[0x40 / 4] |= (1U << 8) | (1U << 13); /* TOY_ENABLE | OSC_ENABLE */
}

void arch_mem_regions(paddr_t *start0, paddr_t *end0, paddr_t *start1, paddr_t *end1) {
    /* QEMU LoongArch virt -m 1024:
     * Low RAM:  0x00000000 .. 0x10000000 (256 MiB)
     * High RAM: 0x80000000 .. 0xB0000000 (768 MiB)
     * Keep low region [kernel_end, 0x0F000000) (~238 MiB) + high region [0x80000000, 0x90000000) (256 MiB)
     */
    paddr_t kend = PAGE_ALIGN_UP((paddr_t)(uintptr_t)_kernel_end_pa);
    *start0 = kend;
    *end0   = 0x0F000000ULL;
    *start1 = 0x80000000ULL;
    *end1   = 0x90000000ULL;
}

void arch_putc(char c) {
    volatile uint8_t *uart = (volatile uint8_t *)mmio_va(LA_UART0_PA);
    while ((uart[5] & 0x20) == 0) {}
    uart[0] = (uint8_t)c;
}

int arch_getc(void) {
    volatile uint8_t *uart = (volatile uint8_t *)mmio_va(LA_UART0_PA);
    if (uart[5] & 0x01) {
        return (int)uart[0];
    }
    return -1;
}

uint64_t arch_time_freq(void) {
    return la_freq_hz;
}

uint64_t arch_time_ticks(void) {
    return read_rdtime();
}

uint64_t arch_time_ns(void) {
    uint64_t dt = read_rdtime() - boot_ticks;
    if (__builtin_expect(la_freq_hz == 100000000ULL, 1)) {
        return dt * 10ULL;
    }
    /* Avoid overflow: split seconds and remainder ticks */
    uint64_t sec = dt / la_freq_hz;
    uint64_t rem = dt % la_freq_hz;
    return sec * 1000000000ULL + (rem * 1000000000ULL) / la_freq_hz;
}

static bool     g_rtc_cached = false;
static uint64_t g_rtc_base_sec = 0;
static uint64_t g_rtc_base_mono_ns = 0;
static uint64_t g_rtc_cached_sec = 0;
static uint64_t g_rtc_next_sec_ns = 0;

uint64_t arch_rtc_epoch_sec(void) {
    if (!g_rtc_cached) {
        /* LS7A TOY RTC registers (offset 0x2c = TOY_READ0, 0x30 = TOY_READ1) */
        volatile uint32_t *rtc = (volatile uint32_t *)mmio_va(LA_LS7A_RTC_PA);
        uint32_t r0 = rtc[0x2c / 4];
        uint32_t r1 = rtc[0x30 / 4];
        int sec  = (r0 >> 4)  & 0x3F;
        int min  = (r0 >> 10) & 0x3F;
        int hour = (r0 >> 16) & 0x1F;
        int day  = (r0 >> 21) & 0x1F;
        int mon  = (r0 >> 26) & 0x3F;
        int year = 1900 + (int)(r1 & 0xFF);
        g_rtc_base_mono_ns = arch_time_ns();
        if (year < 2020 || mon < 1 || mon > 12 || day < 1 || day > 31) {
            g_rtc_base_sec = 1765900000ULL + g_rtc_base_mono_ns / 1000000000ULL;
        } else {
            /* Simple Gregorian days since 1970-01-01 */
            static const int mdays[12] = {0,31,59,90,120,151,181,212,243,273,304,334};
            int y = year - 1970;
            int leaps = (year - 1969) / 4 - (year - 1901) / 100 + (year - 1601) / 400;
            if (mon > 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) leaps++;
            uint64_t days = (uint64_t)(y * 365 + leaps + mdays[mon - 1] + (day - 1));
            g_rtc_base_sec = days * 86400ULL + (uint64_t)hour * 3600ULL + (uint64_t)min * 60ULL + (uint64_t)sec;
        }
        g_rtc_cached_sec  = g_rtc_base_sec;
        g_rtc_next_sec_ns = g_rtc_base_mono_ns + 1000000000ULL;
        g_rtc_cached = true;
        return g_rtc_cached_sec;
    }
    uint64_t now_ns = arch_time_ns();
    if (now_ns < g_rtc_next_sec_ns) {
        return g_rtc_cached_sec;
    }
    uint64_t elapsed = (now_ns >= g_rtc_base_mono_ns) ? (now_ns - g_rtc_base_mono_ns) : 0;
    uint64_t elapsed_sec = elapsed / 1000000000ULL;
    g_rtc_cached_sec  = g_rtc_base_sec + elapsed_sec;
    g_rtc_next_sec_ns = g_rtc_base_mono_ns + (elapsed_sec + 1ULL) * 1000000000ULL;
    return g_rtc_cached_sec;
}

void arch_timer_set_next(uint64_t delta_ns) {
    uint64_t ticks = (__builtin_expect(la_freq_hz == 100000000ULL, 1))
                   ? (delta_ns / 10ULL)
                   : ((delta_ns / 1000ULL) * (la_freq_hz / 1000000ULL));
    if (ticks < 500) ticks = 500; /* 5 us floor at 100 MHz */
    /* One-shot timer: En=1 (bit 0), Periodic=0 (bit 1), InitVal aligned to 4 */
    uint64_t tcfg = (ticks & ~3ULL) | 1ULL;
    CSR_WRITE(0x41, tcfg); /* CSR_TCFG */
    CSR_WRITE(0x44, 1ULL); /* Clear any stale latched TI via CSR_TICLR */
}

uint32_t g_la_has_lasx = 0;
extern int la_probe_lasx(void *buf64);

void arch_init_trap(void) {
    CSR_WRITE(0xc, (uintptr_t)la_trap_vector); /* CSR_EENTRY */
    if (cpu_id() == 0) {
        /* Runtime-probe LASX (CPUCFG2 bit 7) + UAL (CPUCFG1 bit 20) safely via trap fixup */
        uint32_t cfg1 = read_cpucfg(1);
        uint32_t cfg2 = read_cpucfg(2);
        if ((cfg1 & (1U << 20)) && (cfg2 & (1U << 7))) {
            static uint8_t lasx_probe[64] __attribute__((aligned(32)));
            memset(lasx_probe, 0xAA, sizeof(lasx_probe));
            if (la_probe_lasx(lasx_probe) && lasx_probe[1] == 0 && lasx_probe[32] == 0) {
                g_la_has_lasx = 1;
            }
        }
    }
}

void arch_init_timer(void) {
    /* Enable all IOCSR IPI vectors and LIE.TI (11) | LIE.IPI (12) in ECFG (0x4) */
    iocsr_write32(0xFFFFFFFFU, LA_IOCSR_IPI_EN);
    iocsr_write32(0xFFFFFFFFU, LA_IOCSR_IPI_CLEAR);
    CSR_WRITE(0x4, (1ULL << 11) | (1ULL << 12));
    CSR_WRITE(0x44, 1ULL); /* Clear any pending timer IRQ */
    arch_timer_set_next(TICK_INTERVAL_NS);
}

/* ==================== LoongArch64 SMP & IPI HAL ==================== */

extern uint64_t _la_smp_go;
extern uint64_t _la_smp_cpu1_ptr;
extern void _la_secondary_start(void);
extern void la_cpu_idle(void);
extern char la_idle_begin[];
extern char la_idle_end[];

/* Put contended LA64 klock waiter into low-power `idle 0` with ONLY IPI (bit 12) enabled.
 * Under QEMU `-icount` RR TCG, `idle 0` immediately yields the 10 ms vCPU quantum to the
 * lock holder instead of burning millions of spin cycles! */
void arch_klock_wait_la(cpu_local_t *cpu) {
    uint64_t saved_ecfg = CSR_READ(0x4);
    CSR_WRITE(0x4, (1ULL << 12)); /* Mask Timer (bit 11); allow ONLY IPI (bit 12) */
    if (__atomic_load_n(&g_klock_word, __ATOMIC_SEQ_CST) != 0U &&
        __atomic_load_n(&cpu->tlb_req, __ATOMIC_ACQUIRE) == 0U) {
        la_cpu_idle();
    }
    CSR_WRITE(0x4, saved_ecfg);
}

bool arch_smp_boot_secondary(int cpu_idx) {
    if (cpu_idx != 1) return false;
    volatile uint64_t *ptr_va = (volatile uint64_t *)pa_to_va((paddr_t)(uintptr_t)&_la_smp_cpu1_ptr);
    volatile uint64_t *go_va  = (volatile uint64_t *)pa_to_va((paddr_t)(uintptr_t)&_la_smp_go);
    *ptr_va = (uint64_t)(uintptr_t)&g_cpus[1];
    __sync_synchronize();
    *go_va = 1ULL;
    __sync_synchronize();

    /* Wake secondary CPU via Loongson IOCSR MAIL_SEND (MBUF0) + IPI_SEND */
    uint64_t entry_pa = (uint64_t)(uintptr_t)&_la_secondary_start;
    uint64_t hi = (1ULL << 31) | ((uint64_t)cpu_idx << 16) | (1ULL << 2) | (entry_pa & 0xFFFFFFFF00000000ULL);
    uint64_t lo = (1ULL << 31) | ((uint64_t)cpu_idx << 16) | (0ULL << 2) | (entry_pa << 32);
    iocsr_write64(hi, LA_IOCSR_MAIL_SEND);
    iocsr_write64(lo, LA_IOCSR_MAIL_SEND);
    iocsr_write32((1U << 31) | ((uint32_t)cpu_idx << 16) | 0U, LA_IOCSR_IPI_SEND);
    return true;
}

void arch_smp_finish_boot(void) {
    /* Nothing to undo on LA64; secondary already cleared its own DMW2 */
}

void arch_init_secondary(int cpu_idx) {
    cpu_local_t *cpu = &g_cpus[cpu_idx];
    cpu->cur_pgtbl_pa = (paddr_t)(uintptr_t)_zero_pt_pa;
    cpu->cur_asid = 0;
    cpu->asid_next = 1;
    cpu->la_fpu_enabled = true;
    arch_init_trap();
    arch_init_timer();
}

void arch_send_ipi(int target_cpu, uint32_t reason) {
    if (target_cpu < 0 || target_cpu >= MAX_CPUS) return;
    if (!__atomic_load_n(&g_cpus[target_cpu].online, __ATOMIC_ACQUIRE)) return;
    __atomic_fetch_or(&g_cpus[target_cpu].ipi_pending, reason, __ATOMIC_ACQ_REL);
    iocsr_write32((1U << 31) | ((uint32_t)target_cpu << 16) | 0U, LA_IOCSR_IPI_SEND);
}

void arch_tlb_service_shootdown(void) {
    cpu_local_t *cpu = cpu_this();
    uint32_t req = __atomic_load_n(&cpu->tlb_req, __ATOMIC_ACQUIRE);
    if (req == TLB_REQ_NONE) return;
    paddr_t pa = cpu->tlb_req_pa;
    vaddr_t va = cpu->tlb_req_va;
    if (req == TLB_REQ_ALL) {
        asm volatile("invtlb 0x0, $zero, $zero" ::: "memory");
    } else if (req == TLB_REQ_DROP_MM) {
        paddr_t zpa = (paddr_t)(uintptr_t)_zero_pt_pa;
        if (cpu->cur_pgtbl_pa == pa) {
            cpu->cur_pgtbl_pa = zpa;
            cpu->cur_asid = 0;
            CSR_WRITE(0x18, 0ULL); /* CSR_ASID = 0 */
            CSR_WRITE(0x19, zpa);  /* CSR_PGDL = _zero_pt_pa */
        }
        asm volatile("invtlb 0x0, $zero, $zero" ::: "memory");
    } else if (req == TLB_REQ_MM) {
        uint16_t a = (pa == cpu->cur_pgtbl_pa) ? cpu->cur_asid : la_asid_lookup_cpu(cpu, pa);
        if (a != 0) {
            asm volatile("invtlb 0x4, %0, $zero" :: "r"((uint64_t)a) : "memory");
        }
    } else if (req == TLB_REQ_VA) {
        uint16_t a = (pa == cpu->cur_pgtbl_pa) ? cpu->cur_asid : la_asid_lookup_cpu(cpu, pa);
        if (a != 0) {
            asm volatile("invtlb 0x5, %0, %1" :: "r"((uint64_t)a), "r"(va) : "memory");
        }
    }
    __atomic_store_n(&cpu->tlb_req, TLB_REQ_NONE, __ATOMIC_RELEASE);
}

void arch_tlb_flush_local_all(void) {
    cpu_local_t *cpu = cpu_this();
    asm volatile("invtlb 0x0, $zero, $zero" ::: "memory");
    memset(cpu->asid_dirty, 0, sizeof(cpu->asid_dirty));
}

static inline void la_tlb_invalidate_other(uint32_t req, paddr_t root_pa, vaddr_t va) {
    if (__builtin_expect(g_smp_online_cpus <= 1U, 1)) return;
    cpu_local_t *self = cpu_this();
    cpu_local_t *other = &g_cpus[self->cpu_id ^ 1];
    if (!__atomic_load_n(&other->online, __ATOMIC_ACQUIRE)) return;
    if (req == TLB_REQ_ALL) {
        if (__atomic_load_n(&other->idle, __ATOMIC_ACQUIRE) && other->current == NULL) {
            __atomic_store_n(&other->tlb_flush_all, 1U, __ATOMIC_RELEASE);
        } else {
            smp_tlb_shootdown_other(TLB_REQ_ALL, 0, 0);
        }
        return;
    }
    if (other->cur_pgtbl_pa == root_pa) {
        if (__atomic_load_n(&other->idle, __ATOMIC_ACQUIRE) && other->current == NULL) {
            __atomic_store_n(&other->tlb_flush_all, 1U, __ATOMIC_RELEASE);
        } else {
            smp_tlb_shootdown_other(req, root_pa, va);
        }
    } else {
        uint16_t oa = la_asid_lookup_cpu(other, root_pa);
        if (oa != 0) {
            other->asid_dirty[oa] = 1;
        }
    }
}

void arch_enable_irq(void) {
    uint64_t crmd = CSR_READ(0x0);
    crmd |= (1ULL << 2); /* IE = 1 */
    CSR_WRITE(0x0, crmd);
}

void arch_disable_irq(void) {
    uint64_t crmd = CSR_READ(0x0);
    crmd &= ~(1ULL << 2); /* IE = 0 */
    CSR_WRITE(0x0, crmd);
}

bool arch_irq_enabled(void) {
    return (CSR_READ(0x0) & (1ULL << 2)) != 0;
}

void arch_user_access_begin(void) {
    /* On LoongArch64 with RPLV=0, PLV0 can access PLV3 pages directly */
}

void arch_user_access_end(void) {
}

void arch_shutdown(void) {
    volatile uint8_t *ged = (volatile uint8_t *)mmio_va(LA_GED_POWER_PA);
    *ged = 0x34; /* QEMU LoongArch virt syscon-poweroff */
    for (;;) {
        asm volatile("idle 0");
    }
}

/* ==================== 3-Level PGDL Page Table HAL ==================== */

static inline uint64_t la_pte_to_tlbelo(pte_t pte) {
    /* LA64 TLBELO: [63:61]=RPLV/NX/NR, [47:12]=PPN (PA[47:12]), [6:0]=G/MAT/PLV/D/V */
    return pte & 0xE000FFFFFFFFF07FULL;
}

void arch_tlb_flush_all(void) {
    asm volatile("invtlb 0x0, $zero, $zero" ::: "memory");
    la_tlb_invalidate_other(TLB_REQ_ALL, 0, 0);
}

void arch_tlb_flush_va(vaddr_t va) {
    cpu_local_t *cpu = cpu_this();
    asm volatile("invtlb 0x5, %0, %1" :: "r"((uint64_t)cpu->cur_asid), "r"(va) : "memory");
    la_tlb_invalidate_other(TLB_REQ_VA, cpu->cur_pgtbl_pa, va);
}

void arch_tlb_flush_mm(paddr_t root_pa) {
    paddr_t zpa = (paddr_t)(uintptr_t)_zero_pt_pa;
    if (!root_pa) {
        arch_tlb_flush_all();
        return;
    }
    cpu_local_t *cpu = cpu_this();
    uint16_t a = (root_pa == cpu->cur_pgtbl_pa) ? cpu->cur_asid : la_asid_lookup_cpu(cpu, root_pa);
    if (a != 0 || root_pa == zpa) {
        asm volatile("invtlb 0x4, %0, $zero" :: "r"((uint64_t)a) : "memory");
    }
    la_tlb_invalidate_other(TLB_REQ_MM, root_pa, 0);
}

void arch_tlb_flush_mm_va(paddr_t root_pa, vaddr_t va) {
    cpu_local_t *cpu = cpu_this();
    if (root_pa == cpu->cur_pgtbl_pa) {
        arch_tlb_flush_va(va);
        return;
    }
    uint16_t a = la_asid_lookup_cpu(cpu, root_pa);
    if (a != 0) {
        asm volatile("invtlb 0x5, %0, %1" :: "r"((uint64_t)a), "r"(va) : "memory");
    }
    la_tlb_invalidate_other(TLB_REQ_VA, root_pa, va);
}

/* Local-only TLB update for demand faults / RO->RW in-place upgrades / spurious faults.
 * Cross-CPU shootdowns are NOT required for permission upgrades or invalid->valid fills
 * (peer CPUs with a stale invalid/RO entry simply trap and refresh locally). */
void arch_tlb_update_va(paddr_t root_pa, vaddr_t va, pte_t even_pte, pte_t odd_pte) {
    cpu_local_t *cpu = cpu_this();
    if (root_pa != cpu->cur_pgtbl_pa) {
        uint16_t a = la_asid_lookup_cpu(cpu, root_pa);
        if (a != 0) {
            asm volatile("invtlb 0x5, %0, %1" :: "r"((uint64_t)a), "r"(va) : "memory");
        }
        return;
    }
    CSR_WRITE(0x11, va & ~0x1FFFULL); /* CSR_TLBEHI */
    asm volatile("tlbsrch" ::: "memory");
    uint64_t idx = CSR_READ(0x10);    /* CSR_TLBIDX */
    if (!(idx & (1ULL << 31))) {
        asm volatile("tlbrd" ::: "memory");
        uint64_t old_lo = (va & 0x1000ULL) ? CSR_READ(0x13) : CSR_READ(0x12);
        if (old_lo & LA_PTE_V) {
            asm volatile("invtlb 0x5, %0, %1" :: "r"((uint64_t)cpu->cur_asid), "r"(va) : "memory");
        } else {
            CSR_WRITE(0x12, la_pte_to_tlbelo(even_pte)); /* CSR_TLBELO0 */
            CSR_WRITE(0x13, la_pte_to_tlbelo(odd_pte));  /* CSR_TLBELO1 */
            CSR_WRITE(0x10, (idx & 0xFFFFULL) | (12ULL << 24)); /* PS=12, NE=0 -> E=1 */
            asm volatile("tlbwr" ::: "memory");
        }
    }
}

void arch_icache_flush(void) {
    asm volatile("ibar 0" ::: "memory");
}

paddr_t arch_pgtbl_create(void) {
    paddr_t pa = pmm_alloc_page();
    if (!pa) return 0;
    arch_zero_page(pa_to_va(pa));
    return pa;
}

static void free_pgtbl_level(paddr_t pa, int level) {
    uint64_t *pt = (uint64_t *)pa_to_va(pa);
    for (int i = 0; i < 512; i++) {
        uint64_t e = pt[i];
        if (!e) continue;
        if (level == 0) {
            if (e & LA_PTE_P) {
                paddr_t leaf_pa = e & 0x0000FFFFFFFFF000ULL;
                pmm_ref_dec(leaf_pa);
            }
        } else {
            free_pgtbl_level((paddr_t)e, level - 1);
            if (level == 1) sched_cond_resched_rt();
        }
        pt[i] = 0;
    }
    pmm_free_page(pa);
}

void arch_pgtbl_destroy(paddr_t root_pa) {
    paddr_t zpa = (paddr_t)(uintptr_t)_zero_pt_pa;
    if (!root_pa || root_pa == zpa) return;
    cpu_local_t *cpu = cpu_this();
    if (cpu->cur_pgtbl_pa == root_pa) {
        arch_pgtbl_switch(zpa);
    }
    uint16_t old_asid = la_asid_remove_cpu(cpu, root_pa);
    if (old_asid != 0) {
        asm volatile("invtlb 0x4, %0, $zero" :: "r"((uint64_t)old_asid) : "memory");
    }
    if (__builtin_expect(g_smp_online_cpus > 1U, 0)) {
        cpu_local_t *other = &g_cpus[cpu->cpu_id ^ 1];
        if (__atomic_load_n(&other->online, __ATOMIC_ACQUIRE)) {
            uint16_t oa = la_asid_remove_cpu(other, root_pa);
            if (other->cur_pgtbl_pa == root_pa) {
                smp_tlb_shootdown_other(TLB_REQ_DROP_MM, root_pa, 0);
            } else if (oa != 0) {
                other->asid_dirty[oa] = 1;
            }
        }
    }
    free_pgtbl_level(root_pa, 2);
}

void arch_pgtbl_switch(paddr_t root_pa) {
    paddr_t zpa = (paddr_t)(uintptr_t)_zero_pt_pa;
    if (!root_pa) root_pa = zpa;
    cpu_local_t *cpu = cpu_this();
    uint16_t asid = (root_pa == zpa) ? 0 : la_asid_get_cpu(cpu, root_pa);
    if (asid != 0 && cpu->asid_dirty[asid]) {
        cpu->asid_dirty[asid] = 0;
        asm volatile("invtlb 0x4, %0, $zero" :: "r"((uint64_t)asid) : "memory");
    }
    if (root_pa == cpu->cur_pgtbl_pa && asid == cpu->cur_asid) return;
    cpu->cur_pgtbl_pa = root_pa;
    cpu->cur_asid = asid;
    CSR_WRITE(0x18, (uint64_t)asid); /* CSR_ASID */
    CSR_WRITE(0x19, root_pa);        /* CSR_PGDL */
}

paddr_t arch_pgtbl_current(void) {
    return cpu_this()->cur_pgtbl_pa;
}

bool arch_pte_is_valid(pte_t pte) {
    return (pte & LA_PTE_P) != 0;
}

paddr_t arch_pte_to_pa(pte_t pte) {
    return pte & 0x0000FFFFFFFFF000ULL;
}

uint32_t arch_pte_to_flags(pte_t pte) {
    uint32_t f = 0;
    if (!(pte & LA_PTE_NR)) f |= PTE_FLAG_R;
    if (pte & LA_PTE_D)     f |= PTE_FLAG_W;
    if (!(pte & LA_PTE_NX)) f |= PTE_FLAG_X;
    if ((pte & LA_PTE_PLV3) == LA_PTE_PLV3) f |= PTE_FLAG_U;
    if (pte & LA_PTE_COW)   f |= PTE_FLAG_COW;
    if (pte & LA_PTE_SH)    f |= PTE_FLAG_SHARED;
    return f;
}

pte_t arch_make_pte(paddr_t pa, uint32_t flags) {
    uint64_t pte = (pa & 0x0000FFFFFFFFF000ULL) | LA_PTE_P | LA_PTE_MAT_CC;
    if (flags & (PTE_FLAG_R | PTE_FLAG_W | PTE_FLAG_X)) pte |= LA_PTE_V;
    if (flags & PTE_FLAG_U)  pte |= LA_PTE_PLV3;
    if (flags & PTE_FLAG_W)  pte |= LA_PTE_D | LA_PTE_W;
    if (!(flags & PTE_FLAG_R)) pte |= LA_PTE_NR;
    if (!(flags & PTE_FLAG_X)) pte |= LA_PTE_NX;
    if (flags & PTE_FLAG_COW)    pte |= LA_PTE_COW;
    if (flags & PTE_FLAG_SHARED) pte |= LA_PTE_SH;
    return pte;
}

pte_t *arch_mmu_walk(paddr_t root_pa, vaddr_t va, bool alloc) {
    uint64_t *pt = (uint64_t *)pa_to_va(root_pa);
    for (int level = 2; level > 0; level--) {
        uint64_t idx = (va >> (12 + 9 * level)) & 0x1FF;
        uint64_t e = pt[idx];
        if (e) {
            pt = (uint64_t *)pa_to_va((paddr_t)e);
        } else {
            if (!alloc) return NULL;
            paddr_t np = pmm_alloc_page();
            if (!np) return NULL;
            arch_zero_page(pa_to_va(np));
            pt[idx] = (uint64_t)np; /* Physical address for hardware lddir */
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
        if (!e2) {
            vaddr_t next = ((va >> 30) + 1ULL) << 30;
            if (next <= va || next >= end) return end;
            va = next;
            continue;
        }
        uint64_t *pt1 = (uint64_t *)pa_to_va((paddr_t)e2);
        uint64_t i1 = (va >> 21) & 0x1FF;
        uint64_t e1 = pt1[i1];
        if (!e1) {
            vaddr_t next = ((va >> 21) + 1ULL) << 21;
            if (next <= va || next >= end) return end;
            va = next;
            continue;
        }
        uint64_t *pt0 = (uint64_t *)pa_to_va((paddr_t)e1);
        uint64_t i0 = (va >> 12) & 0x1FF;
        while (i0 < 512 && va < end) {
            if (pt0[i0] & LA_PTE_P) return va;
            i0++;
            va += PAGE_SIZE;
        }
    }
    return end;
}

vaddr_t arch_mmu_check_user_range(paddr_t root_pa, vaddr_t start, vaddr_t end, bool need_write) {
    uint64_t mask = need_write ? (LA_PTE_P | LA_PTE_D) : (LA_PTE_P | LA_PTE_NR);
    uint64_t want = need_write ? (LA_PTE_P | LA_PTE_D) : LA_PTE_P;
    uint64_t *pt2 = (uint64_t *)pa_to_va(root_pa);
    vaddr_t va = start;
    while (va < end) {
        uint64_t e2 = pt2[(va >> 30) & 0x1FF];
        if (!e2) return va;
        uint64_t *pt1 = (uint64_t *)pa_to_va((paddr_t)e2);
        uint64_t e1 = pt1[(va >> 21) & 0x1FF];
        if (!e1) return va;
        uint64_t *pt0 = (uint64_t *)pa_to_va((paddr_t)e1);
        uint64_t i0 = (va >> 12) & 0x1FF;
        while (i0 < 512 && va < end) {
            if ((pt0[i0] & mask) != want) return va;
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
    if (!pte || !(*pte & LA_PTE_P)) return -1;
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
        if (!e2) {
            vaddr_t next = ((va >> 30) + 1ULL) << 30;
            if (next <= va || next >= end) break;
            va = next;
            continue;
        }
        uint64_t *pt1 = (uint64_t *)pa_to_va((paddr_t)e2);
        uint64_t i1 = (va >> 21) & 0x1FF;
        uint64_t e1 = pt1[i1];
        if (!e1) {
            vaddr_t next = ((va >> 21) + 1ULL) << 21;
            if (next <= va || next >= end) break;
            va = next;
            continue;
        }
        uint64_t *pt0 = (uint64_t *)pa_to_va((paddr_t)e1);
        uint64_t i0 = (va >> 12) & 0x1FF;
        while (i0 < 512 && va < end) {
            uint64_t e0 = pt0[i0];
            if (e0 & LA_PTE_P) {
                paddr_t pa = e0 & 0x0000FFFFFFFFF000ULL;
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
        /* Single ASID flush avoids repeated QEMU SoftMMU flushes on multi-page unmap */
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
        if (!se2) {
            vaddr_t next = ((va >> 30) + 1ULL) << 30;
            if (next <= va || next >= end) break;
            va = next;
            continue;
        }
        uint64_t *src_pt1 = (uint64_t *)pa_to_va((paddr_t)se2);
        uint64_t i1 = (va >> 21) & 0x1FF;
        uint64_t se1 = src_pt1[i1];
        if (!se1) {
            vaddr_t next = ((va >> 21) + 1ULL) << 21;
            if (next <= va || next >= end) break;
            va = next;
            continue;
        }
        uint64_t *src_pt0 = (uint64_t *)pa_to_va((paddr_t)se1);
        uint64_t *dst_pt0 = NULL;
        uint64_t i0 = (va >> 12) & 0x1FF;

        while (i0 < 512 && va < end) {
            uint64_t e0 = src_pt0[i0];
            if (e0 & LA_PTE_P) {
                if (!dst_pt0) {
                    uint64_t de2 = dst_pt2[i2];
                    uint64_t *dst_pt1;
                    if (de2) {
                        dst_pt1 = (uint64_t *)pa_to_va((paddr_t)de2);
                    } else {
                        paddr_t np1 = pmm_alloc_page();
                        if (!np1) return -1;
                        arch_zero_page(pa_to_va(np1));
                        dst_pt2[i2] = (uint64_t)np1;
                        dst_pt1 = (uint64_t *)pa_to_va(np1);
                    }
                    uint64_t de1 = dst_pt1[i1];
                    if (de1) {
                        dst_pt0 = (uint64_t *)pa_to_va((paddr_t)de1);
                    } else {
                        paddr_t np0 = pmm_alloc_page();
                        if (!np0) return -1;
                        arch_zero_page(pa_to_va(np0));
                        dst_pt1[i1] = (uint64_t)np0;
                        dst_pt0 = (uint64_t *)pa_to_va(np0);
                    }
                }
                paddr_t pa = e0 & 0x0000FFFFFFFFF000ULL;
                pmm_ref_inc(pa);
                if (!is_shared && ((e0 & LA_PTE_D) || vma_writable)) {
                    uint64_t cow_e = (e0 & ~(LA_PTE_D | LA_PTE_W)) | LA_PTE_COW;
                    if ((cow_e & (LA_PTE_NR | LA_PTE_NX)) == (LA_PTE_NR | LA_PTE_NX)) {
                        cow_e &= ~LA_PTE_V;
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
        if (!se2) goto fail;
        uint64_t *pt1 = (uint64_t *)pa_to_va((paddr_t)se2);
        uint64_t se1 = pt1[(cur >> 21) & 0x1FF];
        if (!se1) goto fail;
        uint64_t *pt0 = (uint64_t *)pa_to_va((paddr_t)se1);
        uint64_t i0 = (cur >> 12) & 0x1FF;
        while (i0 < 512 && done < npages) {
            uint64_t e0 = pt0[i0];
            if ((e0 & (LA_PTE_P | LA_PTE_V | LA_PTE_PLV3)) != (LA_PTE_P | LA_PTE_V | LA_PTE_PLV3) ||
                (e0 & LA_PTE_NR)) {
                goto fail;
            }
            if (e0 & (LA_PTE_D | LA_PTE_W)) {
                pt0[i0] = (e0 & ~(LA_PTE_D | LA_PTE_W)) | LA_PTE_COW;
                modified = true;
            }
            paddr_t pa = e0 & 0x0000FFFFFFFFF000ULL;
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
        if (de2) {
            pt1 = (uint64_t *)pa_to_va((paddr_t)de2);
        } else {
            paddr_t np1 = pmm_alloc_page();
            if (!np1) return -1;
            arch_zero_page(pa_to_va(np1));
            pt2[i2] = (uint64_t)np1;
            pt1 = (uint64_t *)pa_to_va(np1);
        }
        uint64_t i1 = (cur >> 21) & 0x1FF;
        if (!pt1[i1]) {
            paddr_t np0 = pmm_alloc_page();
            if (!np0) return -1;
            arch_zero_page(pa_to_va(np0));
            pt1[i1] = (uint64_t)np0;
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
        uint64_t *pt1 = (uint64_t *)pa_to_va((paddr_t)pt2[(cur >> 30) & 0x1FF]);
        uint64_t *pt0 = (uint64_t *)pa_to_va((paddr_t)pt1[(cur >> 21) & 0x1FF]);
        uint64_t i0 = (cur >> 12) & 0x1FF;
        while (i0 < 512 && done < npages) {
            paddr_t pa = pas[done++];
            uint64_t new_e = (pa & 0x0000FFFFFFFFF000ULL) | base_flags;
            uint64_t old_e = pt0[i0];
            if (old_e == new_e) {
                pmm_ref_dec(pa);
            } else {
                if (old_e & LA_PTE_P) {
                    pmm_ref_dec(old_e & 0x0000FFFFFFFFF000ULL);
                }
                pt0[i0] = new_e;
                need_flush = true;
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
    cpu_local_t *cpu = cpu_this();
    bool want = (p != NULL && cpu->fpu_owner == p && p->fpu_cpu == cpu->cpu_id);
    if (want != cpu->la_fpu_enabled) {
        CSR_WRITE(0x2, want ? 1ULL : 0ULL); /* CSR_EUEN.FPE */
        cpu->la_fpu_enabled = want;
    }
}

void arch_fpu_flush(struct proc *p) {
    cpu_local_t *cpu = cpu_this();
    if (p && cpu->fpu_owner == p && p->fpu_cpu == cpu->cpu_id) {
        arch_fpu_save(p->fpu_state);
        cpu->fpu_owner = NULL;
        p->fpu_cpu = -1;
        CSR_WRITE(0x2, 0ULL);
        cpu->la_fpu_enabled = false;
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
        if (cpu->la_fpu_enabled) {
            CSR_WRITE(0x2, 0ULL);
            cpu->la_fpu_enabled = false;
        }
    }
}

void arch_fpu_reset(void) {
    cpu_local_t *cpu = cpu_this();
    if (cpu->fpu_owner) {
        cpu->fpu_owner->fpu_cpu = -1;
        cpu->fpu_owner = NULL;
    }
    CSR_WRITE(0x2, 0ULL);
    cpu->la_fpu_enabled = false;
}

void arch_init_user_tf(trapframe_t *tf, vaddr_t entry, vaddr_t user_sp, vaddr_t kernel_sp) {
    memset(tf, 0, sizeof(*tf));
    tf->era = entry;
    tf->regs[3] = user_sp;
    tf->kernel_sp = kernel_sp;
    /* PRMD: PPLV=3 (user), PIE=1 (interrupts enabled) => 0x7 */
    tf->prmd = 0x7ULL;
}

/* ==================== Trap Dispatch ==================== */

/* Verify proc_t hot-field offsets used by assembly leaf-syscall shortcut in entry.S */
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

static __attribute__((noinline)) void la_trap_handler_slow(trapframe_t *tf, uint64_t estat, uint32_t ecode) {
    bool from_user = (tf->prmd & 0x3) == 3;
    if (from_user && g_current != NULL) {
        g_current->tf = tf;
    }

    if (ecode == 0) {
        /* Interrupt */
        if (estat & (1ULL << 11)) { /* Timer interrupt */
            CSR_WRITE(0x44, 1ULL); /* Clear TI via CSR_TICLR */
            if (!from_user &&
                tf->era >= (uintptr_t)la_idle_begin && tf->era < (uintptr_t)la_idle_end) {
                tf->era = (uintptr_t)la_idle_end;
            }
            g_stats.timer_irqs++;
            sched_tick(arch_time_ns());
            if (from_user && g_current && g_current->need_resched) {
                g_current->need_resched = false;
                sched_preempt();
            }
        }
        if (estat & (1ULL << 12)) { /* Resched IPI */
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

    /* Lazy FPU activation: FPD (0xF = Floating-Point instruction Disabled) */
    if (ecode == 0xF && from_user && g_current) {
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
        cpu->la_fpu_enabled = true;
        return;
    }

    /* Page faults:
     * 0x1 = PIL (load invalid), 0x2 = PIS (store invalid), 0x3 = PIF (fetch invalid)
     * 0x4 = PME (page modify exception -> CoW!), 0x5 = PNR, 0x6 = PNX, 0x7 = PPI
     */
    if (ecode >= 1 && ecode <= 7) {
        bool is_write = (ecode == 2 || ecode == 4);
        bool is_exec  = (ecode == 3 || ecode == 6);
        uintptr_t saved_fixup = g_uaccess_fixup_pc;
        g_uaccess_fixup_pc = 0;
        if (g_current && g_current->mm && tf->badv < USER_VA_MAX) {
            if (mm_handle_fault(g_current->mm, tf->badv, is_write, is_exec) == 0) {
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
        if (!from_user && saved_fixup != 0 && tf->badv < USER_VA_MAX) {
            tf->era = saved_fixup;
            return;
        }
        if (from_user && g_current) {
            if (g_current->sig_actions[SIGSEGV].sa_handler == SIG_DFL) {
                kprintf("[LA64] SIGSEGV pid=%d (%s) ecode=0x%x badv=%p era=%p ra=%p sp=%p\n",
                        g_current->pid, g_current->comm, ecode, (void *)tf->badv, (void *)tf->era,
                        (void *)tf->regs[1], (void *)tf->regs[3]);
            }
            proc_send_signal_addr(g_current, SIGSEGV, 1, tf->badv);
            proc_check_signals(tf);
            return;
        }
    }

    /* Address error during kernel uaccess copy (0x8 = ADEF/ADEM) */
    if (!from_user && ecode == 8 && g_uaccess_fixup_pc != 0 && tf->badv < USER_VA_MAX) {
        tf->era = g_uaccess_fixup_pc;
        g_uaccess_fixup_pc = 0;
        return;
    }

    /* Boot-time ISA probe fixup (INE=0xD, FPD=0xF, SXD=0x10, ASXD=0x11, ALE=0x9) */
    if (!from_user && g_uaccess_fixup_pc != 0 &&
        (ecode == 0x9 || ecode == 0xD || ecode == 0xF || ecode == 0x10 || ecode == 0x11)) {
        tf->era = g_uaccess_fixup_pc;
        g_uaccess_fixup_pc = 0;
        return;
    }

    if (from_user && g_current) {
        int s = (ecode == 0xD) ? SIGILL : SIGBUS;
        if (g_current->sig_actions[s].sa_handler == SIG_DFL) {
            kprintf("[LA64] User exception pid=%d (%s) ecode=0x%x badv=%p era=%p\n",
                    g_current->pid, g_current->comm, ecode, (void *)tf->badv, (void *)tf->era);
        }
        proc_send_signal_addr(g_current, s, 1, tf->badv);
        proc_check_signals(tf);
        return;
    }

    kpanic("Unhandled kernel trap on LA64 cpu=%d: ecode=0x%x estat=0x%lx badv=%p era=%p sp=%p",
           cpu_id(), ecode, estat, (void *)tf->badv, (void *)tf->era, (void *)tf->regs[3]);
}

static __attribute__((noinline)) void la_trap_handler_smp(trapframe_t *tf, uint64_t estat, uint32_t ecode) {
    bool from_user = (tf->prmd & 0x3) == 3;
    cpu_local_t *cpu = cpu_this();

    /* Lock-free fast IPI handling (TLB shootdowns, klock wakeups, & idle wakeups) */
    if (ecode == 0) {
        uint64_t active_irqs = estat & CSR_READ(0x4);
        if (active_irqs & (1ULL << 12)) {
            uint32_t ipi_st = iocsr_read32(LA_IOCSR_IPI_STATUS);
            if (ipi_st) {
                iocsr_write32(ipi_st, LA_IOCSR_IPI_CLEAR);
            }
            uint32_t reasons = __atomic_exchange_n(&cpu->ipi_pending, 0U, __ATOMIC_ACQ_REL);
            if (reasons & IPI_STOP) {
                for (;;) asm volatile("idle 0");
            }
            if ((reasons & IPI_TLB) || __atomic_load_n(&cpu->tlb_req, __ATOMIC_ACQUIRE) != 0U) {
                arch_tlb_service_shootdown();
            }
            if ((reasons & IPI_RESCHED) && cpu->current) {
                cpu->current->need_resched = true;
            }
            /* If no enabled timer interrupt is also pending, check if we can skip g_klock */
            if (!(active_irqs & (1ULL << 11))) {
                if (!from_user) {
                    if (!cpu->klock_held &&
                        tf->era >= (uintptr_t)la_idle_begin && tf->era < (uintptr_t)la_idle_end) {
                        tf->era = (uintptr_t)la_idle_end;
                    }
                    return;
                }
                if (!(reasons & IPI_RESCHED) &&
                    !(cpu->current && (cpu->current->need_resched || cpu->current->sig_pending))) {
                    return;
                }
            }
        }

        /* Idle kernel timer interrupt (from la_cpu_idle in sched_run): push timer out & exit idle */
        if ((active_irqs & (1ULL << 11)) && !from_user && !cpu->klock_held && !cpu->current) {
            CSR_WRITE(0x44, 1ULL);
            uint64_t idle_ns = (g_rt_timer_earliest_ns == 0 && !sched_pm_qos_is_zero())
                             ? 1000000000ULL : 100000000ULL;
            arch_timer_set_next(idle_ns);
            cpu->next_timer_ns = arch_time_ns() + idle_ns;
            if (tf->era >= (uintptr_t)la_idle_begin && tf->era < (uintptr_t)la_idle_end) {
                tf->era = (uintptr_t)la_idle_end;
            }
            return;
        }
        /* Mask out disabled IRQ bits before entering locked handler */
        estat = (estat & ~0x1FFFULL) | (active_irqs & 0x1FFFULL);
    }

    bool took_klock = false;
    if (from_user || !cpu->klock_held) {
        bool is_rt_trap = (cpu->current && cpu->current->sched_priority > 0) ||
                          (ecode == 0 && (estat & ((1ULL << 11) | (1ULL << 12))) &&
                           __atomic_load_n(&g_rt_timer_earliest_ns, __ATOMIC_RELAXED) != 0ULL);
        if (__builtin_expect(is_rt_trap, 0)) {
            klock_acquire_rt();
        } else {
            klock_acquire();
        }
        took_klock = true;
    }

    if (__builtin_expect(ecode == 0xB, 1)) {
        proc_t *cur = g_current;
        if (__builtin_expect(cur != NULL, 1)) cur->tf = tf;
        tf->era += 4;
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
        la_trap_handler_slow(tf, estat, ecode);
    }

    if (took_klock) {
        klock_release();
    }
}

void la_trap_handler(trapframe_t *tf) {
    uint64_t estat = tf->estat;
    uint32_t ecode = (uint32_t)((estat >> 16) & 0x3F);
    if (__builtin_expect(g_smp_online_cpus > 1U, 0)) {
        la_trap_handler_smp(tf, estat, ecode);
        return;
    }
    if (__builtin_expect(ecode == 0xB, 1)) {
        proc_t *cur = g_current;
        if (__builtin_expect(cur != NULL, 1)) cur->tf = tf;
        tf->era += 4;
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
    la_trap_handler_slow(tf, estat, ecode);
}
