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

/* ==================== POSIX & OFD Advisory File Locks ==================== */

#define F_RDLCK      0
#define F_WRLCK      1
#define F_UNLCK      2
#define F_GETLK      5
#define F_SETLK      6
#define F_SETLKW     7
#define F_OFD_GETLK  36
#define F_OFD_SETLK  37
#define F_OFD_SETLKW 38
#define F_SETLEASE   1024
#define F_GETLEASE   1025
#define F_SETPIPE_SZ 1031
#define F_GETPIPE_SZ 1032
#define F_ADD_SEALS  1033
#define F_GET_SEALS  1034

#define F_SEAL_SEAL         0x0001U
#define F_SEAL_SHRINK       0x0002U
#define F_SEAL_GROW         0x0004U
#define F_SEAL_WRITE        0x0008U
#define F_SEAL_FUTURE_WRITE 0x0010U

#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8

struct linux_flock {
    int16_t l_type;
    int16_t l_whence;
    int32_t _pad0;
    int64_t l_start;
    int64_t l_len;
    int32_t l_pid;
    int32_t _pad1;
};
_Static_assert(sizeof(struct linux_flock) == 32, "linux_flock must be 32 bytes");

#define MAX_FLOCKS    256
#define FLOCK_END_INF ((int64_t)0x7FFFFFFFFFFFFFFFLL)

typedef struct flock_rec {
    bool    used;
    bool    is_ofd;
    bool    is_bsd;
    dev_t   dev;
    ino_t   ino;
    pid_t   owner_tgid;
    file_t *owner_file;
    int16_t type;
    int64_t start;
    int64_t end;
} flock_rec_t;

static flock_rec_t g_flocks[MAX_FLOCKS];
int                g_flock_count = 0;
static pid_t       g_flock_blocked_on[MAX_PROCS];
static int         g_flock_wait_chan;

static bool flock_same_owner(const flock_rec_t *r, bool is_ofd, bool is_bsd, pid_t tgid, file_t *f) {
    if (r->is_bsd != is_bsd || r->is_ofd != is_ofd) return false;
    return (is_ofd || is_bsd) ? (r->owner_file == f) : (r->owner_tgid == tgid);
}

static bool flock_conflicts(const flock_rec_t *r, bool is_ofd, bool is_bsd, pid_t tgid, file_t *f,
                            dev_t dev, ino_t ino, int16_t type, int64_t start, int64_t end) {
    if (!r->used || r->dev != dev || r->ino != ino) return false;
    if (r->is_bsd != is_bsd) return false;
    if (flock_same_owner(r, is_ofd, is_bsd, tgid, f)) return false;
    if (r->end < start || end < r->start) return false;
    if (type == F_RDLCK && r->type == F_RDLCK) return false;
    return true;
}

static int flock_alloc_slot(void) {
    for (int i = 0; i < MAX_FLOCKS; i++) {
        if (!g_flocks[i].used) return i;
    }
    return -1;
}

static int flock_clear_range(bool is_ofd, bool is_bsd, pid_t tgid, file_t *f,
                             dev_t dev, ino_t ino, int64_t start, int64_t end) {
    if (g_flock_count == 0) return 0;
    for (int i = 0; i < MAX_FLOCKS; i++) {
        flock_rec_t *r = &g_flocks[i];
        if (!r->used || r->dev != dev || r->ino != ino) continue;
        if (!flock_same_owner(r, is_ofd, is_bsd, tgid, f)) continue;
        if (r->end < start || end < r->start) continue;

        if (r->start >= start && r->end <= end) {
            r->used = false;
            g_flock_count--;
        } else if (r->start < start && r->end > end) {
            int slot = flock_alloc_slot();
            if (slot < 0) return -ENOLCK;
            g_flocks[slot] = *r;
            g_flocks[slot].start = end + 1;
            g_flock_count++;
            r->end = start - 1;
        } else if (r->start >= start) {
            r->start = end + 1;
        } else {
            r->end = start - 1;
        }
    }
    return 0;
}

static bool flock_would_deadlock(pid_t self_tgid, pid_t blocker_tgid) {
    pid_t cur = blocker_tgid;
    for (int hop = 0; hop < 64 && cur > 0; hop++) {
        if (cur == self_tgid) return true;
        pid_t next = 0;
        for (int i = 0; i < MAX_PROCS; i++) {
            if (g_procs[i].state != PROC_UNUSED && g_procs[i].tgid == cur && g_flock_blocked_on[i] > 0) {
                next = g_flock_blocked_on[i];
                break;
            }
        }
        if (next == 0) break;
        cur = next;
    }
    return false;
}

void flock_release_posix(pid_t tgid, dev_t dev, ino_t ino) {
    if (__builtin_expect(g_flock_count == 0, 1)) return;
    bool woke = false;
    for (int i = 0; i < MAX_FLOCKS; i++) {
        if (g_flocks[i].used && !g_flocks[i].is_ofd && !g_flocks[i].is_bsd &&
            g_flocks[i].owner_tgid == tgid &&
            g_flocks[i].dev == dev && g_flocks[i].ino == ino) {
            g_flocks[i].used = false;
            g_flock_count--;
            woke = true;
        }
    }
    if (woke) sched_wake(&g_flock_wait_chan);
}

void flock_release_ofd(file_t *f) {
    if (__builtin_expect(g_flock_count == 0, 1)) return;
    bool woke = false;
    for (int i = 0; i < MAX_FLOCKS; i++) {
        if (g_flocks[i].used && (g_flocks[i].is_ofd || g_flocks[i].is_bsd) &&
            g_flocks[i].owner_file == f) {
            g_flocks[i].used = false;
            g_flock_count--;
            woke = true;
        }
    }
    if (woke) sched_wake(&g_flock_wait_chan);
}

void flock_release_pid(pid_t tgid) {
    if (__builtin_expect(g_flock_count == 0, 1)) return;
    bool woke = false;
    for (int i = 0; i < MAX_FLOCKS; i++) {
        if (g_flocks[i].used && !g_flocks[i].is_ofd && !g_flocks[i].is_bsd &&
            g_flocks[i].owner_tgid == tgid) {
            g_flocks[i].used = false;
            g_flock_count--;
            woke = true;
        }
    }
    if (woke) sched_wake(&g_flock_wait_chan);
}

static int64_t do_fcntl_lock(proc_t *p, file_t *f, int cmd, vaddr_t uarg) {
    if (!f || (f->flags & O_PATH)) return -EBADF;
    if (f->type != FILE_TYPE_VNODE || !f->vn) return -EINVAL;

    struct linux_flock fl;
    if (copy_from_user(&fl, uarg, sizeof(fl)) < 0) return -EFAULT;

    bool is_ofd   = (cmd == F_OFD_GETLK || cmd == F_OFD_SETLK || cmd == F_OFD_SETLKW);
    bool is_get   = (cmd == F_GETLK || cmd == F_OFD_GETLK);
    bool blocking = (cmd == F_SETLKW || cmd == F_OFD_SETLKW);

    if (is_ofd && fl.l_pid != 0) return -EINVAL;
    if (fl.l_type != F_RDLCK && fl.l_type != F_WRLCK && fl.l_type != F_UNLCK) return -EINVAL;
    if (is_get && fl.l_type == F_UNLCK) return -EINVAL;

    if (!is_get) {
        uint32_t acc = f->flags & O_ACCMODE;
        if (fl.l_type == F_RDLCK && acc == O_WRONLY) return -EBADF;
        if (fl.l_type == F_WRLCK && acc == O_RDONLY) return -EBADF;
    }

    int64_t base = 0;
    if (fl.l_whence == SEEK_SET)      base = 0;
    else if (fl.l_whence == SEEK_CUR) base = f->offset;
    else if (fl.l_whence == SEEK_END) base = f->vn->size;
    else return -EINVAL;

    __int128 s128 = (__int128)base + (__int128)fl.l_start;
    __int128 start128, end128;
    if (fl.l_len > 0) {
        start128 = s128;
        end128   = s128 + (__int128)fl.l_len - 1;
    } else if (fl.l_len == 0) {
        start128 = s128;
        end128   = FLOCK_END_INF;
    } else {
        start128 = s128 + (__int128)fl.l_len;
        end128   = s128 - 1;
    }
    if (start128 < 0) return -EINVAL;
    if (start128 > FLOCK_END_INF) return -EOVERFLOW;
    if (end128 > FLOCK_END_INF) end128 = FLOCK_END_INF;
    int64_t start = (int64_t)start128;
    int64_t end   = (int64_t)end128;

    dev_t dev = f->vn->dev;
    ino_t ino = f->vn->ino;

    if (is_get) {
        flock_rec_t *conf = NULL;
        for (int i = 0; i < MAX_FLOCKS; i++) {
            if (flock_conflicts(&g_flocks[i], is_ofd, false, p->tgid, f, dev, ino, fl.l_type, start, end)) {
                if (!conf || g_flocks[i].start < conf->start) {
                    conf = &g_flocks[i];
                }
            }
        }
        if (conf) {
            fl.l_type   = conf->type;
            fl.l_whence = SEEK_SET;
            fl.l_start  = conf->start;
            fl.l_len    = (conf->end == FLOCK_END_INF) ? 0 : (conf->end - conf->start + 1);
            fl.l_pid    = conf->is_ofd ? -1 : conf->owner_tgid;
        } else {
            fl.l_type = F_UNLCK;
        }
        if (copy_to_user(uarg, &fl, sizeof(fl)) < 0) return -EFAULT;
        return 0;
    }

    if (fl.l_type == F_UNLCK) {
        int rc = flock_clear_range(is_ofd, false, p->tgid, f, dev, ino, start, end);
        if (rc < 0) return rc;
        sched_wake(&g_flock_wait_chan);
        return 0;
    }

    int p_idx = (int)(p - g_procs);
    for (;;) {
        flock_rec_t *conf = NULL;
        for (int i = 0; i < MAX_FLOCKS; i++) {
            if (flock_conflicts(&g_flocks[i], is_ofd, false, p->tgid, f, dev, ino, fl.l_type, start, end)) {
                conf = &g_flocks[i];
                break;
            }
        }
        if (!conf) break;
        if (!blocking) return -EAGAIN;
        if (!is_ofd && !conf->is_ofd && flock_would_deadlock(p->tgid, conf->owner_tgid)) {
            return -EDEADLK;
        }
        if (proc_has_deliverable_signal(p)) return -EINTR;
        if (p_idx >= 0 && p_idx < MAX_PROCS) {
            g_flock_blocked_on[p_idx] = (!is_ofd && !conf->is_ofd) ? conf->owner_tgid : 0;
        }
        sched_sleep(&g_flock_wait_chan, 0);
        if (p_idx >= 0 && p_idx < MAX_PROCS) {
            g_flock_blocked_on[p_idx] = 0;
        }
        if (proc_has_deliverable_signal(p)) return -EINTR;
    }

    int rc = flock_clear_range(is_ofd, false, p->tgid, f, dev, ino, start, end);
    if (rc < 0) return rc;

    /* Coalesce adjacent locks of the same owner and type */
    for (int i = 0; i < MAX_FLOCKS; i++) {
        flock_rec_t *r = &g_flocks[i];
        if (!r->used || r->dev != dev || r->ino != ino || r->type != fl.l_type) continue;
        if (!flock_same_owner(r, is_ofd, false, p->tgid, f)) continue;
        if (r->end != FLOCK_END_INF && r->end + 1 == start) {
            start = r->start;
            r->used = false;
            g_flock_count--;
        } else if (end != FLOCK_END_INF && end + 1 == r->start) {
            end = r->end;
            r->used = false;
            g_flock_count--;
        }
    }

    int slot = flock_alloc_slot();
    if (slot < 0) return -ENOLCK;
    flock_rec_t *nr = &g_flocks[slot];
    nr->used       = true;
    g_flock_count++;
    nr->is_ofd     = is_ofd;
    nr->is_bsd     = false;
    nr->dev        = dev;
    nr->ino        = ino;
    nr->owner_tgid = is_ofd ? 0 : p->tgid;
    nr->owner_file = is_ofd ? f : NULL;
    nr->type       = fl.l_type;
    nr->start      = start;
    nr->end        = end;

    sched_wake(&g_flock_wait_chan);
    return 0;
}

/* ==================== EventFD / TimerFD / SignalFD / Epoll ==================== */

struct linux_itimerspec {
    struct timespec it_interval;
    struct timespec it_value;
};

struct linux_signalfd_siginfo {
    uint32_t ssi_signo;
    int32_t  ssi_errno;
    int32_t  ssi_code;
    uint32_t ssi_pid;
    uint32_t ssi_uid;
    int32_t  ssi_fd;
    uint32_t ssi_tid;
    uint32_t ssi_band;
    uint32_t ssi_overrun;
    uint32_t ssi_trapno;
    int32_t  ssi_status;
    int32_t  ssi_int;
    uint64_t ssi_ptr;
    uint64_t ssi_utime;
    uint64_t ssi_stime;
    uint64_t ssi_addr;
    uint16_t ssi_addr_lsb;
    uint16_t __pad2;
    int32_t  ssi_syscall;
    uint64_t ssi_call_addr;
    uint32_t ssi_arch;
    uint8_t  __pad[28];
};
_Static_assert(sizeof(struct linux_signalfd_siginfo) == 128, "signalfd_siginfo must be 128 bytes");

struct linux_epoll_event {
    uint32_t events;
    uint32_t _pad;
    uint64_t data;
};
_Static_assert(sizeof(struct linux_epoll_event) == 16, "epoll_event must be 16 bytes");

#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3
#define EPOLLONESHOT  (1U << 30)
#define EPOLLET       (1U << 31)

#define MAX_EPOLL_ITEMS 128

typedef struct kepoll_item {
    bool     used;
    int      fd;
    file_t  *file_id;
    uint32_t events;
    uint64_t data;
    uint32_t last_mask;
    bool     disabled;
} kepoll_item_t;

struct kepoll {
    kepoll_item_t items[MAX_EPOLL_ITEMS];
};

void epoll_free(kepoll_t *ep) {
    if (ep) kfree(ep);
}

static uint64_t timerfd_now_ns(int clockid) {
    if (clockid == 0 /* CLOCK_REALTIME */ || clockid == 8 /* CLOCK_REALTIME_ALARM */) {
        return clock_realtime_ns();
    }
    return arch_time_ns();
}

static void timerfd_get_current(file_t *f, struct linux_itimerspec *cur) {
    memset(cur, 0, sizeof(*cur));
    cur->it_interval.tv_sec  = (int64_t)(f->timerfd_interval_ns / 1000000000ULL);
    cur->it_interval.tv_nsec = (int64_t)(f->timerfd_interval_ns % 1000000000ULL);
    if (f->timerfd_expire_ns == 0) return;
    uint64_t now = timerfd_now_ns(f->timerfd_clockid);
    if (f->timerfd_expire_ns > now) {
        uint64_t rem = f->timerfd_expire_ns - now;
        cur->it_value.tv_sec  = (int64_t)(rem / 1000000000ULL);
        cur->it_value.tv_nsec = (int64_t)(rem % 1000000000ULL);
    } else if (f->timerfd_interval_ns > 0) {
        uint64_t elapsed = now - f->timerfd_expire_ns;
        uint64_t rem = f->timerfd_interval_ns - (elapsed % f->timerfd_interval_ns);
        cur->it_value.tv_sec  = (int64_t)(rem / 1000000000ULL);
        cur->it_value.tv_nsec = (int64_t)(rem % 1000000000ULL);
    }
}

