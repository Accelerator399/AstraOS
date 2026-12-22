#ifndef ASTRA_MM_H
#define ASTRA_MM_H

#include "types.h"
#include "arch.h"

/* Physical Memory Manager (Buddy + Per-Frame Refcounting) */
void     pmm_init(paddr_t start0, paddr_t end0, paddr_t start1, paddr_t end1);
paddr_t  pmm_alloc_page(void);
paddr_t  pmm_alloc_exec_page(void);
paddr_t  pmm_alloc_pages(size_t count);
void     pmm_mark_exec(paddr_t pa);
void     pmm_free_page(paddr_t pa);
void     pmm_free_pages(paddr_t pa, size_t count);
void     pmm_ref_inc(paddr_t pa);
uint32_t pmm_ref_dec(paddr_t pa);
uint32_t pmm_ref_get(paddr_t pa);
size_t   pmm_total_pages(void);
size_t   pmm_free_pages_count(void);

/* Kernel Heap (Slab + Page-Backed Arena) */
void    heap_init(void);
void   *kmalloc(size_t size);
void   *kzalloc(size_t size);
void   *krealloc(void *ptr, size_t new_size);
void    kfree(void *ptr);
char   *kstrdup(const char *s);

/* Virtual Memory Manager (VMA + Copy-on-Write + Demand Paging) */
#define VMA_PROT_READ   (1U << 0)
#define VMA_PROT_WRITE  (1U << 1)
#define VMA_PROT_EXEC   (1U << 2)

#define VMA_MAP_SHARED    0x01
#define VMA_MAP_PRIVATE   0x02
#define VMA_MAP_FIXED     0x10
#define VMA_MAP_ANONYMOUS 0x20
#define VMA_LOCKED        (1U << 28)
#define VMA_WIPEONFORK    (1U << 29)

struct vnode;

typedef struct vma {
    vaddr_t      start;       /* Page-aligned inclusive start */
    vaddr_t      end;         /* Page-aligned exclusive end */
    uint32_t     prot;        /* VMA_PROT_* */
    uint32_t     flags;       /* VMA_MAP_* */
    struct vnode *vn;         /* Backing vnode (NULL for anonymous) */
    off_t        file_off;    /* Offset into backing vnode */
    size_t       file_size;   /* Bytes valid in file from file_off (0 = full VMA) */
    struct vma  *prev;
    struct vma  *next;
} vma_t;

typedef struct mm_struct {
    paddr_t  pgtbl_pa;
    vma_t   *vmas;
    vma_t   *vmas_tail;
    vma_t   *vma_cache;
    vma_t   *mmap_hint_vma;
    size_t   total_mapped;
    vaddr_t  brk_start;
    vaddr_t  brk_cur;
    vaddr_t  mmap_cursor;
    size_t   locked_pages;
    bool     mlockall_future;
    uint32_t refcount;
} mm_struct_t;

mm_struct_t *mm_create(void);
mm_struct_t *mm_clone_cow(mm_struct_t *src);
void         mm_destroy(mm_struct_t *mm);
void         mm_ref(mm_struct_t *mm);
void         mm_unref(mm_struct_t *mm);

vma_t       *vma_alloc(void);
void         vma_free(vma_t *v);
vma_t       *mm_find_vma(mm_struct_t *mm, vaddr_t va);
int          mm_add_vma(mm_struct_t *mm, vaddr_t start, vaddr_t end,
                        uint32_t prot, uint32_t flags,
                        struct vnode *vn, off_t file_off, size_t file_size);
int          mm_add_vma_no_overlap(mm_struct_t *mm, vaddr_t start, vaddr_t end,
                                   uint32_t prot, uint32_t flags,
                                   struct vnode *vn, off_t file_off, size_t file_size);
int          mm_remove_range(mm_struct_t *mm, vaddr_t start, vaddr_t end);
int          mm_protect_range(mm_struct_t *mm, vaddr_t start, vaddr_t end, uint32_t prot);
vaddr_t      mm_find_free_area(mm_struct_t *mm, size_t len, vaddr_t hint);
int          mm_handle_fault(mm_struct_t *mm, vaddr_t va, bool is_write, bool is_exec);

/* Safe user memory copy helpers */
int          copy_from_user(void *kdst, vaddr_t usrc, size_t len);
int          copy_to_user(vaddr_t udst, const void *ksrc, size_t len);
int          copy_str_from_user(char *kdst, vaddr_t usrc, size_t maxlen);
int          uaccess_is_zero(vaddr_t usrc, size_t len);
int          mm_ensure_user_writable(mm_struct_t *mm, vaddr_t va, size_t len);
int          mm_ensure_user_readable(mm_struct_t *mm, vaddr_t va, size_t len);
size_t       mm_loan_pages(mm_struct_t *mm, vaddr_t va, size_t npages,
                           paddr_t *out_pas, bool *src_modified);
int          mm_adopt_pages(mm_struct_t *mm, vaddr_t va, size_t npages,
                            const paddr_t *pas);
void         shm_cleanup_all(void);
void         shm_on_mm_clone(mm_struct_t *src, mm_struct_t *dst);
void         shm_on_mm_destroy(mm_struct_t *mm);
void         mm_sync_shared_range(mm_struct_t *mm, vaddr_t start, vaddr_t end);
void         mm_sync_vnode(struct vnode *vn);
void         mm_notify_vnode_write(struct vnode *vn, const void *buf, size_t len, off_t off);
void         mm_shared_file_page_inc(struct vnode *vn, off_t foff, paddr_t pa);
void         mm_invalidate_vnode_cache(struct vnode *vn);
void         mm_invalidate_vnode_range(struct vnode *vn, off_t off, size_t len);

#endif /* ASTRA_MM_H */
