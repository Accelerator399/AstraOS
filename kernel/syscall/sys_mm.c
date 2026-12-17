#include "syscall.h"
#include "mm.h"
#include "fs.h"
#include "proc.h"
#include "string.h"
#include "errno.h"

/*
 * Memory Management Syscalls: brk, mmap, munmap, mprotect, mremap, madvise, msync
 * Backed by AstraOS VMA + Lazy Demand Paging + Copy-on-Write Engine.
 */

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
