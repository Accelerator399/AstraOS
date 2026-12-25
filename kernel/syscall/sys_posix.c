#include "syscall.h"
#include "proc.h"
#include "fs.h"
#include "mm.h"
#include "arch.h"
#include "string.h"
#include "console.h"
#include "errno.h"

/*
 * POSIX Extensions Subsystem for AstraOS:
 *  - POSIX Message Queues (mq_open, mq_unlink, mq_timedsend, mq_timedreceive, mq_notify, mq_getsetattr)
 *  - POSIX Per-Process Timers (timer_create, timer_gettime, timer_getoverrun, timer_settime, timer_delete)
 *  - Inotify File System Monitoring (inotify_init1, inotify_add_watch, inotify_rm_watch)
 *  - VFS Extended Attributes (setxattr/lsetxattr/fsetxattr, getxattr/lgetxattr/fgetxattr,
 *                             listxattr/llistxattr/flistxattr, removexattr/lremovexattr/fremovexattr)
 *  - Process File Descriptors (pidfd_open, pidfd_send_signal, pidfd_getfd)
 *  - Process / Namespace / Time Helpers (kcmp, close_range, sethostname, setdomainname,
 *                                        adjtimex, clock_adjtime, unshare)
 */

#define POLLIN_BIT   0x0001U
#define POLLOUT_BIT  0x0004U
#define POLLERR_BIT  0x0008U
#define POLLHUP_BIT  0x0010U
#define POLLNVAL_BIT 0x0020U

/* Shared UTS & sysctl knobs */
char     g_hostname[65]   = "astra-os";
char     g_domainname[65] = "(none)";

uint32_t g_mq_msg_max            = 10;
uint32_t g_mq_msgsize_max        = 8192;
uint32_t g_mq_queues_max         = 64;
uint32_t g_inotify_max_watches   = 8192;
uint32_t g_inotify_max_instances = 32;
uint32_t g_inotify_max_queued    = 16384;

/* Shared permission helper matching sys_fs.c */
static int posix_check_perm(uid_t obj_uid, gid_t obj_gid, mode_t obj_mode, int want_rwx) {
    if (want_rwx == 0) return 0;
    proc_t *p = proc_current();
    if (!p) return 0;
    if (p->fsuid == 0) {
        if ((want_rwx & 1) && !S_ISDIR(obj_mode) && (obj_mode & 0111) == 0) {
            return -EACCES;
        }
        return 0;
    }
    int perm;
    if (p->fsuid == obj_uid) {
        perm = (int)((obj_mode >> 6) & 7);
    } else {
        bool in_grp = (p->fsgid == obj_gid);
        for (int i = 0; !in_grp && i < p->ngroups; i++) {
            if (p->groups[i] == obj_gid) in_grp = true;
        }
        perm = in_grp ? (int)((obj_mode >> 3) & 7) : (int)(obj_mode & 7);
    }
    return ((perm & want_rwx) == want_rwx) ? 0 : -EACCES;
}

static bool posix_can_signal(proc_t *src, proc_t *dst, int sig) {
    if (!src || !dst) return false;
    if (src->euid == 0) return true;
    if (src->uid == dst->uid || src->uid == dst->suid ||
        src->euid == dst->uid || src->euid == dst->suid) return true;
    if (sig == SIGCONT && src->sid == dst->sid) return true;
    return false;
}

/* ==================== 1. POSIX Message Queues ==================== */

#define MQ_MAX_SLOTS     64
#define MQ_HARD_MAXMSG   256
#define MQ_HARD_MSGSIZE  65536
#define MQ_PRIO_MAX      32768U

#define SIGEV_SIGNAL     0
#define SIGEV_NONE       1
#define SIGEV_THREAD     2
#define SIGEV_THREAD_ID  4

struct linux_mq_attr {
    int64_t mq_flags;
    int64_t mq_maxmsg;
    int64_t mq_msgsize;
    int64_t mq_curmsgs;
    int64_t __reserved[4];
};

struct linux_sigevent {
    uint64_t sigev_value;
    int32_t  sigev_signo;
    int32_t  sigev_notify;
    int32_t  sigev_tid;
    int32_t  _pad[11];
};

typedef struct mq_msg {
    uint32_t       prio;
    size_t         len;
    uint8_t       *data;
    struct mq_msg *next;
} mq_msg_t;

struct kmqueue {
    bool      used;
    bool      unlinked;
    char      name[MAX_NAME + 1];
    mode_t    mode;
    uid_t     uid;
    gid_t     gid;
    int64_t   maxmsg;
    int64_t   msgsize;
    int64_t   curmsgs;
    uint64_t  total_bytes;
    uint32_t  refcount;
    uint32_t  recv_waiters;
    mq_msg_t *head;
    pid_t     notify_pid;
    int       notify_method;
    int       notify_signo;
    uint64_t  notify_sival;
    file_t   *notify_sock_file;
    uint8_t   notify_cookie[32];
};

static struct kmqueue g_mqueues[MQ_MAX_SLOTS];

static void mq_clear_notify(struct kmqueue *mq, bool send_removed) {
    mq->notify_pid = 0;
    if (mq->notify_sock_file) {
        file_t *ns = mq->notify_sock_file;
        uint8_t cookie[32];
        memcpy(cookie, mq->notify_cookie, sizeof(cookie));
        mq->notify_sock_file = NULL;
        if (send_removed && ns->type == FILE_TYPE_SOCKET && ns->sock) {
            cookie[31] = 2; /* NOTIFY_REMOVED */
            ksocket_netlink_inject(ns->sock, cookie, sizeof(cookie));
        }
        file_unref(ns);
    }
}

static void mq_free_slot(struct kmqueue *mq) {
    mq_clear_notify(mq, true);
    mq_msg_t *m = mq->head;
    while (m) {
        mq_msg_t *nx = m->next;
        if (m->data) kfree(m->data);
        kfree(m);
        m = nx;
    }
    memset(mq, 0, sizeof(*mq));
}

void mqueue_close(kmqueue_t *mq) {
    if (!mq || !mq->used) return;
    proc_t *cur = proc_current();
    if (cur && mq->notify_pid == cur->tgid) {
        mq_clear_notify(mq, true);
    }
    if (mq->refcount > 0) mq->refcount--;
    if (mq->refcount == 0 && mq->unlinked) {
        mq_free_slot(mq);
    }
}

ssize_t mqueue_read(file_t *f, void *buf, size_t len) {
    if (!f || !f->mqueue) return -EBADF;
    kmqueue_t *mq = f->mqueue;
    char tmp[128];
    int n = ksnprintf(tmp, sizeof(tmp),
                      "QSIZE:%-10lu NOTIFY:%-5d SIGNO:%-5d NOTIFY_PID:%-6d\n",
                      (unsigned long)mq->total_bytes,
                      mq->notify_pid ? mq->notify_method : 0,
                      mq->notify_pid ? mq->notify_signo : 0,
                      (int)mq->notify_pid);
    if (n < 0) return 0;
    if (f->offset >= n) return 0;
    size_t avail = (size_t)(n - f->offset);
    size_t c = MIN(len, avail);
    memcpy(buf, tmp + f->offset, c);
    f->offset += (off_t)c;
    return (ssize_t)c;
}

uint32_t mqueue_poll_mask(file_t *f) {
    if (!f || !f->mqueue) return POLLNVAL_BIT;
    kmqueue_t *mq = f->mqueue;
    uint32_t m = 0;
    if (mq->curmsgs > 0) m |= POLLIN_BIT;
    if (mq->curmsgs < mq->maxmsg) m |= POLLOUT_BIT;
    return m;
}

void *mqueue_wait_chan(file_t *f) {
    return (f && f->mqueue) ? (void *)f->mqueue : NULL;
}

static int mq_validate_name(const char *name) {
    if (!name || name[0] == '\0' || strcmp(name, "/") == 0) return -EINVAL;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return -EACCES;
    for (size_t i = 0; name[i]; i++) {
        if (name[i] == '/') return -EACCES;
    }
    return 0;
}

static int64_t do_mq_open(vaddr_t uname, uint32_t oflag, mode_t mode, vaddr_t uattr) {
    proc_t *p = proc_current();
    char name[MAX_NAME + 2];
    int rc = copy_str_from_user(name, uname, sizeof(name));
    if (rc < 0) return rc;
    if (rc > MAX_NAME) return -ENAMETOOLONG;
    rc = mq_validate_name(name);
    if (rc < 0) return rc;

    uint32_t acc = oflag & O_ACCMODE;
    if (acc == 3) return -EINVAL;

    kmqueue_t *found = NULL;
    bool created = false;
    uint32_t active_cnt = 0;
    for (int i = 0; i < MQ_MAX_SLOTS; i++) {
        if (g_mqueues[i].used) {
            if (!g_mqueues[i].unlinked) {
                active_cnt++;
                if (strcmp(g_mqueues[i].name, name) == 0) {
                    found = &g_mqueues[i];
                }
            }
        }
    }

    if (found) {
        if ((oflag & O_CREAT) && (oflag & O_EXCL)) return -EEXIST;
        int want = 0;
        if (acc == O_RDONLY || acc == O_RDWR) want |= 4;
        if (acc == O_WRONLY || acc == O_RDWR) want |= 2;
        if (posix_check_perm(found->uid, found->gid, found->mode, want) < 0) return -EACCES;
    } else {
        if (!(oflag & O_CREAT)) return -ENOENT;
        if (active_cnt >= g_mq_queues_max && p->euid != 0) return -ENOSPC;

        int64_t maxmsg  = (int64_t)g_mq_msg_max;
        int64_t msgsize = (int64_t)g_mq_msgsize_max;
        if (uattr) {
            struct linux_mq_attr attr;
            if (copy_from_user(&attr, uattr, sizeof(attr)) < 0) return -EFAULT;
            if (attr.mq_maxmsg <= 0 || attr.mq_msgsize <= 0) return -EINVAL;
            int64_t lim_maxmsg  = (p->euid == 0) ? MQ_HARD_MAXMSG  : (int64_t)g_mq_msg_max;
            int64_t lim_msgsize = (p->euid == 0) ? MQ_HARD_MSGSIZE : (int64_t)g_mq_msgsize_max;
            if (attr.mq_maxmsg > lim_maxmsg || attr.mq_msgsize > lim_msgsize) return -EINVAL;
            maxmsg  = attr.mq_maxmsg;
            msgsize = attr.mq_msgsize;
        }

        for (int i = 0; i < MQ_MAX_SLOTS; i++) {
            if (!g_mqueues[i].used) {
                found = &g_mqueues[i];
                break;
            }
        }
        if (!found) return -ENOSPC;

        memset(found, 0, sizeof(*found));
        found->used    = true;
        strncpy(found->name, name, MAX_NAME);
        found->mode    = S_IFREG | ((mode & ~p->umask) & 0777);
        found->uid     = p->fsuid;
        found->gid     = p->fsgid;
        found->maxmsg  = maxmsg;
        found->msgsize = msgsize;
        created        = true;
    }

    file_t *f = file_alloc();
    if (!f) {
        if (created) mq_free_slot(found);
        return -ENOMEM;
    }
    f->type   = FILE_TYPE_MQUEUE;
    f->flags  = (oflag & (O_ACCMODE | O_NONBLOCK));
    f->mqueue = found;
    ksnprintf(f->path, sizeof(f->path), "/dev/mqueue/%s", found->name);
    found->refcount++;

    int fd = fd_alloc(p->fdt, f, FD_CLOEXEC, 0);
    if (fd < 0) {
        file_unref(f);
        if (created) mq_free_slot(found);
        return fd;
    }
    return fd;
}

static int64_t do_mq_unlink(vaddr_t uname) {
    proc_t *p = proc_current();
    char name[MAX_NAME + 2];
    int rc = copy_str_from_user(name, uname, sizeof(name));
    if (rc < 0) return rc;
    if (rc > MAX_NAME) return -ENAMETOOLONG;
    rc = mq_validate_name(name);
    if (rc < 0) return rc;

    for (int i = 0; i < MQ_MAX_SLOTS; i++) {
        if (g_mqueues[i].used && !g_mqueues[i].unlinked &&
            strcmp(g_mqueues[i].name, name) == 0) {
            if (p->fsuid != 0 && p->fsuid != g_mqueues[i].uid) return -EACCES;
            g_mqueues[i].unlinked = true;
            if (g_mqueues[i].refcount == 0) {
                mq_free_slot(&g_mqueues[i]);
            }
            return 0;
        }
    }
    return -ENOENT;
}

static int mq_parse_abs_timeout(vaddr_t uto, uint64_t *rel_ns_out) {
    if (!uto) {
        *rel_ns_out = 0;
        return 0;
    }
    struct timespec ts;
    if (copy_from_user(&ts, uto, sizeof(ts)) < 0) return -EFAULT;
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL) return -EINVAL;
    uint64_t target = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    uint64_t now    = clock_realtime_ns();
    if (target <= now) return -ETIMEDOUT;
    *rel_ns_out = target - now;
    return 0;
}

