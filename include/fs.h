#ifndef ASTRA_FS_H
#define ASTRA_FS_H

#include "types.h"

/* File types (matching Linux mode_t S_IF*) */
#define S_IFMT   0170000
#define S_IFSOCK 0140000
#define S_IFLNK  0120000
#define S_IFREG  0100000
#define S_IFBLK  0060000
#define S_IFDIR  0040000
#define S_IFCHR  0020000
#define S_IFIFO  0010000

#define S_ISREG(m)  (((m) & S_IFMT) == S_IFREG)
#define S_ISDIR(m)  (((m) & S_IFMT) == S_IFDIR)
#define S_ISLNK(m)  (((m) & S_IFMT) == S_IFLNK)
#define S_ISCHR(m)  (((m) & S_IFMT) == S_IFCHR)
#define S_ISBLK(m)  (((m) & S_IFMT) == S_IFBLK)
#define S_ISFIFO(m) (((m) & S_IFMT) == S_IFIFO)
#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)

/* Dirent d_type values */
#define DT_UNKNOWN 0
#define DT_FIFO    1
#define DT_CHR     2
#define DT_DIR     4
#define DT_BLK     6
#define DT_REG     8
#define DT_LNK     10
#define DT_SOCK    12

/* Open flags (Linux generic / RV64 / LA64) */
#define O_RDONLY    00000000
#define O_WRONLY    00000001
#define O_RDWR      00000002
#define O_ACCMODE   00000003
#define O_CREAT     00000100
#define O_EXCL      00000200
#define O_NOCTTY    00000400
#define O_TRUNC     00001000
#define O_APPEND    00002000
#define O_NONBLOCK  00004000
#define O_DSYNC     00010000
#define O_DIRECT    00040000
#define O_LARGEFILE 00100000
#define O_DIRECTORY 00200000
#define O_NOFOLLOW  00400000
#define O_NOATIME   01000000
#define O_CLOEXEC   02000000
#define O_PATH      010000000
#define O_TMPFILE   020200000 /* 0x410000 (includes O_DIRECTORY) */

#define AT_FDCWD            (-100)
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_REMOVEDIR        0x200
#define AT_EACCESS          0x200
#define AT_SYMLINK_FOLLOW   0x400
#define AT_EMPTY_PATH       0x1000

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

#define MAX_PATH 1024
#define MAX_NAME 255
#define MAX_FD   512

/* Linux generic asm-generic/stat.h (used by both RV64 and LA64) */
struct kstat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t __pad1;
    int64_t  st_size;
    int32_t  st_blksize;
    int32_t  __pad2;
    int64_t  st_blocks;
    int64_t  st_atime_sec;
    int64_t  st_atime_nsec;
    int64_t  st_mtime_sec;
    int64_t  st_mtime_nsec;
    int64_t  st_ctime_sec;
    int64_t  st_ctime_nsec;
    uint32_t __unused[2];
};

struct statx_timestamp {
    int64_t  tv_sec;
    uint32_t tv_nsec;
    int32_t  __reserved;
};

struct linux_statx {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t __spare0[1];
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    struct statx_timestamp stx_atime;
    struct statx_timestamp stx_btime;
    struct statx_timestamp stx_ctime;
    struct statx_timestamp stx_mtime;
    uint32_t stx_rdev_major;
    uint32_t stx_rdev_minor;
    uint32_t stx_dev_major;
    uint32_t stx_dev_minor;
    uint64_t stx_mnt_id;
    uint32_t stx_dio_mem_align;
    uint32_t stx_dio_offset_align;
    uint64_t __spare3[12];
};

struct linux_dirent64 {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[];
};

struct linux_statfs {
    int64_t  f_type;
    int64_t  f_bsize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    int32_t  f_fsid[2];
    int64_t  f_namelen;
    int64_t  f_frsize;
    int64_t  f_flags;
    int64_t  f_spare[4];
};

struct vnode;
struct vfs_mount;

