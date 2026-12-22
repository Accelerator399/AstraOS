#include "elf.h"
#include "proc.h"
#include "fs.h"
#include "mm.h"
#include "arch.h"
#include "console.h"
#include "string.h"
#include "errno.h"

/*
 * ELF64 Binary Loader (Static + Dynamic PIE + PT_INTERP + System V AuxV)
 */

#define EI_NIDENT 16
#define ELFMAG0   0x7f
#define ELFMAG1   'E'
#define ELFMAG2   'L'
#define ELFMAG3   'F'
#define ELFCLASS64 2
#define ET_EXEC   2
#define ET_DYN    3

#define PT_LOAD   1
#define PT_INTERP 3
#define PT_PHDR   6

#define PF_X 1
#define PF_W 2
#define PF_R 4

/* Auxiliary vector types */
#define AT_NULL   0
#define AT_PHDR   3
#define AT_PHENT  4
#define AT_PHNUM  5
#define AT_PAGESZ 6
#define AT_BASE   7
#define AT_FLAGS  8
#define AT_ENTRY  9
#define AT_UID    11
#define AT_EUID   12
#define AT_GID    13
#define AT_EGID   14
#define AT_HWCAP  16
#define AT_CLKTCK 17
#define AT_SECURE 23
#define AT_RANDOM 25

struct elf64_ehdr {
    uint8_t  e_ident[EI_NIDENT];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
};

struct elf64_phdr {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
};

static uint32_t pf_to_vma_prot(uint32_t pf) {
    uint32_t p = 0;
    if (pf & PF_R) p |= VMA_PROT_READ;
    if (pf & PF_W) p |= VMA_PROT_WRITE;
    if (pf & PF_X) p |= VMA_PROT_EXEC;
    return p;
}

static uint32_t pf_to_pte_flags(uint32_t pf) {
    uint32_t f = PTE_FLAG_U | PTE_FLAG_R;
    if (pf & PF_W) f |= PTE_FLAG_W;
    if (pf & PF_X) f |= PTE_FLAG_X;
    return f;
}