static int64_t do_mq_timedsend(int mqdes, vaddr_t umsg, size_t msg_len,
                               uint32_t prio, vaddr_t uto) {
    proc_t *p = proc_current();
    if (prio >= MQ_PRIO_MAX) return -EINVAL;
    file_t *f = fd_get(p->fdt, mqdes);
    if (!f || f->type != FILE_TYPE_MQUEUE || !f->mqueue) return -EBADF;
    uint32_t acc = f->flags & O_ACCMODE;
    if (acc != O_WRONLY && acc != O_RDWR) return -EBADF;

    kmqueue_t *mq = f->mqueue;
    if (msg_len > (size_t)mq->msgsize) return -EMSGSIZE;

    uint8_t *kdata = NULL;
    if (msg_len > 0) {
        kdata = (uint8_t *)kmalloc(msg_len);
        if (!kdata) return -ENOMEM;
        if (copy_from_user(kdata, umsg, msg_len) < 0) {
            kfree(kdata);
            return -EFAULT;
        }
    }

    while (mq->curmsgs >= mq->maxmsg) {
        if (f->flags & O_NONBLOCK) {
            if (kdata) kfree(kdata);
            return -EAGAIN;
        }
        uint64_t rel_ns = 0;
        int trc = mq_parse_abs_timeout(uto, &rel_ns);
        if (trc < 0) {
            if (kdata) kfree(kdata);
            return trc;
        }
        if (proc_has_deliverable_signal(p)) {
            if (kdata) kfree(kdata);
            return -EINTR;
        }
        sched_sleep(mq, rel_ns);
        if (proc_has_deliverable_signal(p)) {
            if (kdata) kfree(kdata);
            return -EINTR;
        }
    }

    mq_msg_t *node = (mq_msg_t *)kzalloc(sizeof(mq_msg_t));
    if (!node) {
        if (kdata) kfree(kdata);
        return -ENOMEM;
    }
    node->prio = prio;
    node->len  = msg_len;
    node->data = kdata;

    bool was_empty = (mq->curmsgs == 0);
    mq_msg_t **pp = &mq->head;
    while (*pp && (*pp)->prio >= prio) {
        pp = &(*pp)->next;
    }
    node->next = *pp;
    *pp = node;
    mq->curmsgs++;
    mq->total_bytes += msg_len;

    if (was_empty && mq->recv_waiters == 0 && mq->notify_pid > 0) {
        pid_t    npid   = mq->notify_pid;
        int      nmeth  = mq->notify_method;
        int      nsig   = mq->notify_signo;
        uint64_t nsival = mq->notify_sival;
        file_t  *nsock  = mq->notify_sock_file;
        uint8_t  cookie[32];
        memcpy(cookie, mq->notify_cookie, sizeof(cookie));
        mq->notify_pid       = 0;
        mq->notify_sock_file = NULL;
        if (nmeth == SIGEV_SIGNAL && nsig >= 1 && nsig <= NSIG) {
            proc_t *t = proc_find(npid);
            if (t && t->state != PROC_UNUSED && t->state != PROC_ZOMBIE) {
                proc_send_signal_val(t, nsig, -3 /* SI_MESGQ */, p->tgid, nsival);
            }
        } else if (nmeth == SIGEV_THREAD && nsock && nsock->type == FILE_TYPE_SOCKET && nsock->sock) {
            cookie[31] = 1; /* NOTIFY_WOKENUP */
            ksocket_netlink_inject(nsock->sock, cookie, sizeof(cookie));
        }
        if (nsock) file_unref(nsock);
    }

    sched_wake(mq);
    return 0;
}

static int64_t do_mq_timedreceive(int mqdes, vaddr_t umsg, size_t msg_len,
                                  vaddr_t uprio, vaddr_t uto) {
    proc_t *p = proc_current();
    file_t *f = fd_get(p->fdt, mqdes);
    if (!f || f->type != FILE_TYPE_MQUEUE || !f->mqueue) return -EBADF;
    uint32_t acc = f->flags & O_ACCMODE;
    if (acc != O_RDONLY && acc != O_RDWR) return -EBADF;

    kmqueue_t *mq = f->mqueue;
    if (msg_len < (size_t)mq->msgsize) return -EMSGSIZE;

    while (mq->curmsgs == 0) {
        if (f->flags & O_NONBLOCK) return -EAGAIN;
        uint64_t rel_ns = 0;
        int trc = mq_parse_abs_timeout(uto, &rel_ns);
        if (trc < 0) return trc;
        if (proc_has_deliverable_signal(p)) return -EINTR;
        mq->recv_waiters++;
        sched_sleep(mq, rel_ns);
        if (mq->recv_waiters > 0) mq->recv_waiters--;
        if (proc_has_deliverable_signal(p)) return -EINTR;
    }

    mq_msg_t *node = mq->head;
    if (!node) return -EAGAIN;

    if (node->len > 0 && copy_to_user(umsg, node->data, node->len) < 0) {
        return -EFAULT;
    }
    if (uprio) {
        uint32_t pr = node->prio;
        if (copy_to_user(uprio, &pr, sizeof(pr)) < 0) {
            return -EFAULT;
        }
    }

    mq->head = node->next;
    mq->curmsgs--;
    if (mq->total_bytes >= node->len) mq->total_bytes -= node->len;
    size_t rlen = node->len;
    if (node->data) kfree(node->data);
    kfree(node);

    sched_wake(mq);
    return (int64_t)rlen;
}

static int64_t do_mq_notify(int mqdes, vaddr_t usevp) {
    proc_t *p = proc_current();
    struct linux_sigevent sev;
    uint8_t cookie[32];
    file_t *sf = NULL;

    if (usevp) {
        if (copy_from_user(&sev, usevp, sizeof(sev)) < 0) return -EFAULT;
        if (sev.sigev_notify != SIGEV_NONE &&
            sev.sigev_notify != SIGEV_SIGNAL &&
            sev.sigev_notify != SIGEV_THREAD) {
            return -EINVAL;
        }
        if (sev.sigev_notify == SIGEV_SIGNAL &&
            (sev.sigev_signo < 0 || sev.sigev_signo > NSIG)) {
            return -EINVAL;
        }
        if (sev.sigev_notify == SIGEV_THREAD) {
            if (copy_from_user(cookie, sev.sigev_value, sizeof(cookie)) < 0) {
                return -EFAULT;
            }
            sf = fd_get(p->fdt, sev.sigev_signo);
            if (!sf || sf->type != FILE_TYPE_SOCKET || !ksocket_is_netlink(sf->sock)) {
                return -EBADF;
            }
        }
    }

    file_t *f = fd_get(p->fdt, mqdes);
    if (!f || f->type != FILE_TYPE_MQUEUE || !f->mqueue) return -EBADF;
    kmqueue_t *mq = f->mqueue;

    if (!usevp) {
        if (mq->notify_pid == p->tgid) {
            mq_clear_notify(mq, true);
        }
        return 0;
    }

    if (mq->notify_pid != 0) return -EBUSY;

    mq->notify_pid    = p->tgid;
    mq->notify_method = sev.sigev_notify;
    mq->notify_signo  = sev.sigev_signo;
    mq->notify_sival  = sev.sigev_value;
    if (sev.sigev_notify == SIGEV_THREAD) {
        file_ref(sf);
        mq->notify_sock_file = sf;
        memcpy(mq->notify_cookie, cookie, sizeof(cookie));
    }
    return 0;
}

static int64_t do_mq_getsetattr(int mqdes, vaddr_t unew, vaddr_t uold) {
    proc_t *p = proc_current();
    file_t *f = fd_get(p->fdt, mqdes);
    if (!f || f->type != FILE_TYPE_MQUEUE || !f->mqueue) return -EBADF;
    kmqueue_t *mq = f->mqueue;

    struct linux_mq_attr newa;
    if (unew) {
        if (copy_from_user(&newa, unew, sizeof(newa)) < 0) return -EFAULT;
        if (newa.mq_flags & ~(int64_t)O_NONBLOCK) return -EINVAL;
    }

    if (uold) {
        struct linux_mq_attr olda;
        memset(&olda, 0, sizeof(olda));
        olda.mq_flags   = (int64_t)(f->flags & O_NONBLOCK);
        olda.mq_maxmsg  = mq->maxmsg;
        olda.mq_msgsize = mq->msgsize;
        olda.mq_curmsgs = mq->curmsgs;
        if (copy_to_user(uold, &olda, sizeof(olda)) < 0) return -EFAULT;
    }

    if (unew) {
        if (newa.mq_flags & O_NONBLOCK) f->flags |= O_NONBLOCK;
        else                            f->flags &= ~(uint32_t)O_NONBLOCK;
    }
    return 0;
}

/* ==================== 2. POSIX Timers ==================== */

#define MAX_POSIX_TIMERS 256
#define TIMER_ABSTIME    1

struct linux_itimerspec {
    struct timespec it_interval;
    struct timespec it_value;
};

typedef struct kposix_timer {
    bool     used;
    pid_t    owner_tgid;
    pid_t    target_tid;
    int      clockid;
    int      sigev_notify;
    int      sigev_signo;
    uint64_t sigev_value;
    uint64_t expire_ns;
    uint64_t interval_ns;
    int32_t  overrun;
} kposix_timer_t;

static kposix_timer_t g_posix_timers[MAX_POSIX_TIMERS];
static uint32_t       g_posix_timers_armed = 0;

static uint64_t posix_timer_clock_now(const kposix_timer_t *t, uint64_t mono_now) {
    if (t->clockid == 0 || t->clockid == 5 || t->clockid == 8 || t->clockid == 11) {
        return clock_realtime_ns();
    }
    return mono_now;
}

static bool posix_timer_clock_supported(int clk) {
    switch (clk) {
    case 0: /* CLOCK_REALTIME */
    case 1: /* CLOCK_MONOTONIC */
    case 2: /* CLOCK_PROCESS_CPUTIME_ID */
    case 3: /* CLOCK_THREAD_CPUTIME_ID */
    case 7: /* CLOCK_BOOTTIME */
    case 8: /* CLOCK_REALTIME_ALARM */
    case 9: /* CLOCK_BOOTTIME_ALARM */
    case 11: /* CLOCK_TAI */
        return true;
    default:
        return false;
    }
}

void posix_timers_cleanup_tgid(pid_t tgid) {
    for (int i = 0; i < MAX_POSIX_TIMERS; i++) {
        if (g_posix_timers[i].used && g_posix_timers[i].owner_tgid == tgid) {
            if (g_posix_timers[i].expire_ns && g_posix_timers_armed > 0) {
                g_posix_timers_armed--;
            }
            memset(&g_posix_timers[i], 0, sizeof(g_posix_timers[i]));
        }
    }
}

void posix_timers_check(uint64_t mono_now_ns) {
    if (g_posix_timers_armed == 0) return;
    for (int i = 0; i < MAX_POSIX_TIMERS; i++) {
        kposix_timer_t *t = &g_posix_timers[i];
        if (!t->used || t->expire_ns == 0) continue;
        proc_t *owner = proc_find(t->owner_tgid);
        if (!owner || owner->state == PROC_UNUSED || owner->state == PROC_ZOMBIE) {
            if (g_posix_timers_armed > 0) g_posix_timers_armed--;
            memset(t, 0, sizeof(*t));
            continue;
        }
        uint64_t now = posix_timer_clock_now(t, mono_now_ns);
        if (now >= t->expire_ns) {
            if (t->interval_ns > 0) {
                uint64_t missed = (now - t->expire_ns) / t->interval_ns;
                uint64_t ov = (uint64_t)t->overrun + missed;
                t->overrun = (ov > 0x7FFFFFFFULL) ? 0x7FFFFFFF : (int32_t)ov;
                t->expire_ns += (missed + 1ULL) * t->interval_ns;
            } else {
                t->expire_ns = 0;
                if (g_posix_timers_armed > 0) g_posix_timers_armed--;
            }
            if (t->sigev_notify == SIGEV_SIGNAL || t->sigev_notify == SIGEV_THREAD_ID) {
                proc_t *dst = (t->sigev_notify == SIGEV_THREAD_ID && t->target_tid)
                            ? proc_find(t->target_tid) : owner;
                if (dst && dst->state != PROC_UNUSED && dst->state != PROC_ZOMBIE &&
                    t->sigev_signo >= 1 && t->sigev_signo <= NSIG) {
                    proc_send_signal_val(dst, t->sigev_signo, -2 /* SI_TIMER */, t->owner_tgid, t->sigev_value);
                }
            }
        }
    }
}

uint64_t posix_timers_next_expire_ns(uint64_t mono_now_ns) {
    if (g_posix_timers_armed == 0) return 0;
    uint64_t earliest = 0;
    for (int i = 0; i < MAX_POSIX_TIMERS; i++) {
        kposix_timer_t *t = &g_posix_timers[i];
        if (!t->used || t->expire_ns == 0) continue;
        uint64_t now = posix_timer_clock_now(t, mono_now_ns);
        uint64_t exp_mono = (t->expire_ns > now) ? (mono_now_ns + (t->expire_ns - now)) : mono_now_ns;
        if (earliest == 0 || exp_mono < earliest) {
            earliest = exp_mono;
        }
    }
    return earliest;
}

