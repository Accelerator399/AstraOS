#include "fs.h"
#include "mm.h"
#include "proc.h"
#include "arch.h"
#include "console.h"
#include "string.h"
#include "errno.h"

/*
 * /dev Device Filesystem (devfs) + Loop Block Devices + Unix98 PTYs
 * Provides:
 *   /dev/null, /dev/zero, /dev/full, /dev/urandom, /dev/random,
 *   /dev/console, /dev/tty, /dev/rtc, /dev/rtc0, /dev/vda2, /dev/cpu_dma_latency,
 *   /dev/loop-control, /dev/loop0..7, /dev/ptmx, /dev/pts/0..15
 */

#define MAX_LOOP_DEVS 8
#define MAX_PTYS      32
#define PTY_BUF_CAP   4096

/* Loop ioctls (Linux uapi/linux/loop.h) */
#define LOOP_SET_FD         0x4c00U
#define LOOP_CLR_FD         0x4c01U
#define LOOP_SET_STATUS     0x4c02U
#define LOOP_GET_STATUS     0x4c03U
#define LOOP_SET_STATUS64   0x4c04U
#define LOOP_GET_STATUS64   0x4c05U
#define LOOP_CHANGE_FD      0x4c06U
#define LOOP_SET_CAPACITY   0x4c07U
#define LOOP_SET_DIRECT_IO  0x4c08U
#define LOOP_SET_BLOCK_SIZE 0x4c09U
#define LOOP_CONFIGURE      0x4c0aU

#define LOOP_CTL_ADD        0x4c80U
#define LOOP_CTL_REMOVE     0x4c81U
#define LOOP_CTL_GET_FREE   0x4c82U

#define LO_FLAGS_READ_ONLY  1U
#define LO_FLAGS_AUTOCLEAR  4U
#define LO_FLAGS_PARTSCAN   8U
#define LO_FLAGS_DIRECT_IO  16U

/* Block ioctls (Linux uapi/linux/fs.h) */
#define BLKROSET            0x125dU
#define BLKROGET            0x125eU
#define BLKGETSIZE          0x1260U
#define BLKFLSBUF           0x1261U
#define BLKSSZGET           0x1268U
#define BLKBSZGET           0x80081270U
#define BLKBSZSET           0x40081271U
#define BLKGETSIZE64        0x80081272U

/* PTY / TTY ioctls (asm-generic/ioctls.h) */
#define TCGETS              0x5401U
#define TCSETS              0x5402U
#define TCSETSW             0x5403U
#define TCSETSF             0x5404U
#define TCGETA              0x5405U
#define TCSETA              0x5406U
#define TCSETAW             0x5407U
#define TCSETAF             0x5408U
#define TCSBRK              0x5409U
#define TCXONC              0x540aU
#define TCFLSH              0x540bU
#define TIOCSCTTY           0x540eU
#define TIOCGPGRP           0x540fU
#define TIOCSPGRP           0x5410U
#define TIOCGWINSZ          0x5413U
#define TIOCSWINSZ          0x5414U
#define FIONREAD            0x541bU
#define TIOCPKT             0x5420U
#define FIONBIO             0x5421U
#define TIOCNOTTY           0x5422U
#define TIOCSETD            0x5423U
#define TIOCGETD            0x5424U
#define TCSBRKP             0x5425U
#define TIOCGSID            0x5429U
#define TIOCVHANGUP         0x5437U
#define TIOCGPTN            0x80045430U
#define TIOCSPTLCK          0x40045431U
#define TIOCGPTLCK          0x80045439U
#define TIOCGPTPEER         0x5441U

/* termios flags (Linux generic) */
#define T_ICRNL             0000400U
#define T_IXON              0002000U
#define T_OPOST             0000001U
#define T_ONLCR             0000004U
#define T_ISIG              0000001U
#define T_ICANON            0000002U
#define T_ECHO              0000010U
#define T_ECHOE             0000020U
#define T_ECHOK             0000040U
#define T_CREAD             0000200U
#define T_CS8               0000060U
#define T_B38400            0000017U

#define V_INTR   0
#define V_QUIT   1
#define V_ERASE  2
#define V_KILL   3
#define V_EOF    4
#define V_TIME   5
#define V_MIN    6
#define V_START  8
#define V_STOP   9
#define V_SUSP   10
#define V_EOL    11

struct linux_loop_info {
    int32_t  lo_number;
    uint32_t lo_device;
    uint64_t lo_inode;
    uint32_t lo_rdevice;
    int32_t  lo_offset;
    int32_t  lo_encrypt_type;
    int32_t  lo_encrypt_key_size;
    int32_t  lo_flags;
    char     lo_name[64];
    uint8_t  lo_encrypt_key[32];
    uint32_t _pad_align;
    uint64_t lo_init[2];
    char     reserved[4];
    uint32_t _pad_end;
};

struct linux_loop_info64 {
    uint64_t lo_device;
    uint64_t lo_inode;
    uint64_t lo_rdevice;
    uint64_t lo_offset;
    uint64_t lo_sizelimit;
    uint32_t lo_number;
    uint32_t lo_encrypt_type;
    uint32_t lo_encrypt_key_size;
    uint32_t lo_flags;
    uint8_t  lo_file_name[64];
    uint8_t  lo_crypt_name[64];
    uint8_t  lo_encrypt_key[32];
    uint64_t lo_init[2];
};

struct linux_loop_config {
    uint32_t fd;
    uint32_t block_size;
    struct linux_loop_info64 info;
    uint64_t __reserved[8];
};

struct linux_termios {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_cflag;
    uint32_t c_lflag;
    uint8_t  c_line;
    uint8_t  c_cc[19];
};

struct linux_winsize {
    uint16_t ws_row;
    uint16_t ws_col;
    uint16_t ws_xpixel;
    uint16_t ws_ypixel;
};

/* ==================== Loop Device State ==================== */

typedef struct loop_dev {
    bool     present;      /* /dev/loopN node exists */
    bool     bound;        /* backing file attached */
    bool     mounted;      /* currently mounted in VFS */
    file_t  *backing;      /* held reference to backing file */
    uint64_t offset;
    uint64_t sizelimit;
    uint32_t block_size;
    uint32_t flags;        /* LO_FLAGS_* */
    uint32_t encrypt_type;
    uint32_t encrypt_key_size;
    uint8_t  file_name[64];
    uint8_t  crypt_name[64];
    uint8_t  encrypt_key[32];
    uint64_t init[2];
    bool     blk_ro;       /* BLKROSET */
    vnode_t *fs_root;      /* persistent tmpfs root for mount/remount on this loop */
    char     fs_fstype[32];
} loop_dev_t;

static loop_dev_t g_loops[MAX_LOOP_DEVS];
static bool g_loops_inited = false;
static dev_t g_next_loop_dev = 0x20;

static void loop_ensure_init(void) {
    if (g_loops_inited) return;
    memset(g_loops, 0, sizeof(g_loops));
    for (int i = 0; i < MAX_LOOP_DEVS; i++) {
        g_loops[i].present = true;
        g_loops[i].block_size = 512;
    }
    g_loops_inited = true;
}

static uint64_t loop_effective_size(const loop_dev_t *ld) {
    if (!ld || !ld->bound || !ld->backing || !ld->backing->vn) return 0;
    uint64_t fsz = (ld->backing->vn->size > 0) ? (uint64_t)ld->backing->vn->size : 0;
    if (ld->offset >= fsz) return 0;
    uint64_t avail = fsz - ld->offset;
    if (ld->sizelimit > 0 && ld->sizelimit < avail) avail = ld->sizelimit;
    return avail & ~511ULL;
}

