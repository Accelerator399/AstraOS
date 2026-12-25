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

_Static_assert(offsetof(tmpfs_obj_t, vn) == 0, "tmpfs_obj_t.vn must be at offset 0");
_Static_assert(sizeof(vnode_t) == 128, "vnode_t size must be 128");
_Static_assert(offsetof(vnode_t, refcount) == 72, "vnode_t.refcount offset");
_Static_assert(offsetof(vnode_t, fast_dev) == 76, "vnode_t.fast_dev offset");
_Static_assert(offsetof(vnode_t, unlink_dirty) == 77, "vnode_t.unlink_dirty offset");
_Static_assert(offsetof(vnode_t, _vn_pad0) == 78, "vnode_t._vn_pad0 offset");
_Static_assert(offsetof(tmpfs_obj_t, tn) == 128, "tmpfs_obj_t.tn must be at offset 128");

tmpfs_obj_t    *g_tmpfs_obj_free = NULL;
tmpfs_dirent_t *g_tmpfs_de_free = NULL;

static __attribute__((noinline)) void *tmpfs_kmalloc_cold(size_t sz) {
    return kmalloc(sz);
}

static inline uint64_t tmpfs_pack_w0(const char *s, size_t nlen) {
    uint64_t w = 0;
    size_t m = (nlen < 8) ? nlen : 8;
    memcpy(&w, s, m);
    return w;
}

static inline uint32_t tmpfs_name_hash(const char *s, size_t *len_out) {
    size_t n = strlen(s);
    *len_out = n;
    return tmpfs_hash_bytes(s, n);
}

static inline int64_t tmpfs_now_sec(void) {
    uint64_t t = arch_time_ticks();
    if (__builtin_expect(g_rt_sec_valid && (int64_t)(g_rt_next_sec_ticks - t) > 0, 1)) {
        return g_rt_sec_cached;
    }
    return clock_realtime_sec();
}

ino_t g_tmpfs_next_ino = 1;
const vnode_ops_t g_tmpfs_ops;

#define TMPFS_SLAB_BATCH 32

static __attribute__((noinline)) tmpfs_obj_t *tmpfs_alloc_obj_cold(void) {
    size_t count = TMPFS_SLAB_BATCH;
    tmpfs_obj_t *arr = (tmpfs_obj_t *)tmpfs_kmalloc_cold(count * sizeof(tmpfs_obj_t));
    if (!arr) {
        count = 1;
        arr = (tmpfs_obj_t *)tmpfs_kmalloc_cold(sizeof(tmpfs_obj_t));
        if (!arr) return NULL;
    }
    for (size_t i = 0; i < count; i++) {
        tmpfs_obj_t *obj = &arr[i];
        memset(&obj->vn, 0, sizeof(vnode_t));
        obj->vn.ops     = &g_tmpfs_ops;
        obj->vn.fs_data = &obj->tn;
        obj->tn.uses_pages = false;
        obj->tn.direct_pages[0] = 0;
        obj->tn.direct_pages[1] = 0;
        obj->tn.direct_pages[2] = 0;
        obj->tn.direct_pages[3] = 0;
        obj->tn.l1 = NULL;
        obj->tn.alloc_pages = 0;
        obj->tn.children = NULL;
        obj->tn.dir_ht = NULL;
        obj->tn.dir_cnt = 0;
        obj->tn.parent = NULL;
    }
    for (size_t i = count - 1; i >= 1; i--) {
        arr[i].tn.children = (tmpfs_dirent_t *)g_tmpfs_obj_free;
        g_tmpfs_obj_free = &arr[i];
    }
    return &arr[0];
}

static inline tmpfs_obj_t *tmpfs_alloc_obj(void) {
    tmpfs_obj_t *obj = g_tmpfs_obj_free;
    if (__builtin_expect(obj != NULL, 1)) {
        g_tmpfs_obj_free = (tmpfs_obj_t *)obj->tn.children;
        obj->tn.children = NULL;
        return obj;
    }
    return tmpfs_alloc_obj_cold();
}

static inline void tmpfs_free_obj(tmpfs_obj_t *obj) {
    obj->tn.children = (tmpfs_dirent_t *)g_tmpfs_obj_free;
    g_tmpfs_obj_free = obj;
}

static __attribute__((noinline)) tmpfs_dirent_t *tmpfs_alloc_de_cold(void) {
    size_t count = TMPFS_SLAB_BATCH;
    tmpfs_dirent_t *arr = (tmpfs_dirent_t *)tmpfs_kmalloc_cold(count * sizeof(tmpfs_dirent_t));
    if (!arr) {
        return (tmpfs_dirent_t *)tmpfs_kmalloc_cold(sizeof(tmpfs_dirent_t));
    }
    for (size_t i = count - 1; i >= 1; i--) {
        arr[i].next = g_tmpfs_de_free;
        g_tmpfs_de_free = &arr[i];
    }
    return &arr[0];
}

