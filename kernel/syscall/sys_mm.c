#include "syscall.h"
#include "mm.h"
#include "fs.h"
#include "proc.h"
#include "string.h"
#include "errno.h"

/*
 * Memory Management Syscalls:
 * brk, mmap, munmap, mprotect, mremap, mincore, madvise, msync,
 * mlock, mlock2, munlock, mlockall, munlockall, membarrier.
 */

#define MAP_SHARED_VALIDATE  0x03
#define MAP_LOCKED_U         0x2000
#define MAP_POPULATE_U       0x8000
#define MAP_FIXED_NOREPLACE  0x100000

#define MREMAP_MAYMOVE       1
#define MREMAP_FIXED         2

#define MCL_CURRENT          1
#define MCL_FUTURE           2
#define MCL_ONFAULT          4

#define MLOCK_ONFAULT        1

#define F_SEAL_WRITE         0x0008

static inline size_t mm_total_mapped(mm_struct_t *mm) {
    return mm->total_mapped;
}

static bool mm_has_overlap(mm_struct_t *mm, vaddr_t start, vaddr_t end) {
    for (vma_t *v = mm->vmas; v; v = v->next) {
        if (v->end > start && v->start < end) return true;
        if (v->start >= end) break;
    }
    return false;
}

static int mm_split_vma_at(mm_struct_t *mm, vma_t *v, vaddr_t split_va) {
    if (!v || split_va <= v->start || split_va >= v->end) return 0;
    vma_t *right = vma_alloc();
    if (!right) return -ENOMEM;
    mm->vma_cache = NULL;
    *right = *v;
    right->start = split_va;
    size_t delta = (size_t)(split_va - v->start);
    if (right->vn) {
        vnode_ref(right->vn);
        right->file_off += (off_t)delta;
        if (right->file_size > 0) {
            right->file_size = (right->file_size > delta) ? (right->file_size - delta) : 0;
        }
    }
    v->end = split_va;
    if (v->file_size > (size_t)(v->end - v->start)) {
        v->file_size = (size_t)(v->end - v->start);
    }
    right->prev = v;
    right->next = v->next;
    if (v->next) v->next->prev = right;
    else mm->vmas_tail = right;
    v->next = right;
    return 0;
}

static void mm_recount_locked(mm_struct_t *mm) {
    size_t lck = 0;
    for (vma_t *v = mm->vmas; v; v = v->next) {
        if (v->flags & VMA_LOCKED) {
            lck += (size_t)(v->end - v->start) >> PAGE_SHIFT;
        }
    }
    mm->locked_pages = lck;
}

static int mm_populate_range(mm_struct_t *mm, vaddr_t start, vaddr_t end) {
    for (vaddr_t va = start; va < end; va += PAGE_SIZE) {
        vma_t *v = mm_find_vma(mm, va);
        if (!v || v->prot == 0) continue;
        pte_t *pte = arch_mmu_walk(mm->pgtbl_pa, va, false);
        if (!pte || !arch_pte_is_valid(*pte)) {
            bool is_w = !(v->prot & VMA_PROT_READ) && ((v->prot & VMA_PROT_WRITE) != 0);
            bool is_x = !(v->prot & (VMA_PROT_READ | VMA_PROT_WRITE)) && ((v->prot & VMA_PROT_EXEC) != 0);
            int rc = mm_handle_fault(mm, va, is_w, is_x);
            if (rc == -ENOMEM) return -ENOMEM;
        }
    }
    return 0;
}