ssize_t eventfd_read(file_t *f, void *buf, size_t len) {
    if (!f) return -EBADF;
    if (len < sizeof(uint64_t)) return -EINVAL;
    while (f->eventfd_val == 0) {
        if (f->flags & O_NONBLOCK) return -EAGAIN;
        if (g_current && proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
        sched_sleep(f, 0);
    }
    uint64_t val = f->eventfd_sem ? 1ULL : f->eventfd_val;
    f->eventfd_val -= val;
    memcpy(buf, &val, sizeof(val));
    sched_wake(f);
    return (ssize_t)sizeof(val);
}

ssize_t eventfd_write(file_t *f, const void *buf, size_t len) {
    if (!f) return -EBADF;
    if (len < sizeof(uint64_t)) return -EINVAL;
    uint64_t add = 0;
    memcpy(&add, buf, sizeof(add));
    if (add == 0xFFFFFFFFFFFFFFFFULL) return -EINVAL;
    const uint64_t maxv = 0xFFFFFFFFFFFFFFFEULL;
    while (add > maxv - f->eventfd_val) {
        if (f->flags & O_NONBLOCK) return -EAGAIN;
        if (g_current && proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
        sched_sleep(f, 0);
    }
    f->eventfd_val += add;
    sched_wake(f);
    return (ssize_t)sizeof(add);
}

ssize_t timerfd_read(file_t *f, void *buf, size_t len) {
    if (!f) return -EBADF;
    if (len < sizeof(uint64_t)) return -EINVAL;
    for (;;) {
        if (f->timerfd_expire_ns == 0) {
            if (f->flags & O_NONBLOCK) return -EAGAIN;
            if (g_current && proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
            sched_sleep(f, 0);
            continue;
        }
        uint64_t now = timerfd_now_ns(f->timerfd_clockid);
        if (now >= f->timerfd_expire_ns) {
            uint64_t exp = 1;
            if (f->timerfd_interval_ns > 0) {
                uint64_t extra = (now - f->timerfd_expire_ns) / f->timerfd_interval_ns;
                exp += extra;
                f->timerfd_expire_ns += exp * f->timerfd_interval_ns;
            } else {
                f->timerfd_expire_ns = 0;
            }
            memcpy(buf, &exp, sizeof(exp));
            return (ssize_t)sizeof(exp);
        }
        if (f->flags & O_NONBLOCK) return -EAGAIN;
        if (g_current && proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
        sched_sleep(f, f->timerfd_expire_ns - now);
    }
}

ssize_t signalfd_read(file_t *f, void *buf, size_t len) {
    if (!f) return -EBADF;
    if (len < sizeof(struct linux_signalfd_siginfo)) return -EINVAL;
    proc_t *p = proc_current();
    if (!p) return -EINVAL;
    size_t written = 0;
    while (written + sizeof(struct linux_signalfd_siginfo) <= len) {
        uint64_t avail = p->sig_pending & f->signalfd_mask;
        if (avail == 0) {
            if (written > 0) break;
            if (f->flags & O_NONBLOCK) return -EAGAIN;
            if (proc_has_deliverable_signal(p)) return -ERESTARTSYS;
            sched_sleep(&p->sig_pending, 1000000ULL);
            continue;
        }
        int sig = 0;
        for (int s = 1; s <= 64; s++) {
            if ((avail >> (s - 1)) & 1ULL) { sig = s; break; }
        }
        if (sig == 0) break;
        p->sig_pending &= ~(1ULL << (sig - 1));
        struct linux_signalfd_siginfo si;
        memset(&si, 0, sizeof(si));
        si.ssi_signo = (uint32_t)sig;
        si.ssi_pid   = (uint32_t)p->pid;
        si.ssi_uid   = p->uid;
        memcpy((uint8_t *)buf + written, &si, sizeof(si));
        written += sizeof(si);
    }
    return (ssize_t)written;
}

static file_t *epoll_resolve_item(proc_t *p, kepoll_item_t *it) {
    if (!it->used || !p || !p->fdt) return NULL;
    file_t *f = fd_get(p->fdt, it->fd);
    if (f == it->file_id) return f;
    for (int j = 0; j < MAX_FD; j++) {
        if (p->fdt->entries[j].file == it->file_id) {
            return it->file_id;
        }
    }
    it->used = false;
    return NULL;
}

static uint32_t file_poll_mask_depth(proc_t *p, file_t *f, int depth) {
    if (!f) return POLLNVAL;
    switch (f->type) {
    case FILE_TYPE_PIPE:
        return pipe_poll_mask(f);
    case FILE_TYPE_SOCKET: {
        uint32_t m = 0;
        if (ksocket_can_read(f->sock))  m |= POLLIN;
        if (ksocket_can_write(f->sock)) m |= POLLOUT;
        return m;
    }
    case FILE_TYPE_EVENTFD: {
        uint32_t m = 0;
        if (f->eventfd_val > 0) m |= POLLIN;
        if (f->eventfd_val < 0xFFFFFFFFFFFFFFFEULL) m |= POLLOUT;
        return m;
    }
    case FILE_TYPE_TIMERFD:
        if (f->timerfd_expire_ns != 0 && timerfd_now_ns(f->timerfd_clockid) >= f->timerfd_expire_ns) {
            return POLLIN;
        }
        return 0;
    case FILE_TYPE_SIGNALFD:
        if (p && (p->sig_pending & f->signalfd_mask) != 0) return POLLIN;
        return 0;
    case FILE_TYPE_PIDFD:
        return pidfd_poll_mask(f);
    case FILE_TYPE_MQUEUE:
        return mqueue_poll_mask(f);
    case FILE_TYPE_INOTIFY:
        return inotify_poll_mask(f);
    case FILE_TYPE_PTY_MASTER:
    case FILE_TYPE_PTY_SLAVE:
        return pty_poll_mask(f);
    case FILE_TYPE_EPOLL:
        if (depth < 4 && f->epoll) {
            for (int i = 0; i < MAX_EPOLL_ITEMS; i++) {
                kepoll_item_t *it = &f->epoll->items[i];
                if (!it->used || it->disabled) continue;
                file_t *tf = epoll_resolve_item(p, it);
                if (!tf) continue;
                uint32_t cm = file_poll_mask_depth(p, tf, depth + 1);
                if (cm & (it->events | POLLERR | POLLHUP)) return POLLIN;
            }
        }
        return 0;
    default:
        return POLLIN | POLLOUT;
    }
}

static uint32_t file_poll_mask(proc_t *p, file_t *f) {
    return file_poll_mask_depth(p, f, 0);
}

static void *file_wait_channel(proc_t *p, file_t *f, uint64_t *min_timer_rem) {
    if (!f) return NULL;
    if (f->type == FILE_TYPE_PIPE) return f->pipe;
    if (f->type == FILE_TYPE_SOCKET) return f->sock;
    if (f->type == FILE_TYPE_EVENTFD) return f;
    if (f->type == FILE_TYPE_SIGNALFD) return p ? &p->sig_pending : NULL;
    if (f->type == FILE_TYPE_PIDFD) return pidfd_wait_chan();
    if (f->type == FILE_TYPE_MQUEUE) return mqueue_wait_chan(f);
    if (f->type == FILE_TYPE_INOTIFY) return f->inotify;
    if (f->type == FILE_TYPE_PTY_MASTER || f->type == FILE_TYPE_PTY_SLAVE) return pty_wait_chan(f);
    if (f->type == FILE_TYPE_TIMERFD) {
        if (f->timerfd_expire_ns != 0 && min_timer_rem) {
            uint64_t now = timerfd_now_ns(f->timerfd_clockid);
            uint64_t rem = (f->timerfd_expire_ns > now) ? (f->timerfd_expire_ns - now) : 0;
            if (*min_timer_rem == 0 || rem < *min_timer_rem) *min_timer_rem = rem;
        }
        return f;
    }
    return NULL;
}

static inline int fs_ctz64(uint64_t x) {
    static const uint8_t debruijn[64] = {
         0,  1, 48,  2, 57, 49, 28,  3,
        61, 58, 50, 42, 38, 29, 17,  4,
        62, 55, 59, 36, 53, 51, 43, 22,
        45, 39, 33, 30, 24, 18, 12,  5,
        63, 47, 56, 27, 60, 41, 37, 16,
        54, 35, 52, 21, 44, 32, 23, 11,
        46, 26, 40, 15, 34, 20, 31, 10,
        25, 14, 19,  9, 13,  8,  7,  6
    };
    return (int)debruijn[((x & (uint64_t)(-(int64_t)x)) * 0x03F79D71B4CB0A89ULL) >> 58];
}

#define MAX_POLL_WCHANS (1 + MAX_WAIT_CHANS)

static inline void wait_add_chan(void **wchans, int *wcnt, bool *overflow, void *ch) {
    if (!ch) {
        *overflow = true;
        return;
    }
    int n = *wcnt;
    for (int i = 0; i < n; i++) {
        if (wchans[i] == ch) return;
    }
    if (n < MAX_POLL_WCHANS) {
        wchans[n] = ch;
        *wcnt = n + 1;
    } else {
        *overflow = true;
    }
}

/* ==================== POSIX Permission Helpers ==================== */

static bool file_can_read_mode(file_t *f) {
    if (!f || (f->flags & O_PATH)) return false;
    if (f->type == FILE_TYPE_PIPE) return !f->pipe_is_write;
    return (f->flags & O_ACCMODE) != O_WRONLY;
}

static bool file_can_write_mode(file_t *f) {
    if (!f || (f->flags & O_PATH)) return false;
    if (f->type == FILE_TYPE_PIPE) return f->pipe_is_write;
    return (f->flags & O_ACCMODE) != O_RDONLY;
}

static uint8_t g_io_bounce[65536];
static bool    g_io_bounce_busy = false;

static inline uint8_t *io_buf_acquire(size_t need, uint8_t *stack_buf, size_t stack_sz, size_t *cap_out) {
    if (need <= stack_sz) {
        *cap_out = need;
        return stack_buf;
    }
    size_t cap = MIN(need, sizeof(g_io_bounce));
    *cap_out = cap;
    if (!g_io_bounce_busy) {
        g_io_bounce_busy = true;
        return g_io_bounce;
    }
    return (uint8_t *)kmalloc(cap);
}

static inline void io_buf_release(uint8_t *buf, uint8_t *stack_buf) {
    if (buf == stack_buf) return;
    if (buf == g_io_bounce) {
        g_io_bounce_busy = false;
        return;
    }
    kfree(buf);
}

static int copy_validate_iovs_ex(vaddr_t uiov, int iovcnt,
                                 struct iovec *stack_iovs, int stack_cap,
                                 struct iovec **out_iovs, size_t *out_max_len) {
    if (iovcnt < 0 || iovcnt > 1024) return -EINVAL;
    if (iovcnt == 0) {
        *out_iovs = NULL;
        if (out_max_len) *out_max_len = 0;
        return 0;
    }
    struct iovec *iovs = (iovcnt <= stack_cap)
                         ? stack_iovs
                         : (struct iovec *)kmalloc((size_t)iovcnt * sizeof(struct iovec));
    if (!iovs) return -ENOMEM;
    if (copy_from_user(iovs, uiov, (size_t)iovcnt * sizeof(struct iovec)) < 0) {
        if (iovs != stack_iovs) kfree(iovs);
        return -EFAULT;
    }
    uint64_t sum = 0;
    size_t max_len = 0;
    for (int i = 0; i < iovcnt; i++) {
        if ((ssize_t)iovs[i].iov_len < 0) {
            if (iovs != stack_iovs) kfree(iovs);
            return -EINVAL;
        }
        if (sum + iovs[i].iov_len < sum || sum + iovs[i].iov_len > 0x7FFFFFFFFFFFFFFFULL) {
            if (iovs != stack_iovs) kfree(iovs);
            return -EINVAL;
        }
        sum += iovs[i].iov_len;
        if (iovs[i].iov_len > max_len) max_len = iovs[i].iov_len;
    }
    *out_iovs = iovs;
    if (out_max_len) *out_max_len = max_len;
    return 0;
}

static inline bool file_is_ext4_fast(const file_t *f) {
    return f->type == FILE_TYPE_VNODE && f->vn &&
           vnode_is_ext4(f->vn) && S_ISREG(f->vn->mode) &&
           !f->is_memfd && f->vn->shared_map_pages == 0;
}

static inline bool file_is_tmpfs_fast(const file_t *f) {
    return f->type == FILE_TYPE_VNODE && f->vn &&
           vnode_is_tmpfs(f->vn) && S_ISREG(f->vn->mode) &&
           !f->is_memfd && f->vn->shared_map_pages == 0;
}

static __attribute__((noinline)) int64_t do_sys_read(file_t *f, vaddr_t ubuf, size_t len) {
    if (f->type == FILE_TYPE_PIPE) {
        return pipe_read_user(f, ubuf, len);
    }
    if (f->type == FILE_TYPE_SOCKET) {
        return ksocket_read_user(f->sock, ubuf, len);
    }
    if (file_is_ext4_fast(f)) {
        return file_ext4_read_user(f, ubuf, len);
    }
    if (file_is_tmpfs_fast(f)) {
        return file_tmpfs_read_user(f, ubuf, len);
    }
    uint8_t stack_buf[4096];
    size_t cap = 0;
    uint8_t *kbuf = io_buf_acquire(len, stack_buf, sizeof(stack_buf), &cap);
    if (!kbuf) return -ENOMEM;

    ssize_t total = 0;
    while ((size_t)total < len) {
        size_t chunk = MIN(len - (size_t)total, cap);
        ssize_t r = file_read(f, kbuf, chunk);
        if (r < 0) {
            io_buf_release(kbuf, stack_buf);
            return total > 0 ? total : r;
        }
        if (r == 0) break;
        if (copy_to_user(ubuf + (vaddr_t)total, kbuf, (size_t)r) < 0) {
            io_buf_release(kbuf, stack_buf);
            return total > 0 ? total : -EFAULT;
        }
        total += r;
        if ((size_t)r < chunk || f->type != FILE_TYPE_VNODE) break;
    }
    io_buf_release(kbuf, stack_buf);
    return total;
}

static __attribute__((noinline)) int64_t do_sys_write(file_t *f, vaddr_t ubuf, size_t len) {
    if (f->type == FILE_TYPE_PIPE) {
        return pipe_write_user(f, ubuf, len);
    }
    if (f->type == FILE_TYPE_SOCKET) {
        return ksocket_write_user(f->sock, ubuf, len);
    }
    if (file_is_ext4_fast(f)) {
        return file_ext4_write_user(f, ubuf, len);
    }
    if (file_is_tmpfs_fast(f)) {
        return file_tmpfs_write_user(f, ubuf, len);
    }
    uint8_t stack_buf[4096];
    size_t cap = 0;
    uint8_t *kbuf = io_buf_acquire(len, stack_buf, sizeof(stack_buf), &cap);
    if (!kbuf) return -ENOMEM;

    ssize_t total = 0;
    while ((size_t)total < len) {
        size_t chunk = MIN(len - (size_t)total, cap);
        if (copy_from_user(kbuf, ubuf + (vaddr_t)total, chunk) < 0) {
            io_buf_release(kbuf, stack_buf);
            return total > 0 ? total : -EFAULT;
        }
        ssize_t w = file_write(f, kbuf, chunk);
        if (w < 0) {
            io_buf_release(kbuf, stack_buf);
            return total > 0 ? total : w;
        }
        total += w;
        if ((size_t)w < chunk) break;
    }
    io_buf_release(kbuf, stack_buf);
    return total;
}

static __attribute__((noinline)) int64_t do_sys_readv_writev(file_t *f, bool is_rd, vaddr_t uiov, int iovcnt) {
    struct iovec stack_iovs[16];
    struct iovec *iovs = NULL;
    size_t max_len = 0;
    int vrc = copy_validate_iovs_ex(uiov, iovcnt, stack_iovs, 16, &iovs, &max_len);
    if (vrc < 0) return vrc;
    if (iovcnt == 0 || max_len == 0) {
        if (iovs && iovs != stack_iovs) kfree(iovs);
        return 0;
    }

    if (f->type == FILE_TYPE_SOCKET && (!ksocket_is_dgram(f->sock) || iovcnt == 1)) {
        bool is_dgram = ksocket_is_dgram(f->sock);
        ssize_t total = 0;
        for (int i = 0; i < iovcnt; i++) {
            size_t rem = iovs[i].iov_len;
            vaddr_t uptr = iovs[i].iov_base;
            if (rem == 0) continue;
            if (uptr == 0 || uptr >= USER_VA_MAX) {
                if (iovs != stack_iovs) kfree(iovs);
                return total > 0 ? total : -EFAULT;
            }
            if (is_rd && total > 0 && !ksocket_can_read(f->sock)) break;
            ssize_t r = is_rd ? ksocket_read_user(f->sock, uptr, rem)
                              : ksocket_write_user(f->sock, uptr, rem);
            if (r < 0) {
                if (iovs != stack_iovs) kfree(iovs);
                return total > 0 ? total : r;
            }
            total += r;
            if (r == 0 || (size_t)r < rem || is_dgram) break;
        }
        if (iovs != stack_iovs) kfree(iovs);
        return total;
    }

    if (file_is_ext4_fast(f) || file_is_tmpfs_fast(f)) {
        bool is_ext4 = vnode_is_ext4(f->vn);
        ssize_t total = 0;
        for (int i = 0; i < iovcnt; i++) {
            size_t rem = iovs[i].iov_len;
            vaddr_t uptr = iovs[i].iov_base;
            if (rem == 0) continue;
            if (uptr == 0 || uptr >= USER_VA_MAX) {
                if (iovs != stack_iovs) kfree(iovs);
                return total > 0 ? total : -EFAULT;
            }
            ssize_t r = is_ext4
                ? (is_rd ? file_ext4_read_user(f, uptr, rem) : file_ext4_write_user(f, uptr, rem))
                : (is_rd ? file_tmpfs_read_user(f, uptr, rem) : file_tmpfs_write_user(f, uptr, rem));
            if (r < 0) {
                if (iovs != stack_iovs) kfree(iovs);
                return total > 0 ? total : r;
            }
            total += r;
            if ((size_t)r < rem) break;
        }
        if (iovs != stack_iovs) kfree(iovs);
        return total;
    }

    uint8_t stack_buf[4096];
    size_t cap = 0;
    uint8_t *kbuf = io_buf_acquire(max_len, stack_buf, sizeof(stack_buf), &cap);
    if (!kbuf) {
        if (iovs != stack_iovs) kfree(iovs);
        return -ENOMEM;
    }
    ssize_t total = 0;
    for (int i = 0; i < iovcnt; i++) {
        size_t rem = iovs[i].iov_len;
        vaddr_t uptr = iovs[i].iov_base;
        if (rem == 0) continue;
        if (uptr == 0 || uptr >= USER_VA_MAX) {
            io_buf_release(kbuf, stack_buf);
            if (iovs != stack_iovs) kfree(iovs);
            return total > 0 ? total : -EFAULT;
        }
        bool short_io = false;
        while (rem > 0) {
            size_t ch = MIN(rem, cap);
            ssize_t r;
            if (is_rd) {
                r = file_read(f, kbuf, ch);
                if (r > 0 && copy_to_user(uptr, kbuf, (size_t)r) < 0) {
                    io_buf_release(kbuf, stack_buf);
                    if (iovs != stack_iovs) kfree(iovs);
                    return total > 0 ? total : -EFAULT;
                }
            } else {
                if (copy_from_user(kbuf, uptr, ch) < 0) {
                    io_buf_release(kbuf, stack_buf);
                    if (iovs != stack_iovs) kfree(iovs);
                    return total > 0 ? total : -EFAULT;
                }
                r = file_write(f, kbuf, ch);
            }
            if (r < 0) {
                io_buf_release(kbuf, stack_buf);
                if (iovs != stack_iovs) kfree(iovs);
                return total > 0 ? total : r;
            }
            total += r;
            uptr  += (vaddr_t)r;
            rem   -= (size_t)r;
            if ((size_t)r < ch || (is_rd && f->type != FILE_TYPE_VNODE)) {
                short_io = true;
                break;
            }
        }
        if (short_io) break;
    }
    io_buf_release(kbuf, stack_buf);
    if (iovs != stack_iovs) kfree(iovs);
    return total;
}

static __attribute__((noinline)) int64_t do_sys_pread_pwrite(file_t *f, bool is_rd, vaddr_t ubuf, size_t len, off_t off) {
    if (file_is_ext4_fast(f)) {
        return is_rd ? ext4_read_user(f->vn, ubuf, len, off)
                     : ext4_write_user(f->vn, ubuf, len, off);
    }
    if (file_is_tmpfs_fast(f)) {
        return is_rd ? tmpfs_read_user(f->vn, ubuf, len, off)
                     : tmpfs_write_user(f->vn, ubuf, len, off);
    }
    uint8_t stack_buf[4096];
    size_t cap = 0;
    uint8_t *kbuf = io_buf_acquire(len, stack_buf, sizeof(stack_buf), &cap);
    if (!kbuf) return -ENOMEM;
    ssize_t total = 0;
    while ((size_t)total < len) {
        size_t ch = MIN(len - (size_t)total, cap);
        ssize_t r;
        if (is_rd) {
            r = f->vn->ops->read ? f->vn->ops->read(f->vn, kbuf, ch, off + total) : -EINVAL;
            if (r > 0 && copy_to_user(ubuf + (vaddr_t)total, kbuf, (size_t)r) < 0) {
                io_buf_release(kbuf, stack_buf);
                return total > 0 ? total : -EFAULT;
            }
        } else {
            if (f->is_memfd) {
                if (f->memfd_seals & F_SEAL_WRITE) {
                    io_buf_release(kbuf, stack_buf);
                    return total > 0 ? total : -EPERM;
                }
                if ((f->memfd_seals & F_SEAL_GROW) && off + total + (off_t)ch > f->vn->size) {
                    io_buf_release(kbuf, stack_buf);
                    return total > 0 ? total : -EPERM;
                }
            }
            if (copy_from_user(kbuf, ubuf + (vaddr_t)total, ch) < 0) {
                io_buf_release(kbuf, stack_buf);
                return total > 0 ? total : -EFAULT;
            }
            r = f->vn->ops->write ? f->vn->ops->write(f->vn, kbuf, ch, off + total) : -EINVAL;
        }
        if (r < 0) {
            io_buf_release(kbuf, stack_buf);
            return total > 0 ? total : r;
        }
        total += r;
        if ((size_t)r < ch) break;
    }
    io_buf_release(kbuf, stack_buf);
    return total;
}

static __attribute__((noinline)) int64_t do_sys_preadv_pwritev(file_t *f, bool is_rd, bool is_v2,
                                                               vaddr_t uiov, int iovcnt, off_t off,
                                                               uint32_t rwf, bool use_cur_off) {
    struct iovec stack_iovs[16];
    struct iovec *iovs = NULL;
    size_t max_len = 0;
    int vrc = copy_validate_iovs_ex(uiov, iovcnt, stack_iovs, 16, &iovs, &max_len);
    if (vrc < 0) return vrc;
    if (iovcnt == 0 || max_len == 0) {
        if (iovs && iovs != stack_iovs) kfree(iovs);
        return 0;
    }

    if (file_is_ext4_fast(f) || file_is_tmpfs_fast(f)) {
        bool is_ext4 = vnode_is_ext4(f->vn);
        ssize_t total = 0;
        for (int i = 0; i < iovcnt; i++) {
            size_t rem = iovs[i].iov_len;
            vaddr_t uptr = iovs[i].iov_base;
            if (rem == 0) continue;
            if (uptr == 0 || uptr >= USER_VA_MAX) {
                if (iovs != stack_iovs) kfree(iovs);
                return total > 0 ? total : -EFAULT;
            }
            ssize_t r;
            if (use_cur_off) {
                r = is_ext4
                    ? (is_rd ? file_ext4_read_user(f, uptr, rem) : file_ext4_write_user(f, uptr, rem))
                    : (is_rd ? file_tmpfs_read_user(f, uptr, rem) : file_tmpfs_write_user(f, uptr, rem));
            } else if (is_rd) {
                r = is_ext4 ? ext4_read_user(f->vn, uptr, rem, off + total)
                            : tmpfs_read_user(f->vn, uptr, rem, off + total);
            } else {
                off_t woff = (is_v2 && (rwf & 0x10U /* RWF_APPEND */))
                             ? f->vn->size : (off + total);
                r = is_ext4 ? ext4_write_user(f->vn, uptr, rem, woff)
                            : tmpfs_write_user(f->vn, uptr, rem, woff);
            }
            if (r < 0) {
                if (iovs != stack_iovs) kfree(iovs);
                return total > 0 ? total : r;
            }
            total += r;
            if ((size_t)r < rem) break;
        }
        if (iovs != stack_iovs) kfree(iovs);
        return total;
    }

    uint8_t stack_buf[4096];
    size_t cap = 0;
    uint8_t *kbuf = io_buf_acquire(max_len, stack_buf, sizeof(stack_buf), &cap);
    if (!kbuf) {
        if (iovs != stack_iovs) kfree(iovs);
        return -ENOMEM;
    }
    ssize_t total = 0;
    for (int i = 0; i < iovcnt; i++) {
        size_t rem = iovs[i].iov_len;
        vaddr_t uptr = iovs[i].iov_base;
        if (rem == 0) continue;
        if (uptr == 0 || uptr >= USER_VA_MAX) {
            io_buf_release(kbuf, stack_buf);
            if (iovs != stack_iovs) kfree(iovs);
            return total > 0 ? total : -EFAULT;
        }
        bool short_io = false;
        while (rem > 0) {
            size_t ch = MIN(rem, cap);
            ssize_t r;
            if (use_cur_off) {
                if (is_rd) {
                    r = file_read(f, kbuf, ch);
                    if (r > 0 && copy_to_user(uptr, kbuf, (size_t)r) < 0) {
                        io_buf_release(kbuf, stack_buf);
                        if (iovs != stack_iovs) kfree(iovs);
                        return total > 0 ? total : -EFAULT;
                    }
                } else {
                    if (copy_from_user(kbuf, uptr, ch) < 0) {
                        io_buf_release(kbuf, stack_buf);
                        if (iovs != stack_iovs) kfree(iovs);
                        return total > 0 ? total : -EFAULT;
                    }
                    r = file_write(f, kbuf, ch);
                }
            } else {
                if (f->type != FILE_TYPE_VNODE || !f->vn) {
                    io_buf_release(kbuf, stack_buf);
                    if (iovs != stack_iovs) kfree(iovs);
                    return -ESPIPE;
                }
                if (is_rd) {
                    r = f->vn->ops->read ? f->vn->ops->read(f->vn, kbuf, ch, off + total) : -EINVAL;
                    if (r > 0 && copy_to_user(uptr, kbuf, (size_t)r) < 0) {
                        io_buf_release(kbuf, stack_buf);
                        if (iovs != stack_iovs) kfree(iovs);
                        return total > 0 ? total : -EFAULT;
                    }
                } else {
                    if (copy_from_user(kbuf, uptr, ch) < 0) {
                        io_buf_release(kbuf, stack_buf);
                        if (iovs != stack_iovs) kfree(iovs);
                        return total > 0 ? total : -EFAULT;
                    }
                    off_t woff = (is_v2 && (rwf & 0x10U /* RWF_APPEND */))
                                 ? f->vn->size : (off + total);
                    if (f->is_memfd) {
                        if (f->memfd_seals & F_SEAL_WRITE) {
                            io_buf_release(kbuf, stack_buf);
                            if (iovs != stack_iovs) kfree(iovs);
                            return total > 0 ? total : -EPERM;
                        }
                        if ((f->memfd_seals & F_SEAL_GROW) && woff + (off_t)ch > f->vn->size) {
                            io_buf_release(kbuf, stack_buf);
                            if (iovs != stack_iovs) kfree(iovs);
                            return total > 0 ? total : -EPERM;
                        }
                    }
                    r = f->vn->ops->write ? f->vn->ops->write(f->vn, kbuf, ch, woff) : -EINVAL;
                }
            }
            if (r < 0) {
                io_buf_release(kbuf, stack_buf);
                if (iovs != stack_iovs) kfree(iovs);
                return total > 0 ? total : r;
            }
            total += r;
            uptr  += (vaddr_t)r;
            rem   -= (size_t)r;
            if ((size_t)r < ch) { short_io = true; break; }
        }
        if (short_io) break;
    }
    io_buf_release(kbuf, stack_buf);
    if (iovs != stack_iovs) kfree(iovs);
    return total;
}

/* ==================== New Mount API Helpers ==================== */

struct kfsctx {
    char     fstype[64];
    char     source[MAX_PATH];
    char     pick_target[MAX_PATH];
    uint64_t mflags;
    bool     is_reconf;
    bool     created;
    bool     mounted;
    int      loop_idx;
    vnode_t *root_vn;
};

struct kmountfd {
    vnode_t *root_vn;
    char     source[MAX_PATH];
    char     fstype[64];
    char     attached_path[MAX_PATH];
    uint64_t mflags;
    int      loop_idx;
    bool     detached;
};

void fsctx_close(kfsctx_t *ctx) {
    if (!ctx) return;
    if (ctx->root_vn) {
        vnode_unref(ctx->root_vn);
        ctx->root_vn = NULL;
    }
    if (ctx->loop_idx >= 0) {
        loop_on_umount(ctx->loop_idx);
        ctx->loop_idx = -1;
    }
    kfree(ctx);
}

void mountfd_close(kmountfd_t *mf) {
    if (!mf) return;
    if (mf->root_vn) {
        vnode_unref(mf->root_vn);
        mf->root_vn = NULL;
    }
    if (mf->detached && mf->loop_idx >= 0) {
        loop_on_umount(mf->loop_idx);
        mf->loop_idx = -1;
    }
    kfree(mf);
}

static bool user_in_group(const proc_t *p, gid_t gid) {
    if (!p) return false;
    if (p->fsgid == gid) return true;
    for (int i = 0; i < p->ngroups; i++) {
        if (p->groups[i] == gid) return true;
    }
    return false;
}

static bool mount_fstype_supported(const char *fstype, bool *is_blk_out, bool *is_mem_out,
                                   bool *is_proc_out, bool *is_devpts_out) {
    bool is_blk = (strcmp(fstype, "ext2") == 0 || strcmp(fstype, "ext3") == 0 ||
                   strcmp(fstype, "ext4") == 0 || strcmp(fstype, "vfat") == 0 ||
                   strcmp(fstype, "msdos") == 0 || strcmp(fstype, "minix") == 0 ||
                   strcmp(fstype, "xfs") == 0 || strcmp(fstype, "btrfs") == 0);
    bool is_mem = (strcmp(fstype, "tmpfs") == 0 || strcmp(fstype, "ramfs") == 0);
    bool is_proc = (strcmp(fstype, "proc") == 0);
    bool is_devpts = (strcmp(fstype, "devpts") == 0 || strcmp(fstype, "devtmpfs") == 0);
    if (is_blk_out) *is_blk_out = is_blk;
    if (is_mem_out) *is_mem_out = is_mem;
    if (is_proc_out) *is_proc_out = is_proc;
    if (is_devpts_out) *is_devpts_out = is_devpts;
    return is_blk || is_mem || is_proc || is_devpts;
}

static dev_t g_next_mnt_dev = 32;

static int mount_create_root_vn(proc_t *p, const char *fstype, const char *source,
                                uint64_t mflags, vnode_t **out_root, int *out_loop_idx,
                                char *resolved_src_out, size_t resolved_src_sz) {
    bool is_blk_fs = false, is_mem_fs = false, is_proc_fs = false, is_devpts_fs = false;
    if (!mount_fstype_supported(fstype, &is_blk_fs, &is_mem_fs, &is_proc_fs, &is_devpts_fs)) {
        return -ENODEV;
    }
    *out_loop_idx = -1;
    if (resolved_src_out && resolved_src_sz > 0) {
        strncpy(resolved_src_out, (source && source[0]) ? source : fstype, resolved_src_sz - 1);
        resolved_src_out[resolved_src_sz - 1] = '\0';
    }
    if (is_blk_fs) {
        if (!source || source[0] == '\0') return -EINVAL;
        vnode_t *svn = NULL;
        char sresolved[MAX_PATH];
        int rc = vfs_lookup_path(p->cwd, source, true, &svn, sresolved);
        if (rc < 0) return rc;
        int lidx = devfs_loop_index(svn);
        bool is_blk = S_ISBLK(svn->mode);
        bool is_vda2 = (is_blk && svn->rdev == ((253ULL << 8) | 2));
        vnode_unref(svn);
        if (!is_blk) return -ENOTBLK;
        if (resolved_src_out && resolved_src_sz > 0) {
            strncpy(resolved_src_out, sresolved, resolved_src_sz - 1);
            resolved_src_out[resolved_src_sz - 1] = '\0';
        }
        if (lidx >= 0) {
            if (!loop_is_bound(lidx)) return -EINVAL;
            if (loop_is_readonly(lidx) && !(mflags & MS_RDONLY)) return -EACCES;
            vnode_t *lroot = loop_get_mount_root(lidx, fstype);
            if (!lroot) return -ENOMEM;
            *out_root = lroot;
            *out_loop_idx = lidx;
            return 0;
        }
        if (is_vda2) {
            vnode_t *broot = tmpfs_create_root_dev(g_next_mnt_dev++);
            if (!broot) return -ENOMEM;
            *out_root = broot;
            return 0;
        }
        return -EINVAL;
    }
    vnode_t *new_root = NULL;
    if (is_proc_fs) {
        new_root = procfs_create_root();
    } else if (is_devpts_fs) {
        const char *dp = (strcmp(fstype, "devpts") == 0) ? "/dev/pts" : "/dev";
        int rc = vfs_lookup_path("/", dp, true, &new_root, NULL);
        if (rc < 0) return rc;
    } else {
        new_root = tmpfs_create_root_dev(g_next_mnt_dev++);
    }
    if (!new_root) return -ENOMEM;
    *out_root = new_root;
    return 0;
}

static uint64_t mount_attr_bits_to_ms(uint64_t attr) {
    uint64_t ms = 0;
    if (attr & 0x00000001ULL) ms |= MS_RDONLY;
    if (attr & 0x00000002ULL) ms |= MS_NOSUID;
    if (attr & 0x00000004ULL) ms |= MS_NODEV;
    if (attr & 0x00000008ULL) ms |= MS_NOEXEC;
    if (attr & 0x00000080ULL) ms |= MS_NODIRATIME;
    if (attr & 0x00200000ULL) ms |= MS_NOSYMFOLLOW;
    return ms;
}

static const uint8_t g_sys_zero_page[PAGE_SIZE];

/* Zero-copy dirfd base resolution (avoids 1 KiB stack buffer & strncpy zero-padding) */
static inline const char *resolve_dirfd_base_ptr(proc_t *p, int dirfd, const char *path, int *err_out) {
    *err_out = 0;
    if (!p) { *err_out = -ESRCH; return NULL; }
    if (path[0] == '/') return "/";
    if (dirfd == AT_FDCWD) return p->cwd;
    file_t *df = fd_get(p->fdt, dirfd);
    if (!df) { *err_out = -EBADF; return NULL; }
    if (df->type == FILE_TYPE_MOUNTFD && df->mountfd) {
        if (!df->mountfd->attached_path[0]) { *err_out = -ENOENT; return NULL; }
        return df->mountfd->attached_path;
    }
    if (df->type != FILE_TYPE_VNODE) { *err_out = -EBADF; return NULL; }
    return df->path;
}

/* Resolve a path relative to dirfd (AT_FDCWD or an open directory fd) */
static int resolve_dirfd_base(int dirfd, const char *path, char *base_out, size_t cap) {
    int err = 0;
    const char *src = resolve_dirfd_base_ptr(proc_current(), dirfd, path, &err);
    if (err < 0) return err;
    size_t slen = strlen(src);
    if (slen >= cap) slen = cap - 1;
    memcpy(base_out, src, slen);
    base_out[slen] = '\0';
    return 0;
}

/* Transparent lookup with dynamic library & busybox path fallback for official EXT4 images */
static int smart_vfs_lookup_mflags(const char *base, const char *path, bool follow_last,
                                   vnode_t **out_vn, char *resolved_path, uint64_t *out_mflags) {
    int rc = vfs_lookup_path_mflags(base, path, follow_last, out_vn, resolved_path, out_mflags);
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
            if (vfs_lookup_path_mflags("/", alt, follow_last, out_vn, resolved_path, out_mflags) == 0) return 0;
            ksnprintf(alt, sizeof(alt), "%s/%s", second, fname);
            if (vfs_lookup_path_mflags("/", alt, follow_last, out_vn, resolved_path, out_mflags) == 0) return 0;

            /* ld-musl-*.so.1 -> /musl/lib/libc.so */
            if (strstr(fname, "ld-musl")) {
                if (vfs_lookup_path_mflags("/", "/musl/lib/libc.so", follow_last, out_vn, resolved_path, out_mflags) == 0) return 0;
            }
            /* Also check current directory (e.g. dlopen_dso.so in /musl or /glibc) */
            ksnprintf(alt, sizeof(alt), "%s/%s", is_glibc ? "/glibc" : "/musl", fname);
            if (vfs_lookup_path_mflags("/", alt, follow_last, out_vn, resolved_path, out_mflags) == 0) return 0;

            /* Built-in runtime fallback for libgcc_s.so.1 (glibc pthread_cancel / unwind) */
            if (strcmp(fname, "libgcc_s.so.1") == 0) {
                if (runtimefs_lookup_libgcc(out_vn) == 0) {
                    if (resolved_path) strcpy(resolved_path, "/lib/libgcc_s.so.1");
                    if (out_mflags) *out_mflags = vfs_path_mount_flags("/lib/libgcc_s.so.1");
                    return 0;
                }
            }
            /* Built-in runtime sched_* syscall bridge for upstream musl on LA64 */
            if (strcmp(fname, "libastra_sched.so") == 0) {
                if (runtimefs_lookup_sched_compat(out_vn) == 0) {
                    if (resolved_path) strcpy(resolved_path, "/lib/libastra_sched.so");
                    if (out_mflags) *out_mflags = vfs_path_mount_flags("/lib/libastra_sched.so");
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
        if (vfs_lookup_path_mflags("/", bb, follow_last, out_vn, resolved_path, out_mflags) == 0) return 0;
    }

    return rc;
}

static int smart_vfs_lookup(const char *base, const char *path, bool follow_last,
                            vnode_t **out_vn, char *resolved_path) {
    return smart_vfs_lookup_mflags(base, path, follow_last, out_vn, resolved_path, NULL);
}

static void fill_statx_from_kstat(const struct kstat *st, uint32_t fs_flags, bool has_fs_flags,
                                  struct linux_statx *sx) {
    sx->stx_mask            = 0x7FFU; /* STATX_BASIC_STATS */
    sx->stx_blksize         = (uint32_t)st->st_blksize;
    sx->stx_attributes      = has_fs_flags ? (uint64_t)(fs_flags & 0x74U) : 0ULL;
    sx->stx_nlink           = st->st_nlink;
    sx->stx_uid             = st->st_uid;
    sx->stx_gid             = st->st_gid;
    sx->stx_mode            = (uint16_t)st->st_mode;
    sx->__spare0[0]         = 0;
    sx->stx_ino             = st->st_ino;
    sx->stx_size            = (uint64_t)st->st_size;
    sx->stx_blocks          = (uint64_t)st->st_blocks;
    sx->stx_attributes_mask = has_fs_flags ? 0x74ULL : 0ULL;
    sx->stx_atime.tv_sec    = st->st_atime_sec;
    sx->stx_atime.tv_nsec   = 0;
    sx->stx_atime.__reserved = 0;
    sx->stx_btime.tv_sec    = st->st_ctime_sec;
    sx->stx_btime.tv_nsec   = 0;
    sx->stx_btime.__reserved = 0;
    sx->stx_ctime.tv_sec    = st->st_ctime_sec;
    sx->stx_ctime.tv_nsec   = 0;
    sx->stx_ctime.__reserved = 0;
    sx->stx_mtime.tv_sec    = st->st_mtime_sec;
    sx->stx_mtime.tv_nsec   = 0;
    sx->stx_mtime.__reserved = 0;
    sx->stx_rdev_major      = (uint32_t)(st->st_rdev >> 8);
    sx->stx_rdev_minor      = (uint32_t)(st->st_rdev & 0xFF);
    sx->stx_dev_major       = (uint32_t)(st->st_dev >> 8);
    sx->stx_dev_minor       = (uint32_t)(st->st_dev & 0xFF);
    sx->stx_mnt_id          = 0;
    sx->stx_dio_mem_align   = 0;
    sx->stx_dio_offset_align = 0;
    for (int i = 0; i < 12; i++) sx->__spare3[i] = 0;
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
        return (int64_t)len;
    }

    case SYS_chdir: {
        char path[MAX_PATH];
        int rc = copy_str_from_user(path, a0, sizeof(path));
        if (rc < 0) return rc;
        vnode_t *vn = NULL;
        char resolved[MAX_PATH];
        rc = vfs_lookup_path(p->cwd, path, true, &vn, resolved);
        if (rc < 0) return rc;
        if (!S_ISDIR(vn->mode)) { vnode_unref(vn); return -ENOTDIR; }
        if (vfs_check_perm(vn, 1, false) < 0) { vnode_unref(vn); return -EACCES; }
        vnode_unref(vn);
        if (p->cwd_vn) { vnode_t *cv = p->cwd_vn; p->cwd_vn = NULL; p->cwd_cache_gen = 0; vnode_unref(cv); }
        strcpy(p->cwd, resolved);
        p->cwd_mount_id = vfs_path_mount_id(resolved);
        return 0;
    }

    case SYS_fchdir: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f || f->type != FILE_TYPE_VNODE || !f->vn) return -EBADF;
        if (!S_ISDIR(f->vn->mode)) return -ENOTDIR;
        if (vfs_check_perm(f->vn, 1, false) < 0) return -EACCES;
        if (p->cwd_vn) { vnode_t *cv = p->cwd_vn; p->cwd_vn = NULL; p->cwd_cache_gen = 0; vnode_unref(cv); }
        strcpy(p->cwd, f->path);
        p->cwd_mount_id = vfs_path_mount_id(f->path);
        return 0;
    }

    case SYS_openat: {
        int dirfd = (int)(int32_t)a0;
        char path[MAX_PATH];
        uint32_t flags = (uint32_t)a2;
        mode_t mode = (mode_t)a3;
        int rc = copy_str_from_user(path, a1, sizeof(path));
        if (rc < 0) return rc;

        /* Single-component relative tmpfs O_CREAT fast path: cached cwd_vn + single hash lookup/insert */
        if (__builtin_expect(dirfd == AT_FDCWD && (flags & O_CREAT) &&
                             (flags & O_TMPFILE) != O_TMPFILE &&
                             !(flags & (O_PATH | O_DIRECTORY)) &&
                             path[0] != '\0' && path[0] != '/' &&
                             !(path[0] == '.' && (path[1] == '\0' || (path[1] == '.' && path[2] == '\0'))), 0)) {
            const char *sl = path;
            while (*sl && *sl != '/') sl++;
            if (*sl == '\0') {
                size_t llen = (size_t)(sl - path);
                vnode_t *cdir = NULL;
                uint64_t cmf = 0;
                if (vfs_get_cwd_dir(p, &cdir, &cmf) == 0 && cdir &&
                    S_ISDIR(cdir->mode) && vnode_is_tmpfs(cdir) &&
                    !(cmf & MS_RDONLY) && vfs_check_perm(cdir, 2 | 1, false) == 0) {
                    vnode_t *tvn = NULL;
                    bool created = false;
                    gid_t ngid = (cdir->mode & 02000) ? cdir->gid : p->fsgid;
                    mode_t cmode = (mode & ~p->umask) & 07777;
                    if (p->fsuid != 0 && (cmode & 02000) && !user_in_group(p, ngid)) {
                        cmode &= ~(mode_t)02000;
                    }
                    int orc = tmpfs_open_or_create(cdir, path, llen, tmpfs_hash_bytes(path, llen),
                                                   cmode, p->fsuid, ngid,
                                                   (flags & O_EXCL) != 0, &created, &tvn);
                    if (orc == 0 && tvn && (created || (!S_ISLNK(tvn->mode) && !S_ISDIR(tvn->mode)))) {
                        if (created) {
                            tvn->mode = (tvn->mode & S_IFMT) | cmode;
                            tvn->uid  = p->fsuid;
                            tvn->gid  = ngid;
                            if (__builtin_expect(g_inotify_active > 0, 0)) {
                                inotify_emit(cdir->dev, cdir->ino, IN_CREATE, 0, path);
                            }
                        } else {
                            uint32_t acc = flags & O_ACCMODE;
                            int want = ((acc == O_RDONLY || acc == O_RDWR) ? 4 : 0) |
                                       ((acc == O_WRONLY || acc == O_RDWR || (flags & O_TRUNC)) ? 2 : 0);
                            if (vfs_check_perm(tvn, want, false) < 0) {
                                vnode_unref(tvn);
                                vnode_unref(cdir);
                                return -EACCES;
                            }
                            if ((flags & O_TRUNC) && S_ISREG(tvn->mode) && tvn->ops && tvn->ops->truncate) {
                                tvn->ops->truncate(tvn, 0);
                            }
                        }
                        file_t *tf = file_alloc();
                        if (!tf) { vnode_unref(tvn); vnode_unref(cdir); return -ENOMEM; }
                        tf->type = FILE_TYPE_VNODE;
                        tf->flags = flags;
                        tf->vn = tvn;
                        tf->offset = (flags & O_APPEND) ? tvn->size : 0;
                        tf->mount_flags = cmf;
                        tf->mount_gen = vfs_mount_gen();
                        size_t clen = strlen(p->cwd);
                        if (clen == 1 && p->cwd[0] == '/') {
                            tf->path[0] = '/';
                            size_t c = MIN(llen, sizeof(tf->path) - 2);
                            memcpy(tf->path + 1, path, c);
                            tf->path[1 + c] = '\0';
                        } else {
                            size_t c1 = MIN(clen, sizeof(tf->path) - 2);
                            memcpy(tf->path, p->cwd, c1);
                            tf->path[c1] = '/';
                            size_t c2 = MIN(llen, sizeof(tf->path) - c1 - 2);
                            memcpy(tf->path + c1 + 1, path, c2);
                            tf->path[c1 + 1 + c2] = '\0';
                        }
                        int tfd = fd_alloc(p->fdt, tf, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0, 0);
                        vnode_unref(cdir);
                        if (tfd < 0) { file_unref(tf); return tfd; }
                        if (__builtin_expect(g_inotify_active > 0, 0)) {
                            inotify_emit_path(tf->path, tvn, IN_OPEN);
                        }
                        return tfd;
                    }
                    if (tvn) vnode_unref(tvn);
                    vnode_unref(cdir);
                    if (orc == -EEXIST) return -EEXIST;
                } else if (cdir) {
                    vnode_unref(cdir);
                }
            }
        }

        const char *base = resolve_dirfd_base_ptr(p, dirfd, path, &rc);
        if (rc < 0) return rc;

        vnode_t *vn = NULL;
        char resolved[MAX_PATH];
        uint64_t mflags = 0;
        bool have_mflags = false;
        bool newly_created = false;
        if ((flags & O_TMPFILE) == O_TMPFILE) {
            uint32_t acc = flags & O_ACCMODE;
            if ((acc != O_WRONLY && acc != O_RDWR) || (flags & O_CREAT)) return -EINVAL;
            vnode_t *dir = NULL;
            rc = smart_vfs_lookup_mflags(base, path, true, &dir, resolved, &mflags);
            if (rc < 0) return rc;
            if (!S_ISDIR(dir->mode)) { vnode_unref(dir); return -ENOTDIR; }
            if (mflags & MS_RDONLY) { vnode_unref(dir); return -EROFS; }
            rc = vfs_check_perm(dir, 2 | 1, false);
            mode_t dir_mode = dir->mode;
            gid_t  dir_gid  = dir->gid;
            dev_t  dir_dev  = dir->dev;
            vnode_unref(dir);
            if (rc < 0) return rc;
            gid_t ngid = (dir_mode & 02000) ? dir_gid : p->fsgid;
            mode_t cmode = (mode & ~p->umask) & 07777;
            if (p->fsuid != 0 && (cmode & 02000) && !user_in_group(p, ngid)) {
                cmode &= ~(mode_t)02000;
            }
            vn = tmpfs_create_unlinked(cmode);
            if (!vn) return -ENOMEM;
            vn->dev     = dir_dev;
            vn->mode    = (vn->mode & S_IFMT) | cmode;
            vn->uid     = p->fsuid;
            vn->gid     = ngid;
            vn->no_link = (flags & O_EXCL) != 0;
            if (vn->no_link) vn->unlink_dirty = 1;
            newly_created = true;
            strcpy(resolved, "/tmp/(unlinked)");
        } else {
            bool follow = !(flags & O_NOFOLLOW);
            vnode_t *fast_parent = NULL;
            char fast_leaf[MAX_NAME + 1];
            char fast_pdir[MAX_PATH];
            uint64_t fast_mflags = 0;
            bool fast_tried = false;

            /* Parent-first fast path for O_CREAT: avoids double full-path traversal on miss */
            if ((flags & O_CREAT) && !(flags & O_PATH) && path[0] != '\0') {
                size_t plen = strlen(path);
                if (plen > 0 && path[plen - 1] != '/') {
                    const char *fp_leaf = NULL;
                    size_t fp_llen = 0;
                    uint32_t fp_lhash = 0;
                    if (path[0] == '/' &&
                        vfs_lookup_parent_fast(p, path, plen, &fast_parent, &fp_leaf, &fp_llen, &fp_lhash, &fast_mflags) == 0 &&
                        fast_parent && S_ISDIR(fast_parent->mode) && vnode_is_tmpfs(fast_parent) &&
                        !(fast_mflags & MS_RDONLY) && (p->fsuid == 0 || vfs_check_perm(fast_parent, 2 | 1, false) == 0)) {
                        vnode_t *tvn = NULL;
                        bool created = false;
                        gid_t ngid = (fast_parent->mode & 02000) ? fast_parent->gid : p->fsgid;
                        mode_t cmode = (mode & ~p->umask) & 07777;
                        if (p->fsuid != 0 && (cmode & 02000) && !user_in_group(p, ngid)) {
                            cmode &= ~(mode_t)02000;
                        }
                        int orc = tmpfs_open_or_create(fast_parent, fp_leaf, fp_llen, fp_lhash,
                                                       cmode, p->fsuid, ngid,
                                                       (flags & O_EXCL) != 0, &created, &tvn);
                        if (orc == 0 && tvn && (created || (!S_ISLNK(tvn->mode) && !S_ISDIR(tvn->mode)))) {
                            if (created) {
                                if (__builtin_expect(g_inotify_active > 0, 0)) {
                                    inotify_emit(fast_parent->dev, fast_parent->ino, IN_CREATE, 0, fp_leaf);
                                }
                            } else {
                                uint32_t acc = flags & O_ACCMODE;
                                int want = ((acc == O_RDONLY || acc == O_RDWR) ? 4 : 0) |
                                           ((acc == O_WRONLY || acc == O_RDWR || (flags & O_TRUNC)) ? 2 : 0);
                                if (p->fsuid != 0 && vfs_check_perm(tvn, want, false) < 0) {
                                    vnode_unref(tvn);
                                    return -EACCES;
                                }
                                if ((flags & O_TRUNC) && S_ISREG(tvn->mode) && tvn->ops && tvn->ops->truncate) {
                                    tvn->ops->truncate(tvn, 0);
                                }
                            }
                            file_t *tf = file_alloc();
                            if (!tf) { vnode_unref(tvn); return -ENOMEM; }
                            tf->type = FILE_TYPE_VNODE;
                            tf->flags = flags;
                            tf->vn = tvn;
                            tf->offset = (flags & O_APPEND) ? tvn->size : 0;
                            tf->mount_flags = fast_mflags;
                            tf->mount_gen = vfs_mount_gen();
                            memcpy(tf->path, path, plen + 1);
                            int tfd = fd_alloc(p->fdt, tf, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0, 0);
                            if (tfd < 0) { file_unref(tf); return tfd; }
                            if (__builtin_expect(g_inotify_active > 0, 0)) {
                                inotify_emit_path(tf->path, tvn, IN_OPEN);
                            }
                            return tfd;
                        }
                        if (tvn) vnode_unref(tvn);
                        fast_parent = NULL;
                        if (orc == -EEXIST) return -EEXIST;
                    } else {
                        fast_parent = NULL;
                    }
                    if (vfs_lookup_parent_mflags(base, path, &fast_parent, fast_leaf, fast_pdir, &fast_mflags) == 0 &&
                        fast_parent && S_ISDIR(fast_parent->mode) &&
                        fast_parent->ops && fast_parent->ops->lookup &&
                        vfs_check_perm(fast_parent, 1, false) == 0) {
                        if (vnode_is_tmpfs(fast_parent) && !(fast_mflags & MS_RDONLY) &&
                            !(flags & O_DIRECTORY) && vfs_check_perm(fast_parent, 2, false) == 0) {
                            vnode_t *tvn = NULL;
                            bool created = false;
                            size_t ll = strlen(fast_leaf);
                            gid_t ngid = (fast_parent->mode & 02000) ? fast_parent->gid : p->fsgid;
                            mode_t cmode = (mode & ~p->umask) & 07777;
                            if (p->fsuid != 0 && (cmode & 02000) && !user_in_group(p, ngid)) {
                                cmode &= ~(mode_t)02000;
                            }
                            int orc = tmpfs_open_or_create(fast_parent, fast_leaf, ll, tmpfs_hash_bytes(fast_leaf, ll),
                                                           cmode, p->fsuid, ngid,
                                                           (flags & O_EXCL) != 0, &created, &tvn);
                            if (orc == 0 && tvn && (created || (!S_ISLNK(tvn->mode) && !S_ISDIR(tvn->mode)))) {
                                if (created) {
                                    tvn->mode = (tvn->mode & S_IFMT) | cmode;
                                    tvn->uid  = p->fsuid;
                                    tvn->gid  = ngid;
                                    if (__builtin_expect(g_inotify_active > 0, 0)) {
                                        inotify_emit(fast_parent->dev, fast_parent->ino, IN_CREATE, 0, fast_leaf);
                                    }
                                } else {
                                    uint32_t acc = flags & O_ACCMODE;
                                    int want = ((acc == O_RDONLY || acc == O_RDWR) ? 4 : 0) |
                                               ((acc == O_WRONLY || acc == O_RDWR || (flags & O_TRUNC)) ? 2 : 0);
                                    if (vfs_check_perm(tvn, want, false) < 0) {
                                        vnode_unref(tvn);
                                        vnode_unref(fast_parent);
                                        return -EACCES;
                                    }
                                    if ((flags & O_TRUNC) && S_ISREG(tvn->mode) && tvn->ops && tvn->ops->truncate) {
                                        tvn->ops->truncate(tvn, 0);
                                    }
                                }
                                file_t *tf = file_alloc();
                                if (!tf) { vnode_unref(tvn); vnode_unref(fast_parent); return -ENOMEM; }
                                tf->type = FILE_TYPE_VNODE;
                                tf->flags = flags;
                                tf->vn = tvn;
                                tf->offset = (flags & O_APPEND) ? tvn->size : 0;
                                tf->mount_flags = fast_mflags;
                                tf->mount_gen = vfs_mount_gen();
                                size_t pdl = strlen(fast_pdir);
                                if (pdl == 1 && fast_pdir[0] == '/') {
                                    tf->path[0] = '/';
                                    size_t c = MIN(ll, sizeof(tf->path) - 2);
                                    memcpy(tf->path + 1, fast_leaf, c);
                                    tf->path[1 + c] = '\0';
                                } else {
                                    size_t c1 = MIN(pdl, sizeof(tf->path) - 2);
                                    memcpy(tf->path, fast_pdir, c1);
                                    tf->path[c1] = '/';
                                    size_t c2 = MIN(ll, sizeof(tf->path) - c1 - 2);
                                    memcpy(tf->path + c1 + 1, fast_leaf, c2);
                                    tf->path[c1 + 1 + c2] = '\0';
                                }
                                int tfd = fd_alloc(p->fdt, tf, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0, 0);
                                vnode_unref(fast_parent);
                                if (tfd < 0) { file_unref(tf); return tfd; }
                                if (__builtin_expect(g_inotify_active > 0, 0)) {
                                    inotify_emit_path(tf->path, tvn, IN_OPEN);
                                }
                                return tfd;
                            }
                            if (tvn) vnode_unref(tvn);
                            vnode_unref(fast_parent);
                            fast_parent = NULL;
                            if (orc == -EEXIST) return -EEXIST;
                        } else {
                            vnode_t *cand = NULL;
                            int lrc = fast_parent->ops->lookup(fast_parent, fast_leaf, &cand);
                            if (lrc == -ENOENT) {
                                rc = -ENOENT;
                                mflags = fast_mflags;
                                have_mflags = true;
                                fast_tried = true;
                            } else if (lrc == 0 && cand && !S_ISLNK(cand->mode) && !S_ISDIR(cand->mode)) {
                                vn = cand;
                                rc = 0;
                                mflags = fast_mflags;
                                size_t pdl = strlen(fast_pdir);
                                size_t ll  = strlen(fast_leaf);
                                if (pdl == 1 && fast_pdir[0] == '/') {
                                    resolved[0] = '/';
                                    size_t c = MIN(ll, sizeof(resolved) - 2);
                                    memcpy(resolved + 1, fast_leaf, c);
                                    resolved[1 + c] = '\0';
                                } else {
                                    size_t c1 = MIN(pdl, sizeof(resolved) - 2);
                                    memcpy(resolved, fast_pdir, c1);
                                    resolved[c1] = '/';
                                    size_t c2 = MIN(ll, sizeof(resolved) - c1 - 2);
                                    memcpy(resolved + c1 + 1, fast_leaf, c2);
                                    resolved[c1 + 1 + c2] = '\0';
                                }
                                vnode_unref(fast_parent);
                                fast_parent = NULL;
                                fast_tried = true;
                            } else {
                                if (cand) vnode_unref(cand);
                                vnode_unref(fast_parent);
                                fast_parent = NULL;
                            }
                        }
                    } else if (fast_parent) {
                        vnode_unref(fast_parent);
                        fast_parent = NULL;
                    }
                }
            }
            if (!fast_tried) {
                rc = smart_vfs_lookup_mflags(base, path, follow, &vn, resolved, &mflags);
            }

            if (rc == 0) {
                if (fast_parent) { vnode_unref(fast_parent); fast_parent = NULL; }
                have_mflags = true;
                if ((flags & O_CREAT) && (flags & O_EXCL)) {
                    vnode_unref(vn);
                    return -EEXIST;
                }
                if (!(flags & O_PATH) && (flags & O_NOFOLLOW) && S_ISLNK(vn->mode)) {
                    vnode_unref(vn);
                    return -ELOOP;
                }
                if ((flags & O_DIRECTORY) && !S_ISDIR(vn->mode)) {
                    vnode_unref(vn);
                    return -ENOTDIR;
                }
                if (!(flags & O_PATH)) {
                    uint32_t acc = flags & O_ACCMODE;
                    if ((flags & O_NOATIME) && p->fsuid != 0 && p->fsuid != vn->uid) {
                        vnode_unref(vn);
                        return -EPERM;
                    }
                    if (S_ISDIR(vn->mode) &&
                        (acc == O_WRONLY || acc == O_RDWR || (flags & O_TRUNC) || (flags & O_CREAT))) {
                        vnode_unref(vn);
                        return -EISDIR;
                    }
                    if ((S_ISCHR(vn->mode) || S_ISBLK(vn->mode)) && (mflags & MS_NODEV)) {
                        vnode_unref(vn);
                        return -EACCES;
                    }
                    if ((acc == O_WRONLY || acc == O_RDWR || (flags & O_TRUNC)) &&
                        !S_ISCHR(vn->mode) && !S_ISBLK(vn->mode) && !S_ISFIFO(vn->mode) &&
                        (mflags & MS_RDONLY)) {
                        vnode_unref(vn);
                        return -EROFS;
                    }
                    if (S_ISFIFO(vn->mode) && (flags & O_NONBLOCK) && acc == O_WRONLY) {
                        vnode_unref(vn);
                        return -ENXIO;
                    }
                    if (__builtin_expect(S_ISCHR(vn->mode), 0)) {
                        if (devfs_is_ptmx(vn)) {
                            vnode_unref(vn);
                            file_t *pf = NULL;
                            rc = pty_open_master(flags, &pf);
                            if (rc < 0) return rc;
                            int pfd = fd_alloc(p->fdt, pf, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0, 0);
                            if (pfd < 0) { file_unref(pf); return pfd; }
                            return pfd;
                        }
                        int pts_idx = devfs_pts_index(vn);
                        if (pts_idx >= 0) {
                            vnode_unref(vn);
                            file_t *pf = NULL;
                            rc = pty_open_slave(pts_idx, flags, &pf);
                            if (rc < 0) return rc;
                            int pfd = fd_alloc(p->fdt, pf, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0, 0);
                            if (pfd < 0) { file_unref(pf); return pfd; }
                            return pfd;
                        }
                    }
                    int want = 0;
                    if (acc == O_RDONLY || acc == O_RDWR) want |= 4;
                    if (acc == O_WRONLY || acc == O_RDWR || (flags & O_TRUNC)) want |= 2;
                    if (vfs_check_perm(vn, want, false) < 0) {
                        vnode_unref(vn);
                        return -EACCES;
                    }
                    if ((flags & O_TRUNC) && S_ISREG(vn->mode) && vn->ops && vn->ops->truncate) {
                        vn->ops->truncate(vn, 0);
                    }
                }
            } else if (rc == -ENOENT && (flags & O_CREAT) && !(flags & O_PATH)) {
                size_t plen = strlen(path);
                if (plen > 0 && path[plen - 1] == '/') {
                    if (fast_parent) vnode_unref(fast_parent);
                    return -EISDIR;
                }
                vnode_t *parent = fast_parent;
                const char *leaf = fast_leaf;
                const char *pdir = fast_pdir;
                if (!parent) {
                    rc = vfs_lookup_parent_mflags(base, path, &parent, fast_leaf, fast_pdir, &mflags);
                    if (rc < 0) return rc;
                    have_mflags = true;
                } else if (!have_mflags) {
                    mflags = vfs_path_mount_flags(pdir);
                    have_mflags = true;
                }
                if (mflags & MS_RDONLY) {
                    vnode_unref(parent);
                    return -EROFS;
                }
                if (vfs_check_perm(parent, 2 | 1, false) < 0) {
                    vnode_unref(parent);
                    return -EACCES;
                }
                if (!parent->ops || !parent->ops->create) {
                    vnode_unref(parent);
                    return -EROFS;
                }
                gid_t ngid = (parent->mode & 02000) ? parent->gid : p->fsgid;
                mode_t cmode = (mode & ~p->umask) & 07777;
                if (p->fsuid != 0 && (cmode & 02000) && !user_in_group(p, ngid)) {
                    cmode &= ~(mode_t)02000;
                }
                rc = parent->ops->create(parent, leaf, cmode, &vn);
                if (rc == 0 && vn) {
                    vn->mode = (vn->mode & S_IFMT) | cmode;
                    vn->uid  = p->fsuid;
                    vn->gid  = ngid;
                    if (g_inotify_active > 0) {
                        inotify_emit(parent->dev, parent->ino, IN_CREATE, 0, leaf);
                    }
                }
                vnode_unref(parent);
                if (rc < 0) return rc;
                newly_created = true;
                size_t pdl = strlen(pdir);
                size_t ll  = strlen(leaf);
                if (pdl == 1 && pdir[0] == '/') {
                    resolved[0] = '/';
                    size_t c = MIN(ll, sizeof(resolved) - 2);
                    memcpy(resolved + 1, leaf, c);
                    resolved[1 + c] = '\0';
                } else {
                    size_t c1 = MIN(pdl, sizeof(resolved) - 2);
                    memcpy(resolved, pdir, c1);
                    resolved[c1] = '/';
                    size_t c2 = MIN(ll, sizeof(resolved) - c1 - 2);
                    memcpy(resolved + c1 + 1, leaf, c2);
                    resolved[c1 + 1 + c2] = '\0';
                }
            } else {
                if (fast_parent) vnode_unref(fast_parent);
                return rc;
            }
        }
        (void)newly_created;

        file_t *f = file_alloc();
        if (!f) { vnode_unref(vn); return -ENOMEM; }
        f->type = FILE_TYPE_VNODE;
        f->flags = flags;
        f->vn = vn;
        f->offset = (flags & O_APPEND) ? vn->size : 0;
        {
            size_t rlen = strlen(resolved);
            if (rlen >= sizeof(f->path)) rlen = sizeof(f->path) - 1;
            memcpy(f->path, resolved, rlen);
            f->path[rlen] = '\0';
        }
        if (have_mflags) {
            f->mount_flags = mflags;
            f->mount_gen = vfs_mount_gen();
        }

        int fd = fd_alloc(p->fdt, f, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0, 0);
        if (fd < 0) { file_unref(f); return fd; }
        if (g_inotify_active > 0 && !(flags & O_PATH)) {
            inotify_emit_path(resolved, vn, IN_OPEN);
        }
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
        int oldfd = (int)(int32_t)a0, newfd = (int)(int32_t)a1;
        uint32_t flags = (uint32_t)a2;
        if (flags & ~O_CLOEXEC) return -EINVAL;
        if (oldfd == newfd) return -EINVAL;
        if (newfd < 0 || newfd >= MAX_FD || (uint64_t)newfd >= p->rlimits[7].rlim_cur) return -EBADF;
        file_t *f = fd_get(p->fdt, oldfd);
        if (!f) return -EBADF;
        if (p->fdt->entries[newfd].file) fd_close(p->fdt, newfd);
        file_ref(f);
        p->fdt->entries[newfd].file = f;
        p->fdt->entries[newfd].fd_flags = (flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
        fdt_vnode_mask_set(p->fdt, newfd, f);
        if (newfd >= p->fdt->max_fd) p->fdt->max_fd = newfd + 1;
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
        if (!f || !file_can_read_mode(f)) return -EBADF;
        size_t len = (size_t)a2;
        if ((ssize_t)len < 0) return -EINVAL;
        if (f->type == FILE_TYPE_PIPE) {
            if (len == 0) return 0;
            if (a1 == 0 || a1 >= USER_VA_MAX) return -EFAULT;
            return pipe_read_user(f, a1, len);
        }
        if (f->type == FILE_TYPE_VNODE && f->vn) {
            if (S_ISDIR(f->vn->mode)) return -EISDIR;
            if (len == 0) return 0;
            if (a1 == 0 || a1 >= USER_VA_MAX) return -EFAULT;
            if (__builtin_expect(S_ISCHR(f->vn->mode) && g_inotify_active == 0 &&
                                 vnode_is_devfs(f->vn), 0)) {
                dev_t rd = f->vn->rdev;
                if (rd == ((1ULL << 8) | 5ULL)) { /* /dev/zero */
                    if (len <= PAGE_SIZE) {
                        if (copy_to_user(a1, g_sys_zero_page, len) < 0) return -EFAULT;
                        return (int64_t)len;
                    }
                    size_t done = 0;
                    while (done < len) {
                        size_t chunk = MIN(len - done, PAGE_SIZE);
                        if (copy_to_user(a1 + done, g_sys_zero_page, chunk) < 0) {
                            return done > 0 ? (int64_t)done : -EFAULT;
                        }
                        done += chunk;
                    }
                    return (int64_t)done;
                }
                if (rd == ((1ULL << 8) | 3ULL)) { /* /dev/null */
                    if (a1 < PAGE_SIZE || len > USER_VA_MAX - a1) return -EFAULT;
                    return 0;
                }
            }
            return do_sys_read(f, a1, len);
        }
        if (f->type == FILE_TYPE_EPOLL || f->type == FILE_TYPE_PIDFD) return -EINVAL;
        if ((f->type == FILE_TYPE_EVENTFD || f->type == FILE_TYPE_TIMERFD) && len < sizeof(uint64_t)) {
            return -EINVAL;
        }
        if (f->type == FILE_TYPE_SIGNALFD && len < sizeof(struct linux_signalfd_siginfo)) {
            return -EINVAL;
        }
        if (len == 0) return 0;
        if (a1 == 0 || a1 >= USER_VA_MAX) return -EFAULT;
        return do_sys_read(f, a1, len);
    }

    case SYS_write: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f || !file_can_write_mode(f)) return -EBADF;
        size_t len = (size_t)a2;
        if ((ssize_t)len < 0) return -EINVAL;
        if (f->type == FILE_TYPE_PIPE) {
            if (len == 0) return 0;
            if (a1 == 0 || a1 >= USER_VA_MAX) return -EFAULT;
            return pipe_write_user(f, a1, len);
        }
        if (f->type == FILE_TYPE_VNODE && f->vn) {
            if (S_ISDIR(f->vn->mode)) return -EBADF;
            if (len == 0) return 0;
            if (a1 == 0 || a1 >= USER_VA_MAX) return -EFAULT;
            if (__builtin_expect(S_ISCHR(f->vn->mode) && g_inotify_active == 0 &&
                                 vnode_is_devfs(f->vn), 0)) {
                dev_t rd = f->vn->rdev;
                if (rd == ((1ULL << 8) | 3ULL) || rd == ((1ULL << 8) | 5ULL)) { /* /dev/null, /dev/zero */
                    if (a1 < PAGE_SIZE || len > USER_VA_MAX - a1) return -EFAULT;
                    return (int64_t)len;
                }
            }
            return do_sys_write(f, a1, len);
        }
        if (f->type == FILE_TYPE_EPOLL || f->type == FILE_TYPE_TIMERFD ||
            f->type == FILE_TYPE_SIGNALFD || f->type == FILE_TYPE_PIDFD ||
            f->type == FILE_TYPE_MQUEUE || f->type == FILE_TYPE_INOTIFY) {
            return -EINVAL;
        }
        if (f->type == FILE_TYPE_EVENTFD && len < sizeof(uint64_t)) return -EINVAL;
        if (len == 0) return 0;
        if (a1 == 0 || a1 >= USER_VA_MAX) return -EFAULT;
        return do_sys_write(f, a1, len);
    }

    case SYS_readv:
    case SYS_writev: {
        file_t *f = fd_get(p->fdt, (int)a0);
        bool is_rd = (nr == SYS_readv);
        if (!f || (is_rd ? !file_can_read_mode(f) : !file_can_write_mode(f))) return -EBADF;
        if (f->type == FILE_TYPE_VNODE && f->vn && S_ISDIR(f->vn->mode)) return is_rd ? -EISDIR : -EBADF;
        return do_sys_readv_writev(f, is_rd, a1, (int)(int32_t)a2);
    }

    case SYS_pread64:
    case SYS_pwrite64: {
        file_t *f = fd_get(p->fdt, (int)a0);
        bool is_rd = (nr == SYS_pread64);
        if (!f || (is_rd ? !file_can_read_mode(f) : !file_can_write_mode(f))) return -EBADF;
        if (f->type == FILE_TYPE_PIPE || f->type == FILE_TYPE_SOCKET) return -ESPIPE;
        if (f->type != FILE_TYPE_VNODE || !f->vn) return -EBADF;
        if (S_ISFIFO(f->vn->mode)) return -ESPIPE;
        if (S_ISDIR(f->vn->mode)) return is_rd ? -EISDIR : -EBADF;
        size_t len = (size_t)a2;
        off_t off = (off_t)a3;
        if (off < 0 || (ssize_t)len < 0) return -EINVAL;
        if (len == 0) return 0;
        if (a1 == 0 || a1 >= USER_VA_MAX) return -EFAULT;
        return do_sys_pread_pwrite(f, is_rd, a1, len, off);
    }

    case SYS_preadv:
    case SYS_pwritev:
    case SYS_preadv2:
    case SYS_pwritev2: {
        file_t *f = fd_get(p->fdt, (int)(int32_t)a0);
        bool is_rd = (nr == SYS_preadv || nr == SYS_preadv2);
        bool is_v2 = (nr == SYS_preadv2 || nr == SYS_pwritev2);
        if (!f || (f->flags & O_PATH)) return -EBADF;
        uint32_t rwf = 0;
        if (is_v2) {
            rwf = (uint32_t)a5;
            if (rwf & ~0x1FU) return -EOPNOTSUPP;
        }
        int iovcnt = (int)(int32_t)a2;
        off_t off = (off_t)a3;
        bool use_cur_off = (is_v2 && off == -1);
        if (!use_cur_off) {
            if (f->type == FILE_TYPE_PIPE || f->type == FILE_TYPE_SOCKET) return -ESPIPE;
            if (f->type == FILE_TYPE_VNODE && f->vn && S_ISFIFO(f->vn->mode)) return -ESPIPE;
            if (off < 0) return -EINVAL;
        }
        if (is_rd ? !file_can_read_mode(f) : !file_can_write_mode(f)) return -EBADF;
        if (f->type == FILE_TYPE_VNODE && f->vn && S_ISDIR(f->vn->mode)) return is_rd ? -EISDIR : -EBADF;
        return do_sys_preadv_pwritev(f, is_rd, is_v2, a1, iovcnt, off, rwf, use_cur_off);
    }

    case SYS_lseek: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f) return -EBADF;
        if (f->type != FILE_TYPE_VNODE || !f->vn || S_ISFIFO(f->vn->mode)) return -ESPIPE;
        off_t off = (off_t)a1;
        int whence = (int)a2;
        off_t npos = 0;
        if (whence == SEEK_SET)      npos = off;
        else if (whence == SEEK_CUR) npos = f->offset + off;
        else if (whence == SEEK_END) {
            int lidx = devfs_loop_index(f->vn);
            off_t sz = (lidx >= 0) ? (off_t)loop_dev_size(lidx) : f->vn->size;
            npos = sz + off;
        }
        else return -EINVAL;
        if (npos < 0) return -EINVAL;
        f->offset = npos;
        return npos;
    }

    case SYS_sendfile: {
        file_t *out_f = fd_get(p->fdt, (int)(int32_t)a0);
        file_t *in_f  = fd_get(p->fdt, (int)(int32_t)a1);
        if (!out_f || !in_f || !file_can_read_mode(in_f) || !file_can_write_mode(out_f)) {
            return -EBADF;
        }
        if (in_f->type != FILE_TYPE_VNODE || !in_f->vn || !S_ISREG(in_f->vn->mode)) {
            return -EINVAL;
        }
        off_t off = 0;
        bool has_off = (a2 != 0);
        if (has_off) {
            if (copy_from_user(&off, a2, sizeof(off)) < 0) return -EFAULT;
            if (off < 0) return -EINVAL;
        }
        size_t count = (size_t)a3;
        if ((ssize_t)count < 0) return -EINVAL;
        if (count == 0) return 0;
        uint8_t *buf = (uint8_t *)kmalloc(4096);
        if (!buf) return -ENOMEM;
        ssize_t total = 0;
        ssize_t err = 0;
        while ((size_t)total < count) {
            size_t chunk = MIN(count - (size_t)total, 4096ULL);
            ssize_t r;
            if (has_off) {
                r = (in_f->vn->ops && in_f->vn->ops->read)
                    ? in_f->vn->ops->read(in_f->vn, buf, chunk, off) : -EINVAL;
                if (r > 0) off += r;
            } else {
                r = file_read(in_f, buf, chunk);
            }
            if (r < 0) { err = r; break; }
            if (r == 0) break;
            ssize_t w = file_write(out_f, buf, (size_t)r);
            if (w < 0) { err = w; break; }
            if (w == 0) break;
            total += w;
            if (w < r) break;
        }
        kfree(buf);
        if (total == 0 && err < 0) return err;
        if (has_off && copy_to_user(a2, &off, sizeof(off)) < 0) return -EFAULT;
        return total;
    }

    case SYS_getdents64: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f || f->type != FILE_TYPE_VNODE || !f->vn) return -EBADF;
        if (!S_ISDIR(f->vn->mode) || !f->vn->ops || !f->vn->ops->readdir) return -ENOTDIR;
        if (f->vn->nlink == 0) return -ENOENT;
        size_t count = (size_t)a2;
        if (count == 0) return -EINVAL;
        size_t pos = 0;

        while (pos < count) {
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
        if (pos > 0) {
            uint64_t mf = f->path[0] ? vfs_path_mount_flags(f->path) : 0;
            if (!(mf & (MS_RDONLY | MS_NOATIME | MS_NODIRATIME)) && !(f->flags & O_NOATIME)) {
                if ((mf & MS_STRICTATIME) || f->vn->atime <= f->vn->mtime || f->vn->atime <= f->vn->ctime) {
                    f->vn->atime = clock_realtime_sec();
                }
            }
        }
        return (int64_t)pos;
    }

    case SYS_fstat: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f) return -EBADF;
        struct kstat st;
        if (__builtin_expect(f->type == FILE_TYPE_VNODE && f->vn && f->vn->ops && f->vn->ops->stat, 1)) {
            f->vn->ops->stat(f->vn, &st);
        } else if (f->type == FILE_TYPE_PIPE) {
            memset(&st, 0, sizeof(st));
            st.st_mode = S_IFIFO | 0600;
            st.st_nlink = 1;
            st.st_blksize = 4096;
        } else if (f->type == FILE_TYPE_SOCKET) {
            memset(&st, 0, sizeof(st));
            st.st_mode = S_IFSOCK | 0777;
            st.st_nlink = 1;
            st.st_blksize = 4096;
        } else if (f->type == FILE_TYPE_PTY_MASTER || f->type == FILE_TYPE_PTY_SLAVE) {
            pty_stat(f, &st);
        } else if (f->type == FILE_TYPE_MOUNTFD && f->mountfd && f->mountfd->root_vn &&
                   f->mountfd->root_vn->ops && f->mountfd->root_vn->ops->stat) {
            f->mountfd->root_vn->ops->stat(f->mountfd->root_vn, &st);
        } else if (f->vn && f->vn->ops && f->vn->ops->stat) {
            f->vn->ops->stat(f->vn, &st);
        } else {
            memset(&st, 0, sizeof(st));
            st.st_mode = S_IFREG | 0600;
            st.st_nlink = 1;
            st.st_blksize = 4096;
        }
        if (copy_to_user(a1, &st, sizeof(st)) < 0) return -EFAULT;
        return 0;
    }

    case SYS_fstatat: {
        int dirfd = (int)(int32_t)a0;
        int flags = (int)a3;
        struct kstat st;

        if (flags & AT_EMPTY_PATH) {
            char c0 = 1;
            if (copy_from_user(&c0, a1, 1) < 0) return -EFAULT;
            if (c0 == '\0') {
                file_t *f = fd_get(p->fdt, dirfd);
                if (!f) return -EBADF;
                if (f->type == FILE_TYPE_PTY_MASTER || f->type == FILE_TYPE_PTY_SLAVE) {
                    pty_stat(f, &st);
                } else if (f->vn && f->vn->ops && f->vn->ops->stat) {
                    f->vn->ops->stat(f->vn, &st);
                } else {
                    memset(&st, 0, sizeof(st));
                    st.st_mode = S_IFIFO | 0600;
                    st.st_blksize = 4096;
                }
                if (copy_to_user(a2, &st, sizeof(st)) < 0) return -EFAULT;
                return 0;
            }
        }
        char path[MAX_PATH];
        int cr = copy_str_from_user(path, a1, sizeof(path));
        if (cr < 0) return cr;
        int rc = 0;
        const char *base = resolve_dirfd_base_ptr(p, dirfd, path, &rc);
        if (rc < 0) return rc;
        vnode_t *vn = NULL;
        rc = smart_vfs_lookup(base, path, !(flags & AT_SYMLINK_NOFOLLOW), &vn, NULL);
        if (rc < 0) return rc;
        if (vn->ops && vn->ops->stat) vn->ops->stat(vn, &st);
        else memset(&st, 0, sizeof(st));
        vnode_unref(vn);
        if (copy_to_user(a2, &st, sizeof(st)) < 0) return -EFAULT;
        return 0;
    }

    case SYS_statx: {
        int dirfd = (int)(int32_t)a0;
        int flags = (int)a2;
        uint32_t req_mask = (uint32_t)a3;
        if ((flags & ~0x7900) != 0 || (flags & 0x6000) == 0x6000) return -EINVAL;
        if ((req_mask & 0x80000000U) != 0) return -EINVAL;
        struct kstat st;
        uint32_t fs_flags = 0;
        bool has_fs_flags = false;
        bool empty_fast = false;
        if (flags & AT_EMPTY_PATH) {
            char c0 = 1;
            if (copy_from_user(&c0, a1, 1) < 0) return -EFAULT;
            empty_fast = (c0 == '\0');
        }
        if (empty_fast) {
            file_t *f = fd_get(p->fdt, dirfd);
            if (!f) return -EBADF;
            if (f->type == FILE_TYPE_PTY_MASTER || f->type == FILE_TYPE_PTY_SLAVE) pty_stat(f, &st);
            else if (f->type == FILE_TYPE_MOUNTFD && f->mountfd && f->mountfd->root_vn &&
                     f->mountfd->root_vn->ops && f->mountfd->root_vn->ops->stat) {
                f->mountfd->root_vn->ops->stat(f->mountfd->root_vn, &st);
            } else if (f->vn && f->vn->ops && f->vn->ops->stat) {
                f->vn->ops->stat(f->vn, &st);
                if (S_ISREG(f->vn->mode) || S_ISDIR(f->vn->mode)) {
                    fs_flags = f->vn->fs_flags;
                    has_fs_flags = true;
                }
            } else {
                memset(&st, 0, sizeof(st));
                st.st_mode = S_IFIFO | 0600;
                st.st_blksize = 4096;
            }
        } else {
            char path[MAX_PATH];
            int cr = copy_str_from_user(path, a1, sizeof(path));
            if (cr < 0) return cr;
            int rc = 0;
            const char *base = resolve_dirfd_base_ptr(p, dirfd, path, &rc);
            if (rc < 0) return rc;
            vnode_t *vn = NULL;
            rc = smart_vfs_lookup(base, path, !(flags & AT_SYMLINK_NOFOLLOW), &vn, NULL);
            if (rc < 0) return rc;
            if (vn->ops && vn->ops->stat) vn->ops->stat(vn, &st);
            else memset(&st, 0, sizeof(st));
            if (S_ISREG(vn->mode) || S_ISDIR(vn->mode)) {
                fs_flags = vn->fs_flags;
                has_fs_flags = true;
            }
            vnode_unref(vn);
        }
        struct linux_statx sx;
        fill_statx_from_kstat(&st, fs_flags, has_fs_flags, &sx);
        if (copy_to_user(a4, &sx, sizeof(sx)) < 0) return -EFAULT;
        return 0;
    }

    case SYS_mknodat: {
        int dirfd = (int)(int32_t)a0;
        mode_t mode = (mode_t)a2;
        dev_t rdev = (dev_t)a3;
        char path[MAX_PATH];
        int rc = copy_str_from_user(path, a1, sizeof(path));
        if (rc < 0) return rc;
        mode_t ftype = mode & S_IFMT;
        if (ftype == 0) ftype = S_IFREG;
        if (ftype != S_IFREG && ftype != S_IFIFO && ftype != S_IFCHR &&
            ftype != S_IFBLK && ftype != S_IFSOCK) {
            return -EINVAL;
        }
        if ((ftype == S_IFCHR || ftype == S_IFBLK) && p->fsuid != 0) return -EPERM;
        const char *base = resolve_dirfd_base_ptr(p, dirfd, path, &rc);
        if (rc < 0) return rc;
        vnode_t *parent = NULL;
        char leaf[MAX_NAME + 1];
        char pdir[MAX_PATH];
        rc = vfs_lookup_parent(base, path, &parent, leaf, pdir);
        if (rc < 0) return rc;
        if (!S_ISDIR(parent->mode)) { vnode_unref(parent); return -ENOTDIR; }
        if (parent->ops && parent->ops->lookup) {
            vnode_t *evn = NULL;
            if (parent->ops->lookup(parent, leaf, &evn) == 0 && evn) {
                vnode_unref(evn);
                vnode_unref(parent);
                return -EEXIST;
            }
        }
        if (vfs_path_mount_flags(pdir) & MS_RDONLY) { vnode_unref(parent); return -EROFS; }
        if (vfs_check_perm(parent, 2 | 1, false) < 0) { vnode_unref(parent); return -EACCES; }
        if (!parent->ops || !parent->ops->create) { vnode_unref(parent); return -EROFS; }
        vnode_t *out = NULL;
        gid_t ngid = (parent->mode & 02000) ? parent->gid : p->fsgid;
        mode_t perm = (mode & ~p->umask) & 07777;
        if (p->fsuid != 0 && (perm & 02000) && !user_in_group(p, ngid)) {
            perm &= ~(mode_t)02000;
        }
        rc = parent->ops->create(parent, leaf, perm, &out);
        if (rc == 0 && out) {
            out->mode = ftype | perm;
            out->rdev = rdev;
            if (rdev != 0 || !S_ISREG(ftype)) out->unlink_dirty = 1;
            out->uid  = p->fsuid;
            out->gid  = ngid;
            if (g_inotify_active > 0) inotify_emit(parent->dev, parent->ino, IN_CREATE, 0, leaf);
            vnode_unref(out);
        }
        vnode_unref(parent);
        if (rc < 0) return rc;
        return 0;
    }

    case SYS_mkdirat: {
        int dirfd = (int)(int32_t)a0;
        char path[MAX_PATH];
        int rc = copy_str_from_user(path, a1, sizeof(path));
        if (rc < 0) return rc;
        const char *base = resolve_dirfd_base_ptr(p, dirfd, path, &rc);
        if (rc < 0) return rc;
        vnode_t *parent = NULL;
        char leaf[MAX_NAME + 1];
        char pdir[MAX_PATH];
        uint64_t pmflags = 0;
        rc = vfs_lookup_parent_mflags(base, path, &parent, leaf, pdir, &pmflags);
        if (rc < 0) return rc;
        if (!S_ISDIR(parent->mode)) { vnode_unref(parent); return -ENOTDIR; }
        if (parent->ops && parent->ops->lookup) {
            vnode_t *evn = NULL;
            if (parent->ops->lookup(parent, leaf, &evn) == 0 && evn) {
                vnode_unref(evn);
                vnode_unref(parent);
                return -EEXIST;
            }
        }
        if (pmflags & MS_RDONLY) { vnode_unref(parent); return -EROFS; }
        if (vfs_check_perm(parent, 2 | 1, false) < 0) { vnode_unref(parent); return -EACCES; }
        if (!parent->ops || !parent->ops->mkdir) { vnode_unref(parent); return -EROFS; }
        vnode_t *out = NULL;
        mode_t perm = ((mode_t)a2 & ~p->umask) & 07777;
        rc = parent->ops->mkdir(parent, leaf, perm, &out);
        if (rc == 0 && out) {
            out->mode = (out->mode & S_IFMT) | perm;
            out->uid  = p->fsuid;
            if (parent->mode & 02000) {
                out->gid = parent->gid;
                out->mode |= 02000;
            } else {
                out->gid = p->fsgid;
            }
            if (p->fsuid == 0 && vnode_is_tmpfs(out)) {
                size_t pdlen = strlen(pdir);
                size_t llen = strlen(leaf);
                char full_path[VFS_DCACHE_PATH_MAX];
                if (pdlen == 1 && pdir[0] == '/') {
                    if (1 + llen < VFS_DCACHE_PATH_MAX) {
                        full_path[0] = '/';
                        memcpy(full_path + 1, leaf, llen + 1);
                        vfs_dcache_put_dir(full_path, 1 + llen, out, pmflags);
                    }
                } else if (pdlen > 1 && pdlen + 1 + llen < VFS_DCACHE_PATH_MAX) {
                    memcpy(full_path, pdir, pdlen);
                    full_path[pdlen] = '/';
                    memcpy(full_path + pdlen + 1, leaf, llen + 1);
                    vfs_dcache_put_dir(full_path, pdlen + 1 + llen, out, pmflags);
                }
            }
            if (g_inotify_active > 0) inotify_emit(parent->dev, parent->ino, IN_CREATE | IN_ISDIR, 0, leaf);
            vnode_unref(out);
        }
        vnode_unref(parent);
        return rc;
    }

    case SYS_unlinkat: {
        int dirfd = (int)(int32_t)a0;
        char path[MAX_PATH];
        int flags = (int)a2;
        if (flags & ~AT_REMOVEDIR) return -EINVAL;
        int rc = copy_str_from_user(path, a1, sizeof(path));
        if (rc < 0) return rc;
        if (path[0] == '\0') return -ENOENT;
        /* Single-pass dcache parent fast path for absolute tmpfs unlink */
        if (__builtin_expect(!(flags & AT_REMOVEDIR) &&
                             g_inotify_active == 0 && g_xattr_count == 0 &&
                             path[0] == '/', 0)) {
            vnode_t *fp_dir = NULL;
            const char *fp_leaf = NULL;
            size_t fp_llen = 0;
            uint32_t fp_lhash = 0;
            uint64_t fp_mf = 0;
            if (vfs_lookup_parent_fast(p, path, (size_t)rc, &fp_dir, &fp_leaf, &fp_llen, &fp_lhash, &fp_mf) == 0 &&
                fp_dir && S_ISDIR(fp_dir->mode) && vnode_is_tmpfs(fp_dir) &&
                !(fp_mf & MS_RDONLY) && !(fp_dir->fs_flags & (0x10U | 0x20U)) &&
                (p->fsuid == 0 || vfs_check_perm(fp_dir, 2 | 1, false) == 0)) {
                return tmpfs_unlink_fast(fp_dir, fp_leaf, fp_llen, fp_lhash);
            }
        }
        /* Single-component relative tmpfs unlink fast path using cached cwd_vn */
        if (__builtin_expect(dirfd == AT_FDCWD && !(flags & AT_REMOVEDIR) &&
                             g_inotify_active == 0 && g_xattr_count == 0 &&
                             path[0] != '/' &&
                             !(path[0] == '.' && (path[1] == '\0' || (path[1] == '.' && path[2] == '\0'))), 0)) {
            const char *sl = path;
            while (*sl && *sl != '/') sl++;
            if (*sl == '\0') {
                vnode_t *cdir = NULL;
                uint64_t cmf = 0;
                if (vfs_get_cwd_dir(p, &cdir, &cmf) == 0 && cdir &&
                    S_ISDIR(cdir->mode) && vnode_is_tmpfs(cdir) &&
                    !(cmf & MS_RDONLY) && !(cdir->fs_flags & (0x10U | 0x20U)) &&
                    (p->fsuid == 0 || vfs_check_perm(cdir, 2 | 1, false) == 0)) {
                    size_t nlen = (size_t)(sl - path);
                    int urc = tmpfs_unlink_fast(cdir, path, nlen, tmpfs_hash_bytes(path, nlen));
                    vnode_unref(cdir);
                    return urc;
                }
                if (cdir) vnode_unref(cdir);
            }
        }
        if (flags & AT_REMOVEDIR) {
            size_t plen = strlen(path);
            while (plen > 0 && path[plen - 1] == '/') plen--;
            if (plen == 0) return -EBUSY; /* "/" */
            size_t comp_start = plen;
            while (comp_start > 0 && path[comp_start - 1] != '/') comp_start--;
            size_t clen = plen - comp_start;
            if (clen == 1 && path[comp_start] == '.') return -EINVAL;
            if (clen == 2 && path[comp_start] == '.' && path[comp_start + 1] == '.') return -ENOTEMPTY;
        }
        const char *base = resolve_dirfd_base_ptr(p, dirfd, path, &rc);
        if (rc < 0) return rc;
        vnode_t *parent = NULL;
        char leaf[MAX_NAME + 1];
        char pdir[MAX_PATH];
        uint64_t pmflags = 0;
        rc = vfs_lookup_parent_mflags(base, path, &parent, leaf,
                                      (flags & AT_REMOVEDIR) ? pdir : NULL, &pmflags);
        if (rc < 0) return rc;
        if (!S_ISDIR(parent->mode)) { vnode_unref(parent); return -ENOTDIR; }
        if (flags & AT_REMOVEDIR) {
            char tpath[MAX_PATH];
            if (strcmp(pdir, "/") == 0) ksnprintf(tpath, sizeof(tpath), "/%s", leaf);
            else ksnprintf(tpath, sizeof(tpath), "%s/%s", pdir, leaf);
            if (vfs_is_mounted_path(tpath)) { vnode_unref(parent); return -EBUSY; }
        }
        if (pmflags & MS_RDONLY) { vnode_unref(parent); return -EROFS; }
        if (vfs_check_perm(parent, 2 | 1, false) < 0) { vnode_unref(parent); return -EACCES; }
        if (parent->fs_flags & (0x10U | 0x20U)) { vnode_unref(parent); return -EPERM; }
        if (!parent->ops || !parent->ops->unlink) { vnode_unref(parent); return -EROFS; }
        dev_t tdev = 0;
        ino_t tino = 0;
        bool tis_dir = false;
        uint32_t tnlink = 1;
        bool has_target = false;
        bool need_prelookup = (g_inotify_active > 0) || xattr_has_entries() ||
                              !vnode_is_tmpfs(parent);
        if (need_prelookup && parent->ops->lookup) {
            vnode_t *tvn = NULL;
            if (parent->ops->lookup(parent, leaf, &tvn) == 0 && tvn) {
                if (tvn->fs_flags & (0x10U | 0x20U)) {
                    vnode_unref(tvn);
                    vnode_unref(parent);
                    return -EPERM;
                }
                tdev = tvn->dev;
                tino = tvn->ino;
                tis_dir = S_ISDIR(tvn->mode);
                tnlink = tvn->nlink;
                has_target = true;
                vnode_unref(tvn);
            }
        }
        rc = parent->ops->unlink(parent, leaf, (flags & AT_REMOVEDIR) != 0);
        if (rc == 0 && has_target) {
            if (tis_dir || tnlink <= 1) {
                xattr_purge_inode(tdev, tino);
            }
            if (g_inotify_active > 0) {
                inotify_emit(parent->dev, parent->ino, IN_DELETE | (tis_dir ? IN_ISDIR : 0), 0, leaf);
                if (!tis_dir) {
                    inotify_emit(tdev, tino, IN_ATTRIB, 0, NULL);
                }
                if (tis_dir || tnlink <= 1) {
                    inotify_emit(tdev, tino, IN_DELETE_SELF, 0, NULL);
                }
            }
        }
        vnode_unref(parent);
        return rc;
    }

    case SYS_chroot: {
        char path[MAX_PATH];
        int rc = copy_str_from_user(path, a0, sizeof(path));
        if (rc < 0) return rc;
        vnode_t *vn = NULL;
        rc = vfs_lookup_path(p->cwd, path, true, &vn, NULL);
        if (rc < 0) return rc;
        if (!S_ISDIR(vn->mode)) { vnode_unref(vn); return -ENOTDIR; }
        if (p->euid != 0) { vnode_unref(vn); return -EPERM; }
        vnode_unref(vn);
        return 0;
    }

    case SYS_linkat: {
        int olddirfd = (int)(int32_t)a0;
        int newdirfd = (int)(int32_t)a2;
        int flags    = (int)(int32_t)a4;
        if (flags & ~(AT_SYMLINK_FOLLOW | AT_EMPTY_PATH)) return -EINVAL;
        char oldp[MAX_PATH], newp[MAX_PATH];
        int rc = copy_str_from_user(oldp, a1, sizeof(oldp));
        if (rc < 0) return rc;
        rc = copy_str_from_user(newp, a3, sizeof(newp));
        if (rc < 0) return rc;
        char newbase[MAX_PATH];
        rc = resolve_dirfd_base(newdirfd, newp, newbase, sizeof(newbase));
        if (rc < 0) return rc;
        vnode_t *target = NULL, *parent = NULL;
        if ((flags & AT_EMPTY_PATH) && oldp[0] == '\0') {
            file_t *of = fd_get(p->fdt, olddirfd);
            if (!of || of->type != FILE_TYPE_VNODE || !of->vn) return -EBADF;
            target = of->vn;
            vnode_ref(target);
        } else {
            char oldbase[MAX_PATH];
            rc = resolve_dirfd_base(olddirfd, oldp, oldbase, sizeof(oldbase));
            if (rc < 0) return rc;
            rc = vfs_lookup_path(oldbase, oldp, (flags & AT_SYMLINK_FOLLOW) != 0, &target, NULL);
            if (rc < 0) return rc;
        }
        if (target->no_link) { vnode_unref(target); return -ENOENT; }
        if (S_ISDIR(target->mode)) { vnode_unref(target); return -EPERM; }
        char leaf[MAX_NAME + 1];
        char pdir[MAX_PATH];
        rc = vfs_lookup_parent(newbase, newp, &parent, leaf, pdir);
        if (rc < 0) { vnode_unref(target); return rc; }
        if (vfs_path_mount_flags(pdir) & MS_RDONLY) { vnode_unref(parent); vnode_unref(target); return -EROFS; }
        if (parent->dev != target->dev) { vnode_unref(parent); vnode_unref(target); return -EXDEV; }
        rc = (parent->ops && parent->ops->link) ? parent->ops->link(parent, leaf, target) : -EPERM;
        if (rc == 0 && g_inotify_active > 0) {
            inotify_emit(parent->dev, parent->ino, IN_CREATE, 0, leaf);
            inotify_emit(target->dev, target->ino, IN_ATTRIB, 0, NULL);
        }
        vnode_unref(parent);
        vnode_unref(target);
        return rc;
    }

    case SYS_symlinkat: {
        char target[MAX_PATH], linkp[MAX_PATH];
        int newdirfd = (int)(int32_t)a1;
        int rc = copy_str_from_user(target, a0, sizeof(target));
        if (rc < 0) return rc;
        rc = copy_str_from_user(linkp, a2, sizeof(linkp));
        if (rc < 0) return rc;
        char base[MAX_PATH];
        rc = resolve_dirfd_base(newdirfd, linkp, base, sizeof(base));
        if (rc < 0) return rc;
        vnode_t *parent = NULL;
        char leaf[MAX_NAME + 1];
        char pdir[MAX_PATH];
        rc = vfs_lookup_parent(base, linkp, &parent, leaf, pdir);
        if (rc < 0) return rc;
        if (vfs_path_mount_flags(pdir) & MS_RDONLY) { vnode_unref(parent); return -EROFS; }
        rc = (parent->ops && parent->ops->symlink) ? parent->ops->symlink(parent, leaf, target) : -EPERM;
        if (rc == 0 && g_inotify_active > 0) {
            inotify_emit(parent->dev, parent->ino, IN_CREATE, 0, leaf);
        }
        vnode_unref(parent);
        return rc;
    }

    case SYS_readlinkat: {
        int dirfd = (int)(int32_t)a0;
        char path[MAX_PATH];
        int rc = copy_str_from_user(path, a1, sizeof(path));
        if (rc < 0) return rc;
        vnode_t *vn = NULL;
        if (path[0] == '\0' && dirfd != AT_FDCWD) {
            file_t *df = fd_get(p->fdt, dirfd);
            if (!df || df->type != FILE_TYPE_VNODE || !df->vn) return -EBADF;
            vn = df->vn;
            vnode_ref(vn);
        } else {
            char base[MAX_PATH];
            rc = resolve_dirfd_base(dirfd, path, base, sizeof(base));
            if (rc < 0) return rc;
            rc = vfs_lookup_path(base, path, false, &vn, NULL);
            if (rc < 0) return rc;
        }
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
        uint32_t flags = (nr == SYS_renameat2) ? (uint32_t)a4 : 0;
        /* RENAME_NOREPLACE=1, RENAME_EXCHANGE=2, RENAME_WHITEOUT=4 */
        if (flags & ~7U) return -EINVAL;
        if ((flags & 2U) && (flags & (1U | 4U))) return -EINVAL;
        if (flags & 4U) return -EINVAL;
        char oldp[MAX_PATH], newp[MAX_PATH];
        int rc = copy_str_from_user(oldp, a1, sizeof(oldp));
        if (rc < 0) return rc;
        rc = copy_str_from_user(newp, a3, sizeof(newp));
        if (rc < 0) return rc;
        char obase[MAX_PATH], nbase[MAX_PATH];
        rc = resolve_dirfd_base(olddirfd, oldp, obase, sizeof(obase));
        if (rc < 0) return rc;
        rc = resolve_dirfd_base(newdirfd, newp, nbase, sizeof(nbase));
        if (rc < 0) return rc;
        vnode_t *odir = NULL, *ndir = NULL;
        char oleaf[MAX_NAME + 1], nleaf[MAX_NAME + 1];
        char opdir[MAX_PATH], npdir[MAX_PATH];
        rc = vfs_lookup_parent(obase, oldp, &odir, oleaf, opdir);
        if (rc < 0) return rc;
        rc = vfs_lookup_parent(nbase, newp, &ndir, nleaf, npdir);
        if (rc < 0) { vnode_unref(odir); return rc; }
        if ((vfs_path_mount_flags(opdir) & MS_RDONLY) || (vfs_path_mount_flags(npdir) & MS_RDONLY)) {
            vnode_unref(odir);
            vnode_unref(ndir);
            return -EROFS;
        }
        if (odir->dev != ndir->dev) {
            vnode_unref(odir);
            vnode_unref(ndir);
            return -EXDEV;
        }
        dev_t sdev = 0;
        ino_t sino = 0;
        bool sis_dir = false;
        bool has_src = false;
        if (odir->ops && odir->ops->lookup) {
            vnode_t *svn = NULL;
            if (odir->ops->lookup(odir, oleaf, &svn) == 0 && svn) {
                sdev = svn->dev;
                sino = svn->ino;
                sis_dir = S_ISDIR(svn->mode);
                has_src = true;
                vnode_unref(svn);
            }
        }
        if (has_src && sis_dir) {
            char src_full[MAX_PATH];
            if (strcmp(opdir, "/") == 0) ksnprintf(src_full, sizeof(src_full), "/%s", oleaf);
            else ksnprintf(src_full, sizeof(src_full), "%s/%s", opdir, oleaf);
            size_t slen = strlen(src_full);
            if (strcmp(npdir, src_full) == 0 ||
                (strncmp(npdir, src_full, slen) == 0 && npdir[slen] == '/')) {
                vnode_unref(odir);
                vnode_unref(ndir);
                return -EINVAL;
            }
        }
        if (flags & 1U /* RENAME_NOREPLACE */) {
            if (!has_src) {
                vnode_unref(odir);
                vnode_unref(ndir);
                return -ENOENT;
            }
            if (ndir->ops && ndir->ops->lookup) {
                vnode_t *dvn = NULL;
                if (ndir->ops->lookup(ndir, nleaf, &dvn) == 0 && dvn) {
                    vnode_unref(dvn);
                    vnode_unref(odir);
                    vnode_unref(ndir);
                    return -EEXIST;
                }
            }
        }
        if (flags & 2U /* RENAME_EXCHANGE */) {
            rc = (odir->ops && odir->ops->rename_exchange && odir->ops == ndir->ops)
                 ? odir->ops->rename_exchange(odir, oleaf, ndir, nleaf) : -EINVAL;
        } else {
            rc = (odir->ops && odir->ops->rename && odir->ops == ndir->ops)
                 ? odir->ops->rename(odir, oleaf, ndir, nleaf) : -EXDEV;
        }
        if (rc == 0 && g_inotify_active > 0) {
            uint32_t cookie = inotify_next_cookie();
            uint32_t dir_bit = sis_dir ? IN_ISDIR : 0;
            inotify_emit(odir->dev, odir->ino, IN_MOVED_FROM | dir_bit, cookie, oleaf);
            inotify_emit(ndir->dev, ndir->ino, IN_MOVED_TO | dir_bit, cookie, nleaf);
            if (has_src) {
                inotify_emit(sdev, sino, IN_MOVE_SELF, 0, NULL);
            }
        }
        vnode_unref(odir);
        vnode_unref(ndir);
        return rc;
    }

    case SYS_mount: {
        if (p->euid != 0) return -EPERM;
        uint64_t mflags = a3;
        char target[MAX_PATH], source[MAX_PATH], fstype[64];
        target[0] = source[0] = fstype[0] = '\0';
        int cr = copy_str_from_user(target, a1, sizeof(target));
        if (cr < 0) return cr;
        if (target[0] == '\0') return -ENOENT;

        char resolved[MAX_PATH];
        vnode_t *dir = NULL;
        int rc = vfs_lookup_path(p->cwd, target, true, &dir, resolved);
        if (rc < 0) return rc;
        bool target_is_dir = S_ISDIR(dir->mode);
        vnode_unref(dir);

        if (mflags & MS_REMOUNT) {
            if (!vfs_is_mounted_path(resolved)) return -EINVAL;
            return vfs_remount(resolved, mflags);
        }

        if (mflags & (MS_PRIVATE | MS_SLAVE | MS_SHARED)) {
            if (!target_is_dir) return -EINVAL;
            return 0;
        }

        if (mflags & MS_BIND) {
            if (!a0) return -EFAULT;
            cr = copy_str_from_user(source, a0, sizeof(source));
            if (cr < 0) return cr;
            if (source[0] == '\0') return -ENOENT;
            vnode_t *svn = NULL;
            char sresolved[MAX_PATH];
            rc = vfs_lookup_path(p->cwd, source, true, &svn, sresolved);
            if (rc < 0) return rc;
            if (S_ISDIR(svn->mode) != target_is_dir) {
                vnode_unref(svn);
                return -ENOTDIR;
            }
            const char *sft = vfs_path_fstype(sresolved);
            rc = vfs_mount_ex(sresolved, resolved, sft ? sft : "tmpfs", mflags, -1, svn);
            vnode_unref(svn);
            return rc;
        }

        if (mflags & MS_MOVE) {
            if (!a0) return -EFAULT;
            cr = copy_str_from_user(source, a0, sizeof(source));
            if (cr < 0) return cr;
            if (source[0] == '\0') return -ENOENT;
            if (!target_is_dir) return -ENOTDIR;
            vnode_t *svn = NULL;
            char sresolved[MAX_PATH];
            rc = vfs_lookup_path(p->cwd, source, true, &svn, sresolved);
            if (rc < 0) return rc;
            vnode_unref(svn);
            return vfs_move_mount(sresolved, resolved);
        }

        if (!target_is_dir) return -ENOTDIR;

        if (!a2) return -EINVAL;
        cr = copy_str_from_user(fstype, a2, sizeof(fstype));
        if (cr < 0) return (cr == -ENAMETOOLONG) ? -ENODEV : cr;
        if (fstype[0] == '\0') return -EINVAL;

        if (a0) {
            cr = copy_str_from_user(source, a0, sizeof(source));
            if (cr < 0) return cr;
        }

        vnode_t *new_root = NULL;
        int lidx = -1;
        char src_res[MAX_PATH];
        rc = mount_create_root_vn(p, fstype, a0 ? source : NULL, mflags,
                                  &new_root, &lidx, src_res, sizeof(src_res));
        if (rc < 0) return rc;
        rc = vfs_mount_ex(src_res, resolved, fstype, mflags, lidx, new_root);
        vnode_unref(new_root);
        return rc;
    }

    case SYS_fsopen: {
        uint32_t flags = (uint32_t)a1;
        if (flags & ~1U /* FSOPEN_CLOEXEC */) return -EINVAL;
        if (p->euid != 0) return -EPERM;
        if (!a0) return -EFAULT;
        char fstype[64];
        int cr = copy_str_from_user(fstype, a0, sizeof(fstype));
        if (cr < 0) return (cr == -ENAMETOOLONG) ? -ENODEV : cr;
        if (fstype[0] == '\0') return -ENODEV;
        if (!mount_fstype_supported(fstype, NULL, NULL, NULL, NULL)) return -ENODEV;

        kfsctx_t *ctx = (kfsctx_t *)kzalloc(sizeof(kfsctx_t));
        if (!ctx) return -ENOMEM;
        strncpy(ctx->fstype, fstype, sizeof(ctx->fstype) - 1);
        ctx->loop_idx = -1;

        file_t *f = file_alloc();
        if (!f) { kfree(ctx); return -ENOMEM; }
        f->type = FILE_TYPE_FSCTX;
        f->fsctx = ctx;
        int fd = fd_alloc(p->fdt, f, (flags & 1U) ? FD_CLOEXEC : 0, 0);
        if (fd < 0) { file_unref(f); return fd; }
        return fd;
    }

    case SYS_fsconfig: {
        int fd = (int)(int32_t)a0;
        uint32_t cmd = (uint32_t)a1;
        vaddr_t ukey = a2;
        vaddr_t uval = a3;
        int aux = (int)(int32_t)a4;

        if (fd < 0) return -EINVAL;
        file_t *f = fd_get(p->fdt, fd);
        if (!f) return -EBADF;
        if (f->type != FILE_TYPE_FSCTX || !f->fsctx) return -EINVAL;
        kfsctx_t *ctx = f->fsctx;

        if (cmd > 7U) return -EOPNOTSUPP;
        if (ctx->created) return -EBUSY;

        if (cmd == 6U /* FSCONFIG_CMD_CREATE */) {
            if (ukey || uval || aux != 0) return -EINVAL;
            if (ctx->is_reconf) return -EBUSY;
            vnode_t *root_vn = NULL;
            int lidx = -1;
            char src_res[MAX_PATH];
            int rc = mount_create_root_vn(p, ctx->fstype, ctx->source[0] ? ctx->source : NULL,
                                          ctx->mflags, &root_vn, &lidx, src_res, sizeof(src_res));
            if (rc < 0) return rc;
            strncpy(ctx->source, src_res, sizeof(ctx->source) - 1);
            ctx->source[sizeof(ctx->source) - 1] = '\0';
            ctx->root_vn = root_vn;
            ctx->loop_idx = lidx;
            ctx->created = true;
            return 0;
        }
        if (cmd == 7U /* FSCONFIG_CMD_RECONFIGURE */) {
            if (ukey || uval || aux != 0) return -EINVAL;
            if (!ctx->is_reconf) return -EBUSY;
            return vfs_remount(ctx->pick_target, ctx->mflags);
        }

        if (!ukey) return -EINVAL;
        char key[257];
        int cr = copy_str_from_user(key, ukey, sizeof(key));
        if (cr == -ENAMETOOLONG) return -EINVAL;
        if (cr < 0) return cr;
        if (key[0] == '\0') return -EINVAL;

        if (cmd == 0U /* FSCONFIG_SET_FLAG */) {
            if (uval != 0 || aux != 0) return -EINVAL;
            if (strcmp(key, "ro") == 0)              ctx->mflags |= MS_RDONLY;
            else if (strcmp(key, "rw") == 0)         ctx->mflags &= ~MS_RDONLY;
            else if (strcmp(key, "sync") == 0)       ctx->mflags |= MS_SYNCHRONOUS;
            else if (strcmp(key, "dirsync") == 0)    ctx->mflags |= MS_DIRSYNC;
            else if (strcmp(key, "nosuid") == 0)     ctx->mflags |= MS_NOSUID;
            else if (strcmp(key, "nodev") == 0)      ctx->mflags |= MS_NODEV;
            else if (strcmp(key, "noexec") == 0)     ctx->mflags |= MS_NOEXEC;
            else if (strcmp(key, "noatime") == 0)    ctx->mflags |= MS_NOATIME;
            else if (strcmp(key, "nodiratime") == 0) ctx->mflags |= MS_NODIRATIME;
            else if (strcmp(key, "relatime") == 0)   ctx->mflags |= MS_RELATIME;
            else if (strcmp(key, "strictatime") == 0)ctx->mflags |= MS_STRICTATIME;
            else if (strcmp(key, "silent") == 0)     ctx->mflags |= MS_SILENT;
            else if (strcmp(key, "user_xattr") == 0 || strcmp(key, "nouser_xattr") == 0 ||
                     strcmp(key, "acl") == 0 || strcmp(key, "noacl") == 0 ||
                     strcmp(key, "nobarrier") == 0 || strcmp(key, "barrier") == 0 ||
                     strcmp(key, "noauto_da_alloc") == 0 || strcmp(key, "nodelalloc") == 0) {
                /* accepted no-op mount flag */
            } else {
                return -EINVAL;
            }
            return 0;
        }
        if (cmd == 1U /* FSCONFIG_SET_STRING */) {
            if (!uval || aux != 0) return -EINVAL;
            char val[257];
            cr = copy_str_from_user(val, uval, sizeof(val));
            if (cr == -ENAMETOOLONG) return -EINVAL;
            if (cr < 0) return cr;
            if (strcmp(key, "source") == 0) {
                if (ctx->is_reconf) return -EINVAL;
                strncpy(ctx->source, val, sizeof(ctx->source) - 1);
                ctx->source[sizeof(ctx->source) - 1] = '\0';
                return 0;
            }
            if (strcmp(key, "sync") == 0) {
                if (strcmp(val, "true") == 0 || strcmp(val, "1") == 0)
                    ctx->mflags |= MS_SYNCHRONOUS;
                else if (strcmp(val, "false") == 0 || strcmp(val, "0") == 0)
                    ctx->mflags &= ~MS_SYNCHRONOUS;
                else
                    return -EINVAL;
                return 0;
            }
            if (strcmp(key, "size") == 0 || strcmp(key, "nr_blocks") == 0 ||
                strcmp(key, "nr_inodes") == 0 || strcmp(key, "mode") == 0 ||
                strcmp(key, "uid") == 0 || strcmp(key, "gid") == 0 ||
                strcmp(key, "errors") == 0 || strcmp(key, "data") == 0 ||
                strcmp(key, "barrier") == 0 || strcmp(key, "commit") == 0 ||
                strcmp(key, "iocharset") == 0 || strcmp(key, "codepage") == 0 ||
                strcmp(key, "umask") == 0 || strcmp(key, "dmask") == 0 ||
                strcmp(key, "fmask") == 0) {
                return 0;
            }
            return -EINVAL;
        }
        if (cmd == 2U /* FSCONFIG_SET_BINARY */) {
            if (!uval || aux <= 0 || aux > 1048576) return -EINVAL;
            uint8_t probe = 0;
            if (copy_from_user(&probe, uval, 1) < 0) return -EFAULT;
            return -EINVAL;
        }
        if (cmd == 3U /* FSCONFIG_SET_PATH */ || cmd == 4U /* FSCONFIG_SET_PATH_EMPTY */) {
            if (!uval) return -EINVAL;
            if (aux < 0 && aux != AT_FDCWD) return -EINVAL;
            char pval[MAX_PATH];
            cr = copy_str_from_user(pval, uval, sizeof(pval));
            if (cr < 0) return cr;
            char resolved[MAX_PATH];
            if (cmd == 4U && pval[0] == '\0') {
                if (aux == AT_FDCWD) {
                    strncpy(resolved, p->cwd, sizeof(resolved) - 1);
                    resolved[sizeof(resolved) - 1] = '\0';
                } else {
                    file_t *af = fd_get(p->fdt, aux);
                    if (!af) return -EBADF;
                    if (af->type == FILE_TYPE_VNODE && af->path[0]) {
                        strncpy(resolved, af->path, sizeof(resolved) - 1);
                        resolved[sizeof(resolved) - 1] = '\0';
                    } else if (af->type == FILE_TYPE_MOUNTFD && af->mountfd && af->mountfd->attached_path[0]) {
                        strncpy(resolved, af->mountfd->attached_path, sizeof(resolved) - 1);
                        resolved[sizeof(resolved) - 1] = '\0';
                    } else {
                        return -EBADF;
                    }
                }
            } else {
                if (pval[0] == '\0') return -ENOENT;
                char base[MAX_PATH];
                int rc = resolve_dirfd_base(aux, pval, base, sizeof(base));
                if (rc < 0) return rc;
                vnode_t *vn = NULL;
                rc = vfs_lookup_path(base, pval, true, &vn, resolved);
                if (rc < 0) return rc;
                vnode_unref(vn);
            }
            if (strcmp(key, "source") == 0) {
                if (ctx->is_reconf) return -EINVAL;
                strncpy(ctx->source, resolved, sizeof(ctx->source) - 1);
                ctx->source[sizeof(ctx->source) - 1] = '\0';
                return 0;
            }
            return -EOPNOTSUPP;
        }
        if (cmd == 5U /* FSCONFIG_SET_FD */) {
            if (uval != 0 || aux < 0) return -EINVAL;
            file_t *af = fd_get(p->fdt, aux);
            if (!af) return -EBADF;
            if (strcmp(key, "source") == 0) {
                if (ctx->is_reconf || af->type != FILE_TYPE_VNODE || !af->path[0]) return -EINVAL;
                strncpy(ctx->source, af->path, sizeof(ctx->source) - 1);
                ctx->source[sizeof(ctx->source) - 1] = '\0';
                return 0;
            }
            return -EOPNOTSUPP;
        }
        return -EINVAL;
    }

    case SYS_fsmount: {
        int fs_fd = (int)(int32_t)a0;
        uint32_t flags = (uint32_t)a1;
        uint32_t attr_flags = (uint32_t)a2;
        if (p->euid != 0) return -EPERM;
        if (flags & ~1U /* FSMOUNT_CLOEXEC */) return -EINVAL;
        if (attr_flags & ~0x002000FFU) return -EINVAL;
        uint32_t atime_bits = attr_flags & 0x70U;
        if (atime_bits != 0x00U && atime_bits != 0x10U && atime_bits != 0x20U) return -EINVAL;

        file_t *f = fd_get(p->fdt, fs_fd);
        if (!f) return -EBADF;
        if (f->type != FILE_TYPE_FSCTX || !f->fsctx) return -EINVAL;
        kfsctx_t *ctx = f->fsctx;
        if (!ctx->created || ctx->mounted || !ctx->root_vn) return -EINVAL;

        uint64_t mf_flags = ctx->mflags | mount_attr_bits_to_ms(attr_flags);
        if (atime_bits == 0x00U) { mf_flags &= ~(MS_NOATIME | MS_STRICTATIME); mf_flags |= MS_RELATIME; }
        else if (atime_bits == 0x10U) { mf_flags &= ~(MS_RELATIME | MS_STRICTATIME); mf_flags |= MS_NOATIME; }
        else if (atime_bits == 0x20U) { mf_flags &= ~(MS_RELATIME | MS_NOATIME); mf_flags |= MS_STRICTATIME; }

        kmountfd_t *mf = (kmountfd_t *)kzalloc(sizeof(kmountfd_t));
        if (!mf) return -ENOMEM;
        mf->root_vn = ctx->root_vn;
        vnode_ref(mf->root_vn);
        strncpy(mf->source, ctx->source, sizeof(mf->source) - 1);
        strncpy(mf->fstype, ctx->fstype, sizeof(mf->fstype) - 1);
        mf->mflags = mf_flags;
        mf->loop_idx = ctx->loop_idx;
        mf->detached = true;

        ctx->loop_idx = -1;
        ctx->mounted = true;

        file_t *nf = file_alloc();
        if (!nf) { mountfd_close(mf); return -ENOMEM; }
        nf->type = FILE_TYPE_MOUNTFD;
        nf->mountfd = mf;
        int mfd = fd_alloc(p->fdt, nf, (flags & 1U) ? FD_CLOEXEC : 0, 0);
        if (mfd < 0) { file_unref(nf); return mfd; }
        return mfd;
    }

    case SYS_fspick: {
        int dfd = (int)(int32_t)a0;
        uint32_t flags = (uint32_t)a2;
        if (flags & ~0x0FU) return -EINVAL;
        if (p->euid != 0) return -EPERM;
        char path[MAX_PATH];
        int cr = copy_str_from_user(path, a1, sizeof(path));
        if (cr < 0) return cr;

        char resolved[MAX_PATH];
        if ((flags & 0x08U /* FSPICK_EMPTY_PATH */) && path[0] == '\0') {
            if (dfd == AT_FDCWD) {
                strncpy(resolved, p->cwd, sizeof(resolved) - 1);
                resolved[sizeof(resolved) - 1] = '\0';
            } else {
                file_t *df = fd_get(p->fdt, dfd);
                if (!df) return -EBADF;
                if (df->type == FILE_TYPE_MOUNTFD && df->mountfd && df->mountfd->attached_path[0]) {
                    strncpy(resolved, df->mountfd->attached_path, sizeof(resolved) - 1);
                    resolved[sizeof(resolved) - 1] = '\0';
                } else if (df->type == FILE_TYPE_VNODE && df->path[0]) {
                    strncpy(resolved, df->path, sizeof(resolved) - 1);
                    resolved[sizeof(resolved) - 1] = '\0';
                } else {
                    return -EBADF;
                }
            }
        } else {
            if (path[0] == '\0') return -ENOENT;
            char base[MAX_PATH];
            int rc = resolve_dirfd_base(dfd, path, base, sizeof(base));
            if (rc < 0) return rc;
            vnode_t *vn = NULL;
            rc = vfs_lookup_path(base, path, !(flags & 0x02U /* FSPICK_SYMLINK_NOFOLLOW */), &vn, resolved);
            if (rc < 0) return rc;
            vnode_unref(vn);
        }

        char mtarget[MAX_PATH], fstype[64];
        uint64_t mflags = 0;
        if (vfs_path_mount_info(resolved, mtarget, sizeof(mtarget), fstype, sizeof(fstype), &mflags) < 0) {
            return -EINVAL;
        }
        kfsctx_t *ctx = (kfsctx_t *)kzalloc(sizeof(kfsctx_t));
        if (!ctx) return -ENOMEM;
        strncpy(ctx->fstype, fstype, sizeof(ctx->fstype) - 1);
        strncpy(ctx->pick_target, mtarget, sizeof(ctx->pick_target) - 1);
        ctx->mflags = mflags;
        ctx->is_reconf = true;
        ctx->loop_idx = -1;

        file_t *nf = file_alloc();
        if (!nf) { kfree(ctx); return -ENOMEM; }
        nf->type = FILE_TYPE_FSCTX;
        nf->fsctx = ctx;
        int fd = fd_alloc(p->fdt, nf, (flags & 1U /* FSPICK_CLOEXEC */) ? FD_CLOEXEC : 0, 0);
        if (fd < 0) { file_unref(nf); return fd; }
        return fd;
    }

    case SYS_open_tree: {
        int dfd = (int)(int32_t)a0;
        uint32_t flags = (uint32_t)a2;
        const uint32_t valid_mask = 1U /* OPEN_TREE_CLONE */ | O_CLOEXEC |
                                    AT_EMPTY_PATH | 0x0800U /* AT_NO_AUTOMOUNT */ |
                                    0x8000U /* AT_RECURSIVE */ | AT_SYMLINK_NOFOLLOW;
        if (flags & ~valid_mask) return -EINVAL;
        if ((flags & 0x8000U) && !(flags & 1U)) return -EINVAL;
        if ((flags & 1U) && p->euid != 0) return -EPERM;

        char path[MAX_PATH];
        int cr = copy_str_from_user(path, a1, sizeof(path));
        if (cr < 0) return cr;

        vnode_t *vn = NULL;
        char resolved[MAX_PATH];
        if ((flags & AT_EMPTY_PATH) && path[0] == '\0') {
            if (dfd == AT_FDCWD) {
                int rc = vfs_lookup_path("/", p->cwd, true, &vn, resolved);
                if (rc < 0) return rc;
            } else {
                file_t *df = fd_get(p->fdt, dfd);
                if (!df) return -EBADF;
                if (df->type == FILE_TYPE_MOUNTFD && df->mountfd && df->mountfd->root_vn) {
                    vn = df->mountfd->root_vn;
                    vnode_ref(vn);
                    strncpy(resolved, df->mountfd->attached_path[0] ? df->mountfd->attached_path : df->mountfd->source,
                            sizeof(resolved) - 1);
                    resolved[sizeof(resolved) - 1] = '\0';
                } else if (df->type == FILE_TYPE_VNODE && df->vn) {
                    vn = df->vn;
                    vnode_ref(vn);
                    strncpy(resolved, df->path, sizeof(resolved) - 1);
                    resolved[sizeof(resolved) - 1] = '\0';
                } else {
                    return -EBADF;
                }
            }
        } else {
            if (path[0] == '\0') return -ENOENT;
            char base[MAX_PATH];
            int rc = resolve_dirfd_base(dfd, path, base, sizeof(base));
            if (rc < 0) return rc;
            rc = vfs_lookup_path(base, path, !(flags & AT_SYMLINK_NOFOLLOW), &vn, resolved);
            if (rc < 0) return rc;
        }

        char fstype[64];
        uint64_t mflags = 0;
        if (vfs_path_mount_info(resolved, NULL, 0, fstype, sizeof(fstype), &mflags) < 0) {
            strcpy(fstype, "tmpfs");
            mflags = 0;
        }

        kmountfd_t *mf = (kmountfd_t *)kzalloc(sizeof(kmountfd_t));
        if (!mf) { vnode_unref(vn); return -ENOMEM; }
        mf->root_vn = vn; /* takes ownership of vn ref */
        strncpy(mf->source, resolved, sizeof(mf->source) - 1);
        strncpy(mf->fstype, fstype, sizeof(mf->fstype) - 1);
        mf->mflags = mflags;
        mf->loop_idx = -1;
        if (flags & 1U /* OPEN_TREE_CLONE */) {
            mf->detached = true;
        } else {
            mf->detached = false;
            strncpy(mf->attached_path, resolved, sizeof(mf->attached_path) - 1);
        }

        file_t *nf = file_alloc();
        if (!nf) { mountfd_close(mf); return -ENOMEM; }
        nf->type = FILE_TYPE_MOUNTFD;
        nf->mountfd = mf;
        int fd = fd_alloc(p->fdt, nf, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0, 0);
        if (fd < 0) { file_unref(nf); return fd; }
        return fd;
    }

    case SYS_move_mount: {
        int from_dfd = (int)(int32_t)a0;
        int to_dfd   = (int)(int32_t)a2;
        uint32_t flags = (uint32_t)a4;
        if (flags & ~0x0377U) return -EINVAL;
        if (p->euid != 0) return -EPERM;

        char from_path[MAX_PATH], to_path[MAX_PATH];
        int cr = copy_str_from_user(from_path, a1, sizeof(from_path));
        if (cr < 0) return cr;
        cr = copy_str_from_user(to_path, a3, sizeof(to_path));
        if (cr < 0) return cr;

        /* Resolve destination */
        vnode_t *to_vn = NULL;
        char to_resolved[MAX_PATH];
        if ((flags & 0x0040U /* MOVE_MOUNT_T_EMPTY_PATH */) && to_path[0] == '\0') {
            if (to_dfd == AT_FDCWD) {
                int rc = vfs_lookup_path("/", p->cwd, true, &to_vn, to_resolved);
                if (rc < 0) return rc;
            } else {
                file_t *tf = fd_get(p->fdt, to_dfd);
                if (!tf) return -EBADF;
                if (tf->type == FILE_TYPE_MOUNTFD && tf->mountfd && tf->mountfd->root_vn && tf->mountfd->attached_path[0]) {
                    to_vn = tf->mountfd->root_vn;
                    vnode_ref(to_vn);
                    strncpy(to_resolved, tf->mountfd->attached_path, sizeof(to_resolved) - 1);
                    to_resolved[sizeof(to_resolved) - 1] = '\0';
                } else if (tf->type == FILE_TYPE_VNODE && tf->vn && tf->path[0]) {
                    to_vn = tf->vn;
                    vnode_ref(to_vn);
                    strncpy(to_resolved, tf->path, sizeof(to_resolved) - 1);
                    to_resolved[sizeof(to_resolved) - 1] = '\0';
                } else {
                    return -EINVAL;
                }
            }
        } else {
            if (to_path[0] == '\0') return -ENOENT;
            char tbase[MAX_PATH];
            int rc = resolve_dirfd_base(to_dfd, to_path, tbase, sizeof(tbase));
            if (rc < 0) return rc;
            bool t_follow = (flags & 0x0010U /* MOVE_MOUNT_T_SYMLINKS */) != 0;
            rc = vfs_lookup_path(tbase, to_path, t_follow, &to_vn, to_resolved);
            if (rc < 0) return rc;
            if (!t_follow && S_ISLNK(to_vn->mode)) { vnode_unref(to_vn); return -ENOTDIR; }
        }

        int rc = -EINVAL;
        if ((flags & 0x0004U /* MOVE_MOUNT_F_EMPTY_PATH */) && from_path[0] == '\0') {
            file_t *ff = fd_get(p->fdt, from_dfd);
            if (!ff) { vnode_unref(to_vn); return -EBADF; }
            if (ff->type == FILE_TYPE_MOUNTFD && ff->mountfd && ff->mountfd->root_vn) {
                kmountfd_t *mf = ff->mountfd;
                if (mf->detached) {
                    if (S_ISDIR(mf->root_vn->mode) != S_ISDIR(to_vn->mode)) {
                        vnode_unref(to_vn);
                        return -ENOTDIR;
                    }
                    rc = vfs_mount_ex(mf->source[0] ? mf->source : mf->fstype,
                                      to_resolved, mf->fstype, mf->mflags,
                                      mf->loop_idx, mf->root_vn);
                    if (rc == 0) {
                        mf->detached = false;
                        mf->loop_idx = -1;
                        strncpy(mf->attached_path, to_resolved, sizeof(mf->attached_path) - 1);
                        mf->attached_path[sizeof(mf->attached_path) - 1] = '\0';
                    }
                } else {
                    if (!mf->attached_path[0]) rc = -EINVAL;
                    else {
                        rc = vfs_move_mount(mf->attached_path, to_resolved);
                        if (rc == 0) {
                            strncpy(mf->attached_path, to_resolved, sizeof(mf->attached_path) - 1);
                            mf->attached_path[sizeof(mf->attached_path) - 1] = '\0';
                        }
                    }
                }
            } else if (ff->type == FILE_TYPE_VNODE && ff->vn && ff->path[0]) {
                rc = vfs_move_mount(ff->path, to_resolved);
            } else {
                rc = -EINVAL;
            }
        } else {
            if (from_path[0] == '\0') { vnode_unref(to_vn); return -ENOENT; }
            char fbase[MAX_PATH];
            rc = resolve_dirfd_base(from_dfd, from_path, fbase, sizeof(fbase));
            if (rc < 0) { vnode_unref(to_vn); return rc; }
            vnode_t *fvn = NULL;
            char from_resolved[MAX_PATH];
            bool f_follow = (flags & 0x0001U /* MOVE_MOUNT_F_SYMLINKS */) != 0;
            rc = vfs_lookup_path(fbase, from_path, f_follow, &fvn, from_resolved);
            if (rc < 0) { vnode_unref(to_vn); return rc; }
            vnode_unref(fvn);
            rc = vfs_move_mount(from_resolved, to_resolved);
        }
        vnode_unref(to_vn);
        return rc;
    }

    case SYS_mount_setattr: {
        int dfd = (int)(int32_t)a0;
        uint32_t flags = (uint32_t)a2;
        size_t usize = (size_t)a4;
        const uint32_t valid_flags = AT_EMPTY_PATH | 0x8000U /* AT_RECURSIVE */ |
                                     AT_SYMLINK_NOFOLLOW | 0x0800U /* AT_NO_AUTOMOUNT */;
        if (flags & ~valid_flags) return -EINVAL;
        if (usize < 32 || usize > 4096) return (usize > 4096) ? -E2BIG : -EINVAL;
        if (p->euid != 0) return -EPERM;

        struct {
            uint64_t attr_set;
            uint64_t attr_clr;
            uint64_t propagation;
            uint64_t userns_fd;
        } attr;
        if (copy_from_user(&attr, a3, sizeof(attr)) < 0) return -EFAULT;
        if (usize > sizeof(attr)) {
            uint8_t extra[64];
            size_t rem = usize - sizeof(attr);
            vaddr_t ptr = a3 + sizeof(attr);
            while (rem > 0) {
                size_t ch = MIN(rem, sizeof(extra));
                if (copy_from_user(extra, ptr, ch) < 0) return -EFAULT;
                for (size_t i = 0; i < ch; i++) {
                    if (extra[i] != 0) return -E2BIG;
                }
                ptr += ch;
                rem -= ch;
            }
        }

        const uint64_t valid_attr = 0x002000FFULL;
        if ((attr.attr_set & ~valid_attr) || (attr.attr_clr & ~valid_attr)) {
            if ((attr.attr_set | attr.attr_clr) & 0x00100000ULL /* MOUNT_ATTR_IDMAP */) {
                return -EINVAL;
            }
            return -EINVAL;
        }
        if (attr.userns_fd != 0) return -EINVAL;
        if (attr.propagation != 0 &&
            attr.propagation != (1ULL << 17) /* MS_UNBINDABLE */ &&
            attr.propagation != MS_PRIVATE &&
            attr.propagation != MS_SLAVE &&
            attr.propagation != MS_SHARED) {
            return -EINVAL;
        }

        uint64_t clr_ms = mount_attr_bits_to_ms(attr.attr_clr);
        uint64_t set_ms = mount_attr_bits_to_ms(attr.attr_set);
        uint64_t atime_clr = attr.attr_clr & 0x70ULL;
        uint64_t atime_set = attr.attr_set & 0x70ULL;
        if (atime_clr != 0 || atime_set != 0) {
            if (atime_clr != 0x70ULL) return -EINVAL;
            if (atime_set != 0x00ULL && atime_set != 0x10ULL && atime_set != 0x20ULL) return -EINVAL;
            clr_ms |= (MS_RELATIME | MS_NOATIME | MS_STRICTATIME);
            if (atime_set == 0x00ULL) set_ms |= MS_RELATIME;
            else if (atime_set == 0x10ULL) set_ms |= MS_NOATIME;
            else if (atime_set == 0x20ULL) set_ms |= MS_STRICTATIME;
        }

        char path[MAX_PATH];
        int cr = copy_str_from_user(path, a1, sizeof(path));
        if (cr < 0) return cr;

        if ((flags & AT_EMPTY_PATH) && path[0] == '\0') {
            if (dfd == AT_FDCWD) {
                return vfs_mount_setattr(p->cwd, clr_ms, set_ms, (flags & 0x8000U) != 0);
            }
            file_t *df = fd_get(p->fdt, dfd);
            if (!df) return -EBADF;
            if (df->type == FILE_TYPE_MOUNTFD && df->mountfd) {
                if (df->mountfd->detached) {
                    df->mountfd->mflags = (df->mountfd->mflags & ~clr_ms) | set_ms;
                    return 0;
                }
                if (!df->mountfd->attached_path[0]) return -EINVAL;
                return vfs_mount_setattr(df->mountfd->attached_path, clr_ms, set_ms, (flags & 0x8000U) != 0);
            }
            if (df->type == FILE_TYPE_VNODE && df->path[0]) {
                return vfs_mount_setattr(df->path, clr_ms, set_ms, (flags & 0x8000U) != 0);
            }
            return -EINVAL;
        }
        if (path[0] == '\0') return -ENOENT;
        char base[MAX_PATH];
        int rc = resolve_dirfd_base(dfd, path, base, sizeof(base));
        if (rc < 0) return rc;
        vnode_t *vn = NULL;
        char resolved[MAX_PATH];
        rc = vfs_lookup_path(base, path, !(flags & AT_SYMLINK_NOFOLLOW), &vn, resolved);
        if (rc < 0) return rc;
        vnode_unref(vn);
        return vfs_mount_setattr(resolved, clr_ms, set_ms, (flags & 0x8000U) != 0);
    }

    case SYS_umount2: {
        if (p->euid != 0) return -EPERM;
        int uflags = (int)(int32_t)a1;
        if (uflags & ~(MNT_FORCE | MNT_DETACH | MNT_EXPIRE | UMOUNT_NOFOLLOW)) return -EINVAL;
        if ((uflags & MNT_EXPIRE) && (uflags & (MNT_FORCE | MNT_DETACH))) return -EINVAL;
        char target[MAX_PATH];
        int cr = copy_str_from_user(target, a0, sizeof(target));
        if (cr < 0) return cr;
        if (target[0] == '\0') return -ENOENT;
        vnode_t *vn = NULL;
        char resolved[MAX_PATH];
        bool follow = !(uflags & UMOUNT_NOFOLLOW);
        int rc = vfs_lookup_path_noexpire(p->cwd, target, follow, &vn, resolved);
        if (rc < 0) return rc;
        if (!follow && S_ISLNK(vn->mode)) {
            vnode_unref(vn);
            return -EINVAL;
        }
        vnode_unref(vn);
        return vfs_umount_ex(resolved, uflags);
    }

    case SYS_faccessat:
    case SYS_faccessat2: {
        int dirfd = (int)(int32_t)a0;
        int mode  = (int)(int32_t)a2;
        int flags = (nr == SYS_faccessat2) ? (int)(int32_t)a3 : 0;
        if ((mode & ~7) != 0) return -EINVAL;
        if ((flags & ~(AT_EACCESS | AT_SYMLINK_NOFOLLOW)) != 0) return -EINVAL;
        char path[MAX_PATH];
        int rc = copy_str_from_user(path, a1, sizeof(path));
        if (rc < 0) return rc;
        const char *base = resolve_dirfd_base_ptr(p, dirfd, path, &rc);
        if (rc < 0) return rc;
        vnode_t *vn = NULL;
        char resolved[MAX_PATH];
        bool use_real_id = !(flags & AT_EACCESS);
        rc = vfs_lookup_path_ex(base, path, !(flags & AT_SYMLINK_NOFOLLOW), use_real_id, &vn, resolved);
        if (rc == -ENOENT) {
            rc = smart_vfs_lookup(base, path, !(flags & AT_SYMLINK_NOFOLLOW), &vn, resolved);
        }
        if (rc < 0) return rc;
        uint64_t mf = vfs_path_mount_flags(resolved);
        int perm_rc = 0;
        if ((mode & 2) && !S_ISCHR(vn->mode) && !S_ISBLK(vn->mode) && !S_ISFIFO(vn->mode) && (mf & MS_RDONLY)) {
            perm_rc = -EROFS;
        } else if ((mode & 1) && !S_ISDIR(vn->mode) && (mf & MS_NOEXEC)) {
            perm_rc = -EACCES;
        } else {
            perm_rc = vfs_check_perm(vn, mode, !(flags & AT_EACCESS));
        }
        vnode_unref(vn);
        return perm_rc;
    }

    case SYS_truncate: {
        char path[MAX_PATH];
        int rc = copy_str_from_user(path, a0, sizeof(path));
        if (rc < 0) return rc;
        off_t len = (off_t)a1;
        if (len < 0) return -EINVAL;
        char resolved[MAX_PATH];
        vnode_t *vn = NULL;
        rc = vfs_lookup_path(p->cwd, path, true, &vn, resolved);
        if (rc < 0) return rc;
        if (S_ISDIR(vn->mode)) { vnode_unref(vn); return -EISDIR; }
        if (!S_ISREG(vn->mode)) { vnode_unref(vn); return -EINVAL; }
        if (vfs_path_mount_flags(resolved) & MS_RDONLY) { vnode_unref(vn); return -EROFS; }
        if (vfs_check_perm(vn, 2, false) < 0) { vnode_unref(vn); return -EACCES; }
        rc = (vn->ops && vn->ops->truncate) ? vn->ops->truncate(vn, len) : -EINVAL;
        if (rc == 0 && g_inotify_active > 0) inotify_emit_path(resolved, vn, IN_MODIFY);
        vnode_unref(vn);
        return rc;
    }

    case SYS_ftruncate: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f || (f->flags & O_PATH)) return -EBADF;
        if (f->type != FILE_TYPE_VNODE || !f->vn || !S_ISREG(f->vn->mode)) return -EINVAL;
        if (!file_can_write_mode(f)) return -EINVAL;
        if (f->path[0] && (vfs_path_mount_flags(f->path) & MS_RDONLY)) return -EROFS;
        off_t len = (off_t)a1;
        if (len < 0) return -EINVAL;
        if (f->is_memfd) {
            if (f->memfd_seals & F_SEAL_WRITE) return -EPERM;
            if ((f->memfd_seals & F_SEAL_SHRINK) && len < f->vn->size) return -EPERM;
            if ((f->memfd_seals & F_SEAL_GROW)   && len > f->vn->size) return -EPERM;
        }
        int trc = (f->vn->ops && f->vn->ops->truncate) ? f->vn->ops->truncate(f->vn, len) : -EINVAL;
        if (trc == 0 && g_inotify_active > 0) inotify_emit_path(f->path, f->vn, IN_MODIFY);
        return trc;
    }

    case SYS_fcntl: {
        int fd = (int)(int32_t)a0, cmd = (int)(int32_t)a1;
        if (fd < 0 || fd >= MAX_FD || !p->fdt->entries[fd].file) return -EBADF;
        file_t *f = p->fdt->entries[fd].file;
        switch (cmd) {
        case 0: /* F_DUPFD */
        case 1030: { /* F_DUPFD_CLOEXEC */
            int64_t min_fd = (int64_t)a2;
            if (min_fd < 0 || (uint64_t)min_fd >= MAX_FD || (uint64_t)min_fd >= p->rlimits[7].rlim_cur) {
                return -EINVAL;
            }
            file_ref(f);
            uint32_t fl = (cmd == 1030) ? FD_CLOEXEC : 0;
            int nfd = fd_alloc(p->fdt, f, fl, (int)min_fd);
            if (nfd < 0) { file_unref(f); return nfd; }
            return nfd;
        }
        case 1: /* F_GETFD */
            return (int64_t)(p->fdt->entries[fd].fd_flags & FD_CLOEXEC);
        case 2: /* F_SETFD */
            p->fdt->entries[fd].fd_flags = (uint32_t)a2 & FD_CLOEXEC;
            return 0;
        case 3: /* F_GETFL */
            return (int64_t)f->flags;
        case 4: { /* F_SETFL */
            if (f->flags & O_PATH) return -EBADF;
            uint32_t settable = O_APPEND | O_NONBLOCK | O_DIRECT | O_NOATIME;
            f->flags = (f->flags & ~settable) | ((uint32_t)a2 & settable);
            if (f->type == FILE_TYPE_SOCKET && f->sock) {
                ksocket_set_nonblock(f->sock, (f->flags & O_NONBLOCK) != 0);
            }
            return 0;
        }
        case F_GETLK:
        case F_SETLK:
        case F_SETLKW:
        case F_OFD_GETLK:
        case F_OFD_SETLK:
        case F_OFD_SETLKW:
            return do_fcntl_lock(p, f, cmd, a2);
        case F_SETLEASE: {
            int ltype = (int)(int32_t)a2;
            if (ltype != F_RDLCK && ltype != F_WRLCK && ltype != F_UNLCK) return -EINVAL;
            if (f->type != FILE_TYPE_VNODE || !f->vn || !S_ISREG(f->vn->mode)) return -EINVAL;
            if (p->fsuid != 0 && p->fsuid != f->vn->uid) return -EACCES;
            if (ltype == F_UNLCK) {
                if (f->vn->lease_file == f) {
                    f->vn->lease_state = 0;
                    f->vn->lease_file  = NULL;
                }
                return 0;
            }
            if (ltype == F_RDLCK) {
                if ((f->flags & O_ACCMODE) != O_RDONLY) return -EAGAIN;
                if (f->vn->lease_state == 2 && f->vn->lease_file != f) return -EAGAIN;
                f->vn->lease_state = 1;
                f->vn->lease_file  = f;
                f->vn->unlink_dirty = 1;
                return 0;
            }
            /* F_WRLCK */
            if (f->vn->refcount > 1) return -EAGAIN;
            f->vn->lease_state = 2;
            f->vn->lease_file  = f;
            f->vn->unlink_dirty = 1;
            return 0;
        }
        case F_GETLEASE:
            if (f->type == FILE_TYPE_VNODE && f->vn && f->vn->lease_file == f) {
                if (f->vn->lease_state == 1) return F_RDLCK;
                if (f->vn->lease_state == 2) return F_WRLCK;
            }
            return F_UNLCK;
        case F_GETPIPE_SZ:
            if (f->type != FILE_TYPE_PIPE || !f->pipe) return -EINVAL;
            return (int64_t)pipe_get_cap(f->pipe);
        case F_SETPIPE_SZ:
            if (f->type != FILE_TYPE_PIPE || !f->pipe) return -EINVAL;
            if ((int64_t)a2 < 0) return -EINVAL;
            return pipe_set_cap(f->pipe, (size_t)a2);
        case F_GET_SEALS:
            if (!f->is_memfd) return -EINVAL;
            return (int64_t)f->memfd_seals;
        case F_ADD_SEALS: {
            if (!f->is_memfd) return -EINVAL;
            uint32_t seals = (uint32_t)a2;
            if (seals & ~0x1FU) return -EINVAL;
            if ((f->flags & O_ACCMODE) == O_RDONLY) return -EPERM;
            if (f->memfd_seals & F_SEAL_SEAL) return -EPERM;
            f->memfd_seals |= seals;
            return 0;
        }
        default:
            return -EINVAL;
        }
    }

    case SYS_flock: {
        file_t *f = fd_get(p->fdt, (int)(int32_t)a0);
        if (!f || (f->flags & O_PATH)) return -EBADF;
        int op = (int)(int32_t)a1;
        bool nonblock = (op & LOCK_NB) != 0;
        int mode = op & ~LOCK_NB;
        if (mode != LOCK_SH && mode != LOCK_EX && mode != LOCK_UN) return -EINVAL;

        dev_t dev;
        ino_t ino;
        if (f->type == FILE_TYPE_VNODE && f->vn) {
            dev = f->vn->dev;
            ino = f->vn->ino;
        } else {
            dev = (dev_t)0xF10CU;
            ino = (ino_t)(uintptr_t)(f->pipe ? (void *)f->pipe : (f->sock ? (void *)f->sock : (void *)f));
        }

        if (mode == LOCK_UN) {
            flock_clear_range(false, true, 0, f, dev, ino, 0, FLOCK_END_INF);
            sched_wake(&g_flock_wait_chan);
            return 0;
        }

        int16_t ltype = (mode == LOCK_SH) ? F_RDLCK : F_WRLCK;
        for (int i = 0; i < MAX_FLOCKS; i++) {
            flock_rec_t *r = &g_flocks[i];
            if (r->used && r->is_bsd && r->owner_file == f &&
                r->dev == dev && r->ino == ino && r->type == ltype) {
                return 0;
            }
        }

        for (;;) {
            bool conflict = false;
            for (int i = 0; i < MAX_FLOCKS; i++) {
                if (flock_conflicts(&g_flocks[i], false, true, 0, f, dev, ino, ltype, 0, FLOCK_END_INF)) {
                    conflict = true;
                    break;
                }
            }
            if (!conflict) break;
            if (nonblock) return -EAGAIN;
            if (proc_has_deliverable_signal(p)) return -EINTR;
            /* Drop our own existing lock (e.g., SH->EX upgrade) before sleeping to avoid deadlock */
            flock_clear_range(false, true, 0, f, dev, ino, 0, FLOCK_END_INF);
            sched_wake(&g_flock_wait_chan);
            sched_sleep(&g_flock_wait_chan, 0);
            if (proc_has_deliverable_signal(p)) return -EINTR;
        }

        flock_clear_range(false, true, 0, f, dev, ino, 0, FLOCK_END_INF);
        int slot = flock_alloc_slot();
        if (slot < 0) return -ENOLCK;
        flock_rec_t *nr = &g_flocks[slot];
        nr->used       = true;
        g_flock_count++;
        nr->is_ofd     = false;
        nr->is_bsd     = true;
        nr->dev        = dev;
        nr->ino        = ino;
        nr->owner_tgid = 0;
        nr->owner_file = f;
        nr->type       = ltype;
        nr->start      = 0;
        nr->end        = FLOCK_END_INF;
        sched_wake(&g_flock_wait_chan);
        return 0;
    }

    case SYS_ioctl: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f) return -EBADF;
        uint32_t req = (uint32_t)a1;
        if (f->type == FILE_TYPE_PTY_MASTER || f->type == FILE_TYPE_PTY_SLAVE) {
            return pty_ioctl(f, req, a2);
        }
        if (f->type == FILE_TYPE_VNODE && f->vn &&
            (devfs_is_loop_ctl(f->vn) || devfs_loop_index(f->vn) >= 0)) {
            return loop_ioctl(f->vn, req, a2);
        }
        /* TCGETS (0x5401), TIOCGWINSZ (0x5413), TIOCGPGRP (0x540f), TIOCSPGRP (0x5410) */
        if (req == 0x541B) { /* FIONREAD */
            int32_t avail = 0;
            if (f->type == FILE_TYPE_PIPE && f->pipe) {
                avail = (int32_t)pipe_count(f->pipe);
            } else if (f->type == FILE_TYPE_SOCKET && f->sock) {
                avail = ksocket_fionread(f->sock);
            } else if (f->type == FILE_TYPE_INOTIFY && f->inotify) {
                avail = inotify_fionread(f->inotify);
            } else if (f->type == FILE_TYPE_VNODE && f->vn && S_ISREG(f->vn->mode)) {
                int64_t rem = f->vn->size - f->offset;
                avail = (rem > 0) ? (int32_t)MIN(rem, 0x7FFFFFFFLL) : 0;
            } else {
                return -ENOTTY;
            }
            if (copy_to_user(a2, &avail, sizeof(avail)) < 0) return -EFAULT;
            return 0;
        }
        if (req == 0x5421) { /* FIONBIO */
            int32_t nb = 0;
            if (copy_from_user(&nb, a2, sizeof(nb)) < 0) return -EFAULT;
            if (nb) f->flags |= O_NONBLOCK;
            else    f->flags &= ~(uint32_t)O_NONBLOCK;
            if (f->type == FILE_TYPE_SOCKET && f->sock) {
                ksocket_set_nonblock(f->sock, nb != 0);
            }
            return 0;
        }
        if (req == 0x80086601ULL || req == 0x80046601ULL) { /* FS_IOC_GETFLAGS */
            if (f->type != FILE_TYPE_VNODE || !f->vn ||
                (!S_ISREG(f->vn->mode) && !S_ISDIR(f->vn->mode))) {
                return -ENOTTY;
            }
            int32_t fl = (int32_t)f->vn->fs_flags;
            if (copy_to_user(a2, &fl, sizeof(fl)) < 0) return -EFAULT;
            return 0;
        }
        if (req == 0x40086602ULL || req == 0x40046602ULL) { /* FS_IOC_SETFLAGS */
            if (f->type != FILE_TYPE_VNODE || !f->vn ||
                (!S_ISREG(f->vn->mode) && !S_ISDIR(f->vn->mode))) {
                return -ENOTTY;
            }
            int32_t fl = 0;
            if (copy_from_user(&fl, a2, sizeof(fl)) < 0) return -EFAULT;
            if (p->euid != 0 && p->fsuid != f->vn->uid) return -EACCES;
            if (((f->vn->fs_flags ^ (uint32_t)fl) & (0x10U | 0x20U)) && p->euid != 0) {
                return -EPERM;
            }
            f->vn->fs_flags = (uint32_t)fl;
            if (fl != 0) f->vn->unlink_dirty = 1;
            vfs_fast_dir_invalidate();
            return 0;
        }
        if (f->type == FILE_TYPE_SOCKET && f->sock && (req & 0xFF00) == 0x8900) {
            return ksocket_ioctl(f->sock, req, a2);
        }
        if (req == 0x5413) { /* TIOCGWINSZ */
            uint16_t ws[4] = { 25, 80, 0, 0 };
            if (copy_to_user(a2, ws, sizeof(ws)) < 0) return -EFAULT;
            return 0;
        }
        if (req == 0x540F) { /* TIOCGPGRP */
            int32_t pgid = p->pgid;
            if (copy_to_user(a2, &pgid, sizeof(pgid)) < 0) return -EFAULT;
            return 0;
        }
        if (req == 0x5401) { /* TCGETS: struct termios is 36 bytes on Linux generic (RV64/LA64)! */
            uint8_t termios[36];
            memset(termios, 0, sizeof(termios));
            if (copy_to_user(a2, termios, sizeof(termios)) < 0) return -EFAULT;
            return 0;
        }
        if (req == 0x5410 || req == 0x5402 || req == 0x5403 || req == 0x5404) {
            return 0;
        }
        /* RTC_RD_TIME (0x80247009) for busybox hwclock */
        if ((req & 0xFFFF) == 0x7009) {
            int32_t tm[9];
            memset(tm, 0, sizeof(tm));
            tm[3] = 17; tm[4] = 11; tm[5] = 126; /* 2026-12-17 */
            if (copy_to_user(a2, tm, sizeof(tm)) < 0) return -EFAULT;
            return 0;
        }
        return -ENOTTY;
    }

    case SYS_ppoll: {
        size_t nfds = (size_t)a1;
        if (nfds > p->rlimits[7].rlim_cur && nfds > MAX_FD) return -EINVAL;
        if (a3 && a4 != sizeof(uint64_t)) return -EINVAL;
        uint64_t timeout_ns = 0;
        uint64_t deadline = 0;
        bool has_timeout = false;
        bool deadline_set = false;
        if (a2) {
            struct timespec ts;
            if (copy_from_user(&ts, a2, sizeof(ts)) < 0) return -EFAULT;
            if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL) return -EINVAL;
            has_timeout = true;
            timeout_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
        }
        struct pollfd stack_pfds[32];
        bool use_stack = (nfds > 0 && nfds <= 32);
        if (use_stack) {
            if (copy_from_user(stack_pfds, a0, nfds * sizeof(struct pollfd)) < 0) return -EFAULT;
        }
        uint64_t saved_mask = p->sig_mask;
        bool restore_mask = false;
        if (a3) {
            uint64_t new_mask = 0;
            if (copy_from_user(&new_mask, a3, sizeof(new_mask)) < 0) return -EFAULT;
            p->sig_mask = new_mask & ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
            restore_mask = true;
        }
        size_t scan_n = (nfds < MAX_FD) ? nfds : MAX_FD;
        for (;;) {
            int ready = 0;
            void *wchans[MAX_POLL_WCHANS];
            int wcnt = 0;
            bool wait_overflow = false;
            uint64_t min_timer_rem = 0;
            for (size_t i = 0; i < scan_n; i++) {
                struct pollfd local_pfd;
                struct pollfd *pp = use_stack ? &stack_pfds[i] : &local_pfd;
                if (!use_stack) {
                    if (copy_from_user(pp, a0 + i * sizeof(*pp), sizeof(*pp)) < 0) {
                        if (restore_mask) p->sig_mask = saved_mask;
                        return -EFAULT;
                    }
                }
                pp->revents = 0;
                if (pp->fd >= 0) {
                    file_t *f = fd_get(p->fdt, pp->fd);
                    if (!f) {
                        pp->revents = POLLNVAL;
                        ready++;
                    } else {
                        uint32_t mask = file_poll_mask(p, f);
                        uint32_t want = (uint32_t)(uint16_t)pp->events | POLLERR | POLLHUP;
                        pp->revents = (int16_t)(mask & want);
                        if (pp->revents) {
                            ready++;
                        } else {
                            void *ch = file_wait_channel(p, f, &min_timer_rem);
                            wait_add_chan(wchans, &wcnt, &wait_overflow, ch);
                        }
                    }
                }
                if (!use_stack) {
                    if (copy_to_user(a0 + i * sizeof(*pp), pp, sizeof(*pp)) < 0) {
                        if (restore_mask) p->sig_mask = saved_mask;
                        return -EFAULT;
                    }
                }
            }
            if (ready > 0) {
                if (use_stack && copy_to_user(a0, stack_pfds, nfds * sizeof(struct pollfd)) < 0) {
                    if (restore_mask) p->sig_mask = saved_mask;
                    return -EFAULT;
                }
                if (restore_mask) p->sig_mask = saved_mask;
                return ready;
            }
            uint64_t now = 0;
            if (has_timeout) {
                if (timeout_ns == 0) {
                    if (use_stack && copy_to_user(a0, stack_pfds, nfds * sizeof(struct pollfd)) < 0) {
                        if (restore_mask) p->sig_mask = saved_mask;
                        return -EFAULT;
                    }
                    if (restore_mask) p->sig_mask = saved_mask;
                    return 0;
                }
                now = arch_time_ns();
                if (!deadline_set) {
                    deadline = now + timeout_ns;
                    deadline_set = true;
                }
                if (now >= deadline) {
                    if (use_stack && copy_to_user(a0, stack_pfds, nfds * sizeof(struct pollfd)) < 0) {
                        if (restore_mask) p->sig_mask = saved_mask;
                        return -EFAULT;
                    }
                    if (restore_mask) p->sig_mask = saved_mask;
                    return 0;
                }
            }
            if (proc_has_deliverable_signal(p)) {
                if (restore_mask) {
                    p->saved_sigmask = saved_mask;
                    p->has_saved_sigmask = true;
                }
                return -EINTR;
            }
            uint64_t sleep_ns;
            if (has_timeout) {
                uint64_t rem = deadline - now;
                sleep_ns = (!wait_overflow) ? rem : MIN(rem, 1000000ULL);
            } else {
                sleep_ns = (!wait_overflow && wcnt > 0) ? 0 : 1000000ULL;
            }
            if (min_timer_rem > 0 && (sleep_ns == 0 || min_timer_rem < sleep_ns)) {
                sleep_ns = min_timer_rem;
            }
            sched_sleep_multi(wchans, wcnt, sleep_ns);
        }
    }

    case SYS_pselect6: {
        int nfds = (int)(int32_t)a0;
        if (nfds < 0) return -EINVAL;
        if (nfds > MAX_FD) nfds = MAX_FD;
        int nwords = (nfds + 63) >> 6;
        uint64_t rmask[MAX_FD / 64];
        uint64_t wmask[MAX_FD / 64];
        uint64_t emask[MAX_FD / 64];
        size_t mask_bytes = (size_t)((nfds + 7) / 8);
        if (mask_bytes > sizeof(rmask)) mask_bytes = sizeof(rmask);
        if (nwords > 0) {
            size_t zbytes = (size_t)nwords * sizeof(uint64_t);
            if (a1) {
                memset(rmask, 0, zbytes);
                if (mask_bytes && copy_from_user(rmask, a1, mask_bytes) < 0) return -EFAULT;
            }
            if (a2) {
                memset(wmask, 0, zbytes);
                if (mask_bytes && copy_from_user(wmask, a2, mask_bytes) < 0) return -EFAULT;
            }
            if (a3) {
                memset(emask, 0, zbytes);
                if (mask_bytes && copy_from_user(emask, a3, mask_bytes) < 0) return -EFAULT;
            }
            int tail_bits = nfds & 63;
            if (tail_bits != 0) {
                uint64_t tail_mask = (1ULL << tail_bits) - 1ULL;
                if (a1) rmask[nwords - 1] &= tail_mask;
                if (a2) wmask[nwords - 1] &= tail_mask;
                if (a3) emask[nwords - 1] &= tail_mask;
            }
        }

        bool has_to = false;
        bool deadline_set = false;
        uint64_t timeout_ns = 0;
        uint64_t deadline = 0;
        if (a4) {
            struct timespec ts;
            if (copy_from_user(&ts, a4, sizeof(ts)) < 0) return -EFAULT;
            if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL) return -EINVAL;
            has_to = true;
            timeout_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
        }
        uint64_t saved_mask = p->sig_mask;
        bool restore_mask = false;
        if (a5) {
            struct { uint64_t ss_ptr; size_t ss_len; } sigarg;
            if (copy_from_user(&sigarg, a5, sizeof(sigarg)) < 0) return -EFAULT;
            if (sigarg.ss_ptr) {
                if (sigarg.ss_len != sizeof(uint64_t)) return -EINVAL;
                uint64_t new_mask = 0;
                if (copy_from_user(&new_mask, sigarg.ss_ptr, sizeof(new_mask)) < 0) return -EFAULT;
                p->sig_mask = new_mask & ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
                restore_mask = true;
            }
        }
        for (;;) {
            uint64_t or_m[MAX_FD / 64];
            uint64_t ow_m[MAX_FD / 64];
            uint64_t oe_m[MAX_FD / 64];
            int ready = 0;
            void *wchans[MAX_POLL_WCHANS];
            int wcnt = 0;
            bool wait_overflow = false;
            uint64_t min_timer_rem = 0;
            fd_table_t *fdt = p->fdt;
            for (int w = 0; w < nwords; w++) {
                uint64_t rw = a1 ? rmask[w] : 0;
                uint64_t ww = a2 ? wmask[w] : 0;
                uint64_t ew = a3 ? emask[w] : 0;
                uint64_t active = rw | ww | ew;
                if (!active) {
                    if (a1) or_m[w] = 0;
                    if (a2) ow_m[w] = 0;
                    if (a3) oe_m[w] = 0;
                    continue;
                }
                if (__builtin_expect(fdt != NULL && (active & ~fdt->vnode_mask[w]) == 0, 1)) {
                    if (a1) {
                        or_m[w] = rw;
                        if (rw) {
                            uint64_t x = rw;
                            x -= (x >> 1) & 0x5555555555555555ULL;
                            x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
                            ready += (int)((((x + (x >> 4)) & 0x0F0F0F0F0F0F0F0FULL) * 0x0101010101010101ULL) >> 56);
                        }
                    }
                    if (a2) {
                        ow_m[w] = ww;
                        if (ww) {
                            uint64_t x = ww;
                            x -= (x >> 1) & 0x5555555555555555ULL;
                            x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
                            ready += (int)((((x + (x >> 4)) & 0x0F0F0F0F0F0F0F0FULL) * 0x0101010101010101ULL) >> 56);
                        }
                    }
                    if (a3) oe_m[w] = 0;
                    continue;
                }
                if (a1) or_m[w] = 0;
                if (a2) ow_m[w] = 0;
                if (a3) oe_m[w] = 0;
                while (active) {
                    int b = fs_ctz64(active);
                    uint64_t bit = 1ULL << b;
                    active &= active - 1;
                    int fd = (w << 6) + b;
                    file_t *f = fdt ? fdt->entries[fd].file : NULL;
                    if (!f) {
                        if (restore_mask) p->sig_mask = saved_mask;
                        return -EBADF;
                    }
                    bool want_r = (rw & bit) != 0;
                    bool want_w = (ww & bit) != 0;
                    if (want_r || want_w) {
                        if (__builtin_expect(f->type == FILE_TYPE_VNODE, 1)) {
                            if (want_r) { or_m[w] |= bit; ready++; }
                            if (want_w) { ow_m[w] |= bit; ready++; }
                        } else {
                            bool fd_rdy = false;
                            uint32_t pm = file_poll_mask(p, f);
                            if (want_r && (pm & (POLLIN | POLLHUP | POLLERR))) {
                                or_m[w] |= bit;
                                ready++;
                                fd_rdy = true;
                            }
                            if (want_w && (pm & (POLLOUT | POLLERR))) {
                                ow_m[w] |= bit;
                                ready++;
                                fd_rdy = true;
                            }
                            if (!fd_rdy) {
                                void *ch = file_wait_channel(p, f, &min_timer_rem);
                                wait_add_chan(wchans, &wcnt, &wait_overflow, ch);
                            }
                        }
                    }
                }
            }
            bool done = (ready > 0);
            uint64_t now = 0;
            if (!done && has_to) {
                if (timeout_ns == 0) {
                    done = true;
                } else {
                    now = arch_time_ns();
                    if (!deadline_set) {
                        deadline = now + timeout_ns;
                        deadline_set = true;
                    }
                    if (now >= deadline) done = true;
                }
            }
            if (done) {
                if (a1 && mask_bytes && copy_to_user(a1, or_m, mask_bytes) < 0) {
                    if (restore_mask) p->sig_mask = saved_mask;
                    return -EFAULT;
                }
                if (a2 && mask_bytes && copy_to_user(a2, ow_m, mask_bytes) < 0) {
                    if (restore_mask) p->sig_mask = saved_mask;
                    return -EFAULT;
                }
                if (a3 && mask_bytes && copy_to_user(a3, oe_m, mask_bytes) < 0) {
                    if (restore_mask) p->sig_mask = saved_mask;
                    return -EFAULT;
                }
                if (restore_mask) p->sig_mask = saved_mask;
                return ready;
            }
            if (proc_has_deliverable_signal(p)) {
                if (restore_mask) {
                    p->saved_sigmask = saved_mask;
                    p->has_saved_sigmask = true;
                }
                return -EINTR;
            }
            uint64_t sleep_ns;
            if (has_to) {
                uint64_t rem = deadline - now;
                sleep_ns = (!wait_overflow) ? rem : MIN(rem, 1000000ULL);
            } else {
                sleep_ns = (!wait_overflow && wcnt > 0) ? 0 : 1000000ULL;
            }
            if (min_timer_rem > 0 && (sleep_ns == 0 || min_timer_rem < sleep_ns)) {
                sleep_ns = min_timer_rem;
            }
            sched_sleep_multi(wchans, wcnt, sleep_ns);
        }
    }

    case SYS_eventfd2: {
        uint32_t initval = (uint32_t)a0;
        uint32_t flags   = (uint32_t)a1;
        if (flags & ~(1U | O_NONBLOCK | O_CLOEXEC)) return -EINVAL;
        file_t *f = file_alloc();
        if (!f) return -ENOMEM;
        f->type        = FILE_TYPE_EVENTFD;
        f->flags       = O_RDWR | (flags & O_NONBLOCK);
        f->eventfd_val = (uint64_t)initval;
        f->eventfd_sem = (flags & 1U) != 0;
        strcpy(f->path, "anon_inode:[eventfd]");
        int fd = fd_alloc(p->fdt, f, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0, 0);
        if (fd < 0) { file_unref(f); return fd; }
        return fd;
    }

    case SYS_timerfd_create: {
        int clockid    = (int)(int32_t)a0;
        uint32_t flags = (uint32_t)a1;
        if (clockid != 0 && clockid != 1 && clockid != 7 && clockid != 8 && clockid != 9) {
            return -EINVAL;
        }
        if (flags & ~(O_NONBLOCK | O_CLOEXEC)) return -EINVAL;
        file_t *f = file_alloc();
        if (!f) return -ENOMEM;
        f->type            = FILE_TYPE_TIMERFD;
        f->flags           = O_RDWR | (flags & O_NONBLOCK);
        f->timerfd_clockid = clockid;
        strcpy(f->path, "anon_inode:[timerfd]");
        int fd = fd_alloc(p->fdt, f, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0, 0);
        if (fd < 0) { file_unref(f); return fd; }
        return fd;
    }

    case SYS_timerfd_settime: {
        file_t *f = fd_get(p->fdt, (int)(int32_t)a0);
        if (!f) return -EBADF;
        if (f->type != FILE_TYPE_TIMERFD) return -EINVAL;
        uint32_t flags = (uint32_t)a1;
        if (flags & ~3U) return -EINVAL;
        if (!a2) return -EFAULT;
        struct linux_itimerspec nv;
        if (copy_from_user(&nv, a2, sizeof(nv)) < 0) return -EFAULT;
        if (nv.it_value.tv_sec < 0 || nv.it_value.tv_nsec < 0 || nv.it_value.tv_nsec >= 1000000000LL ||
            nv.it_interval.tv_sec < 0 || nv.it_interval.tv_nsec < 0 || nv.it_interval.tv_nsec >= 1000000000LL) {
            return -EINVAL;
        }
        if (a3) {
            struct linux_itimerspec ov;
            timerfd_get_current(f, &ov);
            if (copy_to_user(a3, &ov, sizeof(ov)) < 0) return -EFAULT;
        }
        f->timerfd_interval_ns = (uint64_t)nv.it_interval.tv_sec * 1000000000ULL +
                                 (uint64_t)nv.it_interval.tv_nsec;
        if (nv.it_value.tv_sec == 0 && nv.it_value.tv_nsec == 0) {
            f->timerfd_expire_ns = 0;
        } else {
            uint64_t vns = (uint64_t)nv.it_value.tv_sec * 1000000000ULL +
                           (uint64_t)nv.it_value.tv_nsec;
            if (flags & 1U /* TFD_TIMER_ABSTIME */) {
                f->timerfd_expire_ns = (vns == 0) ? 1ULL : vns;
            } else {
                f->timerfd_expire_ns = timerfd_now_ns(f->timerfd_clockid) + vns;
            }
        }
        sched_wake(f);
        return 0;
    }

    case SYS_timerfd_gettime: {
        file_t *f = fd_get(p->fdt, (int)(int32_t)a0);
        if (!f) return -EBADF;
        if (f->type != FILE_TYPE_TIMERFD) return -EINVAL;
        struct linux_itimerspec ov;
        timerfd_get_current(f, &ov);
        if (copy_to_user(a1, &ov, sizeof(ov)) < 0) return -EFAULT;
        return 0;
    }

    case SYS_signalfd4: {
        int fd = (int)(int32_t)a0;
        size_t sizemask = (size_t)a2;
        uint32_t flags  = (uint32_t)a3;
        if (sizemask != sizeof(uint64_t)) return -EINVAL;
        if (flags & ~(O_NONBLOCK | O_CLOEXEC)) return -EINVAL;
        uint64_t mask = 0;
        if (copy_from_user(&mask, a1, sizeof(mask)) < 0) return -EFAULT;
        mask &= ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
        if (fd == -1) {
            file_t *f = file_alloc();
            if (!f) return -ENOMEM;
            f->type          = FILE_TYPE_SIGNALFD;
            f->flags         = O_RDWR | (flags & O_NONBLOCK);
            f->signalfd_mask = mask;
            strcpy(f->path, "anon_inode:[signalfd]");
            int nfd = fd_alloc(p->fdt, f, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0, 0);
            if (nfd < 0) { file_unref(f); return nfd; }
            return nfd;
        }
        file_t *f = fd_get(p->fdt, fd);
        if (!f) return -EBADF;
        if (f->type != FILE_TYPE_SIGNALFD) return -EINVAL;
        f->signalfd_mask = mask;
        return fd;
    }

    case SYS_epoll_create1: {
        uint32_t flags = (uint32_t)a0;
        if (flags & ~O_CLOEXEC) return -EINVAL;
        kepoll_t *ep = (kepoll_t *)kzalloc(sizeof(kepoll_t));
        if (!ep) return -ENOMEM;
        file_t *f = file_alloc();
        if (!f) { kfree(ep); return -ENOMEM; }
        f->type  = FILE_TYPE_EPOLL;
        f->flags = O_RDWR;
        f->epoll = ep;
        strcpy(f->path, "anon_inode:[eventpoll]");
        int fd = fd_alloc(p->fdt, f, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0, 0);
        if (fd < 0) { file_unref(f); return fd; }
        return fd;
    }

    case SYS_epoll_ctl: {
        int epfd = (int)(int32_t)a0;
        int op   = (int)(int32_t)a1;
        int tfd  = (int)(int32_t)a2;
        file_t *epf = fd_get(p->fdt, epfd);
        file_t *tf  = fd_get(p->fdt, tfd);
        if (!epf || !tf) return -EBADF;
        if (epf->type != FILE_TYPE_EPOLL || !epf->epoll) return -EINVAL;
        if (epfd == tfd || epf == tf) return -EINVAL;
        if (tf->type == FILE_TYPE_VNODE && tf->vn &&
            (S_ISREG(tf->vn->mode) || S_ISDIR(tf->vn->mode))) {
            return -EPERM;
        }
        if (tf->type == FILE_TYPE_EPOLL && tf->epoll) {
            for (int i = 0; i < MAX_EPOLL_ITEMS; i++) {
                if (tf->epoll->items[i].used && tf->epoll->items[i].file_id == epf) {
                    return -ELOOP;
                }
            }
        }
        struct linux_epoll_event uev;
        memset(&uev, 0, sizeof(uev));
        if (op == EPOLL_CTL_ADD || op == EPOLL_CTL_MOD) {
            if (!a3) return -EFAULT;
            if (copy_from_user(&uev, a3, sizeof(uev)) < 0) return -EFAULT;
        } else if (op != EPOLL_CTL_DEL) {
            return -EINVAL;
        }

        kepoll_t *ep = epf->epoll;
        int found = -1;
        int free_idx = -1;
        for (int i = 0; i < MAX_EPOLL_ITEMS; i++) {
            kepoll_item_t *it = &ep->items[i];
            if (it->used) {
                if (it->fd == tfd && it->file_id == tf) {
                    found = i;
                } else if (it->fd == tfd && !epoll_resolve_item(p, it)) {
                    if (free_idx < 0) free_idx = i;
                }
            } else if (free_idx < 0) {
                free_idx = i;
            }
        }
        if (op == EPOLL_CTL_ADD) {
            if (found >= 0) return -EEXIST;
            if (free_idx < 0) return -ENOMEM;
            kepoll_item_t *it = &ep->items[free_idx];
            it->used      = true;
            it->fd        = tfd;
            it->file_id   = tf;
            it->events    = uev.events | POLLERR | POLLHUP;
            it->data      = uev.data;
            it->last_mask = 0;
            it->disabled  = false;
            return 0;
        }
        if (op == EPOLL_CTL_MOD) {
            if (found < 0) return -ENOENT;
            kepoll_item_t *it = &ep->items[found];
            it->events    = uev.events | POLLERR | POLLHUP;
            it->data      = uev.data;
            it->last_mask = 0;
            it->disabled  = false;
            return 0;
        }
        /* EPOLL_CTL_DEL */
        if (found < 0) return -ENOENT;
        ep->items[found].used = false;
        return 0;
    }

    case SYS_epoll_pwait:
    case SYS_epoll_pwait2: {
        file_t *epf = fd_get(p->fdt, (int)(int32_t)a0);
        if (!epf) return -EBADF;
        if (epf->type != FILE_TYPE_EPOLL || !epf->epoll) return -EINVAL;
        int maxevents = (int)(int32_t)a2;
        if (maxevents <= 0 || maxevents > 4096) return -EINVAL;
        if (a1 == 0 || a1 >= USER_VA_MAX) return -EFAULT;

        bool has_to = false;
        bool deadline_set = false;
        uint64_t timeout_ns = 0;
        uint64_t deadline = 0;
        if (nr == SYS_epoll_pwait) {
            int32_t to_ms = (int32_t)a3;
            if (to_ms >= 0) {
                has_to = true;
                timeout_ns = (uint64_t)to_ms * 1000000ULL;
            }
        } else if (a3 != 0) {
            struct timespec ts;
            if (copy_from_user(&ts, a3, sizeof(ts)) < 0) return -EFAULT;
            if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL) return -EINVAL;
            has_to = true;
            timeout_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
        }

        uint64_t saved_mask = p->sig_mask;
        bool restore_mask = false;
        if (a4) {
            if (a5 != sizeof(uint64_t)) return -EINVAL;
            uint64_t new_mask = 0;
            if (copy_from_user(&new_mask, a4, sizeof(new_mask)) < 0) return -EFAULT;
            p->sig_mask = new_mask & ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
            restore_mask = true;
        }

        kepoll_t *ep = epf->epoll;
        for (;;) {
            int nready = 0;
            void *wchans[MAX_POLL_WCHANS];
            int wcnt = 0;
            bool wait_overflow = false;
            uint64_t min_timer_rem = 0;

            for (int i = 0; i < MAX_EPOLL_ITEMS; i++) {
                kepoll_item_t *it = &ep->items[i];
                if (!it->used || it->disabled) continue;
                file_t *tf = epoll_resolve_item(p, it);
                if (!tf) continue;
                uint32_t cur = file_poll_mask(p, tf);
                uint32_t matched = cur & (it->events | POLLERR | POLLHUP);
                bool fire = false;
                if (it->events & EPOLLET) {
                    if (matched & ~it->last_mask) fire = true;
                    if (!fire || nready < maxevents) it->last_mask = matched;
                } else {
                    fire = (matched != 0);
                }
                if (fire) {
                    if (nready < maxevents) {
                        struct linux_epoll_event out;
                        out.events = matched;
                        out._pad   = 0;
                        out.data   = it->data;
                        if (copy_to_user(a1 + (vaddr_t)nready * sizeof(out), &out, sizeof(out)) < 0) {
                            if (restore_mask) p->sig_mask = saved_mask;
                            return -EFAULT;
                        }
                        if (it->events & EPOLLONESHOT) it->disabled = true;
                        nready++;
                    }
                } else {
                    void *ch = file_wait_channel(p, tf, &min_timer_rem);
                    wait_add_chan(wchans, &wcnt, &wait_overflow, ch);
                }
            }

            if (nready > 0) {
                if (restore_mask) p->sig_mask = saved_mask;
                return nready;
            }
            uint64_t now = 0;
            if (has_to) {
                if (timeout_ns == 0) {
                    if (restore_mask) p->sig_mask = saved_mask;
                    return 0;
                }
                now = arch_time_ns();
                if (!deadline_set) {
                    deadline = now + timeout_ns;
                    deadline_set = true;
                }
                if (now >= deadline) {
                    if (restore_mask) p->sig_mask = saved_mask;
                    return 0;
                }
            }
            if (proc_has_deliverable_signal(p)) {
                if (restore_mask) {
                    p->saved_sigmask = saved_mask;
                    p->has_saved_sigmask = true;
                }
                return -EINTR;
            }
            uint64_t sleep_ns;
            if (has_to) {
                uint64_t rem = deadline - now;
                sleep_ns = (!wait_overflow) ? rem : MIN(rem, 1000000ULL);
            } else {
                sleep_ns = (!wait_overflow && wcnt > 0) ? 0 : 1000000ULL;
            }
            if (min_timer_rem > 0 && (sleep_ns == 0 || min_timer_rem < sleep_ns)) {
                sleep_ns = min_timer_rem;
            }
            sched_sleep_multi(wchans, wcnt, sleep_ns);
        }
    }

    case SYS_memfd_create: {
        char name[256];
        int rc = copy_str_from_user(name, a0, sizeof(name));
        if (rc == -ENAMETOOLONG) return -EINVAL;
        if (rc < 0) return rc;
        if (strlen(name) > 249) return -EINVAL;
        uint32_t flags = (uint32_t)a1;
        if (flags & ~(1U | 2U)) return -EINVAL;
        vnode_t *vn = tmpfs_create_unlinked(0777);
        if (!vn) return -ENOMEM;
        vn->uid = p->fsuid;
        vn->gid = p->fsgid;
        file_t *f = file_alloc();
        if (!f) { vnode_unref(vn); return -ENOMEM; }
        f->type        = FILE_TYPE_VNODE;
        f->flags       = O_RDWR;
        f->vn          = vn;
        f->is_memfd    = true;
        f->memfd_seals = (flags & 2U /* MFD_ALLOW_SEALING */) ? 0U : F_SEAL_SEAL;
        ksnprintf(f->path, sizeof(f->path), "/memfd:%s", name);
        int fd = fd_alloc(p->fdt, f, (flags & 1U /* MFD_CLOEXEC */) ? FD_CLOEXEC : 0, 0);
        if (fd < 0) { file_unref(f); return fd; }
        return fd;
    }

    case SYS_splice: {
        file_t *in_f  = fd_get(p->fdt, (int)(int32_t)a0);
        file_t *out_f = fd_get(p->fdt, (int)(int32_t)a2);
        if (!in_f || !out_f || !file_can_read_mode(in_f) || !file_can_write_mode(out_f)) {
            return -EBADF;
        }
        if (in_f->type != FILE_TYPE_PIPE && out_f->type != FILE_TYPE_PIPE) return -EINVAL;
        if ((in_f->type == FILE_TYPE_PIPE || in_f->type == FILE_TYPE_SOCKET) && a1 != 0) return -ESPIPE;
        if ((out_f->type == FILE_TYPE_PIPE || out_f->type == FILE_TYPE_SOCKET) && a3 != 0) return -ESPIPE;
        if (out_f->type == FILE_TYPE_VNODE && (out_f->flags & O_APPEND)) return -EINVAL;
        if (in_f->type == FILE_TYPE_PIPE && out_f->type == FILE_TYPE_PIPE && in_f->pipe == out_f->pipe) {
            return -EINVAL;
        }
        /* Reject non-spliceable fd types before blocking on pipe reads */
        if (in_f->type == FILE_TYPE_EPOLL || in_f->type == FILE_TYPE_EVENTFD ||
            in_f->type == FILE_TYPE_SIGNALFD || in_f->type == FILE_TYPE_TIMERFD ||
            in_f->type == FILE_TYPE_PIDFD || in_f->type == FILE_TYPE_MQUEUE ||
            in_f->type == FILE_TYPE_INOTIFY || in_f->type == FILE_TYPE_PTY_MASTER ||
            in_f->type == FILE_TYPE_PTY_SLAVE) {
            return -EINVAL;
        }
        if (out_f->type == FILE_TYPE_EPOLL || out_f->type == FILE_TYPE_EVENTFD ||
            out_f->type == FILE_TYPE_SIGNALFD || out_f->type == FILE_TYPE_TIMERFD ||
            out_f->type == FILE_TYPE_PIDFD || out_f->type == FILE_TYPE_MQUEUE ||
            out_f->type == FILE_TYPE_INOTIFY || out_f->type == FILE_TYPE_PTY_MASTER ||
            out_f->type == FILE_TYPE_PTY_SLAVE) {
            return -EINVAL;
        }
        if (in_f->type == FILE_TYPE_SOCKET && !ksocket_is_connected(in_f->sock)) {
            return -EINVAL;
        }
        if (out_f->type == FILE_TYPE_SOCKET && !ksocket_is_connected(out_f->sock)) {
            return -EINVAL;
        }
        if (in_f->type == FILE_TYPE_VNODE && (!in_f->vn || S_ISDIR(in_f->vn->mode))) {
            return -EINVAL;
        }
        if (out_f->type == FILE_TYPE_VNODE && (!out_f->vn || S_ISDIR(out_f->vn->mode))) {
            return -EINVAL;
        }
        if (out_f->is_memfd && (out_f->memfd_seals & F_SEAL_WRITE)) {
            return -EPERM;
        }
        off_t off_in = 0, off_out = 0;
        if (a1) {
            if (copy_from_user(&off_in, a1, sizeof(off_in)) < 0) return -EFAULT;
            if (off_in < 0) return -EINVAL;
        }
        if (a3) {
            if (copy_from_user(&off_out, a3, sizeof(off_out)) < 0) return -EFAULT;
            if (off_out < 0) return -EINVAL;
        }
        size_t len = (size_t)a4;
        uint32_t sflags = (uint32_t)a5;
        if ((ssize_t)len < 0) return -EINVAL;
        if (len == 0) return 0;

        bool nonblock = (sflags & 2U /* SPLICE_F_NONBLOCK */) != 0;
        uint8_t *buf = (uint8_t *)kmalloc(4096);
        if (!buf) return -ENOMEM;

        ssize_t total = 0;
        ssize_t err = 0;
        while ((size_t)total < len) {
            size_t ch = MIN(len - (size_t)total, 4096ULL);
            bool nb_step = nonblock || (total > 0);
            ssize_t r;
            if (a1 && in_f->type == FILE_TYPE_VNODE && in_f->vn) {
                r = (in_f->vn->ops && in_f->vn->ops->read)
                    ? in_f->vn->ops->read(in_f->vn, buf, ch, off_in) : -EINVAL;
            } else {
                uint32_t saved_fl = in_f->flags;
                if (nb_step) in_f->flags |= O_NONBLOCK;
                r = file_read(in_f, buf, ch);
                in_f->flags = saved_fl;
            }
            if (r < 0) {
                if (r == -EAGAIN && total > 0) break;
                err = r;
                break;
            }
            if (r == 0) break;

            ssize_t w;
            if (a3 && out_f->type == FILE_TYPE_VNODE && out_f->vn) {
                if (out_f->is_memfd) {
                    if (out_f->memfd_seals & F_SEAL_WRITE) { err = -EPERM; break; }
                    if ((out_f->memfd_seals & F_SEAL_GROW) && off_out + r > out_f->vn->size) {
                        err = -EPERM; break;
                    }
                }
                w = (out_f->vn->ops && out_f->vn->ops->write)
                    ? out_f->vn->ops->write(out_f->vn, buf, (size_t)r, off_out) : -EINVAL;
            } else {
                uint32_t saved_fl = out_f->flags;
                if (nb_step) out_f->flags |= O_NONBLOCK;
                w = file_write(out_f, buf, (size_t)r);
                out_f->flags = saved_fl;
            }
            if (w < 0) {
                if (w == -EAGAIN && total > 0) break;
                err = w;
                break;
            }
            if (a1) off_in += w;
            if (a3) off_out += w;
            total += w;
            if ((size_t)w < ch) break;
        }
        kfree(buf);
        if (total == 0 && err < 0) return err;
        if (a1 && copy_to_user(a1, &off_in, sizeof(off_in)) < 0) return -EFAULT;
        if (a3 && copy_to_user(a3, &off_out, sizeof(off_out)) < 0) return -EFAULT;
        return total;
    }

    case SYS_vmsplice: {
        file_t *f = fd_get(p->fdt, (int)(int32_t)a0);
        if (!f || f->type != FILE_TYPE_PIPE) return -EBADF;
        size_t nr_segs = (size_t)a2;
        uint32_t sflags = (uint32_t)a3;
        if (nr_segs > 1024) return -EINVAL;
        if (nr_segs == 0) return 0;

        bool nonblock = (sflags & 2U /* SPLICE_F_NONBLOCK */) != 0;
        uint8_t *buf = (uint8_t *)kmalloc(4096);
        if (!buf) return -ENOMEM;

        ssize_t total = 0;
        ssize_t err = 0;
        for (size_t i = 0; i < nr_segs; i++) {
            struct iovec iv;
            if (copy_from_user(&iv, a1 + i * sizeof(iv), sizeof(iv)) < 0) {
                err = -EFAULT;
                break;
            }
            if (iv.iov_len == 0) continue;
            size_t done = 0;
            while (done < iv.iov_len) {
                size_t ch = MIN(iv.iov_len - done, 4096ULL);
                if (f->pipe_is_write) {
                    if (copy_from_user(buf, iv.iov_base + done, ch) < 0) {
                        err = -EFAULT;
                        break;
                    }
                    uint32_t saved_fl = f->flags;
                    if (nonblock || total > 0) f->flags |= O_NONBLOCK;
                    ssize_t w = file_write(f, buf, ch);
                    f->flags = saved_fl;
                    if (w < 0) {
                        if (w == -EAGAIN && total > 0) { err = 0; break; }
                        err = w;
                        break;
                    }
                    done += (size_t)w;
                    total += w;
                    if ((size_t)w < ch) break;
                } else {
                    uint32_t saved_fl = f->flags;
                    if (nonblock || total > 0) f->flags |= O_NONBLOCK;
                    ssize_t r = file_read(f, buf, ch);
                    f->flags = saved_fl;
                    if (r < 0) {
                        if (r == -EAGAIN && total > 0) { err = 0; break; }
                        err = r;
                        break;
                    }
                    if (r == 0) break;
                    if (copy_to_user(iv.iov_base + done, buf, (size_t)r) < 0) {
                        err = -EFAULT;
                        break;
                    }
                    done += (size_t)r;
                    total += r;
                    if ((size_t)r < ch) break;
                }
            }
            if (err < 0 || done < iv.iov_len) break;
        }
        kfree(buf);
        return (total > 0) ? total : err;
    }

    case SYS_tee: {
        file_t *in_f  = fd_get(p->fdt, (int)(int32_t)a0);
        file_t *out_f = fd_get(p->fdt, (int)(int32_t)a1);
        size_t len = (size_t)a2;
        uint32_t sflags = (uint32_t)a3;
        if (!in_f || !out_f) return -EBADF;
        if (in_f->type != FILE_TYPE_PIPE || out_f->type != FILE_TYPE_PIPE) return -EINVAL;
        if (in_f->pipe_is_write || !out_f->pipe_is_write) return -EINVAL;
        if (in_f->pipe == out_f->pipe) return -EINVAL;
        if ((ssize_t)len < 0) return -EINVAL;
        if (len == 0) return 0;

        bool nonblock = (sflags & 2U /* SPLICE_F_NONBLOCK */) != 0;
        size_t cap = MIN(len, 65536ULL);
        uint8_t *buf = (uint8_t *)kmalloc(cap);
        if (!buf) return -ENOMEM;

        uint32_t saved_in = in_f->flags;
        if (nonblock) in_f->flags |= O_NONBLOCK;
        ssize_t r = pipe_peek(in_f, buf, cap);
        in_f->flags = saved_in;
        if (r <= 0) {
            kfree(buf);
            return r;
        }

        uint32_t saved_out = out_f->flags;
        if (nonblock) out_f->flags |= O_NONBLOCK;
        ssize_t w = file_write(out_f, buf, (size_t)r);
        out_f->flags = saved_out;
        kfree(buf);
        return w;
    }

    case SYS_copy_file_range: {
        uint32_t flags = (uint32_t)a5;
        if (flags != 0) return -EINVAL;
        file_t *in_f  = fd_get(p->fdt, (int)(int32_t)a0);
        file_t *out_f = fd_get(p->fdt, (int)(int32_t)a2);
        if (!in_f || !out_f) {
            return -EBADF;
        }
        if ((in_f->type == FILE_TYPE_VNODE && in_f->vn && S_ISDIR(in_f->vn->mode)) ||
            (out_f->type == FILE_TYPE_VNODE && out_f->vn && S_ISDIR(out_f->vn->mode))) {
            return -EISDIR;
        }
        if (in_f->type != FILE_TYPE_VNODE || !in_f->vn || !S_ISREG(in_f->vn->mode) ||
            out_f->type != FILE_TYPE_VNODE || !out_f->vn || !S_ISREG(out_f->vn->mode)) {
            return -EINVAL;
        }
        if (!file_can_read_mode(in_f) || !file_can_write_mode(out_f)) {
            return -EBADF;
        }
        if (out_f->flags & O_APPEND) return -EBADF;

        off_t in_pos  = in_f->offset;
        off_t out_pos = out_f->offset;
        if (a1) {
            if (copy_from_user(&in_pos, a1, sizeof(in_pos)) < 0) return -EFAULT;
            if (in_pos < 0) return -EINVAL;
        }
        if (a3) {
            if (copy_from_user(&out_pos, a3, sizeof(out_pos)) < 0) return -EFAULT;
            if (out_pos < 0) return -EINVAL;
        }
        size_t len = (size_t)a4;
        if ((uint64_t)in_pos + (uint64_t)len < (uint64_t)in_pos ||
            (uint64_t)out_pos + (uint64_t)len < (uint64_t)out_pos) {
            return -EOVERFLOW;
        }
        if (len > 0 && out_pos >= 0x7FFFFFFFFFFFFFFFLL) {
            return -EFBIG;
        }
        if (len > (size_t)(0x7FFFFFFFFFFFFFFFLL - in_pos) ||
            len > (size_t)(0x7FFFFFFFFFFFFFFFLL - out_pos)) {
            return -EOVERFLOW;
        }
        if (len > 0 && in_f->vn->dev == out_f->vn->dev && in_f->vn->ino == out_f->vn->ino) {
            if (in_pos < out_pos + (off_t)len && out_pos < in_pos + (off_t)len) {
                return -EINVAL;
            }
        }
        if (len == 0) return 0;
        if (out_f->is_memfd) {
            if (out_f->memfd_seals & F_SEAL_WRITE) return -EPERM;
            if ((out_f->memfd_seals & F_SEAL_GROW) && out_pos + (off_t)len > out_f->vn->size) {
                return -EPERM;
            }
        }
        uint8_t *buf = (uint8_t *)kmalloc(4096);
        if (!buf) return -ENOMEM;
        ssize_t total = 0;
        ssize_t err = 0;
        while ((size_t)total < len) {
            size_t ch = MIN(len - (size_t)total, 4096ULL);
            ssize_t r = (in_f->vn->ops && in_f->vn->ops->read)
                        ? in_f->vn->ops->read(in_f->vn, buf, ch, in_pos) : -EINVAL;
            if (r < 0) { err = r; break; }
            if (r == 0) break;
            ssize_t w = (out_f->vn->ops && out_f->vn->ops->write)
                        ? out_f->vn->ops->write(out_f->vn, buf, (size_t)r, out_pos) : -EINVAL;
            if (w < 0) { err = w; break; }
            in_pos  += w;
            out_pos += w;
            total   += w;
            if (w < r) break;
        }
        kfree(buf);
        if (total == 0 && err < 0) return err;
        if (a1) {
            if (copy_to_user(a1, &in_pos, sizeof(in_pos)) < 0) return -EFAULT;
        } else {
            in_f->offset = in_pos;
        }
        if (a3) {
            if (copy_to_user(a3, &out_pos, sizeof(out_pos)) < 0) return -EFAULT;
        } else {
            out_f->offset = out_pos;
        }
        return total;
    }

    case SYS_statfs: {
        char path[MAX_PATH];
        int cr = copy_str_from_user(path, a0, sizeof(path));
        if (cr < 0) return cr;
        vnode_t *vn = NULL;
        char resolved[MAX_PATH];
        int rc = smart_vfs_lookup(p->cwd, path, true, &vn, resolved);
        if (rc < 0) return rc;
        vnode_unref(vn);
        struct linux_statfs sf;
        ext4_statfs(&sf);
        const char *ft = vfs_path_fstype(resolved);
        uint64_t mf = vfs_path_mount_flags(resolved);
        if (ft) {
            if (strcmp(ft, "tmpfs") == 0 || strcmp(ft, "ramfs") == 0) sf.f_type = 0x01021994;
            else if (strcmp(ft, "proc") == 0)   sf.f_type = 0x9FA0;
            else if (strcmp(ft, "devpts") == 0) sf.f_type = 0x1CD1;
            else if (strcmp(ft, "vfat") == 0 || strcmp(ft, "msdos") == 0) sf.f_type = 0x4D44;
            else if (strcmp(ft, "minix") == 0)  sf.f_type = 0x137F;
            else if (strcmp(ft, "ext2") == 0 || strcmp(ft, "ext3") == 0 || strcmp(ft, "ext4") == 0) sf.f_type = 0xEF53;
        }
        int64_t sflags = ST_VALID | (int64_t)(mf & (MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_SYNCHRONOUS | MS_NOATIME | MS_NODIRATIME));
        if (mf & MS_RELATIME) sflags |= ST_RELATIME;
        if (mf & MS_NOSYMFOLLOW) sflags |= ST_NOSYMFOLLOW;
        sf.f_flags = sflags;
        if (copy_to_user(a1, &sf, sizeof(sf)) < 0) return -EFAULT;
        return 0;
    }
    case SYS_fstatfs: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f) return -EBADF;
        struct linux_statfs sf;
        ext4_statfs(&sf);
        const char *ft = NULL;
        uint64_t mf = 0;
        if (f->type == FILE_TYPE_MOUNTFD && f->mountfd) {
            if (f->mountfd->attached_path[0]) {
                ft = vfs_path_fstype(f->mountfd->attached_path);
                mf = vfs_path_mount_flags(f->mountfd->attached_path);
            } else {
                ft = f->mountfd->fstype;
                mf = f->mountfd->mflags;
            }
        } else {
            ft = f->path[0] ? vfs_path_fstype(f->path) : NULL;
            mf = f->path[0] ? vfs_path_mount_flags(f->path) : 0;
        }
        if (f->is_memfd) {
            sf.f_type = 0x01021994;
        } else if (ft) {
            if (strcmp(ft, "tmpfs") == 0 || strcmp(ft, "ramfs") == 0) sf.f_type = 0x01021994;
            else if (strcmp(ft, "proc") == 0)   sf.f_type = 0x9FA0;
            else if (strcmp(ft, "devpts") == 0) sf.f_type = 0x1CD1;
            else if (strcmp(ft, "vfat") == 0 || strcmp(ft, "msdos") == 0) sf.f_type = 0x4D44;
            else if (strcmp(ft, "minix") == 0)  sf.f_type = 0x137F;
            else if (strcmp(ft, "ext2") == 0 || strcmp(ft, "ext3") == 0 || strcmp(ft, "ext4") == 0) sf.f_type = 0xEF53;
        }
        int64_t sflags = ST_VALID | (int64_t)(mf & (MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_SYNCHRONOUS | MS_NOATIME | MS_NODIRATIME));
        if (mf & MS_RELATIME) sflags |= ST_RELATIME;
        if (mf & MS_NOSYMFOLLOW) sflags |= ST_NOSYMFOLLOW;
        sf.f_flags = sflags;
        if (copy_to_user(a1, &sf, sizeof(sf)) < 0) return -EFAULT;
        return 0;
    }

    case SYS_sync:
        ext4_sync();
        return 0;

    case SYS_fsync:
    case SYS_fdatasync: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f || (f->flags & O_PATH)) return -EBADF;
        if (f->type != FILE_TYPE_VNODE || !f->vn ||
            S_ISFIFO(f->vn->mode) || S_ISSOCK(f->vn->mode)) {
            return -EINVAL;
        }
        if (vnode_is_ext4(f->vn)) ext4_sync_vnode(f->vn, nr == SYS_fdatasync);
        return 0;
    }

    case SYS_utimensat: {
        int dirfd = (int)(int32_t)a0;
        int flags = (int)(int32_t)a3;
        if (flags & ~AT_SYMLINK_NOFOLLOW) return -EINVAL;
        struct timespec ts[2];
        bool set_now_only = (a2 == 0);
        bool both_omit    = false;
        if (a2 != 0) {
            if (copy_from_user(ts, a2, sizeof(ts)) < 0) return -EFAULT;
            for (int i = 0; i < 2; i++) {
                if (ts[i].tv_nsec != 0x3fffffffLL && ts[i].tv_nsec != 0x3ffffffeLL &&
                    (ts[i].tv_nsec < 0 || ts[i].tv_nsec >= 1000000000LL)) {
                    return -EINVAL;
                }
            }
            both_omit    = (ts[0].tv_nsec == 0x3ffffffeLL && ts[1].tv_nsec == 0x3ffffffeLL);
            set_now_only = (ts[0].tv_nsec == 0x3fffffffLL && ts[1].tv_nsec == 0x3fffffffLL);
        }
        vnode_t *vn = NULL;
        char resolved[MAX_PATH];
        resolved[0] = '\0';
        if (a1 == 0) {
            if (flags & AT_SYMLINK_NOFOLLOW) return -EINVAL;
            if (dirfd == AT_FDCWD) return -EFAULT;
            file_t *f = fd_get(p->fdt, dirfd);
            if (!f || f->type != FILE_TYPE_VNODE || !f->vn) return -EBADF;
            vn = f->vn;
            vnode_ref(vn);
            strncpy(resolved, f->path, sizeof(resolved) - 1);
            resolved[sizeof(resolved) - 1] = '\0';
        } else {
            char path[MAX_PATH];
            int rc = copy_str_from_user(path, a1, sizeof(path));
            if (rc < 0) return rc;
            char base[MAX_PATH];
            rc = resolve_dirfd_base(dirfd, path, base, sizeof(base));
            if (rc < 0) return rc;
            rc = smart_vfs_lookup(base, path, !(flags & AT_SYMLINK_NOFOLLOW), &vn, resolved);
            if (rc < 0) return rc;
        }
        if (both_omit) {
            vnode_unref(vn);
            return 0;
        }
        if (vn->fs_flags & 0x10U) {
            vnode_unref(vn);
            return -EPERM;
        }
        if ((vn->fs_flags & 0x20U) && !set_now_only) {
            vnode_unref(vn);
            return -EPERM;
        }
        if (resolved[0] && (vfs_path_mount_flags(resolved) & MS_RDONLY)) {
            vnode_unref(vn);
            return -EROFS;
        }
        if (set_now_only) {
            if (p->fsuid != 0 && p->fsuid != vn->uid && vfs_check_perm(vn, 2, false) < 0) {
                vnode_unref(vn);
                return -EACCES;
            }
        } else {
            if (p->fsuid != 0 && p->fsuid != vn->uid) {
                vnode_unref(vn);
                return -EPERM;
            }
        }
        int64_t now = clock_realtime_sec();
        if (a2 == 0) {
            vn->atime = now;
            vn->mtime = now;
        } else {
            /* UTIME_NOW = 0x3fffffff, UTIME_OMIT = 0x3ffffffe */
            if (ts[0].tv_nsec == 0x3fffffffLL) vn->atime = now;
            else if (ts[0].tv_nsec != 0x3ffffffeLL) vn->atime = ts[0].tv_sec;
            if (ts[1].tv_nsec == 0x3fffffffLL) vn->mtime = now;
            else if (ts[1].tv_nsec != 0x3ffffffeLL) vn->mtime = ts[1].tv_sec;
        }
        vn->ctime = now;
        if (g_inotify_active > 0) inotify_emit_path(resolved, vn, IN_ATTRIB);
        vnode_unref(vn);
        return 0;
    }

    case SYS_fchmod: {
        file_t *f = fd_get(p->fdt, (int)(int32_t)a0);
        if (!f || (f->flags & O_PATH) || f->type != FILE_TYPE_VNODE || !f->vn) return -EBADF;
        if (f->path[0] && (vfs_path_mount_flags(f->path) & MS_RDONLY)) return -EROFS;
        if (p->fsuid != 0 && p->fsuid != f->vn->uid) return -EPERM;
        mode_t nm = (mode_t)a1 & 07777;
        if (p->fsuid != 0 && (nm & 02000)) {
            bool in_grp = (f->vn->gid == p->fsgid);
            for (int i = 0; !in_grp && i < p->ngroups; i++) {
                if (p->groups[i] == f->vn->gid) in_grp = true;
            }
            if (!in_grp) nm &= ~(mode_t)02000;
        }
        f->vn->mode  = (f->vn->mode & S_IFMT) | nm;
        f->vn->ctime = clock_realtime_sec();
        if (g_inotify_active > 0) inotify_emit_path(f->path, f->vn, IN_ATTRIB);
        return 0;
    }

    case SYS_fchmodat: {
        int dirfd = (int)(int32_t)a0;
        char path[MAX_PATH];
        int rc = copy_str_from_user(path, a1, sizeof(path));
        if (rc < 0) return rc;
        const char *base = resolve_dirfd_base_ptr(p, dirfd, path, &rc);
        if (rc < 0) return rc;
        vnode_t *vn = NULL;
        char resolved[MAX_PATH];
        rc = smart_vfs_lookup(base, path, true, &vn, resolved);
        if (rc < 0) return rc;
        if (vfs_path_mount_flags(resolved) & MS_RDONLY) { vnode_unref(vn); return -EROFS; }
        if (p->fsuid != 0 && p->fsuid != vn->uid) { vnode_unref(vn); return -EPERM; }
        mode_t nm = (mode_t)a2 & 07777;
        if (p->fsuid != 0 && (nm & 02000)) {
            bool in_grp = (vn->gid == p->fsgid);
            for (int i = 0; !in_grp && i < p->ngroups; i++) {
                if (p->groups[i] == vn->gid) in_grp = true;
            }
            if (!in_grp) nm &= ~(mode_t)02000;
        }
        vn->mode  = (vn->mode & S_IFMT) | nm;
        vn->ctime = clock_realtime_sec();
        if (g_inotify_active > 0) inotify_emit_path(resolved, vn, IN_ATTRIB);
        vnode_unref(vn);
        return 0;
    }

    case SYS_fchown:
    case SYS_fchownat: {
        vnode_t *vn = NULL;
        char resolved[MAX_PATH];
        resolved[0] = '\0';
        uid_t nu;
        gid_t ng;
        if (nr == SYS_fchown) {
            file_t *f = fd_get(p->fdt, (int)(int32_t)a0);
            if (!f || (f->flags & O_PATH) || f->type != FILE_TYPE_VNODE || !f->vn) return -EBADF;
            vn = f->vn;
            vnode_ref(vn);
            strncpy(resolved, f->path, sizeof(resolved) - 1);
            resolved[sizeof(resolved) - 1] = '\0';
            nu = (uid_t)a1;
            ng = (gid_t)a2;
        } else {
            int dirfd = (int)(int32_t)a0;
            nu = (uid_t)a2;
            ng = (gid_t)a3;
            int flags = (int)(int32_t)a4;
            if ((flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) != 0) return -EINVAL;
            char path[MAX_PATH];
            int rc = copy_str_from_user(path, a1, sizeof(path));
            if (rc < 0) return rc;
            if ((flags & AT_EMPTY_PATH) && path[0] == '\0') {
                file_t *f = fd_get(p->fdt, dirfd);
                if (!f || f->type != FILE_TYPE_VNODE || !f->vn) return -EBADF;
                vn = f->vn;
                vnode_ref(vn);
                strncpy(resolved, f->path, sizeof(resolved) - 1);
                resolved[sizeof(resolved) - 1] = '\0';
            } else {
                char base[MAX_PATH];
                rc = resolve_dirfd_base(dirfd, path, base, sizeof(base));
                if (rc < 0) return rc;
                rc = smart_vfs_lookup(base, path, !(flags & AT_SYMLINK_NOFOLLOW), &vn, resolved);
                if (rc < 0) return rc;
            }
        }
        if (resolved[0] && (vfs_path_mount_flags(resolved) & MS_RDONLY)) { vnode_unref(vn); return -EROFS; }
        if (p->fsuid != 0) {
            if (nu != (uid_t)-1 && nu != vn->uid) { vnode_unref(vn); return -EPERM; }
            if (ng != (gid_t)-1 && ng != vn->gid) {
                if (p->fsuid != vn->uid) { vnode_unref(vn); return -EPERM; }
                bool ok = (ng == p->fsgid);
                for (int i = 0; !ok && i < p->ngroups; i++) {
                    if (p->groups[i] == ng) ok = true;
                }
                if (!ok) { vnode_unref(vn); return -EPERM; }
            }
        }
        if (nu != (uid_t)-1) vn->uid = nu;
        if (ng != (gid_t)-1) vn->gid = ng;
        if (!S_ISDIR(vn->mode) && (nu != (uid_t)-1 || ng != (gid_t)-1)) {
            vn->mode &= ~(mode_t)04000; /* always clear S_ISUID */
            if (vn->mode & 0010) {
                vn->mode &= ~(mode_t)02000; /* clear S_ISGID only when S_IXGRP is set */
            }
        }
        vn->ctime = clock_realtime_sec();
        if (g_inotify_active > 0) inotify_emit_path(resolved, vn, IN_ATTRIB);
        vnode_unref(vn);
        return 0;
    }

    case SYS_fallocate: {
        file_t *f = fd_get(p->fdt, (int)(int32_t)a0);
        if (!f || !file_can_write_mode(f)) return -EBADF;
        if (f->type == FILE_TYPE_PIPE || f->type == FILE_TYPE_SOCKET) return -ESPIPE;
        if (f->type != FILE_TYPE_VNODE || !f->vn) return -EBADF;
        if (S_ISFIFO(f->vn->mode)) return -ESPIPE;
        if (!S_ISREG(f->vn->mode)) return -ENODEV;
        if (f->path[0] && (vfs_path_mount_flags(f->path) & MS_RDONLY)) return -EROFS;
        int mode = (int)(int32_t)a1;
        off_t off = (off_t)a2;
        off_t len = (off_t)a3;
        if (off < 0 || len <= 0) return -EINVAL;
        if (off > (off_t)(0x7FFFFFFFFFFFFFFFLL - len)) return -EFBIG;
        if (mode & 0x02 /* FALLOC_FL_PUNCH_HOLE */) {
            if (!(mode & 0x01 /* FALLOC_FL_KEEP_SIZE */)) return -EOPNOTSUPP;
            if (f->vn->ops && f->vn->ops->write && off < f->vn->size) {
                uint8_t zeros[4096];
                memset(zeros, 0, sizeof(zeros));
                off_t end = MIN(off + len, f->vn->size);
                for (off_t pos = off; pos < end; ) {
                    size_t ch = (size_t)MIN((off_t)sizeof(zeros), end - pos);
                    f->vn->ops->write(f->vn, zeros, ch, pos);
                    pos += (off_t)ch;
                }
            }
            return 0;
        }
        if (mode != 0 && mode != 1 /* FALLOC_FL_KEEP_SIZE */) return -EOPNOTSUPP;
        if (mode == 0 && off + len > f->vn->size && f->vn->ops && f->vn->ops->truncate) {
            int rc = f->vn->ops->truncate(f->vn, off + len);
            if (rc < 0) return rc;
        }
        return 0;
    }

    case SYS_fadvise64: {
        file_t *f = fd_get(p->fdt, (int)(int32_t)a0);
        if (!f || (f->flags & O_PATH)) return -EBADF;
        if (f->type == FILE_TYPE_PIPE || f->type == FILE_TYPE_SOCKET) return -ESPIPE;
        if (f->type == FILE_TYPE_VNODE && f->vn && S_ISFIFO(f->vn->mode)) return -ESPIPE;
        off_t len = (off_t)a2;
        int advice = (int)(int32_t)a3;
        if (len < 0) return -EINVAL;
        if (advice < 0 || advice > 5) return -EINVAL;
        return 0;
    }

    default:
        *handled = false;
        return -ENOSYS;
    }
}