static inline tmpfs_dirent_t *tmpfs_alloc_de(void) {
    tmpfs_dirent_t *de = g_tmpfs_de_free;
    if (__builtin_expect(de != NULL, 1)) {
        g_tmpfs_de_free = de->next;
        return de;
    }
    return tmpfs_alloc_de_cold();
}

static inline void tmpfs_free_de(tmpfs_dirent_t *de) {
    de->next = g_tmpfs_de_free;
    g_tmpfs_de_free = de;
}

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

static inline void tmpfs_mark_unlink_dirty(tmpfs_node_t *tn) {
    tmpfs_obj_t *obj = (tmpfs_obj_t *)((uint8_t *)tn - offsetof(tmpfs_obj_t, tn));
    obj->vn.unlink_dirty = 1;
}

static paddr_t tmpfs_get_page(tmpfs_node_t *tn, uint64_t pgoff, bool alloc) {
    if (pgoff < TMPFS_DIRECT_PAGES) {
        paddr_t pa = tn->direct_pages[pgoff];
        if (!pa && alloc) {
            pa = pmm_alloc_page();
            if (!pa) return 0;
            arch_zero_page(pa_to_va(pa));
            tn->direct_pages[pgoff] = pa;
            tn->alloc_pages++;
            tmpfs_mark_unlink_dirty(tn);
        }
        return pa;
    }
    if (pgoff >= TMPFS_MAX_PAGES) return 0;
    uint32_t i1 = (uint32_t)(pgoff >> 16);
    uint32_t i2 = (uint32_t)((pgoff >> 8) & 0xFFU);
    uint32_t i3 = (uint32_t)(pgoff & 0xFFU);

    if (!tn->l1) {
        if (!alloc) return 0;
        tn->l1 = (paddr_t ***)kzalloc(TMPFS_L1_ENTRIES * sizeof(paddr_t **));
        if (!tn->l1) return 0;
        tmpfs_mark_unlink_dirty(tn);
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
        arch_zero_page(pa_to_va(pa));
        tn->l1[i1][i2][i3] = pa;
        tn->alloc_pages++;
    }
    return tn->l1[i1][i2][i3];
}

