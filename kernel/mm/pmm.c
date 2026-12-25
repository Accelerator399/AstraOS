#include "mm.h"
#include "arch.h"
#include "console.h"
#include "string.h"

/*
 * Physical Memory Manager (PMM)
 * Supports up to 2 disjoint physical RAM regions with O(1) per-frame
 * reference counting (for Copy-on-Write) and fast bitmap allocation.
 */

typedef struct mem_region {
    paddr_t   base;
    size_t    num_pages;
    size_t    meta_pages;
    uint8_t  *bitmap;    /* 1 bit per page: 0 = free, 1 = allocated */
    uint8_t  *exec_bmp;  /* 1 bit per page: 1 = code-zone page (isolated from writable frames) */
    uint16_t *refcnt;    /* Per-page reference count */
    size_t    hint;      /* Circular next-fit hint for normal (data) pages */
    size_t    exec_hint; /* High-to-low hint for executable code pages */
    size_t    free_cnt;
} mem_region_t;

static mem_region_t regions[2];
static int num_regions = 0;

/* Fast-path Region 0 descriptors for inline pmm_ref_inc_fast / pmm_ref_dec_fast */
paddr_t   g_pmm_r0_base   = 0;
paddr_t   g_pmm_r0_end    = 0;
uint16_t *g_pmm_r0_refcnt = NULL;

/* O(1) LIFO hot free-frame cache for clean non-exec frames (up to 64 MiB).
 * Cached frames keep their bitmap bit set and refcnt == 0 so multi-page
 * scans never collide and double-free is safely ignored. */
#define PMM_HOT_CAP 16384
static uint32_t pmm_hot_stack[PMM_HOT_CAP];
static size_t   pmm_hot_top = 0;

static inline bool bmp_get(const uint8_t *bmp, size_t idx) {
    return (bmp[idx >> 3] & (1U << (idx & 7))) != 0;
}

static inline void bmp_set(uint8_t *bmp, size_t idx) {
    bmp[idx >> 3] |= (uint8_t)(1U << (idx & 7));
}

static inline void bmp_clr(uint8_t *bmp, size_t idx) {
    bmp[idx >> 3] &= (uint8_t)~(1U << (idx & 7));
}

static void init_one_region(mem_region_t *r, paddr_t start, paddr_t end) {
    start = PAGE_ALIGN_UP(start);
    end   = PAGE_ALIGN_DOWN(end);
    if (end <= start + 16 * PAGE_SIZE) return;

    size_t total_pages = (size_t)((end - start) >> PAGE_SHIFT);
    size_t bmp_bytes   = (total_pages + 7) / 8;
    size_t bmp_stride  = ALIGN_UP(bmp_bytes, 8);
    size_t ref_bytes   = total_pages * sizeof(uint16_t);
    size_t meta_bytes  = PAGE_ALIGN_UP(2 * bmp_stride + ref_bytes);
    size_t meta_pages  = meta_bytes >> PAGE_SHIFT;
    if (meta_pages >= total_pages) return;

    r->base       = start;
    r->num_pages  = total_pages;
    r->meta_pages = meta_pages;
    r->bitmap     = (uint8_t *)pa_to_va(start);
    r->exec_bmp   = (uint8_t *)pa_to_va(start) + bmp_stride;
    r->refcnt     = (uint16_t *)((uint8_t *)pa_to_va(start) + 2 * bmp_stride);
    r->hint       = meta_pages;
    r->exec_hint  = total_pages - 1;
    r->free_cnt   = total_pages - meta_pages;

    memset(r->bitmap, 0, bmp_bytes);
    memset(r->exec_bmp, 0, bmp_bytes);
    memset(r->refcnt, 0, ref_bytes);

    /* Mark metadata pages as permanently allocated */
    for (size_t i = 0; i < meta_pages; i++) {
        bmp_set(r->bitmap, i);
        r->refcnt[i] = 1;
    }
    num_regions++;
}

void pmm_init(paddr_t start0, paddr_t end0, paddr_t start1, paddr_t end1) {
    num_regions = 0;
    pmm_hot_top = 0;
    if (end0 > start0) init_one_region(&regions[num_regions], start0, end0);
    if (end1 > start1) init_one_region(&regions[num_regions], start1, end1);
    if (num_regions > 0) {
        g_pmm_r0_base   = regions[0].base;
        g_pmm_r0_end    = regions[0].base + ((uint64_t)regions[0].num_pages << PAGE_SHIFT);
        g_pmm_r0_refcnt = regions[0].refcnt;
    } else {
        g_pmm_r0_base   = 0;
        g_pmm_r0_end    = 0;
        g_pmm_r0_refcnt = NULL;
    }
    kprintf("[pmm] Initialized %d region(s): %lu MiB (%lu free pages)\n",
            num_regions,
            (pmm_total_pages() * PAGE_SIZE) / (1024ULL * 1024ULL),
            pmm_free_pages_count());
}