static int64_t do_timer_create(int clockid, vaddr_t usevp, vaddr_t utimerid) {
    proc_t *p = proc_current();
    if (clockid == 4 || clockid == 5 || clockid == 6) return -EOPNOTSUPP;
    if (!posix_timer_clock_supported(clockid)) return -EINVAL;

    struct linux_sigevent sev;
    memset(&sev, 0, sizeof(sev));
    sev.sigev_notify = SIGEV_SIGNAL;
    sev.sigev_signo  = SIGALRM;
    if (usevp) {
        if (copy_from_user(&sev, usevp, sizeof(sev)) < 0) return -EFAULT;
        if (sev.sigev_notify != SIGEV_SIGNAL &&
            sev.sigev_notify != SIGEV_NONE &&
            sev.sigev_notify != SIGEV_THREAD_ID) {
            return -EINVAL;
        }
        if (sev.sigev_notify != SIGEV_NONE &&
            (sev.sigev_signo < 1 || sev.sigev_signo > NSIG)) {
            return -EINVAL;
        }
        if (sev.sigev_notify == SIGEV_THREAD_ID) {
            proc_t *tt = proc_find((pid_t)sev.sigev_tid);
            if (!tt || tt->state == PROC_UNUSED || tt->state == PROC_ZOMBIE ||
                tt->tgid != p->tgid) {
                return -EINVAL;
            }
        }
    }

    int slot = -1;
    for (int i = 0; i < MAX_POSIX_TIMERS; i++) {
        if (!g_posix_timers[i].used) { slot = i; break; }
    }
    if (slot < 0) return -EAGAIN;

    int32_t tid_out = (int32_t)slot;
    if (copy_to_user(utimerid, &tid_out, sizeof(tid_out)) < 0) return -EFAULT;

    kposix_timer_t *t = &g_posix_timers[slot];
    memset(t, 0, sizeof(*t));
    t->used         = true;
    t->owner_tgid   = p->tgid;
    t->target_tid   = (sev.sigev_notify == SIGEV_THREAD_ID) ? (pid_t)sev.sigev_tid : 0;
    t->clockid      = clockid;
    t->sigev_notify = sev.sigev_notify;
    t->sigev_signo  = sev.sigev_signo;
    t->sigev_value  = usevp ? sev.sigev_value : (uint64_t)slot;
    return 0;
}

static kposix_timer_t *posix_timer_lookup(int32_t timerid, pid_t tgid) {
    if (timerid < 0 || timerid >= MAX_POSIX_TIMERS) return NULL;
    kposix_timer_t *t = &g_posix_timers[timerid];
    if (!t->used || t->owner_tgid != tgid) return NULL;
    return t;
}

static void posix_timer_fill_spec(const kposix_timer_t *t, struct linux_itimerspec *out) {
    memset(out, 0, sizeof(*out));
    uint64_t now = posix_timer_clock_now(t, arch_time_ns());
    if (t->expire_ns > now) {
        uint64_t rem = t->expire_ns - now;
        out->it_value.tv_sec  = (int64_t)(rem / 1000000000ULL);
        out->it_value.tv_nsec = (int64_t)(rem % 1000000000ULL);
    } else if (t->expire_ns > 0) {
        out->it_value.tv_nsec = 1;
    }
    out->it_interval.tv_sec  = (int64_t)(t->interval_ns / 1000000000ULL);
    out->it_interval.tv_nsec = (int64_t)(t->interval_ns % 1000000000ULL);
}

static int64_t do_timer_settime(int32_t timerid, int flags, vaddr_t unew, vaddr_t uold) {
    proc_t *p = proc_current();
    if (flags & ~TIMER_ABSTIME) return -EINVAL;
    kposix_timer_t *t = posix_timer_lookup(timerid, p->tgid);
    if (!t) return -EINVAL;
    if (!unew) return -EINVAL;

    struct linux_itimerspec nv;
    if (copy_from_user(&nv, unew, sizeof(nv)) < 0) return -EFAULT;
    if (nv.it_value.tv_sec < 0 || nv.it_value.tv_nsec < 0 || nv.it_value.tv_nsec >= 1000000000LL ||
        nv.it_interval.tv_sec < 0 || nv.it_interval.tv_nsec < 0 || nv.it_interval.tv_nsec >= 1000000000LL) {
        return -EINVAL;
    }

    if (uold) {
        struct linux_itimerspec ov;
        posix_timer_fill_spec(t, &ov);
        if (copy_to_user(uold, &ov, sizeof(ov)) < 0) return -EFAULT;
    }

    uint64_t val_ns = (uint64_t)nv.it_value.tv_sec * 1000000000ULL + (uint64_t)nv.it_value.tv_nsec;
    uint64_t int_ns = (uint64_t)nv.it_interval.tv_sec * 1000000000ULL + (uint64_t)nv.it_interval.tv_nsec;

    bool was_armed = (t->expire_ns != 0);
    t->overrun = 0;
    if (val_ns == 0) {
        t->expire_ns   = 0;
        t->interval_ns = 0;
        if (was_armed && g_posix_timers_armed > 0) g_posix_timers_armed--;
    } else {
        uint64_t mono_now = arch_time_ns();
        uint64_t clk_now  = posix_timer_clock_now(t, mono_now);
        t->expire_ns   = (flags & TIMER_ABSTIME) ? val_ns : (clk_now + val_ns);
        t->interval_ns = int_ns;
        if (!was_armed) g_posix_timers_armed++;
        if (t->expire_ns <= clk_now) {
            posix_timers_check(mono_now);
        }
        sched_rearm_now();
    }
    return 0;
}

static int64_t do_timer_gettime(int32_t timerid, vaddr_t ucur) {
    proc_t *p = proc_current();
    kposix_timer_t *t = posix_timer_lookup(timerid, p->tgid);
    if (!t) return -EINVAL;
    struct linux_itimerspec ov;
    posix_timer_fill_spec(t, &ov);
    if (copy_to_user(ucur, &ov, sizeof(ov)) < 0) return -EFAULT;
    return 0;
}

static int64_t do_timer_getoverrun(int32_t timerid) {
    proc_t *p = proc_current();
    kposix_timer_t *t = posix_timer_lookup(timerid, p->tgid);
    if (!t) return -EINVAL;
    return t->overrun;
}

static int64_t do_timer_delete(int32_t timerid) {
    proc_t *p = proc_current();
    kposix_timer_t *t = posix_timer_lookup(timerid, p->tgid);
    if (!t) return -EINVAL;
    if (t->expire_ns && g_posix_timers_armed > 0) g_posix_timers_armed--;
    memset(t, 0, sizeof(*t));
    return 0;
}

/* ==================== 3. Inotify ==================== */

#define IN_ALL_EVENTS   0x00000FFFU
#define IN_ONLYDIR      0x01000000U
#define IN_DONT_FOLLOW  0x02000000U
#define IN_EXCL_UNLINK  0x04000000U
#define IN_MASK_CREATE  0x10000000U
#define IN_MASK_ADD     0x20000000U
#define IN_ONESHOT      0x80000000U

#define INOTIFY_MAX_INST    32
#define INOTIFY_MAX_WATCHES 64

struct linux_inotify_event {
    int32_t  wd;
    uint32_t mask;
    uint32_t cookie;
    uint32_t len;
};

typedef struct inotify_watch {
    bool     used;
    int32_t  wd;
    dev_t    dev;
    ino_t    ino;
    uint32_t mask;
} inotify_watch_t;

typedef struct inotify_ev {
    int32_t            wd;
    uint32_t           mask;
    uint32_t           cookie;
    uint32_t           len; /* 4-byte aligned length including NUL(s) */
    char              *name;
    struct inotify_ev *next;
} inotify_ev_t;

struct kinotify {
    bool            used;
    int32_t         next_wd;
    uint32_t        watch_cnt;
    uint32_t        queued_cnt;
    uint32_t        queued_bytes;
    inotify_watch_t watches[INOTIFY_MAX_WATCHES];
    inotify_ev_t   *head;
    inotify_ev_t   *tail;
};

static struct kinotify g_inotify_inst[INOTIFY_MAX_INST];
uint32_t               g_inotify_active = 0;
static uint32_t        g_inotify_cookie = 1;

uint32_t inotify_next_cookie(void) {
    uint32_t c = g_inotify_cookie++;
    if (c == 0) c = g_inotify_cookie++;
    return c;
}

static void inotify_push_event(kinotify_t *in, int32_t wd, uint32_t mask,
                               uint32_t cookie, const char *name) {
    uint32_t nlen = 0;
    uint32_t alen = 0;
    if (name && name[0]) {
        nlen = (uint32_t)strlen(name);
        if (nlen > MAX_NAME) nlen = MAX_NAME;
        alen = (uint32_t)ALIGN_UP(nlen + 1U, 4U);
    }

    /* Coalesce identical consecutive event at tail (Linux inotify semantics) */
    if (in->tail && in->tail->wd == wd && in->tail->mask == mask &&
        in->tail->cookie == cookie && in->tail->len == alen) {
        if (alen == 0 || (in->tail->name && name && strcmp(in->tail->name, name) == 0)) {
            return;
        }
    }

    if (in->queued_cnt >= g_inotify_max_queued) {
        if (in->tail && (in->tail->mask & IN_Q_OVERFLOW)) return;
        wd = -1;
        mask = IN_Q_OVERFLOW;
        cookie = 0;
        alen = 0;
        name = NULL;
    }

    inotify_ev_t *ev = (inotify_ev_t *)kzalloc(sizeof(inotify_ev_t));
    if (!ev) return;
    ev->wd     = wd;
    ev->mask   = mask;
    ev->cookie = cookie;
    ev->len    = alen;
    if (alen > 0) {
        ev->name = (char *)kzalloc(alen);
        if (!ev->name) { kfree(ev); return; }
        memcpy(ev->name, name, nlen);
    }

    if (in->tail) in->tail->next = ev;
    else          in->head = ev;
    in->tail = ev;
    in->queued_cnt++;
    in->queued_bytes += (uint32_t)sizeof(struct linux_inotify_event) + alen;
    sched_wake(in);
}

#define IN_INTERNAL_UNLINKED 0x00400000U

void inotify_emit(dev_t dev, ino_t ino, uint32_t mask, uint32_t cookie, const char *name) {
    if (g_inotify_active == 0) return;
    bool is_unlinked = (mask & IN_INTERNAL_UNLINKED) != 0;
    mask &= ~IN_INTERNAL_UNLINKED;
    for (int i = 0; i < INOTIFY_MAX_INST; i++) {
        kinotify_t *in = &g_inotify_inst[i];
        if (!in->used || in->watch_cnt == 0) continue;
        for (int j = 0; j < INOTIFY_MAX_WATCHES; j++) {
            inotify_watch_t *w = &in->watches[j];
            if (!w->used || w->dev != dev || (ino != 0 && w->ino != ino)) continue;
            if (is_unlinked && (w->mask & IN_EXCL_UNLINK)) continue;
            uint32_t ev_bits = mask & IN_ALL_EVENTS;
            bool force = (mask & (IN_IGNORED | IN_UNMOUNT)) != 0;
            if (force || (w->mask & ev_bits)) {
                inotify_push_event(in, w->wd, mask, cookie, name);
                if (!force && (w->mask & IN_ONESHOT)) {
                    int32_t old_wd = w->wd;
                    w->used = false;
                    if (in->watch_cnt > 0) in->watch_cnt--;
                    inotify_push_event(in, old_wd, IN_IGNORED, 0, NULL);
                } else if (mask & (IN_DELETE_SELF | IN_UNMOUNT)) {
                    int32_t old_wd = w->wd;
                    w->used = false;
                    if (in->watch_cnt > 0) in->watch_cnt--;
                    inotify_push_event(in, old_wd, IN_IGNORED, 0, NULL);
                }
            }
        }
    }
}

void inotify_emit_path(const char *path, vnode_t *vn, uint32_t mask) {
    if (g_inotify_active == 0 || !vn) return;
    uint32_t full_mask = mask | (S_ISDIR(vn->mode) ? IN_ISDIR : 0);
    if (path && path[0] == '/') {
        const char *slash = strrchr(path, '/');
        if (slash && slash[1] != '\0') {
            char pdir[MAX_PATH];
            size_t dlen = (slash == path) ? 1 : (size_t)(slash - path);
            if (dlen < sizeof(pdir)) {
                memcpy(pdir, path, dlen);
                pdir[dlen] = '\0';
                vnode_t *pvn = NULL;
                if (vfs_lookup_path("/", pdir, true, &pvn, NULL) == 0 && pvn) {
                    bool child_unlinked = (vn->nlink == 0);
                    if (!child_unlinked && pvn->ops && pvn->ops->lookup) {
                        vnode_t *cur_vn = NULL;
                        if (pvn->ops->lookup(pvn, slash + 1, &cur_vn) == 0 && cur_vn) {
                            if (cur_vn->dev != vn->dev || cur_vn->ino != vn->ino) {
                                child_unlinked = true;
                            }
                            vnode_unref(cur_vn);
                        } else {
                            child_unlinked = true;
                        }
                    }
                    uint32_t pmask = full_mask | (child_unlinked ? IN_INTERNAL_UNLINKED : 0);
                    inotify_emit(pvn->dev, pvn->ino, pmask, 0, slash + 1);
                    vnode_unref(pvn);
                }
            }
        }
    }
    inotify_emit(vn->dev, vn->ino, full_mask, 0, NULL);
}