static void loop_detach_internal(int idx) {
    if (idx < 0 || idx >= MAX_LOOP_DEVS) return;
    loop_dev_t *ld = &g_loops[idx];
    if (ld->backing) {
        file_unref(ld->backing);
        ld->backing = NULL;
    }
    if (ld->fs_root) {
        vnode_unref(ld->fs_root);
        ld->fs_root = NULL;
    }
    ld->bound = false;
    ld->mounted = false;
    ld->offset = 0;
    ld->sizelimit = 0;
    ld->block_size = 512;
    ld->flags = 0;
    ld->encrypt_type = 0;
    ld->encrypt_key_size = 0;
    ld->blk_ro = false;
    memset(ld->file_name, 0, sizeof(ld->file_name));
    memset(ld->crypt_name, 0, sizeof(ld->crypt_name));
    memset(ld->encrypt_key, 0, sizeof(ld->encrypt_key));
    ld->init[0] = ld->init[1] = 0;
    ld->fs_fstype[0] = '\0';
}

void loop_cleanup_all(void) {
    loop_ensure_init();
    for (int i = 0; i < MAX_LOOP_DEVS; i++) {
        loop_detach_internal(i);
        g_loops[i].present = true;
    }
}

uint64_t loop_dev_size(int idx) {
    loop_ensure_init();
    if (idx < 0 || idx >= MAX_LOOP_DEVS) return 0;
    return loop_effective_size(&g_loops[idx]);
}

bool loop_is_bound(int idx) {
    loop_ensure_init();
    if (idx < 0 || idx >= MAX_LOOP_DEVS) return false;
    return g_loops[idx].bound;
}

bool loop_is_readonly(int idx) {
    loop_ensure_init();
    if (idx < 0 || idx >= MAX_LOOP_DEVS) return false;
    return (g_loops[idx].flags & LO_FLAGS_READ_ONLY) != 0 || g_loops[idx].blk_ro;
}

void loop_set_mounted(int idx, bool mounted) {
    loop_ensure_init();
    if (idx < 0 || idx >= MAX_LOOP_DEVS) return;
    g_loops[idx].mounted = mounted;
}

void loop_on_umount(int idx) {
    loop_ensure_init();
    if (idx < 0 || idx >= MAX_LOOP_DEVS) return;
    g_loops[idx].mounted = false;
    if (g_loops[idx].flags & LO_FLAGS_AUTOCLEAR) {
        loop_detach_internal(idx);
    }
}

vnode_t *loop_get_mount_root(int idx, const char *fstype) {
    loop_ensure_init();
    if (idx < 0 || idx >= MAX_LOOP_DEVS) return NULL;
    loop_dev_t *ld = &g_loops[idx];
    if (!ld->bound) return NULL;
    if (!ld->fs_root) {
        ld->fs_root = tmpfs_create_root_dev(g_next_loop_dev++);
        if (!ld->fs_root) return NULL;
        strncpy(ld->fs_fstype, fstype ? fstype : "ext2", sizeof(ld->fs_fstype) - 1);
    }
    vnode_ref(ld->fs_root);
    return ld->fs_root;
}

static bool valid_loop_block_size(uint32_t bs) {
    if (bs < 512 || bs > PAGE_SIZE) return false;
    return (bs & (bs - 1)) == 0;
}

static int loop_attach_fd(int idx, int backing_fd, const struct linux_loop_info64 *info, uint32_t block_size) {
    loop_ensure_init();
    if (idx < 0 || idx >= MAX_LOOP_DEVS) return -ENXIO;
    loop_dev_t *ld = &g_loops[idx];
    if (ld->bound) return -EBUSY;

    proc_t *cur = proc_current();
    file_t *bf = cur ? fd_get(cur->fdt, backing_fd) : NULL;
    if (!bf) return -EBADF;
    if (bf->type != FILE_TYPE_VNODE || !bf->vn || (!S_ISREG(bf->vn->mode) && !S_ISBLK(bf->vn->mode))) {
        return -EINVAL;
    }
    if (block_size != 0 && !valid_loop_block_size(block_size)) {
        return -EINVAL;
    }

    uint32_t bflags = 0;
    if ((bf->flags & O_ACCMODE) == O_RDONLY) {
        bflags |= LO_FLAGS_READ_ONLY;
    }

    if (info) {
        if (info->lo_encrypt_type != 0) return -EINVAL;
        if (info->lo_flags & ~(LO_FLAGS_READ_ONLY | LO_FLAGS_AUTOCLEAR | LO_FLAGS_PARTSCAN | LO_FLAGS_DIRECT_IO)) {
            /* Mask to supported flags just like Linux */
        }
        bflags |= (info->lo_flags & (LO_FLAGS_READ_ONLY | LO_FLAGS_AUTOCLEAR | LO_FLAGS_PARTSCAN | LO_FLAGS_DIRECT_IO));
    }

    ld->backing = bf;
    file_ref(bf);
    ld->bound = true;
    ld->mounted = false;
    ld->block_size = block_size ? block_size : 512;
    ld->offset = info ? info->lo_offset : 0;
    ld->sizelimit = info ? info->lo_sizelimit : 0;
    ld->flags = bflags;
    ld->encrypt_type = 0;
    ld->encrypt_key_size = 0;
    ld->blk_ro = (bflags & LO_FLAGS_READ_ONLY) != 0;
    memset(ld->file_name, 0, sizeof(ld->file_name));
    memset(ld->crypt_name, 0, sizeof(ld->crypt_name));
    memset(ld->encrypt_key, 0, sizeof(ld->encrypt_key));
    ld->init[0] = info ? info->lo_init[0] : 0;
    ld->init[1] = info ? info->lo_init[1] : 0;
    if (info && info->lo_file_name[0]) {
        memcpy(ld->file_name, info->lo_file_name, sizeof(ld->file_name));
        ld->file_name[63] = '\0';
    } else if (bf->path[0]) {
        strncpy((char *)ld->file_name, bf->path, sizeof(ld->file_name) - 1);
    }
    if (info) {
        memcpy(ld->crypt_name, info->lo_crypt_name, sizeof(ld->crypt_name));
        ld->crypt_name[63] = '\0';
    }
    if (ld->fs_root) {
        vnode_unref(ld->fs_root);
        ld->fs_root = NULL;
    }
    return 0;
}

static void loop_fill_info64(int idx, struct linux_loop_info64 *out) {
    loop_dev_t *ld = &g_loops[idx];
    memset(out, 0, sizeof(*out));
    if (ld->backing && ld->backing->vn) {
        out->lo_device = ld->backing->vn->dev;
        out->lo_inode  = ld->backing->vn->ino;
        out->lo_rdevice = ld->backing->vn->rdev;
    }
    out->lo_offset = ld->offset;
    out->lo_sizelimit = ld->sizelimit;
    out->lo_number = (uint32_t)idx;
    out->lo_encrypt_type = ld->encrypt_type;
    out->lo_encrypt_key_size = ld->encrypt_key_size;
    out->lo_flags = ld->flags;
    memcpy(out->lo_file_name, ld->file_name, sizeof(out->lo_file_name));
    memcpy(out->lo_crypt_name, ld->crypt_name, sizeof(out->lo_crypt_name));
    memcpy(out->lo_encrypt_key, ld->encrypt_key, sizeof(out->lo_encrypt_key));
    out->lo_init[0] = ld->init[0];
    out->lo_init[1] = ld->init[1];
}