typedef struct vnode_ops {
    ssize_t (*read)(struct vnode *vn, void *buf, size_t len, off_t off);
    ssize_t (*write)(struct vnode *vn, const void *buf, size_t len, off_t off);
    int     (*lookup)(struct vnode *dir, const char *name, struct vnode **out);
    int     (*create)(struct vnode *dir, const char *name, mode_t mode, struct vnode **out);
    int     (*mkdir)(struct vnode *dir, const char *name, mode_t mode, struct vnode **out);
    int     (*unlink)(struct vnode *dir, const char *name, bool is_dir);
    int     (*link)(struct vnode *dir, const char *name, struct vnode *target);
    int     (*symlink)(struct vnode *dir, const char *name, const char *target);
    int     (*rename)(struct vnode *old_dir, const char *old_name,
                      struct vnode *new_dir, const char *new_name);
    int     (*rename_exchange)(struct vnode *old_dir, const char *old_name,
                               struct vnode *new_dir, const char *new_name);
    int     (*readdir)(struct vnode *dir, off_t *off, char *name_out, size_t name_max,
                       ino_t *ino_out, uint8_t *type_out);
    int     (*readlink)(struct vnode *vn, char *buf, size_t max_len);
    int     (*truncate)(struct vnode *vn, off_t new_size);
    int     (*stat)(struct vnode *vn, struct kstat *st);
    void    (*release)(struct vnode *vn);
} vnode_ops_t;

typedef struct vnode {
    ino_t             ino;
    mode_t            mode;
    uint32_t          nlink;
    uid_t             uid;
    gid_t             gid;
    dev_t             dev;
    dev_t             rdev;
    int64_t           size;
    int64_t           atime;
    int64_t           mtime;
    int64_t           ctime;
    uint32_t          refcount;
    uint8_t           fast_dev;    /* 0=none, 1=/dev/null, 2=/dev/zero (asm fast path) */
    uint8_t           unlink_dirty;/* +77 (1B): Non-zero => slow unlink path required */
    uint16_t          _vn_pad0;    /* +78 (2B): Always 0 (8B clean check at +72) */
    const vnode_ops_t *ops;
    struct vfs_mount  *mnt;             /* +88  (8B) */
    void              *fs_data;         /* +96  (8B) */
    struct file       *lease_file;      /* +104 (8B) */
    uint32_t           fs_flags;        /* +112 (4B): FS_IOC_GETFLAGS / FS_IOC_SETFLAGS */
    uint32_t           shared_map_pages;/* +116 (4B): Active entries in VMM shared-page cache */
    uint8_t            lease_state;     /* +120 (1B): 0=none(F_UNLCK), 1=F_RDLCK, 2=F_WRLCK */
    bool               ro_cached;       /* +121 (1B): Has/had pages inserted into RO page cache */
    bool               in_dcache;       /* +122 (1B): Has been inserted into VFS positive dcache */
    bool               tmpfs_shared_mapped; /* +123 (1B): Disables RO page cache once MAP_SHARED */
    bool               no_link;         /* +124 (1B): O_TMPFILE | O_EXCL: cannot be linked */
    uint8_t            _vn_pad[3];      /* +125 (3B): Always 0 (clean-vnode 8B test at +120) */
} vnode_t;

#define FILE_TYPE_VNODE    0
#define FILE_TYPE_PIPE     1
#define FILE_TYPE_SOCKET   2
#define FILE_TYPE_EPOLL    3
#define FILE_TYPE_EVENTFD  4
#define FILE_TYPE_TIMERFD  5
#define FILE_TYPE_SIGNALFD 6
#define FILE_TYPE_PIDFD    7
#define FILE_TYPE_MQUEUE   8
#define FILE_TYPE_INOTIFY  9
#define FILE_TYPE_PTY_MASTER 10
#define FILE_TYPE_PTY_SLAVE  11
#define FILE_TYPE_FSCTX      12
#define FILE_TYPE_MOUNTFD    13