static int load_elf_segments(mm_struct_t *mm, vnode_t *vn, vaddr_t load_bias,
                             struct elf64_ehdr *eh, vaddr_t *max_end_out,
                             vaddr_t *phdr_va_out, char *interp_path, size_t interp_cap,
                             bool *eager_exec_out) {
    if (eh->e_phnum > 64 || eh->e_phentsize < sizeof(struct elf64_phdr)) return -ENOEXEC;
    size_t ph_bytes = (size_t)eh->e_phnum * eh->e_phentsize;
    uint8_t ph_stack[64 * sizeof(struct elf64_phdr)];
    uint8_t *ph_buf = (ph_bytes <= sizeof(ph_stack)) ? ph_stack : (uint8_t *)kmalloc(ph_bytes);
    if (!ph_buf) return -ENOMEM;

    ssize_t rd = vn->ops->read(vn, ph_buf, ph_bytes, (off_t)eh->e_phoff);
    if (rd != (ssize_t)ph_bytes) {
        if (ph_buf != ph_stack) kfree(ph_buf);
        return -ENOEXEC;
    }

    vaddr_t max_end = 0;
    vaddr_t phdr_va = 0;
    bool first_load = true;
    if (interp_path && interp_cap) interp_path[0] = '\0';

    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        struct elf64_phdr *ph = (struct elf64_phdr *)(ph_buf + i * eh->e_phentsize);
        if (ph->p_type == PT_PHDR) {
            phdr_va = load_bias + ph->p_vaddr;
        } else if (ph->p_type == PT_INTERP && interp_path && interp_cap) {
            size_t ilen = MIN((size_t)ph->p_filesz, interp_cap - 1);
            vn->ops->read(vn, interp_path, ilen, (off_t)ph->p_offset);
            interp_path[ilen] = '\0';
        } else if (ph->p_type == PT_LOAD && ph->p_memsz > 0) {
            vaddr_t seg_start = load_bias + ph->p_vaddr;
            vaddr_t seg_end   = seg_start + ph->p_memsz;
            vaddr_t map_start = PAGE_ALIGN_DOWN(seg_start);
            vaddr_t map_end   = PAGE_ALIGN_UP(seg_end);

            if (first_load) {
                if (!phdr_va && eh->e_phoff >= ph->p_offset &&
                    eh->e_phoff < ph->p_offset + ph->p_filesz) {
                    phdr_va = seg_start + (eh->e_phoff - ph->p_offset);
                }
                first_load = false;
            }
            if (map_end > max_end) max_end = map_end;

            uint32_t vprot = pf_to_vma_prot(ph->p_flags);
            uint32_t pflags = pf_to_pte_flags(ph->p_flags);

            /*
             * Demand-page clean non-overlapping PT_LOAD segments (both RO code/rodata
             * and RW data+bss, matching Linux fs/binfmt_elf.c) instead of eagerly reading
             * and zeroing hundreds of untouched pages on every execve().
             */
            bool can_demand = (ph->p_filesz <= ph->p_memsz &&
                               ((seg_start & (PAGE_SIZE - 1)) == (ph->p_offset & (PAGE_SIZE - 1))) &&
                               S_ISREG(vn->mode) && vn->ops && vn->ops->read);
            if (can_demand) {
                for (uint16_t j = 0; j < eh->e_phnum; j++) {
                    if (j == i) continue;
                    struct elf64_phdr *ph2 = (struct elf64_phdr *)(ph_buf + j * eh->e_phentsize);
                    if (ph2->p_type != PT_LOAD || ph2->p_memsz == 0) continue;
                    vaddr_t s2 = PAGE_ALIGN_DOWN(load_bias + ph2->p_vaddr);
                    vaddr_t e2 = PAGE_ALIGN_UP(load_bias + ph2->p_vaddr + ph2->p_memsz);
                    if (map_start < e2 && s2 < map_end) {
                        can_demand = false;
                        break;
                    }
                }
            }
            if (can_demand) {
                if (ph->p_filesz == 0) {
                    if (mm_add_vma(mm, map_start, map_end, vprot,
                                   VMA_MAP_PRIVATE | VMA_MAP_ANONYMOUS, NULL, 0, 0) < 0) {
                        if (ph_buf != ph_stack) kfree(ph_buf);
                        return -ENOMEM;
                    }
                } else {
                    off_t foff = (off_t)PAGE_ALIGN_DOWN(ph->p_offset);
                    size_t fsz = (size_t)(seg_start - map_start) + (size_t)ph->p_filesz;
                    if (mm_add_vma(mm, map_start, map_end, vprot, VMA_MAP_PRIVATE, vn, foff, fsz) < 0) {
                        if (ph_buf != ph_stack) kfree(ph_buf);
                        return -ENOMEM;
                    }
                }
                continue;
            }

            if ((ph->p_flags & PF_X) && eager_exec_out) *eager_exec_out = true;

            /* Eager load writable or boundary-overlapping PT_LOAD segments */
            for (vaddr_t va = map_start; va < map_end; va += PAGE_SIZE) {
                pte_t *pte = arch_mmu_walk(mm->pgtbl_pa, va, true);
                if (!pte) { if (ph_buf != ph_stack) kfree(ph_buf); return -ENOMEM; }
                vaddr_t file_start = seg_start;
                vaddr_t file_end   = seg_start + ph->p_filesz;
                vaddr_t cp_lo = MAX(va, file_start);
                vaddr_t cp_hi = MIN(va + PAGE_SIZE, file_end);
                bool full_overwrite = (cp_lo == va && cp_hi == va + PAGE_SIZE);

                paddr_t pa = 0;
                if (arch_pte_is_valid(*pte)) {
                    pa = arch_pte_to_pa(*pte);
                    uint32_t oldf = arch_pte_to_flags(*pte);
                    if (ph->p_flags & PF_X) pmm_mark_exec(pa);
                    *pte = arch_make_pte(pa, oldf | pflags);
                } else {
                    pa = (ph->p_flags & PF_X) ? pmm_alloc_exec_page() : pmm_alloc_page();
                    if (!pa) { if (ph_buf != ph_stack) kfree(ph_buf); return -ENOMEM; }
                    if (!full_overwrite) memset(pa_to_va(pa), 0, PAGE_SIZE);
                    *pte = arch_make_pte(pa, pflags);
                }

                /* Copy overlapping file bytes into this page */
                if (cp_hi > cp_lo) {
                    size_t n = (size_t)(cp_hi - cp_lo);
                    off_t foff = (off_t)(ph->p_offset + (cp_lo - seg_start));
                    uint8_t *dst = (uint8_t *)pa_to_va(pa) + (cp_lo - va);
                    ssize_t r = vn->ops->read(vn, dst, n, foff);
                    if (r < 0) { if (ph_buf != ph_stack) kfree(ph_buf); return -EIO; }
                    if (full_overwrite && (size_t)r < PAGE_SIZE) {
                        memset(dst + (size_t)r, 0, PAGE_SIZE - (size_t)r);
                    }
                }
            }

            /* Register VMA (split/merge safely even if two PT_LOAD segments share a page) */
            for (vaddr_t va = map_start; va < map_end; va += PAGE_SIZE) {
                if (!mm_find_vma(mm, va)) {
                    /* Add contiguous unrecorded sub-range */
                    vaddr_t run_end = va + PAGE_SIZE;
                    while (run_end < map_end && !mm_find_vma(mm, run_end)) run_end += PAGE_SIZE;
                    vma_t *nv = (vma_t *)kzalloc(sizeof(vma_t));
                    if (!nv) { if (ph_buf != ph_stack) kfree(ph_buf); return -ENOMEM; }
                    nv->start = va;
                    nv->end   = run_end;
                    nv->prot  = vprot;
                    nv->flags = VMA_MAP_PRIVATE | VMA_MAP_ANONYMOUS;
                    vma_t **pp = &mm->vmas;
                    while (*pp && (*pp)->start < va) pp = &(*pp)->next;
                    nv->next = *pp;
                    *pp = nv;
                    va = run_end - PAGE_SIZE;
                } else {
                    vma_t *ex = mm_find_vma(mm, va);
                    ex->prot |= vprot;
                }
            }
        }
    }

    if (ph_buf != ph_stack) kfree(ph_buf);
    if (max_end_out) *max_end_out = max_end;
    if (phdr_va_out) *phdr_va_out = phdr_va;
    return 0;
}