static int tmpfs_attach_page(tmpfs_node_t *tn, uint64_t pgoff, paddr_t pa) {
    if (pgoff < TMPFS_DIRECT_PAGES) {
        tn->direct_pages[pgoff] = pa;
        tn->alloc_pages++;
        tmpfs_mark_unlink_dirty(tn);
        return 0;
    }
    if (pgoff >= TMPFS_MAX_PAGES) return -EFBIG;
    uint32_t i1 = (uint32_t)(pgoff >> 16);
    uint32_t i2 = (uint32_t)((pgoff >> 8) & 0xFFU);
    uint32_t i3 = (uint32_t)(pgoff & 0xFFU);

    if (!tn->l1) {
        tn->l1 = (paddr_t ***)kzalloc(TMPFS_L1_ENTRIES * sizeof(paddr_t **));
        if (!tn->l1) return -ENOSPC;
        tmpfs_mark_unlink_dirty(tn);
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
    if (pgoff < TMPFS_DIRECT_PAGES) {
        if (!tn->direct_pages[pgoff]) return;
        pmm_ref_dec(tn->direct_pages[pgoff]);
        tn->direct_pages[pgoff] = 0;
        if (tn->alloc_pages > 0) tn->alloc_pages--;
        return;
    }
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
    for (uint32_t d = 0; d < TMPFS_DIRECT_PAGES; d++) {
        if (tn->direct_pages[d]) {
            pmm_ref_dec(tn->direct_pages[d]);
            tn->direct_pages[d] = 0;
        }
    }
    if (!tn->l1) {
        tn->alloc_pages = 0;
        return;
    }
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

static inline vnode_t *tmpfs_new_node_full(mode_t mode, vnode_t *parent, dev_t dev,
                                           uid_t uid, gid_t gid) {
    tmpfs_obj_t *obj = tmpfs_alloc_obj();
    if (__builtin_expect(!obj, 0)) return NULL;
    vnode_t *vn = &obj->vn;
    obj->tn.parent = parent ? parent : vn;
    int64_t now = tmpfs_now_sec();
    vn->ino      = g_tmpfs_next_ino++;
    vn->mode     = mode;
    vn->nlink    = S_ISDIR(mode) ? 2 : 1;
    vn->uid      = uid;
    vn->gid      = gid;
    vn->dev      = parent ? parent->dev : dev;
    vn->size     = 0;
    vn->atime    = now;
    vn->mtime    = now;
    vn->ctime    = now;
    vn->refcount = 1;
    vn->unlink_dirty = S_ISREG(mode) ? 0 : 1;
    vn->_vn_pad0 = 0;
    return vn;
}

static vnode_t *tmpfs_new_node_dev(mode_t mode, vnode_t *parent, dev_t dev) {
    proc_t *cur = proc_current();
    uid_t uid = cur ? cur->fsuid : 0;
    gid_t gid = cur ? cur->fsgid : 0;
    return tmpfs_new_node_full(mode, parent, dev, uid, gid);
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
        vn->mtime = vn->ctime = tmpfs_now_sec();
        if (__builtin_expect(vn->ro_cached, 0)) {
            mm_invalidate_vnode_range(vn, off, len);
        }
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
        vn->mtime = vn->ctime = tmpfs_now_sec();
        if (__builtin_expect(vn->ro_cached, 0)) {
            mm_invalidate_vnode_range(vn, off, len);
        }
        return (ssize_t)len;
    }

    if (!tn->uses_pages) {
        if (vn->size == 0) {
            tn->uses_pages = true;
        } else {
            int rc = tmpfs_promote_to_pages(vn);
            if (rc < 0) return rc;
        }
    }

    if (__builtin_expect(tn->alloc_pages == 0 && len <= 65536, 1)) {
        if (__builtin_expect(ubuf < PAGE_SIZE || ubuf >= USER_VA_MAX || len > USER_VA_MAX - ubuf, 0)) {
            return -EFAULT;
        }
        proc_t *cur = proc_current();
        int zrc = cur ? mm_uaccess_is_zero_fast(cur->mm, ubuf, len)
                      : arch_uaccess_is_zero((const void *)ubuf, len);
        if (__builtin_expect(zrc < 0, 0)) return -EFAULT;
        if (zrc == 1) {
            if ((int64_t)end > vn->size) vn->size = (int64_t)end;
            vn->mtime = vn->ctime = tmpfs_now_sec();
            if (__builtin_expect(vn->ro_cached, 0)) {
                mm_invalidate_vnode_range(vn, off, len);
            }
            return (ssize_t)len;
        }
    }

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
        if (!pa) {
            int zrc = uaccess_is_zero(ubuf + done, chunk);
            if (zrc < 0) {
                err = zrc;
                break;
            }
            if (zrc == 1) {
                /* Sparse hole write of all zeroes: zero page allocations & zero copies */
                done += chunk;
                continue;
            }
            pa = pmm_alloc_page();
            if (!pa) {
                err = -ENOSPC;
                break;
            }
            uint8_t *pg = (uint8_t *)pa_to_va(pa);
            if (in_pg > 0) memset(pg, 0, in_pg);
            if (in_pg + chunk < PAGE_SIZE) memset(pg + in_pg + chunk, 0, PAGE_SIZE - (in_pg + chunk));
            if (copy_from_user(pg + in_pg, ubuf + done, chunk) < 0) {
                pmm_ref_dec(pa);
                err = -EFAULT;
                break;
            }
            int arc = tmpfs_attach_page(tn, pgoff, pa);
            if (arc < 0) {
                pmm_ref_dec(pa);
                err = arc;
                break;
            }
            done += chunk;
            continue;
        }
        uint8_t *dst = (uint8_t *)pa_to_va(pa) + in_pg;
        if (copy_from_user(dst, ubuf + done, chunk) < 0) {
            err = -EFAULT;
            break;
        }
        done += chunk;
    }

    if (done > 0) {
        if (off + (off_t)done > vn->size) vn->size = off + (off_t)done;
        vn->mtime = vn->ctime = tmpfs_now_sec();
        if (__builtin_expect(vn->ro_cached, 0)) {
            mm_invalidate_vnode_range(vn, off, done);
        }
        return (ssize_t)done;
    }
    return err;
}

static inline bool tmpfs_name_eq_w0(const tmpfs_dirent_t *de, const char *name,
                                    size_t nlen, uint64_t w0) {
    if (de->name_w0 != w0) return false;
    if (__builtin_expect(nlen <= 8, 1)) return true;
    return memcmp(de->name + 8, name + 8, nlen - 8) == 0;
}

