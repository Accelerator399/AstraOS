#include "mm.h"
#include "arch.h"
#include "fs.h"
#include "proc.h"
#include "console.h"
#include "string.h"
#include "stats.h"
#include "errno.h"

/*
 * Virtual Memory Manager (VMM)
 * Innovations:
 *  - Per-VMA Lazy Demand Paging (anonymous zero-pages & file-backed mappings)
 *  - True Copy-on-Write (CoW) fork() with Single-Owner Fast-Path Promotion
 *  - Dynamic User Stack Growth & Safe Fault-Aware User Copy Helpers
 */

static uint32_t prot_to_pte_flags(uint32_t prot) {
    uint32_t f = PTE_FLAG_U;
    if (prot & VMA_PROT_READ)  f |= PTE_FLAG_R;
    if (prot & VMA_PROT_WRITE) f |= PTE_FLAG_W | PTE_FLAG_R;
    if (prot & VMA_PROT_EXEC)  f |= PTE_FLAG_X | PTE_FLAG_R;
    return f;
}

static paddr_t g_sigtramp_pa = 0;

/* Shared file-backed MAP_SHARED page cache for cross-process & read/write coherence */
#define MAX_SHARED_FILE_PAGES 1024

typedef struct shared_file_page {
    bool     used;
    dev_t    dev;
    ino_t    ino;
    off_t    file_off;
    paddr_t  pa;
    vnode_t *vn;
    uint32_t refs;
    bool     writable;
} shared_file_page_t;

static shared_file_page_t g_shared_pages[MAX_SHARED_FILE_PAGES];
static uint32_t           g_shared_file_pages_cnt = 0;

static shared_file_page_t *shared_file_page_find(dev_t dev, ino_t ino, off_t foff) {
    if (g_shared_file_pages_cnt == 0) return NULL;
    for (int i = 0; i < MAX_SHARED_FILE_PAGES; i++) {
        if (g_shared_pages[i].used && g_shared_pages[i].dev == dev &&
            g_shared_pages[i].ino == ino && g_shared_pages[i].file_off == foff) {
            return &g_shared_pages[i];
        }
    }
    return NULL;
}

static void shared_file_page_writeback(shared_file_page_t *ent) {
    if (!ent || !ent->used || !ent->writable || !ent->vn || !ent->vn->ops || !ent->vn->ops->write) {
        return;
    }
    if (ent->vn->size <= ent->file_off) return;
    size_t wlen = (size_t)MIN((int64_t)PAGE_SIZE, ent->vn->size - ent->file_off);
    if (wlen > 0) {
        ent->vn->ops->write(ent->vn, pa_to_va(ent->pa), wlen, ent->file_off);
    }
}

static void shared_file_page_add(vnode_t *vn, off_t foff, paddr_t pa, bool writable) {
    if (!vn || !S_ISREG(vn->mode) || vn->ino == 0) return;
    for (int i = 0; i < MAX_SHARED_FILE_PAGES; i++) {
        if (!g_shared_pages[i].used) {
            g_shared_pages[i].used     = true;
            g_shared_pages[i].dev      = vn->dev;
            g_shared_pages[i].ino      = vn->ino;
            g_shared_pages[i].file_off = foff;
            g_shared_pages[i].pa       = pa;
            g_shared_pages[i].vn       = vn;
            g_shared_pages[i].refs     = 1;
            g_shared_pages[i].writable = writable;
            vnode_ref(vn);
            g_shared_file_pages_cnt++;
            return;
        }
    }
}

static void shared_file_page_inc(vnode_t *vn, off_t foff, paddr_t pa) {
    if (!vn || g_shared_file_pages_cnt == 0) return;
    shared_file_page_t *ent = shared_file_page_find(vn->dev, vn->ino, foff);
    if (ent && ent->pa == pa) {
        ent->refs++;
    }
}

void mm_shared_file_page_inc(vnode_t *vn, off_t foff, paddr_t pa) {
    shared_file_page_inc(vn, foff, pa);
}

