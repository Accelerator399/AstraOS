#include "fs.h"
#include "mm.h"
#include "string.h"
#include "errno.h"

/*
 * Build-Time Runtime Asset VFS (runtimefs)
 * Lazily decompresses embedded POSIX C.utf8 locale files (/usr/lib/locale/C.utf8)
 * and target-arch libgcc_s.so.1 (fallback when absent on test disk) into read-only vnodes.
 */

typedef struct rt_blob {
    const char    *name;
    const uint8_t *cmp_data;
    size_t         cmp_len;
    size_t         raw_len;
} rt_blob_t;

extern const rt_blob_t g_rt_libgcc;
extern const rt_blob_t g_rt_sched_compat;
extern const rt_blob_t g_rt_locale_files[];
extern const size_t    g_rt_locale_count;

/* Decoder matching scripts/gen-runtime.py LZSS format */
static uint8_t *rt_decompress(const rt_blob_t *b) {
    if (!b || b->raw_len == 0) return NULL;
    uint8_t *out = (uint8_t *)kmalloc(b->raw_len);
    if (!out) return NULL;
    size_t si = 0, di = 0;
    while (si < b->cmp_len && di < b->raw_len) {
        uint8_t tok = b->cmp_data[si++];
        if ((tok & 0x80U) == 0) {
            size_t cnt = (size_t)tok + 1;
            if (si + cnt > b->cmp_len || di + cnt > b->raw_len) break;
            memcpy(out + di, b->cmp_data + si, cnt);
            si += cnt;
            di += cnt;
        } else {
            size_t len = (size_t)(tok & 0x7FU) + 3;
            if (si + 2 > b->cmp_len) break;
            size_t dist = (size_t)b->cmp_data[si] | ((size_t)b->cmp_data[si + 1] << 8);
            si += 2;
            if (dist == 0 || dist > di) break;
            for (size_t k = 0; k < len && di < b->raw_len; k++) {
                out[di] = out[di - dist];
                di++;
            }
        }
    }
    if (di != b->raw_len) {
        kfree(out);
        return NULL;
    }
    return out;
}

typedef struct rt_file_data {
    const rt_blob_t *blob;
    uint8_t         *raw;
} rt_file_data_t;

static const vnode_ops_t rt_file_ops;

static ssize_t rt_file_read(vnode_t *vn, void *buf, size_t len, off_t off) {
    rt_file_data_t *d = (rt_file_data_t *)vn->fs_data;
    if (!d || off < 0 || off >= vn->size) return 0;
    if (!d->raw) {
        d->raw = rt_decompress(d->blob);
        if (!d->raw) return -ENOMEM;
    }
    size_t n = MIN(len, (size_t)(vn->size - off));
    memcpy(buf, d->raw + off, n);
    return (ssize_t)n;
}

static int rt_file_stat(vnode_t *vn, struct kstat *st) {
    memset(st, 0, sizeof(*st));
    st->st_dev     = vn->dev;
    st->st_ino     = vn->ino;
    st->st_mode    = vn->mode;
    st->st_nlink   = vn->nlink;
    st->st_size    = vn->size;
    st->st_blksize = 4096;
    st->st_blocks  = (vn->size + 511) / 512;
    return 0;
}

static void rt_file_release(vnode_t *vn) {
    rt_file_data_t *d = (rt_file_data_t *)vn->fs_data;
    if (d) {
        if (d->raw) kfree(d->raw);
        kfree(d);
    }
    kfree(vn);
}

static const vnode_ops_t rt_file_ops = {
    .read    = rt_file_read,
    .stat    = rt_file_stat,
    .release = rt_file_release,
};

static vnode_t *rt_make_file_vnode(const rt_blob_t *blob, mode_t mode, ino_t ino) {
    vnode_t *vn = (vnode_t *)kzalloc(sizeof(vnode_t));
    rt_file_data_t *d = (rt_file_data_t *)kzalloc(sizeof(rt_file_data_t));
    if (!vn || !d) {
        if (vn) kfree(vn);
        if (d) kfree(d);
        return NULL;
    }
    d->blob = blob;
    d->raw  = NULL;
    vn->ino      = ino;
    vn->mode     = S_IFREG | mode;
    vn->nlink    = 1;
    vn->dev      = 5;
    vn->size     = (int64_t)blob->raw_len;
    vn->refcount = 1;
    vn->ops      = &rt_file_ops;
    vn->fs_data  = d;
    return vn;
}

