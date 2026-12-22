#include "mm.h"
#include "arch.h"
#include "smp.h"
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

/* Shared file-backed MAP_SHARED page cache (O(1) hash table + active list) */
#define MAX_SHARED_FILE_PAGES 4096
#define SHARED_HASH_BUCKETS   2048

typedef struct shared_file_page {
    bool     used;
    bool     writable;
    dev_t    dev;
    ino_t    ino;
    off_t    file_off;
    paddr_t  pa;
    vnode_t *vn;
    uint32_t refs;
    int32_t  hash_next;
    int32_t  free_next;
    int32_t  act_prev;
    int32_t  act_next;
} shared_file_page_t;

static shared_file_page_t g_shared_pages[MAX_SHARED_FILE_PAGES];
static int32_t            g_shared_buckets[SHARED_HASH_BUCKETS];
static int32_t            g_shared_free_head = -1;
static int32_t            g_shared_act_head  = -1;
static bool               g_shared_inited    = false;
static uint32_t           g_shared_file_pages_cnt = 0;

static void shared_pages_ensure_init(void) {
    if (g_shared_inited) return;
    for (int i = 0; i < SHARED_HASH_BUCKETS; i++) g_shared_buckets[i] = -1;
    for (int i = 0; i < MAX_SHARED_FILE_PAGES; i++) {
        g_shared_pages[i].free_next = (i + 1 < MAX_SHARED_FILE_PAGES) ? (i + 1) : -1;
        g_shared_pages[i].hash_next = -1;
        g_shared_pages[i].act_prev  = -1;
        g_shared_pages[i].act_next  = -1;
    }
    g_shared_free_head = 0;
    g_shared_act_head  = -1;
    g_shared_inited    = true;
}

static inline uint32_t shared_page_hash(dev_t dev, ino_t ino, off_t foff) {
    uint64_t h = ((uint64_t)dev * 0x9E3779B97F4A7C15ULL) ^
                 ((uint64_t)ino * 0xBF58476D1CE4E5B9ULL) ^
                 ((uint64_t)(foff >> PAGE_SHIFT) * 0x94D049BB133111EBULL);
    return (uint32_t)((h ^ (h >> 32)) & (SHARED_HASH_BUCKETS - 1));
}