static void shared_file_page_put(vnode_t *vn, off_t foff, paddr_t pa) {
    if (!vn || g_shared_file_pages_cnt == 0) return;
    shared_file_page_t *ent = shared_file_page_find(vn->dev, vn->ino, foff);
    if (!ent || ent->pa != pa) return;
    shared_file_page_writeback(ent);
    if (ent->refs > 0) ent->refs--;
    if (ent->refs == 0) {
        vnode_t *evn = ent->vn;
        memset(ent, 0, sizeof(*ent));
        if (g_shared_file_pages_cnt > 0) g_shared_file_pages_cnt--;
        if (evn) vnode_unref(evn);
    }
}

void mm_sync_shared_range(mm_struct_t *mm, vaddr_t start, vaddr_t end) {
    if (!mm || !mm->pgtbl_pa || g_shared_file_pages_cnt == 0) return;
    start = PAGE_ALIGN_DOWN(start);
    end   = PAGE_ALIGN_UP(end);
    for (vma_t *v = mm->vmas; v; v = v->next) {
        if (v->end <= start) continue;
        if (v->start >= end) break;
        if (!(v->flags & VMA_MAP_SHARED) || !v->vn || !S_ISREG(v->vn->mode)) continue;
        vaddr_t seg_s = MAX(start, v->start);
        vaddr_t seg_e = MIN(end, v->end);
        for (vaddr_t va = seg_s; va < seg_e; va += PAGE_SIZE) {
            pte_t *pte = arch_mmu_walk(mm->pgtbl_pa, va, false);
            if (!pte || !arch_pte_is_valid(*pte)) continue;
            off_t foff = v->file_off + (off_t)(va - v->start);
            shared_file_page_t *ent = shared_file_page_find(v->vn->dev, v->vn->ino, foff);
            if (ent && ent->pa == arch_pte_to_pa(*pte)) {
                shared_file_page_writeback(ent);
            }
        }
    }
}

void mm_sync_vnode(struct vnode *vn) {
    if (!vn || g_shared_file_pages_cnt == 0) return;
    for (int i = 0; i < MAX_SHARED_FILE_PAGES; i++) {
        if (g_shared_pages[i].used && g_shared_pages[i].dev == vn->dev &&
            g_shared_pages[i].ino == vn->ino) {
            shared_file_page_writeback(&g_shared_pages[i]);
        }
    }
}

void mm_notify_vnode_write(struct vnode *vn, const void *buf, size_t len, off_t off) {
    if (!vn || !buf || len == 0 || g_shared_file_pages_cnt == 0) return;
    off_t w_end = off + (off_t)len;
    for (int i = 0; i < MAX_SHARED_FILE_PAGES; i++) {
        shared_file_page_t *ent = &g_shared_pages[i];
        if (!ent->used || ent->dev != vn->dev || ent->ino != vn->ino) continue;
        off_t p_start = ent->file_off;
        off_t p_end   = p_start + (off_t)PAGE_SIZE;
        if (w_end > p_start && off < p_end) {
            off_t ov_s = MAX(off, p_start);
            off_t ov_e = MIN(w_end, p_end);
            memcpy((uint8_t *)pa_to_va(ent->pa) + (size_t)(ov_s - p_start),
                   (const uint8_t *)buf + (size_t)(ov_s - off),
                   (size_t)(ov_e - ov_s));
        }
    }
}

static paddr_t mm_get_sigtramp_pa(void) {
    if (!g_sigtramp_pa) {
        paddr_t pa = pmm_alloc_exec_page();
        if (!pa) return 0;
        uint32_t *code = (uint32_t *)pa_to_va(pa);
        memset(code, 0, PAGE_SIZE);
#if defined(ARCH_RISCV64)
        /* addi a7, zero, 139 (SYS_rt_sigreturn); ecall */
        code[0] = 0x08b00893U;
        code[1] = 0x00000073U;
#elif defined(ARCH_LOONGARCH64)
        /* ori $a7($r11), $zero, 139 (SYS_rt_sigreturn); syscall 0 */
        code[0] = 0x03822c0bU;
        code[1] = 0x002b0000U;
#endif
        arch_icache_flush();
        g_sigtramp_pa = pa;
    }
    return g_sigtramp_pa;
}

