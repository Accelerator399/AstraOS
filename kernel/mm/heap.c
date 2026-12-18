#include "mm.h"
#include "console.h"
#include "string.h"

/*
 * Slab + Page-Backed Kernel Heap Allocator
 * Size classes: 32, 64, 128, 256, 512, 1024, 2048 bytes (with 16-byte header).
 * Allocations > 2032 bytes are backed directly by contiguous physical pages.
 */

#define HEAP_MAGIC_SLAB 0xA57A51ABU
#define HEAP_MAGIC_BIG  0xA57AB160U
#define NUM_CLASSES     7

typedef struct alloc_hdr {
    uint32_t magic;
    uint32_t size;     /* Class index for SLAB, or page count for BIG */
} alloc_hdr_t;

typedef struct slab_node {
    struct slab_node *next;
} slab_node_t;

static const size_t class_sizes[NUM_CLASSES] = { 32, 64, 128, 256, 512, 1024, 2048 };
static slab_node_t *free_lists[NUM_CLASSES];

void heap_init(void) {
    for (int i = 0; i < NUM_CLASSES; i++) {
        free_lists[i] = NULL;
    }
}

static int size_to_class(size_t total) {
    for (int i = 0; i < NUM_CLASSES; i++) {
        if (total <= class_sizes[i]) return i;
    }
    return -1;
}

static void slab_refill(int cls) {
    paddr_t pa = pmm_alloc_page();
    if (!pa) return;
    uint8_t *base = (uint8_t *)pa_to_va(pa);
    size_t sz = class_sizes[cls];
    size_t count = PAGE_SIZE / sz;
    for (size_t i = 0; i < count; i++) {
        slab_node_t *node = (slab_node_t *)(base + i * sz);
        node->next = free_lists[cls];
        free_lists[cls] = node;
    }
}

void *kmalloc(size_t size) {
    if (size == 0) size = 1;
    if (size > (1ULL << 29)) return NULL; /* Prevent integer wrap & absurd kernel allocs */
    size_t total = ALIGN_UP(size + sizeof(alloc_hdr_t), 16);
    int cls = size_to_class(total);
    if (cls >= 0) {
        if (!free_lists[cls]) {
            slab_refill(cls);
            if (!free_lists[cls]) return NULL;
        }
        slab_node_t *node = free_lists[cls];
        free_lists[cls] = node->next;
        alloc_hdr_t *hdr = (alloc_hdr_t *)node;
        hdr->magic = HEAP_MAGIC_SLAB;
        hdr->size = (uint32_t)cls;
        return (void *)((uint8_t *)hdr + sizeof(alloc_hdr_t));
    }

    /* Large allocation: contiguous pages */
    size_t pages = PAGE_ALIGN_UP(total) >> PAGE_SHIFT;
    paddr_t pa = pmm_alloc_pages(pages);
    if (!pa) return NULL;
    alloc_hdr_t *hdr = (alloc_hdr_t *)pa_to_va(pa);
    hdr->magic = HEAP_MAGIC_BIG;
    hdr->size = (uint32_t)pages;
    return (void *)((uint8_t *)hdr + sizeof(alloc_hdr_t));
}

void *kzalloc(size_t size) {
    void *p = kmalloc(size);
    if (p) memset(p, 0, size);
    return p;
}

void kfree(void *ptr) {
    if (!ptr) return;
    alloc_hdr_t *hdr = (alloc_hdr_t *)((uint8_t *)ptr - sizeof(alloc_hdr_t));
    if (hdr->magic == HEAP_MAGIC_SLAB) {
        uint32_t cls = hdr->size;
        ASSERT(cls < NUM_CLASSES);
        hdr->magic = 0;
        slab_node_t *node = (slab_node_t *)hdr;
        node->next = free_lists[cls];
        free_lists[cls] = node;
    } else if (hdr->magic == HEAP_MAGIC_BIG) {
        uint32_t pages = hdr->size;
        hdr->magic = 0;
        pmm_free_pages(va_to_pa(hdr), pages);
    } else {
        kpanic("kfree: corrupt heap header at %p (magic=0x%x)", ptr, hdr->magic);
    }
}

void *krealloc(void *ptr, size_t new_size) {
    if (!ptr) return kmalloc(new_size);
    if (new_size == 0) { kfree(ptr); return NULL; }
    alloc_hdr_t *hdr = (alloc_hdr_t *)((uint8_t *)ptr - sizeof(alloc_hdr_t));
    size_t old_cap = 0;
    if (hdr->magic == HEAP_MAGIC_SLAB) {
        old_cap = class_sizes[hdr->size] - sizeof(alloc_hdr_t);
    } else if (hdr->magic == HEAP_MAGIC_BIG) {
        old_cap = (size_t)hdr->size * PAGE_SIZE - sizeof(alloc_hdr_t);
    } else {
        kpanic("krealloc: corrupt header at %p", ptr);
    }
    if (new_size <= old_cap) return ptr;
    void *nptr = kmalloc(new_size);
    if (!nptr) return NULL;
    memcpy(nptr, ptr, old_cap);
    kfree(ptr);
    return nptr;
}

char *kstrdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *p = (char *)kmalloc(n);
    if (p) memcpy(p, s, n);
    return p;
}