static shared_file_page_t *shared_file_page_find(dev_t dev, ino_t ino, off_t foff) {
    if (g_shared_file_pages_cnt == 0) return NULL;
    uint32_t b = shared_page_hash(dev, ino, foff);
    for (int32_t idx = g_shared_buckets[b]; idx >= 0; idx = g_shared_pages[idx].hash_next) {
        shared_file_page_t *e = &g_shared_pages[idx];
        if (e->dev == dev && e->ino == ino && e->file_off == foff) {
            return e;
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
    shared_pages_ensure_init();
    int32_t idx = g_shared_free_head;
    if (idx < 0) return;
    g_shared_free_head = g_shared_pages[idx].free_next;

    shared_file_page_t *e = &g_shared_pages[idx];
    e->used     = true;
    e->writable = writable;
    e->dev      = vn->dev;
    e->ino      = vn->ino;
    e->file_off = foff;
    e->pa       = pa;
    e->vn       = vn;
    e->refs     = 1;

    uint32_t b = shared_page_hash(vn->dev, vn->ino, foff);
    e->hash_next = g_shared_buckets[b];
    g_shared_buckets[b] = idx;

    e->act_prev = -1;
    e->act_next = g_shared_act_head;
    if (g_shared_act_head >= 0) g_shared_pages[g_shared_act_head].act_prev = idx;
    g_shared_act_head = idx;

    vnode_ref(vn);
    vn->shared_map_pages++;
    g_shared_file_pages_cnt++;
}

static void shared_file_page_inc(vnode_t *vn, off_t foff, paddr_t pa) {
    if (!vn || g_shared_file_pages_cnt == 0 || vn->shared_map_pages == 0) return;
    shared_file_page_t *ent = shared_file_page_find(vn->dev, vn->ino, foff);
    if (ent && ent->pa == pa) {
        ent->refs++;
    }
}

void mm_shared_file_page_inc(vnode_t *vn, off_t foff, paddr_t pa) {
    shared_file_page_inc(vn, foff, pa);
}

static void shared_file_page_put(vnode_t *vn, off_t foff, paddr_t pa) {
    if (!vn || g_shared_file_pages_cnt == 0 || vn->shared_map_pages == 0) return;
    uint32_t b = shared_page_hash(vn->dev, vn->ino, foff);
    int32_t *pp = &g_shared_buckets[b];
    while (*pp >= 0) {
        int32_t idx = *pp;
        shared_file_page_t *ent = &g_shared_pages[idx];
        if (ent->dev == vn->dev && ent->ino == vn->ino && ent->file_off == foff) {
            if (ent->pa != pa) return;
            shared_file_page_writeback(ent);
            if (ent->refs > 0) ent->refs--;
            if (ent->refs == 0) {
                *pp = ent->hash_next;
                if (ent->act_prev >= 0) g_shared_pages[ent->act_prev].act_next = ent->act_next;
                else g_shared_act_head = ent->act_next;
                if (ent->act_next >= 0) g_shared_pages[ent->act_next].act_prev = ent->act_prev;

                vnode_t *evn = ent->vn;
                ent->used      = false;
                ent->writable  = false;
                ent->vn        = NULL;
                ent->pa        = 0;
                ent->refs      = 0;
                ent->hash_next = -1;
                ent->act_prev  = -1;
                ent->act_next  = -1;
                ent->free_next = g_shared_free_head;
                g_shared_free_head = idx;

                if (g_shared_file_pages_cnt > 0) g_shared_file_pages_cnt--;
                if (evn) {
                    if (evn->shared_map_pages > 0) evn->shared_map_pages--;
                    vnode_unref(evn);
                }
            }
            return;
        }
        pp = &ent->hash_next;
    }
}

void mm_sync_shared_range(mm_struct_t *mm, vaddr_t start, vaddr_t end) {
    if (!mm || !mm->pgtbl_pa || g_shared_file_pages_cnt == 0) return;
    start = PAGE_ALIGN_DOWN(start);
    end   = PAGE_ALIGN_UP(end);
    for (vma_t *v = mm->vmas; v; v = v->next) {
        if (v->end <= start) continue;
        if (v->start >= end) break;
        if (!(v->flags & VMA_MAP_SHARED) || !v->vn || !S_ISREG(v->vn->mode) ||
            v->vn->shared_map_pages == 0) continue;
        vaddr_t seg_s = MAX(start, v->start);
        vaddr_t seg_e = MIN(end, v->end);
        for (vaddr_t va = arch_mmu_next_mapped(mm->pgtbl_pa, seg_s, seg_e);
             va < seg_e;
             va = arch_mmu_next_mapped(mm->pgtbl_pa, va + PAGE_SIZE, seg_e)) {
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
    if (!vn || g_shared_file_pages_cnt == 0 || vn->shared_map_pages == 0) return;
    uint32_t seen = 0;
    uint32_t target = vn->shared_map_pages;
    for (int32_t idx = g_shared_act_head; idx >= 0 && seen < target; idx = g_shared_pages[idx].act_next) {
        shared_file_page_t *ent = &g_shared_pages[idx];
        if (ent->dev == vn->dev && ent->ino == vn->ino) {
            shared_file_page_writeback(ent);
            seen++;
        }
    }
}

void mm_notify_vnode_write(struct vnode *vn, const void *buf, size_t len, off_t off) {
    if (!vn || !buf || len == 0 || g_shared_file_pages_cnt == 0 || vn->shared_map_pages == 0) return;
    off_t w_end = off + (off_t)len;
    if (len <= 256ULL * PAGE_SIZE) {
        for (off_t p_start = PAGE_ALIGN_DOWN(off); p_start < w_end; p_start += PAGE_SIZE) {
            shared_file_page_t *ent = shared_file_page_find(vn->dev, vn->ino, p_start);
            if (!ent) continue;
            off_t p_end = p_start + (off_t)PAGE_SIZE;
            off_t ov_s = MAX(off, p_start);
            off_t ov_e = MIN(w_end, p_end);
            memcpy((uint8_t *)pa_to_va(ent->pa) + (size_t)(ov_s - p_start),
                   (const uint8_t *)buf + (size_t)(ov_s - off),
                   (size_t)(ov_e - ov_s));
        }
        return;
    }
    uint32_t seen = 0;
    uint32_t target = vn->shared_map_pages;
    for (int32_t idx = g_shared_act_head; idx >= 0 && seen < target; idx = g_shared_pages[idx].act_next) {
        shared_file_page_t *ent = &g_shared_pages[idx];
        if (ent->dev != vn->dev || ent->ino != vn->ino) continue;
        seen++;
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

/*
 * 2-Way Set-Associative Read-Only File Page Cache (2048 frames = 8 MiB)
 * Pins immutable text/rodata/library frames at stable physical addresses across
 * repeated execve()/mmap() calls for fast demand paging and high QEMU TCG TB hits.
 */
#define RO_CACHE_SETS 1024
#define RO_CACHE_WAYS 2

typedef struct ro_cache_entry {
    bool     valid;
    bool     is_exec;
    dev_t    dev;
    ino_t    ino;
    off_t    file_off;
    paddr_t  pa;
} ro_cache_entry_t;

static ro_cache_entry_t g_ro_cache[RO_CACHE_SETS][RO_CACHE_WAYS];
static uint8_t          g_ro_cache_rr[RO_CACHE_SETS];
static uint32_t         g_ro_cache_count = 0;

static inline dev_t ro_cache_dev_key(const vnode_t *vn) {
    return vnode_is_tmpfs((vnode_t *)vn) ? (vn->dev | 0x10000000ULL) : vn->dev;
}

static inline uint32_t ro_cache_set_idx(dev_t dev, ino_t ino, off_t foff) {
    uint64_t h = ((uint64_t)dev * 0x9E3779B97F4A7C15ULL) ^
                 ((uint64_t)ino * 0xBF58476D1CE4E5B9ULL) ^
                 ((uint64_t)(foff >> PAGE_SHIFT) * 0x94D049BB133111EBULL);
    return (uint32_t)((h ^ (h >> 32)) & (RO_CACHE_SETS - 1));
}

static paddr_t ro_cache_lookup(vnode_t *vn, off_t foff, bool want_exec, bool *was_exec_out) {
    if (g_ro_cache_count == 0) return 0;
    dev_t dk = ro_cache_dev_key(vn);
    uint32_t s = ro_cache_set_idx(dk, vn->ino, foff);
    for (int w = 0; w < RO_CACHE_WAYS; w++) {
        ro_cache_entry_t *e = &g_ro_cache[s][w];
        if (e->valid && e->dev == dk && e->ino == vn->ino && e->file_off == foff) {
            if (was_exec_out) *was_exec_out = e->is_exec;
            if (want_exec && !e->is_exec) {
                pmm_mark_exec(e->pa);
                e->is_exec = true;
            }
            return e->pa;
        }
    }
    return 0;
}

static void ro_cache_insert(vnode_t *vn, off_t foff, paddr_t pa, bool is_exec) {
    dev_t dk = ro_cache_dev_key(vn);
    uint32_t s = ro_cache_set_idx(dk, vn->ino, foff);
    int slot = -1;
    for (int w = 0; w < RO_CACHE_WAYS; w++) {
        ro_cache_entry_t *e = &g_ro_cache[s][w];
        if (e->valid && e->dev == dk && e->ino == vn->ino && e->file_off == foff) {
            pmm_ref_dec(e->pa);
            pmm_ref_inc(pa);
            e->pa = pa;
            e->is_exec = is_exec;
            return;
        }
        if (!e->valid && slot < 0) slot = w;
    }
    if (slot < 0) {
        slot = g_ro_cache_rr[s] & (RO_CACHE_WAYS - 1);
        g_ro_cache_rr[s]++;
        pmm_ref_dec(g_ro_cache[s][slot].pa);
    } else {
        g_ro_cache_count++;
    }
    ro_cache_entry_t *e = &g_ro_cache[s][slot];
    pmm_ref_inc(pa);
    e->valid    = true;
    e->is_exec  = is_exec;
    e->dev      = dk;
    e->ino      = vn->ino;
    e->file_off = foff;
    e->pa       = pa;
    vn->ro_cached = true;
}

void mm_invalidate_vnode_cache(struct vnode *vn) {
    if (!vn || !vn->ro_cached || g_ro_cache_count == 0) return;
    if (vn->dev != 1 && !vnode_is_tmpfs(vn)) return;
    dev_t dk = ro_cache_dev_key(vn);
    for (uint32_t s = 0; s < RO_CACHE_SETS; s++) {
        for (int w = 0; w < RO_CACHE_WAYS; w++) {
            ro_cache_entry_t *e = &g_ro_cache[s][w];
            if (e->valid && e->dev == dk && e->ino == vn->ino) {
                paddr_t old_pa = e->pa;
                e->valid = false;
                e->pa = 0;
                if (g_ro_cache_count > 0) g_ro_cache_count--;
                pmm_ref_dec(old_pa);
            }
        }
    }
    vn->ro_cached = false;
}

void mm_invalidate_vnode_range(struct vnode *vn, off_t off, size_t len) {
    if (!vn || !vn->ro_cached || len == 0 || g_ro_cache_count == 0) return;
    if (vn->dev != 1 && !vnode_is_tmpfs(vn)) return;
    if (len > 64ULL * PAGE_SIZE) {
        mm_invalidate_vnode_cache(vn);
        return;
    }
    dev_t dk = ro_cache_dev_key(vn);
    off_t p = PAGE_ALIGN_DOWN(off);
    off_t end = off + (off_t)len;
    for (; p < end; p += PAGE_SIZE) {
        uint32_t s = ro_cache_set_idx(dk, vn->ino, p);
        for (int w = 0; w < RO_CACHE_WAYS; w++) {
            ro_cache_entry_t *e = &g_ro_cache[s][w];
            if (e->valid && e->dev == dk && e->ino == vn->ino && e->file_off == p) {
                paddr_t old_pa = e->pa;
                e->valid = false;
                e->pa = 0;
                if (g_ro_cache_count > 0) g_ro_cache_count--;
                pmm_ref_dec(old_pa);
            }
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
            if (!(v->flags & VMA_MAP_SHARED) || !v->vn || !S_ISREG(v->vn->mode) ||
                v->vn->shared_map_pages == 0) continue;
            for (vaddr_t va = arch_mmu_next_mapped(mm->pgtbl_pa, v->start, v->end);
                 va < v->end;
                 va = arch_mmu_next_mapped(mm->pgtbl_pa, va + PAGE_SIZE, v->end)) {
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
            if (!(v->flags & VMA_MAP_SHARED) || !v->vn || !S_ISREG(v->vn->mode) ||
                v->vn->shared_map_pages == 0) continue;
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

    /* Unmap and unref physical pages in range with batched TLB invalidation */
    arch_mmu_unmap_range(mm->pgtbl_pa, start, end);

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
                size_t delta = (size_t)(end - v->start);
                if (right->file_size > 0 && delta >= right->file_size) {
                    right->vn = NULL;
                    right->flags |= VMA_MAP_ANONYMOUS;
                    right->file_off = 0;
                    right->file_size = 0;
                } else {
                    vnode_ref(right->vn);
                    right->file_off += (off_t)delta;
                    if (right->file_size > 0) right->file_size -= delta;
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
                if (v->file_size > 0 && delta >= v->file_size) {
                    vnode_unref(v->vn);
                    v->vn = NULL;
                    v->flags |= VMA_MAP_ANONYMOUS;
                    v->file_off = 0;
                    v->file_size = 0;
                } else {
                    v->file_off += (off_t)delta;
                    if (v->file_size > 0) v->file_size -= delta;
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
    /* Rewind mmap cursor so repeated mmap/munmap reuses VAs and L0 page tables */
    if (start >= USER_MMAP_BASE && start < mm->mmap_cursor) {
        mm->mmap_cursor = start;
    }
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
                size_t delta = (size_t)(start - v->start);
                if (mid->file_size > 0 && delta >= mid->file_size) {
                    mid->vn = NULL;
                    mid->flags |= VMA_MAP_ANONYMOUS;
                    mid->file_off = 0;
                    mid->file_size = 0;
                } else {
                    vnode_ref(mid->vn);
                    mid->file_off += (off_t)delta;
                    if (mid->file_size > 0) mid->file_size -= delta;
                }
            }
            v->end = start;
            if (v->file_size > (size_t)(v->end - v->start)) {
                v->file_size = (size_t)(v->end - v->start);
            }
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
                size_t delta = (size_t)(end - v->start);
                if (right->file_size > 0 && delta >= right->file_size) {
                    right->vn = NULL;
                    right->flags |= VMA_MAP_ANONYMOUS;
                    right->file_off = 0;
                    right->file_size = 0;
                } else {
                    vnode_ref(right->vn);
                    right->file_off += (off_t)delta;
                    if (right->file_size > 0) right->file_size -= delta;
                }
            }
            v->end = end;
            if (v->file_size > (size_t)(v->end - v->start)) {
                v->file_size = (size_t)(v->end - v->start);
            }
            right->next = v->next;
            v->next = right;
        }

        v->prot = prot;
        uint32_t new_flags = prot_to_pte_flags(prot);
        vaddr_t only_va = 0;
        size_t flushed = 0;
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
                    if (ent && ent->pa == pa) {
                        ent->writable = true;
                        mm_invalidate_vnode_range(v->vn, foff, PAGE_SIZE);
                    }
                }
            }
            if (f & PTE_FLAG_X) pmm_mark_exec(pa);
            *pte = arch_make_pte(pa, f);
            if (flushed == 0) only_va = va;
            flushed++;
        }
        if (flushed == 1) {
            arch_tlb_flush_mm_va(mm->pgtbl_pa, only_va);
        } else if (flushed > 1) {
            arch_tlb_flush_mm(mm->pgtbl_pa);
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

    vma_t **dst_tail = &dst->vmas;
    bool src_modified = false;

    for (vma_t *v = src->vmas; v; v = v->next) {
        /* src->vmas is already sorted and non-overlapping: O(1) tail-append clone */
        vma_t *nv = (vma_t *)kmalloc(sizeof(vma_t));
        if (!nv) {
            if (src_modified) arch_tlb_flush_mm(src->pgtbl_pa);
            mm_destroy(dst);
            return NULL;
        }
        *nv = *v;
        /* mlock() is not inherited across fork(); VMA_WIPEONFORK is inherited */
        nv->flags = v->flags & ~VMA_LOCKED;
        nv->next  = NULL;
        if (nv->vn) vnode_ref(nv->vn);
        *dst_tail = nv;
        dst_tail = &nv->next;

        if (v->flags & VMA_WIPEONFORK) {
            /* Child faults fresh zero pages instead of inheriting parent data */
            continue;
        }

        bool is_shared = (v->flags & VMA_MAP_SHARED) != 0;
        bool mat_anon_shared = (is_shared && !v->vn && (v->end - v->start) <= (16ULL << 20));
        if (!mat_anon_shared) {
            vnode_t *shared_vn = (is_shared && v->vn && S_ISREG(v->vn->mode)) ? v->vn : NULL;
            if (arch_mmu_clone_cow_range(src->pgtbl_pa, dst->pgtbl_pa,
                                         v->start, v->end,
                                         is_shared, (v->prot & VMA_PROT_WRITE) != 0,
                                         &src_modified, &g_stats.fork_pages_shared,
                                         shared_vn, v->file_off, v->start) < 0) {
                if (src_modified) arch_tlb_flush_mm(src->pgtbl_pa);
                mm_destroy(dst);
                return NULL;
            }
            continue;
        }

        /* Small anonymous MAP_SHARED VMA: materialize unmapped pages so parent & child share frames */
        for (vaddr_t va = v->start; va < v->end; va += PAGE_SIZE) {
            pte_t *spte = arch_mmu_walk(src->pgtbl_pa, va, false);
            if (!spte || !arch_pte_is_valid(*spte)) {
                paddr_t pa = pmm_alloc_page();
                if (!pa) {
                    if (src_modified) arch_tlb_flush_mm(src->pgtbl_pa);
                    mm_destroy(dst);
                    return NULL;
                }
                memset(pa_to_va(pa), 0, PAGE_SIZE);
                uint32_t sf = prot_to_pte_flags(v->prot) | PTE_FLAG_SHARED;
                if (arch_mmu_map(src->pgtbl_pa, va, pa, sf) < 0) {
                    pmm_free_page(pa);
                    if (src_modified) arch_tlb_flush_mm(src->pgtbl_pa);
                    mm_destroy(dst);
                    return NULL;
                }
                src_modified = true;
                pmm_ref_inc(pa);
                if (arch_mmu_map(dst->pgtbl_pa, va, pa, sf) < 0) {
                    pmm_ref_dec(pa);
                    if (src_modified) arch_tlb_flush_mm(src->pgtbl_pa);
                    mm_destroy(dst);
                    return NULL;
                }
                continue;
            }

            paddr_t pa = arch_pte_to_pa(*spte);
            uint32_t f = arch_pte_to_flags(*spte);
            pmm_ref_inc(pa);
            if (arch_mmu_map(dst->pgtbl_pa, va, pa, f) < 0) {
                pmm_ref_dec(pa);
                if (src_modified) arch_tlb_flush_mm(src->pgtbl_pa);
                mm_destroy(dst);
                return NULL;
            }
        }
    }
    shm_on_mm_clone(src, dst);
    if (src_modified) {
        arch_tlb_flush_mm(src->pgtbl_pa);
    }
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
        pte_t *pair = (pte_t *)((uintptr_t)pte & ~15ULL);
        uint32_t flags = arch_pte_to_flags(*pte);
        if (is_write && (flags & PTE_FLAG_COW)) {
            g_stats.cow_faults++;
            paddr_t old_pa = arch_pte_to_pa(*pte);
            uint32_t new_flags = (flags & ~PTE_FLAG_COW) | PTE_FLAG_W;

            if (pmm_ref_get(old_pa) == 1) {
                /* Single-owner fast path: upgrade in place without copying! */
                *pte = arch_make_pte(old_pa, new_flags);
                arch_tlb_update_va(mm->pgtbl_pa, page_va, pair[0], pair[1]);
                g_stats.cow_fast_upgrades++;
                return 0;
            }

            paddr_t new_pa = (new_flags & PTE_FLAG_X) ? pmm_alloc_exec_page() : pmm_alloc_page();
            if (!new_pa) return -ENOMEM;
            arch_copy_page(pa_to_va(new_pa), pa_to_va(old_pa));
            *pte = arch_make_pte(new_pa, new_flags);
            pmm_ref_dec(old_pa);
            if (g_smp_online_cpus > 1U) {
                arch_tlb_flush_mm_va(mm->pgtbl_pa, page_va);
            } else {
                arch_tlb_update_va(mm->pgtbl_pa, page_va, pair[0], pair[1]);
            }
            g_stats.cow_page_copies++;
            return 0;
        }
        /* Spurious TLB stale fault */
        arch_tlb_update_va(mm->pgtbl_pa, page_va, pair[0], pair[1]);
        return 0;
    }

    /* Demand paging: direct tmpfs MAP_SHARED / shared file cache / RO page cache / fresh frame */
    paddr_t pa = 0;
    bool used_ro_cache = false;
    bool want_exec = (vma->prot & VMA_PROT_EXEC) != 0;
    bool need_icache = want_exec;
    bool is_shared_file = ((vma->flags & VMA_MAP_SHARED) != 0 && vma->vn &&
                           S_ISREG(vma->vn->mode) && vma->vn->ino != 0);
    bool shared_ext4_ro = false;
    off_t foff = vma->vn ? (vma->file_off + (off_t)(page_va - vma->start)) : 0;

    if (is_shared_file && vnode_is_tmpfs(vma->vn) &&
        foff >= 0 && foff < vma->vn->size) {
        /* Unified zero-copy tmpfs backing page */
        if (!vma->vn->tmpfs_shared_mapped) {
            vma->vn->tmpfs_shared_mapped = true;
            mm_invalidate_vnode_cache(vma->vn);
        }
        pa = tmpfs_get_backing_page(vma->vn, (uint64_t)foff >> PAGE_SHIFT, true);
        if (!pa) return -ENOMEM;
        pmm_ref_inc(pa);
        if (want_exec) pmm_mark_exec(pa);
        g_stats.file_mmap_faults++;
    } else if (is_shared_file) {
        shared_file_page_t *ent = shared_file_page_find(vma->vn->dev, vma->vn->ino, foff);
        if (ent) {
            pa = ent->pa;
            pmm_ref_inc(pa);
            ent->refs++;
            if ((vma->prot & VMA_PROT_WRITE) || is_write) {
                ent->writable = true;
                mm_invalidate_vnode_range(vma->vn, foff, PAGE_SIZE);
            }
            if (want_exec) pmm_mark_exec(pa);
            g_stats.file_mmap_faults++;
        }
    }

    if (!pa) {
        if (vma->vn) {
            size_t vma_off = (size_t)(page_va - vma->start);
            size_t max_bytes = PAGE_SIZE;
            if (vma->file_size > 0) {
                if (vma_off >= vma->file_size) {
                    max_bytes = 0;
                } else {
                    max_bytes = MIN(PAGE_SIZE, vma->file_size - vma_off);
                }
            }
            bool can_ro_cache = (!is_write &&
                                 (!is_shared_file || !(vma->prot & VMA_PROT_WRITE)) &&
                                 S_ISREG(vma->vn->mode) && vma->vn->ino != 0 &&
                                 max_bytes == PAGE_SIZE &&
                                 foff >= 0 && ((foff & (PAGE_SIZE - 1)) == 0) &&
                                 (vma->vn->dev == 1 ||
                                  (!is_shared_file && vnode_is_tmpfs(vma->vn) &&
                                   !vma->vn->tmpfs_shared_mapped)));
            if (can_ro_cache && !is_shared_file && vma->vn->shared_map_pages > 0 &&
                shared_file_page_find(vma->vn->dev, vma->vn->ino, foff) != NULL) {
                can_ro_cache = false;
            }
            if (can_ro_cache) {
                bool was_exec = false;
                paddr_t cand = ro_cache_lookup(vma->vn, foff, want_exec, &was_exec);
                if (cand) {
                    if (!is_shared_file) {
                        pa = cand;
                        pmm_ref_inc(pa);
                        used_ro_cache = true;
                        if (was_exec) need_icache = false;
                        g_stats.file_mmap_faults++;
                    } else if (pmm_ref_get(cand) == 1) {
                        /* Clean unaliased EXT4 page in RO cache: reuse zero-copy for MAP_SHARED|PROT_READ */
                        pa = cand;
                        pmm_ref_inc(pa);
                        shared_file_page_add(vma->vn, foff, pa, false);
                        used_ro_cache = true;
                        shared_ext4_ro = true;
                        if (was_exec) need_icache = false;
                        g_stats.file_mmap_faults++;
                    }
                }
            }
            if (!pa) {
                pa = want_exec ? pmm_alloc_exec_page() : pmm_alloc_page();
                if (!pa) return -ENOMEM;
                void *kva = pa_to_va(pa);
                ssize_t got = 0;
                if (max_bytes > 0 && vma->vn->ops && vma->vn->ops->read) {
                    got = vma->vn->ops->read(vma->vn, kva, max_bytes, foff);
                    if (got < 0) got = 0;
                }
                if (got == 0) {
                    arch_zero_page(kva);
                } else if ((size_t)got < PAGE_SIZE) {
                    memset((uint8_t *)kva + (size_t)got, 0, PAGE_SIZE - (size_t)got);
                }
                if (is_shared_file) {
                    bool wr = ((vma->prot & VMA_PROT_WRITE) != 0) || is_write;
                    if (wr) {
                        mm_invalidate_vnode_range(vma->vn, foff, PAGE_SIZE);
                    }
                    shared_file_page_add(vma->vn, foff, pa, wr);
                    if (can_ro_cache && !wr) {
                        ro_cache_insert(vma->vn, foff, pa, want_exec);
                        used_ro_cache = true;
                        shared_ext4_ro = true;
                    }
                } else if (can_ro_cache) {
                    ro_cache_insert(vma->vn, foff, pa, want_exec);
                    used_ro_cache = true;
                }
                g_stats.file_mmap_faults++;
            }
        } else {
            pa = want_exec ? pmm_alloc_exec_page() : pmm_alloc_page();
            if (!pa) return -ENOMEM;
            arch_zero_page(pa_to_va(pa));
            g_stats.demand_zero_faults++;
        }
    }

    uint32_t flags = prot_to_pte_flags(vma->prot);
    if (used_ro_cache && !is_shared_file) {
        flags = (flags & ~PTE_FLAG_W) | PTE_FLAG_COW;
    }
    if (vma->flags & VMA_MAP_SHARED) flags |= PTE_FLAG_SHARED;
    *pte = arch_make_pte(pa, flags);

    size_t i0 = (size_t)((page_va >> PAGE_SHIFT) & 0x1FFULL);
    size_t filled = 0;
    bool seq_trigger = (i0 >= 2 && page_va >= vma->start + 2 * PAGE_SIZE &&
                        arch_pte_is_valid(pte[-1]) && arch_pte_is_valid(pte[-2]));
    if (seq_trigger) {
        size_t max_extra = 15;
        if ((is_shared_file && vma->vn && vnode_is_tmpfs(vma->vn)) ||
            (used_ro_cache && vma->vn)) {
            /* Resident file fault-ahead: zero page allocation, map up to 128 pages per trap */
            max_extra = 127;
        } else if (i0 >= 16 && page_va >= vma->start + 16 * PAGE_SIZE &&
                   arch_pte_is_valid(pte[-8]) && arch_pte_is_valid(pte[-16])) {
            max_extra = 31;
        }
        size_t l0_rem = 511 - i0;
        size_t vma_rem = (size_t)((vma->end - page_va) >> PAGE_SHIFT);
        if (vma_rem > 0) vma_rem--;
        size_t extra = max_extra;
        if (extra > l0_rem) extra = l0_rem;
        if (extra > vma_rem) extra = vma_rem;

        if (!vma->vn && !(vma->flags & VMA_MAP_SHARED) &&
            (vma->prot & VMA_PROT_WRITE) && !want_exec &&
            pmm_free_pages_count() > 8192) {
            /* Sequential demand-zero fault-ahead for private writable non-exec anon VMAs */
            for (size_t k = 1; k <= extra; k++) {
                if (arch_pte_is_valid(pte[k])) break;
                paddr_t pa_k = pmm_alloc_page();
                if (!pa_k) break;
                arch_zero_page(pa_to_va(pa_k));
                pte[k] = arch_make_pte(pa_k, flags);
                filled = k;
            }
        } else if (is_shared_file && vma->vn && vnode_is_tmpfs(vma->vn)) {
            /* Resident fault-ahead for tmpfs MAP_SHARED */
            for (size_t k = 1; k <= extra; k++) {
                if (arch_pte_is_valid(pte[k])) break;
                off_t foff_k = foff + (off_t)(k << PAGE_SHIFT);
                if (foff_k < 0 || foff_k >= vma->vn->size) break;
                paddr_t pa_k = tmpfs_get_backing_page(vma->vn, (uint64_t)foff_k >> PAGE_SHIFT, false);
                if (!pa_k) break;
                pmm_ref_inc(pa_k);
                if (want_exec) pmm_mark_exec(pa_k);
                pte[k] = arch_make_pte(pa_k, flags);
                filled = k;
            }
        } else if (used_ro_cache && vma->vn) {
            /* Resident fault-ahead for RO-cached MAP_PRIVATE or clean EXT4 MAP_SHARED|PROT_READ */
            size_t vma_off_base = (size_t)(page_va - vma->start);
            for (size_t k = 1; k <= extra; k++) {
                if (arch_pte_is_valid(pte[k])) break;
                size_t vma_off_k = vma_off_base + (k << PAGE_SHIFT);
                if (vma->file_size > 0 && vma_off_k + PAGE_SIZE > vma->file_size) break;
                off_t foff_k = foff + (off_t)(k << PAGE_SHIFT);
                if (foff_k + (off_t)PAGE_SIZE > vma->vn->size) break;
                if (vma->vn->shared_map_pages > 0 &&
                    shared_file_page_find(vma->vn->dev, vma->vn->ino, foff_k) != NULL) {
                    break;
                }
                bool was_exec_k = false;
                paddr_t pa_k = ro_cache_lookup(vma->vn, foff_k, want_exec, &was_exec_k);
                if (!pa_k) break;
                if (shared_ext4_ro) {
                    if (pmm_ref_get(pa_k) != 1) break;
                    pmm_ref_inc(pa_k);
                    shared_file_page_add(vma->vn, foff_k, pa_k, false);
                } else {
                    pmm_ref_inc(pa_k);
                }
                if (want_exec && !was_exec_k) need_icache = true;
                pte[k] = arch_make_pte(pa_k, flags);
                filled = k;
            }
        }
    }

    if (arch_tlb_caches_invalid_pte()) {
        pte_t *pair = (pte_t *)((uintptr_t)pte & ~15ULL);
        arch_tlb_update_va(mm->pgtbl_pa, page_va, pair[0], pair[1]);
        if (filled > 0 && ((i0 + filled) & 1) == 0 && (i0 + filled + 1) < 512 &&
            arch_pte_is_valid(pte[filled + 1])) {
            arch_tlb_update_va(mm->pgtbl_pa, page_va + (filled << PAGE_SHIFT),
                               pte[filled], pte[filled + 1]);
        }
    }
    if (need_icache) {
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
    while (p < end) {
        p = arch_mmu_check_user_range(mm->pgtbl_pa, p, end, false);
        if (p >= end) break;
        int rc = mm_handle_fault(mm, p, false, false);
        if (rc < 0) return -EFAULT;
        p += PAGE_SIZE;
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
    while (p < end) {
        p = arch_mmu_check_user_range(mm->pgtbl_pa, p, end, true);
        if (p >= end) break;
        int rc = mm_handle_fault(mm, p, true, false);
        if (rc < 0) return -EFAULT;
        p += PAGE_SIZE;
    }
    return 0;
}

int copy_from_user(void *kdst, vaddr_t usrc, size_t len) {
    if (len == 0) return 0;
    proc_t *p = proc_current();
    if (!p || !p->mm) return -EFAULT;
    if (usrc < PAGE_SIZE || usrc >= USER_VA_MAX || len > USER_VA_MAX - usrc) return -EFAULT;
    return arch_uaccess_copy(kdst, (const void *)usrc, len);
}

int copy_to_user(vaddr_t udst, const void *ksrc, size_t len) {
    if (len == 0) return 0;
    proc_t *p = proc_current();
    if (!p || !p->mm) return -EFAULT;
    if (udst < PAGE_SIZE || udst >= USER_VA_MAX || len > USER_VA_MAX - udst) return -EFAULT;
    return arch_uaccess_copy((void *)udst, ksrc, len);
}

int copy_str_from_user(char *kdst, vaddr_t usrc, size_t maxlen) {
    proc_t *p = proc_current();
    if (!p || !p->mm || maxlen == 0) return -EFAULT;
    if (usrc < PAGE_SIZE || usrc >= USER_VA_MAX) return -EFAULT;
    size_t avail = (size_t)(USER_VA_MAX - usrc);
    size_t cap = maxlen - 1;
    size_t limit = (cap < avail) ? cap : avail;
    ssize_t rc = arch_uaccess_strncpy(kdst, (const char *)usrc, limit);
    if (rc >= 0) return (int)rc;
    if (rc == -EFAULT) return -EFAULT;
    if (avail < maxlen) return -EFAULT;
    kdst[maxlen - 1] = '\0';
    return -ENAMETOOLONG;
}

size_t mm_loan_pages(mm_struct_t *mm, vaddr_t va, size_t npages,
                     paddr_t *out_pas, bool *src_modified) {
    if (!mm || !mm->pgtbl_pa || npages == 0 || (va & (PAGE_SIZE - 1))) return 0;
    size_t bytes = npages << PAGE_SHIFT;
    if (va < PAGE_SIZE || va >= USER_VA_MAX || bytes > USER_VA_MAX - va) return 0;
    vma_t *vma = mm_find_vma(mm, va);
    if (!vma || vma->end < va + bytes) return 0;
    if (!(vma->prot & VMA_PROT_READ) || (vma->flags & VMA_MAP_SHARED)) return 0;
    return arch_mmu_loan_pages(mm->pgtbl_pa, va, npages, out_pas, src_modified);
}

int mm_adopt_pages(mm_struct_t *mm, vaddr_t va, size_t npages,
                   const paddr_t *pas) {
    if (!mm || !mm->pgtbl_pa || npages == 0 || (va & (PAGE_SIZE - 1))) return -1;
    size_t bytes = npages << PAGE_SHIFT;
    if (va < PAGE_SIZE || va >= USER_VA_MAX || bytes > USER_VA_MAX - va) return -1;
    vma_t *vma = mm_find_vma(mm, va);
    if (!vma || vma->end < va + bytes) return -1;
    if (!(vma->prot & VMA_PROT_WRITE) || (vma->prot & VMA_PROT_EXEC)) return -1;
    if (vma->flags & (VMA_MAP_SHARED | VMA_LOCKED)) return -1;
    uint32_t pte_flags = (prot_to_pte_flags(vma->prot) & ~PTE_FLAG_W) | PTE_FLAG_COW;
    return arch_mmu_adopt_pages(mm->pgtbl_pa, va, npages, pas, pte_flags);
}
