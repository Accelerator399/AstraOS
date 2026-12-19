#include "fs.h"
#include "mm.h"
#include "proc.h"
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
    char     target[MAX_PATH];
    char     fstype[32];
    vnode_t *root;
} vfs_mount_t;

static vfs_mount_t mounts[MAX_MOUNTS];

void vfs_init(void) {
    memset(mounts, 0, sizeof(mounts));
}

void vnode_ref(vnode_t *vn) {
    if (vn) vn->refcount++;
}

void vnode_unref(vnode_t *vn) {
    if (!vn) return;
    if (vn->refcount > 0 && --vn->refcount == 0) {
        if (vn->ops && vn->ops->release) {
            vn->ops->release(vn);
        }
    }
}

int vfs_normalize_path(const char *cwd, const char *path, char *out, size_t out_sz) {
    if (!path || !out || out_sz < 2) return -EINVAL;
    if (path[0] == '\0') return -ENOENT;

    char combined[MAX_PATH * 2];
    if (path[0] == '/') {
        strncpy(combined, path, sizeof(combined) - 1);
        combined[sizeof(combined) - 1] = '\0';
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

    const char *segs[64];
    size_t slens[64];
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
            if (nsegs < 64) {
                segs[nsegs] = start;
                slens[nsegs] = len;
                nsegs++;
            }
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

int vfs_mount(const char *target, const char *fstype, vnode_t *root_vn) {
    if (!target || !root_vn) return -EINVAL;
    char norm[MAX_PATH];
    if (vfs_normalize_path("/", target, norm, sizeof(norm)) < 0) return -EINVAL;

    /* Replace if already mounted at same path */
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (mounts[i].used && strcmp(mounts[i].target, norm) == 0) {
            vnode_ref(root_vn);
            vnode_unref(mounts[i].root);
            mounts[i].root = root_vn;
            strncpy(mounts[i].fstype, fstype ? fstype : "unknown", sizeof(mounts[i].fstype) - 1);
            return 0;
        }
    }
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (!mounts[i].used) {
            mounts[i].used = true;
            strncpy(mounts[i].target, norm, sizeof(mounts[i].target) - 1);
            strncpy(mounts[i].fstype, fstype ? fstype : "unknown", sizeof(mounts[i].fstype) - 1);
            mounts[i].root = root_vn;
            vnode_ref(root_vn);
            return 0;
        }
    }
    return -ENOMEM;
}

int vfs_umount(const char *target) {
    char norm[MAX_PATH];
    if (vfs_normalize_path("/", target, norm, sizeof(norm)) < 0) return -EINVAL;
    if (strcmp(norm, "/") == 0) return -EBUSY;
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (mounts[i].used && strcmp(mounts[i].target, norm) == 0) {
            vnode_unref(mounts[i].root);
            mounts[i].root = NULL;
            mounts[i].used = false;
            return 0;
        }
    }
    return -EINVAL;
}

static vfs_mount_t *find_best_mount(const char *norm_path, const char **rel_out) {
    vfs_mount_t *best = NULL;
    size_t best_len = 0;

    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (!mounts[i].used) continue;
        size_t mlen = strlen(mounts[i].target);
        if (mlen == 1 && mounts[i].target[0] == '/') {
            if (!best || best_len < 1) {
                best = &mounts[i];
                best_len = 1;
            }
        } else if (strncmp(norm_path, mounts[i].target, mlen) == 0 &&
                   (norm_path[mlen] == '\0' || norm_path[mlen] == '/')) {
            if (mlen > best_len) {
                best = &mounts[i];
                best_len = mlen;
            }
        }
    }
    if (!best) return NULL;
    const char *rel = norm_path + best_len;
    while (*rel == '/') rel++;
    *rel_out = rel;
    return best;
}