static void pmm_hot_drain(size_t max_drain) {
    while (pmm_hot_top > 0 && max_drain > 0) {
        uint32_t ent = pmm_hot_stack[--pmm_hot_top];
        int ri = (int)(ent >> 31);
        size_t idx = (size_t)(ent & 0x7FFFFFFFU);
        mem_region_t *r = &regions[ri];
        bmp_clr(r->bitmap, idx);
        r->free_cnt++;
        if (idx < r->hint) r->hint = idx;
        max_drain--;
    }
}

static inline void pmm_release_idx(mem_region_t *r, size_t idx) {
    if (!bmp_get(r->exec_bmp, idx)) {
        if (pmm_hot_top < PMM_HOT_CAP) {
            int ri = (int)(r - regions);
            pmm_hot_stack[pmm_hot_top++] = ((uint32_t)ri << 31) | (uint32_t)idx;
            return;
        }
        bmp_clr(r->bitmap, idx);
        r->free_cnt++;
        if (idx < r->hint) r->hint = idx;
        return;
    }
    bmp_clr(r->bitmap, idx);
    r->free_cnt++;
    if (idx > r->exec_hint) r->exec_hint = idx;
}

static mem_region_t *find_region(paddr_t pa, size_t *idx_out) {
    for (int i = 0; i < num_regions; i++) {
        mem_region_t *r = &regions[i];
        if (pa >= r->base && pa < r->base + ((uint64_t)r->num_pages << PAGE_SHIFT)) {
            *idx_out = (size_t)((pa - r->base) >> PAGE_SHIFT);
            return r;
        }
    }
    return NULL;
}

void pmm_mark_exec(paddr_t pa) {
    if (!pa) return;
    size_t idx = 0;
    mem_region_t *r = find_region(pa, &idx);
    if (!r) return;
    bmp_set(r->exec_bmp, idx);
}

paddr_t pmm_alloc_exec_page(void) {
    /* Allocate executable frames from the top of RAM downward, keeping code
     * frames compact and segregated from writable data/stack/slab frames. */
    for (int attempt = 0; attempt < 2; attempt++) {
        for (int i = num_regions - 1; i >= 0; i--) {
            mem_region_t *r = &regions[i];
            if (r->free_cnt == 0) continue;
            size_t lo = r->meta_pages;
            size_t hi = r->num_pages - 1;
            size_t pos = r->exec_hint;
            if (pos < lo || pos > hi) pos = hi;
            size_t span = hi - lo + 1;
            for (size_t step = 0; step < span; step++) {
                size_t idx = (pos >= lo + step) ? (pos - step) : (hi - (step - (pos - lo) - 1));
                if ((idx & 7) == 7 && idx >= lo + 7 && r->bitmap[idx >> 3] == 0xFFU && step + 7 < span) {
                    step += 7;
                    continue;
                }
                if (!bmp_get(r->bitmap, idx)) {
                    bmp_set(r->bitmap, idx);
                    bmp_set(r->exec_bmp, idx);
                    r->refcnt[idx] = 1;
                    r->free_cnt--;
                    r->exec_hint = (idx > lo) ? (idx - 1) : hi;
                    return r->base + ((uint64_t)idx << PAGE_SHIFT);
                }
            }
        }
        if (attempt == 0 && pmm_hot_top > 0) {
            pmm_hot_drain(256);
        } else {
            break;
        }
    }
    kprintf("[pmm] WARNING: Out of physical memory (exec)!\n");
    return 0;
}

