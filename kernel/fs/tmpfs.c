#include "fs.h"
#include "mm.h"
#include "proc.h"
#include "syscall.h"
#include "arch.h"
#include "string.h"
#include "errno.h"

/*
 * Sparse In-Memory Read/Write Temporary Filesystem (tmpfs)
 * - Fast 128-byte inline buffer for tiny files / symlinks
 * - 3-level sparse 4 KiB page tree (256 x 256 x 256 = 64 GiB max per file)
 *   backed directly by pmm_alloc_page() on demand, eliding all-zero page
 *   allocations so huge sparse files and 300 MiB+ loop images consume near-zero RAM.
 */

#define TMPFS_INLINE_MAX   128U
#define TMPFS_L1_ENTRIES   256U
#define TMPFS_L2_ENTRIES   256U
#define TMPFS_L3_ENTRIES   256U
#define TMPFS_L2_SPAN      ((uint64_t)TMPFS_L2_ENTRIES * TMPFS_L3_ENTRIES)
#define TMPFS_MAX_PAGES    ((uint64_t)TMPFS_L1_ENTRIES * TMPFS_L2_ENTRIES * TMPFS_L3_ENTRIES)
#define TMPFS_MAX_SIZE     ((uint64_t)TMPFS_MAX_PAGES * PAGE_SIZE)

typedef struct tmpfs_dirent {
    char                 name[MAX_NAME + 1];
    vnode_t             *vn;
    struct tmpfs_dirent *next;
} tmpfs_dirent_t;

typedef struct tmpfs_node {
    uint8_t         inline_buf[TMPFS_INLINE_MAX];
    bool            uses_pages;
    paddr_t      ***l1;            /* [L1][L2][L3] sparse 3-level page tree */
    uint64_t        alloc_pages;
    tmpfs_dirent_t *children;
    vnode_t        *parent;
} tmpfs_node_t;

static ino_t g_tmpfs_next_ino = 1;
static const vnode_ops_t tmpfs_ops;

_Static_assert(TMPFS_L1_ENTRIES == 256 && TMPFS_L2_ENTRIES == 256 && TMPFS_L3_ENTRIES == 256,
               "tmpfs tree dimensions must be 256 for shift/mask indexing");

static bool buf_is_all_zero(const uint8_t *p, size_t n) {
    size_t i = 0;
    if ((((uintptr_t)p) & 7U) == 0) {
        const uint64_t *q = (const uint64_t *)__builtin_assume_aligned(p, 8);
        size_t nq = n >> 3;
        size_t qi = 0;
        while (qi + 4 <= nq) {
            if ((q[qi] | q[qi + 1] | q[qi + 2] | q[qi + 3]) != 0) return false;
            qi += 4;
        }
        while (qi < nq) {
            if (q[qi] != 0) return false;
            qi++;
        }
        i = nq << 3;
    } else {
        while (i + 8 <= n) {
            uint64_t v;
            memcpy(&v, p + i, 8);
            if (v != 0) return false;
            i += 8;
        }
    }
    while (i < n) {
        if (p[i++] != 0) return false;
    }
    return true;
}

static paddr_t tmpfs_get_page(tmpfs_node_t *tn, uint64_t pgoff, bool alloc) {
    if (pgoff >= TMPFS_MAX_PAGES) return 0;
    uint32_t i1 = (uint32_t)(pgoff >> 16);
    uint32_t i2 = (uint32_t)((pgoff >> 8) & 0xFFU);
    uint32_t i3 = (uint32_t)(pgoff & 0xFFU);

    if (!tn->l1) {
        if (!alloc) return 0;
        tn->l1 = (paddr_t ***)kzalloc(TMPFS_L1_ENTRIES * sizeof(paddr_t **));
        if (!tn->l1) return 0;
    }
    if (!tn->l1[i1]) {
        if (!alloc) return 0;
        tn->l1[i1] = (paddr_t **)kzalloc(TMPFS_L2_ENTRIES * sizeof(paddr_t *));
        if (!tn->l1[i1]) return 0;
    }
    if (!tn->l1[i1][i2]) {
        if (!alloc) return 0;
        tn->l1[i1][i2] = (paddr_t *)kzalloc(TMPFS_L3_ENTRIES * sizeof(paddr_t));
        if (!tn->l1[i1][i2]) return 0;
    }
    if (!tn->l1[i1][i2][i3]) {
        if (!alloc) return 0;
        paddr_t pa = pmm_alloc_page();
        if (!pa) return 0;
        memset(pa_to_va(pa), 0, PAGE_SIZE);
        tn->l1[i1][i2][i3] = pa;
        tn->alloc_pages++;
    }
    return tn->l1[i1][i2][i3];
}

