#ifndef ASTRA_ARCH_H
#define ASTRA_ARCH_H

#include "types.h"

/*
 * Unified Dual-Architecture Hardware Abstraction Layer (HAL)
 * Supported architectures: RISC-V64 (Sv39 + OpenSBI) & LoongArch64 (3-level PGDL + DMW)
 */

#if defined(ARCH_RISCV64)
#define ARCH_NAME       "riscv64"
#define KERNEL_VBASE    0xFFFFFFC000000000ULL
#define MMIO_VBASE      0xFFFFFFC000000000ULL
#define USER_VA_MAX     0x0000003FFFFFF000ULL
#define USER_SIGTRAMP_VA 0x0000003FFFFFF000ULL
#define USER_STACK_TOP  0x0000003FFFF00000ULL
#define USER_MMAP_BASE  0x0000002000000000ULL
#define USER_INTERP_BASE 0x0000001800000000ULL
#define USER_PIE_BASE   0x0000000001000000ULL
#elif defined(ARCH_LOONGARCH64)
#define ARCH_NAME       "loongarch64"
#define KERNEL_VBASE    0x9000000000000000ULL
#define MMIO_VBASE      0x8000000000000000ULL
#define USER_VA_MAX     0x0000003FFFFFF000ULL
#define USER_SIGTRAMP_VA 0x0000003FFFFFF000ULL
#define USER_STACK_TOP  0x0000003FFFF00000ULL
#define USER_MMAP_BASE  0x0000002000000000ULL
#define USER_INTERP_BASE 0x0000001800000000ULL
#define USER_PIE_BASE   0x0000000001000000ULL
#else
#error "Must define ARCH_RISCV64 or ARCH_LOONGARCH64"
#endif

static inline void *pa_to_va(paddr_t pa) {
    return (void *)(KERNEL_VBASE | pa);
}

static inline paddr_t va_to_pa(const void *va) {
    return ((uint64_t)va) & ~KERNEL_VBASE;
}

static inline volatile void *mmio_va(paddr_t pa) {
    return (volatile void *)(MMIO_VBASE | pa);
}

/* Generic PTE protection flags (architecture-independent) */
#define PTE_FLAG_R      (1U << 0)
#define PTE_FLAG_W      (1U << 1)
#define PTE_FLAG_X      (1U << 2)
#define PTE_FLAG_U      (1U << 3)
#define PTE_FLAG_COW    (1U << 4)  /* Copy-on-Write software bit */
#define PTE_FLAG_SHARED (1U << 5)

/* Architecture-specific trapframe saved on kernel stack upon trap/syscall */
typedef struct trapframe {
#if defined(ARCH_RISCV64)
    uint64_t regs[32];  /* x0..x31 (regs[0] unused, regs[1]=ra, regs[2]=sp, regs[4]=tp, regs[10..17]=a0..a7) */
    uint64_t sepc;
    uint64_t sstatus;
    uint64_t scause;
    uint64_t stval;
    uint64_t kernel_sp;
#elif defined(ARCH_LOONGARCH64)
    uint64_t regs[32];  /* r0..r31 (regs[1]=ra, regs[2]=tp, regs[3]=sp, regs[4..11]=a0..a7) */
    uint64_t era;
    uint64_t prmd;
    uint64_t estat;
    uint64_t badv;
    uint64_t kernel_sp;
#endif
} trapframe_t;

/* Architecture-specific callee-saved kernel context for context switch */
typedef struct context {
#if defined(ARCH_RISCV64)
    uint64_t ra;
    uint64_t sp;
    uint64_t s[12];     /* s0..s11 */
#elif defined(ARCH_LOONGARCH64)
    uint64_t ra;
    uint64_t sp;
    uint64_t fp;        /* r22 */
    uint64_t s[9];      /* s0..s8 (r23..r31) */
#endif
} context_t;