static vnode_t *resolve_interpreter(const char *interp_path, const char *cwd) {
    vnode_t *vn = NULL;
    if (vfs_lookup_path(cwd, interp_path, true, &vn, NULL) == 0) return vn;

    /* Extract basename (e.g., ld-linux-riscv64-lp64d.so.1 or ld-musl-riscv64-sf.so.1) */
    const char *base = strrchr(interp_path, '/');
    base = base ? base + 1 : interp_path;

    /* Search standard contest library directories (/musl/lib, /glibc/lib) */
    char cand[MAX_PATH];
    if (strstr(base, "musl")) {
        ksnprintf(cand, sizeof(cand), "/musl/lib/%s", base);
        if (vfs_lookup_path("/", cand, true, &vn, NULL) == 0) return vn;
        if (vfs_lookup_path("/", "/musl/lib/libc.so", true, &vn, NULL) == 0) return vn;
    } else {
        ksnprintf(cand, sizeof(cand), "/glibc/lib/%s", base);
        if (vfs_lookup_path("/", cand, true, &vn, NULL) == 0) return vn;
        ksnprintf(cand, sizeof(cand), "/musl/lib/%s", base);
        if (vfs_lookup_path("/", cand, true, &vn, NULL) == 0) return vn;
    }
    return NULL;
}