static int tmpfs_attach_page(tmpfs_node_t *tn, uint64_t pgoff, paddr_t pa) {
    if (pgoff >= TMPFS_MAX_PAGES) return -EFBIG;
    uint32_t i1 = (uint32_t)(pgoff >> 16);
    uint32_t i2 = (uint32_t)((pgoff >> 8) & 0xFFU);
    uint32_t i3 = (uint32_t)(pgoff & 0xFFU);

    if (!tn->l1) {
        tn->l1 = (paddr_t ***)kzalloc(TMPFS_L1_ENTRIES * sizeof(paddr_t **));
        if (!tn->l1) return -ENOSPC;
    }
    if (!tn->l1[i1]) {
        tn->l1[i1] = (paddr_t **)kzalloc(TMPFS_L2_ENTRIES * sizeof(paddr_t *));
        if (!tn->l1[i1]) return -ENOSPC;
    }
    if (!tn->l1[i1][i2]) {
        tn->l1[i1][i2] = (paddr_t *)kzalloc(TMPFS_L3_ENTRIES * sizeof(paddr_t));
        if (!tn->l1[i1][i2]) return -ENOSPC;
    }
    tn->l1[i1][i2][i3] = pa;
    tn->alloc_pages++;
    return 0;
}

static void tmpfs_free_page(tmpfs_node_t *tn, uint64_t pgoff) {
    if (!tn->l1 || pgoff >= TMPFS_MAX_PAGES) return;
    uint32_t i1 = (uint32_t)(pgoff >> 16);
    uint32_t i2 = (uint32_t)((pgoff >> 8) & 0xFFU);
    uint32_t i3 = (uint32_t)(pgoff & 0xFFU);
    if (!tn->l1[i1] || !tn->l1[i1][i2] || !tn->l1[i1][i2][i3]) return;
    pmm_ref_dec(tn->l1[i1][i2][i3]);
    tn->l1[i1][i2][i3] = 0;
    if (tn->alloc_pages > 0) tn->alloc_pages--;
}

static void tmpfs_free_all_pages(tmpfs_node_t *tn) {
    if (!tn->l1) return;
    for (uint32_t i1 = 0; i1 < TMPFS_L1_ENTRIES; i1++) {
        paddr_t **l2 = tn->l1[i1];
        if (!l2) continue;
        for (uint32_t i2 = 0; i2 < TMPFS_L2_ENTRIES; i2++) {
            paddr_t *l3 = l2[i2];
            if (!l3) continue;
            for (uint32_t i3 = 0; i3 < TMPFS_L3_ENTRIES; i3++) {
                if (l3[i3]) {
                    pmm_ref_dec(l3[i3]);
                    l3[i3] = 0;
                }
            }
            kfree(l3);
            l2[i2] = NULL;
        }
        kfree(l2);
        tn->l1[i1] = NULL;
    }
    kfree(tn->l1);
    tn->l1 = NULL;
    tn->alloc_pages = 0;
}

static int tmpfs_promote_to_pages(vnode_t *vn) {
    tmpfs_node_t *tn = (tmpfs_node_t *)vn->fs_data;
    if (tn->uses_pages) return 0;
    if (vn->size > 0 && !buf_is_all_zero(tn->inline_buf, (size_t)MIN((uint64_t)vn->size, (uint64_t)TMPFS_INLINE_MAX))) {
        paddr_t pa = tmpfs_get_page(tn, 0, true);
        if (!pa) return -ENOMEM;
        size_t n = (size_t)MIN((uint64_t)vn->size, (uint64_t)TMPFS_INLINE_MAX);
        memcpy(pa_to_va(pa), tn->inline_buf, n);
    }
    tn->uses_pages = true;
    return 0;
}