mm_struct_t *mm_create(void) {
    mm_struct_t *mm = (mm_struct_t *)kzalloc(sizeof(mm_struct_t));
    if (!mm) return NULL;
    mm->pgtbl_pa = arch_pgtbl_create();
    if (!mm->pgtbl_pa) {
        kfree(mm);
        return NULL;
    }
    paddr_t tramp = mm_get_sigtramp_pa();
    if (!tramp || arch_mmu_map(mm->pgtbl_pa, USER_SIGTRAMP_VA, tramp,
                               PTE_FLAG_U | PTE_FLAG_R | PTE_FLAG_X) < 0) {
        mm_destroy(mm);
        return NULL;
    }
    pmm_ref_inc(tramp);
    mm->mmap_cursor = USER_MMAP_BASE;
    mm->refcount = 1;
    return mm;
}

void mm_ref(mm_struct_t *mm) {
    if (mm) mm->refcount++;
}

void mm_destroy(mm_struct_t *mm) {
    if (!mm) return;
    shm_on_mm_destroy(mm);
    if (g_shared_file_pages_cnt > 0 && mm->pgtbl_pa) {
        for (vma_t *v = mm->vmas; v; v = v->next) {
            if (!(v->flags & VMA_MAP_SHARED) || !v->vn || !S_ISREG(v->vn->mode)) continue;
            for (vaddr_t va = v->start; va < v->end; va += PAGE_SIZE) {
                pte_t *pte = arch_mmu_walk(mm->pgtbl_pa, va, false);
                if (!pte || !arch_pte_is_valid(*pte)) continue;
                off_t foff = v->file_off + (off_t)(va - v->start);
                shared_file_page_put(v->vn, foff, arch_pte_to_pa(*pte));
            }
        }
    }
    vma_t *v = mm->vmas;
    while (v) {
        vma_t *next = v->next;
        if (v->vn) vnode_unref(v->vn);
        kfree(v);
        v = next;
    }
    mm->vmas = NULL;
    if (mm->pgtbl_pa) {
        arch_pgtbl_destroy(mm->pgtbl_pa);
        mm->pgtbl_pa = 0;
    }
    kfree(mm);
}

void mm_unref(mm_struct_t *mm) {
    if (!mm) return;
    if (--mm->refcount == 0) {
        mm_destroy(mm);
    }
}

vma_t *mm_find_vma(mm_struct_t *mm, vaddr_t va) {
    if (!mm) return NULL;
    for (vma_t *v = mm->vmas; v; v = v->next) {
        if (va >= v->start && va < v->end) return v;
        if (v->start > va) break;
    }
    return NULL;
}