/* ==================== Lightweight C Syscall Fast Path (Small Stack Frames) ==================== */

static inline int fast_fd_alloc_vnode(proc_t *p, file_t *f, uint32_t fd_flags) {
    fd_table_t *t = p->fdt;
    int limit = MAX_FD;
    if (p->rlimits[7].rlim_cur < (uint64_t)limit) {
        limit = (int)p->rlimits[7].rlim_cur;
    }
    int fd = t->first_free_fd;
    if (__builtin_expect(fd < limit && !t->entries[fd].file, 1)) {
        t->entries[fd].file = f;
        t->entries[fd].fd_flags = fd_flags;
        t->vnode_mask[fd >> 6] |= (1ULL << (fd & 63));
        if (fd >= t->max_fd) t->max_fd = fd + 1;
        t->first_free_fd = fd + 1;
        return fd;
    }
    return fd_alloc(t, f, fd_flags, 0);
}

static __attribute__((noinline)) int64_t fast_sys_fstat_vn(vnode_t *vn, vaddr_t ubuf) {
    struct kstat st;
    if (__builtin_expect(vnode_is_tmpfs(vn), 1)) {
        tmpfs_node_t *tn = (tmpfs_node_t *)vn->fs_data;
        st.st_dev        = vn->dev;
        st.st_ino        = vn->ino;
        st.st_mode       = vn->mode;
        st.st_nlink      = vn->nlink;
        st.st_uid        = vn->uid;
        st.st_gid        = vn->gid;
        st.st_rdev       = vn->rdev;
        st.__pad1        = 0;
        st.st_size       = vn->size;
        st.st_blksize    = 4096;
        st.__pad2        = 0;
        st.st_blocks     = (tn && tn->uses_pages)
                           ? (int64_t)(tn->alloc_pages * (PAGE_SIZE / 512))
                           : (vn->size + 511) / 512;
        st.st_atime_sec  = vn->atime;
        st.st_atime_nsec = 0;
        st.st_mtime_sec  = vn->mtime;
        st.st_mtime_nsec = 0;
        st.st_ctime_sec  = vn->ctime;
        st.st_ctime_nsec = 0;
        st.__unused[0]   = 0;
        st.__unused[1]   = 0;
    } else {
        vn->ops->stat(vn, &st);
    }
    if (__builtin_expect(ubuf < PAGE_SIZE || ubuf >= USER_VA_MAX ||
                         sizeof(st) > USER_VA_MAX - ubuf, 0)) {
        return -EFAULT;
    }
    return (arch_uaccess_copy((void *)ubuf, &st, sizeof(st)) < 0) ? -EFAULT : 0;
}

