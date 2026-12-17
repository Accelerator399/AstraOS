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
    uint8_t  *bitmap;    /* 1 bit per page: 0 = free, 1 = allocated */
    uint16_t *refcnt;    /* Per-page reference count */
    size_t    hint;      /* Next-fit search hint */
    size_t    free_cnt;
} mem_region_t;

static mem_region_t regions[2];
static int num_regions = 0;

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
    size_t ref_bytes   = total_pages * sizeof(uint16_t);
    size_t meta_bytes  = PAGE_ALIGN_UP(bmp_bytes + ref_bytes);
    size_t meta_pages  = meta_bytes >> PAGE_SHIFT;
    if (meta_pages >= total_pages) return;

    r->base      = start;
    r->num_pages = total_pages;
    r->bitmap    = (uint8_t *)pa_to_va(start);
    r->refcnt    = (uint16_t *)((uint8_t *)pa_to_va(start) + ALIGN_UP(bmp_bytes, 8));
    r->hint      = meta_pages;
    r->free_cnt  = total_pages - meta_pages;

    memset(r->bitmap, 0, bmp_bytes);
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
    if (end0 > start0) init_one_region(&regions[num_regions], start0, end0);
    if (end1 > start1) init_one_region(&regions[num_regions], start1, end1);
    kprintf("[pmm] Initialized %d region(s): %lu MiB (%lu free pages)\n",
            num_regions,
            (pmm_total_pages() * PAGE_SIZE) / (1024ULL * 1024ULL),
            pmm_free_pages_count());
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

paddr_t pmm_alloc_page(void) {
    for (int i = 0; i < num_regions; i++) {
        mem_region_t *r = &regions[i];
        if (r->free_cnt == 0) continue;
        size_t n = r->num_pages;
        size_t pos = r->hint;
        for (size_t step = 0; step < n; step++) {
            size_t idx = (pos + step) % n;
            if (!bmp_get(r->bitmap, idx)) {
                bmp_set(r->bitmap, idx);
                r->refcnt[idx] = 1;
                r->free_cnt--;
                r->hint = (idx + 1) % n;
                return r->base + ((uint64_t)idx << PAGE_SHIFT);
            }
        }
    }
    kprintf("[pmm] WARNING: Out of physical memory!\n");
    return 0;
}

paddr_t pmm_alloc_pages(size_t count) {
    if (count == 0) return 0;
    if (count == 1) return pmm_alloc_page();

    for (int i = 0; i < num_regions; i++) {
        mem_region_t *r = &regions[i];
        if (r->free_cnt < count) continue;
        size_t run = 0;
        size_t start_idx = 0;
        for (size_t idx = 0; idx < r->num_pages; idx++) {
            if (!bmp_get(r->bitmap, idx)) {
                if (run == 0) start_idx = idx;
                run++;
                if (run == count) {
                    for (size_t j = 0; j < count; j++) {
                        bmp_set(r->bitmap, start_idx + j);
                        r->refcnt[start_idx + j] = 1;
                    }
                    r->free_cnt -= count;
                    return r->base + ((uint64_t)start_idx << PAGE_SHIFT);
                }
            } else {
                run = 0;
            }
        }
    }
    return 0;
}

void pmm_free_page(paddr_t pa) {
    if (!pa) return;
    size_t idx = 0;
    mem_region_t *r = find_region(pa, &idx);
    if (!r) return;
    if (!bmp_get(r->bitmap, idx)) return;
    r->refcnt[idx] = 0;
    bmp_clr(r->bitmap, idx);
    r->free_cnt++;
    if (idx < r->hint) r->hint = idx;
}

void pmm_free_pages(paddr_t pa, size_t count) {
    for (size_t i = 0; i < count; i++) {
        pmm_free_page(pa + ((uint64_t)i << PAGE_SHIFT));
    }
}

void pmm_ref_inc(paddr_t pa) {
    size_t idx = 0;
    mem_region_t *r = find_region(pa, &idx);
    if (!r) return;
    r->refcnt[idx]++;
}

uint32_t pmm_ref_dec(paddr_t pa) {
    size_t idx = 0;
    mem_region_t *r = find_region(pa, &idx);
    if (!r) return 0;
    if (r->refcnt[idx] == 0) return 0;
    r->refcnt[idx]--;
    uint32_t rem = r->refcnt[idx];
    if (rem == 0) {
        bmp_clr(r->bitmap, idx);
        r->free_cnt++;
        if (idx < r->hint) r->hint = idx;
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
    size_t f = 0;
    for (int i = 0; i < num_regions; i++) f += regions[i].free_cnt;
    return f;
}