int mm_remove_range(mm_struct_t *mm, vaddr_t start, vaddr_t end) {
    start = PAGE_ALIGN_DOWN(start);
    end   = PAGE_ALIGN_UP(end);
    if (end <= start) return 0;
    if (start >= USER_VA_MAX) return 0;
    if (end > USER_VA_MAX) end = USER_VA_MAX;

    /* Fast-path: if no existing VMA overlaps [start, end), there is nothing to unmap */
    bool has_overlap = false;
    for (vma_t *v = mm->vmas; v; v = v->next) {
        if (v->end <= start) continue;
        if (v->start >= end) break;
        has_overlap = true;
        break;
    }
    if (!has_overlap) return 0;

    /* Flush and release shared file-backed page cache entries before unmapping */
    if (g_shared_file_pages_cnt > 0 && mm->pgtbl_pa) {
        for (vma_t *v = mm->vmas; v; v = v->next) {
            if (v->end <= start) continue;
            if (v->start >= end) break;
            if (!(v->flags & VMA_MAP_SHARED) || !v->vn || !S_ISREG(v->vn->mode)) continue;
            vaddr_t seg_s = MAX(start, v->start);
            vaddr_t seg_e = MIN(end, v->end);
            for (vaddr_t va = arch_mmu_next_mapped(mm->pgtbl_pa, seg_s, seg_e);
                 va < seg_e;
                 va = arch_mmu_next_mapped(mm->pgtbl_pa, va + PAGE_SIZE, seg_e)) {
                pte_t *pte = arch_mmu_walk(mm->pgtbl_pa, va, false);
                if (!pte || !arch_pte_is_valid(*pte)) continue;
                off_t foff = v->file_off + (off_t)(va - v->start);
                shared_file_page_put(v->vn, foff, arch_pte_to_pa(*pte));
            }
        }
    }

    /* Unmap and unref physical pages in range (skipping unmapped subtrees) */
    for (vaddr_t va = arch_mmu_next_mapped(mm->pgtbl_pa, start, end);
         va < end;
         va = arch_mmu_next_mapped(mm->pgtbl_pa, va + PAGE_SIZE, end)) {
        paddr_t old_pa = 0;
        if (arch_mmu_unmap(mm->pgtbl_pa, va, &old_pa) == 0) {
            pmm_ref_dec(old_pa);
        }
    }

    /* Update/split/remove overlapping VMAs */
    vma_t **pp = &mm->vmas;
    while (*pp) {
        vma_t *v = *pp;
        if (v->end <= start) {
            pp = &v->next;
            continue;
        }
        if (v->start >= end) break;

        if (v->start >= start && v->end <= end) {
            /* Fully covered */
            *pp = v->next;
            if (v->vn) vnode_unref(v->vn);
            kfree(v);
        } else if (v->start < start && v->end > end) {
            /* Split into two VMAs */
            vma_t *right = (vma_t *)kzalloc(sizeof(vma_t));
            if (!right) return -ENOMEM;
            *right = *v;
            right->start = end;
            if (right->vn) {
                vnode_ref(right->vn);
                right->file_off += (off_t)(end - v->start);
                if (right->file_size > 0) {
                    size_t delta = (size_t)(end - v->start);
                    right->file_size = (right->file_size > delta) ? (right->file_size - delta) : 0;
                }
            }
            v->end = start;
            if (v->file_size > (size_t)(v->end - v->start)) {
                v->file_size = (size_t)(v->end - v->start);
            }
            right->next = v->next;
            v->next = right;
            break;
        } else if (v->start < start) {
            /* Trim right tail */
            v->end = start;
            if (v->file_size > (size_t)(v->end - v->start)) {
                v->file_size = (size_t)(v->end - v->start);
            }
            pp = &v->next;
        } else {
            /* Trim left head */
            size_t delta = (size_t)(end - v->start);
            v->start = end;
            if (v->vn) {
                v->file_off += (off_t)delta;
                if (v->file_size > 0) {
                    v->file_size = (v->file_size > delta) ? (v->file_size - delta) : 0;
                }
            }
            pp = &v->next;
        }
    }
    /* Keep locked_pages in sync with VMA list */
    size_t lck = 0;
    for (vma_t *v = mm->vmas; v; v = v->next) {
        if (v->flags & VMA_LOCKED) lck += (size_t)(v->end - v->start) >> PAGE_SHIFT;
    }
    mm->locked_pages = lck;
    return 0;
}

int mm_add_vma(mm_struct_t *mm, vaddr_t start, vaddr_t end,
               uint32_t prot, uint32_t flags,
               vnode_t *vn, off_t file_off, size_t file_size) {
    start = PAGE_ALIGN_DOWN(start);
    end   = PAGE_ALIGN_UP(end);
    if (end <= start || end > USER_VA_MAX) return -EINVAL;

    mm_remove_range(mm, start, end);

    vma_t *nv = (vma_t *)kzalloc(sizeof(vma_t));
    if (!nv) return -ENOMEM;
    nv->start     = start;
    nv->end       = end;
    nv->prot      = prot;
    nv->flags     = flags;
    nv->vn        = vn;
    nv->file_off  = file_off;
    nv->file_size = file_size;
    if (vn) vnode_ref(vn);

    /* Insert sorted by start */
    vma_t **pp = &mm->vmas;
    while (*pp && (*pp)->start < start) {
        pp = &(*pp)->next;
    }
    nv->next = *pp;
    *pp = nv;
    return 0;
}