static __attribute__((noinline)) int64_t fast_sys_statx_empty(proc_t *p, int dirfd, vaddr_t ubuf,
                                                              uint32_t req_mask, int flags) {
    if ((flags & ~0x7900) != 0 || (flags & 0x6000) == 0x6000) return -EINVAL;
    if ((req_mask & 0x80000000U) != 0) return -EINVAL;
    file_t *f = fd_get(p->fdt, dirfd);
    if (!f) return -EBADF;
    if (f->type != FILE_TYPE_VNODE || !f->vn || !f->vn->ops || !f->vn->ops->stat) {
        return FAST_SYSCALL_FALLBACK;
    }
    struct linux_statx sx;
    if (vnode_is_tmpfs(f->vn)) {
        tmpfs_fill_statx(f->vn, &sx);
    } else {
        struct kstat st;
        f->vn->ops->stat(f->vn, &st);
        bool has_ff = (S_ISREG(f->vn->mode) || S_ISDIR(f->vn->mode));
        fill_statx_from_kstat(&st, has_ff ? f->vn->fs_flags : 0, has_ff, &sx);
    }
    if (__builtin_expect(ubuf < PAGE_SIZE || ubuf >= USER_VA_MAX ||
                         sizeof(sx) > USER_VA_MAX - ubuf, 0)) {
        return -EFAULT;
    }
    return (arch_uaccess_copy((void *)ubuf, &sx, sizeof(sx)) < 0) ? -EFAULT : 0;
}

