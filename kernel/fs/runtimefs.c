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