void inotify_close(kinotify_t *in) {
    if (!in || !in->used) return;
    inotify_ev_t *ev = in->head;
    while (ev) {
        inotify_ev_t *nx = ev->next;
        if (ev->name) kfree(ev->name);
        kfree(ev);
        ev = nx;
    }
    memset(in, 0, sizeof(*in));
    if (g_inotify_active > 0) g_inotify_active--;
}

ssize_t inotify_read(file_t *f, void *buf, size_t len) {
    if (!f || !f->inotify) return -EBADF;
    kinotify_t *in = f->inotify;
    proc_t *p = proc_current();

    while (!in->head) {
        if (f->flags & O_NONBLOCK) return -EAGAIN;
        if (p && proc_has_deliverable_signal(p)) return -ERESTARTSYS;
        sched_sleep(in, 0);
        if (p && proc_has_deliverable_signal(p) && !in->head) return -ERESTARTSYS;
    }

    size_t first_sz = sizeof(struct linux_inotify_event) + in->head->len;
    if (len < first_sz) return -EINVAL;

    uint8_t *dst = (uint8_t *)buf;
    size_t pos = 0;
    while (in->head) {
        inotify_ev_t *ev = in->head;
        size_t ev_sz = sizeof(struct linux_inotify_event) + ev->len;
        if (pos + ev_sz > len) break;

        struct linux_inotify_event hdr;
        hdr.wd     = ev->wd;
        hdr.mask   = ev->mask;
        hdr.cookie = ev->cookie;
        hdr.len    = ev->len;
        memcpy(dst + pos, &hdr, sizeof(hdr));
        pos += sizeof(hdr);
        if (ev->len > 0 && ev->name) {
            memcpy(dst + pos, ev->name, ev->len);
            pos += ev->len;
        }

        in->head = ev->next;
        if (!in->head) in->tail = NULL;
        if (in->queued_cnt > 0) in->queued_cnt--;
        if (in->queued_bytes >= ev_sz) in->queued_bytes -= (uint32_t)ev_sz;
        if (ev->name) kfree(ev->name);
        kfree(ev);
    }
    return (ssize_t)pos;
}

uint32_t inotify_poll_mask(file_t *f) {
    if (!f || !f->inotify) return POLLNVAL_BIT;
    return f->inotify->head ? POLLIN_BIT : 0;
}

int32_t inotify_fionread(kinotify_t *in) {
    if (!in || !in->used) return 0;
    return (int32_t)MIN(in->queued_bytes, 0x7FFFFFFFU);
}

size_t inotify_fdinfo(kinotify_t *in, char *buf, size_t cap) {
    if (!in || !in->used || !buf || cap == 0) return 0;
    size_t pos = 0;
    for (int i = 0; i < INOTIFY_MAX_WATCHES && pos + 96 < cap; i++) {
        inotify_watch_t *w = &in->watches[i];
        if (!w->used) continue;
        pos += (size_t)ksnprintf(buf + pos, cap - pos,
            "inotify wd:%x ino:%lx sdev:%x mask:%x ignored_mask:0 fhandle-bytes:0 fhandle-type:0 f_handle:\n",
            (unsigned int)w->wd, (unsigned long)w->ino,
            (unsigned int)w->dev, (unsigned int)w->mask);
    }
    return pos;
}

static int64_t do_inotify_init1(uint32_t flags) {
    proc_t *p = proc_current();
    if (flags & ~(uint32_t)(O_NONBLOCK | O_CLOEXEC)) return -EINVAL;
    if (g_inotify_active >= g_inotify_max_instances) return -EMFILE;

    kinotify_t *in = NULL;
    for (int i = 0; i < INOTIFY_MAX_INST; i++) {
        if (!g_inotify_inst[i].used) { in = &g_inotify_inst[i]; break; }
    }
    if (!in) return -EMFILE;

    memset(in, 0, sizeof(*in));
    in->used    = true;
    in->next_wd = 1;
    g_inotify_active++;
    vfs_fast_dir_invalidate();

    file_t *f = file_alloc();
    if (!f) {
        in->used = false;
        g_inotify_active--;
        return -ENOMEM;
    }
    f->type    = FILE_TYPE_INOTIFY;
    f->flags   = O_RDONLY | (flags & O_NONBLOCK);
    f->inotify = in;
    strcpy(f->path, "anon_inode:inotify");

    int fd = fd_alloc(p->fdt, f, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0, 0);
    if (fd < 0) {
        file_unref(f);
        return fd;
    }
    return fd;
}

static int64_t do_inotify_add_watch(int fd, vaddr_t upath, uint32_t mask) {
    proc_t *p = proc_current();
    file_t *f = fd_get(p->fdt, fd);
    if (!f) return -EBADF;
    if (f->type != FILE_TYPE_INOTIFY || !f->inotify) return -EINVAL;

    if ((mask & IN_ALL_EVENTS) == 0) return -EINVAL;
    if ((mask & IN_MASK_ADD) && (mask & IN_MASK_CREATE)) return -EINVAL;

    char path[MAX_PATH];
    int rc = copy_str_from_user(path, upath, sizeof(path));
    if (rc < 0) return rc;

    bool follow = !(mask & IN_DONT_FOLLOW);
    vnode_t *vn = NULL;
    rc = vfs_lookup_path(p->cwd, path, follow, &vn, NULL);
    if (rc < 0) return rc;
    if (posix_check_perm(vn->uid, vn->gid, vn->mode, 4) < 0) {
        vnode_unref(vn);
        return -EACCES;
    }
    if ((mask & IN_ONLYDIR) && !S_ISDIR(vn->mode)) {
        vnode_unref(vn);
        return -ENOTDIR;
    }

    dev_t dev = vn->dev;
    ino_t ino = vn->ino;
    vnode_unref(vn);

    kinotify_t *in = f->inotify;
    for (int i = 0; i < INOTIFY_MAX_WATCHES; i++) {
        if (in->watches[i].used && in->watches[i].dev == dev && in->watches[i].ino == ino) {
            if (mask & IN_MASK_CREATE) return -EEXIST;
            if (mask & IN_MASK_ADD) in->watches[i].mask |= mask;
            else                    in->watches[i].mask = mask;
            return in->watches[i].wd;
        }
    }

    if (in->watch_cnt >= g_inotify_max_watches) return -ENOSPC;
    int slot = -1;
    for (int i = 0; i < INOTIFY_MAX_WATCHES; i++) {
        if (!in->watches[i].used) { slot = i; break; }
    }
    if (slot < 0) return -ENOSPC;

    in->watches[slot].used = true;
    in->watches[slot].wd   = in->next_wd++;
    in->watches[slot].dev  = dev;
    in->watches[slot].ino  = ino;
    in->watches[slot].mask = mask;
    in->watch_cnt++;
    return in->watches[slot].wd;
}

static int64_t do_inotify_rm_watch(int fd, int32_t wd) {
    proc_t *p = proc_current();
    file_t *f = fd_get(p->fdt, fd);
    if (!f) return -EBADF;
    if (f->type != FILE_TYPE_INOTIFY || !f->inotify) return -EINVAL;

    kinotify_t *in = f->inotify;
    for (int i = 0; i < INOTIFY_MAX_WATCHES; i++) {
        if (in->watches[i].used && in->watches[i].wd == wd) {
            in->watches[i].used = false;
            if (in->watch_cnt > 0) in->watch_cnt--;
            inotify_push_event(in, wd, IN_IGNORED, 0, NULL);
            return 0;
        }
    }
    return -EINVAL;
}

/* ==================== 4. VFS Extended Attributes ==================== */

#define XATTR_MAX_ENTRIES 256
#define XATTR_NAME_MAX    255
#define XATTR_SIZE_MAX    65536U
#define XATTR_CREATE_FL   0x1U
#define XATTR_REPLACE_FL  0x2U

typedef struct kxattr_entry {
    bool     used;
    dev_t    dev;
    ino_t    ino;
    char     name[XATTR_NAME_MAX + 1];
    uint8_t *val;
    size_t   len;
} kxattr_entry_t;

static kxattr_entry_t g_xattrs[XATTR_MAX_ENTRIES];
uint32_t              g_xattr_count = 0;

bool xattr_has_entries(void) {
    return g_xattr_count != 0;
}

void xattr_purge_inode(dev_t dev, ino_t ino) {
    if (__builtin_expect(g_xattr_count == 0, 1)) return;
    for (int i = 0; i < XATTR_MAX_ENTRIES; i++) {
        if (g_xattrs[i].used && g_xattrs[i].dev == dev && g_xattrs[i].ino == ino) {
            if (g_xattrs[i].val) kfree(g_xattrs[i].val);
            memset(&g_xattrs[i], 0, sizeof(g_xattrs[i]));
            if (g_xattr_count > 0) g_xattr_count--;
        }
    }
}

enum xattr_ns {
    XNS_INVALID = 0,
    XNS_USER,
    XNS_TRUSTED,
    XNS_SECURITY,
    XNS_SYSTEM,
};

static enum xattr_ns xattr_classify(const char *name) {
    if (strncmp(name, "user.", 5) == 0 && name[5] != '\0') return XNS_USER;
    if (strncmp(name, "trusted.", 8) == 0 && name[8] != '\0') return XNS_TRUSTED;
    if (strncmp(name, "security.", 9) == 0 && name[9] != '\0') return XNS_SECURITY;
    if (strncmp(name, "system.", 7) == 0 && name[7] != '\0') return XNS_SYSTEM;
    return XNS_INVALID;
}

static int xattr_check_access(vnode_t *vn, enum xattr_ns ns, bool is_write) {
    proc_t *p = proc_current();
    if (ns == XNS_INVALID) return -EOPNOTSUPP;
    if (is_write && vn && (vn->fs_flags & (0x10U | 0x20U))) return -EPERM;
    if (!vn) {
        if (ns == XNS_TRUSTED)  return (p->euid != 0) ? (is_write ? -EPERM : -ENODATA) : (is_write ? -EOPNOTSUPP : -ENODATA);
        if (ns == XNS_SECURITY) return is_write ? ((p->euid != 0) ? -EPERM : -EOPNOTSUPP) : -ENODATA;
        if (ns == XNS_SYSTEM)   return is_write ? ((p->euid != 0) ? -EPERM : -EOPNOTSUPP) : -ENODATA;
        return is_write ? -EPERM : -ENODATA;
    }
    if (ns == XNS_TRUSTED) {
        if (p->euid != 0) return is_write ? -EPERM : -ENODATA;
        return 0;
    }
    if (ns == XNS_SECURITY) {
        if (is_write && p->euid != 0) return -EPERM;
        return 0;
    }
    if (ns == XNS_SYSTEM) {
        if (is_write && p->euid != 0 && p->fsuid != vn->uid) return -EPERM;
        return 0;
    }
    /* XNS_USER: only permitted on regular files and directories */
    if (!S_ISREG(vn->mode) && !S_ISDIR(vn->mode)) {
        return is_write ? -EPERM : -ENODATA;
    }
    if (is_write) {
        if (posix_check_perm(vn->uid, vn->gid, vn->mode, 2) < 0) return -EACCES;
    } else {
        if (posix_check_perm(vn->uid, vn->gid, vn->mode, 4) < 0) return -EACCES;
    }
    return 0;
}

static int xattr_resolve_target(bool is_fd, uint64_t target_arg, bool follow,
                                vnode_t **vn_out, char *path_out) {
    proc_t *p = proc_current();
    if (is_fd) {
        file_t *f = fd_get(p->fdt, (int)(int32_t)target_arg);
        if (!f || (f->flags & O_PATH)) {
            return -EBADF;
        }
        if (f->type != FILE_TYPE_VNODE || !f->vn) {
            *vn_out = NULL;
            return 0;
        }
        vnode_ref(f->vn);
        *vn_out = f->vn;
        if (path_out) strncpy(path_out, f->path, MAX_PATH - 1);
        return 0;
    }
    char path[MAX_PATH];
    int rc = copy_str_from_user(path, target_arg, sizeof(path));
    if (rc < 0) return rc;
    return vfs_lookup_path(p->cwd, path, follow, vn_out, path_out);
}

static int xattr_copy_name(vaddr_t uname, char *out) {
    char tmp[XATTR_NAME_MAX + 2];
    int rc = copy_str_from_user(tmp, uname, sizeof(tmp));
    if (rc == -ENAMETOOLONG) return -ERANGE;
    if (rc < 0) return rc;
    if (rc == 0) return -ERANGE;
    if (rc > XATTR_NAME_MAX) return -ERANGE;
    memcpy(out, tmp, (size_t)rc + 1);
    return 0;
}