static vnode_t *tmpfs_new_node_dev(mode_t mode, vnode_t *parent, dev_t dev) {
    vnode_t *vn = (vnode_t *)kzalloc(sizeof(vnode_t));
    tmpfs_node_t *tn = (tmpfs_node_t *)kzalloc(sizeof(tmpfs_node_t));
    if (!vn || !tn) {
        if (vn) kfree(vn);
        if (tn) kfree(tn);
        return NULL;
    }
    tn->parent = parent ? parent : vn;
    vn->ino = g_tmpfs_next_ino++;
    vn->mode = mode;
    vn->nlink = S_ISDIR(mode) ? 2 : 1;
    proc_t *cur = proc_current();
    vn->uid = cur ? cur->fsuid : 0;
    vn->gid = cur ? cur->fsgid : 0;
    vn->dev = parent ? parent->dev : dev;
    vn->atime = vn->mtime = vn->ctime = clock_realtime_sec();
    vn->refcount = 1;
    vn->ops = &tmpfs_ops;
    vn->fs_data = tn;
    return vn;
}

static vnode_t *tmpfs_new_node(mode_t mode, vnode_t *parent) {
    return tmpfs_new_node_dev(mode, parent, 4);
}

static ssize_t tmpfs_read(vnode_t *vn, void *buf, size_t len, off_t off) {
    tmpfs_node_t *tn = (tmpfs_node_t *)vn->fs_data;
    if (off < 0 || off >= vn->size) return 0;
    size_t n = MIN(len, (size_t)(vn->size - off));
    if (n == 0) return 0;

    if (!tn->uses_pages) {
        memcpy(buf, tn->inline_buf + off, n);
        return (ssize_t)n;
    }

    uint8_t *dst = (uint8_t *)buf;
    size_t done = 0;
    uint32_t pg_iters = 0;
    while (done < n) {
        if ((++pg_iters & 15U) == 0) sched_cond_resched_rt();
        uint64_t pos = (uint64_t)off + done;
        uint64_t pgoff = pos >> 12;
        size_t in_pg = (size_t)(pos & 4095ULL);
        size_t chunk = MIN(n - done, PAGE_SIZE - in_pg);
        paddr_t pa = tmpfs_get_page(tn, pgoff, false);
        if (pa) {
            memcpy(dst + done, (uint8_t *)pa_to_va(pa) + in_pg, chunk);
        } else {
            memset(dst + done, 0, chunk);
        }
        done += chunk;
    }
    return (ssize_t)n;
}

static ssize_t tmpfs_write(vnode_t *vn, const void *buf, size_t len, off_t off) {
    tmpfs_node_t *tn = (tmpfs_node_t *)vn->fs_data;
    if (off < 0) return -EINVAL;
    uint64_t end = (uint64_t)off + (uint64_t)len;
    if (end > TMPFS_MAX_SIZE) return -EFBIG;
    if (len == 0) return 0;

    if (!tn->uses_pages && end <= TMPFS_INLINE_MAX) {
        if ((uint64_t)off > (uint64_t)vn->size) {
            memset(tn->inline_buf + vn->size, 0, (size_t)((uint64_t)off - (uint64_t)vn->size));
        }
        memcpy(tn->inline_buf + off, buf, len);
        if ((int64_t)end > vn->size) vn->size = (int64_t)end;
        vn->mtime = vn->ctime = clock_realtime_sec();
        mm_invalidate_vnode_range(vn, off, len);
        return (ssize_t)len;
    }

    if (!tn->uses_pages) {
        int rc = tmpfs_promote_to_pages(vn);
        if (rc < 0) return rc;
    }

    const uint8_t *src = (const uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        uint64_t pos = (uint64_t)off + done;
        uint64_t pgoff = pos >> 12;
        size_t in_pg = (size_t)(pos & 4095ULL);
        size_t chunk = MIN(len - done, PAGE_SIZE - in_pg);

        paddr_t pa = tmpfs_get_page(tn, pgoff, false);
        if (!pa && buf_is_all_zero(src + done, chunk)) {
            /* Keep sparse hole unallocated when writing all zeroes */
            done += chunk;
            continue;
        }
        if (!pa) {
            pa = tmpfs_get_page(tn, pgoff, true);
            if (!pa) return done > 0 ? (ssize_t)done : -ENOSPC;
        }
        memcpy((uint8_t *)pa_to_va(pa) + in_pg, src + done, chunk);
        done += chunk;
    }

    if ((int64_t)end > vn->size) vn->size = (int64_t)end;
    vn->mtime = vn->ctime = clock_realtime_sec();
    mm_invalidate_vnode_range(vn, off, len);
    return (ssize_t)len;
}

static const uint8_t g_tmpfs_zero_page[PAGE_SIZE];