static inline tmpfs_dirent_t *tmpfs_dir_find_ent_w0(tmpfs_node_t *tn, const char *name,
                                                    uint32_t h, size_t nlen, uint64_t w0) {
    if (__builtin_expect(tn->dir_ht != NULL, 1)) {
        for (tmpfs_dirent_t *de = tn->dir_ht[h & TMPFS_DIR_HT_MASK]; de; de = de->hnext) {
            if (de->name_w0 == w0 && de->name_len == (uint16_t)nlen &&
                (__builtin_expect(nlen <= 8, 1) ||
                 (de->hash == h && memcmp(de->name + 8, name + 8, nlen - 8) == 0))) {
                return de;
            }
        }
        return NULL;
    }
    for (tmpfs_dirent_t *de = tn->children; de; de = de->next) {
        if (de->name_w0 == w0 && de->name_len == (uint16_t)nlen &&
            (__builtin_expect(nlen <= 8, 1) ||
             (de->hash == h && memcmp(de->name + 8, name + 8, nlen - 8) == 0))) {
            return de;
        }
    }
    return NULL;
}

static inline tmpfs_dirent_t *tmpfs_dir_find_ent(tmpfs_node_t *tn, const char *name,
                                                 uint32_t h, size_t nlen) {
    return tmpfs_dir_find_ent_w0(tn, name, h, nlen, tmpfs_pack_w0(name, nlen));
}

static __attribute__((noinline)) void tmpfs_dir_ht_grow_cold(tmpfs_node_t *tn) {
    tmpfs_dirent_t **ht = (tmpfs_dirent_t **)kzalloc(TMPFS_DIR_HT_SIZE * sizeof(tmpfs_dirent_t *));
    if (!ht) return;
    for (tmpfs_dirent_t *cur = tn->children; cur; cur = cur->next) {
        uint32_t b = cur->hash & TMPFS_DIR_HT_MASK;
        cur->hnext = ht[b];
        ht[b] = cur;
    }
    tn->dir_ht = ht;
}

static inline void tmpfs_dir_link_ent(tmpfs_node_t *tn, tmpfs_dirent_t *de) {
    de->prev = NULL;
    de->next = tn->children;
    if (tn->children) tn->children->prev = de;
    tn->children = de;
    tn->dir_cnt++;
    if (__builtin_expect(tn->dir_ht != NULL, 1)) {
        uint32_t b = de->hash & TMPFS_DIR_HT_MASK;
        de->hnext = tn->dir_ht[b];
        tn->dir_ht[b] = de;
    } else if (__builtin_expect(tn->dir_cnt >= TMPFS_DIR_HT_THRESH, 0)) {
        tmpfs_dir_ht_grow_cold(tn);
    } else {
        de->hnext = NULL;
    }
}

static inline void tmpfs_dir_unlink_ent(tmpfs_node_t *tn, tmpfs_dirent_t *de) {
    if (de->prev) de->prev->next = de->next;
    else tn->children = de->next;
    if (de->next) de->next->prev = de->prev;
    de->prev = NULL;
    de->next = NULL;
    if (tn->dir_ht) {
        tmpfs_dirent_t **hp = &tn->dir_ht[de->hash & TMPFS_DIR_HT_MASK];
        while (*hp) {
            if (*hp == de) {
                *hp = de->hnext;
                break;
            }
            hp = &(*hp)->hnext;
        }
    }
    de->hnext = NULL;
    if (tn->dir_cnt > 0) tn->dir_cnt--;
}

static int tmpfs_lookup(vnode_t *dir, const char *name, vnode_t **out) {
    tmpfs_node_t *tn = (tmpfs_node_t *)dir->fs_data;
    if (name[0] == '.') {
        if (name[1] == '\0') { vnode_ref(dir); *out = dir; return 0; }
        if (name[1] == '.' && name[2] == '\0') { vnode_ref(tn->parent); *out = tn->parent; return 0; }
    }
    size_t nlen = 0;
    uint32_t h = tmpfs_name_hash(name, &nlen);
    tmpfs_dirent_t *de = tmpfs_dir_find_ent(tn, name, h, nlen);
    if (!de) return -ENOENT;
    vnode_ref(de->vn);
    *out = de->vn;
    return 0;
}

static int tmpfs_add_child(vnode_t *dir, const char *name, vnode_t *child) {
    tmpfs_node_t *tn = (tmpfs_node_t *)dir->fs_data;
    size_t nlen = 0;
    uint32_t h = tmpfs_name_hash(name, &nlen);
    if (nlen > MAX_NAME) nlen = MAX_NAME;
    uint64_t w0 = tmpfs_pack_w0(name, nlen);
    if (tmpfs_dir_find_ent_w0(tn, name, h, nlen, w0)) return -EEXIST;
    tmpfs_dirent_t *de = tmpfs_alloc_de();
    if (!de) return -ENOMEM;
    de->hash = h;
    de->name_len = (uint16_t)nlen;
    de->name_w0 = w0;
    memcpy(de->name, name, nlen);
    de->name[nlen] = '\0';
    de->vn = child;
    vnode_ref(child);
    tmpfs_dir_link_ent(tn, de);
    return 0;
}