static int64_t do_setxattr(bool is_fd, uint64_t target, bool follow,
                           vaddr_t uname, vaddr_t uval, size_t size, uint32_t flags) {
    if (flags & ~(XATTR_CREATE_FL | XATTR_REPLACE_FL)) return -EINVAL;
    if (size > XATTR_SIZE_MAX) return -E2BIG;

    char name[XATTR_NAME_MAX + 1];
    int rc = xattr_copy_name(uname, name);
    if (rc < 0) return rc;

    vnode_t *vn = NULL;
    char resolved[MAX_PATH];
    resolved[0] = '\0';
    rc = xattr_resolve_target(is_fd, target, follow, &vn, resolved);
    if (rc < 0) return rc;
    if (resolved[0] && (vfs_path_mount_flags(resolved) & MS_RDONLY)) {
        if (vn) vnode_unref(vn);
        return -EROFS;
    }

    enum xattr_ns ns = xattr_classify(name);
    rc = xattr_check_access(vn, ns, true);
    if (rc < 0) { if (vn) vnode_unref(vn); return rc; }
    if (!vn) return -EOPNOTSUPP;

    uint8_t *kval = NULL;
    if (size > 0) {
        kval = (uint8_t *)kmalloc(size);
        if (!kval) { vnode_unref(vn); return -ENOMEM; }
        if (copy_from_user(kval, uval, size) < 0) {
            kfree(kval);
            vnode_unref(vn);
            return -EFAULT;
        }
    } else if (uval != 0 && uval >= USER_VA_MAX) {
        vnode_unref(vn);
        return -EFAULT;
    }

    kxattr_entry_t *found = NULL;
    kxattr_entry_t *free_slot = NULL;
    for (int i = 0; i < XATTR_MAX_ENTRIES; i++) {
        if (g_xattrs[i].used) {
            if (g_xattrs[i].dev == vn->dev && g_xattrs[i].ino == vn->ino &&
                strcmp(g_xattrs[i].name, name) == 0) {
                found = &g_xattrs[i];
                break;
            }
        } else if (!free_slot) {
            free_slot = &g_xattrs[i];
        }
    }

    if (found) {
        if (flags & XATTR_CREATE_FL) {
            if (kval) kfree(kval);
            vnode_unref(vn);
            return -EEXIST;
        }
        if (found->val) kfree(found->val);
        found->val = kval;
        found->len = size;
    } else {
        if (flags & XATTR_REPLACE_FL) {
            if (kval) kfree(kval);
            vnode_unref(vn);
            return -ENODATA;
        }
        if (!free_slot) {
            if (kval) kfree(kval);
            vnode_unref(vn);
            return -ENOSPC;
        }
        free_slot->used = true;
        free_slot->dev  = vn->dev;
        free_slot->ino  = vn->ino;
        strcpy(free_slot->name, name);
        free_slot->val  = kval;
        free_slot->len  = size;
        g_xattr_count++;
        vfs_fast_dir_invalidate();
    }

    inotify_emit_path(resolved, vn, IN_ATTRIB);
    vnode_unref(vn);
    return 0;
}

static int64_t do_getxattr(bool is_fd, uint64_t target, bool follow,
                           vaddr_t uname, vaddr_t uval, size_t size) {
    char name[XATTR_NAME_MAX + 1];
    int rc = xattr_copy_name(uname, name);
    if (rc < 0) return rc;

    vnode_t *vn = NULL;
    rc = xattr_resolve_target(is_fd, target, follow, &vn, NULL);
    if (rc < 0) return rc;

    enum xattr_ns ns = xattr_classify(name);
    rc = xattr_check_access(vn, ns, false);
    if (rc < 0) { if (vn) vnode_unref(vn); return rc; }
    if (!vn) return -ENODATA;

    kxattr_entry_t *found = NULL;
    if (g_xattr_count > 0) {
        for (int i = 0; i < XATTR_MAX_ENTRIES; i++) {
            if (g_xattrs[i].used && g_xattrs[i].dev == vn->dev &&
                g_xattrs[i].ino == vn->ino && strcmp(g_xattrs[i].name, name) == 0) {
                found = &g_xattrs[i];
                break;
            }
        }
    }
    vnode_unref(vn);
    if (!found) return -ENODATA;

    if (size == 0) return (int64_t)found->len;
    if (size < found->len) return -ERANGE;
    if (found->len > 0 && copy_to_user(uval, found->val, found->len) < 0) return -EFAULT;
    return (int64_t)found->len;
}

static int64_t do_listxattr(bool is_fd, uint64_t target, bool follow,
                            vaddr_t ulist, size_t size) {
    proc_t *p = proc_current();
    vnode_t *vn = NULL;
    int rc = xattr_resolve_target(is_fd, target, follow, &vn, NULL);
    if (rc < 0) return rc;
    if (!vn) return 0;

    if (g_xattr_count == 0) {
        vnode_unref(vn);
        return 0;
    }
    size_t total = 0;
    for (int i = 0; i < XATTR_MAX_ENTRIES; i++) {
        if (!g_xattrs[i].used || g_xattrs[i].dev != vn->dev || g_xattrs[i].ino != vn->ino) continue;
        if (strncmp(g_xattrs[i].name, "trusted.", 8) == 0 && p->euid != 0) continue;
        total += strlen(g_xattrs[i].name) + 1;
    }

    if (size == 0) {
        vnode_unref(vn);
        return (int64_t)total;
    }
    if (size < total) {
        vnode_unref(vn);
        return -ERANGE;
    }

    size_t pos = 0;
    for (int i = 0; i < XATTR_MAX_ENTRIES; i++) {
        if (!g_xattrs[i].used || g_xattrs[i].dev != vn->dev || g_xattrs[i].ino != vn->ino) continue;
        if (strncmp(g_xattrs[i].name, "trusted.", 8) == 0 && p->euid != 0) continue;
        size_t n = strlen(g_xattrs[i].name) + 1;
        if (copy_to_user(ulist + pos, g_xattrs[i].name, n) < 0) {
            vnode_unref(vn);
            return -EFAULT;
        }
        pos += n;
    }
    vnode_unref(vn);
    return (int64_t)pos;
}

static int64_t do_removexattr(bool is_fd, uint64_t target, bool follow, vaddr_t uname) {
    char name[XATTR_NAME_MAX + 1];
    int rc = xattr_copy_name(uname, name);
    if (rc < 0) return rc;

    vnode_t *vn = NULL;
    char resolved[MAX_PATH];
    resolved[0] = '\0';
    rc = xattr_resolve_target(is_fd, target, follow, &vn, resolved);
    if (rc < 0) return rc;
    if (resolved[0] && (vfs_path_mount_flags(resolved) & MS_RDONLY)) {
        if (vn) vnode_unref(vn);
        return -EROFS;
    }

    enum xattr_ns ns = xattr_classify(name);
    rc = xattr_check_access(vn, ns, true);
    if (rc < 0) { if (vn) vnode_unref(vn); return rc; }
    if (!vn) return -EOPNOTSUPP;

    if (g_xattr_count > 0) {
        for (int i = 0; i < XATTR_MAX_ENTRIES; i++) {
            if (g_xattrs[i].used && g_xattrs[i].dev == vn->dev &&
                g_xattrs[i].ino == vn->ino && strcmp(g_xattrs[i].name, name) == 0) {
                if (g_xattrs[i].val) kfree(g_xattrs[i].val);
                memset(&g_xattrs[i], 0, sizeof(g_xattrs[i]));
                if (g_xattr_count > 0) g_xattr_count--;
                inotify_emit_path(resolved, vn, IN_ATTRIB);
                vnode_unref(vn);
                return 0;
            }
        }
    }
    vnode_unref(vn);
    return -ENODATA;
}

/* ==================== 5. Pidfd ==================== */

static int g_pidfd_wait_chan = 0;

void *pidfd_wait_chan(void) {
    return &g_pidfd_wait_chan;
}

void pidfd_wake_all(void) {
    sched_wake(&g_pidfd_wait_chan);
}

uint32_t pidfd_poll_mask(file_t *f) {
    if (!f || f->type != FILE_TYPE_PIDFD) return POLLNVAL_BIT;
    proc_t *t = proc_find(f->pidfd_pid);
    if (!t || t->state == PROC_UNUSED || t->state == PROC_ZOMBIE ||
        (f->pidfd_gen && t->proc_gen != f->pidfd_gen)) {
        return POLLIN_BIT;
    }
    return 0;
}

static int64_t do_pidfd_open(pid_t pid, uint32_t flags) {
    proc_t *p = proc_current();
    if (flags & ~(uint32_t)O_NONBLOCK) return -EINVAL;
    if (pid <= 0) return -EINVAL;
    proc_t *t = proc_find(pid);
    if (!t || t->state == PROC_UNUSED) return -ESRCH;
    if (t->pid != t->tgid) return -EINVAL;

    file_t *f = file_alloc();
    if (!f) return -ENOMEM;
    f->type      = FILE_TYPE_PIDFD;
    f->flags     = O_RDWR | (flags & O_NONBLOCK);
    f->pidfd_pid = pid;
    f->pidfd_gen = t->proc_gen;
    strcpy(f->path, "anon_inode:[pidfd]");

    int fd = fd_alloc(p->fdt, f, FD_CLOEXEC, 0);
    if (fd < 0) {
        file_unref(f);
        return fd;
    }
    return fd;
}

static int64_t do_pidfd_send_signal(int pidfd, int sig, vaddr_t uinfo, uint32_t flags) {
    proc_t *p = proc_current();
    if (flags != 0) return -EINVAL;
    if (sig < 0 || sig > NSIG) return -EINVAL;
    file_t *f = fd_get(p->fdt, pidfd);
    pid_t target_pid = 0;
    uint64_t target_gen = 0;
    if (f && f->type == FILE_TYPE_PIDFD) {
        target_pid = f->pidfd_pid;
        target_gen = f->pidfd_gen;
    } else if (f && f->type == FILE_TYPE_VNODE && f->vn) {
        target_pid = procfs_vnode_pid(f->vn);
        target_gen = procfs_vnode_pid_gen(f->vn);
    }
    if (target_pid <= 0) return -EBADF;

    linux_siginfo_t si;
    if (uinfo) {
        if (copy_from_user(&si, uinfo, sizeof(si)) < 0) return -EFAULT;
        if (si.si_signo != sig) return -EINVAL;
    }

    proc_t *t = proc_find(target_pid);
    if (!t || t->state == PROC_UNUSED || t->state == PROC_ZOMBIE ||
        (target_gen && t->proc_gen != target_gen)) return -ESRCH;
    if (!posix_can_signal(p, t, sig)) return -EPERM;

    if (uinfo) {
        if ((si.si_code >= 0 || si.si_code == SI_TKILL) && t->tgid != p->tgid) {
            return -EPERM;
        }
    }

    if (sig == 0) return 0;
    proc_send_signal_val(t, sig, uinfo ? si.si_code : SI_USER, p->tgid, uinfo ? si.si_value : 0);
    return 0;
}

static int64_t do_pidfd_getfd(int pidfd, int targetfd, uint32_t flags) {
    proc_t *p = proc_current();
    if (flags != 0) return -EINVAL;
    if (targetfd < 0) return -EBADF;
    file_t *pf = fd_get(p->fdt, pidfd);
    if (!pf || pf->type != FILE_TYPE_PIDFD) return -EBADF;

    proc_t *t = proc_find(pf->pidfd_pid);
    if (!t || t->state == PROC_UNUSED || t->state == PROC_ZOMBIE || !t->fdt ||
        (pf->pidfd_gen && t->proc_gen != pf->pidfd_gen)) return -ESRCH;
    if (p->euid != 0 && p->euid != t->uid) return -EPERM;

    file_t *tf = fd_get(t->fdt, targetfd);
    if (!tf) return -EBADF;

    file_ref(tf);
    int nfd = fd_alloc(p->fdt, tf, FD_CLOEXEC, 0);
    if (nfd < 0) {
        file_unref(tf);
        return nfd;
    }
    return nfd;
}

/* ==================== 6. kcmp, close_range, UTS, adjtimex, unshare ==================== */

#define KCMP_FILE       0
#define KCMP_VM         1
#define KCMP_FILES      2
#define KCMP_FS         3
#define KCMP_SIGHAND    4
#define KCMP_IO         5
#define KCMP_SYSVSEM    6
#define KCMP_EPOLL_TFD  7

static int64_t kcmp_order(uintptr_t a, uintptr_t b) {
    if (a == b) return 0;
    return (a < b) ? 1 : 2;
}

static int64_t do_kcmp(pid_t pid1, pid_t pid2, int type, uint64_t idx1, uint64_t idx2) {
    proc_t *cur = proc_current();
    proc_t *p1 = proc_find(pid1);
    proc_t *p2 = proc_find(pid2);
    if (!p1 || p1->state == PROC_UNUSED || p1->state == PROC_ZOMBIE ||
        !p2 || p2->state == PROC_UNUSED || p2->state == PROC_ZOMBIE) {
        return -ESRCH;
    }
    if (cur->euid != 0 && (cur->euid != p1->uid || cur->euid != p2->uid)) {
        return -EPERM;
    }

    switch (type) {
    case KCMP_FILE: {
        if (!p1->fdt || !p2->fdt) return -EBADF;
        file_t *f1 = fd_get(p1->fdt, (int)(int64_t)idx1);
        file_t *f2 = fd_get(p2->fdt, (int)(int64_t)idx2);
        if (!f1 || !f2) return -EBADF;
        return kcmp_order((uintptr_t)f1, (uintptr_t)f2);
    }
    case KCMP_VM:
        return kcmp_order((uintptr_t)p1->mm, (uintptr_t)p2->mm);
    case KCMP_FILES:
        return kcmp_order((uintptr_t)p1->fdt, (uintptr_t)p2->fdt);
    case KCMP_FS:
        return kcmp_order((uintptr_t)p1->fs_id, (uintptr_t)p2->fs_id);
    case KCMP_SIGHAND:
        return kcmp_order((uintptr_t)p1->sighand_id, (uintptr_t)p2->sighand_id);
    case KCMP_IO:
        return kcmp_order((uintptr_t)p1->io_id, (uintptr_t)p2->io_id);
    case KCMP_SYSVSEM:
        return kcmp_order((uintptr_t)p1->sysvsem_id, (uintptr_t)p2->sysvsem_id);
    default:
        return -EINVAL;
    }
}