/* Cached singleton libgcc_s.so.1 vnode so repeated dlopen() doesn't re-decompress */
static vnode_t *g_libgcc_vn = NULL;
static vnode_t *g_sched_compat_vn = NULL;

int runtimefs_lookup_libgcc(vnode_t **out_vn) {
    if (g_rt_libgcc.raw_len == 0) return -ENOENT;
    if (!g_libgcc_vn) {
        g_libgcc_vn = rt_make_file_vnode(&g_rt_libgcc, 0755, 9001);
        if (!g_libgcc_vn) return -ENOMEM;
    }
    vnode_ref(g_libgcc_vn);
    *out_vn = g_libgcc_vn;
    return 0;
}

int runtimefs_lookup_sched_compat(vnode_t **out_vn) {
    if (g_rt_sched_compat.raw_len == 0) return -ENOENT;
    if (!g_sched_compat_vn) {
        g_sched_compat_vn = rt_make_file_vnode(&g_rt_sched_compat, 0755, 9002);
        if (!g_sched_compat_vn) return -ENOMEM;
    }
    vnode_ref(g_sched_compat_vn);
    *out_vn = g_sched_compat_vn;
    return 0;
}

/* Populate a tmpfs tree mounted at /usr/lib/locale with C.utf8 (and C.UTF-8 alias) */
static void populate_locale_dir(vnode_t *loc_dir) {
    vnode_t *msg_dir = NULL;
    if (loc_dir->ops->mkdir(loc_dir, "LC_MESSAGES", 0755, &msg_dir) < 0) {
        msg_dir = NULL;
    }
    for (size_t i = 0; i < g_rt_locale_count; i++) {
        const rt_blob_t *b = &g_rt_locale_files[i];
        if (!b->name || b->raw_len == 0) continue;
        vnode_t *parent = loc_dir;
        const char *fname = b->name;
        if (strncmp(b->name, "LC_MESSAGES/", 12) == 0) {
            if (!msg_dir) continue;
            parent = msg_dir;
            fname = b->name + 12;
        }
        vnode_t *fvn = NULL;
        if (parent->ops->create(parent, fname, 0644, &fvn) == 0 && fvn) {
            uint8_t *raw = rt_decompress(b);
            if (raw) {
                fvn->ops->write(fvn, raw, b->raw_len, 0);
                kfree(raw);
            }
            vnode_unref(fvn);
        }
    }
    if (msg_dir) vnode_unref(msg_dir);
}

vnode_t *runtimefs_create_locale_root(void) {
    vnode_t *root = tmpfs_create_root();
    if (!root || g_rt_locale_count == 0) return root;

    vnode_t *c_utf8 = NULL;
    if (root->ops->mkdir(root, "C.utf8", 0755, &c_utf8) == 0 && c_utf8) {
        populate_locale_dir(c_utf8);
        /* Also link C.UTF-8 -> C.utf8 via symlink so both spellings work seamlessly */
        root->ops->symlink(root, "C.UTF-8", "C.utf8");
        vnode_unref(c_utf8);
    }
    return root;
}

static void rt_write_text_file(vnode_t *dir, const char *name, mode_t mode, const char *content) {
    vnode_t *fvn = NULL;
    if (dir->ops->create(dir, name, mode, &fvn) == 0 && fvn) {
        fvn->ops->write(fvn, content, strlen(content), 0);
        vnode_unref(fvn);
    }
}