static int loop_apply_status64(int idx, const struct linux_loop_info64 *in) {
    loop_dev_t *ld = &g_loops[idx];
    if (!ld->bound) return -ENXIO;
    if (in->lo_encrypt_type != 0) return -EINVAL;
    /* Cannot clear LO_FLAGS_READ_ONLY if backing fd is O_RDONLY */
    uint32_t new_flags = in->lo_flags & (LO_FLAGS_READ_ONLY | LO_FLAGS_AUTOCLEAR | LO_FLAGS_PARTSCAN | LO_FLAGS_DIRECT_IO);
    if (ld->backing && (ld->backing->flags & O_ACCMODE) == O_RDONLY) {
        new_flags |= LO_FLAGS_READ_ONLY;
    }
    /* Linux preserves LO_FLAGS_READ_ONLY set at attach time via SET_STATUS */
    if (ld->flags & LO_FLAGS_READ_ONLY) new_flags |= LO_FLAGS_READ_ONLY;
    ld->offset = in->lo_offset;
    ld->sizelimit = in->lo_sizelimit;
    ld->flags = new_flags;
    ld->encrypt_type = 0;
    ld->encrypt_key_size = 0;
    if (in->lo_file_name[0]) {
        memcpy(ld->file_name, in->lo_file_name, sizeof(ld->file_name));
        ld->file_name[63] = '\0';
    }
    memcpy(ld->crypt_name, in->lo_crypt_name, sizeof(ld->crypt_name));
    ld->crypt_name[63] = '\0';
    ld->init[0] = in->lo_init[0];
    ld->init[1] = in->lo_init[1];
    return 0;
}

static ssize_t loop_dev_read(int idx, void *buf, size_t len, off_t off) {
    loop_ensure_init();
    if (idx < 0 || idx >= MAX_LOOP_DEVS) return -ENXIO;
    loop_dev_t *ld = &g_loops[idx];
    if (!ld->bound || !ld->backing || !ld->backing->vn || !ld->backing->vn->ops->read) return 0;
    uint64_t eff = loop_effective_size(ld);
    if (off < 0 || (uint64_t)off >= eff) return 0;
    size_t n = MIN(len, (size_t)(eff - (uint64_t)off));
    return ld->backing->vn->ops->read(ld->backing->vn, buf, n, (off_t)(ld->offset + (uint64_t)off));
}

static ssize_t loop_dev_write(int idx, const void *buf, size_t len, off_t off) {
    loop_ensure_init();
    if (idx < 0 || idx >= MAX_LOOP_DEVS) return -ENXIO;
    loop_dev_t *ld = &g_loops[idx];
    if (!ld->bound || !ld->backing || !ld->backing->vn || !ld->backing->vn->ops->write) return -ENOSPC;
    if ((ld->flags & LO_FLAGS_READ_ONLY) || ld->blk_ro) return -EPERM;
    uint64_t eff = loop_effective_size(ld);
    if (off < 0 || (uint64_t)off >= eff) return -ENOSPC;
    size_t n = MIN(len, (size_t)(eff - (uint64_t)off));
    ssize_t w = ld->backing->vn->ops->write(ld->backing->vn, buf, n, (off_t)(ld->offset + (uint64_t)off));
    if (w > 0 && off < 65536 && ld->fs_root && !ld->mounted) {
        /* Raw superblock write (e.g. mkfs/dd) resets cached filesystem view */
        vnode_unref(ld->fs_root);
        ld->fs_root = NULL;
    }
    return w;
}

/* ==================== Unix98 PTY Subsystem ==================== */

typedef struct pty_ring {
    uint8_t data[PTY_BUF_CAP];
    size_t  head;
    size_t  tail;
    size_t  count;
} pty_ring_t;

struct kpty {
    bool                 used;
    int                  index;
    bool                 locked;
    bool                 master_open;
    uint32_t             slave_opens;
    bool                 hungup;
    bool                 pkt_mode;
    pid_t                pgrp;
    pid_t                sid;
    int                  ldisc;
    struct linux_termios termios;
    struct linux_winsize winsize;
    pty_ring_t           m2s; /* master -> slave input */
    pty_ring_t           s2m; /* slave -> master output */
    uint8_t              canon_buf[PTY_BUF_CAP];
    size_t               canon_len;
};

static struct kpty g_ptys[MAX_PTYS];

static void ring_reset(pty_ring_t *r) {
    r->head = r->tail = r->count = 0;
}

static bool ring_push(pty_ring_t *r, uint8_t b) {
    if (r->count >= PTY_BUF_CAP) return false;
    r->data[r->tail] = b;
    r->tail = (r->tail + 1) % PTY_BUF_CAP;
    r->count++;
    return true;
}

static size_t ring_pop(pty_ring_t *r, uint8_t *dst, size_t max_n) {
    size_t n = MIN(max_n, r->count);
    for (size_t i = 0; i < n; i++) {
        dst[i] = r->data[r->head];
        r->head = (r->head + 1) % PTY_BUF_CAP;
    }
    r->count -= n;
    return n;
}

static void pty_init_defaults(struct kpty *pt) {
    memset(&pt->termios, 0, sizeof(pt->termios));
    pt->termios.c_iflag = T_ICRNL | T_IXON;
    pt->termios.c_oflag = T_OPOST | T_ONLCR;
    pt->termios.c_cflag = T_B38400 | T_CS8 | T_CREAD;
    pt->termios.c_lflag = T_ISIG | T_ICANON | T_ECHO | T_ECHOE | T_ECHOK;
    pt->termios.c_cc[V_INTR]  = 0x03; /* ^C */
    pt->termios.c_cc[V_QUIT]  = 0x1c; /* ^\ */
    pt->termios.c_cc[V_ERASE] = 0x7f; /* DEL */
    pt->termios.c_cc[V_KILL]  = 0x15; /* ^U */
    pt->termios.c_cc[V_EOF]   = 0x04; /* ^D */
    pt->termios.c_cc[V_TIME]  = 0;
    pt->termios.c_cc[V_MIN]   = 1;
    pt->termios.c_cc[V_START] = 0x11; /* ^Q */
    pt->termios.c_cc[V_STOP]  = 0x13; /* ^S */
    pt->termios.c_cc[V_SUSP]  = 0x1a; /* ^Z */
    pt->termios.c_cc[V_EOL]   = 0;
    pt->winsize.ws_row = 24;
    pt->winsize.ws_col = 80;
    pt->winsize.ws_xpixel = 0;
    pt->winsize.ws_ypixel = 0;
    pt->ldisc = 0; /* N_TTY */
}

void pty_cleanup_all(void) {
    memset(g_ptys, 0, sizeof(g_ptys));
}

static void pty_signal_pgrp(pid_t pgrp, int sig) {
    if (pgrp <= 0) return;
    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i].state != PROC_UNUSED && g_procs[i].state != PROC_ZOMBIE &&
            g_procs[i].pgid == pgrp && g_procs[i].pid == g_procs[i].tgid) {
            proc_send_signal(&g_procs[i], sig);
        }
    }
}