#define CLOSE_RANGE_UNSHARE (1U << 1)
#define CLOSE_RANGE_CLOEXEC (1U << 2)

static int64_t do_close_range(uint32_t fd, uint32_t max_fd, uint32_t flags) {
    proc_t *p = proc_current();
    if (flags & ~(CLOSE_RANGE_UNSHARE | CLOSE_RANGE_CLOEXEC)) return -EINVAL;
    if (fd > max_fd) return -EINVAL;
    if (!p->fdt) return 0;

    if ((flags & CLOSE_RANGE_UNSHARE) && p->fdt->refcount > 1) {
        fd_table_t *nfdt = fd_table_clone(p->fdt);
        if (!nfdt) return -ENOMEM;
        fd_table_unref(p->fdt);
        p->fdt = nfdt;
    }

    uint32_t lim = (max_fd >= (uint32_t)MAX_FD) ? (uint32_t)(MAX_FD - 1) : max_fd;
    for (uint32_t i = fd; i <= lim; i++) {
        if (p->fdt->entries[i].file) {
            if (flags & CLOSE_RANGE_CLOEXEC) {
                p->fdt->entries[i].fd_flags |= FD_CLOEXEC;
            } else {
                fd_close(p->fdt, (int)i);
            }
        }
    }
    return 0;
}

static int64_t do_set_uts_name(char dst[65], vaddr_t uname, int64_t len) {
    proc_t *p = proc_current();
    if (p->euid != 0) return -EPERM;
    if (len < 0 || len > 64) return -EINVAL;
    char tmp[65];
    if (len > 0 && copy_from_user(tmp, uname, (size_t)len) < 0) return -EFAULT;
    tmp[len] = '\0';
    memcpy(dst, tmp, (size_t)len + 1);
    return 0;
}

#define ADJ_OFFSET            0x0001U
#define ADJ_FREQUENCY         0x0002U
#define ADJ_MAXERROR          0x0004U
#define ADJ_ESTERROR          0x0008U
#define ADJ_STATUS            0x0010U
#define ADJ_TIMECONST         0x0020U
#define ADJ_TAI               0x0080U
#define ADJ_SETOFFSET         0x0100U
#define ADJ_MICRO             0x1000U
#define ADJ_NANO              0x2000U
#define ADJ_TICK              0x4000U
#define ADJ_OFFSET_SINGLESHOT 0x8001U
#define ADJ_OFFSET_SS_READ    0xA001U

#define STA_PLL               0x0001
#define STA_INS               0x0010
#define STA_DEL               0x0020
#define STA_UNSYNC            0x0040
#define STA_NANO              0x2000

#define TIME_OK               0
#define TIME_INS              1
#define TIME_DEL              2
#define TIME_ERROR            5

struct linux_timex {
    uint32_t modes;
    int32_t  _pad0;
    int64_t  offset;
    int64_t  freq;
    int64_t  maxerror;
    int64_t  esterror;
    int32_t  status;
    int32_t  _pad1;
    int64_t  constant;
    int64_t  precision;
    int64_t  tolerance;
    int64_t  tv_sec;
    int64_t  tv_usec;
    int64_t  tick;
    int64_t  ppsfreq;
    int64_t  jitter;
    int32_t  shift;
    int32_t  _pad2;
    int64_t  stabil;
    int64_t  jitcnt;
    int64_t  calcnt;
    int64_t  errcnt;
    int64_t  stbcnt;
    int32_t  tai;
    int32_t  _pad3[11];
};

static int64_t g_tx_offset   = 0;
static int64_t g_tx_freq     = 0;
static int64_t g_tx_maxerror = 500000;
static int64_t g_tx_esterror = 500000;
static int32_t g_tx_status   = STA_UNSYNC;
static int64_t g_tx_constant = 2;
static int64_t g_tx_tick     = 10000;
static int32_t g_tx_tai      = 0;

static int64_t do_adjtimex_core(vaddr_t utx) {
    proc_t *p = proc_current();
    struct linux_timex tx;
    if (copy_from_user(&tx, utx, sizeof(tx)) < 0) return -EFAULT;

    uint32_t modes = tx.modes;
    bool is_read_only = (modes == 0 || modes == ADJ_OFFSET_SS_READ);
    if (!is_read_only && p->euid != 0) return -EPERM;

    if (!is_read_only) {
        if ((modes & 0x8000U) && modes != ADJ_OFFSET_SINGLESHOT && modes != ADJ_OFFSET_SS_READ) {
            return -EINVAL;
        }
        if ((modes & ADJ_SETOFFSET) && (modes & (ADJ_OFFSET_SINGLESHOT & ~ADJ_OFFSET))) {
            return -EINVAL;
        }
        if (modes == ADJ_OFFSET_SINGLESHOT) {
            /* Legacy adjtime(3): single-shot offset */
            if (tx.offset < -512000 || tx.offset > 512000) return -EINVAL;
        } else {
            if (modes & ADJ_TICK) {
                if (tx.tick < 9000 || tx.tick > 11000) return -EINVAL;
            }
            if (modes & ADJ_SETOFFSET) {
                int64_t limit = (modes & ADJ_NANO) ? 1000000000LL : 1000000LL;
                if (tx.tv_usec < 0 || tx.tv_usec >= limit) return -EINVAL;
            }
            if (modes & ADJ_TAI) {
                if (tx.tai < 0) return -EINVAL;
            }
        }

        /* Apply validated changes */
        if (modes == ADJ_OFFSET_SINGLESHOT) {
            g_tx_offset = tx.offset;
        } else {
            if (modes & ADJ_NANO)  g_tx_status |= STA_NANO;
            if (modes & ADJ_MICRO) g_tx_status &= ~STA_NANO;
            if (modes & ADJ_STATUS) {
                int32_t rw_mask = STA_PLL | STA_INS | STA_DEL | STA_UNSYNC | 0x000E;
                g_tx_status = (g_tx_status & ~rw_mask) | (tx.status & rw_mask);
            }
            if (modes & ADJ_OFFSET) {
                int64_t lim = (g_tx_status & STA_NANO) ? 500000000LL : 512000LL;
                int64_t v = tx.offset;
                if (v > lim) v = lim;
                if (v < -lim) v = -lim;
                g_tx_offset = v;
            }
            if (modes & ADJ_FREQUENCY) {
                int64_t lim = 32768000LL;
                int64_t v = tx.freq;
                if (v > lim) v = lim;
                if (v < -lim) v = -lim;
                g_tx_freq = v;
            }
            if (modes & ADJ_MAXERROR)  g_tx_maxerror = tx.maxerror;
            if (modes & ADJ_ESTERROR)  g_tx_esterror = tx.esterror;
            if (modes & ADJ_TIMECONST) {
                int64_t v = tx.constant;
                if (v < 0) v = 0;
                if (v > 10) v = 10;
                g_tx_constant = v;
            }
            if (modes & ADJ_TICK) g_tx_tick = tx.tick;
            if (modes & ADJ_TAI)  g_tx_tai  = tx.tai;
            if (modes & ADJ_SETOFFSET) {
                int64_t sub_ns = (modes & ADJ_NANO) ? tx.tv_usec : (tx.tv_usec * 1000LL);
                int64_t delta_ns = tx.tv_sec * 1000000000LL + sub_ns;
                clock_realtime_adjust_ns(delta_ns);
            }
        }
    }

    uint64_t rt = clock_realtime_ns();
    tx.offset    = g_tx_offset;
    tx.freq      = g_tx_freq;
    tx.maxerror  = g_tx_maxerror;
    tx.esterror  = g_tx_esterror;
    tx.status    = g_tx_status;
    tx.constant  = g_tx_constant;
    tx.precision = 1;
    tx.tolerance = 32768000;
    tx.tv_sec    = (int64_t)(rt / 1000000000ULL);
    tx.tv_usec   = (g_tx_status & STA_NANO)
                 ? (int64_t)(rt % 1000000000ULL)
                 : (int64_t)((rt % 1000000000ULL) / 1000ULL);
    tx.tick      = g_tx_tick;
    tx.tai       = g_tx_tai;

    if (copy_to_user(utx, &tx, sizeof(tx)) < 0) return -EFAULT;

    if (g_tx_status & STA_UNSYNC) return TIME_ERROR;
    if (g_tx_status & STA_INS)    return TIME_INS;
    if (g_tx_status & STA_DEL)    return TIME_DEL;
    return TIME_OK;
}

static uint32_t g_next_res_id = 100000;

static int64_t do_unshare(uint64_t flags) {
    proc_t *p = proc_current();
    uint64_t supported = CLONE_FS | CLONE_FILES | CLONE_SYSVSEM | CLONE_NEWNS |
                         CLONE_NEWUTS | CLONE_NEWIPC | CLONE_VM | CLONE_SIGHAND | CLONE_THREAD;
    if (flags & ~supported) return -EINVAL;
    if (flags & (CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWIPC)) {
        if (p->euid != 0) return -EPERM;
    }
    if (flags & (CLONE_VM | CLONE_SIGHAND | CLONE_THREAD)) {
        int threads = 0;
        for (int i = 0; i < MAX_PROCS; i++) {
            if (g_procs[i].state != PROC_UNUSED && g_procs[i].state != PROC_ZOMBIE &&
                g_procs[i].tgid == p->tgid) {
                threads++;
            }
        }
        if (threads > 1) return -EINVAL;
    }
    if ((flags & CLONE_FILES) && p->fdt && p->fdt->refcount > 1) {
        fd_table_t *nfdt = fd_table_clone(p->fdt);
        if (!nfdt) return -ENOMEM;
        fd_table_unref(p->fdt);
        p->fdt = nfdt;
    }
    if (flags & CLONE_FS)      p->fs_id      = g_next_res_id++;
    if (flags & CLONE_SYSVSEM) p->sysvsem_id = g_next_res_id++;
    return 0;
}

/* ==================== 7. File Handles (name_to_handle_at / open_by_handle_at) ==================== */

#define MAX_FHANDLES      256
#define FHANDLE_BYTES     16U
#define FHANDLE_TYPE      1
#define FHANDLE_MAX_BYTES 128U

struct linux_file_handle_hdr {
    uint32_t handle_bytes;
    int32_t  handle_type;
};

struct fhandle_payload {
    uint64_t dev;
    uint64_t ino;
};

typedef struct kfhandle_slot {
    bool     used;
    uint64_t dev;
    uint64_t ino;
    int32_t  mount_id;
    char     path[MAX_PATH];
} kfhandle_slot_t;

static kfhandle_slot_t g_fhandles[MAX_FHANDLES];
static uint32_t g_fhandle_rr = 0;

static void fhandle_record(uint64_t dev, uint64_t ino, int32_t mount_id, const char *path) {
    int slot = -1;
    for (int i = 0; i < MAX_FHANDLES; i++) {
        if (g_fhandles[i].used && g_fhandles[i].dev == dev && g_fhandles[i].ino == ino) {
            slot = i;
            break;
        }
        if (!g_fhandles[i].used && slot < 0) slot = i;
    }
    if (slot < 0) {
        slot = (int)(g_fhandle_rr++ % MAX_FHANDLES);
    }
    g_fhandles[slot].used     = true;
    g_fhandles[slot].dev      = dev;
    g_fhandles[slot].ino      = ino;
    g_fhandles[slot].mount_id = mount_id;
    strncpy(g_fhandles[slot].path, path, MAX_PATH - 1);
    g_fhandles[slot].path[MAX_PATH - 1] = '\0';
}