/* Mount flags (Linux uapi/linux/mount.h) */
#define MS_RDONLY       1UL
#define MS_NOSUID       2UL
#define MS_NODEV        4UL
#define MS_NOEXEC       8UL
#define MS_SYNCHRONOUS  16UL
#define MS_REMOUNT      32UL
#define MS_MANDLOCK     64UL
#define MS_DIRSYNC      128UL
#define MS_NOSYMFOLLOW  256UL
#define MS_NOATIME      1024UL
#define MS_NODIRATIME   2048UL
#define MS_BIND         4096UL
#define MS_MOVE         8192UL
#define MS_REC          16384UL
#define MS_SILENT       32768UL
#define MS_PRIVATE      (1UL << 18)
#define MS_SLAVE        (1UL << 19)
#define MS_SHARED       (1UL << 20)
#define MS_RELATIME     (1UL << 21)
#define MS_STRICTATIME  (1UL << 24)

#define ST_VALID        0x20L
#define ST_RELATIME     0x1000L
#define ST_NOSYMFOLLOW  0x2000L

#define MNT_FORCE       1
#define MNT_DETACH      2
#define MNT_EXPIRE      4
#define UMOUNT_NOFOLLOW 8

struct proc;
#define PIPE_BUF_CAP 65536
#define PIPE_ZC_MAX_PAGES 256U

struct pipe_buf {
    uint8_t     *data;            /* +0  */
    size_t       cap;             /* +8  */
    size_t       head;            /* +16 */
    size_t       tail;            /* +24 */
    size_t       count;           /* +32 */
    uint32_t     readers;         /* +40 */
    uint32_t     writers;         /* +44 */
    uint32_t     zc_cnt;          /* +48 */
    uint32_t     _pipe_pad;       /* +52 */
    struct proc *fast_waiter;     /* +56: single fast-path sleeping reader */
    /* CoW page-loan zero-copy queue (always ordered strictly before data[]) */
    paddr_t     *zc_pages;
    uint32_t     zc_cap;
    uint32_t     zc_head;
    uint32_t     zc_tail;
    uint32_t     zc_head_off;
    uint32_t     zc_bytes;
    uint8_t      zc_dirty_streak;
    bool         zc_disabled;
    struct proc *fast_writer;     /* single fast-path sleeping writer */
};

typedef struct pipe_buf pipe_buf_t;
typedef struct ksocket  ksocket_t;
typedef struct kepoll   kepoll_t;
typedef struct kmqueue  kmqueue_t;
typedef struct kinotify kinotify_t;
typedef struct kpty     kpty_t;
typedef struct kfsctx   kfsctx_t;
typedef struct kmountfd kmountfd_t;

typedef struct file {
    uint32_t    type;           /* +0  (4B) */
    uint32_t    flags;          /* +4  (4B): O_* */
    uint32_t    refcount;       /* +8  (4B) */
    bool        is_memfd;       /* +12 (1B) */
    bool        pm_qos_dma_zero;/* +13 (1B) */
    uint8_t     _file_pad[2];   /* +14 (2B) */
    off_t       offset;         /* +16 (8B) */
    vnode_t    *vn;             /* +24 (8B) */
    pipe_buf_t *pipe;
    bool        pipe_is_write;
    ksocket_t  *sock;
    kepoll_t   *epoll;
    pid_t       pidfd_pid;
    uint64_t    pidfd_gen;
    kmqueue_t  *mqueue;
    kinotify_t *inotify;
    kpty_t     *pty;
    kfsctx_t   *fsctx;
    kmountfd_t *mountfd;
    uint64_t    eventfd_val;
    bool        eventfd_sem;
    uint64_t    timerfd_expire_ns;
    uint64_t    timerfd_interval_ns;
    int         timerfd_clockid;
    uint64_t    signalfd_mask;
    uint32_t    memfd_seals;
    uint32_t    mount_gen;
    uint64_t    mount_flags;
    char        path[MAX_PATH];
} file_t;

typedef struct fd_entry {
    file_t  *file;
    uint32_t fd_flags; /* FD_CLOEXEC */
} fd_entry_t;

#define FD_CLOEXEC 1