paddr_t pmm_alloc_page(void) {
    /* O(1) LIFO hot-frame reuse for clean non-exec frames */
    if (pmm_hot_top > 0) {
        uint32_t ent = pmm_hot_stack[--pmm_hot_top];
        int ri = (int)(ent >> 31);
        size_t idx = (size_t)(ent & 0x7FFFFFFFU);
        mem_region_t *r = &regions[ri];
        r->refcnt[idx] = 1;
        return r->base + ((uint64_t)idx << PAGE_SHIFT);
    }
    /* Pass 1: circular next-fit preferring clean non-exec frames */
    for (int i = 0; i < num_regions; i++) {
        mem_region_t *r = &regions[i];
        if (r->free_cnt == 0) continue;
        size_t lo = r->meta_pages;
        size_t n = r->num_pages;
        size_t span = n - lo;
        size_t pos = r->hint;
        if (pos < lo || pos >= n) pos = lo;
        for (size_t step = 0; step < span; step++) {
            size_t idx = pos + step;
            if (idx >= n) idx -= span;
            if ((idx & 7) == 0 && idx + 8 <= n && step + 7 < span &&
                (uint8_t)(r->bitmap[idx >> 3] | r->exec_bmp[idx >> 3]) == 0xFFU) {
                step += 7;
                continue;
            }
            if (!bmp_get(r->bitmap, idx) && !bmp_get(r->exec_bmp, idx)) {
                bmp_set(r->bitmap, idx);
                r->refcnt[idx] = 1;
                r->free_cnt--;
                r->hint = (idx + 1 < n) ? (idx + 1) : lo;
                return r->base + ((uint64_t)idx << PAGE_SHIFT);
            }
        }
    }
    /* Pass 2: low-memory fallback reusing freed exec frames (zeroed to clear stale code) */
    for (int i = 0; i < num_regions; i++) {
        mem_region_t *r = &regions[i];
        if (r->free_cnt == 0) continue;
        for (size_t idx = r->meta_pages; idx < r->num_pages; idx++) {
            if (!bmp_get(r->bitmap, idx)) {
                bmp_set(r->bitmap, idx);
                bmp_clr(r->exec_bmp, idx);
                r->refcnt[idx] = 1;
                r->free_cnt--;
                paddr_t pa = r->base + ((uint64_t)idx << PAGE_SHIFT);
                memset(pa_to_va(pa), 0, PAGE_SIZE);
                return pa;
            }
        }
    }
    kprintf("[pmm] WARNING: Out of physical memory!\n");
    return 0;
}

paddr_t pmm_alloc_pages(size_t count) {
    if (count == 0) return 0;
    if (count == 1) return pmm_alloc_page();

    /* Pass 1: circular next-fit scan skipping exec-marked frames */
    for (int attempt = 0; attempt < 2; attempt++) {
        for (int i = 0; i < num_regions; i++) {
            mem_region_t *r = &regions[i];
            if (r->free_cnt < count) continue;
            size_t lo = r->meta_pages;
            size_t n = r->num_pages;
            size_t pos = r->hint;
            if (pos < lo || pos >= n) pos = lo;

            for (int half = 0; half < 2; half++) {
                size_t seg_start = (half == 0) ? pos : lo;
                size_t seg_end   = (half == 0) ? n : MIN(pos + count - 1, n);
                size_t run = 0;
                size_t start_idx = 0;
                for (size_t idx = seg_start; idx < seg_end; ) {
                    if ((idx & 7U) == 0 && idx + 8 <= seg_end) {
                        uint8_t busy = r->bitmap[idx >> 3] | r->exec_bmp[idx >> 3];
                        if (busy == 0xFFU) {
                            run = 0;
                            idx += 8;
                            continue;
                        }
                        if (busy == 0) {
                            if (run == 0) start_idx = idx;
                            if (run + 8 >= count) {
                                for (size_t j = 0; j < count; j++) {
                                    bmp_set(r->bitmap, start_idx + j);
                                    r->refcnt[start_idx + j] = 1;
                                }
                                r->free_cnt -= count;
                                r->hint = (start_idx + count < n) ? (start_idx + count) : lo;
                                return r->base + ((uint64_t)start_idx << PAGE_SHIFT);
                            }
                            run += 8;
                            idx += 8;
                            continue;
                        }
                    }
                    if (!bmp_get(r->bitmap, idx) && !bmp_get(r->exec_bmp, idx)) {
                        if (run == 0) start_idx = idx;
                        run++;
                        if (run == count) {
                            for (size_t j = 0; j < count; j++) {
                                bmp_set(r->bitmap, start_idx + j);
                                r->refcnt[start_idx + j] = 1;
                            }
                            r->free_cnt -= count;
                            r->hint = (start_idx + count < n) ? (start_idx + count) : lo;
                            return r->base + ((uint64_t)start_idx << PAGE_SHIFT);
                        }
                    } else {
                        run = 0;
                    }
                    idx++;
                }
            }
        }
        if (attempt == 0 && pmm_hot_top > 0) {
            pmm_hot_drain(pmm_hot_top);
        } else {
            break;
        }
    }

    /* Pass 2: low-memory fallback */
    for (int i = 0; i < num_regions; i++) {
        mem_region_t *r = &regions[i];
        if (r->free_cnt < count) continue;
        size_t run = 0;
        size_t start_idx = 0;
        size_t n = r->num_pages;
        for (size_t idx = r->meta_pages; idx < n; ) {
            if ((idx & 7U) == 0 && idx + 8 <= n) {
                uint8_t busy = r->bitmap[idx >> 3];
                if (busy == 0xFFU) {
                    run = 0;
                    idx += 8;
                    continue;
                }
                if (busy == 0) {
                    if (run == 0) start_idx = idx;
                    if (run + 8 >= count) {
                        for (size_t j = 0; j < count; j++) {
                            bmp_set(r->bitmap, start_idx + j);
                            r->refcnt[start_idx + j] = 1;
                            if (bmp_get(r->exec_bmp, start_idx + j)) {
                                bmp_clr(r->exec_bmp, start_idx + j);
                                memset(pa_to_va(r->base + ((uint64_t)(start_idx + j) << PAGE_SHIFT)),
                                       0, PAGE_SIZE);
                            }
                        }
                        r->free_cnt -= count;
                        return r->base + ((uint64_t)start_idx << PAGE_SHIFT);
                    }
                    run += 8;
                    idx += 8;
                    continue;
                }
            }
            if (!bmp_get(r->bitmap, idx)) {
                if (run == 0) start_idx = idx;
                run++;
                if (run == count) {
                    for (size_t j = 0; j < count; j++) {
                        bmp_set(r->bitmap, start_idx + j);
                        r->refcnt[start_idx + j] = 1;
                        if (bmp_get(r->exec_bmp, start_idx + j)) {
                            bmp_clr(r->exec_bmp, start_idx + j);
                            memset(pa_to_va(r->base + ((uint64_t)(start_idx + j) << PAGE_SHIFT)),
                                   0, PAGE_SIZE);
                        }
                    }
                    r->free_cnt -= count;
                    return r->base + ((uint64_t)start_idx << PAGE_SHIFT);
                }
            } else {
                run = 0;
            }
            idx++;
        }
    }
    return 0;
}