int tmpfs_open_or_create_w0(vnode_t *dir, const char *name, size_t nlen,
                            uint32_t leaf_hash, uint64_t name_w0, mode_t mode,
                            uid_t uid, gid_t gid, bool excl, bool *created_out,
                            vnode_t **out) {
    tmpfs_node_t *tn = (tmpfs_node_t *)dir->fs_data;
    if (__builtin_expect(nlen > MAX_NAME, 0)) return -ENAMETOOLONG;
    tmpfs_dirent_t *de = tmpfs_dir_find_ent_w0(tn, name, leaf_hash, nlen, name_w0);
    if (__builtin_expect(de != NULL, 0)) {
        if (excl) return -EEXIST;
        de->vn->refcount++;
        *out = de->vn;
        if (created_out) *created_out = false;
        return 0;
    }
    vnode_t *vn = tmpfs_new_node_full(S_IFREG | (mode & 07777), dir, dir->dev, uid, gid);
    if (__builtin_expect(!vn, 0)) return -ENOMEM;
    tmpfs_dirent_t *nde = tmpfs_alloc_de();
    if (__builtin_expect(!nde, 0)) {
        vnode_unref(vn);
        return -ENOMEM;
    }
    nde->hash = leaf_hash;
    nde->name_len = (uint16_t)nlen;
    nde->name_w0 = name_w0;
    if (__builtin_expect(nlen <= 8, 1)) {
        memcpy(nde->name, &name_w0, 8);
        nde->name[nlen] = '\0';
    } else {
        memcpy(nde->name, name, nlen);
        nde->name[nlen] = '\0';
    }
    nde->vn = vn;
    vn->refcount = 2; /* 1 for caller, 1 for dirent */
    tmpfs_dir_link_ent(tn, nde);
    *out = vn;
    if (created_out) *created_out = true;
    return 0;
}

int tmpfs_open_or_create(vnode_t *dir, const char *name, size_t nlen,
                         uint32_t leaf_hash, mode_t mode, uid_t uid, gid_t gid,
                         bool excl, bool *created_out, vnode_t **out) {
    return tmpfs_open_or_create_w0(dir, name, nlen, leaf_hash, tmpfs_pack_w0(name, nlen),
                                   mode, uid, gid, excl, created_out, out);
}

static int tmpfs_create(vnode_t *dir, const char *name, mode_t mode, vnode_t **out) {
    mode_t ftype = (mode & S_IFMT) ? (mode & S_IFMT) : S_IFREG;
    vnode_t *vn = tmpfs_new_node(ftype | (mode & 07777), dir);
    if (!vn) return -ENOMEM;
    int rc = tmpfs_add_child(dir, name, vn);
    if (rc < 0) { vnode_unref(vn); return rc; }
    *out = vn;
    return 0;
}

static int tmpfs_mkdir(vnode_t *dir, const char *name, mode_t mode, vnode_t **out) {
    vnode_t *vn = tmpfs_new_node(S_IFDIR | (mode & 07777), dir);
    if (!vn) return -ENOMEM;
    int rc = tmpfs_add_child(dir, name, vn);
    if (rc < 0) { vnode_unref(vn); return rc; }
    dir->nlink++;
    *out = vn;
    return 0;
}

static __attribute__((noinline)) void tmpfs_unlink_slow_free(vnode_t *vn, bool need_inval) {
    vnode_unref(vn);
    if (__builtin_expect(need_inval, 0)) vfs_dcache_invalidate();
}

