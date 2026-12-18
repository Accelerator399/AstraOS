#include "fs.h"
#include "mm.h"
#include "arch.h"
#include "console.h"
#include "string.h"
#include "errno.h"

/*
 * /dev Device Filesystem (devfs)
 * Provides: /dev/null, /dev/zero, /dev/urandom, /dev/random,
 *           /dev/console, /dev/tty, /dev/rtc, /dev/vda2
 */

enum dev_kind {
    DEV_ROOT = 0,
    DEV_NULL,
    DEV_ZERO,
    DEV_FULL,
    DEV_URANDOM,
    DEV_CONSOLE,
    DEV_RTC,
    DEV_VDA2,
    DEV_CPU_DMA_LATENCY,
};

static const struct {
    const char *name;
    enum dev_kind kind;
    mode_t mode;
    dev_t rdev;
} dev_entries[] = {
    { "null",            DEV_NULL,            S_IFCHR | 0666, (1ULL << 8) | 3 },
    { "zero",            DEV_ZERO,            S_IFCHR | 0666, (1ULL << 8) | 5 },
    { "full",            DEV_FULL,            S_IFCHR | 0666, (1ULL << 8) | 7 },
    { "urandom",         DEV_URANDOM,         S_IFCHR | 0666, (1ULL << 8) | 9 },
    { "random",          DEV_URANDOM,         S_IFCHR | 0666, (1ULL << 8) | 8 },
    { "console",         DEV_CONSOLE,         S_IFCHR | 0620, (5ULL << 8) | 1 },
    { "tty",             DEV_CONSOLE,         S_IFCHR | 0666, (5ULL << 8) | 0 },
    { "rtc",             DEV_RTC,             S_IFCHR | 0644, (254ULL << 8) | 0 },
    { "rtc0",            DEV_RTC,             S_IFCHR | 0644, (254ULL << 8) | 0 },
    { "vda2",            DEV_VDA2,            S_IFBLK | 0660, (253ULL << 8) | 2 },
    { "cpu_dma_latency", DEV_CPU_DMA_LATENCY, S_IFCHR | 0666, (10ULL << 8) | 59 },
};

static uint64_t rng_state = 0x5A17A57A12345678ULL;

static uint64_t next_rand64(void) {
    uint64_t x = rng_state ^ arch_time_ticks();
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    rng_state = x;
    return x;
}

static const vnode_ops_t devfs_ops;

static vnode_t *dev_make_vnode(enum dev_kind kind, mode_t mode, dev_t rdev, ino_t ino) {
    vnode_t *vn = (vnode_t *)kzalloc(sizeof(vnode_t));
    if (!vn) return NULL;
    vn->ino = ino;
    vn->mode = mode;
    vn->nlink = S_ISDIR(mode) ? 2 : 1;
    vn->dev = 2;
    vn->rdev = rdev;
    vn->refcount = 1;
    vn->ops = &devfs_ops;
    vn->fs_data = (void *)(uintptr_t)kind;
    return vn;
}

static ssize_t devfs_read(vnode_t *vn, void *buf, size_t len, off_t off) {
    enum dev_kind k = (enum dev_kind)(uintptr_t)vn->fs_data;
    switch (k) {
    case DEV_NULL:
        return 0;
    case DEV_ZERO:
    case DEV_FULL:
        memset(buf, 0, len);
        return (ssize_t)len;
    case DEV_CPU_DMA_LATENCY: {
        size_t n = MIN(len, 4ULL);
        memset(buf, 0, n);
        return (ssize_t)n;
    }
    case DEV_URANDOM: {
        uint8_t *p = (uint8_t *)buf;
        for (size_t i = 0; i < len; ) {
            uint64_t r = next_rand64();
            size_t c = MIN(len - i, sizeof(r));
            memcpy(p + i, &r, c);
            i += c;
        }
        return (ssize_t)len;
    }
    case DEV_CONSOLE: {
        int ch = arch_getc();
        if (ch < 0) return 0;
        ((uint8_t *)buf)[0] = (uint8_t)ch;
        return 1;
    }
    default:
        return 0;
    }
}

static ssize_t devfs_write(vnode_t *vn, const void *buf, size_t len, off_t off) {
    enum dev_kind k = (enum dev_kind)(uintptr_t)vn->fs_data;
    switch (k) {
    case DEV_NULL:
    case DEV_ZERO:
    case DEV_URANDOM:
    case DEV_CPU_DMA_LATENCY:
        return (ssize_t)len;
    case DEV_FULL:
        return -ENOSPC;
    case DEV_CONSOLE:
        console_write((const char *)buf, len);
        return (ssize_t)len;
    default:
        return (ssize_t)len;
    }
}

static int devfs_lookup(vnode_t *dir, const char *name, vnode_t **out) {
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        vnode_ref(dir);
        *out = dir;
        return 0;
    }
    for (size_t i = 0; i < ARRAY_SIZE(dev_entries); i++) {
        if (strcmp(name, dev_entries[i].name) == 0) {
            *out = dev_make_vnode(dev_entries[i].kind, dev_entries[i].mode,
                                  dev_entries[i].rdev, 100 + i);
            return *out ? 0 : -ENOMEM;
        }
    }
    return -ENOENT;
}

static int devfs_readdir(vnode_t *dir, off_t *off, char *name_out, size_t name_max,
                         ino_t *ino_out, uint8_t *type_out) {
    size_t idx = (size_t)*off;
    if (idx == 0) {
        strncpy(name_out, ".", name_max);
        *ino_out = 1; *type_out = DT_DIR; *off = 1; return 1;
    }
    if (idx == 1) {
        strncpy(name_out, "..", name_max);
        *ino_out = 1; *type_out = DT_DIR; *off = 2; return 1;
    }
    size_t di = idx - 2;
    if (di >= ARRAY_SIZE(dev_entries)) return 0;
    strncpy(name_out, dev_entries[di].name, name_max - 1);
    name_out[name_max - 1] = '\0';
    *ino_out = 100 + di;
    *type_out = S_ISBLK(dev_entries[di].mode) ? DT_BLK : DT_CHR;
    *off = (off_t)(idx + 1);
    return 1;
}

static int devfs_stat(vnode_t *vn, struct kstat *st) {
    memset(st, 0, sizeof(*st));
    st->st_dev = vn->dev;
    st->st_ino = vn->ino;
    st->st_mode = vn->mode;
    st->st_nlink = vn->nlink;
    st->st_rdev = vn->rdev;
    st->st_blksize = 4096;
    return 0;
}

static void devfs_release(vnode_t *vn) {
    kfree(vn);
}

static const vnode_ops_t devfs_ops = {
    .read    = devfs_read,
    .write   = devfs_write,
    .lookup  = devfs_lookup,
    .readdir = devfs_readdir,
    .stat    = devfs_stat,
    .release = devfs_release,
};

vnode_t *devfs_create_root(void) {
    return dev_make_vnode(DEV_ROOT, S_IFDIR | 0755, 0, 1);
}
