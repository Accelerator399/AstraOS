#include "fs.h"
#include "ext4.h"
#include "mm.h"
#include "proc.h"
#include "arch.h"
#include "syscall.h"
#include "console.h"
#include "string.h"
#include "errno.h"

/*
 * Unified Virtual File System (VFS)
 * Handles mount table, path resolution (including symlinks & mount crossings),
 * open file descriptors, and kernel pipes.
 */

#define MAX_MOUNTS 32

typedef struct vfs_mount {
    bool     used;
    bool     is_boot;
    bool     expire_mark;
    int      mount_id;
    int      loop_idx;
    uint64_t flags;
    size_t   target_len;
    char     source[MAX_PATH];
    char     target[MAX_PATH];
    char     fstype[32];
    vnode_t *root;
} vfs_mount_t;

static vfs_mount_t mounts[MAX_MOUNTS];
static int g_next_mount_id = 1;
static int g_max_mount_idx = -1;
uint32_t g_mount_gen = 1;

/* Direct-mapped weak-pointer positive dcache for canonical EXT4/tmpfs paths */
#define VFS_DCACHE_SIZE     256

typedef struct vfs_dcache_entry {
    uint32_t gen;
    uint32_t hash;
    uint16_t path_len;
    uint64_t mflags;
    vnode_t *vn;
    char     path[VFS_DCACHE_PATH_MAX];
} vfs_dcache_entry_t;

static vfs_dcache_entry_t g_dcache[VFS_DCACHE_SIZE];
vfs_last_entry_t          g_last_dir;
static vfs_last_entry_t   g_last_path;
uint32_t                  g_dcache_gen = 1;

_Static_assert(offsetof(vfs_last_entry_t, fast_dir_tn)     == 152, "vfs_last_entry_t.fast_dir_tn");
_Static_assert(offsetof(vfs_last_entry_t, prefix_w0)       == 160, "vfs_last_entry_t.prefix_w0");
_Static_assert(offsetof(vfs_last_entry_t, prefix_tail)     == 168, "vfs_last_entry_t.prefix_tail");
_Static_assert(offsetof(vfs_last_entry_t, prefix_mask)     == 176, "vfs_last_entry_t.prefix_mask");
_Static_assert(offsetof(vfs_last_entry_t, prefix_len)      == 184, "vfs_last_entry_t.prefix_len");
_Static_assert(offsetof(vfs_last_entry_t, prefix_tail_off) == 186, "vfs_last_entry_t.prefix_tail_off");
_Static_assert(offsetof(file_t, pipe)                      == 32,  "file_t.pipe");
_Static_assert(offsetof(file_t, pipe_is_write)             == 40,  "file_t.pipe_is_write");
_Static_assert(offsetof(pipe_buf_t, data)                  == 0,   "pipe_buf_t.data");
_Static_assert(offsetof(pipe_buf_t, cap)                   == 8,   "pipe_buf_t.cap");
_Static_assert(offsetof(pipe_buf_t, head)                  == 16,  "pipe_buf_t.head");
_Static_assert(offsetof(pipe_buf_t, tail)                  == 24,  "pipe_buf_t.tail");
_Static_assert(offsetof(pipe_buf_t, count)                 == 32,  "pipe_buf_t.count");
_Static_assert(offsetof(pipe_buf_t, readers)               == 40,  "pipe_buf_t.readers");
_Static_assert(offsetof(pipe_buf_t, writers)               == 44,  "pipe_buf_t.writers");
_Static_assert(offsetof(pipe_buf_t, zc_cnt)                == 48,  "pipe_buf_t.zc_cnt");
_Static_assert(offsetof(pipe_buf_t, fast_waiter)           == 56,  "pipe_buf_t.fast_waiter");

void vfs_fast_dir_invalidate(void) {
    g_last_dir.fast_dir_tn = NULL;
}

void vfs_dcache_invalidate(void) {
    g_last_dir.is_tmpfs_rw = false;
    g_last_dir.fast_dir_tn = NULL;
    if (++g_dcache_gen == 0) {
        memset(g_dcache, 0, sizeof(g_dcache));
        g_last_dir.gen = 0;
        g_last_path.gen = 0;
        g_dcache_gen = 1;
    }
    proc_invalidate_cwd_caches();
}

static inline uint32_t vfs_dcache_hash(const char *s, size_t len) {
    uint32_t h = 2166136261U;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint8_t)s[i];
        h *= 16777619U;
    }
    return h;
}

static inline void vfs_last_dir_set(const char *path, size_t len, vnode_t *vn, uint64_t mflags) {
    if (__builtin_expect(len >= VFS_DCACHE_PATH_MAX - 1, 0)) return;
    bool is_tmp_rw = (len > 1 && S_ISDIR(vn->mode) && vnode_is_tmpfs(vn) && !(mflags & MS_RDONLY));
    g_last_dir.gen         = g_dcache_gen;
    g_last_dir.path_len    = (uint16_t)len;
    g_last_dir.is_tmpfs_rw = is_tmp_rw;
    g_last_dir.mflags      = mflags;
    g_last_dir.vn          = vn;
    memcpy(g_last_dir.path, path, len);
    g_last_dir.path[len]   = '/';
    uint16_t plen = (uint16_t)(len + 1);
    uint64_t pw0 = 0;
    if (plen < 8) {
        memcpy(&pw0, g_last_dir.path, plen);
        g_last_dir.prefix_w0       = pw0;
        g_last_dir.prefix_tail     = 0;
        g_last_dir.prefix_mask     = (1ULL << (plen * 8)) - 1ULL;
        g_last_dir.prefix_tail_off = 0;
    } else {
        memcpy(&pw0, g_last_dir.path, 8);
        uint64_t ptail = 0;
        memcpy(&ptail, g_last_dir.path + (plen - 8), 8);
        g_last_dir.prefix_w0       = pw0;
        g_last_dir.prefix_tail     = ptail;
        g_last_dir.prefix_mask     = ~0ULL;
        g_last_dir.prefix_tail_off = (uint16_t)(plen - 8);
    }
    g_last_dir.prefix_len = plen;
    g_last_dir.fast_dir_tn = (is_tmp_rw && (vn->fs_flags & 0x30U) == 0 &&
                              g_inotify_active == 0 && g_xattr_count == 0)
                             ? vn->fs_data : NULL;
}

void vfs_dcache_put_dir(const char *path, size_t len, vnode_t *vn, uint64_t mflags) {
    if (!path || len <= 1 || len >= VFS_DCACHE_PATH_MAX - 1 || !vn || !S_ISDIR(vn->mode)) return;
    uint32_t dhash = vfs_dcache_hash(path, len);
    vfs_dcache_entry_t *de = &g_dcache[dhash & (VFS_DCACHE_SIZE - 1)];
    de->gen      = g_dcache_gen;
    de->hash     = dhash;
    de->path_len = (uint16_t)len;
    de->mflags   = mflags;
    de->vn       = vn;
    vn->in_dcache = true;
    vn->unlink_dirty = 1;
    memcpy(de->path, path, len);
    de->path[len] = '\0';
    vfs_last_dir_set(path, len, vn, mflags);
}

static void vfs_recalc_max_mount(void) {
    int mx = -1;
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (mounts[i].used) mx = i;
    }
    g_max_mount_idx = mx;
}

static inline void vfs_bump_mount_gen(void) {
    if (++g_mount_gen == 0) g_mount_gen = 1;
    vfs_dcache_invalidate();
}

uint32_t vfs_mount_gen(void) {
    return g_mount_gen;
}

void vfs_init(void) {
    memset(mounts, 0, sizeof(mounts));
    g_max_mount_idx = -1;
    vfs_dcache_invalidate();
}

void vnode_ref(vnode_t *vn) {
    if (vn) vn->refcount++;
}

void vnode_unref(vnode_t *vn) {
    if (!vn) return;
    if (vn->refcount > 0 && --vn->refcount == 0) {
        if (__builtin_expect(vn->in_dcache, 0)) {
            vfs_dcache_invalidate();
        }
        if (vn->ops && vn->ops->release) {
            vn->ops->release(vn);
        }
    }
}

static __attribute__((noinline)) int vfs_normalize_path_slow(const char *cwd, const char *path,
                                                             char *out, size_t out_sz) {
    char combined[MAX_PATH * 2];
    if (path[0] == '/') {
        size_t plen = strlen(path);
        if (plen >= sizeof(combined)) plen = sizeof(combined) - 1;
        memcpy(combined, path, plen);
        combined[plen] = '\0';
    } else {
        const char *base = (cwd && cwd[0]) ? cwd : "/";
        size_t blen = strlen(base);
        if (blen + strlen(path) + 2 >= sizeof(combined)) return -ENAMETOOLONG;
        strcpy(combined, base);
        if (blen > 0 && combined[blen - 1] != '/') {
            combined[blen++] = '/';
            combined[blen] = '\0';
        }
        strcpy(combined + blen, path);
    }

    const char *segs[128];
    size_t slens[128];
    int nsegs = 0;

    const char *p = combined;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        if (len == 1 && start[0] == '.') {
            continue;
        } else if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (nsegs > 0) nsegs--;
        } else {
            if (nsegs >= 128) return -ENAMETOOLONG;
            segs[nsegs] = start;
            slens[nsegs] = len;
            nsegs++;
        }
    }

    size_t pos = 0;
    if (nsegs == 0) {
        out[0] = '/';
        out[1] = '\0';
        return 0;
    }
    for (int i = 0; i < nsegs; i++) {
        if (pos + 1 + slens[i] + 1 > out_sz) return -ENAMETOOLONG;
        out[pos++] = '/';
        memcpy(out + pos, segs[i], slens[i]);
        pos += slens[i];
    }
    out[pos] = '\0';
    return 0;
}

static inline bool vfs_is_dot_seg(const char *s) {
    if (s[0] != '.') return false;
    if (s[1] == '\0' || s[1] == '/') return true;
    return (s[1] == '.' && (s[2] == '\0' || s[2] == '/'));
}

static inline bool vfs_scan_clean_abs(const char *s, size_t max_len, size_t *out_len, int *out_segs) {
    if (s[0] != '/') return false;
    if (s[1] == '\0') {
        *out_len = 1;
        *out_segs = 0;
        return true;
    }
    int segs = 0;
    size_t i = 0;
    while (s[i] != '\0') {
        if (i >= max_len) return false;
        if (s[i] == '/') {
            char nx = s[i + 1];
            if (nx == '\0' || nx == '/' || vfs_is_dot_seg(s + i + 1)) return false;
            if (++segs >= 128) return false;
        }
        i++;
    }
    *out_len = i;
    *out_segs = segs;
    return true;
}

static inline bool vfs_scan_clean_rel(const char *s, size_t max_len, size_t *out_len, int *out_segs) {
    if (s[0] == '\0' || s[0] == '/' || vfs_is_dot_seg(s)) return false;
    int segs = 1;
    size_t i = 0;
    while (s[i] != '\0') {
        if (i >= max_len) return false;
        if (s[i] == '/') {
            char nx = s[i + 1];
            if (nx == '\0' || nx == '/' || vfs_is_dot_seg(s + i + 1)) return false;
            if (++segs >= 128) return false;
        }
        i++;
    }
    *out_len = i;
    *out_segs = segs;
    return true;
}

int vfs_normalize_path(const char *cwd, const char *path, char *out, size_t out_sz) {
    if (!path || !out || out_sz < 2) return -EINVAL;
    if (path[0] == '\0') return -ENOENT;

    if (path[0] == '/') {
        size_t plen = 0;
        int psegs = 0;
        if (vfs_scan_clean_abs(path, out_sz - 1, &plen, &psegs)) {
            memcpy(out, path, plen + 1);
            return 0;
        }
        return vfs_normalize_path_slow(cwd, path, out, out_sz);
    }

    const char *base = (cwd && cwd[0]) ? cwd : "/";
    size_t blen = 0, plen = 0;
    int bsegs = 0, psegs = 0;
    if (vfs_scan_clean_abs(base, out_sz - 1, &blen, &bsegs) &&
        vfs_scan_clean_rel(path, out_sz - 1, &plen, &psegs) &&
        bsegs + psegs < 128) {
        if (blen == 1) {
            if (1 + plen < out_sz) {
                out[0] = '/';
                memcpy(out + 1, path, plen + 1);
                return 0;
            }
        } else if (blen + 1 + plen < out_sz) {
            memcpy(out, base, blen);
            out[blen] = '/';
            memcpy(out + blen + 1, path, plen + 1);
            return 0;
        }
    }
    return vfs_normalize_path_slow(cwd, path, out, out_sz);
}

int vfs_mount_ex(const char *source, const char *target, const char *fstype,
                 uint64_t flags, int loop_idx, vnode_t *root_vn) {
    if (!target || !root_vn) return -EINVAL;
    char norm[MAX_PATH];
    if (vfs_normalize_path("/", target, norm, sizeof(norm)) < 0) return -EINVAL;

    /* Replace if already mounted at same path (or stack-replace for boot mounts) */
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (mounts[i].used && strcmp(mounts[i].target, norm) == 0) {
            if (!mounts[i].is_boot && (mounts[i].loop_idx >= 0 || loop_idx >= 0)) {
                return -EBUSY;
            }
            if (mounts[i].loop_idx >= 0 && mounts[i].loop_idx != loop_idx) {
                loop_on_umount(mounts[i].loop_idx);
            }
            vnode_ref(root_vn);
            vnode_unref(mounts[i].root);
            mounts[i].root = root_vn;
            mounts[i].flags = flags;
            mounts[i].loop_idx = loop_idx;
            mounts[i].expire_mark = false;
            strncpy(mounts[i].source, (source && source[0]) ? source : (fstype ? fstype : "none"),
                    sizeof(mounts[i].source) - 1);
            mounts[i].source[sizeof(mounts[i].source) - 1] = '\0';
            strncpy(mounts[i].fstype, fstype ? fstype : "unknown", sizeof(mounts[i].fstype) - 1);
            mounts[i].fstype[sizeof(mounts[i].fstype) - 1] = '\0';
            if (loop_idx >= 0) loop_set_mounted(loop_idx, true);
            vfs_bump_mount_gen();
            return 0;
        }
    }
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (!mounts[i].used) {
            memset(&mounts[i], 0, sizeof(mounts[i]));
            mounts[i].used = true;
            mounts[i].mount_id = g_next_mount_id++;
            mounts[i].loop_idx = loop_idx;
            mounts[i].flags = flags;
            strncpy(mounts[i].source, (source && source[0]) ? source : (fstype ? fstype : "none"),
                    sizeof(mounts[i].source) - 1);
            strncpy(mounts[i].target, norm, sizeof(mounts[i].target) - 1);
            mounts[i].target_len = strlen(mounts[i].target);
            strncpy(mounts[i].fstype, fstype ? fstype : "unknown", sizeof(mounts[i].fstype) - 1);
            mounts[i].root = root_vn;
            vnode_ref(root_vn);
            if (loop_idx >= 0) loop_set_mounted(loop_idx, true);
            if (i > g_max_mount_idx) g_max_mount_idx = i;
            vfs_bump_mount_gen();
            return 0;
        }
    }
    return -ENOMEM;
}