static __attribute__((noinline)) int64_t fast_sys_statx_path(proc_t *p, int dirfd, vaddr_t upath,
                                                             int flags, uint32_t req_mask, vaddr_t ubuf) {
    if ((flags & ~0x7900) != 0 || (flags & 0x6000) == 0x6000) return -EINVAL;
    if ((req_mask & 0x80000000U) != 0) return -EINVAL;
    char path[128];
    int plen = copy_str_from_user(path, upath, sizeof(path));
    if (plen <= 0) return FAST_SYSCALL_FALLBACK;
    vnode_t *vn = NULL;
    bool need_unref = false;
    if (path[0] == '/' && vfs_lookup_path_fast_noref(p, path, (size_t)plen, &vn, NULL) == 0) {
        /* Hit dcache/last-path without refcount churn */
    } else {
        const char *base = (path[0] == '/') ? "/" : (dirfd == AT_FDCWD ? p->cwd : NULL);
        if (!base) return FAST_SYSCALL_FALLBACK;
        if (vfs_lookup_path_mflags(base, path, !(flags & AT_SYMLINK_NOFOLLOW), &vn, NULL, NULL) < 0 || !vn) {
            return FAST_SYSCALL_FALLBACK;
        }
        need_unref = true;
    }
    if (!vn->ops || !vn->ops->stat) {
        if (need_unref) vnode_unref(vn);
        return FAST_SYSCALL_FALLBACK;
    }
    struct linux_statx sx;
    if (vnode_is_tmpfs(vn)) {
        tmpfs_fill_statx(vn, &sx);
    } else {
        struct kstat st;
        vn->ops->stat(vn, &st);
        bool has_ff = (S_ISREG(vn->mode) || S_ISDIR(vn->mode));
        fill_statx_from_kstat(&st, has_ff ? vn->fs_flags : 0, has_ff, &sx);
    }
    if (need_unref) vnode_unref(vn);
    return (copy_to_user(ubuf, &sx, sizeof(sx)) < 0) ? -EFAULT : 0;
}