typedef struct fd_table {
    fd_entry_t entries[MAX_FD];
    uint64_t   vnode_mask[MAX_FD / 64]; /* Bitmask of open FILE_TYPE_VNODE fds for O(words) select */
    uint32_t   refcount;
    int        max_fd;        /* High-water mark: 1 + highest allocated fd index */
    int        first_free_fd; /* Hint for lowest potentially free fd slot */
} fd_table_t;

static inline void fdt_vnode_mask_set(fd_table_t *t, int fd, file_t *f) {
    uint64_t bit = 1ULL << (fd & 63);
    if (f && f->type == FILE_TYPE_VNODE)
        t->vnode_mask[fd >> 6] |= bit;
    else
        t->vnode_mask[fd >> 6] &= ~bit;
}

/* VFS API */
struct proc;
void        vfs_init(void);
int         vfs_mount(const char *target, const char *fstype, vnode_t *root_vn);
int         vfs_mount_ex(const char *source, const char *target, const char *fstype,
                         uint64_t flags, int loop_idx, vnode_t *root_vn);
int         vfs_remount(const char *target, uint64_t new_flags);
int         vfs_move_mount(const char *src_target, const char *dst_target);
int         vfs_path_mount_info(const char *path, char *target_out, size_t target_sz,
                                char *fstype_out, size_t fstype_sz, uint64_t *flags_out);
int         vfs_mount_setattr(const char *target, uint64_t clr_ms, uint64_t set_ms, bool recursive);
int         vfs_umount(const char *target);
int         vfs_umount_ex(const char *target, int flags);
void        vfs_mark_boot_mounts(void);
void        vfs_umount_dynamic_all(void);
size_t      vfs_dump_mounts(char *buf, size_t cap);
uint64_t    vfs_path_mount_flags(const char *path);
uint32_t    vfs_mount_gen(void);
extern uint32_t g_mount_gen;
void        vfs_dcache_invalidate(void);
void        vfs_fast_dir_invalidate(void);

#define VFS_DCACHE_PATH_MAX 128

typedef struct vfs_last_entry {
    uint32_t gen;                 /* +0   */
    uint16_t path_len;            /* +4   */
    bool     is_tmpfs_rw;         /* +6   */
    uint64_t mflags;              /* +8   */
    vnode_t *vn;                  /* +16  */
    char     path[VFS_DCACHE_PATH_MAX] __attribute__((aligned(8))); /* +24..+151 */
    void    *fast_dir_tn;         /* +152: non-NULL iff tmpfs rw, no immutable/append, no inotify/xattr */
    uint64_t prefix_w0;           /* +160: first 8B of path + '/' (zero-padded if <8B) */
    uint64_t prefix_tail;         /* +168: 8B at path + prefix_len - 8 (if prefix_len >= 8) */
    uint64_t prefix_mask;         /* +176: (1ULL << (prefix_len*8)) - 1 if <8B, else ~0ULL */
    uint16_t prefix_len;          /* +184: path_len + 1 (includes trailing '/') */
    uint16_t prefix_tail_off;     /* +186: prefix_len >= 8 ? prefix_len - 8 : 0 */
} vfs_last_entry_t;

extern vfs_last_entry_t g_last_dir;
extern uint32_t         g_dcache_gen;
void        vfs_dcache_put_dir(const char *path, size_t len, vnode_t *vn, uint64_t mflags);
int         vfs_path_mount_id(const char *path);
const char *vfs_path_fstype(const char *path);
bool        vfs_is_mounted_path(const char *path);
int         vfs_lookup_path(const char *cwd, const char *path, bool follow_last,
                            vnode_t **out_vn, char *resolved_path);
int         vfs_lookup_path_mflags(const char *cwd, const char *path, bool follow_last,
                                   vnode_t **out_vn, char *resolved_path, uint64_t *out_mflags);
int         vfs_lookup_path_ex(const char *cwd, const char *path, bool follow_last,
                               bool use_real_id, vnode_t **out_vn, char *resolved_path);
int         vfs_lookup_path_noexpire(const char *cwd, const char *path, bool follow_last,
                                     vnode_t **out_vn, char *resolved_path);
int         vfs_check_perm(vnode_t *vn, int want_rwx, bool use_real_id);
int         vfs_lookup_parent(const char *cwd, const char *path,
                              vnode_t **out_dir, char *leaf_name, char *resolved_dir);
