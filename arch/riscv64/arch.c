#include "arch.h"
#include "console.h"
#include "mm.h"
#include "proc.h"
#include "syscall.h"
#include "string.h"
#include "stats.h"

extern char _boot_pgtbl_va[];
extern char _kernel_end[];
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

static paddr_t kernel_root_pa;
static uint64_t boot_ticks;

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
    kernel_root_pa = va_to_pa(_boot_pgtbl_va);
    boot_ticks = read_csr_time();
    /* Init NS16550A UART */
    volatile uint8_t *uart = (volatile uint8_t *)mmio_va(UART0_PA);
    uart[1] = 0x00; /* Disable UART IRQs */
    uart[3] = 0x03; /* 8N1 */
    uart[2] = 0x07; /* Enable & reset FIFO */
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

void arch_timer_set_next(uint64_t delta_ns) {
    uint64_t delta_ticks = delta_ns / 100ULL;
    if (delta_ticks < 100) delta_ticks = 100;
    uint64_t target = read_csr_time() + delta_ticks;
    sbi_call(0x54494D45ULL, 0, target, 0, 0); /* SBI TIME extension */
}

void arch_init_trap(void) {
    asm volatile("csrw stvec, %0" :: "r"((uintptr_t)rv_trap_vector));
}

void arch_init_timer(void) {
    arch_timer_set_next(TICK_INTERVAL_NS);
    /* Enable STIE (bit 5) in sie */
    uint64_t sie = (1ULL << 5);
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
    asm volatile("csrs sstatus, %0" :: "r"(1ULL << 18)); /* SUM = 1 */
}

void arch_user_access_end(void) {
    asm volatile("csrc sstatus, %0" :: "r"(1ULL << 18)); /* SUM = 0 */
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

void arch_tlb_flush_all(void) {
    asm volatile("sfence.vma zero, zero" ::: "memory");
}

void arch_tlb_flush_va(vaddr_t va) {
    asm volatile("sfence.vma %0, zero" :: "r"(va) : "memory");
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
    }
    pmm_free_page(pa);
}

void arch_pgtbl_destroy(paddr_t root_pa) {
    if (!root_pa || root_pa == kernel_root_pa) return;
    if (arch_pgtbl_current() == root_pa) {
        arch_pgtbl_switch(kernel_root_pa);
    }
    free_pgtbl_level(root_pa, 2);
}

void arch_pgtbl_switch(paddr_t root_pa) {
    if (!root_pa) root_pa = kernel_root_pa;
    uint64_t satp = (8ULL << 60) | (root_pa >> 12);
    asm volatile("csrw satp, %0\nsfence.vma zero, zero" :: "r"(satp) : "memory");
}

paddr_t arch_pgtbl_current(void) {
    uint64_t satp;
    asm volatile("csrr %0, satp" : "=r"(satp));
    return (satp & 0xFFFFFFFFFFFULL) << 12;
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
            memset(pa_to_va(np), 0, PAGE_SIZE);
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
    if (root_pa == arch_pgtbl_current()) arch_tlb_flush_va(va);
    return 0;
}

int arch_mmu_unmap(paddr_t root_pa, vaddr_t va, paddr_t *old_pa) {
    pte_t *pte = arch_mmu_walk(root_pa, va, false);
    if (!pte || !(*pte & (RV_PTE_V | RV_PTE_PROTNONE))) return -1;
    if (old_pa) *old_pa = arch_pte_to_pa(*pte);
    *pte = 0;
    if (root_pa == arch_pgtbl_current()) arch_tlb_flush_va(va);
    return 0;
}

void arch_init_user_tf(trapframe_t *tf, vaddr_t entry, vaddr_t user_sp, vaddr_t kernel_sp) {
    memset(tf, 0, sizeof(*tf));
    tf->sepc = entry;
    tf->regs[2] = user_sp;
    tf->kernel_sp = kernel_sp;
    /* SPP=0 (U-mode), SPIE=1 (bit 5), FS=Initial (1 << 13) */
    tf->sstatus = (1ULL << 5) | (1ULL << 13);
}

/* ==================== Trap Dispatch ==================== */

void rv_trap_handler(trapframe_t *tf) {
    uint64_t scause = tf->scause;
    bool is_irq = (scause >> 63) != 0;
    uint64_t code = scause & 0x7FFFFFFFFFFFFFFFULL;
    bool from_user = (tf->sstatus & (1ULL << 8)) == 0;

    if (from_user && g_current) {
        g_current->tf = tf;
    }

    if (is_irq) {
        if (code == 5) { /* Supervisor timer interrupt */
            g_stats.timer_irqs++;
            sched_tick(arch_time_ns());
            if (from_user && g_current && g_current->need_resched) {
                g_current->need_resched = false;
                sched_yield();
            }
        }
        if (from_user && g_current) {
            proc_check_signals(tf);
        }
        return;
    }

    /* Synchronous exceptions */
    if (code == 8) { /* Environment call from U-mode */
        tf->sepc += 4;
        syscall_dispatch(tf);
        if (g_current) {
            proc_check_signals(tf);
            if (g_current->need_resched) {
                g_current->need_resched = false;
                sched_yield();
            }
        }
        return;
    }

    /* Page faults: 12 = inst, 13 = load, 15 = store/AMO */
    if (code == 12 || code == 13 || code == 15) {
        bool is_exec = (code == 12);
        bool is_write = (code == 15);
        if (g_current && g_current->mm && tf->stval < USER_VA_MAX) {
            if (mm_handle_fault(g_current->mm, tf->stval, is_write, is_exec) == 0) {
                return;
            }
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

    kpanic("Unhandled kernel trap on RV64: scause=0x%lx stval=%p sepc=%p sp=%p",
           scause, (void *)tf->stval, (void *)tf->sepc, (void *)tf->regs[2]);
}