ssize_t tmpfs_read_user(vnode_t *vn, vaddr_t ubuf, size_t len, off_t off) {
    tmpfs_node_t *tn = (tmpfs_node_t *)vn->fs_data;
    if (off < 0 || off >= vn->size) return 0;
    size_t n = MIN(len, (size_t)(vn->size - off));
    if (n == 0) return 0;

    if (!tn->uses_pages) {
        if (copy_to_user(ubuf, tn->inline_buf + off, n) < 0) return -EFAULT;
        return (ssize_t)n;
    }

    size_t done = 0;
    uint32_t pg_iters = 0;
    while (done < n) {
        if ((++pg_iters & 15U) == 0) sched_cond_resched_rt();
        uint64_t pos = (uint64_t)off + done;
        uint64_t pgoff = pos >> 12;
        size_t in_pg = (size_t)(pos & 4095ULL);
        size_t chunk = MIN(n - done, PAGE_SIZE - in_pg);
        paddr_t pa = tmpfs_get_page(tn, pgoff, false);
        const void *src = pa ? (const void *)((const uint8_t *)pa_to_va(pa) + in_pg)
                             : (const void *)g_tmpfs_zero_page;
        if (copy_to_user(ubuf + done, src, chunk) < 0) {
            return done > 0 ? (ssize_t)done : -EFAULT;
        }
        done += chunk;
    }
    return (ssize_t)done;
}

ssize_t tmpfs_write_user(vnode_t *vn, vaddr_t ubuf, size_t len, off_t off) {
    tmpfs_node_t *tn = (tmpfs_node_t *)vn->fs_data;
    if (off < 0) return -EINVAL;
    uint64_t end = (uint64_t)off + (uint64_t)len;
    if (end > TMPFS_MAX_SIZE) return -EFBIG;
    if (len == 0) return 0;

    if (!tn->uses_pages && end <= TMPFS_INLINE_MAX) {
        uint8_t tmp[TMPFS_INLINE_MAX];
        if (copy_from_user(tmp, ubuf, len) < 0) return -EFAULT;
        if ((uint64_t)off > (uint64_t)vn->size) {
            memset(tn->inline_buf + vn->size, 0, (size_t)((uint64_t)off - (uint64_t)vn->size));
        }
        memcpy(tn->inline_buf + off, tmp, len);
        if ((int64_t)end > vn->size) vn->size = (int64_t)end;
        vn->mtime = vn->ctime = clock_realtime_sec();
        mm_invalidate_vnode_range(vn, off, len);
        return (ssize_t)len;
    }

    if (!tn->uses_pages) {
        int rc = tmpfs_promote_to_pages(vn);
        if (rc < 0) return rc;
    }

    paddr_t spare_pa = 0;
    size_t done = 0;
    int err = 0;
    uint32_t pg_iters = 0;
    while (done < len) {
        if ((++pg_iters & 15U) == 0) sched_cond_resched_rt();
        uint64_t pos = (uint64_t)off + done;
        uint64_t pgoff = pos >> 12;
        size_t in_pg = (size_t)(pos & 4095ULL);
        size_t chunk = MIN(len - done, PAGE_SIZE - in_pg);

        paddr_t pa = tmpfs_get_page(tn, pgoff, false);
        if (!pa && in_pg == 0 && chunk == PAGE_SIZE) {
            /* Full-page overwrite into a hole: skip pre-zeroing and reuse spare page on all-zero writes */
            if (!spare_pa) {
                spare_pa = pmm_alloc_page();
                if (!spare_pa) {
                    err = -ENOSPC;
                    break;
                }
            }
            uint8_t *dst = (uint8_t *)pa_to_va(spare_pa);
            if (copy_from_user(dst, ubuf + done, PAGE_SIZE) < 0) {
                err = -EFAULT;
                break;
            }
            if (!buf_is_all_zero(dst, PAGE_SIZE)) {
                int arc = tmpfs_attach_page(tn, pgoff, spare_pa);
                if (arc < 0) {
                    err = arc;
                    break;
                }
                spare_pa = 0;
            }
            done += PAGE_SIZE;
            continue;
        }
        bool newly_alloc = false;
        if (!pa) {
            pa = tmpfs_get_page(tn, pgoff, true);
            if (!pa) {
                err = -ENOSPC;
                break;
            }
            newly_alloc = true;
        }
        uint8_t *dst = (uint8_t *)pa_to_va(pa) + in_pg;
        if (copy_from_user(dst, ubuf + done, chunk) < 0) {
            if (newly_alloc) tmpfs_free_page(tn, pgoff);
            err = -EFAULT;
            break;
        }
        if (newly_alloc && buf_is_all_zero(dst, chunk)) {
            tmpfs_free_page(tn, pgoff);
        }
        done += chunk;
    }
    if (spare_pa) pmm_ref_dec(spare_pa);

    if (done > 0) {
        if (off + (off_t)done > vn->size) vn->size = off + (off_t)done;
        vn->mtime = vn->ctime = clock_realtime_sec();
        mm_invalidate_vnode_range(vn, off, done);
        return (ssize_t)done;
    }
    return err;
}