int         vfs_lookup_parent_mflags(const char *cwd, const char *path,
                                     vnode_t **out_dir, char *leaf_name,
                                     char *resolved_dir, uint64_t *out_mflags);
int         vfs_lookup_parent_fast(struct proc *p, const char *path, size_t plen,
                                   vnode_t **out_dir, const char **out_leaf,
                                   size_t *out_leaf_len, uint32_t *out_leaf_hash,
                                   uint64_t *out_mflags);
int         vfs_lookup_parent_fast_rel(struct proc *p, const char *path, size_t plen,
                                       vnode_t **out_dir, const char **out_leaf,
                                       size_t *out_leaf_len, uint32_t *out_leaf_hash,
                                       uint64_t *out_mflags);
int         vfs_lookup_path_fast_noref(struct proc *p, const char *path, size_t plen,
                                       vnode_t **out_vn, uint64_t *out_mflags);
int         vfs_get_cwd_dir(struct proc *p, vnode_t **out_dir, uint64_t *out_mflags);
int         vfs_normalize_path(const char *cwd, const char *path, char *out, size_t out_sz);

void        vnode_ref(vnode_t *vn);
void        vnode_unref(vnode_t *vn);

extern file_t *g_file_free;
file_t     *file_alloc(void);
void        file_ref(file_t *f);
void        file_unref(file_t *f);
ssize_t     file_read(file_t *f, void *buf, size_t len);
ssize_t     file_write(file_t *f, const void *buf, size_t len);
ssize_t     file_ext4_read_user(file_t *f, vaddr_t ubuf, size_t len);
ssize_t     file_ext4_write_user(file_t *f, vaddr_t ubuf, size_t len);
ssize_t     file_ext4_readv2_user(file_t *f, vaddr_t u0, size_t l0, vaddr_t u1, size_t l1);
ssize_t     file_ext4_writev2_user(file_t *f, vaddr_t u0, size_t l0, vaddr_t u1, size_t l1);
ssize_t     file_tmpfs_read_user(file_t *f, vaddr_t ubuf, size_t len);
ssize_t     file_tmpfs_write_user(file_t *f, vaddr_t ubuf, size_t len);

fd_table_t *fd_table_create(void);
fd_table_t *fd_table_clone(fd_table_t *src);
void        fd_table_ref(fd_table_t *t);
void        fd_table_unref(fd_table_t *t);
int         fd_alloc(fd_table_t *t, file_t *f, uint32_t fd_flags, int min_fd);
file_t     *fd_get(fd_table_t *t, int fd);
int         fd_close(fd_table_t *t, int fd);
int         fd_close_vnode_fast(fd_table_t *t, int fd);
void        fd_close_cloexec(fd_table_t *t);

/* Pipes */
int         pipe_create(file_t **rfile, file_t **wfile, uint32_t flags);
bool        pipe_can_read(pipe_buf_t *p);
bool        pipe_can_write(pipe_buf_t *p);
size_t      pipe_count(pipe_buf_t *p);
size_t      pipe_get_cap(pipe_buf_t *p);
int         pipe_set_cap(pipe_buf_t *p, size_t new_cap);
uint32_t    pipe_poll_mask(file_t *f);
ssize_t     pipe_peek(file_t *f, void *buf, size_t len);
ssize_t     pipe_read_user(file_t *f, vaddr_t ubuf, size_t len);
ssize_t     pipe_write_user(file_t *f, vaddr_t ubuf, size_t len);
ssize_t     pipe_read_fast(struct proc *cur, file_t *f, vaddr_t ubuf, size_t len);
ssize_t     pipe_write_fast(struct proc *cur, file_t *f, vaddr_t ubuf, size_t len);

/* Epoll / EventFD / TimerFD / SignalFD / Mount API helpers */
void        epoll_free(kepoll_t *ep);
void        fsctx_close(kfsctx_t *ctx);
void        mountfd_close(kmountfd_t *mf);
ssize_t     eventfd_read(file_t *f, void *buf, size_t len);
ssize_t     eventfd_write(file_t *f, const void *buf, size_t len);
ssize_t     timerfd_read(file_t *f, void *buf, size_t len);
ssize_t     signalfd_read(file_t *f, void *buf, size_t len);

