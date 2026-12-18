#include "syscall.h"
#include "fs.h"
#include "ext4.h"
#include "bcache.h"
#include "mm.h"
#include "proc.h"
#include "arch.h"
#include "console.h"
#include "string.h"
#include "errno.h"

/*
 * POSIX / Linux File System, I/O, Mount, Poll, and Fcntl Syscalls
 */

struct iovec {
    vaddr_t iov_base;
    size_t  iov_len;
};

struct pollfd {
    int32_t fd;
    int16_t events;
    int16_t revents;
};

#define POLLIN   0x0001
#define POLLOUT  0x0004
#define POLLERR  0x0008
#define POLLHUP  0x0010
#define POLLNVAL 0x0020

/* Resolve a path relative to dirfd (AT_FDCWD or an open directory fd) */
static int resolve_dirfd_base(int dirfd, const char *path, char *base_out, size_t cap) {
    proc_t *p = proc_current();
    if (!p) return -ESRCH;
    if (path[0] == '/') {
        strcpy(base_out, "/");
        return 0;
    }
    if (dirfd == AT_FDCWD) {
        strncpy(base_out, p->cwd, cap - 1);
        base_out[cap - 1] = '\0';
        return 0;
    }
    file_t *df = fd_get(p->fdt, dirfd);
    if (!df || df->type != FILE_TYPE_VNODE) return -EBADF;
    strncpy(base_out, df->path, cap - 1);
    base_out[cap - 1] = '\0';
    return 0;
}

/* Transparent lookup with dynamic library & busybox path fallback for official EXT4 images */
static int smart_vfs_lookup(const char *base, const char *path, bool follow_last,
                            vnode_t **out_vn, char *resolved_path) {
    int rc = vfs_lookup_path(base, path, follow_last, out_vn, resolved_path);
    if (rc == 0) return 0;

    proc_t *p = proc_current();
    const char *cwd = p ? p->cwd : "/";
    const char *exe = p ? p->exe_path : "";
    bool is_glibc = (strncmp(cwd, "/glibc", 6) == 0 || strncmp(exe, "/glibc", 6) == 0);

    /* /lib, /lib64, /usr/lib, /usr/lib64 dynamic library lookup fallback */
    if (strncmp(path, "/lib/", 5) == 0 || strncmp(path, "/lib64/", 7) == 0 ||
        strncmp(path, "/usr/lib/", 9) == 0 || strncmp(path, "/usr/lib64/", 11) == 0) {
        const char *fname = strrchr(path, '/');
        if (fname) {
            fname++;
            char alt[MAX_PATH];
            const char *first  = is_glibc ? "/glibc/lib" : "/musl/lib";
            const char *second = is_glibc ? "/musl/lib"  : "/glibc/lib";

            ksnprintf(alt, sizeof(alt), "%s/%s", first, fname);
            if (vfs_lookup_path("/", alt, follow_last, out_vn, resolved_path) == 0) return 0;
            ksnprintf(alt, sizeof(alt), "%s/%s", second, fname);
            if (vfs_lookup_path("/", alt, follow_last, out_vn, resolved_path) == 0) return 0;

            /* ld-musl-*.so.1 -> /musl/lib/libc.so */
            if (strstr(fname, "ld-musl")) {
                if (vfs_lookup_path("/", "/musl/lib/libc.so", follow_last, out_vn, resolved_path) == 0) return 0;
            }
            /* Also check current directory (e.g. dlopen_dso.so in /musl or /glibc) */
            ksnprintf(alt, sizeof(alt), "%s/%s", is_glibc ? "/glibc" : "/musl", fname);
            if (vfs_lookup_path("/", alt, follow_last, out_vn, resolved_path) == 0) return 0;

            /* Built-in runtime fallback for libgcc_s.so.1 (glibc pthread_cancel / unwind) */
            if (strcmp(fname, "libgcc_s.so.1") == 0) {
                if (runtimefs_lookup_libgcc(out_vn) == 0) {
                    if (resolved_path) strcpy(resolved_path, "/lib/libgcc_s.so.1");
                    return 0;
                }
            }
        }
    }

    /* /bin/busybox, /busybox, /bin/sh, /bin/ash, /bin/ls fallback for busybox `which ls` */
    if (strcmp(path, "/bin/sh") == 0 || strcmp(path, "/bin/ash") == 0 ||
        strcmp(path, "/bin/busybox") == 0 || strcmp(path, "/busybox") == 0 ||
        strcmp(path, "/bin/bash") == 0 || strcmp(path, "/bin/ls") == 0 ||
        strcmp(path, "/musl/ls") == 0 || strcmp(path, "/glibc/ls") == 0) {
        const char *bb = is_glibc ? "/glibc/busybox" : "/musl/busybox";
        if (vfs_lookup_path("/", bb, follow_last, out_vn, resolved_path) == 0) return 0;
    }

    return rc;
}

static void fill_statx_from_kstat(const struct kstat *st, struct linux_statx *sx) {
    memset(sx, 0, sizeof(*sx));
    sx->stx_mask      = 0x7FFU; /* STATX_BASIC_STATS */
    sx->stx_blksize   = (uint32_t)st->st_blksize;
    sx->stx_nlink     = st->st_nlink;
    sx->stx_uid       = st->st_uid;
    sx->stx_gid       = st->st_gid;
    sx->stx_mode      = (uint16_t)st->st_mode;
    sx->stx_ino       = st->st_ino;
    sx->stx_size      = (uint64_t)st->st_size;
    sx->stx_blocks    = (uint64_t)st->st_blocks;
    sx->stx_atime.tv_sec = st->st_atime_sec;
    sx->stx_mtime.tv_sec = st->st_mtime_sec;
    sx->stx_ctime.tv_sec = st->st_ctime_sec;
    sx->stx_btime.tv_sec = st->st_ctime_sec;
    sx->stx_dev_major = (uint32_t)(st->st_dev >> 8);
    sx->stx_dev_minor = (uint32_t)(st->st_dev & 0xFF);
    sx->stx_rdev_major = (uint32_t)(st->st_rdev >> 8);
    sx->stx_rdev_minor = (uint32_t)(st->st_rdev & 0xFF);
}