static __attribute__((noinline)) int64_t fast_sys_fstatat_path(proc_t *p, int dirfd, vaddr_t upath,
                                                               vaddr_t ubuf, int flags) {
    if (flags & AT_EMPTY_PATH) {
        if (__builtin_expect(upath < PAGE_SIZE || upath >= USER_VA_MAX, 0)) return -EFAULT;
        int c0 = arch_uaccess_read_u8((const void *)upath);
        if (__builtin_expect(c0 < 0, 0)) return -EFAULT;
        if (c0 == 0) {
            file_t *f = fd_get(p->fdt, dirfd);
            if (!f) return -EBADF;
            if (f->type == FILE_TYPE_VNODE && f->vn && f->vn->ops && f->vn->ops->stat) {
                return fast_sys_fstat_vn(f->vn, ubuf);
            }
            return FAST_SYSCALL_FALLBACK;
        }
    }
    char path[128];
    int plen = copy_str_from_user(path, upath, sizeof(path));
    if (plen <= 0) return FAST_SYSCALL_FALLBACK;
    vnode_t *vn = NULL;
    bool need_unref = false;
    if (path[0] == '/' && vfs_lookup_path_fast_noref(p, path, (size_t)plen, &vn, NULL) == 0) {
        /* Hit dcache/last-path without refcount churn */
    } else {
        const char *base = (path[0] == '/') ? "/" : (dirfd == AT_FDCWD ? p->cwd : NULL);
        if (!base) return FAST_SYSCALL_FALLBACK;
        if (vfs_lookup_path_mflags(base, path, !(flags & AT_SYMLINK_NOFOLLOW), &vn, NULL, NULL) < 0 || !vn) {
            return FAST_SYSCALL_FALLBACK;
        }
        need_unref = true;
    }
    if (!vn->ops || !vn->ops->stat) {
        if (need_unref) vnode_unref(vn);
        return FAST_SYSCALL_FALLBACK;
    }
    struct kstat st;
    vn->ops->stat(vn, &st);
    if (need_unref) vnode_unref(vn);
    return (copy_to_user(ubuf, &st, sizeof(st)) < 0) ? -EFAULT : 0;
}