int mm_protect_range(mm_struct_t *mm, vaddr_t start, vaddr_t end, uint32_t prot) {
    start = PAGE_ALIGN_DOWN(start);
    end   = PAGE_ALIGN_UP(end);
    if (end <= start) return 0;

    for (vma_t *v = mm->vmas; v; v = v->next) {
        if (v->end <= start) continue;
        if (v->start >= end) break;

        /* Split if needed so only [start, end) changes prot */
        if (v->start < start) {
            vma_t *mid = (vma_t *)kzalloc(sizeof(vma_t));
            if (!mid) return -ENOMEM;
            *mid = *v;
            mid->start = start;
            if (mid->vn) {
                vnode_ref(mid->vn);
                mid->file_off += (off_t)(start - v->start);
            }
            v->end = start;
            mid->next = v->next;
            v->next = mid;
            v = mid;
        }
        if (v->end > end) {
            vma_t *right = (vma_t *)kzalloc(sizeof(vma_t));
            if (!right) return -ENOMEM;
            *right = *v;
            right->start = end;
            if (right->vn) {
                vnode_ref(right->vn);
                right->file_off += (off_t)(end - v->start);
            }
            v->end = end;
            right->next = v->next;
            v->next = right;
        }

        v->prot = prot;
        uint32_t new_flags = prot_to_pte_flags(prot);
        for (vaddr_t va = arch_mmu_next_mapped(mm->pgtbl_pa, v->start, v->end);
             va < v->end;
             va = arch_mmu_next_mapped(mm->pgtbl_pa, va + PAGE_SIZE, v->end)) {
            pte_t *pte = arch_mmu_walk(mm->pgtbl_pa, va, false);
            if (!pte || !arch_pte_is_valid(*pte)) continue;
            paddr_t pa = arch_pte_to_pa(*pte);
            uint32_t old_f = arch_pte_to_flags(*pte);
            uint32_t f = new_flags;
            if (old_f & PTE_FLAG_COW) {
                /* Preserve CoW if still shared */
                f = (f & ~PTE_FLAG_W) | PTE_FLAG_COW;
            }
            if (old_f & PTE_FLAG_SHARED) {
                f |= PTE_FLAG_SHARED;
                if ((prot & VMA_PROT_WRITE) && v->vn && g_shared_file_pages_cnt > 0) {
                    off_t foff = v->file_off + (off_t)(va - v->start);
                    shared_file_page_t *ent = shared_file_page_find(v->vn->dev, v->vn->ino, foff);
                    if (ent && ent->pa == pa) ent->writable = true;
                }
            }
            if (f & PTE_FLAG_X) pmm_mark_exec(pa);
            *pte = arch_make_pte(pa, f);
            arch_tlb_flush_va(va);
        }
    }
    return 0;
}

vaddr_t mm_find_free_area(mm_struct_t *mm, size_t len, vaddr_t hint) {
    len = PAGE_ALIGN_UP(len);
    if (len == 0) len = PAGE_SIZE;

    vaddr_t cand = hint ? PAGE_ALIGN_UP(hint) : mm->mmap_cursor;
    if (cand < 0x10000000ULL) cand = USER_MMAP_BASE;

    /* Scan forward for gap */
    for (int pass = 0; pass < 2; pass++) {
        for (vma_t *v = mm->vmas; v; v = v->next) {
            if (v->end <= cand) continue;
            if (cand + len <= v->start) break;
            cand = PAGE_ALIGN_UP(v->end);
        }
        if (cand + len <= USER_STACK_TOP - (16ULL << 20)) {
            mm->mmap_cursor = cand + len;
            return cand;
        }
        cand = 0x10000000ULL;
    }
    return 0;
}

/*
 * Copy-on-Write Address Space Clone (for fork())
 * Shares physical pages read-only with PTE_FLAG_COW instead of copying memory.
 */