int vfs_lookup_path(const char *cwd, const char *path, bool follow_last,
                    vnode_t **out_vn, char *resolved_path) {
    if (!path || path[0] == '\0') return -ENOENT;

    char work_cwd[MAX_PATH];
    char work_path[MAX_PATH * 2];
    strncpy(work_cwd, (cwd && cwd[0]) ? cwd : "/", sizeof(work_cwd) - 1);
    work_cwd[sizeof(work_cwd) - 1] = '\0';
    if (strlen(path) >= sizeof(work_path)) return -ENAMETOOLONG;
    strcpy(work_path, path);

    char norm[MAX_PATH];
    char cur_path[MAX_PATH];
    char name[MAX_NAME + 1];
    char linkbuf[MAX_PATH];

    int symlinks = 0;
    for (;;) {
        size_t wlen = strlen(work_path);
        bool trailing_slash = (wlen > 0 && work_path[wlen - 1] == '/');
        bool eff_follow = follow_last || trailing_slash;

        int rc = vfs_normalize_path(work_cwd, work_path, norm, sizeof(norm));
        if (rc < 0) return rc;

        const char *rel = NULL;
        vfs_mount_t *mnt = find_best_mount(norm, &rel);
        if (!mnt || !mnt->root) return -ENOENT;

        vnode_t *cur = mnt->root;
        vnode_ref(cur);
        strcpy(cur_path, mnt->target);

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
            if (S_ISLNK(cur->mode) && (!is_last || eff_follow)) {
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
        if (resolved_path) strcpy(resolved_path, cur_path);
        *out_vn = cur;
        return 0;
    }
}

int vfs_lookup_parent(const char *cwd, const char *path,
                      vnode_t **out_dir, char *leaf_name, char *resolved_dir) {
    char norm[MAX_PATH];
    int rc = vfs_normalize_path(cwd, path, norm, sizeof(norm));
    if (rc < 0) return rc;
    if (strcmp(norm, "/") == 0) return -EISDIR;

    char *slash = strrchr(norm, '/');
    if (!slash) return -EINVAL;
    const char *leaf = slash + 1;
    if (!*leaf) return -EINVAL;
    if (strlen(leaf) > MAX_NAME) return -ENAMETOOLONG;
    strcpy(leaf_name, leaf);

    if (slash == norm) {
        return vfs_lookup_path("/", "/", true, out_dir, resolved_dir);
    }
    *slash = '\0';
    return vfs_lookup_path("/", norm, true, out_dir, resolved_dir);
}

/* ==================== Pipes ==================== */

#define PIPE_BUF_CAP 65536

struct pipe_buf {
    uint8_t *data;
    size_t   cap;
    size_t   head;
    size_t   tail;
    size_t   count;
    uint32_t readers;
    uint32_t writers;
};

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
        if (rf) kfree(rf);
        if (wf) kfree(wf);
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
    return !p || p->count > 0 || p->writers == 0;
}

bool pipe_can_write(pipe_buf_t *p) {
    return !p || p->count < p->cap || p->readers == 0;
}

size_t pipe_count(pipe_buf_t *p) {
    return p ? p->count : 0;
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
    if (p->count > cap) return -EBUSY;
    if (cap == p->cap) return (int)cap;
    uint8_t *ndata = (uint8_t *)kmalloc(cap);
    if (!ndata) return -ENOMEM;
    if (p->count > 0) {
        size_t first = MIN(p->count, p->cap - p->head);
        memcpy(ndata, p->data + p->head, first);
        if (p->count > first) {
            memcpy(ndata + first, p->data, p->count - first);
        }
    }
    kfree(p->data);
    p->data = ndata;
    p->cap  = cap;
    p->head = 0;
    p->tail = p->count % cap;
    sched_wake(p);
    return (int)cap;
}

uint32_t pipe_poll_mask(file_t *f) {
    if (!f || !f->pipe) return 0x0010U; /* POLLHUP */
    pipe_buf_t *p = f->pipe;
    uint32_t m = 0;
    if (!f->pipe_is_write) {
        if (p->count > 0) m |= 0x0001U; /* POLLIN */
        if (p->writers == 0) m |= 0x0010U; /* POLLHUP */
    } else {
        if (p->readers == 0) m |= 0x0008U | 0x0004U; /* POLLERR | POLLOUT */
        else if (p->count < p->cap) m |= 0x0004U; /* POLLOUT */
    }
    return m;
}

static ssize_t pipe_read(file_t *f, void *buf, size_t len) {
    pipe_buf_t *p = f->pipe;
    if (!p) return -EBADF;
    if (len == 0) return 0;

    while (p->count == 0) {
        if (p->writers == 0) return 0; /* EOF */
        if (f->flags & O_NONBLOCK) return -EAGAIN;
        if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
        sched_sleep(p, 0);
    }

    size_t n = MIN(len, p->count);
    uint8_t *dst = (uint8_t *)buf;
    size_t first = MIN(n, p->cap - p->head);
    memcpy(dst, p->data + p->head, first);
    if (n > first) {
        memcpy(dst + first, p->data, n - first);
    }
    p->head = (p->head + n) % p->cap;
    p->count -= n;
    sched_wake(p);
    return (ssize_t)n;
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
        if (p->count >= p->cap) {
            if (f->flags & O_NONBLOCK) {
                return written > 0 ? (ssize_t)written : -EAGAIN;
            }
            if (written > 0) return (ssize_t)written;
            if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
            sched_sleep(p, 0);
            continue;
        }
        size_t space = p->cap - p->count;
        size_t chunk = MIN(len - written, space);
        size_t first = MIN(chunk, p->cap - p->tail);
        memcpy(p->data + p->tail, src + written, first);
        if (chunk > first) {
            memcpy(p->data, src + written + first, chunk - first);
        }
        p->tail = (p->tail + chunk) % p->cap;
        p->count += chunk;
        written += chunk;
        sched_wake(p);
    }
    return (ssize_t)written;
}