int vfs_mount(const char *target, const char *fstype, vnode_t *root_vn) {
    const char *src = fstype ? fstype : "none";
    if (strcmp(target, "/") == 0) src = "/dev/vda2";
    return vfs_mount_ex(src, target, fstype, 0, -1, root_vn);
}

static bool path_is_under_mount(const char *path, const char *mnt) {
    if (!path || !mnt) return false;
    size_t ml = strlen(mnt);
    if (ml == 1 && mnt[0] == '/') return path[0] == '/';
    return strncmp(path, mnt, ml) == 0 && (path[ml] == '\0' || path[ml] == '/');
}

int vfs_remount(const char *target, uint64_t new_flags) {
    char norm[MAX_PATH];
    if (vfs_normalize_path("/", target, norm, sizeof(norm)) < 0) return -EINVAL;
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (mounts[i].used && strcmp(mounts[i].target, norm) == 0) {
            if (mounts[i].loop_idx >= 0 && !(new_flags & MS_RDONLY) && loop_is_readonly(mounts[i].loop_idx)) {
                return -EACCES;
            }
            if ((new_flags & MS_RDONLY) && !(mounts[i].flags & MS_RDONLY)) {
                for (int pi = 0; pi < MAX_PROCS; pi++) {
                    proc_t *pr = &g_procs[pi];
                    if (pr->state == PROC_UNUSED || pr->state == PROC_ZOMBIE || !pr->fdt) continue;
                    for (int fd = 0; fd < MAX_FD; fd++) {
                        file_t *f = pr->fdt->entries[fd].file;
                        if (f && f->type == FILE_TYPE_VNODE && f->path[0] &&
                            ((f->flags & O_ACCMODE) != O_RDONLY) &&
                            path_is_under_mount(f->path, norm)) {
                            return -EBUSY;
                        }
                    }
                }
            }
            mounts[i].flags = new_flags & (MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC |
                                           MS_SYNCHRONOUS | MS_NOSYMFOLLOW |
                                           MS_NOATIME | MS_NODIRATIME | MS_RELATIME | MS_STRICTATIME);
            vfs_bump_mount_gen();
            return 0;
        }
    }
    return -EINVAL;
}

int vfs_move_mount(const char *src_target, const char *dst_target) {
    if (!src_target || !dst_target) return -EINVAL;
    char snorm[MAX_PATH], dnorm[MAX_PATH];
    if (vfs_normalize_path("/", src_target, snorm, sizeof(snorm)) < 0) return -EINVAL;
    if (vfs_normalize_path("/", dst_target, dnorm, sizeof(dnorm)) < 0) return -EINVAL;
    if (strcmp(snorm, "/") == 0) return -EINVAL;
    if (path_is_under_mount(dnorm, snorm)) return -EINVAL;

    int src_idx = -1;
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (!mounts[i].used) continue;
        if (strcmp(mounts[i].target, snorm) == 0) src_idx = i;
        if (strcmp(mounts[i].target, dnorm) == 0) return -EBUSY;
    }
    if (src_idx < 0 || mounts[src_idx].is_boot) return -EINVAL;

    size_t slen = strlen(snorm);
    size_t dlen = strlen(dnorm);
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (!mounts[i].used || i == src_idx) continue;
        if (strncmp(mounts[i].target, snorm, slen) == 0 && mounts[i].target[slen] == '/') {
            size_t tail_len = strlen(mounts[i].target + slen);
            if (dlen + tail_len + 1 > sizeof(mounts[i].target)) return -ENAMETOOLONG;
            char updated[MAX_PATH];
            memcpy(updated, dnorm, dlen);
            memcpy(updated + dlen, mounts[i].target + slen, tail_len + 1);
            strcpy(mounts[i].target, updated);
            mounts[i].target_len = dlen + tail_len;
        }
    }
    strncpy(mounts[src_idx].target, dnorm, sizeof(mounts[src_idx].target) - 1);
    mounts[src_idx].target[sizeof(mounts[src_idx].target) - 1] = '\0';
    mounts[src_idx].target_len = strlen(mounts[src_idx].target);
    mounts[src_idx].expire_mark = false;
    vfs_bump_mount_gen();
    return 0;
}

static bool vfs_mount_is_busy(const vfs_mount_t *m) {
    const char *mnt_target = m->target;
    /* Check nested mounts */
    size_t ml = strlen(mnt_target);
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (!mounts[i].used) continue;
        if (strcmp(mounts[i].target, mnt_target) == 0) continue;
        if (strncmp(mounts[i].target, mnt_target, ml) == 0 && mounts[i].target[ml] == '/') {
            return true;
        }
    }
    /* Check active processes' cwd and open file descriptors */
    for (int i = 0; i < MAX_PROCS; i++) {
        proc_t *p = &g_procs[i];
        if (p->state == PROC_UNUSED || p->state == PROC_ZOMBIE) continue;
        if (p->cwd_mount_id == m->mount_id ||
            (p->cwd_mount_id == 0 && path_is_under_mount(p->cwd, mnt_target))) {
            return true;
        }
        if (p->fdt) {
            for (int fd = 0; fd < MAX_FD; fd++) {
                file_t *f = p->fdt->entries[fd].file;
                if (f && f->type == FILE_TYPE_VNODE && f->path[0] &&
                    path_is_under_mount(f->path, mnt_target)) {
                    return true;
                }
            }
        }
    }
    return false;
}

int vfs_umount_ex(const char *target, int flags) {
    if (flags & ~(MNT_FORCE | MNT_DETACH | MNT_EXPIRE | UMOUNT_NOFOLLOW)) return -EINVAL;
    if ((flags & MNT_EXPIRE) && (flags & (MNT_FORCE | MNT_DETACH))) return -EINVAL;
    char norm[MAX_PATH];
    if (vfs_normalize_path("/", target, norm, sizeof(norm)) < 0) return -EINVAL;
    if (strcmp(norm, "/") == 0) return -EBUSY;
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (mounts[i].used && strcmp(mounts[i].target, norm) == 0) {
            if (!(flags & MNT_DETACH) && vfs_mount_is_busy(&mounts[i])) {
                mounts[i].expire_mark = false;
                return -EBUSY;
            }
            if (flags & MNT_EXPIRE) {
                if (!mounts[i].expire_mark) {
                    mounts[i].expire_mark = true;
                    vfs_dcache_invalidate();
                    return -EAGAIN;
                }
            }
            if (g_inotify_active > 0 && mounts[i].root) {
                inotify_emit(mounts[i].root->dev, 0, IN_UNMOUNT, 0, NULL);
            }
            int lidx = mounts[i].loop_idx;
            vnode_unref(mounts[i].root);
            mounts[i].root = NULL;
            mounts[i].used = false;
            mounts[i].target_len = 0;
            mounts[i].expire_mark = false;
            mounts[i].loop_idx = -1;
            vfs_recalc_max_mount();
            if (lidx >= 0) loop_on_umount(lidx);
            vfs_bump_mount_gen();
            return 0;
        }
    }
    return -EINVAL;
}

int vfs_umount(const char *target) {
    return vfs_umount_ex(target, 0);
}

void vfs_mark_boot_mounts(void) {
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (mounts[i].used) mounts[i].is_boot = true;
    }
}

void vfs_umount_dynamic_all(void) {
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (mounts[i].used && !mounts[i].is_boot) {
            int lidx = mounts[i].loop_idx;
            vnode_unref(mounts[i].root);
            mounts[i].root = NULL;
            mounts[i].used = false;
            mounts[i].target_len = 0;
            mounts[i].loop_idx = -1;
            if (lidx >= 0) loop_on_umount(lidx);
        }
    }
    vfs_recalc_max_mount();
    vfs_bump_mount_gen();
}

size_t vfs_dump_mounts(char *buf, size_t cap) {
    size_t pos = 0;
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (!mounts[i].used) continue;
        char opts[128];
        int opos = ksnprintf(opts, sizeof(opts), "%s", (mounts[i].flags & MS_RDONLY) ? "ro" : "rw");
        if (mounts[i].flags & MS_NOSUID) opos += ksnprintf(opts + opos, sizeof(opts) - (size_t)opos, ",nosuid");
        if (mounts[i].flags & MS_NODEV)  opos += ksnprintf(opts + opos, sizeof(opts) - (size_t)opos, ",nodev");
        if (mounts[i].flags & MS_NOEXEC) opos += ksnprintf(opts + opos, sizeof(opts) - (size_t)opos, ",noexec");
        if (mounts[i].flags & MS_NOATIME) ksnprintf(opts + opos, sizeof(opts) - (size_t)opos, ",noatime");
        else ksnprintf(opts + opos, sizeof(opts) - (size_t)opos, ",relatime");
        int n = ksnprintf(buf + pos, cap - pos, "%s %s %s %s 0 0\n",
                         mounts[i].source[0] ? mounts[i].source : mounts[i].fstype,
                         mounts[i].target, mounts[i].fstype, opts);
        if (n <= 0 || pos + (size_t)n >= cap) break;
        pos += (size_t)n;
    }
    return pos;
}

static vfs_mount_t *find_best_mount(const char *norm_path, const char **rel_out);

uint64_t vfs_path_mount_flags(const char *path) {
    if (!path || !path[0]) return 0;
    char norm[MAX_PATH];
    if (vfs_normalize_path("/", path, norm, sizeof(norm)) < 0) return 0;
    const char *rel = NULL;
    vfs_mount_t *m = find_best_mount(norm, &rel);
    return m ? m->flags : 0;
}

int vfs_path_mount_id(const char *path) {
    if (!path || !path[0]) return 1;
    char norm[MAX_PATH];
    if (vfs_normalize_path("/", path, norm, sizeof(norm)) < 0) return 1;
    const char *rel = NULL;
    vfs_mount_t *m = find_best_mount(norm, &rel);
    return m ? m->mount_id : 1;
}

const char *vfs_path_fstype(const char *path) {
    if (!path || !path[0]) return "ext4";
    char norm[MAX_PATH];
    if (vfs_normalize_path("/", path, norm, sizeof(norm)) < 0) return "ext4";
    const char *rel = NULL;
    vfs_mount_t *m = find_best_mount(norm, &rel);
    return (m && m->fstype[0]) ? m->fstype : "ext4";
}

bool vfs_is_mounted_path(const char *path) {
    if (!path || !path[0]) return false;
    char norm[MAX_PATH];
    if (vfs_normalize_path("/", path, norm, sizeof(norm)) < 0) return false;
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (mounts[i].used && strcmp(mounts[i].target, norm) == 0) return true;
    }
    return false;
}

int vfs_path_mount_info(const char *path, char *target_out, size_t target_sz,
                        char *fstype_out, size_t fstype_sz, uint64_t *flags_out) {
    if (!path || !path[0]) return -EINVAL;
    char norm[MAX_PATH];
    if (vfs_normalize_path("/", path, norm, sizeof(norm)) < 0) return -EINVAL;
    const char *rel = NULL;
    vfs_mount_t *m = find_best_mount(norm, &rel);
    if (!m) return -EINVAL;
    if (target_out && target_sz > 0) {
        strncpy(target_out, m->target, target_sz - 1);
        target_out[target_sz - 1] = '\0';
    }
    if (fstype_out && fstype_sz > 0) {
        strncpy(fstype_out, m->fstype, fstype_sz - 1);
        fstype_out[fstype_sz - 1] = '\0';
    }
    if (flags_out) *flags_out = m->flags;
    return 0;
}

int vfs_mount_setattr(const char *target, uint64_t clr_ms, uint64_t set_ms, bool recursive) {
    if (!target || !target[0]) return -EINVAL;
    char norm[MAX_PATH];
    if (vfs_normalize_path("/", target, norm, sizeof(norm)) < 0) return -EINVAL;
    const char *rel = NULL;
    vfs_mount_t *base = find_best_mount(norm, &rel);
    if (!base) return -EINVAL;
    char mtarget[MAX_PATH];
    strncpy(mtarget, base->target, sizeof(mtarget) - 1);
    mtarget[sizeof(mtarget) - 1] = '\0';

    size_t ml = strlen(mtarget);
    bool updated = false;
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (!mounts[i].used) continue;
        bool match = (strcmp(mounts[i].target, mtarget) == 0);
        if (!match && recursive) {
            if (ml == 1 && mtarget[0] == '/') match = true;
            else if (strncmp(mounts[i].target, mtarget, ml) == 0 && mounts[i].target[ml] == '/') match = true;
        }
        if (match) {
            uint64_t nf = (mounts[i].flags & ~clr_ms) | set_ms;
            mounts[i].flags = nf;
            updated = true;
        }
    }
    if (!updated) return -EINVAL;
    vfs_bump_mount_gen();
    return 0;
}