int pty_open_master(uint32_t open_flags, file_t **out_file) {
    int slot = -1;
    for (int i = 0; i < MAX_PTYS; i++) {
        if (!g_ptys[i].used) { slot = i; break; }
    }
    if (slot < 0) return -ENOSPC;

    struct kpty *pt = &g_ptys[slot];
    memset(pt, 0, sizeof(*pt));
    pt->used = true;
    pt->index = slot;
    pt->locked = true; /* Linux starts PTY slaves locked until unlockpt() */
    pt->master_open = true;
    pt->slave_opens = 0;
    pty_init_defaults(pt);

    file_t *f = file_alloc();
    if (!f) { pt->used = false; return -ENOMEM; }
    f->type = FILE_TYPE_PTY_MASTER;
    f->flags = open_flags & ~(O_CREAT | O_EXCL | O_TRUNC | O_CLOEXEC);
    f->pty = pt;
    strcpy(f->path, "/dev/ptmx");
    *out_file = f;
    return 0;
}

int pty_open_slave(int idx, uint32_t open_flags, file_t **out_file) {
    if (idx < 0 || idx >= MAX_PTYS) return -ENOENT;
    struct kpty *pt = &g_ptys[idx];
    if (!pt->used || !pt->master_open) return -ENOENT;
    if (pt->locked) return -EIO;
    if (pt->hungup) return -EIO;

    file_t *f = file_alloc();
    if (!f) return -ENOMEM;
    f->type = FILE_TYPE_PTY_SLAVE;
    f->flags = open_flags & ~(O_CREAT | O_EXCL | O_TRUNC | O_CLOEXEC);
    f->pty = pt;
    pt->slave_opens++;
    ksnprintf(f->path, sizeof(f->path), "/dev/pts/%d", idx);

    proc_t *cur = proc_current();
    if (cur && !(open_flags & O_NOCTTY) && !cur->has_ctty && pt->sid == 0 && cur->pid == cur->sid) {
        pt->sid = cur->sid;
        pt->pgrp = cur->pgid;
        cur->has_ctty = true;
    }
    *out_file = f;
    return 0;
}

static void pty_maybe_free(struct kpty *pt) {
    if (!pt) return;
    if (!pt->master_open && pt->slave_opens == 0) {
        pt->used = false;
    }
}

void pty_close(file_t *f) {
    if (!f || !f->pty) return;
    struct kpty *pt = f->pty;
    if (f->type == FILE_TYPE_PTY_MASTER) {
        pt->master_open = false;
        pt->hungup = true;
        if (pt->pgrp > 0) pty_signal_pgrp(pt->pgrp, SIGHUP);
        sched_wake(pt);
    } else if (f->type == FILE_TYPE_PTY_SLAVE) {
        if (pt->slave_opens > 0) pt->slave_opens--;
        sched_wake(pt);
    }
    f->pty = NULL;
    pty_maybe_free(pt);
}

static void pty_flush_canon(struct kpty *pt) {
    for (size_t i = 0; i < pt->canon_len; i++) {
        ring_push(&pt->m2s, pt->canon_buf[i]);
    }
    pt->canon_len = 0;
}

static void pty_output_byte(struct kpty *pt, uint8_t b) {
    if ((pt->termios.c_oflag & T_OPOST) && (pt->termios.c_oflag & T_ONLCR) && b == '\n') {
        ring_push(&pt->s2m, '\r');
    }
    ring_push(&pt->s2m, b);
}

ssize_t pty_read(file_t *f, void *buf, size_t len) {
    if (!f || !f->pty) return -EBADF;
    if ((f->flags & O_ACCMODE) == O_WRONLY) return -EBADF;
    if (len == 0) return 0;
    struct kpty *pt = f->pty;

    if (f->type == FILE_TYPE_PTY_MASTER) {
        while (pt->s2m.count == 0) {
            if (pt->hungup || pt->slave_opens == 0) return -EIO;
            if (f->flags & O_NONBLOCK) return -EAGAIN;
            if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
            sched_sleep(pt, 0);
        }
        uint8_t *dst = (uint8_t *)buf;
        size_t off = 0;
        if (pt->pkt_mode && len > 0) {
            dst[0] = 0; /* TIOCPKT_DATA */
            off = 1;
            if (len == 1) return 1;
        }
        size_t n = ring_pop(&pt->s2m, dst + off, len - off);
        sched_wake(pt);
        return (ssize_t)(n + off);
    } else {
        /* Slave reading from master */
        while (pt->m2s.count == 0) {
            if (pt->hungup || !pt->master_open) return 0; /* EOF on slave when master closes */
            if (f->flags & O_NONBLOCK) return -EAGAIN;
            if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
            sched_sleep(pt, 0);
        }
        size_t n = 0;
        if (pt->termios.c_lflag & T_ICANON) {
            /* Return up to first newline or EOF marker */
            uint8_t *dst = (uint8_t *)buf;
            while (n < len && pt->m2s.count > 0) {
                uint8_t ch = 0;
                ring_pop(&pt->m2s, &ch, 1);
                if (ch == pt->termios.c_cc[V_EOF] && pt->termios.c_cc[V_EOF] != 0) {
                    break;
                }
                dst[n++] = ch;
                if (ch == '\n' || (pt->termios.c_cc[V_EOL] && ch == pt->termios.c_cc[V_EOL])) {
                    break;
                }
            }
        } else {
            n = ring_pop(&pt->m2s, (uint8_t *)buf, len);
        }
        sched_wake(pt);
        return (ssize_t)n;
    }
}

ssize_t pty_write(file_t *f, const void *buf, size_t len) {
    if (!f || !f->pty) return -EBADF;
    if ((f->flags & O_ACCMODE) == O_RDONLY) return -EBADF;
    if (len == 0) return 0;
    struct kpty *pt = f->pty;
    const uint8_t *src = (const uint8_t *)buf;

    if (f->type == FILE_TYPE_PTY_MASTER) {
        if (pt->hungup) return -EIO;
        size_t written = 0;
        while (written < len) {
            if (pt->m2s.count >= PTY_BUF_CAP) {
                if (written > 0) break;
                if (f->flags & O_NONBLOCK) return -EAGAIN;
                if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
                sched_sleep(pt, 0);
                continue;
            }
            uint8_t ch = src[written++];
            if ((pt->termios.c_iflag & T_ICRNL) && ch == '\r') ch = '\n';

            if (pt->termios.c_lflag & T_ISIG) {
                if (pt->termios.c_cc[V_INTR] && ch == pt->termios.c_cc[V_INTR]) {
                    pty_signal_pgrp(pt->pgrp, SIGINT);
                    pt->canon_len = 0;
                    continue;
                }
                if (pt->termios.c_cc[V_QUIT] && ch == pt->termios.c_cc[V_QUIT]) {
                    pty_signal_pgrp(pt->pgrp, SIGQUIT);
                    pt->canon_len = 0;
                    continue;
                }
                if (pt->termios.c_cc[V_SUSP] && ch == pt->termios.c_cc[V_SUSP]) {
                    pty_signal_pgrp(pt->pgrp, SIGTSTP);
                    continue;
                }
            }

            if (pt->termios.c_lflag & T_ICANON) {
                if (pt->termios.c_cc[V_ERASE] && ch == pt->termios.c_cc[V_ERASE]) {
                    if (pt->canon_len > 0) pt->canon_len--;
                    continue;
                }
                if (pt->termios.c_cc[V_KILL] && ch == pt->termios.c_cc[V_KILL]) {
                    pt->canon_len = 0;
                    continue;
                }
                if (pt->termios.c_cc[V_EOF] && ch == pt->termios.c_cc[V_EOF]) {
                    if (pt->canon_len > 0) {
                        pty_flush_canon(pt);
                    } else {
                        ring_push(&pt->m2s, ch);
                    }
                    continue;
                }
                if (pt->canon_len < sizeof(pt->canon_buf)) {
                    pt->canon_buf[pt->canon_len++] = ch;
                }
                if (pt->termios.c_lflag & T_ECHO) {
                    pty_output_byte(pt, ch);
                }
                if (ch == '\n' || (pt->termios.c_cc[V_EOL] && ch == pt->termios.c_cc[V_EOL]) ||
                    pt->canon_len >= sizeof(pt->canon_buf)) {
                    pty_flush_canon(pt);
                }
            } else {
                if (pt->termios.c_lflag & T_ECHO) {
                    pty_output_byte(pt, ch);
                }
                ring_push(&pt->m2s, ch);
            }
        }
        sched_wake(pt);
        return (ssize_t)written;
    } else {
        /* Slave writing to master */
        if (pt->hungup || !pt->master_open) return -EIO;
        size_t written = 0;
        while (written < len) {
            if (pt->s2m.count + 2 > PTY_BUF_CAP) {
                if (written > 0) break;
                if (f->flags & O_NONBLOCK) return -EAGAIN;
                if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
                sched_sleep(pt, 0);
                continue;
            }
            pty_output_byte(pt, src[written++]);
        }
        sched_wake(pt);
        return (ssize_t)written;
    }
}