int tmpfs_unlink_fast_w0(vnode_t *dir, const char *name, size_t nlen,
                         uint32_t leaf_hash, uint64_t name_w0) {
    tmpfs_node_t *tn = (tmpfs_node_t *)dir->fs_data;
    tmpfs_dirent_t *de = NULL;
    tmpfs_dirent_t **prev_hp = NULL;
    if (__builtin_expect(tn->dir_ht != NULL, 1)) {
        tmpfs_dirent_t **hp = &tn->dir_ht[leaf_hash & TMPFS_DIR_HT_MASK];
        while (*hp) {
            tmpfs_dirent_t *cur = *hp;
            if (cur->name_w0 == name_w0 && cur->name_len == (uint16_t)nlen &&
                (__builtin_expect(nlen <= 8, 1) ||
                 (cur->hash == leaf_hash && memcmp(cur->name + 8, name + 8, nlen - 8) == 0))) {
                de = cur;
                prev_hp = hp;
                break;
            }
            hp = &cur->hnext;
        }
    } else {
        for (tmpfs_dirent_t *cur = tn->children; cur; cur = cur->next) {
            if (cur->name_w0 == name_w0 && cur->name_len == (uint16_t)nlen &&
                (__builtin_expect(nlen <= 8, 1) ||
                 (cur->hash == leaf_hash && memcmp(cur->name + 8, name + 8, nlen - 8) == 0))) {
                de = cur;
                break;
            }
        }
    }
    if (__builtin_expect(!de, 0)) return -ENOENT;
    vnode_t *vn = de->vn;
    if (__builtin_expect((vn->fs_flags & (0x10U | 0x20U)) != 0, 0)) return -EPERM;
    if (__builtin_expect(S_ISDIR(vn->mode), 0)) return -EISDIR;

    /* Single-pass unlink from hash chain & doubly-linked children list */
    if (prev_hp) *prev_hp = de->hnext;
    de->hnext = NULL;
    if (de->prev) de->prev->next = de->next;
    else tn->children = de->next;
    if (de->next) de->next->prev = de->prev;
    de->prev = NULL;
    de->next = NULL;
    if (tn->dir_cnt > 0) tn->dir_cnt--;

    bool need_inval = vn->in_dcache;
    if (vn->nlink > 0) vn->nlink--;
    tmpfs_free_de(de);
    if (__builtin_expect(vn->refcount == 1 && vn->fast_dev == 0 &&
                         vn->unlink_dirty == 0 && !need_inval, 1)) {
        tmpfs_node_t *ctn = &((tmpfs_obj_t *)vn)->tn;
        ctn->uses_pages = false;
        tmpfs_free_obj((tmpfs_obj_t *)vn);
        return 0;
    }
    tmpfs_unlink_slow_free(vn, need_inval);
    return 0;
}

int tmpfs_unlink_fast(vnode_t *dir, const char *name, size_t nlen, uint32_t leaf_hash) {
    return tmpfs_unlink_fast_w0(dir, name, nlen, leaf_hash, tmpfs_pack_w0(name, nlen));
}

static int tmpfs_unlink(vnode_t *dir, const char *name, bool is_dir) {
    tmpfs_node_t *tn = (tmpfs_node_t *)dir->fs_data;
    size_t nlen = 0;
    uint32_t h = tmpfs_name_hash(name, &nlen);
    tmpfs_dirent_t *de = tmpfs_dir_find_ent(tn, name, h, nlen);
    if (!de) return -ENOENT;
    if (de->vn->fs_flags & (0x10U | 0x20U)) return -EPERM;
    if (is_dir && !S_ISDIR(de->vn->mode)) return -ENOTDIR;
    if (!is_dir && S_ISDIR(de->vn->mode)) return -EISDIR;
    if (is_dir) {
        tmpfs_node_t *ctn = (tmpfs_node_t *)de->vn->fs_data;
        if (ctn && ctn->children) return -ENOTEMPTY;
        if (dir->nlink > 2) dir->nlink--;
    }
    tmpfs_dir_unlink_ent(tn, de);
    bool need_inval = is_dir || de->vn->in_dcache;
    if (is_dir) {
        de->vn->nlink = 0;
    } else if (de->vn->nlink > 0) {
        de->vn->nlink--;
    }
    vnode_unref(de->vn);
    tmpfs_free_de(de);
    if (need_inval) vfs_dcache_invalidate();
    return 0;
}

static int tmpfs_link(vnode_t *dir, const char *name, vnode_t *target) {
    int rc = tmpfs_add_child(dir, name, target);
    if (rc == 0) {
        target->nlink++;
        target->unlink_dirty = 1;
    }
    return rc;
}