static vfs_mount_t *find_best_mount(const char *norm_path, const char **rel_out) {
    vfs_mount_t *best = NULL;
    size_t best_len = 0;

    for (int i = 0; i <= g_max_mount_idx; i++) {
        if (!mounts[i].used) continue;
        size_t mlen = mounts[i].target_len;
        if (mlen == 1 && mounts[i].target[0] == '/') {
            if (!best || best_len < 1) {
                best = &mounts[i];
                best_len = 1;
            }
        } else if (mlen > best_len &&
                   strncmp(norm_path, mounts[i].target, mlen) == 0 &&
                   (norm_path[mlen] == '\0' || norm_path[mlen] == '/')) {
            best = &mounts[i];
            best_len = mlen;
        }
    }
    if (!best) return NULL;
    const char *rel = norm_path + best_len;
    while (*rel == '/') rel++;
    *rel_out = rel;
    return best;
}

int vfs_check_perm(vnode_t *vn, int want_rwx, bool use_real_id) {
    if (!vn || want_rwx == 0) return 0;
    proc_t *p = proc_current();
    if (!p) return 0;
    uid_t uid = use_real_id ? p->uid : p->fsuid;
    gid_t gid = use_real_id ? p->gid : p->fsgid;
    if (uid == 0) {
        /* Root always has R_OK and W_OK; for X_OK on non-dirs, at least one x bit must be set */
        if ((want_rwx & 1) && !S_ISDIR(vn->mode) && (vn->mode & 0111) == 0) {
            return -EACCES;
        }
        return 0;
    }
    int perm;
    if (uid == vn->uid) {
        perm = (int)((vn->mode >> 6) & 7);
    } else {
        bool in_grp = (gid == vn->gid);
        for (int i = 0; !in_grp && i < p->ngroups; i++) {
            if (p->groups[i] == vn->gid) in_grp = true;
        }
        perm = in_grp ? (int)((vn->mode >> 3) & 7) : (int)(vn->mode & 7);
    }
    return ((perm & want_rwx) == want_rwx) ? 0 : -EACCES;
}

static __attribute__((noinline)) int vfs_lookup_path_slow(const char *cwd, const char *path,
                                                          bool follow_last, bool touch_expire,
                                                          bool use_real_id, vnode_t **out_vn,
                                                          char *resolved_path, uint64_t *out_mflags) {
    char work_cwd[MAX_PATH];
    char work_path[MAX_PATH * 2];
    const char *csrc = (cwd && cwd[0]) ? cwd : "/";
    size_t init_clen = strlen(csrc);
    if (init_clen >= sizeof(work_cwd)) init_clen = sizeof(work_cwd) - 1;
    memcpy(work_cwd, csrc, init_clen);
    work_cwd[init_clen] = '\0';
    size_t init_plen = strlen(path);
    if (init_plen >= sizeof(work_path)) return -ENAMETOOLONG;
    memcpy(work_path, path, init_plen + 1);

    char norm[MAX_PATH];
    char cur_path[MAX_PATH];
    char name[MAX_NAME + 1];
    char linkbuf[MAX_PATH];

    proc_t *curp = proc_current();
    bool is_root_uid = (!curp || (use_real_id ? curp->uid : curp->fsuid) == 0);

    int symlinks = 0;
    for (;;) {
        size_t wlen = (symlinks == 0) ? init_plen : strlen(work_path);
        bool trailing_slash = (wlen > 0 && work_path[wlen - 1] == '/');
        bool eff_follow = follow_last || trailing_slash;

        int rc = vfs_normalize_path(work_cwd, work_path, norm, sizeof(norm));
        if (rc < 0) return rc;

        size_t nlen = 0;
        uint32_t dhash = 0;
        if (symlinks == 0 && !trailing_slash) {
            nlen = strlen(norm);
            if (nlen < VFS_DCACHE_PATH_MAX) {
                dhash = vfs_dcache_hash(norm, nlen);
                if (is_root_uid) {
                    vfs_dcache_entry_t *de = &g_dcache[dhash & (VFS_DCACHE_SIZE - 1)];
                    if (de->gen == g_dcache_gen && de->hash == dhash &&
                        de->path_len == (uint16_t)nlen &&
                        memcmp(de->path, norm, nlen) == 0) {
                        vnode_ref(de->vn);
                        if (resolved_path) memcpy(resolved_path, norm, nlen + 1);
                        if (out_mflags) *out_mflags = de->mflags;
                        *out_vn = de->vn;
                        return 0;
                    }
                }
            }
        }

        const char *rel = NULL;
        vfs_mount_t *mnt = find_best_mount(norm, &rel);
        if (!mnt || !mnt->root) return -ENOENT;
        if (touch_expire && mnt->expire_mark) {
            mnt->expire_mark = false;
        }

        vnode_t *cur = mnt->root;
        vnode_ref(cur);
        memcpy(cur_path, mnt->target, mnt->target_len + 1);

        bool followed = false;
        const char *p = rel;
        while (*p) {
            while (*p == '/') p++;
            if (!*p) break;
            const char *seg = p;
            while (*p && *p != '/') p++;
            size_t slen = (size_t)(p - seg);
            bool is_last = (*p == '\0');
            if (slen > MAX_NAME) { vnode_unref(cur); return -ENAMETOOLONG; }

            memcpy(name, seg, slen);
            name[slen] = '\0';

            if (!S_ISDIR(cur->mode) || !cur->ops || !cur->ops->lookup) {
                vnode_unref(cur);
                return -ENOTDIR;
            }
            if (vfs_check_perm(cur, 1 /* X_OK */, use_real_id) < 0) {
                vnode_unref(cur);
                return -EACCES;
            }

            vnode_t *next = NULL;
            rc = cur->ops->lookup(cur, name, &next);
            vnode_unref(cur);
            if (rc < 0) return rc;
            cur = next;

            /* Update cur_path */
            size_t cl = strlen(cur_path);
            if (cl + 1 + slen + 1 < sizeof(cur_path)) {
                if (cl > 1 && cur_path[cl - 1] != '/') cur_path[cl++] = '/';
                else if (cl == 1 && cur_path[0] == '/') {}
                memcpy(cur_path + cl, name, slen);
                cur_path[cl + slen] = '\0';
            }

            /* Follow symlink if applicable (iteratively, zero stack recursion) */
            if (S_ISLNK(cur->mode) && (!is_last || eff_follow) &&
                !(is_last && procfs_is_magic_ns(cur))) {
                vnode_t *mfd = procfs_magic_fd_vnode(cur);
                if (mfd) {
                    vnode_unref(cur);
                    cur = mfd;
                    continue;
                }
                if (mnt->flags & MS_NOSYMFOLLOW) {
                    vnode_unref(cur);
                    return -ELOOP;
                }
                if (++symlinks > 40) { vnode_unref(cur); return -ELOOP; }
                if (!cur->ops || !cur->ops->readlink) { vnode_unref(cur); return -EIO; }
                int llen = cur->ops->readlink(cur, linkbuf, sizeof(linkbuf) - 1);
                vnode_unref(cur);
                if (llen < 0) return llen;
                linkbuf[llen] = '\0';

                /* Parent directory of the symlink */
                strcpy(work_cwd, cur_path);
                char *slash = strrchr(work_cwd, '/');
                if (slash && slash != work_cwd) *slash = '\0';
                else strcpy(work_cwd, "/");

                if (is_last) {
                    size_t need = (size_t)llen + (trailing_slash ? 1 : 0) + 1;
                    if (need > sizeof(work_path)) return -ENAMETOOLONG;
                    memcpy(work_path, linkbuf, (size_t)llen);
                    if (trailing_slash) {
                        work_path[llen] = '/';
                        work_path[llen + 1] = '\0';
                    } else {
                        work_path[llen] = '\0';
                    }
                } else {
                    size_t rem_len = strlen(p);
                    if ((size_t)llen + rem_len + 1 > sizeof(work_path)) return -ENAMETOOLONG;
                    memcpy(work_path, linkbuf, (size_t)llen);
                    memcpy(work_path + llen, p, rem_len + 1);
                }
                followed = true;
                break;
            }
        }

        if (followed) continue;

        if (trailing_slash && !S_ISDIR(cur->mode)) {
            vnode_unref(cur);
            return -ENOTDIR;
        }
        if (symlinks == 0 && !trailing_slash && !S_ISLNK(cur->mode) &&
            !mnt->expire_mark && nlen > 0 && nlen < VFS_DCACHE_PATH_MAX &&
            (vnode_is_ext4(cur) || vnode_is_tmpfs(cur)) &&
            strcmp(cur_path, norm) == 0) {
            vfs_dcache_entry_t *de = &g_dcache[dhash & (VFS_DCACHE_SIZE - 1)];
            de->gen      = g_dcache_gen;
            de->hash     = dhash;
            de->path_len = (uint16_t)nlen;
            de->mflags   = mnt->flags;
            de->vn       = cur;
            cur->in_dcache = true;
            cur->unlink_dirty = 1;
            memcpy(de->path, norm, nlen + 1);
            g_last_path.gen      = g_dcache_gen;
            g_last_path.path_len = (uint16_t)nlen;
            g_last_path.mflags   = mnt->flags;
            g_last_path.vn       = cur;
            memcpy(g_last_path.path, norm, nlen);
            if (S_ISDIR(cur->mode)) {
                vfs_last_dir_set(norm, nlen, cur, mnt->flags);
            }
        }
        if (resolved_path) strcpy(resolved_path, cur_path);
        if (out_mflags) *out_mflags = mnt->flags;
        *out_vn = cur;
        return 0;
    }
}

static int vfs_lookup_path_internal(const char *cwd, const char *path, bool follow_last,
                                    bool touch_expire, bool use_real_id,
                                    vnode_t **out_vn, char *resolved_path, uint64_t *out_mflags) {
    if (!path || path[0] == '\0') return -ENOENT;

    proc_t *curp = proc_current();
    bool is_root_uid = (!curp || (use_real_id ? curp->uid : curp->fsuid) == 0);
    if (__builtin_expect(is_root_uid, 1)) {
        const char *probe = NULL;
        size_t plen = 0;
        char fast_buf[VFS_DCACHE_PATH_MAX];
        bool ok = true;

        if (path[0] == '/') {
            size_t i = 0;
            while (path[i]) {
                if (i >= VFS_DCACHE_PATH_MAX - 1) { ok = false; break; }
                char c = path[i];
                if (c == '/') {
                    char nx = path[i + 1];
                    if (nx == '\0' || nx == '/') { ok = false; break; }
                    if (nx == '.' && (path[i + 2] == '\0' || path[i + 2] == '/' ||
                                      (path[i + 2] == '.' && (path[i + 3] == '\0' || path[i + 3] == '/')))) {
                        ok = false;
                        break;
                    }
                }
                i++;
            }
            if (ok && i > 1) {
                probe = path;
                plen = i;
            }
        } else {
            const char *c = (cwd && cwd[0]) ? cwd : "/";
            if (c[0] != '/') {
                ok = false;
            } else {
                size_t cl = 0;
                if (c[1] == '\0') {
                    fast_buf[0] = '/';
                    cl = 1;
                } else {
                    while (c[cl]) {
                        if (cl >= VFS_DCACHE_PATH_MAX - 2) { ok = false; break; }
                        char ch = c[cl];
                        if (ch == '/') {
                            char nx = c[cl + 1];
                            if (nx == '\0' || nx == '/') { ok = false; break; }
                            if (nx == '.' && (c[cl + 2] == '\0' || c[cl + 2] == '/' ||
                                              (c[cl + 2] == '.' && (c[cl + 3] == '\0' || c[cl + 3] == '/')))) {
                                ok = false;
                                break;
                            }
                        }
                        fast_buf[cl++] = ch;
                    }
                    if (ok) fast_buf[cl++] = '/';
                }
                if (ok) {
                    size_t pi = 0;
                    if (path[0] == '.' && (path[1] == '\0' || path[1] == '/' ||
                                           (path[1] == '.' && (path[2] == '\0' || path[2] == '/')))) {
                        ok = false;
                    }
                    while (ok && path[pi]) {
                        if (cl >= VFS_DCACHE_PATH_MAX - 1) { ok = false; break; }
                        char ch = path[pi];
                        if (ch == '/') {
                            char nx = path[pi + 1];
                            if (nx == '\0' || nx == '/') { ok = false; break; }
                            if (nx == '.' && (path[pi + 2] == '\0' || path[pi + 2] == '/' ||
                                              (path[pi + 2] == '.' && (path[pi + 3] == '\0' || path[pi + 3] == '/')))) {
                                ok = false;
                                break;
                            }
                        }
                        fast_buf[cl++] = ch;
                        pi++;
                    }
                    if (ok && pi > 0) {
                        fast_buf[cl] = '\0';
                        probe = fast_buf;
                        plen = cl;
                    }
                }
            }
        }

        if (probe) {
            uint32_t dhash = vfs_dcache_hash(probe, plen);
            vfs_dcache_entry_t *de = &g_dcache[dhash & (VFS_DCACHE_SIZE - 1)];
            if (de->gen == g_dcache_gen && de->hash == dhash &&
                de->path_len == (uint16_t)plen &&
                memcmp(de->path, probe, plen) == 0) {
                vnode_ref(de->vn);
                if (resolved_path) {
                    memcpy(resolved_path, probe, plen);
                    resolved_path[plen] = '\0';
                }
                if (out_mflags) *out_mflags = de->mflags;
                *out_vn = de->vn;
                return 0;
            }
        }
    }

    return vfs_lookup_path_slow(cwd, path, follow_last, touch_expire, use_real_id,
                                out_vn, resolved_path, out_mflags);
}

int vfs_lookup_path(const char *cwd, const char *path, bool follow_last,
                    vnode_t **out_vn, char *resolved_path) {
    return vfs_lookup_path_internal(cwd, path, follow_last, true, false, out_vn, resolved_path, NULL);
}

int vfs_lookup_path_mflags(const char *cwd, const char *path, bool follow_last,
                           vnode_t **out_vn, char *resolved_path, uint64_t *out_mflags) {
    return vfs_lookup_path_internal(cwd, path, follow_last, true, false, out_vn, resolved_path, out_mflags);
}

int vfs_lookup_path_ex(const char *cwd, const char *path, bool follow_last,
                       bool use_real_id, vnode_t **out_vn, char *resolved_path) {
    return vfs_lookup_path_internal(cwd, path, follow_last, true, use_real_id, out_vn, resolved_path, NULL);
}