uint32_t pty_poll_mask(file_t *f) {
    if (!f || !f->pty) return 0x0010U; /* POLLHUP */
    struct kpty *pt = f->pty;
    uint32_t m = 0;
    if (f->type == FILE_TYPE_PTY_MASTER) {
        if (pt->s2m.count > 0) m |= 0x0001U; /* POLLIN */
        if (pt->m2s.count < PTY_BUF_CAP && !pt->hungup) m |= 0x0004U; /* POLLOUT */
        if (pt->hungup || (pt->slave_opens == 0 && !pt->locked)) m |= 0x0010U; /* POLLHUP */
    } else {
        if (pt->m2s.count > 0) m |= 0x0001U; /* POLLIN */
        if (pt->s2m.count < PTY_BUF_CAP && !pt->hungup && pt->master_open) m |= 0x0004U; /* POLLOUT */
        if (pt->hungup || !pt->master_open) m |= 0x0010U; /* POLLHUP */
    }
    return m;
}

void *pty_wait_chan(file_t *f) {
    return (f && f->pty) ? (void *)f->pty : (void *)f;
}

int32_t pty_fionread(file_t *f) {
    if (!f || !f->pty) return 0;
    struct kpty *pt = f->pty;
    return (f->type == FILE_TYPE_PTY_MASTER) ? (int32_t)pt->s2m.count : (int32_t)pt->m2s.count;
}

int pty_stat(file_t *f, struct kstat *st) {
    if (!f || !f->pty || !st) return -EBADF;
    memset(st, 0, sizeof(*st));
    st->st_dev = 2;
    st->st_nlink = 1;
    st->st_blksize = 4096;
    if (f->type == FILE_TYPE_PTY_MASTER) {
        st->st_ino = 500 + (ino_t)f->pty->index;
        st->st_mode = S_IFCHR | 0666;
        st->st_rdev = (5ULL << 8) | 2;
    } else {
        st->st_ino = 600 + (ino_t)f->pty->index;
        st->st_mode = S_IFCHR | 0620;
        st->st_rdev = (136ULL << 8) | (uint64_t)f->pty->index;
    }
    return 0;
}