static int tmpfs_lookup(vnode_t *dir, const char *name, vnode_t **out) {
    tmpfs_node_t *tn = (tmpfs_node_t *)dir->fs_data;
    if (strcmp(name, ".") == 0) { vnode_ref(dir); *out = dir; return 0; }
    if (strcmp(name, "..") == 0) { vnode_ref(tn->parent); *out = tn->parent; return 0; }
    for (tmpfs_dirent_t *de = tn->children; de; de = de->next) {
        if (strcmp(de->name, name) == 0) {
            vnode_ref(de->vn);
            *out = de->vn;
            return 0;
        }
    }
    return -ENOENT;
}

static int tmpfs_add_child(vnode_t *dir, const char *name, vnode_t *child) {
    tmpfs_node_t *tn = (tmpfs_node_t *)dir->fs_data;
    for (tmpfs_dirent_t *de = tn->children; de; de = de->next) {
        if (strcmp(de->name, name) == 0) return -EEXIST;
    }
    tmpfs_dirent_t *de = (tmpfs_dirent_t *)kzalloc(sizeof(tmpfs_dirent_t));
    if (!de) return -ENOMEM;
    strncpy(de->name, name, MAX_NAME);
    de->vn = child;
    vnode_ref(child);
    de->next = tn->children;
    tn->children = de;
    return 0;
}

static int tmpfs_create(vnode_t *dir, const char *name, mode_t mode, vnode_t **out) {
    mode_t ftype = (mode & S_IFMT) ? (mode & S_IFMT) : S_IFREG;
    vnode_t *vn = tmpfs_new_node(ftype | (mode & 07777), dir);
    if (!vn) return -ENOMEM;
    int rc = tmpfs_add_child(dir, name, vn);
    if (rc < 0) { vnode_unref(vn); return rc; }
    vfs_dcache_invalidate();
    *out = vn;
    return 0;
}

static int tmpfs_mkdir(vnode_t *dir, const char *name, mode_t mode, vnode_t **out) {
    vnode_t *vn = tmpfs_new_node(S_IFDIR | (mode & 07777), dir);
    if (!vn) return -ENOMEM;
    int rc = tmpfs_add_child(dir, name, vn);
    if (rc < 0) { vnode_unref(vn); return rc; }
    dir->nlink++;
    vfs_dcache_invalidate();
    *out = vn;
    return 0;
}

static int tmpfs_unlink(vnode_t *dir, const char *name, bool is_dir) {
    tmpfs_node_t *tn = (tmpfs_node_t *)dir->fs_data;
    tmpfs_dirent_t **pp = &tn->children;
    while (*pp) {
        tmpfs_dirent_t *de = *pp;
        if (strcmp(de->name, name) == 0) {
            if (is_dir && !S_ISDIR(de->vn->mode)) return -ENOTDIR;
            if (!is_dir && S_ISDIR(de->vn->mode)) return -EISDIR;
            if (is_dir) {
                tmpfs_node_t *ctn = (tmpfs_node_t *)de->vn->fs_data;
                if (ctn && ctn->children) return -ENOTEMPTY;
                if (dir->nlink > 2) dir->nlink--;
            }
            *pp = de->next;
            if (is_dir) {
                de->vn->nlink = 0;
            } else if (de->vn->nlink > 0) {
                de->vn->nlink--;
            }
            vnode_unref(de->vn);
            kfree(de);
            vfs_dcache_invalidate();
            return 0;
        }
        pp = &de->next;
    }
    return -ENOENT;
}