int vfs_lookup_path_noexpire(const char *cwd, const char *path, bool follow_last,
                             vnode_t **out_vn, char *resolved_path) {
    return vfs_lookup_path_internal(cwd, path, follow_last, false, false, out_vn, resolved_path, NULL);
}

int vfs_lookup_parent_mflags(const char *cwd, const char *path,
                             vnode_t **out_dir, char *leaf_name,
                             char *resolved_dir, uint64_t *out_mflags) {
    char norm[MAX_PATH];
    int rc = vfs_normalize_path(cwd, path, norm, sizeof(norm));
    if (rc < 0) return rc;
    if (norm[0] == '/' && norm[1] == '\0') return -EISDIR;

    char *slash = strrchr(norm, '/');
    if (!slash) return -EINVAL;
    const char *leaf = slash + 1;
    if (!*leaf) return -EINVAL;
    size_t llen = strlen(leaf);
    if (llen > MAX_NAME) return -ENAMETOOLONG;
    memcpy(leaf_name, leaf, llen + 1);

    if (slash == norm) {
        return vfs_lookup_path_mflags("/", "/", true, out_dir, resolved_dir, out_mflags);
    }
    *slash = '\0';
    size_t dlen = (size_t)(slash - norm);
    proc_t *curp = proc_current();
    if (__builtin_expect((!curp || curp->fsuid == 0) && dlen < VFS_DCACHE_PATH_MAX, 1)) {
        uint32_t dhash = vfs_dcache_hash(norm, dlen);
        vfs_dcache_entry_t *de = &g_dcache[dhash & (VFS_DCACHE_SIZE - 1)];
        if (de->gen == g_dcache_gen && de->hash == dhash &&
            de->path_len == (uint16_t)dlen &&
            memcmp(de->path, norm, dlen) == 0) {
            vnode_ref(de->vn);
            if (resolved_dir) {
                memcpy(resolved_dir, norm, dlen + 1);
            }
            if (out_mflags) *out_mflags = de->mflags;
            *out_dir = de->vn;
            return 0;
        }
    }
    return vfs_lookup_path_mflags("/", norm, true, out_dir, resolved_dir, out_mflags);
}

int vfs_lookup_path_fast_noref(proc_t *p, const char *path, size_t plen,
                               vnode_t **out_vn, uint64_t *out_mflags) {
    if (!path || path[0] != '/' || plen <= 1 || plen >= VFS_DCACHE_PATH_MAX) return -1;
    if (__builtin_expect(p && p->fsuid != 0, 0)) return -1;

    if (__builtin_expect(g_last_path.gen == g_dcache_gen &&
                         g_last_path.path_len == (uint16_t)plen &&
                         memcmp(g_last_path.path, path, plen) == 0, 1)) {
        *out_vn = g_last_path.vn;
        if (out_mflags) *out_mflags = g_last_path.mflags;
        return 0;
    }

    uint32_t h = 2166136261U;
    for (size_t i = 0; i < plen; i++) {
        char c = path[i];
        if (c == '/') {
            char nx = path[i + 1];
            if (nx == '\0' || nx == '/') return -1;
            if (nx == '.' && (path[i + 2] == '\0' || path[i + 2] == '/' ||
                              (path[i + 2] == '.' && (path[i + 3] == '\0' || path[i + 3] == '/')))) {
                return -1;
            }
        }
        h ^= (uint8_t)c;
        h *= 16777619U;
    }

    vfs_dcache_entry_t *de = &g_dcache[h & (VFS_DCACHE_SIZE - 1)];
    if (__builtin_expect(de->gen == g_dcache_gen && de->hash == h &&
                         de->path_len == (uint16_t)plen &&
                         memcmp(de->path, path, plen) == 0, 1)) {
        g_last_path.gen      = g_dcache_gen;
        g_last_path.path_len = (uint16_t)plen;
        g_last_path.mflags   = de->mflags;
        g_last_path.vn       = de->vn;
        memcpy(g_last_path.path, path, plen);
        *out_vn = de->vn;
        if (out_mflags) *out_mflags = de->mflags;
        return 0;
    }
    return -1;
}

int vfs_lookup_parent_fast(proc_t *p, const char *path, size_t plen,
                           vnode_t **out_dir, const char **out_leaf,
                           size_t *out_leaf_len, uint32_t *out_leaf_hash,
                           uint64_t *out_mflags) {
    if (!path || path[0] != '/') return -1;
    if (__builtin_expect(p && p->fsuid != 0, 0)) return -1;

    uint16_t ld_len = g_last_dir.path_len;
    if (__builtin_expect(g_last_dir.gen == g_dcache_gen &&
                         ld_len > 0 && plen > (size_t)ld_len + 1 &&
                         path[ld_len] == '/' &&
                         memcmp(g_last_dir.path, path, ld_len) == 0, 1)) {
        const char *leaf = path + ld_len + 1;
        size_t llen = plen - ld_len - 1;
        if (__builtin_expect(llen <= MAX_NAME &&
                             !(leaf[0] == '.' && (llen == 1 || (llen == 2 && leaf[1] == '.'))), 1)) {
            bool clean = true;
            for (size_t j = 0; j < llen; j++) {
                if (__builtin_expect(leaf[j] == '/', 0)) { clean = false; break; }
            }
            if (__builtin_expect(clean, 1)) {
                *out_dir = g_last_dir.vn;
                *out_leaf = leaf;
                *out_leaf_len = llen;
                *out_leaf_hash = tmpfs_hash_bytes(leaf, llen);
                if (out_mflags) *out_mflags = g_last_dir.mflags;
                return 0;
            }
        }
    }

    if (plen >= VFS_DCACHE_PATH_MAX) return -1;
    uint32_t h = 2166136261U;
    uint32_t dir_hash = 0;
    size_t last_slash = 0;
    for (size_t i = 0; i < plen; i++) {
        char c = path[i];
        if (c == '/') {
            char nx = path[i + 1];
            if (nx == '\0' || nx == '/') return -1;
            if (nx == '.' && (path[i + 2] == '\0' || path[i + 2] == '/' ||
                              (path[i + 2] == '.' && (path[i + 3] == '\0' || path[i + 3] == '/')))) {
                return -1;
            }
            if (i > 0) {
                last_slash = i;
                dir_hash = h;
            }
        }
        h ^= (uint8_t)c;
        h *= 16777619U;
    }
    if (last_slash == 0) return -1;
    size_t leaf_len = plen - last_slash - 1;
    if (leaf_len == 0 || leaf_len > MAX_NAME) return -1;

    vfs_dcache_entry_t *de = &g_dcache[dir_hash & (VFS_DCACHE_SIZE - 1)];
    if (__builtin_expect(de->gen == g_dcache_gen && de->hash == dir_hash &&
                         de->path_len == (uint16_t)last_slash &&
                         memcmp(de->path, path, last_slash) == 0, 1)) {
        const char *leaf = path + last_slash + 1;
        vfs_last_dir_set(path, last_slash, de->vn, de->mflags);
        *out_dir = de->vn;
        *out_leaf = leaf;
        *out_leaf_len = leaf_len;
        *out_leaf_hash = tmpfs_hash_bytes(leaf, leaf_len);
        if (out_mflags) *out_mflags = de->mflags;
        return 0;
    }
    return -1;
}

int vfs_lookup_parent_fast_rel(proc_t *p, const char *path, size_t plen,
                               vnode_t **out_dir, const char **out_leaf,
                               size_t *out_leaf_len, uint32_t *out_leaf_hash,
                               uint64_t *out_mflags) {
    if (!p || !path || plen == 0 || path[0] == '/') return -1;
    if (__builtin_expect(p->fsuid != 0, 0)) return -1;
    if (path[0] == '.' && (path[1] == '\0' || path[1] == '/' ||
                           (path[1] == '.' && (path[2] == '\0' || path[2] == '/')))) {
        return -1;
    }
    if (plen >= VFS_DCACHE_PATH_MAX) return -1;

    size_t last_slash = 0;
    for (size_t i = 0; i < plen; i++) {
        if (path[i] == '/') {
            char nx = path[i + 1];
            if (nx == '\0' || nx == '/') return -1;
            if (nx == '.' && (path[i + 2] == '\0' || path[i + 2] == '/' ||
                              (path[i + 2] == '.' && (path[i + 3] == '\0' || path[i + 3] == '/')))) {
                return -1;
            }
            last_slash = i;
        }
    }

    if (last_slash == 0) {
        if (plen > MAX_NAME) return -1;
        if (__builtin_expect(p->cwd_vn != NULL && p->cwd_cache_gen == g_dcache_gen, 1)) {
            *out_dir = p->cwd_vn;
            if (out_mflags) *out_mflags = p->cwd_mflags;
        } else {
            vnode_t *cdir = NULL;
            if (vfs_get_cwd_dir(p, &cdir, out_mflags) < 0) return -1;
            vnode_unref(cdir); /* p->cwd_vn holds the persistent ref */
            *out_dir = p->cwd_vn;
        }
        *out_leaf = path;
        *out_leaf_len = plen;
        *out_leaf_hash = tmpfs_hash_bytes(path, plen);
        return 0;
    }

    size_t leaf_len = plen - last_slash - 1;
    if (leaf_len == 0 || leaf_len > MAX_NAME) return -1;

    const char *cwd = p->cwd[0] ? p->cwd : "/";
    if (cwd[0] != '/') return -1;

    char dir_buf[VFS_DCACHE_PATH_MAX];
    size_t dlen;
    if (cwd[1] == '\0') {
        dlen = 1 + last_slash;
        if (dlen >= VFS_DCACHE_PATH_MAX) return -1;
        dir_buf[0] = '/';
        memcpy(dir_buf + 1, path, last_slash);
    } else {
        size_t clen = strlen(cwd);
        if (clen == 0 || cwd[clen - 1] == '/') return -1;
        dlen = clen + 1 + last_slash;
        if (dlen >= VFS_DCACHE_PATH_MAX) return -1;
        memcpy(dir_buf, cwd, clen);
        dir_buf[clen] = '/';
        memcpy(dir_buf + clen + 1, path, last_slash);
    }

    uint32_t dir_hash = vfs_dcache_hash(dir_buf, dlen);
    vfs_dcache_entry_t *de = &g_dcache[dir_hash & (VFS_DCACHE_SIZE - 1)];
    if (__builtin_expect(de->gen == g_dcache_gen && de->hash == dir_hash &&
                         de->path_len == (uint16_t)dlen &&
                         memcmp(de->path, dir_buf, dlen) == 0, 1)) {
        const char *leaf = path + last_slash + 1;
        if (S_ISDIR(de->vn->mode)) {
            vfs_last_dir_set(dir_buf, dlen, de->vn, de->mflags);
        }
        *out_dir = de->vn;
        *out_leaf = leaf;
        *out_leaf_len = leaf_len;
        *out_leaf_hash = tmpfs_hash_bytes(leaf, leaf_len);
        if (out_mflags) *out_mflags = de->mflags;
        return 0;
    }
    return -1;
}

int vfs_lookup_parent(const char *cwd, const char *path,
                      vnode_t **out_dir, char *leaf_name, char *resolved_dir) {
    return vfs_lookup_parent_mflags(cwd, path, out_dir, leaf_name, resolved_dir, NULL);
}

int vfs_get_cwd_dir(proc_t *p, vnode_t **out_dir, uint64_t *out_mflags) {
    if (!p) return -EINVAL;
    if (__builtin_expect(p->cwd_vn != NULL && p->cwd_cache_gen == g_dcache_gen, 1)) {
        vnode_ref(p->cwd_vn);
        *out_dir = p->cwd_vn;
        if (out_mflags) *out_mflags = p->cwd_mflags;
        return 0;
    }
    vnode_t *dir = NULL;
    uint64_t mf = 0;
    const char *cwd = p->cwd[0] ? p->cwd : "/";
    int rc = vfs_lookup_path_mflags("/", cwd, true, &dir, NULL, &mf);
    if (rc < 0) return rc;
    if (p->cwd_vn) vnode_unref(p->cwd_vn);
    p->cwd_vn = dir;
    p->cwd_mflags = mf;
    p->cwd_cache_gen = g_dcache_gen;
    vnode_ref(dir);
    *out_dir = dir;
    if (out_mflags) *out_mflags = mf;
    return 0;
}

/* ==================== Pipes ==================== */

static inline void pipe_wake_one(pipe_buf_t *p) {
    if (__builtin_expect(p->fast_waiter != NULL, 1)) {
        sched_wake_pipe_fast(p);
        if (__builtin_expect(g_sched_hot.sm_multi_wait != 0, 0)) sched_wake_one(p);
        return;
    }
    if (__builtin_expect(sched_chan_has_waiters(p) || g_sched_hot.sm_multi_wait != 0, 0)) {
        sched_wake_one(p);
    }
}

static inline void pipe_wake_writer_one(pipe_buf_t *p) {
    if (__builtin_expect(p->fast_writer != NULL, 0)) {
        sched_wake_slot_fast(&p->fast_writer);
        if (__builtin_expect(g_sched_hot.sm_multi_wait != 0, 0)) sched_wake_one(p);
        return;
    }
    if (__builtin_expect(sched_chan_has_waiters(p) || g_sched_hot.sm_multi_wait != 0, 0)) {
        sched_wake_one(p);
    }
}

static inline void pipe_wake_all(pipe_buf_t *p) {
    if (__builtin_expect(p->fast_waiter != NULL, 0)) {
        sched_wake_pipe_fast(p);
    }
    if (__builtin_expect(p->fast_writer != NULL, 0)) {
        sched_wake_slot_fast(&p->fast_writer);
    }
    sched_wake(p);
}

static inline size_t pipe_zc_bytes(const pipe_buf_t *p) {
    if (!p || p->zc_cnt == 0) return 0;
    return (size_t)p->zc_bytes;
}

static inline size_t pipe_total_bytes(const pipe_buf_t *p) {
    return p ? (p->count + pipe_zc_bytes(p)) : 0;
}