mm_struct_t *mm_clone_cow(mm_struct_t *src) {
    mm_struct_t *dst = mm_create();
    if (!dst) return NULL;
    dst->brk_start   = src->brk_start;
    dst->brk_cur     = src->brk_cur;
    dst->mmap_cursor = src->mmap_cursor;

    for (vma_t *v = src->vmas; v; v = v->next) {
        /* mlock() is not inherited across fork(); VMA_WIPEONFORK is inherited */
        uint32_t child_flags = v->flags & ~VMA_LOCKED;
        if (mm_add_vma(dst, v->start, v->end, v->prot, child_flags,
                       v->vn, v->file_off, v->file_size) < 0) {
            mm_destroy(dst);
            return NULL;
        }

        if (v->flags & VMA_WIPEONFORK) {
            /* Child faults fresh zero pages instead of inheriting parent data */
            continue;
        }

        bool is_shared = (v->flags & VMA_MAP_SHARED) != 0;
        bool mat_anon_shared = (is_shared && !v->vn && (v->end - v->start) <= (16ULL << 20));
        for (vaddr_t va = mat_anon_shared ? v->start : arch_mmu_next_mapped(src->pgtbl_pa, v->start, v->end);
             va < v->end;
             va = mat_anon_shared ? (va + PAGE_SIZE) : arch_mmu_next_mapped(src->pgtbl_pa, va + PAGE_SIZE, v->end)) {
            pte_t *spte = arch_mmu_walk(src->pgtbl_pa, va, false);
            if (!spte || !arch_pte_is_valid(*spte)) {
                if (mat_anon_shared) {
                    /* Materialize anonymous MAP_SHARED page so parent & child share one frame */
                    paddr_t pa = pmm_alloc_page();
                    if (!pa) {
                        mm_destroy(dst);
                        return NULL;
                    }
                    memset(pa_to_va(pa), 0, PAGE_SIZE);
                    uint32_t sf = prot_to_pte_flags(v->prot) | PTE_FLAG_SHARED;
                    if (arch_mmu_map(src->pgtbl_pa, va, pa, sf) < 0) {
                        pmm_free_page(pa);
                        mm_destroy(dst);
                        return NULL;
                    }
                    pmm_ref_inc(pa);
                    if (arch_mmu_map(dst->pgtbl_pa, va, pa, sf) < 0) {
                        pmm_ref_dec(pa);
                        mm_destroy(dst);
                        return NULL;
                    }
                }
                continue;
            }

            paddr_t pa = arch_pte_to_pa(*spte);
            uint32_t f = arch_pte_to_flags(*spte);
            pmm_ref_inc(pa);

            if (!is_shared && ((f & PTE_FLAG_W) || (v->prot & VMA_PROT_WRITE))) {
                /* Mark both parent & child PTEs read-only + CoW */
                uint32_t cow_f = (f & ~PTE_FLAG_W) | PTE_FLAG_COW;
                *spte = arch_make_pte(pa, cow_f);
                if (arch_mmu_map(dst->pgtbl_pa, va, pa, cow_f) < 0) {
                    pmm_ref_dec(pa);
                    mm_destroy(dst);
                    return NULL;
                }
                g_stats.fork_pages_shared++;
            } else {
                if (arch_mmu_map(dst->pgtbl_pa, va, pa, f) < 0) {
                    pmm_ref_dec(pa);
                    mm_destroy(dst);
                    return NULL;
                }
                if (is_shared && v->vn && S_ISREG(v->vn->mode)) {
                    off_t foff = v->file_off + (off_t)(va - v->start);
                    shared_file_page_inc(v->vn, foff, pa);
                }
            }
        }
    }
    shm_on_mm_clone(src, dst);
    arch_tlb_flush_all();
    return dst;
}

/*
 * Per-VMA Page Fault Resolver (CoW + Lazy Demand Zero + File-Backed Mmap + Stack Growth)
 */