/* Portable trapframe accessors */
#if defined(ARCH_RISCV64)
static inline uint64_t tf_get_pc(const trapframe_t *tf) { return tf->sepc; }
static inline void     tf_set_pc(trapframe_t *tf, uint64_t pc) { tf->sepc = pc; }
static inline uint64_t tf_get_sp(const trapframe_t *tf) { return tf->regs[2]; }
static inline void     tf_set_sp(trapframe_t *tf, uint64_t sp) { tf->regs[2] = sp; }
static inline uint64_t tf_get_tp(const trapframe_t *tf) { return tf->regs[4]; }
static inline void     tf_set_tp(trapframe_t *tf, uint64_t tp) { tf->regs[4] = tp; }
static inline uint64_t tf_get_ret(const trapframe_t *tf) { return tf->regs[10]; }
static inline void     tf_set_ret(trapframe_t *tf, uint64_t v) { tf->regs[10] = v; }
static inline uint64_t tf_get_arg(const trapframe_t *tf, int i) { return tf->regs[10 + i]; }
static inline void     tf_set_arg(trapframe_t *tf, int i, uint64_t v) { tf->regs[10 + i] = v; }
static inline uint64_t tf_get_sysno(const trapframe_t *tf) { return tf->regs[17]; }
static inline uint64_t tf_get_ra(const trapframe_t *tf) { return tf->regs[1]; }
static inline void     tf_set_ra(trapframe_t *tf, uint64_t ra) { tf->regs[1] = ra; }
#elif defined(ARCH_LOONGARCH64)
static inline uint64_t tf_get_pc(const trapframe_t *tf) { return tf->era; }
static inline void     tf_set_pc(trapframe_t *tf, uint64_t pc) { tf->era = pc; }
static inline uint64_t tf_get_sp(const trapframe_t *tf) { return tf->regs[3]; }
static inline void     tf_set_sp(trapframe_t *tf, uint64_t sp) { tf->regs[3] = sp; }
static inline uint64_t tf_get_tp(const trapframe_t *tf) { return tf->regs[2]; }
static inline void     tf_set_tp(trapframe_t *tf, uint64_t tp) { tf->regs[2] = tp; }
static inline uint64_t tf_get_ret(const trapframe_t *tf) { return tf->regs[4]; }
static inline void     tf_set_ret(trapframe_t *tf, uint64_t v) { tf->regs[4] = v; }
static inline uint64_t tf_get_arg(const trapframe_t *tf, int i) { return tf->regs[4 + i]; }
static inline void     tf_set_arg(trapframe_t *tf, int i, uint64_t v) { tf->regs[4 + i] = v; }
static inline uint64_t tf_get_sysno(const trapframe_t *tf) { return tf->regs[11]; }
static inline uint64_t tf_get_ra(const trapframe_t *tf) { return tf->regs[1]; }
static inline void     tf_set_ra(trapframe_t *tf, uint64_t ra) { tf->regs[1] = ra; }
#endif

/* Boot & Early Init */
void     arch_early_init(void);
void     arch_mem_regions(paddr_t *start0, paddr_t *end0, paddr_t *start1, paddr_t *end1);
void     arch_init_trap(void);
void     arch_init_timer(void);
void     arch_enable_irq(void);
void     arch_disable_irq(void);
bool     arch_irq_enabled(void);

static inline bool arch_irq_save(void) {
#if defined(ARCH_RISCV64)
    uint64_t s;
    asm volatile("csrrci %0, sstatus, 2" : "=r"(s) :: "memory");
    return (s & 2ULL) != 0;
#elif defined(ARCH_LOONGARCH64)
    uint64_t crmd;
    asm volatile("csrrd %0, 0x0" : "=r"(crmd));
    if (__builtin_expect((crmd & (1ULL << 2)) != 0, 0)) {
        uint64_t next = crmd & ~(1ULL << 2);
        asm volatile("csrwr %0, 0x0" : "+r"(next) :: "memory");
        return true;
    }
    return false;
#endif
}

static inline void arch_irq_restore(bool was_irq) {
    if (__builtin_expect(was_irq, 0)) {
#if defined(ARCH_RISCV64)
        asm volatile("csrsi sstatus, 2" ::: "memory");
#else
        arch_enable_irq();
#endif
    }
}

/* Console I/O */
void     arch_putc(char c);
int      arch_getc(void);

/* Time & Clocks */
uint64_t arch_time_ns(void);       /* Monotonic nanoseconds since boot */
uint64_t arch_time_freq(void);     /* Counter ticks per second */
uint64_t arch_time_ticks(void);    /* Raw hardware timer ticks */
uint64_t arch_rtc_epoch_sec(void); /* Wall-clock UTC epoch seconds (from RTC) */
void     arch_timer_set_next(uint64_t delta_ns);

/* Power management */
void     arch_shutdown(void) __attribute__((noreturn));

/* MMU / Page Table HAL (3-level 4 KiB page tables on both RV64 Sv39 and LA64 PGDL) */
typedef uint64_t pte_t;
struct mm_struct;
paddr_t  arch_pgtbl_create(void);
void     arch_pgtbl_destroy(paddr_t root_pa);
void     arch_pgtbl_switch(paddr_t root_pa);
void     arch_pgtbl_switch_mm(struct mm_struct *mm);
paddr_t  arch_pgtbl_current(void);
void     arch_tlb_flush_all(void);
void     arch_tlb_flush_va(vaddr_t va);
void     arch_tlb_flush_mm(paddr_t root_pa);
void     arch_tlb_flush_mm_va(paddr_t root_pa, vaddr_t va);
void     arch_tlb_update_va(paddr_t root_pa, vaddr_t va, pte_t even_pte, pte_t odd_pte);
void     arch_icache_flush(void);