/* POSIX, OFD & BSD advisory file locks (fcntl / flock) */
extern int  g_flock_count;
void        flock_release_posix(pid_t tgid, dev_t dev, ino_t ino);
void        flock_release_ofd(file_t *f);
void        flock_release_pid(pid_t tgid);

/* Built-in filesystems */
vnode_t    *devfs_create_root(void);
bool        vnode_is_devfs(vnode_t *vn);
bool        devfs_is_loop_ctl(vnode_t *vn);
int         devfs_loop_index(vnode_t *vn);
bool        devfs_is_ptmx(vnode_t *vn);
int         devfs_pts_index(vnode_t *vn);
int64_t     loop_ioctl(vnode_t *vn, uint32_t req, uint64_t arg);
vnode_t    *loop_get_mount_root(int idx, const char *fstype);
uint64_t    loop_dev_size(int idx);
bool        loop_is_bound(int idx);
bool        loop_is_readonly(int idx);
void        loop_set_mounted(int idx, bool mounted);
void        loop_on_umount(int idx);
void        loop_cleanup_all(void);
int         pty_open_master(uint32_t open_flags, file_t **out_file);
int         pty_open_slave(int idx, uint32_t open_flags, file_t **out_file);
ssize_t     pty_read(file_t *f, void *buf, size_t len);
ssize_t     pty_write(file_t *f, const void *buf, size_t len);
void        pty_close(file_t *f);
uint32_t    pty_poll_mask(file_t *f);
void       *pty_wait_chan(file_t *f);
int32_t     pty_fionread(file_t *f);
int64_t     pty_ioctl(file_t *f, uint32_t req, uint64_t arg);
int         pty_stat(file_t *f, struct kstat *st);
void        pty_cleanup_all(void);

vnode_t    *procfs_create_root(void);
pid_t       procfs_vnode_pid(vnode_t *vn);
uint64_t    procfs_vnode_pid_gen(vnode_t *vn);
bool        procfs_is_magic_ns(vnode_t *vn);
vnode_t    *procfs_magic_fd_vnode(vnode_t *vn);
/* Tmpfs layout & fast-path structures (shared with sys_fs.c and asm leaf unlink) */
#define TMPFS_INLINE_MAX    128U
#define TMPFS_DIRECT_PAGES  4U
#define TMPFS_DIR_HT_SIZE   4096U
#define TMPFS_DIR_HT_MASK   (TMPFS_DIR_HT_SIZE - 1U)
#define TMPFS_DIR_HT_THRESH 16U
#define TMPFS_L1_ENTRIES    256U
#define TMPFS_L2_ENTRIES    256U
#define TMPFS_L3_ENTRIES    256U
#define TMPFS_L2_SPAN       ((uint64_t)TMPFS_L2_ENTRIES * TMPFS_L3_ENTRIES)
#define TMPFS_MAX_PAGES     ((uint64_t)TMPFS_L1_ENTRIES * TMPFS_L2_ENTRIES * TMPFS_L3_ENTRIES)
#define TMPFS_MAX_SIZE      ((uint64_t)TMPFS_MAX_PAGES * PAGE_SIZE)

typedef struct tmpfs_dirent {
    uint32_t             hash;      /* +0  (4B) */
    uint16_t             name_len;  /* +4  (2B) */
    uint64_t             name_w0;   /* +8  (8B): Zero-padded first <=8 bytes of name */
    vnode_t             *vn;        /* +16 (8B) */
    struct tmpfs_dirent *next;      /* +24 (8B) */
    struct tmpfs_dirent *prev;      /* +32 (8B) */
    struct tmpfs_dirent *hnext;     /* +40 (8B) */
    char                 name[MAX_NAME + 1]; /* +48 (256B) */
} tmpfs_dirent_t;