static void pipe_close(file_t *f) {
    pipe_buf_t *p = f->pipe;
    if (!p) return;
    if (f->pipe_is_write) {
        if (p->writers > 0) p->writers--;
    } else {
        if (p->readers > 0) p->readers--;
    }
    sched_wake(p);
    if (p->readers == 0 && p->writers == 0) {
        kfree(p->data);
        kfree(p);
    }
    f->pipe = NULL;
}

/* ==================== File & FD Table Management ==================== */

file_t *file_alloc(void) {
    file_t *f = (file_t *)kzalloc(sizeof(file_t));
    if (f) f->refcount = 1;
    return f;
}

void file_ref(file_t *f) {
    if (f) f->refcount++;
}

void file_unref(file_t *f) {
    if (!f) return;
    if (--f->refcount == 0) {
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
        kfree(f);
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
    if (f->type == FILE_TYPE_EPOLL || f->type == FILE_TYPE_PIDFD) {
        return -EINVAL;
    }
    if (!f->vn || !f->vn->ops || !f->vn->ops->read) return -EINVAL;
    if (S_ISDIR(f->vn->mode)) return -EISDIR;
    mm_sync_vnode(f->vn);
    ssize_t n = f->vn->ops->read(f->vn, buf, len, f->offset);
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
    if (f->type == FILE_TYPE_TIMERFD || f->type == FILE_TYPE_SIGNALFD ||
        f->type == FILE_TYPE_EPOLL || f->type == FILE_TYPE_PIDFD ||
        f->type == FILE_TYPE_MQUEUE || f->type == FILE_TYPE_INOTIFY) {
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
        mm_notify_vnode_write(f->vn, buf, (size_t)n, woff);
        f->offset += n;
        if (g_inotify_active > 0) inotify_emit_path(f->path, f->vn, IN_MODIFY);
    }
    return n;
}

fd_table_t *fd_table_create(void) {
    fd_table_t *t = (fd_table_t *)kzalloc(sizeof(fd_table_t));
    if (t) t->refcount = 1;
    return t;
}

fd_table_t *fd_table_clone(fd_table_t *src) {
    fd_table_t *dst = fd_table_create();
    if (!dst) return NULL;
    for (int i = 0; i < MAX_FD; i++) {
        if (src->entries[i].file) {
            dst->entries[i] = src->entries[i];
            file_ref(dst->entries[i].file);
        }
    }
    return dst;
}

void fd_table_ref(fd_table_t *t) {
    if (t) t->refcount++;
}

void fd_table_unref(fd_table_t *t) {
    if (!t) return;
    if (--t->refcount == 0) {
        for (int i = 0; i < MAX_FD; i++) {
            if (t->entries[i].file) {
                file_unref(t->entries[i].file);
                t->entries[i].file = NULL;
            }
        }
        kfree(t);
    }
}

int fd_alloc(fd_table_t *t, file_t *f, uint32_t fd_flags, int min_fd) {
    if (!t || !f || min_fd < 0) return -EINVAL;
    int limit = MAX_FD;
    proc_t *cur = proc_current();
    if (cur && cur->rlimits[7].rlim_cur < (uint64_t)limit) {
        limit = (int)cur->rlimits[7].rlim_cur;
    }
    for (int i = min_fd; i < limit; i++) {
        if (!t->entries[i].file) {
            t->entries[i].file = f;
            t->entries[i].fd_flags = fd_flags;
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
    proc_t *cur = proc_current();
    if (cur && f->type == FILE_TYPE_VNODE && f->vn) {
        flock_release_posix(cur->tgid, f->vn->dev, f->vn->ino);
    }
    file_unref(f);
    return 0;
}

void fd_close_cloexec(fd_table_t *t) {
    if (!t) return;
    for (int i = 0; i < MAX_FD; i++) {
        if (t->entries[i].file && (t->entries[i].fd_flags & FD_CLOEXEC)) {
            fd_close(t, i);
        }
    }
}