static int64_t do_name_to_handle_at(int dirfd, vaddr_t upath, vaddr_t uhandle,
                                    vaddr_t umount_id, int flags) {
    proc_t *p = proc_current();
    if (!p || !p->fdt) return -EINVAL;
    if (flags & ~(AT_EMPTY_PATH | AT_SYMLINK_FOLLOW)) return -EINVAL;

    char path[MAX_PATH];
    int rc = copy_str_from_user(path, upath, sizeof(path));
    if (rc < 0) return rc;

    struct linux_file_handle_hdr hdr;
    if (copy_from_user(&hdr, uhandle, sizeof(hdr)) < 0) return -EFAULT;
    if (hdr.handle_bytes > FHANDLE_MAX_BYTES) return -EINVAL;
    if (!umount_id || mm_ensure_user_writable(p->mm, umount_id, sizeof(int32_t)) < 0) {
        return -EFAULT;
    }

    vnode_t *vn = NULL;
    char resolved[MAX_PATH];
    resolved[0] = '\0';

    if ((flags & AT_EMPTY_PATH) && path[0] == '\0') {
        if (dirfd == AT_FDCWD) {
            rc = vfs_lookup_path("/", p->cwd, true, &vn, resolved);
            if (rc < 0) return rc;
        } else {
            file_t *f = fd_get(p->fdt, dirfd);
            if (!f) return -EBADF;
            if (f->type != FILE_TYPE_VNODE || !f->vn) return -EOPNOTSUPP;
            vn = f->vn;
            vnode_ref(vn);
            strncpy(resolved, f->path, sizeof(resolved) - 1);
            resolved[sizeof(resolved) - 1] = '\0';
        }
    } else {
        if (path[0] == '\0') return -ENOENT;
        char base[MAX_PATH];
        if (path[0] == '/') {
            strcpy(base, "/");
        } else if (dirfd == AT_FDCWD) {
            strncpy(base, p->cwd, sizeof(base) - 1);
            base[sizeof(base) - 1] = '\0';
        } else {
            file_t *df = fd_get(p->fdt, dirfd);
            if (!df) return -EBADF;
            if (df->type != FILE_TYPE_VNODE || !df->vn || !S_ISDIR(df->vn->mode)) {
                return -ENOTDIR;
            }
            strncpy(base, df->path[0] ? df->path : "/", sizeof(base) - 1);
            base[sizeof(base) - 1] = '\0';
        }
        bool follow = (flags & AT_SYMLINK_FOLLOW) != 0;
        rc = vfs_lookup_path(base, path, follow, &vn, resolved);
        if (rc < 0) return rc;
    }

    const char *ft = vfs_path_fstype(resolved);
    if (ft && strcmp(ft, "proc") == 0) {
        vnode_unref(vn);
        return -EOPNOTSUPP;
    }

    uint32_t orig_bytes = hdr.handle_bytes;
    hdr.handle_bytes = FHANDLE_BYTES;
    if (orig_bytes < FHANDLE_BYTES) {
        vnode_unref(vn);
        if (copy_to_user(uhandle, &hdr.handle_bytes, sizeof(hdr.handle_bytes)) < 0) return -EFAULT;
        return -EOVERFLOW;
    }

    hdr.handle_type = FHANDLE_TYPE;
    struct fhandle_payload pay;
    pay.dev = (uint64_t)vn->dev;
    pay.ino = (uint64_t)vn->ino;
    int32_t mnt_id = vfs_path_mount_id(resolved);
    vnode_unref(vn);

    if (copy_to_user(uhandle, &hdr, sizeof(hdr)) < 0) return -EFAULT;
    if (copy_to_user(uhandle + sizeof(hdr), &pay, sizeof(pay)) < 0) return -EFAULT;
    if (copy_to_user(umount_id, &mnt_id, sizeof(mnt_id)) < 0) return -EFAULT;

    fhandle_record(pay.dev, pay.ino, mnt_id, resolved);
    return 0;
}

static int64_t do_open_by_handle_at(int mount_fd, vaddr_t uhandle, uint32_t flags) {
    proc_t *p = proc_current();
    if (!p || !p->fdt) return -EINVAL;
    if (p->euid != 0 || !(p->cap_effective & (1ULL << 2 /* CAP_DAC_READ_SEARCH */))) {
        return -EPERM;
    }

    int32_t mfd_mnt_id = -1;
    if (mount_fd == AT_FDCWD) {
        mfd_mnt_id = vfs_path_mount_id(p->cwd);
    } else {
        if (mount_fd < 0) return -EBADF;
        file_t *mf = fd_get(p->fdt, mount_fd);
        if (!mf) return -EBADF;
        if (mf->type == FILE_TYPE_VNODE && mf->path[0]) {
            mfd_mnt_id = vfs_path_mount_id(mf->path);
        } else {
            mfd_mnt_id = -2; /* non-filesystem fd (pipe/socket/etc.) */
        }
    }

    struct linux_file_handle_hdr hdr;
    if (copy_from_user(&hdr, uhandle, sizeof(hdr)) < 0) return -EFAULT;
    if (hdr.handle_bytes > FHANDLE_MAX_BYTES) return -EINVAL;
    if (hdr.handle_bytes != FHANDLE_BYTES || hdr.handle_type != FHANDLE_TYPE) return -EINVAL;

    struct fhandle_payload pay;
    if (copy_from_user(&pay, uhandle + sizeof(hdr), sizeof(pay)) < 0) return -EFAULT;

    kfhandle_slot_t *hit = NULL;
    for (int i = 0; i < MAX_FHANDLES; i++) {
        if (g_fhandles[i].used && g_fhandles[i].dev == pay.dev && g_fhandles[i].ino == pay.ino) {
            hit = &g_fhandles[i];
            break;
        }
    }
    if (!hit) return -ESTALE;
    if (mfd_mnt_id != hit->mount_id) return -ESTALE;

    vnode_t *vn = NULL;
    char resolved[MAX_PATH];
    int rc = vfs_lookup_path("/", hit->path, false, &vn, resolved);
    if (rc < 0) return -ESTALE;
    if ((uint64_t)vn->dev != pay.dev || (uint64_t)vn->ino != pay.ino) {
        vnode_unref(vn);
        return -ESTALE;
    }

    if (!(flags & O_PATH) && S_ISLNK(vn->mode)) {
        vnode_unref(vn);
        return -ELOOP;
    }
    if ((flags & O_DIRECTORY) && !S_ISDIR(vn->mode)) {
        vnode_unref(vn);
        return -ENOTDIR;
    }
    uint32_t acc = flags & O_ACCMODE;
    if (!(flags & O_PATH)) {
        if (S_ISDIR(vn->mode) && (acc == O_WRONLY || acc == O_RDWR || (flags & O_TRUNC))) {
            vnode_unref(vn);
            return -EISDIR;
        }
        if ((acc == O_WRONLY || acc == O_RDWR || (flags & O_TRUNC)) &&
            (vfs_path_mount_flags(resolved) & MS_RDONLY)) {
            vnode_unref(vn);
            return -EROFS;
        }
        if ((flags & O_TRUNC) && S_ISREG(vn->mode) && vn->ops && vn->ops->truncate) {
            vn->ops->truncate(vn, 0);
        }
    }

    file_t *f = file_alloc();
    if (!f) { vnode_unref(vn); return -ENOMEM; }
    f->type   = FILE_TYPE_VNODE;
    f->flags  = flags & ~(O_CREAT | O_EXCL | O_NOCTTY | O_TRUNC | O_CLOEXEC);
    f->vn     = vn;
    f->offset = (flags & O_APPEND) ? vn->size : 0;
    strncpy(f->path, resolved, sizeof(f->path) - 1);
    int fd = fd_alloc(p->fdt, f, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0, 0);
    if (fd < 0) { file_unref(f); return fd; }
    return fd;
}

/* ==================== 8. ptrace ==================== */

#define PTRACE_TRACEME        0
#define PTRACE_PEEKTEXT       1
#define PTRACE_PEEKDATA       2
#define PTRACE_PEEKUSER       3
#define PTRACE_POKETEXT       4
#define PTRACE_POKEDATA       5
#define PTRACE_POKEUSER       6
#define PTRACE_CONT           7
#define PTRACE_KILL           8
#define PTRACE_SINGLESTEP     9
#define PTRACE_ATTACH         16
#define PTRACE_DETACH         17
#define PTRACE_SYSCALL        24
#define PTRACE_SETOPTIONS     0x4200
#define PTRACE_GETEVENTMSG    0x4201
#define PTRACE_GETSIGINFO     0x4202
#define PTRACE_SETSIGINFO     0x4203
#define PTRACE_GETREGSET      0x4204
#define PTRACE_SETREGSET      0x4205
#define PTRACE_SEIZE          0x4206
#define PTRACE_INTERRUPT      0x4207
#define PTRACE_LISTEN         0x4208

#define PTRACE_O_MASK         0x003000FFU
#define NT_PRSTATUS           1U

struct ptrace_iov {
    vaddr_t iov_base;
    size_t  iov_len;
};

static int ptrace_read_remote(mm_struct_t *mm, vaddr_t va, void *kdst, size_t len) {
    if (!mm || va < PAGE_SIZE || va >= USER_VA_MAX || va + len > USER_VA_MAX || va + len < va) {
        return -EIO;
    }
    uint8_t *out = (uint8_t *)kdst;
    size_t done = 0;
    while (done < len) {
        vaddr_t cur = va + done;
        vaddr_t pg = PAGE_ALIGN_DOWN(cur);
        size_t off = (size_t)(cur & (PAGE_SIZE - 1));
        size_t ch  = MIN(PAGE_SIZE - off, len - done);
        pte_t *pte = arch_mmu_walk(mm->pgtbl_pa, pg, false);
        if (!pte || !arch_pte_is_valid(*pte)) {
            if (mm_handle_fault(mm, pg, false, false) < 0) return -EIO;
            pte = arch_mmu_walk(mm->pgtbl_pa, pg, false);
            if (!pte || !arch_pte_is_valid(*pte)) return -EIO;
        }
        paddr_t pa = arch_pte_to_pa(*pte);
        memcpy(out + done, (uint8_t *)pa_to_va(pa) + off, ch);
        done += ch;
    }
    return 0;
}

static int ptrace_write_remote(mm_struct_t *mm, vaddr_t va, const void *ksrc, size_t len) {
    if (!mm || va < PAGE_SIZE || va >= USER_VA_MAX || va + len > USER_VA_MAX || va + len < va) {
        return -EIO;
    }
    const uint8_t *in = (const uint8_t *)ksrc;
    size_t done = 0;
    while (done < len) {
        vaddr_t cur = va + done;
        vaddr_t pg = PAGE_ALIGN_DOWN(cur);
        size_t off = (size_t)(cur & (PAGE_SIZE - 1));
        size_t ch  = MIN(PAGE_SIZE - off, len - done);
        pte_t *pte = arch_mmu_walk(mm->pgtbl_pa, pg, false);
        if (!pte || !arch_pte_is_valid(*pte)) {
            if (mm_handle_fault(mm, pg, true, false) < 0) {
                /* Try read fault first for RO text segments */
                if (mm_handle_fault(mm, pg, false, false) < 0) return -EIO;
            }
            pte = arch_mmu_walk(mm->pgtbl_pa, pg, false);
            if (!pte || !arch_pte_is_valid(*pte)) return -EIO;
        }
        paddr_t pa = arch_pte_to_pa(*pte);
        uint32_t fl = arch_pte_to_flags(*pte);
        /* Copy-on-write break if shared physical page */
        if ((fl & PTE_FLAG_COW) || pmm_ref_get(pa) > 1) {
            paddr_t npa = pmm_alloc_page();
            if (!npa) return -ENOMEM;
            memcpy(pa_to_va(npa), pa_to_va(pa), PAGE_SIZE);
            pmm_ref_dec(pa);
            *pte = arch_make_pte(npa, (fl & ~PTE_FLAG_COW));
            arch_tlb_flush_mm_va(mm->pgtbl_pa, pg);
            pa = npa;
        }
        memcpy((uint8_t *)pa_to_va(pa) + off, in + done, ch);
        arch_icache_flush();
        done += ch;
    }
    return 0;
}

static int ptrace_check_perm(proc_t *tracer, proc_t *target) {
    if (!tracer || !target) return -ESRCH;
    if (target->pid == 1 && tracer->euid != 0) return -EPERM;
    if (target->pid == tracer->pid || target->tgid == tracer->tgid) return -EPERM;
    if (tracer->euid == 0) return 0;
    if (tracer->uid != target->uid || tracer->uid != target->euid || tracer->uid != target->suid ||
        tracer->gid != target->gid || tracer->gid != target->egid || tracer->gid != target->sgid) {
        return -EPERM;
    }
    if (!target->dumpable) return -EPERM;
    return 0;
}