int64_t pty_ioctl(file_t *f, uint32_t req, uint64_t arg) {
    if (!f || !f->pty) return -EBADF;
    struct kpty *pt = f->pty;
    proc_t *cur = proc_current();

    switch (req) {
    case TCGETS:
        if (!arg) return -EFAULT;
        return copy_to_user(arg, &pt->termios, sizeof(pt->termios));

    case TCSETS:
    case TCSETSW:
    case TCSETSF: {
        if (!arg) return -EFAULT;
        struct linux_termios nt;
        int rc = copy_from_user(&nt, arg, sizeof(nt));
        if (rc < 0) return rc;
        bool was_canon = (pt->termios.c_lflag & T_ICANON) != 0;
        bool now_canon = (nt.c_lflag & T_ICANON) != 0;
        pt->termios = nt;
        if (was_canon && !now_canon && pt->canon_len > 0) {
            pty_flush_canon(pt);
        }
        if (req == TCSETSF) {
            ring_reset(&pt->m2s);
            pt->canon_len = 0;
        }
        sched_wake(pt);
        return 0;
    }

    case TCGETA: {
        if (!arg) return -EFAULT;
        struct linux_termio {
            uint16_t c_iflag;
            uint16_t c_oflag;
            uint16_t c_cflag;
            uint16_t c_lflag;
            uint8_t  c_line;
            uint8_t  c_cc[8];
        } tio;
        memset(&tio, 0, sizeof(tio));
        tio.c_iflag = (uint16_t)pt->termios.c_iflag;
        tio.c_oflag = (uint16_t)pt->termios.c_oflag;
        tio.c_cflag = (uint16_t)pt->termios.c_cflag;
        tio.c_lflag = (uint16_t)pt->termios.c_lflag;
        tio.c_line  = pt->termios.c_line;
        memcpy(tio.c_cc, pt->termios.c_cc, 8);
        return copy_to_user(arg, &tio, sizeof(tio));
    }

    case TCSETA:
    case TCSETAW:
    case TCSETAF: {
        if (!arg) return -EFAULT;
        struct linux_termio {
            uint16_t c_iflag;
            uint16_t c_oflag;
            uint16_t c_cflag;
            uint16_t c_lflag;
            uint8_t  c_line;
            uint8_t  c_cc[8];
        } tio;
        int rc = copy_from_user(&tio, arg, sizeof(tio));
        if (rc < 0) return rc;
        bool was_canon = (pt->termios.c_lflag & T_ICANON) != 0;
        pt->termios.c_iflag = (pt->termios.c_iflag & ~0xFFFFU) | tio.c_iflag;
        pt->termios.c_oflag = (pt->termios.c_oflag & ~0xFFFFU) | tio.c_oflag;
        pt->termios.c_cflag = (pt->termios.c_cflag & ~0xFFFFU) | tio.c_cflag;
        pt->termios.c_lflag = (pt->termios.c_lflag & ~0xFFFFU) | tio.c_lflag;
        pt->termios.c_line  = tio.c_line;
        memcpy(pt->termios.c_cc, tio.c_cc, 8);
        bool now_canon = (pt->termios.c_lflag & T_ICANON) != 0;
        if (was_canon && !now_canon && pt->canon_len > 0) {
            pty_flush_canon(pt);
        }
        if (req == TCSETAF) {
            ring_reset(&pt->m2s);
            pt->canon_len = 0;
        }
        sched_wake(pt);
        return 0;
    }

    case TCSBRK:
    case TCSBRKP:
        return 0;

    case TIOCGWINSZ:
        if (!arg) return -EFAULT;
        return copy_to_user(arg, &pt->winsize, sizeof(pt->winsize));

    case TIOCSWINSZ: {
        if (!arg) return -EFAULT;
        struct linux_winsize ws;
        int rc = copy_from_user(&ws, arg, sizeof(ws));
        if (rc < 0) return rc;
        pt->winsize = ws;
        return 0;
    }

    case TIOCGPTN: {
        if (f->type != FILE_TYPE_PTY_MASTER) return -ENOTTY;
        if (!arg) return -EFAULT;
        uint32_t n = (uint32_t)pt->index;
        return copy_to_user(arg, &n, sizeof(n));
    }

    case TIOCSPTLCK: {
        if (f->type != FILE_TYPE_PTY_MASTER) return -ENOTTY;
        if (!arg) return -EFAULT;
        int32_t lck = 0;
        int rc = copy_from_user(&lck, arg, sizeof(lck));
        if (rc < 0) return rc;
        pt->locked = (lck != 0);
        return 0;
    }

    case TIOCGPTLCK: {
        if (f->type != FILE_TYPE_PTY_MASTER) return -ENOTTY;
        if (!arg) return -EFAULT;
        int32_t lck = pt->locked ? 1 : 0;
        return copy_to_user(arg, &lck, sizeof(lck));
    }

    case TIOCGPTPEER: {
        if (f->type != FILE_TYPE_PTY_MASTER) return -ENOTTY;
        if (!cur) return -EINVAL;
        uint32_t oflags = (uint32_t)arg;
        bool was_locked = pt->locked;
        pt->locked = false;
        file_t *sf = NULL;
        int rc = pty_open_slave(pt->index, oflags, &sf);
        pt->locked = was_locked;
        if (rc < 0) return rc;
        int fd = fd_alloc(cur->fdt, sf, (oflags & O_CLOEXEC) ? FD_CLOEXEC : 0, 0);
        if (fd < 0) { file_unref(sf); return fd; }
        return fd;
    }

    case TIOCGPGRP: {
        if (!arg) return -EFAULT;
        pid_t pg = pt->pgrp ? pt->pgrp : (cur ? cur->pgid : 0);
        return copy_to_user(arg, &pg, sizeof(pg));
    }

    case TIOCSPGRP: {
        if (!arg) return -EFAULT;
        pid_t pg = 0;
        int rc = copy_from_user(&pg, arg, sizeof(pg));
        if (rc < 0) return rc;
        if (pg <= 0) return -EINVAL;
        pt->pgrp = pg;
        return 0;
    }

    case TIOCGSID: {
        if (!arg) return -EFAULT;
        pid_t sid = pt->sid ? pt->sid : (cur ? cur->sid : 0);
        if (sid <= 0) return -ENOTTY;
        return copy_to_user(arg, &sid, sizeof(sid));
    }

    case TIOCSCTTY: {
        if (cur) {
            pt->sid = cur->sid;
            pt->pgrp = cur->pgid;
            cur->has_ctty = true;
        }
        return 0;
    }

    case TIOCNOTTY:
        if (cur && pt->sid == cur->sid) {
            pt->sid = 0;
            pt->pgrp = 0;
            cur->has_ctty = false;
        }
        return 0;

    case TIOCPKT: {
        if (f->type != FILE_TYPE_PTY_MASTER) return -ENOTTY;
        if (!arg) return -EFAULT;
        int32_t en = 0;
        int rc = copy_from_user(&en, arg, sizeof(en));
        if (rc < 0) return rc;
        pt->pkt_mode = (en != 0);
        return 0;
    }

    case FIONREAD: {
        if (!arg) return -EFAULT;
        int32_t avail = pty_fionread(f);
        return copy_to_user(arg, &avail, sizeof(avail));
    }

    case FIONBIO: {
        if (!arg) return -EFAULT;
        int32_t nb = 0;
        int rc = copy_from_user(&nb, arg, sizeof(nb));
        if (rc < 0) return rc;
        if (nb) f->flags |= O_NONBLOCK;
        else    f->flags &= ~O_NONBLOCK;
        return 0;
    }

    case TCFLSH: {
        int q = (int)arg;
        if (q == 0 || q == 2) { ring_reset(&pt->m2s); pt->canon_len = 0; }
        if (q == 1 || q == 2) { ring_reset(&pt->s2m); }
        sched_wake(pt);
        return 0;
    }

    case TCXONC:
        return 0;

    case TIOCGETD: {
        if (!arg) return -EFAULT;
        int32_t ld = pt->ldisc;
        return copy_to_user(arg, &ld, sizeof(ld));
    }

    case TIOCSETD: {
        if (!arg) return -EFAULT;
        int32_t ld = 0;
        int rc = copy_from_user(&ld, arg, sizeof(ld));
        if (rc < 0) return rc;
        if (ld != 0) return -EINVAL; /* Only N_TTY (0) line discipline is built-in */
        pt->ldisc = ld;
        return 0;
    }

    case TIOCVHANGUP:
        pt->hungup = true;
        if (pt->pgrp > 0) pty_signal_pgrp(pt->pgrp, SIGHUP);
        sched_wake(pt);
        return 0;

    default:
        return -ENOTTY;
    }
}

/* ==================== devfs Vnode Implementation ==================== */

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
    DEV_LOOP_CTL,
    DEV_PTMX,
    DEV_PTS_DIR,
    DEV_LOOP_BASE = 64,       /* 64..71 => loop0..loop7 */
    DEV_PTS_BASE  = 128,      /* 128..143 => /dev/pts/0..15 */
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
    { "ptmx",            DEV_PTMX,            S_IFCHR | 0666, (5ULL << 8) | 2 },
    { "pts",             DEV_PTS_DIR,         S_IFDIR | 0755, 0 },
    { "rtc",             DEV_RTC,             S_IFCHR | 0644, (254ULL << 8) | 0 },
    { "rtc0",            DEV_RTC,             S_IFCHR | 0644, (254ULL << 8) | 0 },
    { "vda2",            DEV_VDA2,            S_IFBLK | 0660, (253ULL << 8) | 2 },
    { "cpu_dma_latency", DEV_CPU_DMA_LATENCY, S_IFCHR | 0666, (10ULL << 8) | 59 },
    { "loop-control",    DEV_LOOP_CTL,        S_IFCHR | 0660, (10ULL << 8) | 237 },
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
    vn->fast_dev = (kind == DEV_NULL) ? 1 : (kind == DEV_ZERO) ? 2 : 0;
    vn->ops = &devfs_ops;
    vn->fs_data = (void *)(uintptr_t)kind;
    return vn;
}

bool devfs_is_loop_ctl(vnode_t *vn) {
    return vn && vn->ops == &devfs_ops &&
           (enum dev_kind)(uintptr_t)vn->fs_data == DEV_LOOP_CTL;
}

int devfs_loop_index(vnode_t *vn) {
    if (!vn || vn->ops != &devfs_ops) return -1;
    uintptr_t k = (uintptr_t)vn->fs_data;
    if (k >= DEV_LOOP_BASE && k < DEV_LOOP_BASE + MAX_LOOP_DEVS) {
        return (int)(k - DEV_LOOP_BASE);
    }
    return -1;
}

bool devfs_is_ptmx(vnode_t *vn) {
    return vn && vn->ops == &devfs_ops &&
           (enum dev_kind)(uintptr_t)vn->fs_data == DEV_PTMX;
}

int devfs_pts_index(vnode_t *vn) {
    if (!vn || vn->ops != &devfs_ops) return -1;
    uintptr_t k = (uintptr_t)vn->fs_data;
    if (k >= DEV_PTS_BASE && k < DEV_PTS_BASE + MAX_PTYS) {
        return (int)(k - DEV_PTS_BASE);
    }
    return -1;
}