static void pipe_zc_release_all(pipe_buf_t *p) {
    if (!p || !p->zc_pages) return;
    while (p->zc_cnt > 0) {
        pmm_ref_dec_fast(p->zc_pages[p->zc_head]);
        p->zc_head = (p->zc_head + 1) & (p->zc_cap - 1);
        p->zc_cnt--;
    }
    p->zc_head = p->zc_tail = p->zc_head_off = p->zc_bytes = 0;
    kfree(p->zc_pages);
    p->zc_pages = NULL;
    p->zc_cap = 0;
}

static ssize_t pipe_zc_read_copy(pipe_buf_t *p, bool to_user, uint64_t dst_ptr, size_t len, bool peek) {
    if (to_user && (dst_ptr < PAGE_SIZE || dst_ptr >= USER_VA_MAX || len > USER_VA_MAX - dst_ptr)) {
        return -EFAULT;
    }
    size_t todo = MIN(len, (size_t)p->zc_bytes);
    if (todo == 0) return 0;

    if (to_user && !peek) {
        if (arch_uaccess_copy_pages_to_user((void *)dst_ptr, p->zc_pages,
                                            p->zc_head, p->zc_cap - 1,
                                            p->zc_head_off, todo) == 0) {
            size_t total_off = (size_t)p->zc_head_off + todo;
            uint32_t full_pg = (uint32_t)(total_off >> PAGE_SHIFT);
            uint32_t new_off = (uint32_t)(total_off & (PAGE_SIZE - 1));
            uint32_t idx = p->zc_head;
            uint32_t rem_pg = p->zc_cnt;
            uint32_t mask = p->zc_cap - 1;
            for (uint32_t k = 0; k < full_pg && rem_pg > 0; k++) {
                pmm_ref_dec_fast(p->zc_pages[idx]);
                idx = (idx + 1) & mask;
                rem_pg--;
            }
            p->zc_bytes -= (uint32_t)todo;
            if (p->zc_bytes == 0) {
                while (rem_pg > 0) {
                    pmm_ref_dec_fast(p->zc_pages[idx]);
                    idx = (idx + 1) & mask;
                    rem_pg--;
                }
                p->zc_head = p->zc_tail = p->zc_cnt = p->zc_head_off = 0;
            } else {
                p->zc_head = idx;
                p->zc_cnt = rem_pg;
                p->zc_head_off = new_off;
            }
            return (ssize_t)todo;
        }
    }

    size_t done = 0;
    uint32_t idx = p->zc_head;
    uint32_t rem_pg = p->zc_cnt;
    uint32_t off = p->zc_head_off;
    uint32_t mask = p->zc_cap - 1;
    while (done < todo && rem_pg > 0) {
        paddr_t pa = p->zc_pages[idx];
        size_t chunk = MIN(todo - done, PAGE_SIZE - off);
        if (off + chunk == PAGE_SIZE) {
            /* Coalesce consecutive physically contiguous pages into one uaccess copy */
            paddr_t next_pa = pa + PAGE_SIZE;
            uint32_t run_pg = 1;
            while (done + chunk < todo && run_pg < rem_pg) {
                uint32_t nidx = (idx + run_pg) & mask;
                if (p->zc_pages[nidx] != next_pa) break;
                size_t add = MIN(todo - done - chunk, PAGE_SIZE);
                chunk += add;
                run_pg++;
                next_pa += PAGE_SIZE;
                if (add < PAGE_SIZE) break;
            }
        }
        const uint8_t *src = (const uint8_t *)pa_to_va(pa) + off;
        if (to_user) {
            if (arch_uaccess_copy((void *)(dst_ptr + done), src, chunk) < 0) {
                if (!peek && done > 0) {
                    p->zc_bytes -= (uint32_t)done;
                    if (p->zc_bytes == 0) {
                        while (rem_pg > 0) {
                            pmm_ref_dec_fast(p->zc_pages[idx]);
                            idx = (idx + 1) & mask;
                            rem_pg--;
                        }
                        p->zc_head = p->zc_tail = p->zc_cnt = p->zc_head_off = 0;
                    } else {
                        p->zc_head = idx;
                        p->zc_cnt = rem_pg;
                        p->zc_head_off = off;
                    }
                }
                return done > 0 ? (ssize_t)done : -EFAULT;
            }
        } else {
            memcpy((uint8_t *)(uintptr_t)dst_ptr + done, src, chunk);
        }
        done += chunk;
        size_t total_off = (size_t)off + chunk;
        uint32_t full_pg = (uint32_t)(total_off >> PAGE_SHIFT);
        off = (uint32_t)(total_off & (PAGE_SIZE - 1));
        for (uint32_t k = 0; k < full_pg && rem_pg > 0; k++) {
            if (!peek) pmm_ref_dec_fast(p->zc_pages[idx]);
            idx = (idx + 1) & mask;
            rem_pg--;
        }
    }
    if (!peek) {
        p->zc_bytes -= (uint32_t)done;
        if (p->zc_bytes == 0) {
            while (rem_pg > 0) {
                pmm_ref_dec_fast(p->zc_pages[idx]);
                idx = (idx + 1) & mask;
                rem_pg--;
            }
            p->zc_head = p->zc_tail = p->zc_cnt = p->zc_head_off = 0;
        } else {
            p->zc_head = idx;
            p->zc_cnt = rem_pg;
            p->zc_head_off = off;
        }
    }
    return (ssize_t)done;
}

int pipe_create(file_t **rfile, file_t **wfile, uint32_t flags) {
    pipe_buf_t *p = (pipe_buf_t *)kzalloc(sizeof(pipe_buf_t));
    if (!p) return -ENOMEM;
    p->cap = PIPE_BUF_CAP;
    p->data = (uint8_t *)kmalloc(p->cap);
    if (!p->data) { kfree(p); return -ENOMEM; }
    p->readers = 1;
    p->writers = 1;

    file_t *rf = file_alloc();
    file_t *wf = file_alloc();
    if (!rf || !wf) {
        if (rf) file_unref(rf);
        if (wf) file_unref(wf);
        kfree(p->data);
        kfree(p);
        return -ENOMEM;
    }

    rf->type = FILE_TYPE_PIPE;
    rf->flags = O_RDONLY | (flags & O_NONBLOCK);
    rf->pipe = p;
    rf->pipe_is_write = false;
    strcpy(rf->path, "pipe:[r]");

    wf->type = FILE_TYPE_PIPE;
    wf->flags = O_WRONLY | (flags & O_NONBLOCK);
    wf->pipe = p;
    wf->pipe_is_write = true;
    strcpy(wf->path, "pipe:[w]");

    *rfile = rf;
    *wfile = wf;
    return 0;
}

bool pipe_can_read(pipe_buf_t *p) {
    return !p || p->count > 0 || p->zc_cnt > 0 || p->writers == 0;
}

bool pipe_can_write(pipe_buf_t *p) {
    return !p || pipe_total_bytes(p) < p->cap || p->readers == 0;
}

size_t pipe_count(pipe_buf_t *p) {
    return pipe_total_bytes(p);
}

size_t pipe_get_cap(pipe_buf_t *p) {
    return p ? p->cap : PIPE_BUF_CAP;
}

int pipe_set_cap(pipe_buf_t *p, size_t req_cap) {
    if (!p) return -EINVAL;
    if ((int64_t)req_cap < 0 || req_cap > (1ULL << 31)) return -EINVAL;
    size_t cap = PAGE_SIZE;
    while (cap < req_cap && cap < (2U << 20)) cap <<= 1;
    proc_t *cur = proc_current();
    size_t max_cap = (cur && cur->euid == 0) ? (2U << 20) : (1U << 20);
    if (req_cap > max_cap) return (cur && cur->euid == 0) ? -ENOMEM : -EPERM;
    if (cap > max_cap) cap = max_cap;
    size_t tot = pipe_total_bytes(p);
    if (tot > cap) return -EBUSY;
    if (cap == p->cap) return (int)cap;
    uint8_t *ndata = (uint8_t *)kmalloc(cap);
    if (!ndata) return -ENOMEM;
    size_t pos = 0;
    if (p->zc_cnt > 0) {
        ssize_t zc = pipe_zc_read_copy(p, false, (uint64_t)(uintptr_t)ndata, pipe_zc_bytes(p), false);
        if (zc > 0) pos += (size_t)zc;
    }
    if (p->count > 0) {
        size_t first = MIN(p->count, p->cap - p->head);
        memcpy(ndata + pos, p->data + p->head, first);
        if (p->count > first) {
            memcpy(ndata + pos + first, p->data, p->count - first);
        }
        pos += p->count;
    }
    kfree(p->data);
    p->data = ndata;
    p->cap  = cap;
    p->head = 0;
    p->count = pos;
    p->tail = pos & (cap - 1);
    pipe_wake_all(p);
    return (int)cap;
}

uint32_t pipe_poll_mask(file_t *f) {
    if (!f || !f->pipe) return 0x0010U; /* POLLHUP */
    pipe_buf_t *p = f->pipe;
    uint32_t m = 0;
    size_t tot = pipe_total_bytes(p);
    if (!f->pipe_is_write) {
        if (tot > 0) m |= 0x0001U; /* POLLIN */
        if (p->writers == 0) m |= 0x0010U; /* POLLHUP */
    } else {
        if (p->readers == 0) m |= 0x0008U | 0x0004U; /* POLLERR | POLLOUT */
        else if ((p->cap > tot && p->cap - tot >= PAGE_SIZE) || tot == 0) m |= 0x0004U; /* POLLOUT */
    }
    return m;
}

static ssize_t pipe_read(file_t *f, void *buf, size_t len) {
    pipe_buf_t *p = f->pipe;
    if (!p) return -EBADF;
    if (len == 0) return 0;

    while (p->count == 0 && p->zc_cnt == 0) {
        if (p->writers == 0) return 0; /* EOF */
        if (f->flags & O_NONBLOCK) return -EAGAIN;
        if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
        sched_sleep(p, 0);
    }

    uint8_t *dst = (uint8_t *)buf;
    size_t total = 0;
    if (p->zc_cnt > 0) {
        ssize_t zc = pipe_zc_read_copy(p, false, (uint64_t)(uintptr_t)dst, len, false);
        if (zc > 0) total += (size_t)zc;
    }
    if (total < len && p->zc_cnt == 0 && p->count > 0) {
        size_t n = MIN(len - total, p->count);
        size_t first = MIN(n, p->cap - p->head);
        memcpy(dst + total, p->data + p->head, first);
        if (n > first) {
            memcpy(dst + total + first, p->data, n - first);
        }
        p->count -= n;
        if (p->count == 0) {
            p->head = 0;
            p->tail = 0;
        } else {
            p->head = (p->head + n) & (p->cap - 1);
        }
        total += n;
    }
    pipe_wake_all(p);
    return (ssize_t)total;
}

ssize_t pipe_read_user(file_t *f, vaddr_t ubuf, size_t len) {
    if (!f || f->type != FILE_TYPE_PIPE || f->pipe_is_write || !f->pipe) return -EBADF;
    pipe_buf_t *p = f->pipe;
    if (len == 0) return 0;

    while (p->count == 0 && p->zc_cnt == 0) {
        if (p->writers == 0) return 0; /* EOF */
        if (f->flags & O_NONBLOCK) return -EAGAIN;
        if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
        sched_sleep(p, 0);
    }

    size_t total = 0;
    if (p->zc_cnt > 0) {
        proc_t *cur = proc_current();
        if (cur && cur->mm) {
            /* If reader & writer share the same non-zero sub-page offset (e.g. malloc +0x10),
             * copy only the head partial page so the middle full pages can be adopted zero-copy. */
            if (p->zc_head_off != 0 && (ubuf & (PAGE_SIZE - 1)) == p->zc_head_off) {
                size_t head_rem = PAGE_SIZE - p->zc_head_off;
                if (len >= head_rem + PAGE_SIZE && p->zc_bytes >= head_rem + PAGE_SIZE) {
                    ssize_t hz = pipe_zc_read_copy(p, true, ubuf, head_rem, false);
                    if (hz < 0) return hz;
                    total += (size_t)hz;
                }
            }
            if (p->zc_cnt > 0 && p->zc_head_off == 0 && p->zc_bytes >= PAGE_SIZE &&
                ((ubuf + total) & (PAGE_SIZE - 1)) == 0 && (len - total) >= PAGE_SIZE) {
                while (p->zc_bytes >= PAGE_SIZE && (len - total) >= PAGE_SIZE) {
                    uint32_t want_pg = (uint32_t)((len - total) >> PAGE_SHIFT);
                    uint32_t full_pg = p->zc_bytes >> PAGE_SHIFT;
                    uint32_t avail_pg = MIN(want_pg, full_pg);
                    uint32_t contig = MIN(avail_pg, p->zc_cap - p->zc_head);
                    if (mm_adopt_pages(cur->mm, ubuf + total, contig, &p->zc_pages[p->zc_head]) != 0) {
                        break;
                    }
                    p->zc_head = (p->zc_head + contig) & (p->zc_cap - 1);
                    p->zc_cnt -= contig;
                    p->zc_bytes -= (contig << PAGE_SHIFT);
                    total += (size_t)contig << PAGE_SHIFT;
                    if (p->zc_cnt == 0) {
                        p->zc_head = p->zc_tail = p->zc_head_off = p->zc_bytes = 0;
                    }
                }
            }
        }
        if (total < len && p->zc_cnt > 0) {
            ssize_t zc = pipe_zc_read_copy(p, true, ubuf + total, len - total, false);
            if (zc < 0) {
                if (total > 0) { pipe_wake_writer_one(p); return (ssize_t)total; }
                return zc;
            }
            total += (size_t)zc;
        }
    }

    if (total < len && p->zc_cnt == 0 && p->count > 0) {
        size_t n = MIN(len - total, p->count);
        size_t first = MIN(n, p->cap - p->head);
        if (copy_to_user(ubuf + total, p->data + p->head, first) < 0) {
            if (total > 0) { pipe_wake_writer_one(p); return (ssize_t)total; }
            return -EFAULT;
        }
        if (n > first) {
            if (copy_to_user(ubuf + total + first, p->data, n - first) < 0) {
                if (total > 0) { pipe_wake_writer_one(p); return (ssize_t)total; }
                return -EFAULT;
            }
        }
        p->count -= n;
        if (p->count == 0) {
            p->head = 0;
            p->tail = 0;
        } else {
            p->head = (p->head + n) & (p->cap - 1);
        }
        total += n;
    }
    pipe_wake_writer_one(p);
    return (ssize_t)total;
}