static bool file_ready_read(file_t *f) {
    if (!f) return false;
    if (f->type == FILE_TYPE_PIPE) return pipe_can_read(f->pipe);
    if (f->type == FILE_TYPE_SOCKET) return ksocket_can_read(f->sock);
    return true;
}

static bool file_ready_write(file_t *f) {
    if (!f) return false;
    if (f->type == FILE_TYPE_PIPE) return pipe_can_write(f->pipe);
    if (f->type == FILE_TYPE_SOCKET) return ksocket_can_write(f->sock);
    return true;
}

int64_t sys_fs_dispatch(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                        uint64_t a3, uint64_t a4, uint64_t a5, bool *handled) {
    proc_t *p = proc_current();
    *handled = true;

    switch (nr) {
    case SYS_getcwd: {
        vaddr_t ubuf = a0;
        size_t sz = (size_t)a1;
        size_t len = strlen(p->cwd) + 1;
        if (sz < len) return -ERANGE;
        if (copy_to_user(ubuf, p->cwd, len) < 0) return -EFAULT;
        return (int64_t)ubuf;
    }

    case SYS_chdir: {
        char path[MAX_PATH];
        if (copy_str_from_user(path, a0, sizeof(path)) < 0) return -EFAULT;
        vnode_t *vn = NULL;
        char resolved[MAX_PATH];
        int rc = vfs_lookup_path(p->cwd, path, true, &vn, resolved);
        if (rc < 0) return rc;
        if (!S_ISDIR(vn->mode)) { vnode_unref(vn); return -ENOTDIR; }
        vnode_unref(vn);
        strcpy(p->cwd, resolved);
        return 0;
    }

    case SYS_fchdir: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f || f->type != FILE_TYPE_VNODE || !f->vn) return -EBADF;
        if (!S_ISDIR(f->vn->mode)) return -ENOTDIR;
        strcpy(p->cwd, f->path);
        return 0;
    }

    case SYS_openat: {
        int dirfd = (int)(int32_t)a0;
        char path[MAX_PATH];
        uint32_t flags = (uint32_t)a2;
        mode_t mode = (mode_t)a3;
        if (copy_str_from_user(path, a1, sizeof(path)) < 0) return -EFAULT;

        char base[MAX_PATH];
        int rc = resolve_dirfd_base(dirfd, path, base, sizeof(base));
        if (rc < 0) return rc;

        vnode_t *vn = NULL;
        char resolved[MAX_PATH];
        if ((flags & O_TMPFILE) == O_TMPFILE) {
            vnode_t *dir = NULL;
            rc = smart_vfs_lookup(base, path, true, &dir, resolved);
            if (rc < 0) return rc;
            if (!S_ISDIR(dir->mode)) { vnode_unref(dir); return -ENOTDIR; }
            vnode_unref(dir);
            vn = tmpfs_create_unlinked((mode & ~p->umask) & 0777);
            if (!vn) return -ENOMEM;
            strcpy(resolved, "/tmp/(unlinked)");
        } else {
            bool follow = !(flags & O_NOFOLLOW);
            rc = smart_vfs_lookup(base, path, follow, &vn, resolved);

            if (rc == 0) {
                if ((flags & O_CREAT) && (flags & O_EXCL)) {
                    vnode_unref(vn);
                    return -EEXIST;
                }
                if ((flags & O_DIRECTORY) && !S_ISDIR(vn->mode)) {
                    vnode_unref(vn);
                    return -ENOTDIR;
                }
                if ((flags & O_TRUNC) && S_ISREG(vn->mode) && vn->ops && vn->ops->truncate) {
                    vn->ops->truncate(vn, 0);
                }
            } else if (rc == -ENOENT && (flags & O_CREAT)) {
                vnode_t *parent = NULL;
                char leaf[MAX_NAME + 1];
                char pdir[MAX_PATH];
                rc = vfs_lookup_parent(base, path, &parent, leaf, pdir);
                if (rc < 0) return rc;
                if (!parent->ops || !parent->ops->create) {
                    vnode_unref(parent);
                    return -EROFS;
                }
                rc = parent->ops->create(parent, leaf, (mode & ~p->umask) & 0777, &vn);
                vnode_unref(parent);
                if (rc < 0) return rc;
                if (strcmp(pdir, "/") == 0) ksnprintf(resolved, sizeof(resolved), "/%s", leaf);
                else ksnprintf(resolved, sizeof(resolved), "%s/%s", pdir, leaf);
            } else {
                return rc;
            }
        }

        file_t *f = file_alloc();
        if (!f) { vnode_unref(vn); return -ENOMEM; }
        f->type = FILE_TYPE_VNODE;
        f->flags = flags;
        f->vn = vn;
        f->offset = (flags & O_APPEND) ? vn->size : 0;
        strncpy(f->path, resolved, sizeof(f->path) - 1);

        int fd = fd_alloc(p->fdt, f, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0, 0);
        if (fd < 0) { file_unref(f); return fd; }
        return fd;
    }

    case SYS_close:
        return fd_close(p->fdt, (int)a0);

    case SYS_dup: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f) return -EBADF;
        file_ref(f);
        int nfd = fd_alloc(p->fdt, f, 0, 0);
        if (nfd < 0) { file_unref(f); return nfd; }
        return nfd;
    }

    case SYS_dup3: {
        int oldfd = (int)a0, newfd = (int)a1;
        uint32_t flags = (uint32_t)a2;
        if (newfd < 0 || newfd >= MAX_FD) return -EBADF;
        file_t *f = fd_get(p->fdt, oldfd);
        if (!f) return -EBADF;
        if (oldfd == newfd) return newfd;
        if (p->fdt->entries[newfd].file) fd_close(p->fdt, newfd);
        file_ref(f);
        p->fdt->entries[newfd].file = f;
        p->fdt->entries[newfd].fd_flags = (flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
        return newfd;
    }

    case SYS_pipe2: {
        uint32_t flags = (uint32_t)a1;
        file_t *rf = NULL, *wf = NULL;
        int rc = pipe_create(&rf, &wf, flags);
        if (rc < 0) return rc;
        uint32_t fd_fl = (flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
        int fds[2];
        fds[0] = fd_alloc(p->fdt, rf, fd_fl, 0);
        if (fds[0] < 0) { file_unref(rf); file_unref(wf); return fds[0]; }
        fds[1] = fd_alloc(p->fdt, wf, fd_fl, 0);
        if (fds[1] < 0) { fd_close(p->fdt, fds[0]); file_unref(wf); return fds[1]; }
        if (copy_to_user(a0, fds, sizeof(fds)) < 0) {
            fd_close(p->fdt, fds[0]);
            fd_close(p->fdt, fds[1]);
            return -EFAULT;
        }
        return 0;
    }

    case SYS_read: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f) return -EBADF;
        size_t len = (size_t)a2;
        if (len == 0) return 0;
        uint8_t stack_buf[256];
        size_t cap = MIN(len, 65536ULL);
        uint8_t *kbuf = (len <= sizeof(stack_buf)) ? stack_buf : (uint8_t *)kmalloc(cap);
        if (!kbuf) return -ENOMEM;

        ssize_t total = 0;
        while ((size_t)total < len) {
            size_t chunk = MIN(len - (size_t)total, cap);
            ssize_t r = file_read(f, kbuf, chunk);
            if (r < 0) {
                if (kbuf != stack_buf) kfree(kbuf);
                return total > 0 ? total : r;
            }
            if (r == 0) break;
            if (copy_to_user(a1 + (vaddr_t)total, kbuf, (size_t)r) < 0) {
                if (kbuf != stack_buf) kfree(kbuf);
                return -EFAULT;
            }
            total += r;
            if ((size_t)r < chunk || f->type != FILE_TYPE_VNODE) break;
        }
        if (kbuf != stack_buf) kfree(kbuf);
        return total;
    }

    case SYS_write: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f) return -EBADF;
        size_t len = (size_t)a2;
        if (len == 0) return 0;
        uint8_t stack_buf[256];
        size_t cap = MIN(len, 65536ULL);
        uint8_t *kbuf = (len <= sizeof(stack_buf)) ? stack_buf : (uint8_t *)kmalloc(cap);
        if (!kbuf) return -ENOMEM;

        ssize_t total = 0;
        while ((size_t)total < len) {
            size_t chunk = MIN(len - (size_t)total, cap);
            if (copy_from_user(kbuf, a1 + (vaddr_t)total, chunk) < 0) {
                if (kbuf != stack_buf) kfree(kbuf);
                return total > 0 ? total : -EFAULT;
            }
            ssize_t w = file_write(f, kbuf, chunk);
            if (w < 0) {
                if (kbuf != stack_buf) kfree(kbuf);
                return total > 0 ? total : w;
            }
            total += w;
            if ((size_t)w < chunk) break;
        }
        if (kbuf != stack_buf) kfree(kbuf);
        return total;
    }

    case SYS_readv:
    case SYS_writev: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f) return -EBADF;
        int iovcnt = (int)a2;
        if (iovcnt < 0 || iovcnt > 1024) return -EINVAL;
        ssize_t total = 0;
        for (int i = 0; i < iovcnt; i++) {
            struct iovec iov;
            if (copy_from_user(&iov, a1 + (vaddr_t)i * sizeof(iov), sizeof(iov)) < 0) return -EFAULT;
            if (iov.iov_len == 0) continue;
            uint8_t *kbuf = (uint8_t *)kmalloc(iov.iov_len);
            if (!kbuf) return total > 0 ? total : -ENOMEM;
            ssize_t r;
            if (nr == SYS_readv) {
                r = file_read(f, kbuf, iov.iov_len);
                if (r > 0 && copy_to_user(iov.iov_base, kbuf, (size_t)r) < 0) {
                    kfree(kbuf); return -EFAULT;
                }
            } else {
                if (copy_from_user(kbuf, iov.iov_base, iov.iov_len) < 0) {
                    kfree(kbuf); return -EFAULT;
                }
                r = file_write(f, kbuf, iov.iov_len);
            }
            kfree(kbuf);
            if (r < 0) return total > 0 ? total : r;
            total += r;
            if ((size_t)r < iov.iov_len) break;
        }
        return total;
    }

    case SYS_pread64:
    case SYS_pwrite64: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f || f->type != FILE_TYPE_VNODE || !f->vn) return -EBADF;
        size_t len = (size_t)a2;
        off_t off = (off_t)a3;
        if (off < 0) return -EINVAL;
        if (len == 0) return 0;
        uint8_t *kbuf = (uint8_t *)kmalloc(len);
        if (!kbuf) return -ENOMEM;
        ssize_t r;
        if (nr == SYS_pread64) {
            r = f->vn->ops->read ? f->vn->ops->read(f->vn, kbuf, len, off) : -EINVAL;
            if (r > 0 && copy_to_user(a1, kbuf, (size_t)r) < 0) r = -EFAULT;
        } else {
            if (copy_from_user(kbuf, a1, len) < 0) r = -EFAULT;
            else r = f->vn->ops->write ? f->vn->ops->write(f->vn, kbuf, len, off) : -EINVAL;
        }
        kfree(kbuf);
        return r;
    }

    case SYS_preadv:
    case SYS_pwritev: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f || f->type != FILE_TYPE_VNODE || !f->vn) return -EBADF;
        int iovcnt = (int)a2;
        off_t off = (off_t)a3;
        if (iovcnt < 0 || iovcnt > 1024 || off < 0) return -EINVAL;
        ssize_t total = 0;
        for (int i = 0; i < iovcnt; i++) {
            struct iovec iov;
            if (copy_from_user(&iov, a1 + (vaddr_t)i * sizeof(iov), sizeof(iov)) < 0) return -EFAULT;
            if (iov.iov_len == 0) continue;
            uint8_t *kbuf = (uint8_t *)kmalloc(iov.iov_len);
            if (!kbuf) return total > 0 ? total : -ENOMEM;
            ssize_t r;
            if (nr == SYS_preadv) {
                r = f->vn->ops->read ? f->vn->ops->read(f->vn, kbuf, iov.iov_len, off + total) : -EINVAL;
                if (r > 0 && copy_to_user(iov.iov_base, kbuf, (size_t)r) < 0) r = -EFAULT;
            } else {
                if (copy_from_user(kbuf, iov.iov_base, iov.iov_len) < 0) r = -EFAULT;
                else r = f->vn->ops->write ? f->vn->ops->write(f->vn, kbuf, iov.iov_len, off + total) : -EINVAL;
            }
            kfree(kbuf);
            if (r < 0) return total > 0 ? total : r;
            total += r;
            if ((size_t)r < iov.iov_len) break;
        }
        return total;
    }

    case SYS_lseek: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f) return -EBADF;
        if (f->type != FILE_TYPE_VNODE || !f->vn) return -ESPIPE;
        off_t off = (off_t)a1;
        int whence = (int)a2;
        off_t npos = 0;
        if (whence == SEEK_SET)      npos = off;
        else if (whence == SEEK_CUR) npos = f->offset + off;
        else if (whence == SEEK_END) npos = f->vn->size + off;
        else return -EINVAL;
        if (npos < 0) return -EINVAL;
        f->offset = npos;
        return npos;
    }

    case SYS_sendfile: {
        file_t *out_f = fd_get(p->fdt, (int)a0);
        file_t *in_f  = fd_get(p->fdt, (int)a1);
        if (!out_f || !in_f) return -EBADF;
        off_t off = 0;
        bool has_off = (a2 != 0);
        if (has_off && copy_from_user(&off, a2, sizeof(off)) < 0) return -EFAULT;
        size_t count = (size_t)a3;
        uint8_t *buf = (uint8_t *)kmalloc(4096);
        if (!buf) return -ENOMEM;
        ssize_t total = 0;
        while ((size_t)total < count) {
            size_t chunk = MIN(count - (size_t)total, 4096ULL);
            ssize_t r;
            if (has_off && in_f->type == FILE_TYPE_VNODE && in_f->vn && in_f->vn->ops->read) {
                r = in_f->vn->ops->read(in_f->vn, buf, chunk, off);
                if (r > 0) off += r;
            } else {
                r = file_read(in_f, buf, chunk);
            }
            if (r <= 0) break;
            ssize_t w = file_write(out_f, buf, (size_t)r);
            if (w <= 0) break;
            total += w;
        }
        kfree(buf);
        if (has_off) copy_to_user(a2, &off, sizeof(off));
        return total;
    }

    case SYS_getdents64: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f || f->type != FILE_TYPE_VNODE || !f->vn) return -EBADF;
        if (!S_ISDIR(f->vn->mode) || !f->vn->ops || !f->vn->ops->readdir) return -ENOTDIR;
        size_t count = (size_t)a2;
        size_t pos = 0;

        while (pos + sizeof(struct linux_dirent64) + 4 < count) {
            off_t saved_off = f->offset;
            char name[MAX_NAME + 1];
            ino_t ino = 0;
            uint8_t dtype = 0;
            int r = f->vn->ops->readdir(f->vn, &f->offset, name, sizeof(name), &ino, &dtype);
            if (r <= 0) break;
            size_t nlen = strlen(name) + 1;
            uint16_t reclen = (uint16_t)ALIGN_UP(sizeof(struct linux_dirent64) + nlen, 8);
            if (pos + reclen > count) {
                f->offset = saved_off;
                if (pos == 0) return -EINVAL;
                break;
            }
            uint8_t entry[512];
            memset(entry, 0, reclen);
            struct linux_dirent64 *de = (struct linux_dirent64 *)entry;
            de->d_ino    = ino;
            de->d_off    = f->offset;
            de->d_reclen = reclen;
            de->d_type   = dtype;
            memcpy(de->d_name, name, nlen);
            if (copy_to_user(a1 + pos, entry, reclen) < 0) return -EFAULT;
            pos += reclen;
        }
        return (int64_t)pos;
    }

    case SYS_fstat: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f) return -EBADF;
        struct kstat st;
        memset(&st, 0, sizeof(st));
        if (f->type == FILE_TYPE_PIPE) {
            st.st_mode = S_IFIFO | 0600;
            st.st_nlink = 1;
            st.st_blksize = 4096;
        } else if (f->type == FILE_TYPE_SOCKET) {
            st.st_mode = S_IFSOCK | 0777;
            st.st_nlink = 1;
            st.st_blksize = 4096;
        } else if (f->vn && f->vn->ops && f->vn->ops->stat) {
            f->vn->ops->stat(f->vn, &st);
        }
        if (copy_to_user(a1, &st, sizeof(st)) < 0) return -EFAULT;
        return 0;
    }

    case SYS_fstatat: {
        int dirfd = (int)(int32_t)a0;
        char path[MAX_PATH];
        int flags = (int)a3;
        if (copy_str_from_user(path, a1, sizeof(path)) < 0) return -EFAULT;
        struct kstat st;
        memset(&st, 0, sizeof(st));

        if ((flags & AT_EMPTY_PATH) && path[0] == '\0') {
            file_t *f = fd_get(p->fdt, dirfd);
            if (!f) return -EBADF;
            if (f->vn && f->vn->ops && f->vn->ops->stat) f->vn->ops->stat(f->vn, &st);
            else { st.st_mode = S_IFIFO | 0600; st.st_blksize = 4096; }
        } else {
            char base[MAX_PATH];
            int rc = resolve_dirfd_base(dirfd, path, base, sizeof(base));
            if (rc < 0) return rc;
            vnode_t *vn = NULL;
            rc = smart_vfs_lookup(base, path, !(flags & AT_SYMLINK_NOFOLLOW), &vn, NULL);
            if (rc < 0) return rc;
            if (vn->ops && vn->ops->stat) vn->ops->stat(vn, &st);
            vnode_unref(vn);
        }
        if (copy_to_user(a2, &st, sizeof(st)) < 0) return -EFAULT;
        return 0;
    }

    case SYS_statx: {
        int dirfd = (int)(int32_t)a0;
        char path[MAX_PATH];
        int flags = (int)a2;
        if (copy_str_from_user(path, a1, sizeof(path)) < 0) return -EFAULT;
        struct kstat st;
        memset(&st, 0, sizeof(st));
        if ((flags & AT_EMPTY_PATH) && path[0] == '\0') {
            file_t *f = fd_get(p->fdt, dirfd);
            if (!f) return -EBADF;
            if (f->vn && f->vn->ops && f->vn->ops->stat) f->vn->ops->stat(f->vn, &st);
            else { st.st_mode = S_IFIFO | 0600; st.st_blksize = 4096; }
        } else {
            char base[MAX_PATH];
            int rc = resolve_dirfd_base(dirfd, path, base, sizeof(base));
            if (rc < 0) return rc;
            vnode_t *vn = NULL;
            rc = smart_vfs_lookup(base, path, !(flags & AT_SYMLINK_NOFOLLOW), &vn, NULL);
            if (rc < 0) return rc;
            if (vn->ops && vn->ops->stat) vn->ops->stat(vn, &st);
            vnode_unref(vn);
        }
        struct linux_statx sx;
        fill_statx_from_kstat(&st, &sx);
        if (copy_to_user(a4, &sx, sizeof(sx)) < 0) return -EFAULT;
        return 0;
    }

    case SYS_mkdirat: {
        int dirfd = (int)(int32_t)a0;
        char path[MAX_PATH];
        if (copy_str_from_user(path, a1, sizeof(path)) < 0) return -EFAULT;
        char base[MAX_PATH];
        int rc = resolve_dirfd_base(dirfd, path, base, sizeof(base));
        if (rc < 0) return rc;
        vnode_t *parent = NULL;
        char leaf[MAX_NAME + 1];
        rc = vfs_lookup_parent(base, path, &parent, leaf, NULL);
        if (rc < 0) return rc;
        if (!parent->ops || !parent->ops->mkdir) { vnode_unref(parent); return -EROFS; }
        vnode_t *out = NULL;
        rc = parent->ops->mkdir(parent, leaf, (mode_t)a2 & 0777, &out);
        vnode_unref(parent);
        if (out) vnode_unref(out);
        return rc;
    }

    case SYS_unlinkat: {
        int dirfd = (int)(int32_t)a0;
        char path[MAX_PATH];
        int flags = (int)a2;
        if (copy_str_from_user(path, a1, sizeof(path)) < 0) return -EFAULT;
        char base[MAX_PATH];
        int rc = resolve_dirfd_base(dirfd, path, base, sizeof(base));
        if (rc < 0) return rc;
        vnode_t *parent = NULL;
        char leaf[MAX_NAME + 1];
        rc = vfs_lookup_parent(base, path, &parent, leaf, NULL);
        if (rc < 0) return rc;
        if (!parent->ops || !parent->ops->unlink) { vnode_unref(parent); return -EROFS; }
        rc = parent->ops->unlink(parent, leaf, (flags & AT_REMOVEDIR) != 0);
        vnode_unref(parent);
        return rc;
    }

    case SYS_linkat: {
        int olddirfd = (int)(int32_t)a0;
        int newdirfd = (int)(int32_t)a2;
        char oldp[MAX_PATH], newp[MAX_PATH];
        if (copy_str_from_user(oldp, a1, sizeof(oldp)) < 0) return -EFAULT;
        if (copy_str_from_user(newp, a3, sizeof(newp)) < 0) return -EFAULT;
        char oldbase[MAX_PATH], newbase[MAX_PATH];
        int rc = resolve_dirfd_base(olddirfd, oldp, oldbase, sizeof(oldbase));
        if (rc < 0) return rc;
        rc = resolve_dirfd_base(newdirfd, newp, newbase, sizeof(newbase));
        if (rc < 0) return rc;
        vnode_t *target = NULL, *parent = NULL;
        rc = vfs_lookup_path(oldbase, oldp, true, &target, NULL);
        if (rc < 0) return rc;
        char leaf[MAX_NAME + 1];
        rc = vfs_lookup_parent(newbase, newp, &parent, leaf, NULL);
        if (rc < 0) { vnode_unref(target); return rc; }
        rc = (parent->ops && parent->ops->link) ? parent->ops->link(parent, leaf, target) : -EPERM;
        vnode_unref(parent);
        vnode_unref(target);
        return rc;
    }

    case SYS_symlinkat: {
        char target[MAX_PATH], linkp[MAX_PATH];
        int newdirfd = (int)(int32_t)a1;
        if (copy_str_from_user(target, a0, sizeof(target)) < 0) return -EFAULT;
        if (copy_str_from_user(linkp, a2, sizeof(linkp)) < 0) return -EFAULT;
        char base[MAX_PATH];
        int rc = resolve_dirfd_base(newdirfd, linkp, base, sizeof(base));
        if (rc < 0) return rc;
        vnode_t *parent = NULL;
        char leaf[MAX_NAME + 1];
        rc = vfs_lookup_parent(base, linkp, &parent, leaf, NULL);
        if (rc < 0) return rc;
        rc = (parent->ops && parent->ops->symlink) ? parent->ops->symlink(parent, leaf, target) : -EPERM;
        vnode_unref(parent);
        return rc;
    }

    case SYS_readlinkat: {
        int dirfd = (int)(int32_t)a0;
        char path[MAX_PATH];
        if (copy_str_from_user(path, a1, sizeof(path)) < 0) return -EFAULT;
        char base[MAX_PATH];
        int rc = resolve_dirfd_base(dirfd, path, base, sizeof(base));
        if (rc < 0) return rc;
        vnode_t *vn = NULL;
        rc = vfs_lookup_path(base, path, false, &vn, NULL);
        if (rc < 0) return rc;
        if (!S_ISLNK(vn->mode) || !vn->ops || !vn->ops->readlink) { vnode_unref(vn); return -EINVAL; }
        char kbuf[MAX_PATH];
        size_t cap = MIN((size_t)a3, sizeof(kbuf));
        int r = vn->ops->readlink(vn, kbuf, cap);
        vnode_unref(vn);
        if (r < 0) return r;
        if (copy_to_user(a2, kbuf, (size_t)r) < 0) return -EFAULT;
        return r;
    }

    case SYS_renameat:
    case SYS_renameat2: {
        int olddirfd = (int)(int32_t)a0, newdirfd = (int)(int32_t)a2;
        char oldp[MAX_PATH], newp[MAX_PATH];
        if (copy_str_from_user(oldp, a1, sizeof(oldp)) < 0) return -EFAULT;
        if (copy_str_from_user(newp, a3, sizeof(newp)) < 0) return -EFAULT;
        char obase[MAX_PATH], nbase[MAX_PATH];
        int rc = resolve_dirfd_base(olddirfd, oldp, obase, sizeof(obase));
        if (rc < 0) return rc;
        rc = resolve_dirfd_base(newdirfd, newp, nbase, sizeof(nbase));
        if (rc < 0) return rc;
        vnode_t *odir = NULL, *ndir = NULL;
        char oleaf[MAX_NAME + 1], nleaf[MAX_NAME + 1];
        rc = vfs_lookup_parent(obase, oldp, &odir, oleaf, NULL);
        if (rc < 0) return rc;
        rc = vfs_lookup_parent(nbase, newp, &ndir, nleaf, NULL);
        if (rc < 0) { vnode_unref(odir); return rc; }
        rc = (odir->ops && odir->ops->rename && odir->ops == ndir->ops)
             ? odir->ops->rename(odir, oleaf, ndir, nleaf) : -EXDEV;
        vnode_unref(odir);
        vnode_unref(ndir);
        return rc;
    }

    case SYS_mount: {
        char target[MAX_PATH], fstype[32];
        if (copy_str_from_user(target, a1, sizeof(target)) < 0) return -EFAULT;
        if (a2) {
            if (copy_str_from_user(fstype, a2, sizeof(fstype)) < 0) return -EFAULT;
        } else {
            strcpy(fstype, "tmpfs");
        }
        char resolved[MAX_PATH];
        vnode_t *dir = NULL;
        int rc = vfs_lookup_path(p->cwd, target, true, &dir, resolved);
        if (rc < 0) return rc;
        vnode_unref(dir);
        vnode_t *new_root = tmpfs_create_root();
        if (!new_root) return -ENOMEM;
        rc = vfs_mount(resolved, fstype, new_root);
        vnode_unref(new_root);
        return rc;
    }

    case SYS_umount2: {
        char target[MAX_PATH];
        if (copy_str_from_user(target, a0, sizeof(target)) < 0) return -EFAULT;
        char norm[MAX_PATH];
        if (vfs_normalize_path(p->cwd, target, norm, sizeof(norm)) < 0) return -EINVAL;
        return vfs_umount(norm);
    }

    case SYS_faccessat:
    case SYS_faccessat2: {
        int dirfd = (int)(int32_t)a0;
        char path[MAX_PATH];
        if (copy_str_from_user(path, a1, sizeof(path)) < 0) return -EFAULT;
        char base[MAX_PATH];
        int rc = resolve_dirfd_base(dirfd, path, base, sizeof(base));
        if (rc < 0) return rc;
        vnode_t *vn = NULL;
        rc = smart_vfs_lookup(base, path, true, &vn, NULL);
        if (rc < 0) return rc;
        vnode_unref(vn);
        return 0;
    }

    case SYS_truncate: {
        char path[MAX_PATH];
        if (copy_str_from_user(path, a0, sizeof(path)) < 0) return -EFAULT;
        vnode_t *vn = NULL;
        int rc = vfs_lookup_path(p->cwd, path, true, &vn, NULL);
        if (rc < 0) return rc;
        rc = (vn->ops && vn->ops->truncate) ? vn->ops->truncate(vn, (off_t)a1) : -EINVAL;
        vnode_unref(vn);
        return rc;
    }

    case SYS_ftruncate: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f || f->type != FILE_TYPE_VNODE || !f->vn) return -EBADF;
        return (f->vn->ops && f->vn->ops->truncate) ? f->vn->ops->truncate(f->vn, (off_t)a1) : -EINVAL;
    }

    case SYS_fcntl: {
        int fd = (int)a0, cmd = (int)a1;
        if (fd < 0 || fd >= MAX_FD || !p->fdt->entries[fd].file) return -EBADF;
        file_t *f = p->fdt->entries[fd].file;
        switch (cmd) {
        case 0: /* F_DUPFD */
        case 1030: { /* F_DUPFD_CLOEXEC */
            file_ref(f);
            uint32_t fl = (cmd == 1030) ? FD_CLOEXEC : 0;
            int nfd = fd_alloc(p->fdt, f, fl, (int)a2);
            if (nfd < 0) { file_unref(f); return nfd; }
            return nfd;
        }
        case 1: /* F_GETFD */
            return (int64_t)p->fdt->entries[fd].fd_flags;
        case 2: /* F_SETFD */
            p->fdt->entries[fd].fd_flags = (uint32_t)a2;
            return 0;
        case 3: /* F_GETFL */
            return (int64_t)f->flags;
        case 4: /* F_SETFL */
            f->flags = (f->flags & O_ACCMODE) | ((uint32_t)a2 & ~O_ACCMODE);
            return 0;
        default:
            return 0;
        }
    }

    case SYS_ioctl: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f) return -EBADF;
        uint64_t req = a1;
        /* TCGETS (0x5401), TIOCGWINSZ (0x5413), TIOCGPGRP (0x540f), TIOCSPGRP (0x5410) */
        if (req == 0x5413) { /* TIOCGWINSZ */
            uint16_t ws[4] = { 25, 80, 0, 0 };
            copy_to_user(a2, ws, sizeof(ws));
            return 0;
        }
        if (req == 0x540F) { /* TIOCGPGRP */
            int32_t pgid = p->pgid;
            copy_to_user(a2, &pgid, sizeof(pgid));
            return 0;
        }
        if (req == 0x5401) { /* TCGETS: struct termios is 36 bytes on Linux generic (RV64/LA64)! */
            uint8_t termios[36];
            memset(termios, 0, sizeof(termios));
            copy_to_user(a2, termios, sizeof(termios));
            return 0;
        }
        if (req == 0x5410 || req == 0x5402 || req == 0x5403 || req == 0x5404 || req == 0x5421) {
            return 0;
        }
        /* RTC_RD_TIME (0x80247009) for busybox hwclock */
        if ((req & 0xFFFF) == 0x7009) {
            int32_t tm[9];
            memset(tm, 0, sizeof(tm));
            tm[3] = 17; tm[4] = 11; tm[5] = 126; /* 2026-12-17 */
            copy_to_user(a2, tm, sizeof(tm));
            return 0;
        }
        return -ENOTTY;
    }

    case SYS_ppoll: {
        size_t nfds = (size_t)a1;
        uint64_t deadline = 0;
        bool has_timeout = false;
        if (a2) {
            struct timespec ts;
            if (copy_from_user(&ts, a2, sizeof(ts)) < 0) return -EFAULT;
            has_timeout = true;
            uint64_t dt = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
            deadline = arch_time_ns() + dt;
        }
        for (;;) {
            int ready = 0;
            for (size_t i = 0; i < nfds && i < MAX_FD; i++) {
                struct pollfd pfd;
                if (copy_from_user(&pfd, a0 + i * sizeof(pfd), sizeof(pfd)) < 0) return -EFAULT;
                pfd.revents = 0;
                if (pfd.fd >= 0) {
                    file_t *f = fd_get(p->fdt, pfd.fd);
                    if (!f) {
                        pfd.revents = POLLNVAL;
                        ready++;
                    } else {
                        if ((pfd.events & POLLIN) && file_ready_read(f)) pfd.revents |= POLLIN;
                        if ((pfd.events & POLLOUT) && file_ready_write(f)) pfd.revents |= POLLOUT;
                        if (pfd.revents) ready++;
                    }
                }
                copy_to_user(a0 + i * sizeof(pfd), &pfd, sizeof(pfd));
            }
            if (ready > 0) return ready;
            if (has_timeout && arch_time_ns() >= deadline) return 0;
            if (p->sig_pending & ~p->sig_mask) return -EINTR;
            sched_yield();
        }
    }

    case SYS_pselect6: {
        int nfds = (int)a0;
        if (nfds < 0) return -EINVAL;
        if (nfds > MAX_FD) nfds = MAX_FD;
        uint64_t rmask[MAX_FD / 64];
        uint64_t wmask[MAX_FD / 64];
        uint64_t emask[MAX_FD / 64];
        memset(rmask, 0, sizeof(rmask));
        memset(wmask, 0, sizeof(wmask));
        memset(emask, 0, sizeof(emask));
        size_t mask_bytes = (size_t)((nfds + 7) / 8);
        if (mask_bytes > sizeof(rmask)) mask_bytes = sizeof(rmask);
        if (a1 && mask_bytes && copy_from_user(rmask, a1, mask_bytes) < 0) return -EFAULT;
        if (a2 && mask_bytes && copy_from_user(wmask, a2, mask_bytes) < 0) return -EFAULT;
        if (a3 && mask_bytes && copy_from_user(emask, a3, mask_bytes) < 0) return -EFAULT;

        bool has_to = false;
        uint64_t deadline = 0;
        if (a4) {
            struct timespec ts;
            if (copy_from_user(&ts, a4, sizeof(ts)) < 0) return -EFAULT;
            has_to = true;
            deadline = arch_time_ns() + (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
        }
        for (;;) {
            uint64_t or_m[MAX_FD / 64];
            uint64_t ow_m[MAX_FD / 64];
            uint64_t oe_m[MAX_FD / 64];
            memset(or_m, 0, sizeof(or_m));
            memset(ow_m, 0, sizeof(ow_m));
            memset(oe_m, 0, sizeof(oe_m));
            int ready = 0;
            for (int fd = 0; fd < nfds; fd++) {
                int w = fd / 64, b = fd % 64;
                bool want_r = a1 && ((rmask[w] >> b) & 1ULL);
                bool want_w = a2 && ((wmask[w] >> b) & 1ULL);
                if (!want_r && !want_w) continue;
                file_t *f = fd_get(p->fdt, fd);
                if (!f) return -EBADF;
                if (want_r && file_ready_read(f))  { or_m[w] |= (1ULL << b); ready++; }
                if (want_w && file_ready_write(f)) { ow_m[w] |= (1ULL << b); ready++; }
            }
            if (ready > 0 || (has_to && arch_time_ns() >= deadline)) {
                if (a1 && mask_bytes) copy_to_user(a1, or_m, mask_bytes);
                if (a2 && mask_bytes) copy_to_user(a2, ow_m, mask_bytes);
                if (a3 && mask_bytes) copy_to_user(a3, oe_m, mask_bytes);
                return ready;
            }
            if (p->sig_pending & ~p->sig_mask) return -EINTR;
            sched_yield();
        }
    }

    case SYS_statfs: {
        char path[MAX_PATH];
        struct linux_statfs sf;
        ext4_statfs(&sf);
        if (copy_str_from_user(path, a0, sizeof(path)) == 0) {
            if (strncmp(path, "/dev/shm", 8) == 0 || strncmp(path, "/tmp", 4) == 0) {
                sf.f_type = 0x01021994; /* TMPFS_MAGIC (required by glibc shm_open) */
            }
        }
        if (copy_to_user(a1, &sf, sizeof(sf)) < 0) return -EFAULT;
        return 0;
    }
    case SYS_fstatfs: {
        struct linux_statfs sf;
        ext4_statfs(&sf);
        file_t *f = fd_get(p->fdt, (int)a0);
        if (f && (strncmp(f->path, "/dev/shm", 8) == 0 || strncmp(f->path, "/tmp", 4) == 0)) {
            sf.f_type = 0x01021994; /* TMPFS_MAGIC */
        }
        if (copy_to_user(a1, &sf, sizeof(sf)) < 0) return -EFAULT;
        return 0;
    }

    case SYS_sync:
    case SYS_fsync:
    case SYS_fdatasync:
        ext4_sync();
        return 0;

    case SYS_utimensat: {
        int dirfd = (int)(int32_t)a0;
        vnode_t *vn = NULL;
        if (a1 == 0) {
            file_t *f = fd_get(p->fdt, dirfd);
            if (!f || f->type != FILE_TYPE_VNODE || !f->vn) return -EBADF;
            vn = f->vn;
            vnode_ref(vn);
        } else {
            char path[MAX_PATH];
            if (copy_str_from_user(path, a1, sizeof(path)) < 0) return -EFAULT;
            char base[MAX_PATH];
            int rc = resolve_dirfd_base(dirfd, path, base, sizeof(base));
            if (rc < 0) return rc;
            rc = smart_vfs_lookup(base, path, !((int)a3 & AT_SYMLINK_NOFOLLOW), &vn, NULL);
            if (rc < 0) return rc;
        }
        int64_t now = (int64_t)arch_rtc_epoch_sec();
        if (a2 == 0) {
            vn->atime = now;
            vn->mtime = now;
        } else {
            struct timespec ts[2];
            if (copy_from_user(ts, a2, sizeof(ts)) < 0) { vnode_unref(vn); return -EFAULT; }
            /* UTIME_NOW = 0x3fffffff, UTIME_OMIT = 0x3ffffffe */
            if (ts[0].tv_nsec == 0x3fffffffLL) vn->atime = now;
            else if (ts[0].tv_nsec != 0x3ffffffeLL) vn->atime = ts[0].tv_sec;
            if (ts[1].tv_nsec == 0x3fffffffLL) vn->mtime = now;
            else if (ts[1].tv_nsec != 0x3ffffffeLL) vn->mtime = ts[1].tv_sec;
        }
        vn->ctime = now;
        vnode_unref(vn);
        return 0;
    }

    case SYS_fchmod:
    case SYS_fchmodat:
    case SYS_fchown:
    case SYS_fchownat:
    case SYS_fallocate:
    case SYS_fadvise64:
        return 0;

    default:
        *handled = false;
        return -ENOSYS;
    }
}