static int tmpfs_link(vnode_t *dir, const char *name, vnode_t *target) {
    int rc = tmpfs_add_child(dir, name, target);
    if (rc == 0) {
        target->nlink++;
        vfs_dcache_invalidate();
    }
    return rc;
}

static int tmpfs_symlink(vnode_t *dir, const char *name, const char *target) {
    vnode_t *vn = tmpfs_new_node(S_IFLNK | 0777, dir);
    if (!vn) return -ENOMEM;
    tmpfs_write(vn, target, strlen(target), 0);
    int rc = tmpfs_add_child(dir, name, vn);
    vnode_unref(vn);
    if (rc == 0) vfs_dcache_invalidate();
    return rc;
}

static int tmpfs_rename(vnode_t *old_dir, const char *old_name,
                        vnode_t *new_dir, const char *new_name) {
    if (old_dir == new_dir && strcmp(old_name, new_name) == 0) {
        vnode_t *chk = NULL;
        int rc = tmpfs_lookup(old_dir, old_name, &chk);
        if (rc == 0) vnode_unref(chk);
        return rc;
    }

    vnode_t *src = NULL;
    int rc = tmpfs_lookup(old_dir, old_name, &src);
    if (rc < 0) return rc;

    vnode_t *dst = NULL;
    if (tmpfs_lookup(new_dir, new_name, &dst) == 0) {
        if (dst == src) {
            vnode_unref(dst);
            vnode_unref(src);
            return 0;
        }
        bool src_dir = S_ISDIR(src->mode);
        bool dst_dir = S_ISDIR(dst->mode);
        vnode_unref(dst);
        if (src_dir && !dst_dir) { vnode_unref(src); return -ENOTDIR; }
        if (!src_dir && dst_dir) { vnode_unref(src); return -EISDIR; }
        rc = tmpfs_unlink(new_dir, new_name, dst_dir);
        if (rc < 0) { vnode_unref(src); return rc; }
    }

    /* Detach old dirent directly (works even for non-empty directories) */
    tmpfs_node_t *old_tn = (tmpfs_node_t *)old_dir->fs_data;
    tmpfs_dirent_t **pp = &old_tn->children;
    tmpfs_dirent_t *moved = NULL;
    while (*pp) {
        if (strcmp((*pp)->name, old_name) == 0) {
            moved = *pp;
            *pp = moved->next;
            moved->next = NULL;
            break;
        }
        pp = &(*pp)->next;
    }
    if (!moved) { vnode_unref(src); return -ENOENT; }

    strncpy(moved->name, new_name, MAX_NAME);
    moved->name[MAX_NAME] = '\0';
    tmpfs_node_t *new_tn = (tmpfs_node_t *)new_dir->fs_data;
    moved->next = new_tn->children;
    new_tn->children = moved;

    if (S_ISDIR(src->mode) && old_dir != new_dir) {
        tmpfs_node_t *stn = (tmpfs_node_t *)src->fs_data;
        if (stn) stn->parent = new_dir;
        if (old_dir->nlink > 2) old_dir->nlink--;
        new_dir->nlink++;
    }
    vnode_unref(src);
    vfs_dcache_invalidate();
    return 0;
}

static bool tmpfs_is_ancestor(vnode_t *cand, vnode_t *dir) {
    vnode_t *cur = dir;
    for (int depth = 0; cur && depth < 512; depth++) {
        if (cur == cand) return true;
        tmpfs_node_t *tn = (tmpfs_node_t *)cur->fs_data;
        if (!tn || !tn->parent || tn->parent == cur) break;
        cur = tn->parent;
    }
    return false;
}