ssize_t pipe_read_fast(proc_t *cur, file_t *f, vaddr_t ubuf, size_t len) {
    pipe_buf_t *p = f->pipe;
    if (__builtin_expect(!p || f->pipe_is_write, 0)) return -EBADF;
    if (__builtin_expect(ubuf < PAGE_SIZE || len > USER_VA_MAX - ubuf, 0)) return -EFAULT;

    if (p->count == 0 && p->zc_cnt == 0) {
        if (__builtin_expect(p->writers == 0, 0)) return 0;
        if (__builtin_expect((f->flags & O_NONBLOCK) != 0, 0)) return -EAGAIN;
        bool was_fpu_owner = (g_fpu_owner == cur);
        while (p->count == 0 && p->zc_cnt == 0) {
            if (p->writers == 0) {
                if (__builtin_expect(was_fpu_owner && g_fpu_owner != cur, 0)) {
                    return FAST_SYSCALL_FALLBACK;
                }
                return 0;
            }
            cur->tf = NULL; /* fast C path has no trapframe_t on stack */
            sched_sleep_pipe_fast(cur, p);
            if (__builtin_expect(cur->sig_pending != 0 || cur->tracer_pid != 0 ||
                                 cur->has_saved_sigmask || cur->syscall_restart ||
                                 cur->need_resched || g_rt_timer_earliest_ns != 0 ||
                                 (was_fpu_owner && g_fpu_owner != cur), 0)) {
                return FAST_SYSCALL_FALLBACK;
            }
        }
    }

    if (__builtin_expect(p->zc_cnt > 0, 0)) {
        size_t total = 0;
        if (cur->mm) {
            if (p->zc_head_off != 0 && (ubuf & (PAGE_SIZE - 1)) == p->zc_head_off) {
                size_t head_rem = PAGE_SIZE - p->zc_head_off;
                if (len >= head_rem + PAGE_SIZE && p->zc_bytes >= head_rem + PAGE_SIZE) {
                    ssize_t hz = pipe_zc_read_copy(p, true, ubuf, head_rem, false);
                    if (hz < 0) return hz;
                    total += (size_t)hz;
                }
            }
            if (p->zc_cnt > 0 && p->zc_head_off == 0 && p->zc_bytes >= PAGE_SIZE &&
                ((ubuf + total) & (PAGE_SIZE - 1)) == 0 && (len - total) >= PAGE_SIZE) {
                while (p->zc_bytes >= PAGE_SIZE && (len - total) >= PAGE_SIZE) {
                    uint32_t want_pg = (uint32_t)((len - total) >> PAGE_SHIFT);
                    uint32_t full_pg = p->zc_bytes >> PAGE_SHIFT;
                    uint32_t avail_pg = MIN(want_pg, full_pg);
                    uint32_t contig = MIN(avail_pg, p->zc_cap - p->zc_head);
                    if (mm_adopt_pages(cur->mm, ubuf + total, contig, &p->zc_pages[p->zc_head]) != 0) {
                        break;
                    }
                    p->zc_head = (p->zc_head + contig) & (p->zc_cap - 1);
                    p->zc_cnt -= contig;
                    p->zc_bytes -= (contig << PAGE_SHIFT);
                    total += (size_t)contig << PAGE_SHIFT;
                    if (p->zc_cnt == 0) {
                        p->zc_head = p->zc_tail = p->zc_head_off = p->zc_bytes = 0;
                    }
                }
            }
        }
        if (total < len && p->zc_cnt > 0) {
            ssize_t zc = pipe_zc_read_copy(p, true, ubuf + total, len - total, false);
            if (zc < 0) {
                if (total > 0) {
                    pipe_wake_writer_one(p);
                    return (ssize_t)total;
                }
                return zc;
            }
            total += (size_t)zc;
        }
        if (total < len && p->zc_cnt == 0 && p->count > 0) {
            size_t n = MIN(len - total, p->count);
            size_t first = MIN(n, p->cap - p->head);
            if (arch_uaccess_copy((void *)(ubuf + total), p->data + p->head, first) < 0) {
                pipe_wake_writer_one(p);
                return (ssize_t)total;
            }
            if (n > first &&
                arch_uaccess_copy((void *)(ubuf + total + first), p->data, n - first) < 0) {
                pipe_wake_writer_one(p);
                return (ssize_t)total;
            }
            p->count -= n;
            if (p->count == 0) {
                p->head = 0;
                p->tail = 0;
            } else {
                p->head = (p->head + n) & (p->cap - 1);
            }
            total += n;
        }
        pipe_wake_writer_one(p);
        return (ssize_t)total;
    }

    size_t old_cnt = p->count;
    if (len == 1) {
        if (__builtin_expect(arch_uaccess_write_u8((void *)ubuf, p->data[p->head]) < 0, 0)) {
            return -EFAULT;
        }
        if (--p->count == 0) {
            p->head = 0;
            p->tail = 0;
        } else {
            p->head = (p->head + 1) & (p->cap - 1);
        }
        if (__builtin_expect(p->fast_writer != NULL ||
                             ((old_cnt >= p->cap - PAGE_SIZE || g_sched_hot.sm_multi_wait != 0) &&
                              (sched_chan_has_waiters(p) || g_sched_hot.sm_multi_wait != 0)), 0)) {
            pipe_wake_writer_one(p);
        }
        return 1;
    }
    if (len == 4 && old_cnt >= 4 && (ubuf & 3ULL) == 0 && p->cap - p->head >= 4) {
        uint32_t v;
        memcpy(&v, p->data + p->head, 4);
        if (__builtin_expect(arch_uaccess_write_u32((void *)ubuf, v) < 0, 0)) {
            return -EFAULT;
        }
        p->count -= 4;
        if (p->count == 0) {
            p->head = 0;
            p->tail = 0;
        } else {
            p->head = (p->head + 4) & (p->cap - 1);
        }
        if (__builtin_expect(p->fast_writer != NULL ||
                             ((old_cnt >= p->cap - PAGE_SIZE || g_sched_hot.sm_multi_wait != 0) &&
                              (sched_chan_has_waiters(p) || g_sched_hot.sm_multi_wait != 0)), 0)) {
            pipe_wake_writer_one(p);
        }
        return 4;
    }

    size_t n = MIN(len, old_cnt);
    size_t first = MIN(n, p->cap - p->head);
    if (__builtin_expect(arch_uaccess_copy((void *)ubuf, p->data + p->head, first) < 0, 0)) {
        return -EFAULT;
    }
    if (__builtin_expect(n > first, 0)) {
        if (arch_uaccess_copy((void *)(ubuf + first), p->data, n - first) < 0) {
            return -EFAULT;
        }
    }
    p->count -= n;
    if (p->count == 0) {
        p->head = 0;
        p->tail = 0;
    } else {
        p->head = (p->head + n) & (p->cap - 1);
    }
    if (__builtin_expect(p->fast_writer != NULL ||
                         ((old_cnt >= p->cap - PAGE_SIZE || g_sched_hot.sm_multi_wait != 0) &&
                          (sched_chan_has_waiters(p) || g_sched_hot.sm_multi_wait != 0)), 0)) {
        pipe_wake_writer_one(p);
    }
    return (ssize_t)n;
}

ssize_t pipe_peek(file_t *f, void *buf, size_t len) {
    if (!f || f->type != FILE_TYPE_PIPE || f->pipe_is_write || !f->pipe) return -EINVAL;
    pipe_buf_t *p = f->pipe;
    if (len == 0) return 0;

    while (p->count == 0 && p->zc_cnt == 0) {
        if (p->writers == 0) return 0; /* EOF */
        if (f->flags & O_NONBLOCK) return -EAGAIN;
        if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
        sched_sleep(p, 0);
    }

    uint8_t *dst = (uint8_t *)buf;
    size_t total = 0;
    if (p->zc_cnt > 0) {
        ssize_t zc = pipe_zc_read_copy(p, false, (uint64_t)(uintptr_t)dst, len, true);
        if (zc > 0) total += (size_t)zc;
    }
    if (total < len && p->count > 0) {
        size_t n = MIN(len - total, p->count);
        size_t first = MIN(n, p->cap - p->head);
        memcpy(dst + total, p->data + p->head, first);
        if (n > first) {
            memcpy(dst + total + first, p->data, n - first);
        }
        total += n;
    }
    return (ssize_t)total;
}

static ssize_t pipe_write(file_t *f, const void *buf, size_t len) {
    pipe_buf_t *p = f->pipe;
    if (!p) return -EBADF;
    if (len == 0) return 0;

    const uint8_t *src = (const uint8_t *)buf;
    size_t written = 0;
    while (written < len) {
        if (p->readers == 0) {
            if (written > 0) return (ssize_t)written;
            if (g_current) proc_send_signal(g_current, SIGPIPE);
            return -EPIPE;
        }
        size_t tot = pipe_total_bytes(p);
        if (tot >= p->cap) {
            if (f->flags & O_NONBLOCK) {
                return written > 0 ? (ssize_t)written : -EAGAIN;
            }
            if (written > 0) return (ssize_t)written;
            if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
            sched_sleep(p, 0);
            continue;
        }
        if (p->count == 0) {
            p->head = 0;
            p->tail = 0;
        }
        size_t space = p->cap - tot;
        size_t chunk = MIN(len - written, space);
        size_t first = MIN(chunk, p->cap - p->tail);
        memcpy(p->data + p->tail, src + written, first);
        if (chunk > first) {
            memcpy(p->data, src + written + first, chunk - first);
        }
        p->tail = (p->tail + chunk) & (p->cap - 1);
        p->count += chunk;
        written += chunk;
        pipe_wake_all(p);
    }
    return (ssize_t)written;
}

ssize_t pipe_write_user(file_t *f, vaddr_t ubuf, size_t len) {
    if (!f || f->type != FILE_TYPE_PIPE || !f->pipe_is_write || !f->pipe) return -EBADF;
    pipe_buf_t *p = f->pipe;
    if (len == 0) return 0;

    proc_t *cur = proc_current();
    if (!cur || !cur->mm) return -EFAULT;

    size_t written = 0;
    while (written < len) {
        if (p->readers == 0) {
            if (written > 0) return (ssize_t)written;
            if (g_current) proc_send_signal(g_current, SIGPIPE);
            return -EPIPE;
        }
        size_t tot = pipe_total_bytes(p);
        if (tot >= p->cap) {
            if (f->flags & O_NONBLOCK) {
                return written > 0 ? (ssize_t)written : -EAGAIN;
            }
            if (written > 0) return (ssize_t)written;
            if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
            sched_sleep(p, 0);
            continue;
        }
        size_t space = p->cap - tot;
        size_t rem = len - written;
        /* CoW page-loan zero-copy path for bulk writes (aligned or unaligned when queue empty) */
        vaddr_t ucur = ubuf + written;
        bool can_loan = (!p->zc_disabled && p->count == 0 &&
                         rem >= 2 * PAGE_SIZE && space >= 2 * PAGE_SIZE &&
                         (p->zc_cnt == 0 ||
                          (((p->zc_head_off + p->zc_bytes) & (PAGE_SIZE - 1)) == 0 &&
                           (ucur & (PAGE_SIZE - 1)) == 0)));
        if (can_loan) {
            if (!p->zc_pages) {
                p->zc_pages = (paddr_t *)kmalloc(PIPE_ZC_MAX_PAGES * sizeof(paddr_t));
                if (p->zc_pages) p->zc_cap = PIPE_ZC_MAX_PAGES;
            }
            if (p->zc_pages && p->zc_cnt < p->zc_cap) {
                size_t chunk = MIN(rem, space);
                uint32_t head_off = (uint32_t)(ucur & (PAGE_SIZE - 1));
                vaddr_t first_va = PAGE_ALIGN_DOWN(ucur);
                uint32_t want_pg = (uint32_t)((head_off + chunk + PAGE_SIZE - 1) >> PAGE_SHIFT);
                uint32_t free_pg = p->zc_cap - p->zc_cnt;
                if (want_pg > free_pg) {
                    want_pg = free_pg;
                    chunk = ((size_t)want_pg << PAGE_SHIFT) - head_off;
                    if (chunk > rem) chunk = rem;
                    if (chunk > space) chunk = space;
                }
                if (want_pg > 0 && chunk >= 2 * PAGE_SIZE) {
                    uint32_t first_pg = MIN(want_pg, p->zc_cap - p->zc_tail);
                    bool src_mod = false;
                    size_t loaned = mm_loan_pages(cur->mm, first_va, first_pg,
                                                  &p->zc_pages[p->zc_tail], &src_mod);
                    if (loaned == first_pg) {
                        uint32_t rem_pg = want_pg - first_pg;
                        bool ok = true;
                        if (rem_pg > 0) {
                            bool src_mod2 = false;
                            size_t loaned2 = mm_loan_pages(cur->mm,
                                                           first_va + ((size_t)first_pg << PAGE_SHIFT),
                                                           rem_pg, &p->zc_pages[0], &src_mod2);
                            if (loaned2 == rem_pg) {
                                src_mod = src_mod || src_mod2;
                            } else {
                                for (uint32_t k = 0; k < first_pg; k++) {
                                    pmm_ref_dec_fast(p->zc_pages[p->zc_tail + k]);
                                }
                                ok = false;
                            }
                        }
                        if (ok) {
                            if (src_mod) {
                                if (++p->zc_dirty_streak >= 4) p->zc_disabled = true;
                            } else {
                                p->zc_dirty_streak = 0;
                            }
                            if (p->zc_cnt == 0) p->zc_head_off = head_off;
                            p->zc_tail = (p->zc_tail + want_pg) & (p->zc_cap - 1);
                            p->zc_cnt += want_pg;
                            p->zc_bytes += (uint32_t)chunk;
                            written += chunk;
                            pipe_wake_one(p);
                            continue;
                        }
                    }
                }
            }
        }
        if (p->count == 0) {
            p->head = 0;
            p->tail = 0;
        }
        size_t chunk = MIN(rem, space);
        size_t first = MIN(chunk, p->cap - p->tail);
        if (copy_from_user(p->data + p->tail, ubuf + written, first) < 0) {
            return written > 0 ? (ssize_t)written : -EFAULT;
        }
        if (chunk > first) {
            if (copy_from_user(p->data, ubuf + written + first, chunk - first) < 0) {
                return written > 0 ? (ssize_t)written : -EFAULT;
            }
        }
        p->tail = (p->tail + chunk) & (p->cap - 1);
        p->count += chunk;
        written += chunk;
        pipe_wake_one(p);
    }
    return (ssize_t)written;
}