static __attribute__((noinline)) int64_t fast_sys_openat_slow(proc_t *p, int dirfd, vaddr_t upath,
                                                              uint32_t flags, mode_t mode) {
    if (dirfd != AT_FDCWD) return FAST_SYSCALL_FALLBACK;
    if ((flags & O_TMPFILE) == O_TMPFILE || (flags & (O_PATH | O_DIRECTORY))) {
        return FAST_SYSCALL_FALLBACK;
    }
    char path[128];
    int plen = copy_str_from_user(path, upath, sizeof(path));
    if (plen <= 0) return FAST_SYSCALL_FALLBACK;

    if (flags & O_CREAT) {
        vnode_t *fp_dir = NULL;
        const char *fp_leaf = NULL;
        size_t fp_llen = 0;
        uint32_t fp_lhash = 0;
        uint64_t fp_mf = 0;
        int lrc = (path[0] == '/')
                  ? vfs_lookup_parent_fast(p, path, (size_t)plen, &fp_dir, &fp_leaf, &fp_llen, &fp_lhash, &fp_mf)
                  : vfs_lookup_parent_fast_rel(p, path, (size_t)plen, &fp_dir, &fp_leaf, &fp_llen, &fp_lhash, &fp_mf);
        if (lrc == 0 &&
            fp_dir && S_ISDIR(fp_dir->mode) && vnode_is_tmpfs(fp_dir) &&
            !(fp_mf & MS_RDONLY) && !(fp_dir->fs_flags & (0x10U | 0x20U)) &&
            (p->fsuid == 0 || vfs_check_perm(fp_dir, 2 | 1, false) == 0)) {
            vnode_t *tvn = NULL;
            bool created = false;
            gid_t ngid = (fp_dir->mode & 02000) ? fp_dir->gid : p->fsgid;
            mode_t cmode = (mode & ~p->umask) & 07777;
            if (p->fsuid != 0 && (cmode & 02000) && !user_in_group(p, ngid)) {
                cmode &= ~(mode_t)02000;
            }
            int orc = tmpfs_open_or_create(fp_dir, fp_leaf, fp_llen, fp_lhash,
                                           cmode, p->fsuid, ngid,
                                           (flags & O_EXCL) != 0, &created, &tvn);
            if (orc == 0 && tvn && (created || (!S_ISLNK(tvn->mode) && !S_ISDIR(tvn->mode)))) {
                if (created) {
                    if (__builtin_expect(g_inotify_active > 0, 0)) {
                        inotify_emit(fp_dir->dev, fp_dir->ino, IN_CREATE, 0, fp_leaf);
                    }
                } else {
                    if (__builtin_expect(p->fsuid != 0, 0)) {
                        uint32_t acc = flags & O_ACCMODE;
                        int want = ((acc == O_RDONLY || acc == O_RDWR) ? 4 : 0) |
                                   ((acc == O_WRONLY || acc == O_RDWR || (flags & O_TRUNC)) ? 2 : 0);
                        if (vfs_check_perm(tvn, want, false) < 0) {
                            vnode_unref(tvn);
                            return -EACCES;
                        }
                    }
                    if ((flags & O_TRUNC) && S_ISREG(tvn->mode) && tvn->ops && tvn->ops->truncate) {
                        tvn->ops->truncate(tvn, 0);
                    }
                }
                file_t *tf = file_alloc();
                if (!tf) { vnode_unref(tvn); return -ENOMEM; }
                tf->type = FILE_TYPE_VNODE;
                tf->flags = flags;
                tf->vn = tvn;
                tf->offset = (flags & O_APPEND) ? tvn->size : 0;
                tf->mount_flags = fp_mf;
                tf->mount_gen = vfs_mount_gen();
                if (path[0] == '/') {
                    memcpy(tf->path, path, (size_t)plen + 1);
                } else {
                    size_t clen = strlen(p->cwd);
                    if (clen == 1 && p->cwd[0] == '/') {
                        tf->path[0] = '/';
                        memcpy(tf->path + 1, path, (size_t)plen + 1);
                    } else if (clen + 1 + (size_t)plen < sizeof(tf->path)) {
                        memcpy(tf->path, p->cwd, clen);
                        tf->path[clen] = '/';
                        memcpy(tf->path + clen + 1, path, (size_t)plen + 1);
                    } else {
                        tf->path[0] = '\0';
                    }
                }
                int tfd = fast_fd_alloc_vnode(p, tf, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0);
                if (tfd < 0) { file_unref(tf); return tfd; }
                if (__builtin_expect(g_inotify_active > 0, 0)) {
                    inotify_emit_path(tf->path, tvn, IN_OPEN);
                }
                return tfd;
            }
            if (tvn) vnode_unref(tvn);
            if (orc == -EEXIST) return -EEXIST;
        }
        return FAST_SYSCALL_FALLBACK;
    }

    if ((flags & O_TRUNC) || g_inotify_active > 0) {
        return FAST_SYSCALL_FALLBACK;
    }
    /* Fast non-O_CREAT dcache hit for regular files */
    vnode_t *vn = NULL;
    uint64_t mf = 0;
    if (path[0] == '/' && vfs_lookup_path_fast_noref(p, path, (size_t)plen, &vn, &mf) == 0) {
        if (!S_ISREG(vn->mode) || ((flags & O_NOATIME) && p->fsuid != 0 && p->fsuid != vn->uid)) {
            return FAST_SYSCALL_FALLBACK;
        }
        uint32_t acc = flags & O_ACCMODE;
        if ((acc == O_WRONLY || acc == O_RDWR) && (mf & MS_RDONLY)) {
            return -EROFS;
        }
        if (__builtin_expect(p->fsuid != 0, 0)) {
            int want = ((acc == O_RDONLY || acc == O_RDWR) ? 4 : 0) |
                       ((acc == O_WRONLY || acc == O_RDWR) ? 2 : 0);
            if (vfs_check_perm(vn, want, false) < 0) return -EACCES;
        }
        vn->refcount++;
    } else {
        const char *base = (path[0] == '/') ? "/" : p->cwd;
        if (vfs_lookup_path_mflags(base, path, !(flags & O_NOFOLLOW), &vn, NULL, &mf) < 0 || !vn) {
            return FAST_SYSCALL_FALLBACK;
        }
        if (!S_ISREG(vn->mode) || ((flags & O_NOATIME) && p->fsuid != 0 && p->fsuid != vn->uid)) {
            vnode_unref(vn);
            return FAST_SYSCALL_FALLBACK;
        }
        uint32_t acc = flags & O_ACCMODE;
        if ((acc == O_WRONLY || acc == O_RDWR) && (mf & MS_RDONLY)) {
            vnode_unref(vn);
            return -EROFS;
        }
        if (__builtin_expect(p->fsuid != 0, 0)) {
            int want = ((acc == O_RDONLY || acc == O_RDWR) ? 4 : 0) |
                       ((acc == O_WRONLY || acc == O_RDWR) ? 2 : 0);
            if (vfs_check_perm(vn, want, false) < 0) {
                vnode_unref(vn);
                return -EACCES;
            }
        }
    }
    file_t *tf = file_alloc();
    if (!tf) { vnode_unref(vn); return -ENOMEM; }
    tf->type = FILE_TYPE_VNODE;
    tf->flags = flags;
    tf->vn = vn;
    tf->offset = (flags & O_APPEND) ? vn->size : 0;
    tf->mount_flags = mf;
    tf->mount_gen = vfs_mount_gen();
    if (path[0] == '/') {
        memcpy(tf->path, path, (size_t)plen + 1);
    } else {
        size_t clen = strlen(p->cwd);
        if (clen == 1 && p->cwd[0] == '/') {
            tf->path[0] = '/';
            memcpy(tf->path + 1, path, (size_t)plen + 1);
        } else if (clen + 1 + (size_t)plen < sizeof(tf->path)) {
            memcpy(tf->path, p->cwd, clen);
            tf->path[clen] = '/';
            memcpy(tf->path + clen + 1, path, (size_t)plen + 1);
        } else {
            tf->path[0] = '\0';
        }
    }
    int tfd = fast_fd_alloc_vnode(p, tf, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0);
    if (tfd < 0) { file_unref(tf); return tfd; }
    return tfd;
}