static int tmpfs_rename_exchange(vnode_t *old_dir, const char *old_name,
                                 vnode_t *new_dir, const char *new_name) {
    tmpfs_node_t *old_tn = (tmpfs_node_t *)old_dir->fs_data;
    tmpfs_node_t *new_tn = (tmpfs_node_t *)new_dir->fs_data;
    tmpfs_dirent_t *de1 = NULL, *de2 = NULL;
    for (tmpfs_dirent_t *d = old_tn->children; d; d = d->next) {
        if (strcmp(d->name, old_name) == 0) { de1 = d; break; }
    }
    if (!de1) return -ENOENT;
    for (tmpfs_dirent_t *d = new_tn->children; d; d = d->next) {
        if (strcmp(d->name, new_name) == 0) { de2 = d; break; }
    }
    if (!de2) return -ENOENT;
    if (de1 == de2 || de1->vn == de2->vn) return 0;

    vnode_t *v1 = de1->vn;
    vnode_t *v2 = de2->vn;
    if (old_dir != new_dir) {
        if (S_ISDIR(v1->mode) && tmpfs_is_ancestor(v1, new_dir)) return -EINVAL;
        if (S_ISDIR(v2->mode) && tmpfs_is_ancestor(v2, old_dir)) return -EINVAL;
    }

    de1->vn = v2;
    de2->vn = v1;

    if (old_dir != new_dir) {
        if (S_ISDIR(v1->mode)) {
            tmpfs_node_t *tn1 = (tmpfs_node_t *)v1->fs_data;
            if (tn1) tn1->parent = new_dir;
            if (old_dir->nlink > 2) old_dir->nlink--;
            new_dir->nlink++;
        }
        if (S_ISDIR(v2->mode)) {
            tmpfs_node_t *tn2 = (tmpfs_node_t *)v2->fs_data;
            if (tn2) tn2->parent = old_dir;
            if (new_dir->nlink > 2) new_dir->nlink--;
            old_dir->nlink++;
        }
    }
    vfs_dcache_invalidate();
    return 0;
}

static int tmpfs_readdir(vnode_t *dir, off_t *off, char *name_out, size_t name_max,
                         ino_t *ino_out, uint8_t *type_out) {
    tmpfs_node_t *tn = (tmpfs_node_t *)dir->fs_data;
    off_t idx = *off;
    if (idx == 0) { strncpy(name_out, ".", name_max); *ino_out = dir->ino; *type_out = DT_DIR; *off = 1; return 1; }
    if (idx == 1) { strncpy(name_out, "..", name_max); *ino_out = tn->parent->ino; *type_out = DT_DIR; *off = 2; return 1; }
    off_t cur = 2;
    for (tmpfs_dirent_t *de = tn->children; de; de = de->next, cur++) {
        if (cur == idx) {
            strncpy(name_out, de->name, name_max - 1);
            name_out[name_max - 1] = '\0';
            *ino_out = de->vn->ino;
            mode_t m = de->vn->mode;
            if (S_ISDIR(m)) *type_out = DT_DIR;
            else if (S_ISLNK(m)) *type_out = DT_LNK;
            else if (S_ISFIFO(m)) *type_out = DT_FIFO;
            else if (S_ISCHR(m)) *type_out = DT_CHR;
            else if (S_ISBLK(m)) *type_out = DT_BLK;
            else if (S_ISSOCK(m)) *type_out = DT_SOCK;
            else *type_out = DT_REG;
            *off = idx + 1;
            return 1;
        }
    }
    return 0;
}

static int tmpfs_readlink(vnode_t *vn, char *buf, size_t max_len) {
    ssize_t r = tmpfs_read(vn, buf, max_len, 0);
    return (int)r;
}

static int tmpfs_truncate(vnode_t *vn, off_t new_size) {
    if (new_size < 0) return -EINVAL;
    if ((uint64_t)new_size > TMPFS_MAX_SIZE) return -EFBIG;
    tmpfs_node_t *tn = (tmpfs_node_t *)vn->fs_data;

    if (!tn->uses_pages) {
        if ((uint64_t)new_size <= TMPFS_INLINE_MAX) {
            if (new_size < vn->size) {
                memset(tn->inline_buf + new_size, 0, (size_t)(vn->size - new_size));
            } else if (new_size > vn->size) {
                memset(tn->inline_buf + vn->size, 0, (size_t)(new_size - vn->size));
            }
            vn->size = new_size;
            vn->mtime = vn->ctime = clock_realtime_sec();
            mm_invalidate_vnode_cache(vn);
            return 0;
        }
        int rc = tmpfs_promote_to_pages(vn);
        if (rc < 0) return rc;
    }

    if (new_size < vn->size && tn->l1) {
        uint64_t first_pg = (uint64_t)new_size / PAGE_SIZE;
        size_t in_pg = (size_t)((uint64_t)new_size % PAGE_SIZE);
        uint64_t old_last_pg = ((uint64_t)vn->size - 1) / PAGE_SIZE;
        if (in_pg > 0) {
            paddr_t pa = tmpfs_get_page(tn, first_pg, false);
            if (pa) memset((uint8_t *)pa_to_va(pa) + in_pg, 0, PAGE_SIZE - in_pg);
            first_pg++;
        }
        for (uint64_t p = first_pg; p <= old_last_pg && p < TMPFS_MAX_PAGES; p++) {
            uint32_t i1 = (uint32_t)(p / TMPFS_L2_SPAN);
            if (!tn->l1[i1]) {
                p = (uint64_t)(i1 + 1) * TMPFS_L2_SPAN - 1;
                continue;
            }
            uint32_t rem = (uint32_t)(p % TMPFS_L2_SPAN);
            uint32_t i2 = rem / TMPFS_L3_ENTRIES;
            if (!tn->l1[i1][i2]) {
                p = (uint64_t)i1 * TMPFS_L2_SPAN + (uint64_t)(i2 + 1) * TMPFS_L3_ENTRIES - 1;
                continue;
            }
            tmpfs_free_page(tn, p);
        }
        if (new_size == 0) {
            tmpfs_free_all_pages(tn);
        }
    }
    vn->size = new_size;
    vn->mtime = vn->ctime = clock_realtime_sec();
    mm_invalidate_vnode_cache(vn);
    return 0;
}