ssize_t pipe_write_fast(proc_t *cur, file_t *f, vaddr_t ubuf, size_t len) {
    pipe_buf_t *p = f->pipe;
    if (__builtin_expect(!p || !f->pipe_is_write, 0)) return -EBADF;
    if (__builtin_expect(p->readers == 0, 0)) return FAST_SYSCALL_FALLBACK;
    if (__builtin_expect(ubuf < PAGE_SIZE || len > USER_VA_MAX - ubuf, 0)) return -EFAULT;

    size_t tot = pipe_total_bytes(p);
    if (__builtin_expect(tot >= p->cap, 0)) {
        if (f->flags & O_NONBLOCK) return -EAGAIN;
        bool was_fpu_owner = (g_fpu_owner == cur);
        while ((tot = pipe_total_bytes(p)) >= p->cap) {
            if (p->readers == 0) return FAST_SYSCALL_FALLBACK;
            cur->tf = NULL; /* fast C path has no trapframe_t on stack */
            sched_sleep_slot_fast(cur, p, &p->fast_writer);
            if (__builtin_expect(cur->sig_pending != 0 || cur->tracer_pid != 0 ||
                                 cur->has_saved_sigmask || cur->syscall_restart ||
                                 cur->need_resched || g_rt_timer_earliest_ns != 0 ||
                                 (was_fpu_owner && g_fpu_owner != cur), 0)) {
                return FAST_SYSCALL_FALLBACK;
            }
        }
        if (__builtin_expect(p->readers == 0, 0)) return FAST_SYSCALL_FALLBACK;
    }

    size_t space = p->cap - tot;
    if (__builtin_expect(len <= space, 1)) {
        if (len == 1) {
            int b = arch_uaccess_read_u8((const void *)ubuf);
            if (__builtin_expect(b < 0, 0)) return -EFAULT;
            if (p->count == 0) {
                p->head = 0;
                p->tail = 0;
            }
            p->data[p->tail] = (uint8_t)b;
            p->tail = (p->tail + 1) & (p->cap - 1);
            p->count++;
            pipe_wake_one(p);
            return 1;
        }
        if (len == 4 && (ubuf & 3ULL) == 0) {
            uint32_t v;
            if (__builtin_expect(arch_uaccess_read_u32((const void *)ubuf, &v) < 0, 0)) {
                return -EFAULT;
            }
            if (p->count == 0) {
                p->head = 0;
                p->tail = 0;
            }
            if (__builtin_expect(p->cap - p->tail >= 4, 1)) {
                memcpy(p->data + p->tail, &v, 4);
            } else {
                size_t first = p->cap - p->tail;
                memcpy(p->data + p->tail, &v, first);
                memcpy(p->data, (const uint8_t *)&v + first, 4 - first);
            }
            p->tail = (p->tail + 4) & (p->cap - 1);
            p->count += 4;
            pipe_wake_one(p);
            return 4;
        }
        if (__builtin_expect(!p->zc_disabled && p->count == 0 && len >= 2 * PAGE_SIZE &&
                             (p->zc_cnt == 0 ||
                              (((p->zc_head_off + p->zc_bytes) & (PAGE_SIZE - 1)) == 0 &&
                               (ubuf & (PAGE_SIZE - 1)) == 0)), 0)) {
            if (!p->zc_pages) {
                p->zc_pages = (paddr_t *)kmalloc(PIPE_ZC_MAX_PAGES * sizeof(paddr_t));
                if (p->zc_pages) p->zc_cap = PIPE_ZC_MAX_PAGES;
            }
            if (p->zc_pages) {
                uint32_t head_off = (uint32_t)(ubuf & (PAGE_SIZE - 1));
                vaddr_t first_va = PAGE_ALIGN_DOWN(ubuf);
                uint32_t want_pg = (uint32_t)((head_off + len + PAGE_SIZE - 1) >> PAGE_SHIFT);
                if (want_pg <= p->zc_cap - p->zc_cnt) {
                    uint32_t first_pg = MIN(want_pg, p->zc_cap - p->zc_tail);
                    bool src_mod = false;
                    size_t loaned = mm_loan_pages(cur->mm, first_va, first_pg,
                                                  &p->zc_pages[p->zc_tail], &src_mod);
                    if (loaned == first_pg) {
                        uint32_t rem_pg = want_pg - first_pg;
                        bool ok = true;
                        if (rem_pg > 0) {
                            bool src_mod2 = false;
                            size_t loaned2 = mm_loan_pages(cur->mm,
                                                           first_va + ((size_t)first_pg << PAGE_SHIFT),
                                                           rem_pg, &p->zc_pages[0], &src_mod2);
                            if (loaned2 == rem_pg) {
                                src_mod = src_mod || src_mod2;
                            } else {
                                /* Undo first chunk if second failed */
                                for (uint32_t k = 0; k < first_pg; k++) {
                                    pmm_ref_dec_fast(p->zc_pages[p->zc_tail + k]);
                                }
                                ok = false;
                            }
                        }
                        if (ok) {
                            if (src_mod) {
                                if (++p->zc_dirty_streak >= 4) p->zc_disabled = true;
                            } else {
                                p->zc_dirty_streak = 0;
                            }
                            if (p->zc_cnt == 0) p->zc_head_off = head_off;
                            p->zc_tail = (p->zc_tail + want_pg) & (p->zc_cap - 1);
                            p->zc_cnt += want_pg;
                            p->zc_bytes += (uint32_t)len;
                            pipe_wake_one(p);
                            return (ssize_t)len;
                        }
                    }
                }
            }
            /* Fall through directly to ring copy if pages are unmapped or shared */
        }
        if (p->count == 0) {
            p->head = 0;
            p->tail = 0;
        }
        size_t first = MIN(len, p->cap - p->tail);
        if (__builtin_expect(arch_uaccess_copy(p->data + p->tail, (const void *)ubuf, first) < 0, 0)) {
            return -EFAULT;
        }
        if (__builtin_expect(len > first, 0)) {
            if (arch_uaccess_copy(p->data, (const void *)(ubuf + first), len - first) < 0) {
                return -EFAULT;
            }
        }
        p->tail = (p->tail + len) & (p->cap - 1);
        p->count += len;
        pipe_wake_one(p);
        return (ssize_t)len;
    }
    return FAST_SYSCALL_FALLBACK;
}

static void pipe_close(file_t *f) {
    pipe_buf_t *p = f->pipe;
    if (!p) return;
    if (f->pipe_is_write) {
        if (p->writers > 0) p->writers--;
    } else {
        if (p->readers > 0) p->readers--;
    }
    pipe_wake_all(p);
    if (p->readers == 0 && p->writers == 0) {
        pipe_zc_release_all(p);
        kfree(p->data);
        kfree(p);
    }
    f->pipe = NULL;
}

/* ==================== File & FD Table Management ==================== */

file_t *g_file_free = NULL;

file_t *file_alloc(void) {
    file_t *f = g_file_free;
    if (__builtin_expect(f != NULL, 1)) {
        g_file_free = (file_t *)f->vn;
        /* Recycled freelist entries keep all non-vnode fields pre-zeroed */
        f->type        = FILE_TYPE_VNODE;
        f->flags       = 0;
        f->refcount    = 1;
        f->offset      = 0;
        f->vn          = NULL;
        f->mount_gen   = 0;
        f->mount_flags = 0;
        f->path[0]     = '\0';
        return f;
    }
    f = (file_t *)kmalloc(sizeof(file_t));
    if (!f) return NULL;
    memset(f, 0, offsetof(file_t, path));
    f->path[0] = '\0';
    f->refcount = 1;
    return f;
}

void file_ref(file_t *f) {
    if (f) f->refcount++;
}

void file_unref(file_t *f) {
    if (!f) return;
    if (--f->refcount == 0) {
        bool need_scrub = (f->type != FILE_TYPE_VNODE || f->is_memfd || f->pm_qos_dma_zero);
        if (f->pm_qos_dma_zero) {
            f->pm_qos_dma_zero = false;
            sched_pm_qos_dma_zero(-1);
        }
        flock_release_ofd(f);
        if (f->type == FILE_TYPE_PIPE) {
            pipe_close(f);
        } else if (f->type == FILE_TYPE_SOCKET) {
            if (f->sock) ksocket_close(f->sock);
        } else if (f->type == FILE_TYPE_EPOLL) {
            if (f->epoll) { epoll_free(f->epoll); f->epoll = NULL; }
        } else if (f->type == FILE_TYPE_MQUEUE) {
            if (f->mqueue) { mqueue_close(f->mqueue); f->mqueue = NULL; }
        } else if (f->type == FILE_TYPE_INOTIFY) {
            if (f->inotify) { inotify_close(f->inotify); f->inotify = NULL; }
        } else if (f->type == FILE_TYPE_PTY_MASTER || f->type == FILE_TYPE_PTY_SLAVE) {
            if (f->pty) pty_close(f);
        } else if (f->type == FILE_TYPE_FSCTX) {
            if (f->fsctx) { fsctx_close(f->fsctx); f->fsctx = NULL; }
        } else if (f->type == FILE_TYPE_MOUNTFD) {
            if (f->mountfd) { mountfd_close(f->mountfd); f->mountfd = NULL; }
        } else if (f->type == FILE_TYPE_PIDFD) {
            /* nothing extra to free */
        } else if (f->vn) {
            if (g_inotify_active > 0 && !(f->flags & O_PATH)) {
                uint32_t acc = f->flags & O_ACCMODE;
                uint32_t cmask = (acc == O_WRONLY || acc == O_RDWR) ? IN_CLOSE_WRITE : IN_CLOSE_NOWRITE;
                inotify_emit_path(f->path, f->vn, cmask);
            }
            if (f->vn->lease_file == f) {
                f->vn->lease_state = 0;
                f->vn->lease_file = NULL;
            }
            vnode_unref(f->vn);
        }
        if (__builtin_expect(need_scrub, 0)) {
            memset(f, 0, offsetof(file_t, path));
        }
        f->vn = (vnode_t *)g_file_free;
        g_file_free = f;
    }
}

ssize_t file_read(file_t *f, void *buf, size_t len) {
    if (!f) return -EBADF;
    if (f->type == FILE_TYPE_PIPE) {
        if (f->pipe_is_write) return -EBADF;
        return pipe_read(f, buf, len);
    }
    if (f->type == FILE_TYPE_SOCKET) {
        return ksocket_read(f->sock, buf, len);
    }
    if (f->type == FILE_TYPE_EVENTFD) {
        return eventfd_read(f, buf, len);
    }
    if (f->type == FILE_TYPE_TIMERFD) {
        return timerfd_read(f, buf, len);
    }
    if (f->type == FILE_TYPE_SIGNALFD) {
        return signalfd_read(f, buf, len);
    }
    if (f->type == FILE_TYPE_MQUEUE) {
        return mqueue_read(f, buf, len);
    }
    if (f->type == FILE_TYPE_INOTIFY) {
        return inotify_read(f, buf, len);
    }
    if (f->type == FILE_TYPE_PTY_MASTER || f->type == FILE_TYPE_PTY_SLAVE) {
        return pty_read(f, buf, len);
    }
    if (f->type == FILE_TYPE_EPOLL || f->type == FILE_TYPE_PIDFD ||
        f->type == FILE_TYPE_FSCTX || f->type == FILE_TYPE_MOUNTFD) {
        return -EINVAL;
    }
    if (!f->vn || !f->vn->ops || !f->vn->ops->read) return -EINVAL;
    if (S_ISDIR(f->vn->mode)) return -EISDIR;
    mm_sync_vnode(f->vn);
    ssize_t n = f->vn->ops->read(f->vn, buf, len, f->offset);
    if (n >= 0 && len > 0) {
        uint64_t mf = 0;
        if (f->path[0]) {
            if (f->mount_gen != g_mount_gen) {
                f->mount_flags = vfs_path_mount_flags(f->path);
                f->mount_gen = g_mount_gen;
            }
            mf = f->mount_flags;
        }
        if (!(mf & (MS_RDONLY | MS_NOATIME)) && !(f->flags & O_NOATIME)) {
            if ((mf & MS_STRICTATIME) || f->vn->atime <= f->vn->mtime || f->vn->atime <= f->vn->ctime) {
                uint64_t ticks = arch_time_ticks();
                f->vn->atime = __builtin_expect(g_rt_sec_valid &&
                                                (int64_t)(g_rt_next_sec_ticks - ticks) > 0, 1)
                               ? g_rt_sec_cached : clock_realtime_sec();
            }
        }
    }
    if (n > 0) {
        f->offset += n;
        if (g_inotify_active > 0) inotify_emit_path(f->path, f->vn, IN_ACCESS);
    }
    return n;
}