int mm_handle_fault(mm_struct_t *mm, vaddr_t va, bool is_write, bool is_exec) {
    if (!mm || va < PAGE_SIZE || va >= USER_VA_MAX) return -EFAULT;
    vaddr_t page_va = PAGE_ALIGN_DOWN(va);

    vma_t *vma = mm_find_vma(mm, page_va);
    if (!vma) {
        /* Dynamic user stack auto-growth (up to 8 MiB below USER_STACK_TOP) */
        if (page_va >= USER_STACK_TOP - (8ULL << 20) && page_va < USER_STACK_TOP) {
            vma_t *stack = mm_find_vma(mm, USER_STACK_TOP - PAGE_SIZE);
            if (stack && page_va < stack->start) {
                stack->start = page_va;
                vma = stack;
            }
        }
        if (!vma) return -EFAULT;
    }

    if (is_write && !(vma->prot & VMA_PROT_WRITE)) return -EACCES;
    if (is_exec  && !(vma->prot & VMA_PROT_EXEC))  return -EACCES;
    if (!is_write && !is_exec && !(vma->prot & VMA_PROT_READ)) return -EACCES;

    pte_t *pte = arch_mmu_walk(mm->pgtbl_pa, page_va, true);
    if (!pte) return -ENOMEM;

    if (arch_pte_is_valid(*pte)) {
        uint32_t flags = arch_pte_to_flags(*pte);
        if (is_write && (flags & PTE_FLAG_COW)) {
            g_stats.cow_faults++;
            paddr_t old_pa = arch_pte_to_pa(*pte);
            uint32_t new_flags = (flags & ~PTE_FLAG_COW) | PTE_FLAG_W;

            if (pmm_ref_get(old_pa) == 1) {
                /* Single-owner fast path: upgrade in place without copying! */
                *pte = arch_make_pte(old_pa, new_flags);
                arch_tlb_flush_va(page_va);
                g_stats.cow_fast_upgrades++;
                return 0;
            }

            paddr_t new_pa = (new_flags & PTE_FLAG_X) ? pmm_alloc_exec_page() : pmm_alloc_page();
            if (!new_pa) return -ENOMEM;
            memcpy(pa_to_va(new_pa), pa_to_va(old_pa), PAGE_SIZE);
            *pte = arch_make_pte(new_pa, new_flags);
            pmm_ref_dec(old_pa);
            arch_tlb_flush_va(page_va);
            g_stats.cow_page_copies++;
            return 0;
        }
        /* Spurious TLB stale fault */
        arch_tlb_flush_va(page_va);
        return 0;
    }

    /* Demand paging: reuse shared file page if present, else allocate fresh zeroed frame */
    paddr_t pa = 0;
    bool is_shared_file = ((vma->flags & VMA_MAP_SHARED) != 0 && vma->vn &&
                           S_ISREG(vma->vn->mode) && vma->vn->ino != 0);
    off_t shared_foff = is_shared_file ? (vma->file_off + (off_t)(page_va - vma->start)) : 0;

    if (is_shared_file) {
        shared_file_page_t *ent = shared_file_page_find(vma->vn->dev, vma->vn->ino, shared_foff);
        if (ent) {
            pa = ent->pa;
            pmm_ref_inc(pa);
            ent->refs++;
            if ((vma->prot & VMA_PROT_WRITE) || is_write) ent->writable = true;
            g_stats.file_mmap_faults++;
        }
    }

    if (!pa) {
        pa = (vma->prot & VMA_PROT_EXEC) ? pmm_alloc_exec_page() : pmm_alloc_page();
        if (!pa) return -ENOMEM;
        void *kva = pa_to_va(pa);
        memset(kva, 0, PAGE_SIZE);

        if (vma->vn) {
            /* Lazy file-backed mmap population */
            size_t vma_off = (size_t)(page_va - vma->start);
            size_t max_bytes = PAGE_SIZE;
            if (vma->file_size > 0) {
                if (vma_off >= vma->file_size) {
                    max_bytes = 0;
                } else {
                    max_bytes = MIN(PAGE_SIZE, vma->file_size - vma_off);
                }
            }
            if (max_bytes > 0 && vma->vn->ops && vma->vn->ops->read) {
                vma->vn->ops->read(vma->vn, kva, max_bytes, vma->file_off + (off_t)vma_off);
            }
            if (is_shared_file) {
                shared_file_page_add(vma->vn, shared_foff, pa,
                                     ((vma->prot & VMA_PROT_WRITE) != 0) || is_write);
            }
            g_stats.file_mmap_faults++;
        } else {
            g_stats.demand_zero_faults++;
        }
    }

    uint32_t flags = prot_to_pte_flags(vma->prot);
    if (vma->flags & VMA_MAP_SHARED) flags |= PTE_FLAG_SHARED;
    *pte = arch_make_pte(pa, flags);
    arch_tlb_flush_va(page_va);
    if (vma->prot & VMA_PROT_EXEC) {
        arch_icache_flush();
    }
    return 0;
}