struct vnode;
int      arch_mmu_map(paddr_t root_pa, vaddr_t va, paddr_t pa, uint32_t flags);
int      arch_mmu_unmap(paddr_t root_pa, vaddr_t va, paddr_t *old_pa);
void     arch_mmu_unmap_range(paddr_t root_pa, vaddr_t start, vaddr_t end);
int      arch_mmu_clone_cow_range(paddr_t src_root, paddr_t dst_root,
                                  vaddr_t start, vaddr_t end,
                                  bool is_shared, bool vma_writable,
                                  bool *src_modified, uint64_t *pages_shared,
                                  struct vnode *shared_vn, off_t vma_file_off,
                                  vaddr_t vma_start);
size_t   arch_mmu_loan_pages(paddr_t root_pa, vaddr_t va, size_t npages,
                             paddr_t *out_pas, bool *src_modified);
int      arch_mmu_adopt_pages(paddr_t root_pa, vaddr_t va, size_t npages,
                              const paddr_t *pas, uint32_t pte_flags);
pte_t   *arch_mmu_walk(paddr_t root_pa, vaddr_t va, bool alloc);
vaddr_t  arch_mmu_next_mapped(paddr_t root_pa, vaddr_t va, vaddr_t end);
vaddr_t  arch_mmu_check_user_range(paddr_t root_pa, vaddr_t start, vaddr_t end, bool need_write);
int      arch_mmu_check_zero_range(paddr_t root_pa, vaddr_t start, vaddr_t end,
                                   paddr_t zero_pa, vaddr_t *stop_va);
bool     arch_pte_is_valid(pte_t pte);
paddr_t  arch_pte_to_pa(pte_t pte);
uint32_t arch_pte_to_flags(pte_t pte);
pte_t    arch_make_pte(paddr_t pa, uint32_t flags);

#if defined(ARCH_LOONGARCH64)
static inline bool arch_tlb_caches_invalid_pte(void) { return true; }
#else
static inline bool arch_tlb_caches_invalid_pte(void) { return false; }
#endif

/* Context switch, lazy FPU management & user-mode return */
struct proc;
extern struct proc *g_fpu_owner;
#if defined(ARCH_LOONGARCH64)
extern bool la_fpu_enabled;
#endif
void     arch_context_switch(context_t *old_ctx, context_t *new_ctx);
void     arch_fpu_save(uint64_t state[34]);
void     arch_fpu_restore(const uint64_t state[34]);
void     arch_fpu_activate(struct proc *p);
bool     arch_fpu_is_owner(struct proc *p);
void     arch_fpu_flush(struct proc *p);
void     arch_fpu_drop(struct proc *p);
void     arch_fpu_reset(void);
void     arch_init_user_tf(trapframe_t *tf, vaddr_t entry, vaddr_t user_sp, vaddr_t kernel_sp);
void     arch_return_to_user(trapframe_t *tf) __attribute__((noreturn));

/* Safe user-memory access (SUM-enabled on RV64, direct on LA64) + fixup fastpath */
extern volatile uintptr_t g_uaccess_fixup_pc;
void     arch_user_access_begin(void);
void     arch_user_access_end(void);
int      arch_uaccess_copy(void *dst, const void *src, size_t len);
int      arch_uaccess_copy_pages_to_user(void *udst, const paddr_t *ring,
                                         uint32_t head, uint32_t mask,
                                         uint32_t head_off, size_t len);
int      arch_uaccess_read_u8(const void *usrc);
int      arch_uaccess_write_u8(void *udst, uint8_t val);
int      arch_uaccess_read_u32(const void *usrc, uint32_t *out);
int      arch_uaccess_write_u32(void *udst, uint32_t val);
int      arch_uaccess_is_zero(const void *src, size_t len);
ssize_t  arch_uaccess_strncpy(char *kdst, const char *usrc, size_t limit);
ssize_t  arch_uaccess_match_dir_leaf(const char *usrc, const char *dir_path, size_t dir_len,
                                     char *leaf_out, uint32_t *hash_out);
int      arch_sigframe_write(void *usp, const trapframe_t *tf, const uint64_t meta[9]);
int      arch_sigframe_read(const void *usp, trapframe_t *tf, uint64_t out_hdr[5]);
void     arch_zero_page(void *kva);
void     arch_copy_page(void *dst, const void *src);
#if defined(ARCH_RISCV64)
extern uint32_t g_rv_has_cboz;
void    *arch_fast_zero(void *dst, size_t n);
#elif defined(ARCH_LOONGARCH64)
void    *arch_fast_memcpy(void *dst, const void *src, size_t n);
void    *arch_fast_memset(void *dst, int c, size_t n);
#endif

/* Block device init (VirtIO-MMIO on RV64, VirtIO-PCI on LA64) */
int      arch_blk_init(void);

/* Architecture ELF machine constant */
#if defined(ARCH_RISCV64)
#define ARCH_ELF_MACHINE 243 /* EM_RISCV */
#elif defined(ARCH_LOONGARCH64)
#define ARCH_ELF_MACHINE 258 /* EM_LOONGARCH */
#endif

#endif /* ASTRA_ARCH_H */