/* Write bytes into target mm_struct's user stack pages */
static int write_to_mm(mm_struct_t *mm, vaddr_t dst_va, const void *src, size_t len) {
    const uint8_t *s = (const uint8_t *)src;
    size_t done = 0;
    while (done < len) {
        vaddr_t va = dst_va + done;
        vaddr_t pva = PAGE_ALIGN_DOWN(va);
        size_t off = (size_t)(va - pva);
        size_t chunk = MIN(len - done, PAGE_SIZE - off);
        pte_t *pte = arch_mmu_walk(mm->pgtbl_pa, pva, true);
        if (!pte) return -ENOMEM;
        paddr_t pa;
        if (arch_pte_is_valid(*pte)) {
            pa = arch_pte_to_pa(*pte);
        } else {
            pa = pmm_alloc_page();
            if (!pa) return -ENOMEM;
            memset(pa_to_va(pa), 0, PAGE_SIZE);
            *pte = arch_make_pte(pa, PTE_FLAG_U | PTE_FLAG_R | PTE_FLAG_W);
        }
        memcpy((uint8_t *)pa_to_va(pa) + off, s + done, chunk);
        done += chunk;
    }
    return 0;
}

int elf_load_binary(mm_struct_t *mm, const char *path, const char *cwd,
                    char *const argv[], char *const envp[],
                    elf_load_info_t *info) {
    vnode_t *vn = NULL;
    int rc = vfs_lookup_path(cwd, path, true, &vn, NULL);
    if (rc < 0) return rc;
    if (!S_ISREG(vn->mode)) { vnode_unref(vn); return -EACCES; }

    struct elf64_ehdr eh;
    if (vn->ops->read(vn, &eh, sizeof(eh), 0) != (ssize_t)sizeof(eh)) {
        vnode_unref(vn);
        return -ENOEXEC;
    }
    if (eh.e_ident[0] != ELFMAG0 || eh.e_ident[1] != ELFMAG1 ||
        eh.e_ident[2] != ELFMAG2 || eh.e_ident[3] != ELFMAG3 ||
        eh.e_ident[4] != ELFCLASS64 || eh.e_machine != ARCH_ELF_MACHINE) {
        vnode_unref(vn);
        return -ENOEXEC;
    }

    vaddr_t load_bias = (eh.e_type == ET_DYN) ? USER_PIE_BASE : 0;
    vaddr_t max_end = 0;
    vaddr_t phdr_va = 0;
    char interp_path[MAX_PATH];
    interp_path[0] = '\0';

    bool eager_exec = false;
    rc = load_elf_segments(mm, vn, load_bias, &eh, &max_end, &phdr_va,
                           interp_path, sizeof(interp_path), &eager_exec);
    vnode_unref(vn);
    if (rc < 0) return rc;

    vaddr_t prog_entry = load_bias + eh.e_entry;
    vaddr_t exec_entry = prog_entry;
    vaddr_t interp_base = 0;

    /* Load dynamic interpreter if PT_INTERP is present */
    if (interp_path[0]) {
        vnode_t *ivn = resolve_interpreter(interp_path, cwd);
        if (!ivn) {
            kprintf("[elf] Missing interpreter '%s' for '%s'\n", interp_path, path);
            return -ENOENT;
        }
        struct elf64_ehdr ieh;
        if (ivn->ops->read(ivn, &ieh, sizeof(ieh), 0) != (ssize_t)sizeof(ieh)) {
            vnode_unref(ivn);
            return -ENOEXEC;
        }
        interp_base = USER_INTERP_BASE;
        rc = load_elf_segments(mm, ivn, interp_base, &ieh, NULL, NULL, NULL, 0, &eager_exec);
        vnode_unref(ivn);
        if (rc < 0) return rc;
        exec_entry = interp_base + ieh.e_entry;
    }

    /* Setup user stack VMA (initial 128 KiB, dynamically grows up to 8 MiB on page fault) */
    vaddr_t stack_top  = USER_STACK_TOP;
    vaddr_t stack_init = stack_top - (128 * 1024);
    rc = mm_add_vma(mm, stack_init, stack_top, VMA_PROT_READ | VMA_PROT_WRITE,
                    VMA_MAP_PRIVATE | VMA_MAP_ANONYMOUS, NULL, 0, 0);
    if (rc < 0) return rc;

    /* Count argv & envp */
    int argc = 0;
    while (argv && argv[argc] && argc < 128) argc++;
    int envc = 0;
    while (envp && envp[envc] && envc < 64) envc++;

    vaddr_t sp = stack_top;

    /* Populate 16 non-zero random bytes for AT_RANDOM (needed for glibc __stack_chk_guard) */
    uint64_t rnd[2] = {
        (arch_time_ticks() ^ 0xA57A202613579BDFULL) | 0x0101010101010101ULL,
        (arch_time_ns() ^ 0x55AA55AA2468ACE0ULL) | 0x0101010101010101ULL
    };
    sp -= 16;
    vaddr_t rand_va = sp;
    write_to_mm(mm, rand_va, rnd, 16);

    /* Push envp strings */
    vaddr_t env_ptrs[65];
    for (int i = envc - 1; i >= 0; i--) {
        size_t len = strlen(envp[i]) + 1;
        sp -= len;
        write_to_mm(mm, sp, envp[i], len);
        env_ptrs[i] = sp;
    }
    env_ptrs[envc] = 0;

    /* Push argv strings */
    vaddr_t arg_ptrs[129];
    for (int i = argc - 1; i >= 0; i--) {
        size_t len = strlen(argv[i]) + 1;
        sp -= len;
        write_to_mm(mm, sp, argv[i], len);
        arg_ptrs[i] = sp;
    }
    arg_ptrs[argc] = 0;

    /* Build Auxiliary Vector */
    uint64_t auxv[32];
    int ai = 0;
    #define PUSH_AUX(k, v) do { auxv[ai++] = (k); auxv[ai++] = (v); } while (0)
    PUSH_AUX(AT_PHDR,   phdr_va);
    PUSH_AUX(AT_PHENT,  eh.e_phentsize);
    PUSH_AUX(AT_PHNUM,  eh.e_phnum);
    PUSH_AUX(AT_PAGESZ, PAGE_SIZE);
    PUSH_AUX(AT_BASE,   interp_base);
    PUSH_AUX(AT_FLAGS,  0);
    PUSH_AUX(AT_ENTRY,  prog_entry);
    proc_t *curp = proc_current();
    PUSH_AUX(AT_UID,    curp ? curp->uid  : 0);
    PUSH_AUX(AT_EUID,   curp ? curp->euid : 0);
    PUSH_AUX(AT_GID,    curp ? curp->gid  : 0);
    PUSH_AUX(AT_EGID,   curp ? curp->egid : 0);
    PUSH_AUX(AT_HWCAP,  0);
    PUSH_AUX(AT_CLKTCK, 100);
    PUSH_AUX(AT_SECURE, 0);
    PUSH_AUX(AT_RANDOM, rand_va);
    PUSH_AUX(AT_NULL,   0);
    #undef PUSH_AUX

    /* Compute exact 16-byte aligned final sp */
    size_t total_words = 1 + (size_t)(argc + 1) + (size_t)(envc + 1) + (size_t)ai;
    sp = ALIGN_DOWN(sp, 16);
    if ((total_words & 1) != 0) sp -= 8;
    sp -= total_words * sizeof(uint64_t);
    vaddr_t final_sp = sp;

    /* Write argc, argv[], envp[], auxv[] */
    uint64_t uargc = (uint64_t)argc;
    write_to_mm(mm, sp, &uargc, 8); sp += 8;
    write_to_mm(mm, sp, arg_ptrs, (size_t)(argc + 1) * 8); sp += (size_t)(argc + 1) * 8;
    write_to_mm(mm, sp, env_ptrs, (size_t)(envc + 1) * 8); sp += (size_t)(envc + 1) * 8;
    write_to_mm(mm, sp, auxv, (size_t)ai * 8);

    mm->brk_start = PAGE_ALIGN_UP(max_end);
    mm->brk_cur   = mm->brk_start;

    /* Add heap VMA (initially zero-length, expanded by brk) */
    if (eager_exec) arch_icache_flush();

    info->entry       = exec_entry;
    info->phdr_va     = phdr_va;
    info->phent       = eh.e_phentsize;
    info->phnum       = eh.e_phnum;
    info->interp_base = interp_base;
    info->brk_start   = mm->brk_start;
    info->user_sp     = final_sp;
    return 0;
}