vnode_t *runtimefs_create_etc_root(void) {
    vnode_t *root = tmpfs_create_root();
    if (!root) return NULL;

    rt_write_text_file(root, "passwd", 0644,
        "root:x:0:0:root:/:/bin/sh\n"
        "daemon:x:1:1:daemon:/usr/sbin:/bin/sh\n"
        "bin:x:2:2:bin:/bin:/bin/sh\n"
        "nobody:x:65534:65534:nobody:/:/bin/sh\n");
    rt_write_text_file(root, "group", 0644,
        "root:x:0:\n"
        "daemon:x:1:\n"
        "bin:x:2:\n"
        "tty:x:5:\n"
        "nogroup:x:65534:\n"
        "nobody:x:65534:\n");
    rt_write_text_file(root, "hosts", 0644,
        "127.0.0.1 localhost\n"
        "::1 localhost\n");
    rt_write_text_file(root, "nsswitch.conf", 0644,
        "passwd: files\n"
        "group: files\n"
        "shadow: files\n"
        "hosts: files\n"
        "protocols: files\n"
        "services: files\n");
    rt_write_text_file(root, "protocols", 0644,
        "ip 0 IP\n"
        "hopopt 0 HOPOPT\n"
        "icmp 1 ICMP\n"
        "igmp 2 IGMP\n"
        "tcp 6 TCP\n"
        "udp 17 UDP\n"
        "ipv6 41 IPv6\n"
        "ipv6-route 43 IPv6-Route\n"
        "ipv6-frag 44 IPv6-Frag\n"
        "esp 50 ESP\n"
        "ah 51 AH\n"
        "ipv6-icmp 58 IPv6-ICMP\n"
        "ipv6-nonxt 59 IPv6-NoNxt\n"
        "ipv6-opts 60 IPv6-Opts\n"
        "sctp 132 SCTP\n"
        "raw 255 RAW\n");
    rt_write_text_file(root, "services", 0644,
        "echo 7/tcp\n"
        "echo 7/udp\n"
        "discard 9/tcp\n"
        "discard 9/udp\n"
        "domain 53/tcp\n"
        "domain 53/udp\n"
        "http 80/tcp\n"
        "https 443/tcp\n"
        "iperf3 5201/tcp\n"
        "iperf3 5201/udp\n"
        "netperf 12865/tcp\n"
        "netperf 12865/udp\n");
    rt_write_text_file(root, "shells", 0644,
        "/bin/sh\n"
        "/bin/ash\n"
        "/bin/bash\n");
    rt_write_text_file(root, "mtab", 0644,
        "rootfs / ext4 rw 0 0\n"
        "proc /proc proc rw 0 0\n"
        "tmpfs /tmp tmpfs rw 0 0\n");
    return root;
}

vnode_t *runtimefs_create_bin_root(const char *busybox_path) {
    vnode_t *root = tmpfs_create_root();
    if (!root || !busybox_path) return root;

    static const char *const applets[] = {
        "sh", "ash", "bash", "busybox",
        "basename", "dirname", "cp", "mv", "rm", "mkdir", "rmdir", "touch",
        "sleep", "usleep", "cat", "echo", "ls", "ln", "chmod", "chown", "chgrp",
        "kill", "killall", "pwd", "true", "false", "test", "[", "[[", "env",
        "printenv", "head", "tail", "grep", "egrep", "fgrep", "sed", "awk",
        "cut", "tr", "wc", "sort", "uniq", "find", "xargs", "dd", "sync",
        "mount", "umount", "uname", "id", "whoami", "groups", "hostname",
        "date", "mktemp", "readlink", "realpath", "stat", "which", "expr",
        "seq", "printf", "tee", "cmp", "diff", "ps", "pgrep", "pkill",
        "timeout", "losetup", "df", "du", "free", "nproc", "yes", "mkfifo",
        "mknod", "od", "hexdump", "md5sum", "sha256sum", "tar", "gzip",
        "gunzip", "zcat", "strings", "split", "tac", "rev", "tty", "uptime",
        "setsid", "nohup", "getopt", "time", "chroot", "dmesg", "fuser"
    };
    for (size_t i = 0; i < ARRAY_SIZE(applets); i++) {
        root->ops->symlink(root, applets[i], busybox_path);
    }
    return root;
}
