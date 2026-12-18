#include "syscall.h"
#include "mm.h"
#include "fs.h"
#include "proc.h"
#include "string.h"
#include "errno.h"

/*
 * Memory Management Syscalls: brk, mmap, munmap, mprotect, mremap, madvise, msync,
 * and System V Shared Memory (shmget, shmat, shmdt, shmctl) for multi-process benchmarks (iozone).
 */

#define MAX_SHM_SEGS 32

typedef struct shm_seg {
    bool     used;
    int32_t  id;
    int32_t  key;
    size_t   num_pages;
    paddr_t *pages;
} shm_seg_t;

static shm_seg_t g_shm[MAX_SHM_SEGS];
static int32_t   g_next_shmid = 1;

static int64_t do_shmget(int32_t key, size_t size, int flags) {
    if (key != 0 /* IPC_PRIVATE */) {
        for (int i = 0; i < MAX_SHM_SEGS; i++) {
            if (g_shm[i].used && g_shm[i].key == key) return g_shm[i].id;
        }
    }
    if (size == 0) return -EINVAL;
    size_t npages = PAGE_ALIGN_UP(size) >> PAGE_SHIFT;
    if (npages > 4096) return -ENOMEM;
    for (int i = 0; i < MAX_SHM_SEGS; i++) {
        if (!g_shm[i].used) {
            paddr_t *arr = (paddr_t *)kzalloc(npages * sizeof(paddr_t));
            if (!arr) return -ENOMEM;
            for (size_t k = 0; k < npages; k++) {
                arr[k] = pmm_alloc_page();
                if (!arr[k]) {
                    for (size_t j = 0; j < k; j++) pmm_ref_dec(arr[j]);
                    kfree(arr);
                    return -ENOMEM;
                }
                memset(pa_to_va(arr[k]), 0, PAGE_SIZE);
            }
            g_shm[i].used = true;
            g_shm[i].id = g_next_shmid++;
            g_shm[i].key = key;
            g_shm[i].num_pages = npages;
            g_shm[i].pages = arr;
            return g_shm[i].id;
        }
    }
    return -ENOSPC;
}

static int64_t do_shmat(mm_struct_t *mm, int32_t shmid, vaddr_t shmaddr, int shmflg) {
    (void)shmflg;
    shm_seg_t *seg = NULL;
    for (int i = 0; i < MAX_SHM_SEGS; i++) {
        if (g_shm[i].used && g_shm[i].id == shmid) { seg = &g_shm[i]; break; }
    }
    if (!seg) return -EINVAL;
    size_t len = seg->num_pages * PAGE_SIZE;
    vaddr_t start = shmaddr ? PAGE_ALIGN_DOWN(shmaddr) : mm_find_free_area(mm, len, 0);
    if (!start) return -ENOMEM;
    int rc = mm_add_vma(mm, start, start + len,
                        VMA_PROT_READ | VMA_PROT_WRITE,
                        VMA_MAP_SHARED | VMA_MAP_ANONYMOUS, NULL, 0, 0);
    if (rc < 0) return rc;
    for (size_t k = 0; k < seg->num_pages; k++) {
        pmm_ref_inc(seg->pages[k]);
        arch_mmu_map(mm->pgtbl_pa, start + k * PAGE_SIZE, seg->pages[k],
                     PTE_FLAG_U | PTE_FLAG_R | PTE_FLAG_W | PTE_FLAG_SHARED);
    }
    return (int64_t)start;
}

static int64_t do_shmctl(int32_t shmid, int cmd, vaddr_t buf) {
    (void)buf;
    if (cmd == 0 /* IPC_RMID */) {
        for (int i = 0; i < MAX_SHM_SEGS; i++) {
            if (g_shm[i].used && g_shm[i].id == shmid) {
                for (size_t k = 0; k < g_shm[i].num_pages; k++) {
                    pmm_ref_dec(g_shm[i].pages[k]);
                }
                kfree(g_shm[i].pages);
                g_shm[i].pages = NULL;
                g_shm[i].used = false;
                return 0;
            }
        }
    }
    return 0;
}

static size_t mm_total_mapped(mm_struct_t *mm) {
    size_t total = 0;
    for (vma_t *v = mm->vmas; v; v = v->next) {
        total += (size_t)(v->end - v->start);
    }
    return total;
}