static int tmpfs_symlink(vnode_t *dir, const char *name, const char *target) {
    vnode_t *vn = tmpfs_new_node(S_IFLNK | 0777, dir);
    if (!vn) return -ENOMEM;
    tmpfs_write(vn, target, strlen(target), 0);
    int rc = tmpfs_add_child(dir, name, vn);
    vnode_unref(vn);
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
    size_t onlen = 0;
    uint32_t oh = tmpfs_name_hash(old_name, &onlen);
    tmpfs_dirent_t *moved = tmpfs_dir_find_ent(old_tn, old_name, oh, onlen);
    if (!moved) { vnode_unref(src); return -ENOENT; }
    tmpfs_dir_unlink_ent(old_tn, moved);

    size_t nnlen = 0;
    moved->hash = tmpfs_name_hash(new_name, &nnlen);
    if (nnlen > MAX_NAME) nnlen = MAX_NAME;
    moved->name_len = (uint16_t)nnlen;
    moved->name_w0 = tmpfs_pack_w0(new_name, nnlen);
    memcpy(moved->name, new_name, nnlen);
    moved->name[nnlen] = '\0';
    tmpfs_node_t *new_tn = (tmpfs_node_t *)new_dir->fs_data;
    tmpfs_dir_link_ent(new_tn, moved);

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

    if (new_size < vn->size && tn->alloc_pages > 0) {
        uint64_t first_pg = (uint64_t)new_size >> PAGE_SHIFT;
        size_t in_pg = (size_t)((uint64_t)new_size & (PAGE_SIZE - 1));
        uint64_t old_last_pg = ((uint64_t)vn->size - 1) >> PAGE_SHIFT;
        if (in_pg > 0) {
            paddr_t pa = tmpfs_get_page(tn, first_pg, false);
            if (pa) memset((uint8_t *)pa_to_va(pa) + in_pg, 0, PAGE_SIZE - in_pg);
            first_pg++;
        }
        for (uint64_t p = first_pg; p <= old_last_pg && p < TMPFS_MAX_PAGES; p++) {
            if (p < TMPFS_DIRECT_PAGES) {
                tmpfs_free_page(tn, p);
                continue;
            }
            if (!tn->l1) break;
            uint32_t i1 = (uint32_t)(p >> 16);
            if (!tn->l1[i1]) {
                p = ((uint64_t)(i1 + 1) << 16) - 1;
                continue;
            }
            uint32_t i2 = (uint32_t)((p >> 8) & 0xFFU);
            if (!tn->l1[i1][i2]) {
                p = ((uint64_t)i1 << 16) + ((uint64_t)(i2 + 1) << 8) - 1;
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
    st->st_dev        = vn->dev;
    st->st_ino        = vn->ino;
    st->st_mode       = vn->mode;
    st->st_nlink      = vn->nlink;
    st->st_uid        = vn->uid;
    st->st_gid        = vn->gid;
    st->st_rdev       = vn->rdev;
    st->__pad1        = 0;
    st->st_size       = vn->size;
    st->st_blksize    = 4096;
    st->__pad2        = 0;
    if (tn && tn->uses_pages) {
        st->st_blocks = (int64_t)(tn->alloc_pages * (PAGE_SIZE / 512));
    } else {
        st->st_blocks = (vn->size + 511) / 512;
    }
    st->st_atime_sec  = vn->atime;
    st->st_atime_nsec = 0;
    st->st_mtime_sec  = vn->mtime;
    st->st_mtime_nsec = 0;
    st->st_ctime_sec  = vn->ctime;
    st->st_ctime_nsec = 0;
    st->__unused[0]   = 0;
    st->__unused[1]   = 0;
    return 0;
}

void tmpfs_fill_statx(vnode_t *vn, struct linux_statx *sx) {
    tmpfs_node_t *tn = (tmpfs_node_t *)vn->fs_data;
    bool has_ff = (S_ISREG(vn->mode) || S_ISDIR(vn->mode));
    sx->stx_mask            = 0x7FFU; /* STATX_BASIC_STATS */
    sx->stx_blksize         = 4096U;
    sx->stx_attributes      = has_ff ? (uint64_t)(vn->fs_flags & 0x74U) : 0ULL;
    sx->stx_nlink           = vn->nlink;
    sx->stx_uid             = vn->uid;
    sx->stx_gid             = vn->gid;
    sx->stx_mode            = (uint16_t)vn->mode;
    sx->__spare0[0]         = 0;
    sx->stx_ino             = vn->ino;
    sx->stx_size            = (uint64_t)vn->size;
    sx->stx_blocks          = (tn && tn->uses_pages)
                              ? (tn->alloc_pages * (PAGE_SIZE / 512))
                              : (uint64_t)((vn->size + 511) / 512);
    sx->stx_attributes_mask = has_ff ? 0x74ULL : 0ULL;
    sx->stx_atime.tv_sec    = vn->atime;
    sx->stx_atime.tv_nsec   = 0;
    sx->stx_atime.__reserved = 0;
    sx->stx_btime.tv_sec    = vn->ctime;
    sx->stx_btime.tv_nsec   = 0;
    sx->stx_btime.__reserved = 0;
    sx->stx_ctime.tv_sec    = vn->ctime;
    sx->stx_ctime.tv_nsec   = 0;
    sx->stx_ctime.__reserved = 0;
    sx->stx_mtime.tv_sec    = vn->mtime;
    sx->stx_mtime.tv_nsec   = 0;
    sx->stx_mtime.__reserved = 0;
    sx->stx_rdev_major      = (uint32_t)(vn->rdev >> 8);
    sx->stx_rdev_minor      = (uint32_t)(vn->rdev & 0xFF);
    sx->stx_dev_major       = (uint32_t)(vn->dev >> 8);
    sx->stx_dev_minor       = (uint32_t)(vn->dev & 0xFF);
    sx->stx_mnt_id          = 0;
    sx->stx_dio_mem_align   = 0;
    sx->stx_dio_offset_align = 0;
    memset(sx->__spare3, 0, sizeof(sx->__spare3));
}

static void tmpfs_release(vnode_t *vn) {
    if (__builtin_expect(vn->ro_cached, 0)) mm_invalidate_vnode_cache(vn);
    tmpfs_node_t *tn = (tmpfs_node_t *)vn->fs_data;
    if (tn) {
        if ((tn->uses_pages && tn->alloc_pages > 0) || tn->l1 != NULL) {
            tmpfs_free_all_pages(tn);
        }
        if (tn->dir_ht) {
            kfree(tn->dir_ht);
            tn->dir_ht = NULL;
        }
        tmpfs_dirent_t *de = tn->children;
        while (de) {
            tmpfs_dirent_t *nx = de->next;
            vnode_unref(de->vn);
            tmpfs_free_de(de);
            de = nx;
        }
        tn->uses_pages = false;
        tn->direct_pages[0] = 0;
        tn->direct_pages[1] = 0;
        tn->direct_pages[2] = 0;
        tn->direct_pages[3] = 0;
        tn->l1 = NULL;
        tn->alloc_pages = 0;
        tn->children = NULL;
        tn->dir_cnt = 0;
        tn->parent = NULL;
    }
    vn->rdev                = 0;
    vn->mnt                 = NULL;
    vn->lease_state         = 0;
    vn->lease_file          = NULL;
    vn->fs_flags            = 0;
    vn->shared_map_pages    = 0;
    vn->fast_dev            = 0;
    vn->unlink_dirty        = 0;
    vn->_vn_pad0            = 0;
    vn->ro_cached           = false;
    vn->in_dcache           = false;
    vn->tmpfs_shared_mapped = false;
    vn->no_link             = false;
    tmpfs_free_obj((tmpfs_obj_t *)vn);
}

const vnode_ops_t g_tmpfs_ops = {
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

paddr_t tmpfs_get_backing_page(vnode_t *vn, uint64_t pgoff, bool alloc) {
    if (!vn || vn->ops != &g_tmpfs_ops || !vn->fs_data) return 0;
    tmpfs_node_t *tn = (tmpfs_node_t *)vn->fs_data;
    if (!tn->uses_pages) {
        if (!alloc) return 0;
        if (tmpfs_promote_to_pages(vn) < 0) return 0;
    }
    return tmpfs_get_page(tn, pgoff, alloc);
}

size_t tmpfs_get_backing_pages_batch(vnode_t *vn, uint64_t pgoff, size_t max_n, paddr_t *out) {
    if (!vn || vn->ops != &g_tmpfs_ops || !vn->fs_data || max_n == 0) return 0;
    tmpfs_node_t *tn = (tmpfs_node_t *)vn->fs_data;
    if (!tn->uses_pages) return 0;
    uint64_t size_pgs = ((uint64_t)vn->size + PAGE_SIZE - 1ULL) >> PAGE_SHIFT;
    if (pgoff >= size_pgs) return 0;
    uint64_t avail = size_pgs - pgoff;
    if (avail < max_n) max_n = (size_t)avail;

    size_t got = 0;
    while (got < max_n && pgoff < TMPFS_DIRECT_PAGES) {
        paddr_t pa = tn->direct_pages[pgoff];
        if (!pa) return got;
        out[got++] = pa;
        pgoff++;
    }
    if (got >= max_n || !tn->l1) return got;

    while (got < max_n && pgoff < TMPFS_MAX_PAGES) {
        uint32_t i1 = (uint32_t)(pgoff >> 16);
        paddr_t **l2 = tn->l1[i1];
        if (!l2) break;
        uint32_t i2 = (uint32_t)((pgoff >> 8) & 0xFFU);
        paddr_t *l3 = l2[i2];
        if (!l3) break;
        uint32_t i3 = (uint32_t)(pgoff & 0xFFU);
        while (got < max_n && i3 < TMPFS_L3_ENTRIES) {
            paddr_t pa = l3[i3];
            if (!pa) return got;
            out[got++] = pa;
            i3++;
            pgoff++;
        }
    }
    return got;
}
