#include "fs.h"
#include "mm.h"
#include "proc.h"
#include "arch.h"
#include "string.h"
#include "errno.h"

/*
 * In-Memory Read/Write Temporary Filesystem (tmpfs)
 * Used for /tmp, /var/tmp, and dynamic mount/umount tests.
 */

typedef struct tmpfs_dirent {
    char                 name[MAX_NAME + 1];
    vnode_t             *vn;
    struct tmpfs_dirent *next;
} tmpfs_dirent_t;

typedef struct tmpfs_node {
    uint8_t        *data;
    size_t          cap;
    tmpfs_dirent_t *children;
    vnode_t        *parent;
} tmpfs_node_t;

static ino_t g_tmpfs_next_ino = 1;
static const vnode_ops_t tmpfs_ops;

static vnode_t *tmpfs_new_node(mode_t mode, vnode_t *parent) {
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
    vn->dev = 4;
    vn->atime = vn->mtime = vn->ctime = (int64_t)arch_rtc_epoch_sec();
    vn->refcount = 1;
    vn->ops = &tmpfs_ops;
    vn->fs_data = tn;
    return vn;
}

static ssize_t tmpfs_read(vnode_t *vn, void *buf, size_t len, off_t off) {
    tmpfs_node_t *tn = (tmpfs_node_t *)vn->fs_data;
    if (off < 0 || off >= vn->size) return 0;
    size_t n = MIN(len, (size_t)(vn->size - off));
    memcpy(buf, tn->data + off, n);
    return (ssize_t)n;
}

static ssize_t tmpfs_write(vnode_t *vn, const void *buf, size_t len, off_t off) {
    tmpfs_node_t *tn = (tmpfs_node_t *)vn->fs_data;
    if (off < 0) return -EINVAL;
    size_t end = (size_t)off + len;
    if (end > tn->cap) {
        size_t ncap = tn->cap ? tn->cap : 4096;
        while (ncap < end) ncap *= 2;
        uint8_t *ndata = (uint8_t *)krealloc(tn->data, ncap);
        if (!ndata) return -ENOMEM;
        if (ncap > tn->cap) memset(ndata + tn->cap, 0, ncap - tn->cap);
        tn->data = ndata;
        tn->cap = ncap;
    }
    memcpy(tn->data + off, buf, len);
    if ((int64_t)end > vn->size) vn->size = (int64_t)end;
    vn->mtime = vn->ctime = (int64_t)arch_rtc_epoch_sec();
    return (ssize_t)len;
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
    vnode_t *vn = tmpfs_new_node(S_IFREG | (mode & 07777), dir);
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
            if (de->vn->nlink > 0) de->vn->nlink--;
            vnode_unref(de->vn);
            kfree(de);
            return 0;
        }
        pp = &de->next;
    }
    return -ENOENT;
}

static int tmpfs_link(vnode_t *dir, const char *name, vnode_t *target) {
    int rc = tmpfs_add_child(dir, name, target);
    if (rc == 0) target->nlink++;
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
    vnode_t *src = NULL;
    int rc = tmpfs_lookup(old_dir, old_name, &src);
    if (rc < 0) return rc;
    tmpfs_unlink(new_dir, new_name, S_ISDIR(src->mode));
    rc = tmpfs_add_child(new_dir, new_name, src);
    if (rc == 0) {
        tmpfs_unlink(old_dir, old_name, S_ISDIR(src->mode));
    }
    vnode_unref(src);
    return rc;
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
            *type_out = S_ISDIR(de->vn->mode) ? DT_DIR : (S_ISLNK(de->vn->mode) ? DT_LNK : DT_REG);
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
    tmpfs_node_t *tn = (tmpfs_node_t *)vn->fs_data;
    if ((size_t)new_size > tn->cap) {
        size_t ncap = ALIGN_UP((size_t)new_size, 4096);
        uint8_t *nd = (uint8_t *)krealloc(tn->data, ncap);
        if (!nd) return -ENOMEM;
        memset(nd + tn->cap, 0, ncap - tn->cap);
        tn->data = nd;
        tn->cap = ncap;
    } else if (new_size < vn->size && tn->data) {
        memset(tn->data + new_size, 0, (size_t)(vn->size - new_size));
    }
    vn->size = new_size;
    return 0;
}

static int tmpfs_stat(vnode_t *vn, struct kstat *st) {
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
    st->st_blocks = (vn->size + 511) / 512;
    st->st_atime_sec = vn->atime;
    st->st_mtime_sec = vn->mtime;
    st->st_ctime_sec = vn->ctime;
    return 0;
}

static void tmpfs_release(vnode_t *vn) {
    tmpfs_node_t *tn = (tmpfs_node_t *)vn->fs_data;
    if (tn) {
        if (tn->data) kfree(tn->data);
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
    .rename   = tmpfs_rename,
    .readdir  = tmpfs_readdir,
    .readlink = tmpfs_readlink,
    .truncate = tmpfs_truncate,
    .stat     = tmpfs_stat,
    .release  = tmpfs_release,
};

vnode_t *tmpfs_create_root(void) {
    return tmpfs_new_node(S_IFDIR | 0777, NULL);
}

vnode_t *tmpfs_create_unlinked(mode_t mode) {
    vnode_t *vn = tmpfs_new_node(S_IFREG | (mode & 07777), NULL);
    if (vn) vn->nlink = 0;
    return vn;
}