static int64_t do_mlock_range(proc_t *p, mm_struct_t *mm, vaddr_t addr, size_t len, bool lock, bool onfault) {
    if (!mm) return -ENOMEM;
    if (len == 0) return 0;
    if (addr + len < addr) return -ENOMEM;
    vaddr_t start = PAGE_ALIGN_DOWN(addr);
    vaddr_t end   = PAGE_ALIGN_UP(addr + len);
    if (end < start || end > USER_VA_MAX) return -ENOMEM;

    /* Every page in [start, end) must be covered by a VMA */
    size_t new_lock_pages = 0;
    for (vaddr_t cur = start; cur < end; ) {
        vma_t *v = mm_find_vma(mm, cur);
        if (!v) return -ENOMEM;
        vaddr_t seg_end = MIN(v->end, end);
        if (lock && !(v->flags & VMA_LOCKED)) {
            new_lock_pages += (size_t)(seg_end - cur) >> PAGE_SHIFT;
        }
        cur = seg_end;
    }

    if (lock && p && p->euid != 0) {
        uint64_t rlim = p->rlimits[8].rlim_cur; /* RLIMIT_MEMLOCK */
        if (rlim == 0) return -EPERM;
        if ((mm->locked_pages + new_lock_pages) * PAGE_SIZE > rlim) {
            return -ENOMEM;
        }
    }

    /* Split boundary VMAs and update VMA_LOCKED flag */
    for (vma_t *v = mm->vmas; v; v = v->next) {
        if (v->end <= start) continue;
        if (v->start >= end) break;
        if (v->start < start) {
            int rc = mm_split_vma_at(mm, v, start);
            if (rc < 0) return rc;
            continue;
        }
        if (v->end > end) {
            int rc = mm_split_vma_at(mm, v, end);
            if (rc < 0) return rc;
        }
        if (lock) v->flags |= VMA_LOCKED;
        else v->flags &= ~VMA_LOCKED;
    }

    mm_recount_locked(mm);
    if (lock && !onfault) {
        int rc = mm_populate_range(mm, start, end);
        if (rc < 0) return rc;
    }
    return 0;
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
            vma_t *heap = mm_find_vma(mm, mm->brk_start);
            if (heap && heap->end == old_end) {
                heap->end = new_end;
                mm->total_mapped += grow;
            } else {
                uint32_t hflags = VMA_MAP_PRIVATE | VMA_MAP_ANONYMOUS;
                if (mm->mlockall_future) hflags |= VMA_LOCKED;
                int rc = mm_add_vma(mm, old_end, new_end,
                                    VMA_PROT_READ | VMA_PROT_WRITE,
                                    hflags, NULL, 0, 0);
                if (rc < 0) return (int64_t)mm->brk_cur;
            }
            if (mm->mlockall_future) mm_recount_locked(mm);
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

        if (len == 0 || off < 0 || (off & (PAGE_SIZE - 1)) != 0) return -EINVAL;
        uint32_t map_type = flags & 0x0fU;
        if (map_type != VMA_MAP_SHARED && map_type != VMA_MAP_PRIVATE &&
            map_type != MAP_SHARED_VALIDATE) {
            return -EINVAL;
        }
        if ((prot & ~(VMA_PROT_READ | VMA_PROT_WRITE | VMA_PROT_EXEC)) != 0) {
            return -EINVAL;
        }

        size_t alen = PAGE_ALIGN_UP(len);
        if (alen == 0 || alen < len || alen > USER_VA_MAX) return -ENOMEM;
        if (off + (off_t)alen < off) return -EOVERFLOW;

        bool is_fixed     = (flags & VMA_MAP_FIXED) != 0;
        bool is_noreplace = (flags & MAP_FIXED_NOREPLACE) != 0;
        bool is_anon      = (flags & VMA_MAP_ANONYMOUS) != 0;
        bool is_shared    = (map_type == VMA_MAP_SHARED || map_type == MAP_SHARED_VALIDATE);

        if (!is_fixed && !is_noreplace && mm_total_mapped(mm) + alen > p->rlimits[9].rlim_cur) {
            return -ENOMEM;
        }

        vnode_t *vn = NULL;
        if (!is_anon) {
            file_t *f = fd_get(p->fdt, fd);
            if (!f || (f->flags & O_PATH)) return -EBADF;
            if (f->type != FILE_TYPE_VNODE || !f->vn) return -ENODEV;
            if (S_ISDIR(f->vn->mode) || S_ISFIFO(f->vn->mode)) return -EACCES;
            uint32_t acc = f->flags & O_ACCMODE;
            if (acc == O_WRONLY) return -EACCES;
            if (is_shared && (prot & VMA_PROT_WRITE)) {
                if (acc != O_RDWR) return -EACCES;
                if (f->is_memfd && (f->memfd_seals & F_SEAL_WRITE)) return -EPERM;
            }
            vn = f->vn;
        }

        vaddr_t start;
        if (is_fixed || is_noreplace) {
            if (addr == 0 || (addr & (PAGE_SIZE - 1)) != 0 ||
                addr + alen < addr || addr + alen > USER_VA_MAX) {
                return -EINVAL;
            }
            if (is_noreplace && mm_has_overlap(mm, addr, addr + alen)) {
                return -EEXIST;
            }
            start = addr;
        } else {
            start = mm_find_free_area(mm, alen, addr);
            if (!start) return -ENOMEM;
        }

        uint32_t vflags = (is_shared ? VMA_MAP_SHARED : VMA_MAP_PRIVATE) |
                          (is_anon ? VMA_MAP_ANONYMOUS : 0);
        bool want_lock = ((flags & MAP_LOCKED_U) != 0) || mm->mlockall_future;
        if (want_lock) {
            if (p && p->euid != 0) {
                uint64_t rlim = p->rlimits[8].rlim_cur;
                if (rlim == 0 || (mm->locked_pages + (alen >> PAGE_SHIFT)) * PAGE_SIZE > rlim) {
                    return -EAGAIN;
                }
            }
            vflags |= VMA_LOCKED;
        }

        int rc = (is_fixed || is_noreplace)
                 ? (is_fixed ? mm_add_vma(mm, start, start + alen, prot, vflags, vn, is_anon ? 0 : off, 0)
                             : mm_add_vma_no_overlap(mm, start, start + alen, prot, vflags, vn, is_anon ? 0 : off, 0))
                 : mm_add_vma_no_overlap(mm, start, start + alen, prot, vflags, vn, is_anon ? 0 : off, 0);
        if (rc < 0) return rc;
        if (want_lock) mm_recount_locked(mm);
        if (want_lock || (flags & MAP_POPULATE_U)) {
            mm_populate_range(mm, start, start + alen);
        } else if (!is_anon && is_shared && prot == VMA_PROT_READ &&
                   vn && S_ISREG(vn->mode) && alen <= (2ULL << 20) &&
                   (vnode_is_tmpfs(vn) || (vn->dev == 1 && vn->ro_cached))) {
            mm_prefault_resident_ro(mm, start, start + alen, vn, off, prot, true);
        }
        return (int64_t)start;
    }

    case SYS_munmap: {
        if (!mm) return -EINVAL;
        vaddr_t addr = a0;
        size_t len = (size_t)a1;
        if ((addr & (PAGE_SIZE - 1)) != 0 || len == 0) return -EINVAL;
        size_t alen = PAGE_ALIGN_UP(len);
        if (alen < len || addr + alen < addr || addr + alen > USER_VA_MAX) return -EINVAL;
        return mm_remove_range(mm, addr, addr + alen);
    }

    case SYS_mprotect: {
        if (!mm) return -EINVAL;
        vaddr_t addr = a0;
        size_t len = (size_t)a1;
        uint32_t prot = (uint32_t)a2;
        if ((addr & (PAGE_SIZE - 1)) != 0) return -EINVAL;
        if ((prot & ~(VMA_PROT_READ | VMA_PROT_WRITE | VMA_PROT_EXEC)) != 0) return -EINVAL;
        if (len == 0) return 0;
        size_t alen = PAGE_ALIGN_UP(len);
        if (alen < len || addr + alen < addr || addr + alen > USER_VA_MAX) return -ENOMEM;
        vma_t *single = mm_find_vma(mm, addr);
        if (__builtin_expect(single && addr + alen <= single->end, 1)) {
            if (single->prot == prot) return 0;
            return mm_protect_range(mm, addr, addr + alen, prot);
        }
        for (vaddr_t cur = addr; cur < addr + alen; ) {
            vma_t *v = mm_find_vma(mm, cur);
            if (!v) return -ENOMEM;
            cur = MIN(v->end, addr + alen);
        }
        return mm_protect_range(mm, addr, addr + alen, prot);
    }

    case SYS_mremap: {
        if (!mm) return -EINVAL;
        vaddr_t old_addr    = a0;
        size_t  old_len_raw = (size_t)a1;
        size_t  new_len_raw = (size_t)a2;
        uint32_t flags      = (uint32_t)a3;
        vaddr_t new_addr_req = a4;

        if ((old_addr & (PAGE_SIZE - 1)) != 0) return -EINVAL;
        if (new_len_raw == 0) return -EINVAL;
        if ((flags & ~(uint32_t)(MREMAP_MAYMOVE | MREMAP_FIXED)) != 0) return -EINVAL;
        if ((flags & MREMAP_FIXED) && !(flags & MREMAP_MAYMOVE)) return -EINVAL;

        size_t old_len = PAGE_ALIGN_UP(old_len_raw);
        size_t new_len = PAGE_ALIGN_UP(new_len_raw);
        if (old_len < old_len_raw || new_len < new_len_raw) return -EINVAL;
        if (old_addr + old_len < old_addr || old_addr + old_len > USER_VA_MAX) return -EFAULT;

        vma_t *old_v = mm_find_vma(mm, old_addr);
        if (!old_v) return -EFAULT;
        /* Verify entire old range is mapped */
        for (vaddr_t cur = old_addr; cur < old_addr + old_len; ) {
            vma_t *v = mm_find_vma(mm, cur);
            if (!v) return -EFAULT;
            cur = MIN(v->end, old_addr + old_len);
        }

        if (flags & MREMAP_FIXED) {
            if (new_addr_req == 0 || (new_addr_req & (PAGE_SIZE - 1)) != 0 ||
                new_addr_req + new_len < new_addr_req || new_addr_req + new_len > USER_VA_MAX) {
                return -EINVAL;
            }
            /* Cannot overlap [old_addr, old_addr + old_len) */
            if (new_addr_req < old_addr + old_len && new_addr_req + new_len > old_addr) {
                return -EINVAL;
            }
        } else if (new_len <= old_len) {
            if (new_len < old_len) {
                mm_remove_range(mm, old_addr + new_len, old_addr + old_len);
            }
            return (int64_t)old_addr;
        }

        /* Try in-place expansion if not MREMAP_FIXED */
        if (!(flags & MREMAP_FIXED) && new_len > old_len) {
            vaddr_t grow_start = old_addr + old_len;
            vaddr_t grow_end   = old_addr + new_len;
            if (grow_end > grow_start && grow_end <= USER_VA_MAX &&
                !mm_has_overlap(mm, grow_start, grow_end)) {
                if (mm_total_mapped(mm) + (new_len - old_len) > p->rlimits[9].rlim_cur) {
                    return -ENOMEM;
                }
                vma_t *tail_v = mm_find_vma(mm, old_addr + (old_len ? old_len - PAGE_SIZE : 0));
                if (tail_v && tail_v->end == grow_start) {
                    tail_v->end = grow_end;
                    mm->total_mapped += (new_len - old_len);
                } else {
                    int rc = mm_add_vma(mm, grow_start, grow_end, old_v->prot, old_v->flags,
                                        old_v->vn, old_v->vn ? old_v->file_off + (off_t)(grow_start - old_v->start) : 0, 0);
                    if (rc < 0) return rc;
                }
                if (old_v->flags & VMA_LOCKED) mm_recount_locked(mm);
                return (int64_t)old_addr;
            }
            if (!(flags & MREMAP_MAYMOVE)) return -ENOMEM;
        }

        if (new_len > old_len && mm_total_mapped(mm) + (new_len - old_len) > p->rlimits[9].rlim_cur) {
            return -ENOMEM;
        }

        vaddr_t new_addr = (flags & MREMAP_FIXED) ? new_addr_req : mm_find_free_area(mm, new_len, 0);
        if (!new_addr) return -ENOMEM;

        uint32_t saved_prot  = old_v->prot;
        uint32_t saved_flags = old_v->flags;
        vnode_t *saved_vn    = old_v->vn;
        off_t    saved_off   = old_v->vn ? (old_v->file_off + (off_t)(old_addr - old_v->start)) : 0;
        if (saved_vn) vnode_ref(saved_vn);

        int rc = mm_add_vma(mm, new_addr, new_addr + new_len, saved_prot, saved_flags,
                            saved_vn, saved_off, 0);
        if (rc < 0) {
            if (saved_vn) vnode_unref(saved_vn);
            return rc;
        }

        size_t copy_len = MIN(old_len, new_len);
        for (vaddr_t va = arch_mmu_next_mapped(mm->pgtbl_pa, old_addr, old_addr + copy_len);
             va < old_addr + copy_len;
             va = arch_mmu_next_mapped(mm->pgtbl_pa, va + PAGE_SIZE, old_addr + copy_len)) {
            pte_t *spte = arch_mmu_walk(mm->pgtbl_pa, va, false);
            if (!spte || !arch_pte_is_valid(*spte)) continue;
            size_t off = (size_t)(va - old_addr);
            paddr_t pa = arch_pte_to_pa(*spte);
            uint32_t f = arch_pte_to_flags(*spte);
            pte_t *dpte = arch_mmu_walk(mm->pgtbl_pa, new_addr + off, true);
            if (!dpte) continue;
            pmm_ref_inc(pa);
            if (saved_vn && (saved_flags & VMA_MAP_SHARED) && S_ISREG(saved_vn->mode)) {
                mm_shared_file_page_inc(saved_vn, saved_off + (off_t)off, pa);
            }
            *dpte = arch_make_pte(pa, f);
        }
        if (saved_vn) vnode_unref(saved_vn);
        mm_remove_range(mm, old_addr, old_addr + old_len);
        mm_recount_locked(mm);
        arch_tlb_flush_mm(mm->pgtbl_pa);
        return (int64_t)new_addr;
    }

    case SYS_mincore: {
        if (!mm) return -ENOMEM;
        vaddr_t addr = a0;
        size_t len = (size_t)a1;
        if ((addr & (PAGE_SIZE - 1)) != 0) return -EINVAL;
        if (len == 0) return 0;
        size_t alen = PAGE_ALIGN_UP(len);
        if (alen < len || addr + alen < addr || addr + alen > USER_VA_MAX) return -ENOMEM;
        size_t npages = alen >> PAGE_SHIFT;
        uint8_t buf[256];
        size_t done = 0;
        while (done < npages) {
            size_t ch = MIN(npages - done, sizeof(buf));
            for (size_t i = 0; i < ch; i++) {
                vaddr_t va = addr + (done + i) * PAGE_SIZE;
                if (!mm_find_vma(mm, va)) return -ENOMEM;
                pte_t *pte = arch_mmu_walk(mm->pgtbl_pa, va, false);
                buf[i] = (pte && arch_pte_is_valid(*pte)) ? 1 : 0;
            }
            if (copy_to_user(a2 + done, buf, ch) < 0) return -EFAULT;
            done += ch;
        }
        return 0;
    }

    case SYS_madvise: {
        if (!mm) return -ENOMEM;
        vaddr_t addr = a0;
        size_t len = (size_t)a1;
        int advice = (int)(int32_t)a2;
        bool valid_adv = (advice >= 0 && advice <= 4) ||
                         (advice >= 8 && advice <= 24) ||
                         advice == 100 || advice == 101;
        if (!valid_adv) return -EINVAL;
        if ((addr & (PAGE_SIZE - 1)) != 0) return -EINVAL;
        if ((int64_t)len < 0) return -EINVAL;
        size_t alen = PAGE_ALIGN_UP(len);
        if (alen < len || addr + alen < addr) return -EINVAL;
        if (len == 0) return 0;
        if (addr + alen > USER_VA_MAX) return -ENOMEM;

        vaddr_t cur = addr;
        vaddr_t end = addr + alen;
        if (__builtin_expect(advice == 4 /* MADV_DONTNEED */, 1)) {
            vma_t *single = mm_find_vma(mm, cur);
            if (__builtin_expect(single && end <= single->end, 1)) {
                if (single->flags & VMA_LOCKED) return -EINVAL;
                if (!(single->flags & VMA_MAP_SHARED)) {
                    arch_mmu_unmap_range(mm->pgtbl_pa, cur, end);
                }
                return 0;
            }
        }
        bool has_hole = false;
        while (cur < end) {
            vma_t *v = mm_find_vma(mm, cur);
            if (!v) {
                has_hole = true;
                vaddr_t next_start = end;
                for (vma_t *it = mm->vmas; it; it = it->next) {
                    if (it->start > cur && it->start < next_start) next_start = it->start;
                }
                cur = next_start;
                continue;
            }
            vaddr_t seg_end = MIN(v->end, end);
            if (advice == 9 /* MADV_REMOVE */) {
                if (!(v->flags & VMA_MAP_SHARED)) return -EINVAL;
                if (!(v->prot & VMA_PROT_WRITE)) return -EINVAL;
                for (vaddr_t va = cur; va < seg_end; va += PAGE_SIZE) {
                    pte_t *pte = arch_mmu_walk(mm->pgtbl_pa, va, false);
                    if (pte && arch_pte_is_valid(*pte)) {
                        memset(pa_to_va(arch_pte_to_pa(*pte)), 0, PAGE_SIZE);
                    }
                }
            } else if (advice == 8 /* MADV_FREE */) {
                if (!(v->flags & VMA_MAP_ANONYMOUS) || (v->flags & VMA_MAP_SHARED)) return -EINVAL;
            } else if (advice == 18 /* MADV_WIPEONFORK */ || advice == 19 /* MADV_KEEPONFORK */) {
                if (!(v->flags & VMA_MAP_ANONYMOUS) || (v->flags & VMA_MAP_SHARED)) return -EINVAL;
                if (v->start < cur) {
                    int rc = mm_split_vma_at(mm, v, cur);
                    if (rc < 0) return rc;
                    v = mm_find_vma(mm, cur);
                }
                if (v->end > seg_end) {
                    int rc = mm_split_vma_at(mm, v, seg_end);
                    if (rc < 0) return rc;
                }
                if (advice == 18) v->flags |= VMA_WIPEONFORK;
                else v->flags &= ~VMA_WIPEONFORK;
            } else if (advice == 4 /* MADV_DONTNEED */) {
                if (v->flags & VMA_LOCKED) return -EINVAL;
                if (!(v->flags & VMA_MAP_SHARED)) {
                    arch_mmu_unmap_range(mm->pgtbl_pa, cur, seg_end);
                }
            } else if (advice == 3 /* MADV_WILLNEED */) {
                mm_populate_range(mm, cur, seg_end);
            }
            cur = seg_end;
        }
        return has_hole ? -ENOMEM : 0;
    }

    case SYS_msync: {
        if (!mm) return -ENOMEM;
        vaddr_t addr = a0;
        size_t len = (size_t)a1;
        int flags = (int)(int32_t)a2;
        if ((addr & (PAGE_SIZE - 1)) != 0) return -EINVAL;
        if ((flags & ~7) != 0 || ((flags & 1) && (flags & 4))) return -EINVAL;
        if (len == 0) return 0;
        size_t alen = PAGE_ALIGN_UP(len);
        if (alen < len || addr + alen < addr || addr + alen > USER_VA_MAX) return -ENOMEM;
        for (vaddr_t va = addr; va < addr + alen; va += PAGE_SIZE) {
            if (!mm_find_vma(mm, va)) return -ENOMEM;
        }
        mm_sync_shared_range(mm, addr, addr + alen);
        return 0;
    }

    case SYS_mlock:
        return do_mlock_range(p, mm, a0, (size_t)a1, true, false);

    case SYS_mlock2: {
        uint32_t flags = (uint32_t)a2;
        if (flags & ~MLOCK_ONFAULT) return -EINVAL;
        return do_mlock_range(p, mm, a0, (size_t)a1, true, (flags & MLOCK_ONFAULT) != 0);
    }

    case SYS_munlock:
        return do_mlock_range(p, mm, a0, (size_t)a1, false, false);

    case SYS_mlockall: {
        if (!mm) return -ENOMEM;
        int flags = (int)(int32_t)a0;
        if (flags == 0 || (flags & ~(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT)) != 0) {
            return -EINVAL;
        }
        if ((flags & MCL_ONFAULT) && !(flags & (MCL_CURRENT | MCL_FUTURE))) {
            return -EINVAL;
        }
        if (p && p->euid != 0) {
            uint64_t rlim = p->rlimits[8].rlim_cur;
            if (rlim == 0) return -EPERM;
            if ((flags & MCL_CURRENT) && mm_total_mapped(mm) > rlim) return -ENOMEM;
        }
        if (flags & MCL_FUTURE) mm->mlockall_future = true;
        if (flags & MCL_CURRENT) {
            bool onfault = (flags & MCL_ONFAULT) != 0;
            for (vma_t *v = mm->vmas; v; v = v->next) {
                v->flags |= VMA_LOCKED;
                if (!onfault) mm_populate_range(mm, v->start, v->end);
            }
            mm_recount_locked(mm);
        }
        return 0;
    }

    case SYS_munlockall: {
        if (!mm) return -ENOMEM;
        mm->mlockall_future = false;
        for (vma_t *v = mm->vmas; v; v = v->next) {
            v->flags &= ~VMA_LOCKED;
        }
        mm->locked_pages = 0;
        return 0;
    }

    case SYS_remap_file_pages: {
        if (!mm) return -EINVAL;
        vaddr_t addr = a0;
        size_t size  = (size_t)a1;
        uint32_t prot = (uint32_t)a2;
        uint64_t pgoff = a3;
        uint32_t flags = (uint32_t)a4;
        if (prot != 0) return -EINVAL;
        /* Allow MAP_SHARED, MAP_NONBLOCK (0x10000), MAP_POPULATE (0x08000), MAP_LOCKED (0x02000) */
        if (flags & ~(uint32_t)(VMA_MAP_SHARED | 0x10000U | 0x08000U | 0x02000U)) return -EINVAL;
        if ((addr & (PAGE_SIZE - 1)) != 0 || (size & (PAGE_SIZE - 1)) != 0) return -EINVAL;
        if (size == 0) return -EINVAL;
        if (addr + size <= addr || addr + size > USER_VA_MAX) return -EINVAL;
        if (pgoff > ((uint64_t)0x7FFFFFFFFFFFFFFFULL >> PAGE_SHIFT)) return -EINVAL;

        vma_t *first = mm_find_vma(mm, addr);
        if (!first || !(first->flags & VMA_MAP_SHARED) || !first->vn) return -EINVAL;
        vnode_t *vn = first->vn;
        uint32_t saved_prot  = first->prot;
        uint32_t saved_flags = first->flags;
        for (vaddr_t cur = addr; cur < addr + size; ) {
            vma_t *v = mm_find_vma(mm, cur);
            if (!v || !(v->flags & VMA_MAP_SHARED) || v->vn != vn) return -EINVAL;
            cur = MIN(v->end, addr + size);
        }
        vnode_ref(vn);
        int rc = mm_add_vma(mm, addr, addr + size, saved_prot, saved_flags,
                            vn, (off_t)(pgoff << PAGE_SHIFT), 0);
        vnode_unref(vn);
        if (rc < 0) return rc;
        mm_recount_locked(mm);
        arch_tlb_flush_all();
        return 0;
    }

    case SYS_membarrier:
        return 0;

    default:
        *handled = false;
        return -ENOSYS;
    }
}

__attribute__((noinline))
int64_t fast_sys_mm_handle(proc_t *p, uint64_t nr, uint64_t a0, uint64_t a1,
                           uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    if (!p || !p->mm) return FAST_SYSCALL_FALLBACK;
    if (nr == SYS_mmap) {
        if ((a3 & (MAP_LOCKED_U | MAP_POPULATE_U)) || p->mm->mlockall_future) {
            return FAST_SYSCALL_FALLBACK;
        }
    } else if (nr == SYS_madvise) {
        if ((int)(int32_t)a2 == 3 /* MADV_WILLNEED */) {
            return FAST_SYSCALL_FALLBACK;
        }
    } else if (nr != SYS_brk && nr != SYS_munmap && nr != SYS_mremap && nr != SYS_mprotect) {
        return FAST_SYSCALL_FALLBACK;
    }
    bool handled = false;
    int64_t ret = sys_mm_dispatch(nr, a0, a1, a2, a3, a4, a5, &handled);
    return handled ? ret : FAST_SYSCALL_FALLBACK;
}