int64_t loop_ioctl(vnode_t *vn, uint32_t req, uint64_t arg) {
    loop_ensure_init();

    if (devfs_is_loop_ctl(vn)) {
        switch (req) {
        case LOOP_CTL_GET_FREE:
            for (int i = 0; i < MAX_LOOP_DEVS; i++) {
                if (g_loops[i].present && !g_loops[i].bound) return i;
            }
            for (int i = 0; i < MAX_LOOP_DEVS; i++) {
                if (!g_loops[i].present) {
                    g_loops[i].present = true;
                    g_loops[i].block_size = 512;
                    return i;
                }
            }
            return -ENOSPC;

        case LOOP_CTL_ADD: {
            int idx = (int)(int64_t)arg;
            if (idx < 0 || idx >= MAX_LOOP_DEVS) return -EINVAL;
            if (g_loops[idx].present) return -EEXIST;
            g_loops[idx].present = true;
            g_loops[idx].block_size = 512;
            return idx;
        }

        case LOOP_CTL_REMOVE: {
            int idx = (int)(int64_t)arg;
            if (idx < 0 || idx >= MAX_LOOP_DEVS) return -EINVAL;
            if (!g_loops[idx].present) return -ENODEV;
            if (g_loops[idx].bound || g_loops[idx].mounted) return -EBUSY;
            g_loops[idx].present = false;
            return 0;
        }

        default:
            return -EINVAL;
        }
    }

    int idx = devfs_loop_index(vn);
    if (idx < 0) return -ENOTTY;
    loop_dev_t *ld = &g_loops[idx];

    switch (req) {
    case LOOP_SET_FD:
        return loop_attach_fd(idx, (int)(int64_t)arg, NULL, 512);

    case LOOP_CLR_FD:
        if (!ld->bound) return -ENXIO;
        if (ld->mounted) {
            ld->flags |= LO_FLAGS_AUTOCLEAR;
            return 0;
        }
        loop_detach_internal(idx);
        return 0;

    case LOOP_CONFIGURE: {
        if (!arg) return -EFAULT;
        struct linux_loop_config cfg;
        int rc = copy_from_user(&cfg, arg, sizeof(cfg));
        if (rc < 0) return rc;
        for (int i = 0; i < 8; i++) {
            if (cfg.__reserved[i] != 0) return -EINVAL;
        }
        return loop_attach_fd(idx, (int)cfg.fd, &cfg.info, cfg.block_size);
    }

    case LOOP_GET_STATUS64: {
        if (!ld->bound) return -ENXIO;
        if (!arg) return -EFAULT;
        struct linux_loop_info64 st;
        loop_fill_info64(idx, &st);
        return copy_to_user(arg, &st, sizeof(st));
    }

    case LOOP_SET_STATUS64: {
        if (!ld->bound) return -ENXIO;
        if (!arg) return -EFAULT;
        struct linux_loop_info64 st;
        int rc = copy_from_user(&st, arg, sizeof(st));
        if (rc < 0) return rc;
        return loop_apply_status64(idx, &st);
    }

    case LOOP_GET_STATUS: {
        if (!ld->bound) return -ENXIO;
        if (!arg) return -EFAULT;
        struct linux_loop_info64 st64;
        loop_fill_info64(idx, &st64);
        struct linux_loop_info st;
        memset(&st, 0, sizeof(st));
        st.lo_number = (int32_t)st64.lo_number;
        st.lo_device = (uint32_t)st64.lo_device;
        st.lo_inode  = st64.lo_inode;
        st.lo_rdevice = (uint32_t)st64.lo_rdevice;
        st.lo_offset = (int32_t)st64.lo_offset;
        st.lo_encrypt_type = (int32_t)st64.lo_encrypt_type;
        st.lo_encrypt_key_size = (int32_t)st64.lo_encrypt_key_size;
        st.lo_flags = (int32_t)st64.lo_flags;
        memcpy(st.lo_name, st64.lo_file_name, 64);
        memcpy(st.lo_encrypt_key, st64.lo_encrypt_key, 32);
        st.lo_init[0] = st64.lo_init[0];
        st.lo_init[1] = st64.lo_init[1];
        return copy_to_user(arg, &st, sizeof(st));
    }

    case LOOP_SET_STATUS: {
        if (!ld->bound) return -ENXIO;
        if (!arg) return -EFAULT;
        struct linux_loop_info st;
        int rc = copy_from_user(&st, arg, sizeof(st));
        if (rc < 0) return rc;
        struct linux_loop_info64 st64;
        loop_fill_info64(idx, &st64);
        st64.lo_offset = (uint64_t)(uint32_t)st.lo_offset;
        st64.lo_flags = (uint32_t)st.lo_flags;
        st64.lo_encrypt_type = (uint32_t)st.lo_encrypt_type;
        st64.lo_encrypt_key_size = (uint32_t)st.lo_encrypt_key_size;
        memcpy(st64.lo_file_name, st.lo_name, 64);
        st64.lo_init[0] = st.lo_init[0];
        st64.lo_init[1] = st.lo_init[1];
        return loop_apply_status64(idx, &st64);
    }

    case LOOP_CHANGE_FD: {
        if (!ld->bound) return -ENXIO;
        if (!(ld->flags & LO_FLAGS_READ_ONLY)) return -EINVAL;
        proc_t *cur = proc_current();
        file_t *nf = cur ? fd_get(cur->fdt, (int)(int64_t)arg) : NULL;
        if (!nf) return -EBADF;
        if (nf->type != FILE_TYPE_VNODE || !nf->vn || !S_ISREG(nf->vn->mode)) return -EINVAL;
        if (nf->vn->size != ld->backing->vn->size) return -EINVAL;
        file_ref(nf);
        file_unref(ld->backing);
        ld->backing = nf;
        return 0;
    }

    case LOOP_SET_CAPACITY:
        if (!ld->bound) return -ENXIO;
        return 0;

    case LOOP_SET_DIRECT_IO:
        if (!ld->bound) return -ENXIO;
        if (arg) ld->flags |= LO_FLAGS_DIRECT_IO;
        else     ld->flags &= ~LO_FLAGS_DIRECT_IO;
        return 0;

    case LOOP_SET_BLOCK_SIZE: {
        if (!ld->bound) return -ENXIO;
        uint32_t bs = (uint32_t)arg;
        if (!valid_loop_block_size(bs)) return -EINVAL;
        ld->block_size = bs;
        return 0;
    }

    case BLKGETSIZE64: {
        if (!arg) return -EFAULT;
        uint64_t sz = loop_effective_size(ld);
        return copy_to_user(arg, &sz, sizeof(sz));
    }

    case BLKGETSIZE: {
        if (!arg) return -EFAULT;
        uint64_t sectors = loop_effective_size(ld) / 512ULL;
        return copy_to_user(arg, &sectors, sizeof(sectors));
    }

    case BLKSSZGET: {
        if (!arg) return -EFAULT;
        int32_t bs = (int32_t)(ld->block_size ? ld->block_size : 512);
        return copy_to_user(arg, &bs, sizeof(bs));
    }

    case BLKBSZGET: {
        if (!arg) return -EFAULT;
        int32_t bs = (int32_t)(ld->block_size ? ld->block_size : 4096);
        return copy_to_user(arg, &bs, sizeof(bs));
    }

    case BLKBSZSET: {
        if (!arg) return -EFAULT;
        int32_t bs = 0;
        int rc = copy_from_user(&bs, arg, sizeof(bs));
        if (rc < 0) return rc;
        if (!valid_loop_block_size((uint32_t)bs)) return -EINVAL;
        ld->block_size = (uint32_t)bs;
        return 0;
    }

    case BLKROGET: {
        if (!arg) return -EFAULT;
        int32_t ro = loop_is_readonly(idx) ? 1 : 0;
        return copy_to_user(arg, &ro, sizeof(ro));
    }

    case BLKROSET: {
        if (!arg) return -EFAULT;
        int32_t ro = 0;
        int rc = copy_from_user(&ro, arg, sizeof(ro));
        if (rc < 0) return rc;
        ld->blk_ro = (ro != 0);
        return 0;
    }

    case BLKFLSBUF:
        return 0;

    default:
        return -ENOTTY;
    }
}