typedef struct tmpfs_node {
    paddr_t       ***l1;            /* +0  (8B): [L1][L2][L3] sparse 3-level page tree */
    uint64_t         alloc_pages;   /* +8  (8B) */
    tmpfs_dirent_t  *children;      /* +16 (8B): Also intrusive freelist link when on g_tmpfs_obj_free */
    tmpfs_dirent_t **dir_ht;        /* +24 (8B): Lazily allocated O(1) dirent hash table */
    vnode_t         *parent;        /* +32 (8B) */
    uint32_t         dir_cnt;       /* +40 (4B) */
    bool             uses_pages;    /* +44 (1B) */
    paddr_t          direct_pages[TMPFS_DIRECT_PAGES]; /* +48 (32B) */
    uint8_t          inline_buf[TMPFS_INLINE_MAX];     /* +80 (128B) */
} tmpfs_node_t;

typedef struct tmpfs_obj {
    vnode_t      vn;                /* +0   (128B) */
    tmpfs_node_t tn;                /* +128 (208B) */
} tmpfs_obj_t;

static inline uint32_t tmpfs_hash_w0(uint64_t w0) {
    uint64_t x = ((w0 ^ (w0 >> 32)) * 0x27D4EB2DULL) >> 20;
    return (uint32_t)(x ^ (x >> 8));
}

static inline uint32_t tmpfs_hash_bytes(const char *s, size_t n) {
    if (__builtin_expect(n <= 8, 1)) {
        uint64_t w0 = 0;
        if (n > 0) __builtin_memcpy(&w0, s, n);
        return tmpfs_hash_w0(w0);
    }
    uint32_t h = 2166136261U;
    for (size_t i = 0; i < n; i++) {
        h ^= (uint8_t)s[i];
        h *= 16777619U;
    }
    return h;
}

extern tmpfs_dirent_t *g_tmpfs_de_free;
extern tmpfs_obj_t    *g_tmpfs_obj_free;
extern ino_t           g_tmpfs_next_ino;
extern const vnode_ops_t g_tmpfs_ops;
vnode_t    *tmpfs_create_root(void);
vnode_t    *tmpfs_create_root_dev(dev_t dev);
vnode_t    *tmpfs_create_unlinked(mode_t mode);
static inline bool vnode_is_tmpfs(vnode_t *vn) {
    return vn && vn->ops == &g_tmpfs_ops;
}
ssize_t     tmpfs_read_user(vnode_t *vn, vaddr_t ubuf, size_t len, off_t off);
ssize_t     tmpfs_write_user(vnode_t *vn, vaddr_t ubuf, size_t len, off_t off);
int         tmpfs_open_or_create(vnode_t *dir, const char *name, size_t nlen,
                                 uint32_t leaf_hash, mode_t mode, uid_t uid, gid_t gid,
                                 bool excl, bool *created_out, vnode_t **out);
int         tmpfs_open_or_create_w0(vnode_t *dir, const char *name, size_t nlen,
                                    uint32_t leaf_hash, uint64_t name_w0, mode_t mode,
                                    uid_t uid, gid_t gid, bool excl, bool *created_out,
                                    vnode_t **out);
int         tmpfs_unlink_fast(vnode_t *dir, const char *name, size_t nlen, uint32_t leaf_hash);
int         tmpfs_unlink_fast_w0(vnode_t *dir, const char *name, size_t nlen,
                                 uint32_t leaf_hash, uint64_t name_w0);
void        tmpfs_fill_statx(vnode_t *vn, struct linux_statx *sx);
paddr_t     tmpfs_get_backing_page(vnode_t *vn, uint64_t pgoff, bool alloc);
size_t      tmpfs_get_backing_pages_batch(vnode_t *vn, uint64_t pgoff, size_t max_n, paddr_t *out);
vnode_t    *runtimefs_create_locale_root(void);
vnode_t    *runtimefs_create_etc_root(void);
vnode_t    *runtimefs_create_bin_root(const char *busybox_path);
int         runtimefs_lookup_libgcc(vnode_t **out_vn);
int         runtimefs_lookup_sched_compat(vnode_t **out_vn);

#endif /* ASTRA_FS_H */