ssize_t file_write(file_t *f, const void *buf, size_t len) {
    if (!f) return -EBADF;
    if (f->type == FILE_TYPE_PIPE) {
        if (!f->pipe_is_write) return -EBADF;
        return pipe_write(f, buf, len);
    }
    if (f->type == FILE_TYPE_SOCKET) {
        return ksocket_write(f->sock, buf, len);
    }
    if (f->type == FILE_TYPE_EVENTFD) {
        return eventfd_write(f, buf, len);
    }
    if (f->type == FILE_TYPE_PTY_MASTER || f->type == FILE_TYPE_PTY_SLAVE) {
        return pty_write(f, buf, len);
    }
    if (f->type == FILE_TYPE_TIMERFD || f->type == FILE_TYPE_SIGNALFD ||
        f->type == FILE_TYPE_EPOLL || f->type == FILE_TYPE_PIDFD ||
        f->type == FILE_TYPE_MQUEUE || f->type == FILE_TYPE_INOTIFY ||
        f->type == FILE_TYPE_FSCTX || f->type == FILE_TYPE_MOUNTFD) {
        return -EINVAL;
    }
    if (!f->vn || !f->vn->ops || !f->vn->ops->write) return -EINVAL;
    if (S_ISDIR(f->vn->mode)) return -EISDIR;
    if (f->flags & O_APPEND) {
        f->offset = f->vn->size;
    }
    if (f->is_memfd) {
        if (f->memfd_seals & 8U /* F_SEAL_WRITE */) return -EPERM;
        if ((f->memfd_seals & 4U /* F_SEAL_GROW */) && f->offset + (off_t)len > f->vn->size) {
            return -EPERM;
        }
    }
    off_t woff = f->offset;
    ssize_t n = f->vn->ops->write(f->vn, buf, len, woff);
    if (n > 0) {
        if (__builtin_expect(S_ISCHR(f->vn->mode) &&
                             f->vn->rdev == ((10ULL << 8) | 59ULL) && len >= 4, 0)) {
            int32_t lat_us = 0;
            memcpy(&lat_us, buf, 4);
            bool want_zero = (lat_us >= 0 && lat_us <= 100);
            if (want_zero != f->pm_qos_dma_zero) {
                f->pm_qos_dma_zero = want_zero;
                sched_pm_qos_dma_zero(want_zero ? 1 : -1);
            }
        }
        mm_notify_vnode_write(f->vn, buf, (size_t)n, woff);
        f->offset += n;
        if (g_inotify_active > 0) inotify_emit_path(f->path, f->vn, IN_MODIFY);
    }
    return n;
}

ssize_t file_ext4_read_user(file_t *f, vaddr_t ubuf, size_t len) {
    if (!f || !f->vn) return -EBADF;
    if (S_ISDIR(f->vn->mode)) return -EISDIR;
    if (__builtin_expect(f->vn->shared_map_pages > 0, 0)) mm_sync_vnode(f->vn);
    ssize_t n = ext4_read_user(f->vn, ubuf, len, f->offset);
    if (n >= 0 && len > 0) {
        uint64_t mf = 0;
        if (f->path[0]) {
            if (__builtin_expect(f->mount_gen != g_mount_gen, 0)) {
                f->mount_flags = vfs_path_mount_flags(f->path);
                f->mount_gen = g_mount_gen;
            }
            mf = f->mount_flags;
        }
        if (!(mf & (MS_RDONLY | MS_NOATIME)) && !(f->flags & O_NOATIME)) {
            if ((mf & MS_STRICTATIME) || f->vn->atime <= f->vn->mtime || f->vn->atime <= f->vn->ctime) {
                uint64_t ticks = arch_time_ticks();
                f->vn->atime = __builtin_expect(g_rt_sec_valid &&
                                                (int64_t)(g_rt_next_sec_ticks - ticks) > 0, 1)
                               ? g_rt_sec_cached : clock_realtime_sec();
            }
        }
    }
    if (n > 0) {
        f->offset += n;
        if (__builtin_expect(g_inotify_active > 0, 0)) {
            inotify_emit_path(f->path, f->vn, IN_ACCESS);
        }
    }
    return n;
}

ssize_t file_ext4_write_user(file_t *f, vaddr_t ubuf, size_t len) {
    if (!f || !f->vn) return -EBADF;
    if (S_ISDIR(f->vn->mode)) return -EISDIR;
    if (f->flags & O_APPEND) {
        f->offset = f->vn->size;
    }
    off_t woff = f->offset;
    ssize_t n = ext4_write_user(f->vn, ubuf, len, woff);
    if (n > 0) {
        f->offset += n;
        if (__builtin_expect(g_inotify_active > 0, 0)) {
            inotify_emit_path(f->path, f->vn, IN_MODIFY);
        }
    }
    return n;
}

ssize_t file_ext4_readv2_user(file_t *f, vaddr_t u0, size_t l0, vaddr_t u1, size_t l1) {
    if (__builtin_expect(!f || !f->vn || f->vn->shared_map_pages > 0, 0)) return -1;
    if (__builtin_expect(S_ISDIR(f->vn->mode), 0)) return -1;
    ssize_t n = ext4_readv2_user(f->vn, u0, l0, u1, l1, f->offset);
    if (__builtin_expect(n < 0, 0)) return -1;
    uint64_t mf = 0;
    if (f->path[0]) {
        if (__builtin_expect(f->mount_gen != g_mount_gen, 0)) {
            f->mount_flags = vfs_path_mount_flags(f->path);
            f->mount_gen = g_mount_gen;
        }
        mf = f->mount_flags;
    }
    if (!(mf & (MS_RDONLY | MS_NOATIME)) && !(f->flags & O_NOATIME)) {
        if ((mf & MS_STRICTATIME) || f->vn->atime <= f->vn->mtime || f->vn->atime <= f->vn->ctime) {
            uint64_t ticks = arch_time_ticks();
            f->vn->atime = __builtin_expect(g_rt_sec_valid &&
                                            (int64_t)(g_rt_next_sec_ticks - ticks) > 0, 1)
                           ? g_rt_sec_cached : clock_realtime_sec();
        }
    }
    f->offset += n;
    if (__builtin_expect(g_inotify_active > 0, 0)) {
        inotify_emit_path(f->path, f->vn, IN_ACCESS);
    }
    return n;
}

ssize_t file_ext4_writev2_user(file_t *f, vaddr_t u0, size_t l0, vaddr_t u1, size_t l1) {
    if (__builtin_expect(!f || !f->vn || (f->flags & O_APPEND) != 0, 0)) return -1;
    if (__builtin_expect(S_ISDIR(f->vn->mode), 0)) return -1;
    ssize_t n = ext4_writev2_user(f->vn, u0, l0, u1, l1, f->offset);
    if (__builtin_expect(n < 0, 0)) return -1;
    f->offset += n;
    if (__builtin_expect(g_inotify_active > 0, 0)) {
        inotify_emit_path(f->path, f->vn, IN_MODIFY);
    }
    return n;
}

ssize_t file_tmpfs_read_user(file_t *f, vaddr_t ubuf, size_t len) {
    if (!f || !f->vn) return -EBADF;
    if (S_ISDIR(f->vn->mode)) return -EISDIR;
    if (__builtin_expect(f->vn->shared_map_pages > 0, 0)) mm_sync_vnode(f->vn);
    ssize_t n = tmpfs_read_user(f->vn, ubuf, len, f->offset);
    if (n >= 0 && len > 0) {
        uint64_t mf = 0;
        if (f->path[0]) {
            if (__builtin_expect(f->mount_gen != g_mount_gen, 0)) {
                f->mount_flags = vfs_path_mount_flags(f->path);
                f->mount_gen = g_mount_gen;
            }
            mf = f->mount_flags;
        }
        if (!(mf & (MS_RDONLY | MS_NOATIME)) && !(f->flags & O_NOATIME)) {
            if ((mf & MS_STRICTATIME) || f->vn->atime <= f->vn->mtime || f->vn->atime <= f->vn->ctime) {
                uint64_t ticks = arch_time_ticks();
                f->vn->atime = __builtin_expect(g_rt_sec_valid &&
                                                (int64_t)(g_rt_next_sec_ticks - ticks) > 0, 1)
                               ? g_rt_sec_cached : clock_realtime_sec();
            }
        }
    }
    if (n > 0) {
        f->offset += n;
        if (__builtin_expect(g_inotify_active > 0, 0)) {
            inotify_emit_path(f->path, f->vn, IN_ACCESS);
        }
    }
    return n;
}

ssize_t file_tmpfs_write_user(file_t *f, vaddr_t ubuf, size_t len) {
    if (!f || !f->vn) return -EBADF;
    if (S_ISDIR(f->vn->mode)) return -EISDIR;
    if (f->flags & O_APPEND) {
        f->offset = f->vn->size;
    }
    off_t woff = f->offset;
    ssize_t n = tmpfs_write_user(f->vn, ubuf, len, woff);
    if (n > 0) {
        f->offset += n;
        if (__builtin_expect(g_inotify_active > 0, 0)) {
            inotify_emit_path(f->path, f->vn, IN_MODIFY);
        }
    }
    return n;
}

#define FD_TABLE_CACHE_MAX 16
static fd_table_t *g_fdt_cache[FD_TABLE_CACHE_MAX];
static int g_fdt_cache_cnt = 0;

fd_table_t *fd_table_create(void) {
    fd_table_t *t;
    if (__builtin_expect(g_fdt_cache_cnt > 0, 1)) {
        t = g_fdt_cache[--g_fdt_cache_cnt];
        t->max_fd = 0;
        t->first_free_fd = 0;
    } else {
        t = (fd_table_t *)kzalloc(sizeof(fd_table_t));
    }
    if (t) t->refcount = 1;
    return t;
}

fd_table_t *fd_table_clone(fd_table_t *src) {
    fd_table_t *dst = fd_table_create();
    if (!dst) return NULL;
    int lim = src->max_fd;
    if (lim > MAX_FD) lim = MAX_FD;
    int new_max = 0;
    for (int i = 0; i < lim; i++) {
        if (src->entries[i].file) {
            dst->entries[i] = src->entries[i];
            file_ref(dst->entries[i].file);
            new_max = i + 1;
        }
    }
    dst->max_fd = new_max;
    dst->first_free_fd = src->first_free_fd;
    int nwords = (new_max + 63) >> 6;
    for (int w = 0; w < nwords; w++) dst->vnode_mask[w] = src->vnode_mask[w];
    return dst;
}

void fd_table_ref(fd_table_t *t) {
    if (t) t->refcount++;
}

void fd_table_unref(fd_table_t *t) {
    if (!t) return;
    if (--t->refcount == 0) {
        int lim = t->max_fd;
        if (lim > MAX_FD) lim = MAX_FD;
        for (int i = 0; i < lim; i++) {
            if (t->entries[i].file) {
                file_unref(t->entries[i].file);
                t->entries[i].file = NULL;
                t->entries[i].fd_flags = 0;
            }
        }
        int nwords = (lim + 63) >> 6;
        for (int w = 0; w < nwords; w++) t->vnode_mask[w] = 0;
        t->max_fd = 0;
        t->first_free_fd = 0;
        if (g_fdt_cache_cnt < FD_TABLE_CACHE_MAX) {
            g_fdt_cache[g_fdt_cache_cnt++] = t;
        } else {
            kfree(t);
        }
    }
}

int fd_alloc(fd_table_t *t, file_t *f, uint32_t fd_flags, int min_fd) {
    if (!t || !f || min_fd < 0) return -EINVAL;
    int limit = MAX_FD;
    proc_t *cur = proc_current();
    if (cur && cur->rlimits[7].rlim_cur < (uint64_t)limit) {
        limit = (int)cur->rlimits[7].rlim_cur;
    }
    int start = (min_fd > t->first_free_fd) ? min_fd : t->first_free_fd;
    for (int i = start; i < limit; i++) {
        if (!t->entries[i].file) {
            t->entries[i].file = f;
            t->entries[i].fd_flags = fd_flags;
            fdt_vnode_mask_set(t, i, f);
            if (i >= t->max_fd) t->max_fd = i + 1;
            if (i == t->first_free_fd) t->first_free_fd = i + 1;
            return i;
        }
    }
    return -EMFILE;
}

file_t *fd_get(fd_table_t *t, int fd) {
    if (!t || fd < 0 || fd >= MAX_FD) return NULL;
    return t->entries[fd].file;
}

int fd_close(fd_table_t *t, int fd) {
    if (!t || fd < 0 || fd >= MAX_FD || !t->entries[fd].file) return -EBADF;
    file_t *f = t->entries[fd].file;
    t->entries[fd].file = NULL;
    t->entries[fd].fd_flags = 0;
    t->vnode_mask[fd >> 6] &= ~(1ULL << (fd & 63));
    if (fd < t->first_free_fd) t->first_free_fd = fd;
    if (fd + 1 == t->max_fd) {
        int m = fd;
        while (m > 0 && !t->entries[m - 1].file) m--;
        t->max_fd = m;
    }
    proc_t *cur = proc_current();
    if (cur && f->type == FILE_TYPE_VNODE && f->vn) {
        flock_release_posix(cur->tgid, f->vn->dev, f->vn->ino);
    }
    file_unref(f);
    return 0;
}

int fd_close_vnode_fast(fd_table_t *t, int fd) {
    file_t *f = t->entries[fd].file;
    t->entries[fd].file = NULL;
    t->entries[fd].fd_flags = 0;
    t->vnode_mask[fd >> 6] &= ~(1ULL << (fd & 63));
    if (fd < t->first_free_fd) t->first_free_fd = fd;
    if (fd + 1 == t->max_fd) {
        int m = fd;
        while (m > 0 && !t->entries[m - 1].file) m--;
        t->max_fd = m;
    }
    if (__builtin_expect(--f->refcount == 0, 1)) {
        vnode_t *vn = f->vn;
        if (__builtin_expect(vn != NULL, 1)) {
            if (__builtin_expect(vn->lease_file == f, 0)) {
                vn->lease_state = 0;
                vn->lease_file = NULL;
            }
            if (__builtin_expect(vn->refcount > 1, 1)) {
                vn->refcount--;
            } else {
                vnode_unref(vn);
            }
        }
        f->vn = (vnode_t *)g_file_free;
        g_file_free = f;
    }
    return 0;
}

void fd_close_cloexec(fd_table_t *t) {
    if (!t) return;
    int lim = t->max_fd;
    if (lim > MAX_FD) lim = MAX_FD;
    for (int i = 0; i < lim; i++) {
        if (t->entries[i].file && (t->entries[i].fd_flags & FD_CLOEXEC)) {
            fd_close(t, i);
        }
    }
}