static int tmpfs_stat(vnode_t *vn, struct kstat *st) {
    tmpfs_node_t *tn = (tmpfs_node_t *)vn->fs_data;
    memset(st, 0, sizeof(*st));
    st->st_dev = vn->dev;
    st->st_ino = vn->ino;
    st->st_mode = vn->mode;
    st->st_nlink = vn->nlink;
    st->st_uid = vn->uid;
    st->st_gid = vn->gid;
    st->st_rdev = vn->rdev;
    st->st_size = vn->size;
    st->st_blksize = 4096;
    if (tn && tn->uses_pages) {
        st->st_blocks = (int64_t)(tn->alloc_pages * (PAGE_SIZE / 512));
    } else {
        st->st_blocks = (vn->size + 511) / 512;
    }
    st->st_atime_sec = vn->atime;
    st->st_mtime_sec = vn->mtime;
    st->st_ctime_sec = vn->ctime;
    return 0;
}

static void tmpfs_release(vnode_t *vn) {
    mm_invalidate_vnode_cache(vn);
    tmpfs_node_t *tn = (tmpfs_node_t *)vn->fs_data;
    if (tn) {
        tmpfs_free_all_pages(tn);
        tmpfs_dirent_t *de = tn->children;
        while (de) {
            tmpfs_dirent_t *nx = de->next;
            vnode_unref(de->vn);
            kfree(de);
            de = nx;
        }
        kfree(tn);
    }
    kfree(vn);
}

static const vnode_ops_t tmpfs_ops = {
    .read     = tmpfs_read,
    .write    = tmpfs_write,
    .lookup   = tmpfs_lookup,
    .create   = tmpfs_create,
    .mkdir    = tmpfs_mkdir,
    .unlink   = tmpfs_unlink,
    .link     = tmpfs_link,
    .symlink  = tmpfs_symlink,
    .rename          = tmpfs_rename,
    .rename_exchange = tmpfs_rename_exchange,
    .readdir  = tmpfs_readdir,
    .readlink = tmpfs_readlink,
    .truncate = tmpfs_truncate,
    .stat     = tmpfs_stat,
    .release  = tmpfs_release,
};

vnode_t *tmpfs_create_root_dev(dev_t dev) {
    return tmpfs_new_node_dev(S_IFDIR | 0777, NULL, dev);
}

vnode_t *tmpfs_create_root(void) {
    return tmpfs_new_node_dev(S_IFDIR | 0777, NULL, 4);
}

vnode_t *tmpfs_create_unlinked(mode_t mode) {
    vnode_t *vn = tmpfs_new_node_dev(S_IFREG | (mode & 07777), NULL, 4);
    if (vn) vn->nlink = 0;
    return vn;
}

bool vnode_is_tmpfs(vnode_t *vn) {
    return vn && vn->ops == &tmpfs_ops;
}

paddr_t tmpfs_get_backing_page(vnode_t *vn, uint64_t pgoff, bool alloc) {
    if (!vn || vn->ops != &tmpfs_ops || !vn->fs_data) return 0;
    tmpfs_node_t *tn = (tmpfs_node_t *)vn->fs_data;
    if (!tn->uses_pages) {
        if (!alloc) return 0;
        if (tmpfs_promote_to_pages(vn) < 0) return 0;
    }
    return tmpfs_get_page(tn, pgoff, alloc);
}