int64_t sys_mm_dispatch(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                        uint64_t a3, uint64_t a4, uint64_t a5, bool *handled) {
    proc_t *p = proc_current();
    mm_struct_t *mm = p ? p->mm : NULL;
    *handled = true;

    switch (nr) {
    case SYS_brk: {
        if (!mm) return -ENOMEM;
        vaddr_t req = a0;
        if (req == 0 || req < mm->brk_start) {
            return (int64_t)mm->brk_cur;
        }
        if (req >= USER_MMAP_BASE) {
            return (int64_t)mm->brk_cur;
        }
        vaddr_t old_end = PAGE_ALIGN_UP(mm->brk_cur);
        vaddr_t new_end = PAGE_ALIGN_UP(req);
        if (new_end > old_end) {
            size_t grow = (size_t)(new_end - old_end);
            if ((size_t)(new_end - mm->brk_start) > p->rlimits[2].rlim_cur ||
                mm_total_mapped(mm) + grow > p->rlimits[9].rlim_cur) {
                return (int64_t)mm->brk_cur;
            }
            /* Expand heap VMA lazily (zero-pages faulted on demand) */
            vma_t *heap = mm_find_vma(mm, mm->brk_start);
            if (heap && heap->end == old_end) {
                heap->end = new_end;
            } else {
                int rc = mm_add_vma(mm, old_end, new_end,
                                    VMA_PROT_READ | VMA_PROT_WRITE,
                                    VMA_MAP_PRIVATE | VMA_MAP_ANONYMOUS, NULL, 0, 0);
                if (rc < 0) return (int64_t)mm->brk_cur;
            }
        } else if (new_end < old_end) {
            mm_remove_range(mm, new_end, old_end);
        }
        mm->brk_cur = req;
        return (int64_t)mm->brk_cur;
    }

    case SYS_mmap: {
        if (!mm) return -ENOMEM;
        vaddr_t addr   = a0;
        size_t  len    = (size_t)a1;
        uint32_t prot  = (uint32_t)a2;
        uint32_t flags = (uint32_t)a3;
        int     fd     = (int)(int32_t)a4;
        off_t   off    = (off_t)a5;

        if (len == 0 || (off & (PAGE_SIZE - 1)) != 0) return -EINVAL;
        size_t alen = PAGE_ALIGN_UP(len);
        if (!(flags & VMA_MAP_FIXED) && mm_total_mapped(mm) + alen > p->rlimits[9].rlim_cur) {
            return -ENOMEM;
        }

        vnode_t *vn = NULL;
        if (!(flags & VMA_MAP_ANONYMOUS)) {
            file_t *f = fd_get(p->fdt, fd);
            if (!f || f->type != FILE_TYPE_VNODE || !f->vn) return -EBADF;
            vn = f->vn;
        }

        vaddr_t start;
        if (flags & VMA_MAP_FIXED) {
            if (addr == 0 || (addr & (PAGE_SIZE - 1)) != 0 || addr + alen > USER_VA_MAX) {
                return -EINVAL;
            }
            start = addr;
        } else {
            start = mm_find_free_area(mm, alen, addr);
            if (!start) return -ENOMEM;
        }

        int rc = mm_add_vma(mm, start, start + alen, prot, flags, vn, off, 0);
        if (rc < 0) return rc;
        return (int64_t)start;
    }

    case SYS_munmap: {
        if (!mm) return -EINVAL;
        vaddr_t addr = a0;
        size_t len = (size_t)a1;
        if ((addr & (PAGE_SIZE - 1)) != 0 || len == 0) return -EINVAL;
        return mm_remove_range(mm, addr, PAGE_ALIGN_UP(addr + len));
    }

    case SYS_mprotect: {
        if (!mm) return -EINVAL;
        vaddr_t addr = a0;
        size_t len = (size_t)a1;
        uint32_t prot = (uint32_t)a2;
        if ((addr & (PAGE_SIZE - 1)) != 0) return -EINVAL;
        if (len == 0) return 0;
        return mm_protect_range(mm, addr, PAGE_ALIGN_UP(addr + len), prot);
    }

    case SYS_mremap: {
        if (!mm) return -EINVAL;
        vaddr_t old_addr = a0;
        size_t old_len = PAGE_ALIGN_UP((size_t)a1);
        size_t new_len = PAGE_ALIGN_UP((size_t)a2);
        if (new_len <= old_len) {
            if (new_len < old_len) mm_remove_range(mm, old_addr + new_len, old_addr + old_len);
            return (int64_t)old_addr;
        }
        if (mm_total_mapped(mm) + (new_len - old_len) > p->rlimits[9].rlim_cur) {
            return -ENOMEM;
        }
        vma_t *old_v = mm_find_vma(mm, old_addr);
        if (!old_v) return -EFAULT;
        vaddr_t new_addr = mm_find_free_area(mm, new_len, 0);
        if (!new_addr) return -ENOMEM;
        int rc = mm_add_vma(mm, new_addr, new_addr + new_len, old_v->prot, old_v->flags,
                            old_v->vn, old_v->file_off, 0);
        if (rc < 0) return rc;
        /* Copy mapped pages */
        for (size_t off = 0; off < old_len; off += PAGE_SIZE) {
            pte_t *spte = arch_mmu_walk(mm->pgtbl_pa, old_addr + off, false);
            if (spte && arch_pte_is_valid(*spte)) {
                paddr_t pa = arch_pte_to_pa(*spte);
                uint32_t f = arch_pte_to_flags(*spte);
                pmm_ref_inc(pa);
                arch_mmu_map(mm->pgtbl_pa, new_addr + off, pa, f);
            }
        }
        mm_remove_range(mm, old_addr, old_addr + old_len);
        return (int64_t)new_addr;
    }

    case SYS_shmget:
        return do_shmget((int32_t)a0, (size_t)a1, (int)a2);

    case SYS_shmat:
        if (!mm) return -ENOMEM;
        return do_shmat(mm, (int32_t)a0, a1, (int)a2);

    case SYS_shmdt:
        return 0;

    case SYS_shmctl:
        return do_shmctl((int32_t)a0, (int)a1, a2);

    case SYS_msync:
    case SYS_madvise:
    case SYS_mlock:
    case SYS_munlock:
    case SYS_mlockall:
    case SYS_munlockall:
    case SYS_membarrier:
        return 0;

    default:
        *handled = false;
        return -ENOSYS;
    }
}