static __attribute__((noinline)) int64_t fast_sys_openat(proc_t *p, int dirfd, vaddr_t upath,
                                                         uint32_t flags, mode_t mode) {
    if (__builtin_expect((flags & O_CREAT) &&
                         (flags & O_TMPFILE) != O_TMPFILE &&
                         !(flags & (O_PATH | O_DIRECTORY)) &&
                         g_inotify_active == 0 &&
                         p->fsuid == 0 &&
                         g_last_dir.gen == g_dcache_gen &&
                         g_last_dir.is_tmpfs_rw &&
                         upath >= PAGE_SIZE && upath < USER_VA_MAX - 256, 1)) {
        vnode_t *fp_dir = g_last_dir.vn;
        if (__builtin_expect(!(fp_dir->fs_flags & (0x10U | 0x20U)), 1)) {
            uint64_t leaf_words[4];
            char *leaf = (char *)leaf_words;
            uint32_t lhash = 0;
            size_t dlen = (size_t)g_last_dir.path_len;
            ssize_t llen = arch_uaccess_match_dir_leaf((const char *)upath,
                                                       g_last_dir.path, dlen + 1,
                                                       leaf, &lhash);
            if (__builtin_expect(llen > 0, 1)) {
                if (__builtin_expect(!(leaf[0] == '.' && (llen == 1 || (llen == 2 && leaf[1] == '.'))), 1)) {
                    vnode_t *tvn = NULL;
                    bool created = false;
                    gid_t ngid = (fp_dir->mode & 02000) ? fp_dir->gid : p->fsgid;
                    mode_t cmode = (mode & ~p->umask) & 07777;
                    int orc = tmpfs_open_or_create_w0(fp_dir, leaf, (size_t)llen, lhash,
                                                      leaf_words[0], cmode, 0, ngid,
                                                      (flags & O_EXCL) != 0, &created, &tvn);
                    if (__builtin_expect(orc == 0 && tvn != NULL, 1)) {
                        if (__builtin_expect(!created, 0)) {
                            if (S_ISLNK(tvn->mode) || S_ISDIR(tvn->mode)) {
                                vnode_unref(tvn);
                                return FAST_SYSCALL_FALLBACK;
                            }
                            if ((flags & O_TRUNC) && S_ISREG(tvn->mode) && tvn->ops && tvn->ops->truncate) {
                                tvn->ops->truncate(tvn, 0);
                            }
                        }
                        file_t *tf = g_file_free;
                        if (__builtin_expect(tf != NULL, 1)) {
                            g_file_free = (file_t *)tf->vn;
                            tf->refcount = 1;
                        } else {
                            tf = file_alloc();
                            if (__builtin_expect(!tf, 0)) { vnode_unref(tvn); return -ENOMEM; }
                        }
                        tf->type = FILE_TYPE_VNODE;
                        tf->flags = flags;
                        tf->vn = tvn;
                        tf->offset = (flags & O_APPEND) ? tvn->size : 0;
                        tf->mount_flags = g_last_dir.mflags;
                        tf->mount_gen = vfs_mount_gen();
                        memcpy(tf->path, g_last_dir.path, dlen + 1);
                        if (__builtin_expect(llen < 8, 1)) {
                            memcpy(tf->path + dlen + 1, &leaf_words[0], 8);
                        } else {
                            memcpy(tf->path + dlen + 1, leaf, (size_t)llen + 1);
                        }
                        int tfd = fast_fd_alloc_vnode(p, tf, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0);
                        if (__builtin_expect(tfd < 0, 0)) { file_unref(tf); return tfd; }
                        return tfd;
                    }
                    if (tvn) vnode_unref(tvn);
                    if (orc == -EEXIST) return -EEXIST;
                }
            } else if (llen == -EFAULT) {
                return -EFAULT;
            }
        }
    }
    return fast_sys_openat_slow(p, dirfd, upath, flags, mode);
}

static __attribute__((noinline)) int64_t fast_sys_unlinkat_slow(proc_t *p, int dirfd, vaddr_t upath) {
    char path[128];
    int plen = copy_str_from_user(path, upath, sizeof(path));
    if (plen <= 0) return FAST_SYSCALL_FALLBACK;

    vnode_t *fp_dir = NULL;
    const char *fp_leaf = NULL;
    size_t fp_llen = 0;
    uint32_t fp_lhash = 0;
    uint64_t fp_mf = 0;
    int lrc;
    if (path[0] == '/') {
        lrc = vfs_lookup_parent_fast(p, path, (size_t)plen, &fp_dir, &fp_leaf, &fp_llen, &fp_lhash, &fp_mf);
    } else if (dirfd == AT_FDCWD) {
        lrc = vfs_lookup_parent_fast_rel(p, path, (size_t)plen, &fp_dir, &fp_leaf, &fp_llen, &fp_lhash, &fp_mf);
    } else {
        return FAST_SYSCALL_FALLBACK;
    }
    if (lrc == 0 &&
        fp_dir && S_ISDIR(fp_dir->mode) && vnode_is_tmpfs(fp_dir) &&
        !(fp_mf & MS_RDONLY) && !(fp_dir->fs_flags & (0x10U | 0x20U)) &&
        (p->fsuid == 0 || vfs_check_perm(fp_dir, 2 | 1, false) == 0)) {
        return tmpfs_unlink_fast(fp_dir, fp_leaf, fp_llen, fp_lhash);
    }
    return FAST_SYSCALL_FALLBACK;
}

static __attribute__((noinline)) int64_t fast_sys_unlinkat(proc_t *p, int dirfd, vaddr_t upath, int flags) {
    if (__builtin_expect(flags != 0 || g_inotify_active > 0 || g_xattr_count > 0, 0)) {
        return FAST_SYSCALL_FALLBACK;
    }
    if (__builtin_expect(p->fsuid == 0 &&
                         g_last_dir.gen == g_dcache_gen &&
                         g_last_dir.is_tmpfs_rw &&
                         upath >= PAGE_SIZE && upath < USER_VA_MAX - 256, 1)) {
        vnode_t *fp_dir = g_last_dir.vn;
        if (__builtin_expect(!(fp_dir->fs_flags & (0x10U | 0x20U)), 1)) {
            uint64_t leaf_words[4];
            char *leaf = (char *)leaf_words;
            uint32_t lhash = 0;
            ssize_t llen = arch_uaccess_match_dir_leaf((const char *)upath,
                                                       g_last_dir.path,
                                                       (size_t)g_last_dir.path_len + 1,
                                                       leaf, &lhash);
            if (__builtin_expect(llen > 0, 1)) {
                if (__builtin_expect(!(leaf[0] == '.' && (llen == 1 || (llen == 2 && leaf[1] == '.'))), 1)) {
                    return tmpfs_unlink_fast_w0(fp_dir, leaf, (size_t)llen, lhash, leaf_words[0]);
                }
            } else if (llen == -EFAULT) {
                return -EFAULT;
            }
        }
    }
    return fast_sys_unlinkat_slow(p, dirfd, upath);
}

static inline int swar_popcount64(uint64_t x) {
    x -= (x >> 1) & 0x5555555555555555ULL;
    x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
    return (int)((((x + (x >> 4)) & 0x0F0F0F0F0F0F0F0FULL) * 0x0101010101010101ULL) >> 56);
}

static __attribute__((noinline)) int64_t fast_sys_pselect6_wide(fd_table_t *fdt, int nfds,
                                                                vaddr_t ur, vaddr_t uw, vaddr_t ue,
                                                                bool zero_to, bool has_to) {
    int nwords = (nfds + 63) >> 6;
    uint64_t rmask[MAX_FD / 64];
    uint64_t wmask[MAX_FD / 64];
    uint64_t emask[MAX_FD / 64];
    size_t mask_bytes = (size_t)((nfds + 7) >> 3);
    if (mask_bytes > sizeof(rmask)) mask_bytes = sizeof(rmask);
    size_t zbytes = (size_t)nwords * sizeof(uint64_t);
    if (ur) {
        memset(rmask, 0, zbytes);
        if (ur < PAGE_SIZE || ur >= USER_VA_MAX || mask_bytes > USER_VA_MAX - ur ||
            arch_uaccess_copy(rmask, (const void *)ur, mask_bytes) < 0) return -EFAULT;
    }
    if (uw) {
        memset(wmask, 0, zbytes);
        if (uw < PAGE_SIZE || uw >= USER_VA_MAX || mask_bytes > USER_VA_MAX - uw ||
            arch_uaccess_copy(wmask, (const void *)uw, mask_bytes) < 0) return -EFAULT;
    }
    if (ue) {
        memset(emask, 0, zbytes);
        if (ue < PAGE_SIZE || ue >= USER_VA_MAX || mask_bytes > USER_VA_MAX - ue ||
            arch_uaccess_copy(emask, (const void *)ue, mask_bytes) < 0) return -EFAULT;
    }
    int tail_bits = nfds & 63;
    uint64_t tail_mask = tail_bits ? ((1ULL << tail_bits) - 1ULL) : ~0ULL;
    bool r_dirty = false, w_dirty = false, e_dirty = false;
    int ready = 0;
    for (int w = 0; w < nwords; w++) {
        uint64_t tm = (w == nwords - 1) ? tail_mask : ~0ULL;
        uint64_t raw_r = ur ? rmask[w] : 0;
        uint64_t raw_w = uw ? wmask[w] : 0;
        uint64_t raw_e = ue ? emask[w] : 0;
        uint64_t rw = raw_r & tm;
        uint64_t ww = raw_w & tm;
        uint64_t ew = raw_e & tm;
        if (raw_r != rw) { rmask[w] = rw; r_dirty = true; }
        if (raw_w != ww) { wmask[w] = ww; w_dirty = true; }
        if (raw_e != 0)  { emask[w] = 0;  e_dirty = true; }
        uint64_t active = rw | ww | ew;
        if (!active) continue;
        if ((active & ~fdt->vnode_mask[w]) != 0) return FAST_SYSCALL_FALLBACK;
        if (rw) ready += swar_popcount64(rw);
        if (ww) ready += swar_popcount64(ww);
    }
    if (ready == 0 && !(has_to && zero_to)) return FAST_SYSCALL_FALLBACK;
    if (ur && r_dirty && arch_uaccess_copy((void *)ur, rmask, mask_bytes) < 0) return -EFAULT;
    if (uw && w_dirty && arch_uaccess_copy((void *)uw, wmask, mask_bytes) < 0) return -EFAULT;
    if (ue && e_dirty && arch_uaccess_copy((void *)ue, emask, mask_bytes) < 0) return -EFAULT;
    return ready;
}

static __attribute__((noinline)) int64_t fast_sys_pselect6(proc_t *p, int nfds, vaddr_t ur,
                                                           vaddr_t uw, vaddr_t ue,
                                                           vaddr_t uto, vaddr_t usig) {
    if (__builtin_expect(nfds < 0, 0)) return -EINVAL;
    if (__builtin_expect(nfds > MAX_FD, 0)) nfds = MAX_FD;
    fd_table_t *fdt = p->fdt;
    if (__builtin_expect(!fdt, 0)) return FAST_SYSCALL_FALLBACK;
    bool zero_to = false;
    if (uto) {
        struct timespec ts;
        if (__builtin_expect(uto < PAGE_SIZE || uto >= USER_VA_MAX ||
                             sizeof(ts) > USER_VA_MAX - uto ||
                             arch_uaccess_copy(&ts, (const void *)uto, sizeof(ts)) < 0, 0)) {
            return -EFAULT;
        }
        if (__builtin_expect(ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL, 0)) {
            return -EINVAL;
        }
        zero_to = (ts.tv_sec == 0 && ts.tv_nsec == 0);
    }
    if (__builtin_expect(usig != 0, 0)) {
        struct { uint64_t ss_ptr; size_t ss_len; } sigarg;
        if (usig < PAGE_SIZE || usig >= USER_VA_MAX ||
            sizeof(sigarg) > USER_VA_MAX - usig ||
            arch_uaccess_copy(&sigarg, (const void *)usig, sizeof(sigarg)) < 0) {
            return -EFAULT;
        }
        if (sigarg.ss_ptr != 0) return FAST_SYSCALL_FALLBACK;
    }
    if (__builtin_expect(nfds == 0, 0)) {
        return (uto && zero_to) ? 0 : FAST_SYSCALL_FALLBACK;
    }
    if (__builtin_expect(nfds > 128, 0)) {
        return fast_sys_pselect6_wide(fdt, nfds, ur, uw, ue, zero_to, uto != 0);
    }

    size_t mask_bytes = (size_t)((nfds + 7) >> 3);
    if (__builtin_expect(ur != 0 && uw == 0 && ue == 0, 1)) {
        uint64_t rmask[2] = { 0, 0 };
        if (__builtin_expect(ur < PAGE_SIZE || ur >= USER_VA_MAX ||
                             mask_bytes > USER_VA_MAX - ur ||
                             arch_uaccess_copy(rmask, (const void *)ur, mask_bytes) < 0, 0)) {
            return -EFAULT;
        }
        int ready = 0;
        if (nfds <= 64) {
            uint64_t tm = (nfds == 64) ? ~0ULL : ((1ULL << nfds) - 1ULL);
            uint64_t rw0 = rmask[0] & tm;
            if (__builtin_expect((rw0 & ~fdt->vnode_mask[0]) != 0, 0)) return FAST_SYSCALL_FALLBACK;
            if (rw0) ready = swar_popcount64(rw0);
            if (__builtin_expect(ready == 0 && !(uto && zero_to), 0)) return FAST_SYSCALL_FALLBACK;
            if (__builtin_expect(rmask[0] != rw0, 0)) {
                rmask[0] = rw0;
                if (arch_uaccess_copy((void *)ur, rmask, mask_bytes) < 0) return -EFAULT;
            }
            return ready;
        }
        uint64_t tm = (nfds == 128) ? ~0ULL : ((1ULL << (nfds - 64)) - 1ULL);
        uint64_t rw0 = rmask[0];
        uint64_t rw1 = rmask[1] & tm;
        if (__builtin_expect(((rw0 & ~fdt->vnode_mask[0]) | (rw1 & ~fdt->vnode_mask[1])) != 0, 0)) {
            return FAST_SYSCALL_FALLBACK;
        }
        if (rw0) ready += swar_popcount64(rw0);
        if (rw1) ready += swar_popcount64(rw1);
        if (__builtin_expect(ready == 0 && !(uto && zero_to), 0)) return FAST_SYSCALL_FALLBACK;
        if (__builtin_expect(rmask[1] != rw1, 0)) {
            rmask[1] = rw1;
            if (arch_uaccess_copy((void *)ur, rmask, mask_bytes) < 0) return -EFAULT;
        }
        return ready;
    }

    int nwords = (nfds + 63) >> 6;
    uint64_t rmask[2] = { 0, 0 };
    uint64_t wmask[2] = { 0, 0 };
    uint64_t emask[2] = { 0, 0 };
    if (ur) {
        if (ur < PAGE_SIZE || ur >= USER_VA_MAX || mask_bytes > USER_VA_MAX - ur ||
            arch_uaccess_copy(rmask, (const void *)ur, mask_bytes) < 0) return -EFAULT;
    }
    if (uw) {
        if (uw < PAGE_SIZE || uw >= USER_VA_MAX || mask_bytes > USER_VA_MAX - uw ||
            arch_uaccess_copy(wmask, (const void *)uw, mask_bytes) < 0) return -EFAULT;
    }
    if (ue) {
        if (ue < PAGE_SIZE || ue >= USER_VA_MAX || mask_bytes > USER_VA_MAX - ue ||
            arch_uaccess_copy(emask, (const void *)ue, mask_bytes) < 0) return -EFAULT;
    }
    int tail_bits = nfds & 63;
    uint64_t tail_mask = tail_bits ? ((1ULL << tail_bits) - 1ULL) : ~0ULL;
    bool r_dirty = false, w_dirty = false, e_dirty = false;
    int ready = 0;
    for (int w = 0; w < nwords; w++) {
        uint64_t tm = (w == nwords - 1) ? tail_mask : ~0ULL;
        uint64_t raw_r = ur ? rmask[w] : 0;
        uint64_t raw_w = uw ? wmask[w] : 0;
        uint64_t raw_e = ue ? emask[w] : 0;
        uint64_t rw = raw_r & tm;
        uint64_t ww = raw_w & tm;
        uint64_t ew = raw_e & tm;
        if (raw_r != rw) { rmask[w] = rw; r_dirty = true; }
        if (raw_w != ww) { wmask[w] = ww; w_dirty = true; }
        if (raw_e != 0)  { emask[w] = 0;  e_dirty = true; }
        uint64_t active = rw | ww | ew;
        if (!active) continue;
        if ((active & ~fdt->vnode_mask[w]) != 0) return FAST_SYSCALL_FALLBACK;
        if (rw) ready += swar_popcount64(rw);
        if (ww) ready += swar_popcount64(ww);
    }
    if (ready == 0 && !(uto && zero_to)) return FAST_SYSCALL_FALLBACK;
    if (ur && r_dirty && arch_uaccess_copy((void *)ur, rmask, mask_bytes) < 0) return -EFAULT;
    if (uw && w_dirty && arch_uaccess_copy((void *)uw, wmask, mask_bytes) < 0) return -EFAULT;
    if (ue && e_dirty && arch_uaccess_copy((void *)ue, emask, mask_bytes) < 0) return -EFAULT;
    return ready;
}

static __attribute__((noinline)) int64_t fast_sys_iov(proc_t *p, uint64_t nr, uint64_t a0,
                                                      uint64_t a1, uint64_t a2, uint64_t a3) {
    bool is_pos = (nr == SYS_preadv || nr == SYS_pwritev);
    bool is_rd  = (nr == SYS_readv || nr == SYS_preadv);
    file_t *f = fd_get(p->fdt, (int)(int32_t)a0);
    if (!f || (is_pos && (f->flags & O_PATH)) ||
        (is_rd ? !file_can_read_mode(f) : !file_can_write_mode(f))) {
        return -EBADF;
    }
    bool is_tmpfs = file_is_tmpfs_fast(f);
    bool is_ext4  = !is_tmpfs && file_is_ext4_fast(f);
    if (!is_tmpfs && !is_ext4) return FAST_SYSCALL_FALLBACK;
    off_t off = is_pos ? (off_t)a3 : 0;
    if (is_pos && off < 0) return -EINVAL;
    int iovcnt = (int)(int32_t)a2;
    if (iovcnt == 0) return 0;
    if (iovcnt < 0 || iovcnt > 8) return FAST_SYSCALL_FALLBACK;
    struct iovec iovs[8];
    size_t iov_bytes = (size_t)iovcnt * sizeof(struct iovec);
    if (__builtin_expect(a1 < PAGE_SIZE || a1 >= USER_VA_MAX || iov_bytes > USER_VA_MAX - a1 ||
                         arch_uaccess_copy(iovs, (const void *)a1, iov_bytes) < 0, 0)) {
        if (copy_from_user(iovs, a1, iov_bytes) < 0) return -EFAULT;
    }
    /* Fast path for 1-iovec preadv/pwritev (iozone pwritev/preadv) */
    if (__builtin_expect(is_pos && iovcnt == 1, 0)) {
        vaddr_t u0 = iovs[0].iov_base;
        size_t l0 = iovs[0].iov_len;
        if ((ssize_t)l0 < 0) return -EINVAL;
        if (l0 == 0) return 0;
        if (u0 == 0 || u0 >= USER_VA_MAX) return -EFAULT;
        return is_tmpfs
               ? (is_rd ? tmpfs_read_user(f->vn, u0, l0, off) : tmpfs_write_user(f->vn, u0, l0, off))
               : (is_rd ? ext4_read_user(f->vn, u0, l0, off) : ext4_write_user(f->vn, u0, l0, off));
    }
    /* Fast path for 1- or 2-iovec ext4/tmpfs readv/writev (musl stdio fread/fwrite) */
    if (__builtin_expect(!is_pos && iovcnt <= 2, 1)) {
        vaddr_t u0 = iovs[0].iov_base;
        size_t l0 = iovs[0].iov_len;
        if (iovcnt == 1) {
            if ((ssize_t)l0 < 0) return -EINVAL;
            if (l0 == 0) return 0;
            if (u0 == 0 || u0 >= USER_VA_MAX) return -EFAULT;
            return is_tmpfs
                   ? (is_rd ? file_tmpfs_read_user(f, u0, l0) : file_tmpfs_write_user(f, u0, l0))
                   : (is_rd ? file_ext4_read_user(f, u0, l0) : file_ext4_write_user(f, u0, l0));
        }
        vaddr_t u1 = iovs[1].iov_base;
        size_t l1 = iovs[1].iov_len;
        if ((ssize_t)l0 < 0 || (ssize_t)l1 < 0 || l0 + l1 < l0 || l0 + l1 > 0x7FFFFFFFFFFFFFFFULL) {
            return -EINVAL;
        }
        if (l0 == 0 && l1 == 0) return 0;
        if (is_ext4 && l0 > 0 && l1 > 0 && u0 >= PAGE_SIZE && u1 >= PAGE_SIZE) {
            ssize_t r2 = is_rd ? file_ext4_readv2_user(f, u0, l0, u1, l1)
                               : file_ext4_writev2_user(f, u0, l0, u1, l1);
            if (__builtin_expect(r2 >= 0, 1)) return r2;
        }
        ssize_t total = 0;
        if (l0 > 0) {
            if (u0 == 0 || u0 >= USER_VA_MAX) return -EFAULT;
            ssize_t r0 = is_tmpfs
                         ? (is_rd ? file_tmpfs_read_user(f, u0, l0) : file_tmpfs_write_user(f, u0, l0))
                         : (is_rd ? file_ext4_read_user(f, u0, l0) : file_ext4_write_user(f, u0, l0));
            if (r0 < 0) return r0;
            total = r0;
            if ((size_t)r0 < l0) return total;
        }
        if (l1 > 0) {
            if (u1 == 0 || u1 >= USER_VA_MAX) return total > 0 ? total : -EFAULT;
            ssize_t r1 = is_tmpfs
                         ? (is_rd ? file_tmpfs_read_user(f, u1, l1) : file_tmpfs_write_user(f, u1, l1))
                         : (is_rd ? file_ext4_read_user(f, u1, l1) : file_ext4_write_user(f, u1, l1));
            if (r1 < 0) return total > 0 ? total : r1;
            total += r1;
        }
        return total;
    }
    uint64_t sum = 0;
    for (int i = 0; i < iovcnt; i++) {
        size_t ilen = iovs[i].iov_len;
        if ((ssize_t)ilen < 0 || sum + ilen < sum || sum + ilen > 0x7FFFFFFFFFFFFFFFULL) {
            return -EINVAL;
        }
        sum += ilen;
    }
    if (sum == 0) return 0;
    ssize_t total = 0;
    for (int i = 0; i < iovcnt; i++) {
        size_t rem = iovs[i].iov_len;
        vaddr_t uptr = iovs[i].iov_base;
        if (rem == 0) continue;
        if (uptr == 0 || uptr >= USER_VA_MAX) return total > 0 ? total : -EFAULT;
        ssize_t r;
        if (is_pos) {
            r = is_tmpfs
                ? (is_rd ? tmpfs_read_user(f->vn, uptr, rem, off + total)
                         : tmpfs_write_user(f->vn, uptr, rem, off + total))
                : (is_rd ? ext4_read_user(f->vn, uptr, rem, off + total)
                         : ext4_write_user(f->vn, uptr, rem, off + total));
        } else {
            r = is_tmpfs
                ? (is_rd ? file_tmpfs_read_user(f, uptr, rem) : file_tmpfs_write_user(f, uptr, rem))
                : (is_rd ? file_ext4_read_user(f, uptr, rem) : file_ext4_write_user(f, uptr, rem));
        }
        if (r < 0) return total > 0 ? total : r;
        total += r;
        if ((size_t)r < rem) break;
    }
    return total;
}

int64_t fast_sys_fs_handle(proc_t *p, uint64_t nr, uint64_t a0, uint64_t a1,
                           uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a5;
    switch (nr) {
    case SYS_read: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f || !file_can_read_mode(f)) return -EBADF;
        size_t len = (size_t)a2;
        if ((ssize_t)len < 0) return -EINVAL;
        if (len == 0) return 0;
        if (a1 == 0 || a1 >= USER_VA_MAX) return -EFAULT;
        if (f->type == FILE_TYPE_VNODE && f->vn) {
            if (S_ISDIR(f->vn->mode)) return -EISDIR;
            if (__builtin_expect(S_ISCHR(f->vn->mode) && g_inotify_active == 0 &&
                                 vnode_is_devfs(f->vn), 0)) {
                dev_t rd = f->vn->rdev;
                if (rd == ((1ULL << 8) | 3ULL)) {
                    return (a1 < PAGE_SIZE || len > USER_VA_MAX - a1) ? -EFAULT : 0;
                }
                if (rd == ((1ULL << 8) | 5ULL) && len <= PAGE_SIZE) {
                    return (copy_to_user(a1, g_sys_zero_page, len) < 0) ? -EFAULT : (int64_t)len;
                }
            }
            if (file_is_tmpfs_fast(f)) return file_tmpfs_read_user(f, a1, len);
            if (file_is_ext4_fast(f)) return file_ext4_read_user(f, a1, len);
        } else if (f->type == FILE_TYPE_PIPE) {
            return pipe_read_fast(p, f, a1, len);
        }
        return FAST_SYSCALL_FALLBACK;
    }
    case SYS_write: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f || !file_can_write_mode(f)) return -EBADF;
        size_t len = (size_t)a2;
        if ((ssize_t)len < 0) return -EINVAL;
        if (len == 0) return 0;
        if (a1 == 0 || a1 >= USER_VA_MAX) return -EFAULT;
        if (f->type == FILE_TYPE_VNODE && f->vn) {
            if (S_ISDIR(f->vn->mode)) return -EBADF;
            if (__builtin_expect(S_ISCHR(f->vn->mode) && g_inotify_active == 0 &&
                                 vnode_is_devfs(f->vn), 0)) {
                dev_t rd = f->vn->rdev;
                if (rd == ((1ULL << 8) | 3ULL) || rd == ((1ULL << 8) | 5ULL)) {
                    return (a1 < PAGE_SIZE || len > USER_VA_MAX - a1) ? -EFAULT : (int64_t)len;
                }
            }
            if (file_is_tmpfs_fast(f)) {
                vnode_t *vn = f->vn;
                tmpfs_node_t *tn = (tmpfs_node_t *)vn->fs_data;
                off_t off = f->offset;
                if (__builtin_expect(g_inotify_active == 0 &&
                                     !(f->flags & O_APPEND) &&
                                     !vn->ro_cached &&
                                     tn && tn->alloc_pages == 0 &&
                                     len > TMPFS_INLINE_MAX && len <= 65536 &&
                                     (tn->uses_pages || vn->size == 0) &&
                                     off >= 0 && (uint64_t)off <= TMPFS_MAX_SIZE - len &&
                                     a1 >= PAGE_SIZE && len <= USER_VA_MAX - a1, 1)) {
                    int zrc = mm_uaccess_is_zero_fast(p->mm, a1, len);
                    if (__builtin_expect(zrc == 1, 1)) {
                        tn->uses_pages = true;
                        uint64_t end = (uint64_t)off + len;
                        if ((int64_t)end > vn->size) vn->size = (int64_t)end;
                        uint64_t ticks = arch_time_ticks();
                        int64_t now = __builtin_expect(g_rt_sec_valid &&
                                                       (int64_t)(g_rt_next_sec_ticks - ticks) > 0, 1)
                                      ? g_rt_sec_cached : clock_realtime_sec();
                        vn->mtime = vn->ctime = now;
                        f->offset = (off_t)end;
                        return (int64_t)len;
                    }
                    if (__builtin_expect(zrc < 0, 0)) return -EFAULT;
                }
                return file_tmpfs_write_user(f, a1, len);
            }
            if (file_is_ext4_fast(f)) return file_ext4_write_user(f, a1, len);
        } else if (f->type == FILE_TYPE_PIPE) {
            return pipe_write_fast(p, f, a1, len);
        }
        return FAST_SYSCALL_FALLBACK;
    }
    case SYS_readv:
    case SYS_writev:
    case SYS_preadv:
    case SYS_pwritev:
        return fast_sys_iov(p, nr, a0, a1, a2, a3);
    case SYS_pread64:
    case SYS_pwrite64: {
        file_t *f = fd_get(p->fdt, (int)a0);
        bool is_rd = (nr == SYS_pread64);
        if (!f || (is_rd ? !file_can_read_mode(f) : !file_can_write_mode(f))) return -EBADF;
        if (f->type != FILE_TYPE_VNODE || !f->vn || S_ISFIFO(f->vn->mode) || S_ISDIR(f->vn->mode)) {
            return FAST_SYSCALL_FALLBACK;
        }
        size_t len = (size_t)a2;
        off_t off = (off_t)a3;
        if (off < 0 || (ssize_t)len < 0) return -EINVAL;
        if (len == 0) return 0;
        if (a1 == 0 || a1 >= USER_VA_MAX) return -EFAULT;
        if (file_is_tmpfs_fast(f)) {
            if (is_rd) return tmpfs_read_user(f->vn, a1, len, off);
            return tmpfs_write_user(f->vn, a1, len, off);
        }
        if (file_is_ext4_fast(f)) {
            if (is_rd) return ext4_read_user(f->vn, a1, len, off);
            return ext4_write_user(f->vn, a1, len, off);
        }
        return FAST_SYSCALL_FALLBACK;
    }
    case SYS_lseek: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f) return -EBADF;
        if (f->type != FILE_TYPE_VNODE || !f->vn || S_ISFIFO(f->vn->mode)) return -ESPIPE;
        off_t off = (off_t)a1;
        int whence = (int)a2;
        off_t npos;
        if (whence == SEEK_SET) npos = off;
        else if (whence == SEEK_CUR) npos = f->offset + off;
        else if (whence == SEEK_END) {
            if (devfs_loop_index(f->vn) >= 0) return FAST_SYSCALL_FALLBACK;
            npos = f->vn->size + off;
        } else return -EINVAL;
        if (npos < 0) return -EINVAL;
        f->offset = npos;
        return npos;
    }
    case SYS_fstat: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f) return -EBADF;
        if (f->type != FILE_TYPE_VNODE || !f->vn || !f->vn->ops || !f->vn->ops->stat) {
            return FAST_SYSCALL_FALLBACK;
        }
        return fast_sys_fstat_vn(f->vn, a1);
    }
    case SYS_statx: {
        if (a2 & AT_EMPTY_PATH) {
            if (__builtin_expect(a1 < PAGE_SIZE || a1 >= USER_VA_MAX, 0)) return -EFAULT;
            int c0 = arch_uaccess_read_u8((const void *)a1);
            if (__builtin_expect(c0 < 0, 0)) return -EFAULT;
            if (c0 == 0) {
                return fast_sys_statx_empty(p, (int)(int32_t)a0, a4, (uint32_t)a3, (int)a2);
            }
        }
        return fast_sys_statx_path(p, (int)(int32_t)a0, a1, (int)a2, (uint32_t)a3, a4);
    }
    case SYS_fstatat:
        return fast_sys_fstatat_path(p, (int)(int32_t)a0, a1, a2, (int)a3);
    case SYS_openat:
        return fast_sys_openat(p, (int)(int32_t)a0, a1, (uint32_t)a2, (mode_t)a3);
    case SYS_close: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f) return -EBADF;
        if (f->type != FILE_TYPE_VNODE || g_flock_count > 0 || g_inotify_active > 0 ||
            f->pm_qos_dma_zero || f->is_memfd) {
            return FAST_SYSCALL_FALLBACK;
        }
        return fd_close_vnode_fast(p->fdt, (int)a0);
    }
    case SYS_unlinkat:
        return fast_sys_unlinkat(p, (int)(int32_t)a0, a1, (int)a2);
    case SYS_pselect6:
        return fast_sys_pselect6(p, (int)(int32_t)a0, a1, a2, a3, a4, a5);
    default:
        return FAST_SYSCALL_FALLBACK;
    }
}