void pmm_free_page(paddr_t pa) {
    if (!pa || (g_zero_page_pa && pa == g_zero_page_pa)) return;
    size_t idx = 0;
    mem_region_t *r = find_region(pa, &idx);
    if (!r) return;
    if (!bmp_get(r->bitmap, idx) || r->refcnt[idx] == 0) return;
    r->refcnt[idx] = 0;
    pmm_release_idx(r, idx);
}

void pmm_free_pages(paddr_t pa, size_t count) {
    if (!pa || count == 0) return;
    if (count == 1) {
        pmm_free_page(pa);
        return;
    }
    /* Return contiguous multi-page runs directly to the region bitmap instead of
     * scattering them into the single-page LIFO hot stack, keeping contiguous
     * blocks (e.g. kernel stacks) immediately reusable without draining. */
    size_t idx = 0;
    mem_region_t *r = find_region(pa, &idx);
    if (!r || idx + count > r->num_pages) {
        for (size_t i = 0; i < count; i++) {
            pmm_free_page(pa + ((uint64_t)i << PAGE_SHIFT));
        }
        return;
    }
    size_t first_freed = r->num_pages;
    for (size_t i = 0; i < count; i++) {
        size_t p = idx + i;
        if (!bmp_get(r->bitmap, p) || r->refcnt[p] == 0) continue;
        r->refcnt[p] = 0;
        bmp_clr(r->bitmap, p);
        r->free_cnt++;
        if (bmp_get(r->exec_bmp, p)) {
            if (p > r->exec_hint) r->exec_hint = p;
        } else if (p < first_freed) {
            first_freed = p;
        }
    }
    if (first_freed < r->hint) r->hint = first_freed;
}

void pmm_ref_inc(paddr_t pa) {
    if (g_zero_page_pa && pa == g_zero_page_pa) return;
    size_t idx = 0;
    mem_region_t *r = find_region(pa, &idx);
    if (!r) return;
    r->refcnt[idx]++;
}

uint32_t pmm_ref_dec(paddr_t pa) {
    if (g_zero_page_pa && pa == g_zero_page_pa) return 2;
    size_t idx = 0;
    mem_region_t *r = find_region(pa, &idx);
    if (!r) return 0;
    if (r->refcnt[idx] == 0) return 0;
    r->refcnt[idx]--;
    uint32_t rem = r->refcnt[idx];
    if (rem == 0) {
        pmm_release_idx(r, idx);
    }
    return rem;
}

uint32_t pmm_ref_get(paddr_t pa) {
    size_t idx = 0;
    mem_region_t *r = find_region(pa, &idx);
    if (!r) return 0;
    return r->refcnt[idx];
}

size_t pmm_total_pages(void) {
    size_t t = 0;
    for (int i = 0; i < num_regions; i++) t += regions[i].num_pages;
    return t;
}

size_t pmm_free_pages_count(void) {
    size_t f = pmm_hot_top;
    for (int i = 0; i < num_regions; i++) f += regions[i].free_cnt;
    return f;
}