static int64_t do_ptrace(int64_t request, pid_t pid, uint64_t addr, uint64_t data) {
    proc_t *cur = proc_current();
    if (!cur) return -ESRCH;

    if (request == PTRACE_TRACEME) {
        if (cur->tracer_pid != 0) return -EPERM;
        cur->tracer_pid = cur->ppid;
        proc_t *par = proc_find(cur->ppid);
        if (par) par->has_tracees = true;
        cur->ptrace_opts = 0;
        cur->ptrace_syscall_stop = false;
        cur->ptrace_in_syscall = false;
        return 0;
    }

    if (pid <= 0) return -ESRCH;
    proc_t *t = proc_find(pid);
    if (!t || t->state == PROC_UNUSED || t->state == PROC_ZOMBIE) return -ESRCH;

    if (request == PTRACE_ATTACH || request == PTRACE_SEIZE) {
        if (request == PTRACE_SEIZE && addr != 0) return -EIO;
        if (request == PTRACE_SEIZE && (data & ~(uint64_t)PTRACE_O_MASK)) return -EIO;
        if (t->tracer_pid != 0) return -EPERM;
        int prc = ptrace_check_perm(cur, t);
        if (prc < 0) return prc;
        t->tracer_pid = cur->pid;
        cur->has_tracees = true;
        t->ptrace_opts = (request == PTRACE_SEIZE) ? (uint32_t)data : 0;
        t->ptrace_syscall_stop = false;
        t->ptrace_in_syscall = false;
        if (request == PTRACE_ATTACH) {
            if (!t->mm) {
                /* Kernel init thread (PID 1) cannot trap to user mode; record virtual stop */
                t->stop_sig = SIGSTOP;
                t->stop_reported = false;
                sched_wake(cur);
            } else {
                proc_send_signal_ex(t, SIGSTOP, 0, cur->pid);
            }
        }
        return 0;
    }

    /* All other requests require cur to be the tracer of t */
    if (t->tracer_pid != cur->pid) return -ESRCH;

    if (request == PTRACE_INTERRUPT) {
        if (t->state != PROC_STOPPED) {
            memset(&t->ptrace_siginfo, 0, sizeof(t->ptrace_siginfo));
            t->ptrace_siginfo.si_signo = SIGTRAP;
            t->ptrace_siginfo.si_code  = SIGTRAP | (128 << 8);
            t->ptrace_siginfo.si_pid   = t->pid;
            t->stop_sig      = SIGTRAP | (128 << 8);
            t->stop_reported = false;
            if (t->mm) {
                t->state = PROC_STOPPED;
                sched_sync_proc(t);
            }
            sched_wake(cur);
        }
        return 0;
    }

    if (request == PTRACE_KILL) {
        t->ptrace_syscall_stop = false;
        t->ptrace_resume_sig = SIGKILL;
        proc_send_signal(t, SIGKILL);
        return 0;
    }

    if (t->state != PROC_STOPPED && !(!t->mm && t->stop_sig != 0)) return -ESRCH;

    switch (request) {
    case PTRACE_PEEKTEXT:
    case PTRACE_PEEKDATA: {
        uint64_t val = 0;
        int rc = ptrace_read_remote(t->mm, (vaddr_t)addr, &val, sizeof(val));
        if (rc < 0) return rc;
        if (copy_to_user(data, &val, sizeof(val)) < 0) return -EFAULT;
        return 0;
    }
    case PTRACE_POKETEXT:
    case PTRACE_POKEDATA: {
        uint64_t val = data;
        return ptrace_write_remote(t->mm, (vaddr_t)addr, &val, sizeof(val));
    }
    case PTRACE_GETEVENTMSG: {
        uint64_t msg = t->ptrace_eventmsg;
        if (copy_to_user(data, &msg, sizeof(msg)) < 0) return -EFAULT;
        return 0;
    }
    case PTRACE_GETSIGINFO: {
        if (copy_to_user(data, &t->ptrace_siginfo, sizeof(t->ptrace_siginfo)) < 0) return -EFAULT;
        return 0;
    }
    case PTRACE_SETSIGINFO: {
        linux_siginfo_t si;
        if (copy_from_user(&si, data, sizeof(si)) < 0) return -EFAULT;
        t->ptrace_siginfo = si;
        return 0;
    }
    case PTRACE_SETOPTIONS: {
        if (data & ~(uint64_t)PTRACE_O_MASK) return -EINVAL;
        t->ptrace_opts = (uint32_t)data;
        return 0;
    }
    case PTRACE_GETREGSET: {
        if (addr != NT_PRSTATUS) return -EINVAL;
        struct ptrace_iov iov;
        if (copy_from_user(&iov, data, sizeof(iov)) < 0) return -EFAULT;
        if (!t->tf) return -EIO;
#if defined(ARCH_RISCV64)
        uint64_t regs[32];
        regs[0] = t->tf->sepc;
        for (int i = 1; i < 32; i++) regs[i] = t->tf->regs[i];
        size_t n = MIN(iov.iov_len, sizeof(regs));
        if (n > 0 && copy_to_user(iov.iov_base, regs, n) < 0) return -EFAULT;
        iov.iov_len = n;
#elif defined(ARCH_LOONGARCH64)
        struct {
            uint64_t regs[32];
            uint64_t orig_a0;
            uint64_t csr_era;
            uint64_t csr_badv;
            uint64_t reserved[10];
        } uregs;
        memset(&uregs, 0, sizeof(uregs));
        for (int i = 0; i < 32; i++) uregs.regs[i] = t->tf->regs[i];
        uregs.orig_a0  = t->syscall_orig_a0;
        uregs.csr_era  = t->tf->era;
        uregs.csr_badv = t->tf->badv;
        size_t n = MIN(iov.iov_len, sizeof(uregs));
        if (n > 0 && copy_to_user(iov.iov_base, &uregs, n) < 0) return -EFAULT;
        iov.iov_len = n;
#endif
        if (copy_to_user(data, &iov, sizeof(iov)) < 0) return -EFAULT;
        return 0;
    }
    case PTRACE_SETREGSET: {
        if (addr != NT_PRSTATUS) return -EINVAL;
        struct ptrace_iov iov;
        if (copy_from_user(&iov, data, sizeof(iov)) < 0) return -EFAULT;
        if (!t->tf) return -EIO;
#if defined(ARCH_RISCV64)
        uint64_t regs[32];
        regs[0] = t->tf->sepc;
        for (int i = 1; i < 32; i++) regs[i] = t->tf->regs[i];
        size_t n = MIN(iov.iov_len, sizeof(regs));
        if (n > 0 && copy_from_user(regs, iov.iov_base, n) < 0) return -EFAULT;
        t->tf->sepc = regs[0];
        for (int i = 1; i < 32; i++) t->tf->regs[i] = regs[i];
        iov.iov_len = n;
#elif defined(ARCH_LOONGARCH64)
        struct {
            uint64_t regs[32];
            uint64_t orig_a0;
            uint64_t csr_era;
            uint64_t csr_badv;
            uint64_t reserved[10];
        } uregs;
        memset(&uregs, 0, sizeof(uregs));
        for (int i = 0; i < 32; i++) uregs.regs[i] = t->tf->regs[i];
        uregs.orig_a0  = t->syscall_orig_a0;
        uregs.csr_era  = t->tf->era;
        uregs.csr_badv = t->tf->badv;
        size_t n = MIN(iov.iov_len, sizeof(uregs));
        if (n > 0 && copy_from_user(&uregs, iov.iov_base, n) < 0) return -EFAULT;
        for (int i = 1; i < 32; i++) t->tf->regs[i] = uregs.regs[i];
        t->syscall_orig_a0 = uregs.orig_a0;
        t->tf->era = uregs.csr_era;
        iov.iov_len = n;
#endif
        if (copy_to_user(data, &iov, sizeof(iov)) < 0) return -EFAULT;
        return 0;
    }
    case PTRACE_CONT:
    case PTRACE_SYSCALL:
    case PTRACE_SINGLESTEP:
    case PTRACE_DETACH: {
        int sig = (int)(int64_t)data;
        if (sig < 0 || sig > NSIG) return -EIO;
        t->ptrace_syscall_stop = (request == PTRACE_SYSCALL);
        t->ptrace_resume_sig   = sig;
        if (request == PTRACE_DETACH) {
            t->tracer_pid = 0;
            t->ptrace_opts = 0;
            t->ptrace_syscall_stop = false;
            t->ptrace_in_syscall = false;
        }
        t->stop_sig      = 0;
        t->stop_reported = false;
        if (t->state == PROC_STOPPED) {
            sched_enqueue(t);
        }
        return 0;
    }
    case PTRACE_LISTEN:
        return 0;
    default:
        return -EIO;
    }
}

/* ==================== Reset Between Suites ==================== */

void posix_cleanup_all(void) {
    for (int i = 0; i < MQ_MAX_SLOTS; i++) {
        if (g_mqueues[i].used) mq_free_slot(&g_mqueues[i]);
    }
    for (int i = 0; i < MAX_POSIX_TIMERS; i++) {
        memset(&g_posix_timers[i], 0, sizeof(g_posix_timers[i]));
    }
    g_posix_timers_armed = 0;
    for (int i = 0; i < INOTIFY_MAX_INST; i++) {
        if (g_inotify_inst[i].used) inotify_close(&g_inotify_inst[i]);
    }
    g_inotify_active = 0;
    for (int i = 0; i < XATTR_MAX_ENTRIES; i++) {
        if (g_xattrs[i].used) {
            if (g_xattrs[i].val) kfree(g_xattrs[i].val);
            memset(&g_xattrs[i], 0, sizeof(g_xattrs[i]));
        }
    }
    g_xattr_count = 0;
    memset(g_fhandles, 0, sizeof(g_fhandles));
    g_fhandle_rr = 0;
    strcpy(g_hostname, "astra-os");
    strcpy(g_domainname, "(none)");
    g_pid_max = 32768;
}

/* ==================== Syscall Dispatcher ==================== */

int64_t sys_posix_dispatch(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                           uint64_t a3, uint64_t a4, uint64_t a5, bool *handled) {
    (void)a5;
    *handled = true;

    switch (nr) {
    /* POSIX Message Queues */
    case SYS_mq_open:
        return do_mq_open(a0, (uint32_t)a1, (mode_t)a2, a3);
    case SYS_mq_unlink:
        return do_mq_unlink(a0);
    case SYS_mq_timedsend:
        return do_mq_timedsend((int)(int32_t)a0, a1, (size_t)a2, (uint32_t)a3, a4);
    case SYS_mq_timedreceive:
        return do_mq_timedreceive((int)(int32_t)a0, a1, (size_t)a2, a3, a4);
    case SYS_mq_notify:
        return do_mq_notify((int)(int32_t)a0, a1);
    case SYS_mq_getsetattr:
        return do_mq_getsetattr((int)(int32_t)a0, a1, a2);

    /* POSIX Timers */
    case SYS_timer_create:
        return do_timer_create((int)(int32_t)a0, a1, a2);
    case SYS_timer_gettime:
        return do_timer_gettime((int32_t)a0, a1);
    case SYS_timer_getoverrun:
        return do_timer_getoverrun((int32_t)a0);
    case SYS_timer_settime:
        return do_timer_settime((int32_t)a0, (int)(int32_t)a1, a2, a3);
    case SYS_timer_delete:
        return do_timer_delete((int32_t)a0);

    /* Inotify */
    case SYS_inotify_init1:
        return do_inotify_init1((uint32_t)a0);
    case SYS_inotify_add_watch:
        return do_inotify_add_watch((int)(int32_t)a0, a1, (uint32_t)a2);
    case SYS_inotify_rm_watch:
        return do_inotify_rm_watch((int)(int32_t)a0, (int32_t)a1);

    /* VFS Xattrs */
    case SYS_setxattr:
        return do_setxattr(false, a0, true, a1, a2, (size_t)a3, (uint32_t)a4);
    case SYS_lsetxattr:
        return do_setxattr(false, a0, false, a1, a2, (size_t)a3, (uint32_t)a4);
    case SYS_fsetxattr:
        return do_setxattr(true, a0, true, a1, a2, (size_t)a3, (uint32_t)a4);
    case SYS_getxattr:
        return do_getxattr(false, a0, true, a1, a2, (size_t)a3);
    case SYS_lgetxattr:
        return do_getxattr(false, a0, false, a1, a2, (size_t)a3);
    case SYS_fgetxattr:
        return do_getxattr(true, a0, true, a1, a2, (size_t)a3);
    case SYS_listxattr:
        return do_listxattr(false, a0, true, a1, (size_t)a2);
    case SYS_llistxattr:
        return do_listxattr(false, a0, false, a1, (size_t)a2);
    case SYS_flistxattr:
        return do_listxattr(true, a0, true, a1, (size_t)a2);
    case SYS_removexattr:
        return do_removexattr(false, a0, true, a1);
    case SYS_lremovexattr:
        return do_removexattr(false, a0, false, a1);
    case SYS_fremovexattr:
        return do_removexattr(true, a0, true, a1);

    /* Pidfd */
    case SYS_pidfd_open:
        return do_pidfd_open((pid_t)(int32_t)a0, (uint32_t)a1);
    case SYS_pidfd_send_signal:
        return do_pidfd_send_signal((int)(int32_t)a0, (int)(int32_t)a1, a2, (uint32_t)a3);
    case SYS_pidfd_getfd:
        return do_pidfd_getfd((int)(int32_t)a0, (int)(int32_t)a1, (uint32_t)a2);

    /* Misc Batch 1 */
    case SYS_kcmp:
        return do_kcmp((pid_t)(int32_t)a0, (pid_t)(int32_t)a1, (int)(int32_t)a2, a3, a4);
    case SYS_close_range:
        return do_close_range((uint32_t)a0, (uint32_t)a1, (uint32_t)a2);
    case SYS_sethostname:
        return do_set_uts_name(g_hostname, a0, (int64_t)a1);
    case SYS_setdomainname:
        return do_set_uts_name(g_domainname, a0, (int64_t)a1);
    case SYS_adjtimex:
        return do_adjtimex_core(a0);
    case SYS_clock_adjtime: {
        int clk = (int)(int32_t)a0;
        if (clk == 0) return do_adjtimex_core(a1);
        if (clk >= 1 && clk <= 11 && clk != 10) return -EOPNOTSUPP;
        return -EINVAL;
    }
    case SYS_unshare:
        return do_unshare(a0);

    /* Batch 2: File Handles & Ptrace */
    case SYS_name_to_handle_at:
        return do_name_to_handle_at((int)(int32_t)a0, a1, a2, a3, (int)(int32_t)a4);
    case SYS_open_by_handle_at:
        return do_open_by_handle_at((int)(int32_t)a0, a1, (uint32_t)a2);
    case SYS_ptrace:
        return do_ptrace((int64_t)a0, (pid_t)(int32_t)a1, a2, a3);

    default:
        *handled = false;
        return -ENOSYS;
    }
}