int mm_ensure_user_readable(mm_struct_t *mm, vaddr_t va, size_t len) {
    if (len == 0) return 0;
    if (va < PAGE_SIZE || va >= USER_VA_MAX || va + len > USER_VA_MAX || va + len < va) {
        return -EFAULT;
    }
    vaddr_t p = PAGE_ALIGN_DOWN(va);
    vaddr_t end = PAGE_ALIGN_UP(va + len);
    for (; p < end; p += PAGE_SIZE) {
        pte_t *pte = arch_mmu_walk(mm->pgtbl_pa, p, false);
        if (!pte || !arch_pte_is_valid(*pte) || !(arch_pte_to_flags(*pte) & PTE_FLAG_R)) {
            int rc = mm_handle_fault(mm, p, false, false);
            if (rc < 0) return -EFAULT;
        }
    }
    return 0;
}

int mm_ensure_user_writable(mm_struct_t *mm, vaddr_t va, size_t len) {
    if (len == 0) return 0;
    if (va < PAGE_SIZE || va >= USER_VA_MAX || va + len > USER_VA_MAX || va + len < va) {
        return -EFAULT;
    }
    vaddr_t p = PAGE_ALIGN_DOWN(va);
    vaddr_t end = PAGE_ALIGN_UP(va + len);
    for (; p < end; p += PAGE_SIZE) {
        pte_t *pte = arch_mmu_walk(mm->pgtbl_pa, p, false);
        if (!pte || !arch_pte_is_valid(*pte) || !(arch_pte_to_flags(*pte) & PTE_FLAG_W)) {
            int rc = mm_handle_fault(mm, p, true, false);
            if (rc < 0) return -EFAULT;
        }
    }
    return 0;
}

int copy_from_user(void *kdst, vaddr_t usrc, size_t len) {
    if (len == 0) return 0;
    proc_t *p = proc_current();
    if (!p || !p->mm) return -EFAULT;
    if (mm_ensure_user_readable(p->mm, usrc, len) < 0) return -EFAULT;
    arch_user_access_begin();
    memcpy(kdst, (const void *)usrc, len);
    arch_user_access_end();
    return 0;
}

int copy_to_user(vaddr_t udst, const void *ksrc, size_t len) {
    if (len == 0) return 0;
    proc_t *p = proc_current();
    if (!p || !p->mm) return -EFAULT;
    if (mm_ensure_user_writable(p->mm, udst, len) < 0) return -EFAULT;
    arch_user_access_begin();
    memcpy((void *)udst, ksrc, len);
    arch_user_access_end();
    return 0;
}

int copy_str_from_user(char *kdst, vaddr_t usrc, size_t maxlen) {
    proc_t *p = proc_current();
    if (!p || !p->mm || maxlen == 0) return -EFAULT;
    size_t i = 0;
    while (i + 1 < maxlen) {
        vaddr_t cur = usrc + i;
        if (mm_ensure_user_readable(p->mm, cur, 1) < 0) return -EFAULT;
        size_t page_rem = PAGE_SIZE - (cur & (PAGE_SIZE - 1));
        size_t chunk = MIN(page_rem, maxlen - 1 - i);
        arch_user_access_begin();
        const char *u = (const char *)cur;
        for (size_t j = 0; j < chunk; j++) {
            char c = u[j];
            kdst[i + j] = c;
            if (c == '\0') {
                arch_user_access_end();
                return (int)(i + j);
            }
        }
        arch_user_access_end();
        i += chunk;
    }
    kdst[maxlen - 1] = '\0';
    return -ENAMETOOLONG;
}