static ssize_t devfs_read(vnode_t *vn, void *buf, size_t len, off_t off) {
    uintptr_t k = (uintptr_t)vn->fs_data;
    if (k >= DEV_LOOP_BASE && k < DEV_LOOP_BASE + MAX_LOOP_DEVS) {
        return loop_dev_read((int)(k - DEV_LOOP_BASE), buf, len, off);
    }
    switch ((enum dev_kind)k) {
    case DEV_NULL:
        return 0;
    case DEV_ZERO:
    case DEV_FULL:
        memset(buf, 0, len);
        return (ssize_t)len;
    case DEV_CPU_DMA_LATENCY: {
        int32_t val = sched_pm_qos_is_zero() ? 0 : 2000000000;
        size_t n = MIN(len, sizeof(val));
        memcpy(buf, &val, n);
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
    uintptr_t k = (uintptr_t)vn->fs_data;
    if (k >= DEV_LOOP_BASE && k < DEV_LOOP_BASE + MAX_LOOP_DEVS) {
        return loop_dev_write((int)(k - DEV_LOOP_BASE), buf, len, off);
    }
    switch ((enum dev_kind)k) {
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

static int parse_nonneg_int(const char *s) {
    if (!s || !s[0]) return -1;
    int v = 0;
    for (int i = 0; s[i]; i++) {
        if (s[i] < '0' || s[i] > '9') return -1;
        v = v * 10 + (s[i] - '0');
        if (v > 1000) return -1;
    }
    return v;
}

static int devfs_lookup(vnode_t *dir, const char *name, vnode_t **out) {
    loop_ensure_init();
    enum dev_kind dk = (enum dev_kind)(uintptr_t)dir->fs_data;

    if (strcmp(name, ".") == 0) {
        vnode_ref(dir);
        *out = dir;
        return 0;
    }
    if (strcmp(name, "..") == 0) {
        if (dk == DEV_PTS_DIR) {
            *out = dev_make_vnode(DEV_ROOT, S_IFDIR | 0755, 0, 1);
            return *out ? 0 : -ENOMEM;
        }
        vnode_ref(dir);
        *out = dir;
        return 0;
    }

    if (dk == DEV_PTS_DIR) {
        if (strcmp(name, "ptmx") == 0) {
            *out = dev_make_vnode(DEV_PTMX, S_IFCHR | 0666, (5ULL << 8) | 2, 199);
            return *out ? 0 : -ENOMEM;
        }
        int idx = parse_nonneg_int(name);
        if (idx >= 0 && idx < MAX_PTYS && g_ptys[idx].used) {
            *out = dev_make_vnode((enum dev_kind)(DEV_PTS_BASE + idx),
                                  S_IFCHR | 0620, (136ULL << 8) | (uint64_t)idx,
                                  600 + (ino_t)idx);
            return *out ? 0 : -ENOMEM;
        }
        return -ENOENT;
    }

    if (dk != DEV_ROOT) return -ENOTDIR;

    for (size_t i = 0; i < ARRAY_SIZE(dev_entries); i++) {
        if (strcmp(name, dev_entries[i].name) == 0) {
            *out = dev_make_vnode(dev_entries[i].kind, dev_entries[i].mode,
                                  dev_entries[i].rdev, 100 + i);
            return *out ? 0 : -ENOMEM;
        }
    }

    if (strncmp(name, "loop", 4) == 0) {
        int idx = parse_nonneg_int(name + 4);
        if (idx >= 0 && idx < MAX_LOOP_DEVS && g_loops[idx].present) {
            *out = dev_make_vnode((enum dev_kind)(DEV_LOOP_BASE + idx),
                                  S_IFBLK | 0660, (7ULL << 8) | (uint64_t)idx,
                                  300 + (ino_t)idx);
            return *out ? 0 : -ENOMEM;
        }
    }

    return -ENOENT;
}

static int devfs_readdir(vnode_t *dir, off_t *off, char *name_out, size_t name_max,
                         ino_t *ino_out, uint8_t *type_out) {
    loop_ensure_init();
    enum dev_kind dk = (enum dev_kind)(uintptr_t)dir->fs_data;
    size_t idx = (size_t)*off;
    if (idx == 0) {
        strncpy(name_out, ".", name_max);
        *ino_out = dir->ino; *type_out = DT_DIR; *off = 1; return 1;
    }
    if (idx == 1) {
        strncpy(name_out, "..", name_max);
        *ino_out = 1; *type_out = DT_DIR; *off = 2; return 1;
    }

    if (dk == DEV_PTS_DIR) {
        size_t pos = 2;
        for (int i = 0; i < MAX_PTYS; i++) {
            if (!g_ptys[i].used) continue;
            if (pos == idx) {
                ksnprintf(name_out, name_max, "%d", i);
                *ino_out = 600 + (ino_t)i;
                *type_out = DT_CHR;
                *off = (off_t)(idx + 1);
                return 1;
            }
            pos++;
        }
        return 0;
    }

    size_t di = idx - 2;
    if (di < ARRAY_SIZE(dev_entries)) {
        strncpy(name_out, dev_entries[di].name, name_max - 1);
        name_out[name_max - 1] = '\0';
        *ino_out = 100 + di;
        if (S_ISDIR(dev_entries[di].mode)) *type_out = DT_DIR;
        else if (S_ISBLK(dev_entries[di].mode)) *type_out = DT_BLK;
        else *type_out = DT_CHR;
        *off = (off_t)(idx + 1);
        return 1;
    }

    size_t li = di - ARRAY_SIZE(dev_entries);
    size_t cur = 0;
    for (int i = 0; i < MAX_LOOP_DEVS; i++) {
        if (!g_loops[i].present) continue;
        if (cur == li) {
            ksnprintf(name_out, name_max, "loop%d", i);
            *ino_out = 300 + (ino_t)i;
            *type_out = DT_BLK;
            *off = (off_t)(idx + 1);
            return 1;
        }
        cur++;
    }
    return 0;
}

static int devfs_stat(vnode_t *vn, struct kstat *st) {
    memset(st, 0, sizeof(*st));
    st->st_dev = vn->dev;
    st->st_ino = vn->ino;
    st->st_mode = vn->mode;
    st->st_nlink = vn->nlink;
    st->st_rdev = vn->rdev;
    st->st_blksize = 4096;
    int lidx = devfs_loop_index(vn);
    if (lidx >= 0) {
        st->st_size = (int64_t)loop_effective_size(&g_loops[lidx]);
        st->st_blocks = (st->st_size + 511) / 512;
    }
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

bool vnode_is_devfs(vnode_t *vn) {
    return vn && vn->ops == &devfs_ops;
}

vnode_t *devfs_create_root(void) {
    loop_ensure_init();
    return dev_make_vnode(DEV_ROOT, S_IFDIR | 0755, 0, 1);
}
