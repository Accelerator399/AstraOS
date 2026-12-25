#include "syscall.h"
#include "proc.h"
#include "mm.h"
#include "arch.h"
#include "console.h"
#include "string.h"
#include "errno.h"

/*
 * Process, Thread, Signal, Time, Scheduler, Resource Limit & Info Syscalls
 */

struct linux_sysinfo {
    int64_t  uptime;
    uint64_t loads[3];
    uint64_t totalram;
    uint64_t freeram;
    uint64_t sharedram;
    uint64_t bufferram;
    uint64_t totalswap;
    uint64_t freeswap;
    uint16_t procs;
    uint16_t pad;
    uint32_t pad2;
    uint64_t totalhigh;
    uint64_t freehigh;
    uint32_t mem_unit;
};

static void free_str_array(char **arr) {
    if (!arr) return;
    for (int i = 0; arr[i]; i++) kfree(arr[i]);
    kfree(arr);
}

static int copy_user_str_array(vaddr_t uarr, int max_cnt, char ***out) {
    *out = NULL;
    if (!uarr) {
        char **res = (char **)kzalloc(sizeof(char *));
        if (!res) return -ENOMEM;
        *out = res;
        return 0;
    }
    char **res = (char **)kzalloc((size_t)(max_cnt + 1) * sizeof(char *));
    if (!res) return -ENOMEM;
    const size_t tmp_cap = 8192;
    const size_t total_cap = 96 * 1024;
    char *tmp = (char *)kmalloc(tmp_cap);
    if (!tmp) {
        kfree(res);
        return -ENOMEM;
    }
    size_t total_bytes = 0;
    for (int i = 0; i <= max_cnt; i++) {
        vaddr_t sp = 0;
        if (copy_from_user(&sp, uarr + (vaddr_t)i * sizeof(vaddr_t), sizeof(sp)) < 0) {
            kfree(tmp);
            free_str_array(res);
            return -EFAULT;
        }
        if (!sp) break;
        if (i == max_cnt) {
            kfree(tmp);
            free_str_array(res);
            return -E2BIG;
        }
        int rc = copy_str_from_user(tmp, sp, tmp_cap);
        if (rc < 0) {
            kfree(tmp);
            free_str_array(res);
            return (rc == -ENAMETOOLONG) ? -E2BIG : rc;
        }
        size_t slen = strlen(tmp) + 1;
        if (total_bytes + slen > total_cap) {
            kfree(tmp);
            free_str_array(res);
            return -E2BIG;
        }
        total_bytes += slen;
        res[i] = kstrdup(tmp);
        if (!res[i]) {
            kfree(tmp);
            free_str_array(res);
            return -ENOMEM;
        }
    }
    kfree(tmp);
    *out = res;
    return 0;
}

static bool can_signal_proc(proc_t *src, proc_t *dst, int sig) {
    if (src->euid == 0) return true;
    if (src->uid == dst->uid || src->uid == dst->suid ||
        src->euid == dst->uid || src->euid == dst->suid) return true;
    if (sig == SIGCONT && src->sid == dst->sid) return true;
    return false;
}

static bool     g_rt_inited         = false;
static int64_t  g_rt_offset_ns      = 0;
bool            g_rt_sec_valid      = false;
int64_t         g_rt_sec_cached     = 0;
uint64_t        g_rt_next_sec_ticks = 0;

uint64_t clock_realtime_ns(void) {
    uint64_t mono = arch_time_ns();
    if (!g_rt_inited) {
        uint64_t sec = arch_rtc_epoch_sec();
        if (sec < 1000000000ULL) sec = 1765900000ULL;
        g_rt_offset_ns = (int64_t)(sec * 1000000000ULL) - (int64_t)mono;
        g_rt_inited = true;
    }
    int64_t rt = (int64_t)mono + g_rt_offset_ns;
    return (rt > 0) ? (uint64_t)rt : 0;
}

int64_t clock_realtime_sec(void) {
    uint64_t t = arch_time_ticks();
    if (__builtin_expect(g_rt_sec_valid && (int64_t)(g_rt_next_sec_ticks - t) > 0, 1)) {
        return g_rt_sec_cached;
    }
    uint64_t rt = clock_realtime_ns();
    int64_t sec = (int64_t)(rt / 1000000000ULL);
    uint64_t rem_ns = 1000000000ULL - (rt % 1000000000ULL);
    uint64_t freq = arch_time_freq();
    if (freq > 0) {
        uint64_t delta_ticks = (freq <= 10000000000ULL)
                               ? ((rem_ns * freq) / 1000000000ULL)
                               : ((rem_ns / 1000ULL) * (freq / 1000000ULL));
        if (delta_ticks > 1) {
            g_rt_sec_cached     = sec;
            g_rt_next_sec_ticks = t + delta_ticks - 1;
            g_rt_sec_valid      = true;
            return sec;
        }
    }
    g_rt_sec_valid = false;
    return sec;
}

void clock_realtime_adjust_ns(int64_t delta_ns) {
    (void)clock_realtime_ns();
    g_rt_offset_ns += delta_ns;
    g_rt_sec_valid = false;
}

void clock_reset_realtime(void) {
    g_rt_inited = false;
    g_rt_offset_ns = 0;
    g_rt_sec_valid = false;
}

static bool clock_id_valid(int clk) {
    return clk >= 0 && clk <= 11 && clk != 10;
}

struct linux_sched_attr {
    uint32_t size;
    uint32_t sched_policy;
    uint64_t sched_flags;
    int32_t  sched_nice;
    uint32_t sched_priority;
    uint64_t sched_runtime;
    uint64_t sched_deadline;
    uint64_t sched_period;
    uint32_t sched_util_min;
    uint32_t sched_util_max;
};
#define SCHED_ATTR_SIZE_VER0 48U
#define SCHED_ATTR_SIZE_VER1 56U

int64_t sys_proc_dispatch(trapframe_t *tf, uint64_t nr, uint64_t a0, uint64_t a1,
                          uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, bool *handled) {
    proc_t *p = proc_current();
    *handled = true;

    switch (nr) {
    case SYS_exit:
        proc_exit(((int)a0 & 0xFF) << 8, false);
        return 0;

    case SYS_exit_group:
        proc_exit(((int)a0 & 0xFF) << 8, true);
        return 0;

    case SYS_clone:
        return proc_clone(a0, a1, a2, a3, a4);

    case SYS_execve: {
        char path[MAX_PATH];
        int prc = copy_str_from_user(path, a0, sizeof(path));
        if (prc < 0) return prc;
        char **argv = NULL, **envp = NULL;
        int arc = copy_user_str_array(a1, 127, &argv);
        if (arc < 0) return arc;
        int erc = copy_user_str_array(a2, 63, &envp);
        if (erc < 0) { free_str_array(argv); return erc; }
        int64_t rc = proc_execve(path, argv, envp);
        free_str_array(argv);
        free_str_array(envp);
        return rc;
    }

    case SYS_execveat: {
        int dirfd = (int)(int32_t)a0;
        int flags = (int)(int32_t)a4;
        if (flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) return -EINVAL;

        char path[MAX_PATH];
        int prc = copy_str_from_user(path, a1, sizeof(path));
        if (prc < 0) return prc;

        char full_path[MAX_PATH];
        if (path[0] == '\0') {
            if (!(flags & AT_EMPTY_PATH)) return -ENOENT;
            file_t *f = fd_get(p->fdt, dirfd);
            if (!f) return -EBADF;
            if (f->type != FILE_TYPE_VNODE || !f->vn) return -EACCES;
            if (S_ISLNK(f->vn->mode)) return -ELOOP;
            if (!S_ISREG(f->vn->mode)) return -EACCES;
            if (!f->path[0]) return -ENOENT;
            strncpy(full_path, f->path, sizeof(full_path) - 1);
            full_path[sizeof(full_path) - 1] = '\0';
        } else {
            char base[MAX_PATH];
            if (path[0] == '/') {
                strcpy(base, "/");
            } else if (dirfd == AT_FDCWD) {
                strncpy(base, p->cwd, sizeof(base) - 1);
                base[sizeof(base) - 1] = '\0';
            } else {
                file_t *f = fd_get(p->fdt, dirfd);
                if (!f) return -EBADF;
                if (f->type != FILE_TYPE_VNODE || !f->vn || !S_ISDIR(f->vn->mode)) return -ENOTDIR;
                strncpy(base, f->path, sizeof(base) - 1);
                base[sizeof(base) - 1] = '\0';
            }
            if (vfs_normalize_path(base, path, full_path, sizeof(full_path)) < 0) {
                return -ENAMETOOLONG;
            }
            if (flags & AT_SYMLINK_NOFOLLOW) {
                vnode_t *vn = NULL;
                int lrc = vfs_lookup_path("/", full_path, false, &vn, NULL);
                if (lrc < 0) return lrc;
                bool is_lnk = S_ISLNK(vn->mode);
                vnode_unref(vn);
                if (is_lnk) return -ELOOP;
            }
        }

        char **argv = NULL, **envp = NULL;
        int arc = copy_user_str_array(a2, 127, &argv);
        if (arc < 0) return arc;
        int erc = copy_user_str_array(a3, 63, &envp);
        if (erc < 0) { free_str_array(argv); return erc; }
        int64_t rc = proc_execve(full_path, argv, envp);
        free_str_array(argv);
        free_str_array(envp);
        return rc;
    }

    case SYS_wait4:
        return proc_wait4((pid_t)(int32_t)a0, a1, (int)a2, a3);

    case SYS_waitid:
        return proc_waitid((int)(int32_t)a0, (pid_t)(int32_t)a1, a2, (int)(int32_t)a3, a4);

    case SYS_getpid:  return p->tgid;
    case SYS_getppid: return p->ppid;
    case SYS_gettid:  return p->pid;
    case SYS_getuid:  return p->uid;
    case SYS_geteuid: return p->euid;
    case SYS_getgid:  return p->gid;
    case SYS_getegid: return p->egid;

    case SYS_setuid: {
        uid_t u = (uid_t)a0;
        if (u == (uid_t)-1) return -EINVAL;
        uid_t old_euid = p->euid;
        if (p->euid == 0) {
            p->uid = p->euid = p->suid = p->fsuid = u;
        } else if (u == p->uid || u == p->suid) {
            p->euid = p->fsuid = u;
        } else {
            return -EPERM;
        }
        if (p->uid != 0 && p->euid != 0 && p->suid != 0) {
            p->cap_effective = p->cap_permitted = 0;
        } else if (old_euid == 0 && p->euid != 0) {
            p->cap_effective = 0;
        } else if (old_euid != 0 && p->euid == 0) {
            p->cap_effective = p->cap_permitted;
        }
        return 0;
    }

    case SYS_setgid: {
        gid_t g = (gid_t)a0;
        if (g == (gid_t)-1) return -EINVAL;
        if (p->euid == 0) {
            p->gid = p->egid = p->sgid = p->fsgid = g;
        } else if (g == p->gid || g == p->sgid) {
            p->egid = p->fsgid = g;
        } else {
            return -EPERM;
        }
        return 0;
    }

    case SYS_setreuid: {
        uid_t ruid = (uid_t)a0, euid = (uid_t)a1;
        uid_t old_ruid = p->uid, old_euid = p->euid, old_suid = p->suid;
        if (ruid != (uid_t)-1 && old_euid != 0 && ruid != old_ruid && ruid != old_euid) return -EPERM;
        if (euid != (uid_t)-1 && old_euid != 0 && euid != old_ruid && euid != old_euid && euid != old_suid) return -EPERM;
        if (ruid != (uid_t)-1) p->uid = ruid;
        if (euid != (uid_t)-1) p->euid = euid;
        if (ruid != (uid_t)-1 || (euid != (uid_t)-1 && euid != old_ruid)) {
            p->suid = p->euid;
        }
        p->fsuid = p->euid;
        if (p->uid != 0 && p->euid != 0 && p->suid != 0) {
            p->cap_effective = p->cap_permitted = 0;
        } else if (old_euid == 0 && p->euid != 0) {
            p->cap_effective = 0;
        } else if (old_euid != 0 && p->euid == 0) {
            p->cap_effective = p->cap_permitted;
        }
        return 0;
    }

    case SYS_setregid: {
        gid_t rgid = (gid_t)a0, egid = (gid_t)a1;
        gid_t old_rgid = p->gid, old_egid = p->egid, old_sgid = p->sgid;
        if (rgid != (gid_t)-1 && p->euid != 0 && rgid != old_rgid && rgid != old_egid) return -EPERM;
        if (egid != (gid_t)-1 && p->euid != 0 && egid != old_rgid && egid != old_egid && egid != old_sgid) return -EPERM;
        if (rgid != (gid_t)-1) p->gid = rgid;
        if (egid != (gid_t)-1) p->egid = egid;
        if (rgid != (gid_t)-1 || (egid != (gid_t)-1 && egid != old_rgid)) {
            p->sgid = p->egid;
        }
        p->fsgid = p->egid;
        return 0;
    }

    case SYS_setresuid: {
        uid_t r = (uid_t)a0, e = (uid_t)a1, s = (uid_t)a2;
        uid_t old_euid = p->euid;
        if (p->euid != 0) {
            if (r != (uid_t)-1 && r != p->uid && r != p->euid && r != p->suid) return -EPERM;
            if (e != (uid_t)-1 && e != p->uid && e != p->euid && e != p->suid) return -EPERM;
            if (s != (uid_t)-1 && s != p->uid && s != p->euid && s != p->suid) return -EPERM;
        }
        if (r != (uid_t)-1) p->uid = r;
        if (e != (uid_t)-1) p->euid = e;
        if (s != (uid_t)-1) p->suid = s;
        p->fsuid = p->euid;
        if (p->uid != 0 && p->euid != 0 && p->suid != 0) {
            p->cap_effective = p->cap_permitted = 0;
        } else if (old_euid == 0 && p->euid != 0) {
            p->cap_effective = 0;
        } else if (old_euid != 0 && p->euid == 0) {
            p->cap_effective = p->cap_permitted;
        }
        return 0;
    }

    case SYS_getresuid: {
        if (copy_to_user(a0, &p->uid, sizeof(uid_t)) < 0 ||
            copy_to_user(a1, &p->euid, sizeof(uid_t)) < 0 ||
            copy_to_user(a2, &p->suid, sizeof(uid_t)) < 0) return -EFAULT;
        return 0;
    }

    case SYS_setresgid: {
        gid_t r = (gid_t)a0, e = (gid_t)a1, s = (gid_t)a2;
        if (p->euid != 0) {
            if (r != (gid_t)-1 && r != p->gid && r != p->egid && r != p->sgid) return -EPERM;
            if (e != (gid_t)-1 && e != p->gid && e != p->egid && e != p->sgid) return -EPERM;
            if (s != (gid_t)-1 && s != p->gid && s != p->egid && s != p->sgid) return -EPERM;
        }
        if (r != (gid_t)-1) p->gid = r;
        if (e != (gid_t)-1) p->egid = e;
        if (s != (gid_t)-1) p->sgid = s;
        p->fsgid = p->egid;
        return 0;
    }

    case SYS_getresgid: {
        if (copy_to_user(a0, &p->gid, sizeof(gid_t)) < 0 ||
            copy_to_user(a1, &p->egid, sizeof(gid_t)) < 0 ||
            copy_to_user(a2, &p->sgid, sizeof(gid_t)) < 0) return -EFAULT;
        return 0;
    }

    case SYS_setfsuid: {
        uid_t old = p->fsuid;
        uid_t u = (uid_t)a0;
        if (u != (uid_t)-1) {
            if (p->euid == 0 || u == p->uid || u == p->euid || u == p->suid || u == p->fsuid) {
                p->fsuid = u;
            }
        }
        return (int64_t)old;
    }

    case SYS_setfsgid: {
        gid_t old = p->fsgid;
        gid_t g = (gid_t)a0;
        if (g != (gid_t)-1) {
            if (p->euid == 0 || g == p->gid || g == p->egid || g == p->sgid || g == p->fsgid) {
                p->fsgid = g;
            }
        }
        return (int64_t)old;
    }

    case SYS_getgroups: {
        int sz = (int)(int32_t)a0;
        if (sz < 0) return -EINVAL;
        if (sz == 0) return p->ngroups;
        if (sz < p->ngroups) return -EINVAL;
        if (p->ngroups > 0 && copy_to_user(a1, p->groups, (size_t)p->ngroups * sizeof(gid_t)) < 0) {
            return -EFAULT;
        }
        return p->ngroups;
    }

    case SYS_setgroups: {
        int sz = (int)(int32_t)a0;
        if (sz < 0 || sz > 32) return -EINVAL;
        if (p->euid != 0) return -EPERM;
        if (sz > 0) {
            gid_t tmp[32];
            if (copy_from_user(tmp, a1, (size_t)sz * sizeof(gid_t)) < 0) return -EFAULT;
            memcpy(p->groups, tmp, (size_t)sz * sizeof(gid_t));
        }
        p->ngroups = sz;
        return 0;
    }

    case SYS_personality: {
        uint32_t req = (uint32_t)a0;
        uint32_t old = p->personality;
        if (req != 0xFFFFFFFFU) {
            p->personality = req;
        }
        return (int64_t)old;
    }

    case SYS_setpgid: {
        pid_t target = (pid_t)(int32_t)a0;
        pid_t pgid   = (pid_t)(int32_t)a1;
        if (pgid < 0) return -EINVAL;
        if (target < 0) return -ESRCH;
        proc_t *t = target ? proc_find(target) : p;
        if (!t || t->state == PROC_ZOMBIE) return -ESRCH;
        if (t != p && t->ppid != p->tgid) return -ESRCH;
        if (t != p && t->has_execed) return -EACCES;
        if (t->sid != p->sid || t->pid == t->sid) return -EPERM;
        pid_t np = pgid ? pgid : t->pid;
        if (np != t->pid) {
            bool found_pg = false;
            for (int i = 0; i < MAX_PROCS; i++) {
                proc_t *q = &g_procs[i];
                if (q->state != PROC_UNUSED && q->state != PROC_ZOMBIE &&
                    q->sid == p->sid && q->pgid == np) {
                    found_pg = true;
                    break;
                }
            }
            if (!found_pg) return -EPERM;
        }
        t->pgid = np;
        return 0;
    }
    case SYS_getpgid: {
        pid_t target = (pid_t)(int32_t)a0;
        proc_t *t = target ? proc_find(target) : p;
        return t ? t->pgid : -ESRCH;
    }
    case SYS_getsid: {
        pid_t target = (pid_t)(int32_t)a0;
        proc_t *t = target ? proc_find(target) : p;
        return t ? t->sid : -ESRCH;
    }
    case SYS_setsid:
        p->sid = p->pgid = p->pid;
        p->has_ctty = false;
        return p->sid;

    case SYS_set_tid_address:
        p->clear_child_tid = a0;
        return p->pid;

    case SYS_set_robust_list:
        p->robust_list_head = a0;
        p->robust_list_len  = (size_t)a1;
        return 0;

    case SYS_get_robust_list: {
        pid_t pid = (pid_t)(int32_t)a0;
        if (pid < 0) return -EINVAL;
        proc_t *t = pid ? proc_find(pid) : p;
        if (!t || t->state == PROC_ZOMBIE) return -ESRCH;
        if (t != p && p->euid != 0 && p->euid != t->uid && p->euid != t->euid) return -EPERM;
        if (!a1 || !a2) return -EFAULT;
        if (copy_to_user(a1, &t->robust_list_head, sizeof(vaddr_t)) < 0) return -EFAULT;
        if (copy_to_user(a2, &t->robust_list_len, sizeof(size_t)) < 0) return -EFAULT;
        return 0;
    }

    case SYS_futex:
        return do_futex(a0, (int)a1, (uint32_t)a2, a3, a4, (uint32_t)a5);

    case SYS_sched_yield:
        sched_yield();
        return 0;

    case SYS_sched_getaffinity: {
        pid_t pid = (pid_t)(int32_t)a0;
        size_t cpusetsize = (size_t)a1;
        if (pid < 0) return -ESRCH;
        if (cpusetsize == 0 || (cpusetsize & (sizeof(uint64_t) - 1)) != 0) return -EINVAL;
        proc_t *t = (pid == 0) ? p : proc_find(pid);
        if (!t || t->state == PROC_ZOMBIE) return -ESRCH;
        uint64_t mask = 1ULL;
        if (copy_to_user(a2, &mask, sizeof(mask)) < 0) return -EFAULT;
        return (int64_t)sizeof(mask);
    }
    case SYS_sched_setaffinity: {
        pid_t pid = (pid_t)(int32_t)a0;
        size_t cpusetsize = (size_t)a1;
        if (pid < 0) return -ESRCH;
        if (cpusetsize == 0) return -EINVAL;
        proc_t *t = (pid == 0) ? p : proc_find(pid);
        if (!t || t->state == PROC_ZOMBIE) return -ESRCH;
        if (t != p && p->euid != 0 && p->euid != t->uid && p->euid != t->euid) return -EPERM;
        uint64_t mask = 0;
        size_t copy_sz = MIN(cpusetsize, sizeof(mask));
        if (copy_from_user(&mask, a2, copy_sz) < 0) return -EFAULT;
        if ((mask & 1ULL) == 0) return -EINVAL;
        return 0;
    }

    case SYS_sched_setscheduler: {
        pid_t pid = (pid_t)(int32_t)a0;
        int raw_policy = (int)(int32_t)a1;
        bool reset_on_fork = (raw_policy & 0x40000000) != 0;
        int policy = raw_policy & ~0x40000000; /* strip SCHED_RESET_ON_FORK */
        if (pid < 0 || !a2) return -EINVAL;
        proc_t *t = (pid == 0) ? p : proc_find(pid);
        if (!t) return -ESRCH;
        int32_t prio = 0;
        if (copy_from_user(&prio, a2, sizeof(prio)) < 0) return -EFAULT;
        if (policy == 1 /* SCHED_FIFO */ || policy == 2 /* SCHED_RR */) {
            if (prio < 1 || prio > 99) return -EINVAL;
            if (p->euid != 0) return -EPERM;
        } else if (policy == 0 /* SCHED_OTHER */ || policy == 3 /* SCHED_BATCH */ || policy == 5 /* SCHED_IDLE */) {
            if (prio != 0) return -EINVAL;
        } else {
            return -EINVAL;
        }
        t->sched_policy = policy;
        t->sched_priority = prio;
        if (reset_on_fork) t->sched_flags |= 1ULL;
        else t->sched_flags &= ~1ULL;
        sched_sync_proc(t);
        if (t != p && t->state == PROC_RUNNABLE && t->sched_priority > p->sched_priority) {
            p->need_resched = true;
        }
        return 0;
    }

    case SYS_sched_getscheduler: {
        pid_t pid = (pid_t)(int32_t)a0;
        if (pid < 0) return -EINVAL;
        proc_t *t = (pid == 0) ? p : proc_find(pid);
        if (!t) return -ESRCH;
        return t->sched_policy | ((t->sched_flags & 1ULL) ? 0x40000000 : 0);
    }

    case SYS_sched_setparam: {
        pid_t pid = (pid_t)(int32_t)a0;
        if (pid < 0 || !a1) return -EINVAL;
        proc_t *t = (pid == 0) ? p : proc_find(pid);
        if (!t) return -ESRCH;
        int32_t prio = 0;
        if (copy_from_user(&prio, a1, sizeof(prio)) < 0) return -EFAULT;
        if (t->sched_policy == 1 || t->sched_policy == 2) {
            if (prio < 1 || prio > 99) return -EINVAL;
        } else {
            if (prio != 0) return -EINVAL;
        }
        t->sched_priority = prio;
        sched_sync_proc(t);
        if (t != p && t->state == PROC_RUNNABLE && t->sched_priority > p->sched_priority) {
            p->need_resched = true;
        }
        return 0;
    }

    case SYS_sched_getparam: {
        pid_t pid = (pid_t)(int32_t)a0;
        if (pid < 0 || !a1) return -EINVAL;
        proc_t *t = (pid == 0) ? p : proc_find(pid);
        if (!t) return -ESRCH;
        int32_t param = t->sched_priority;
        if (copy_to_user(a1, &param, sizeof(param)) < 0) return -EFAULT;
        return 0;
    }

    case SYS_sched_get_priority_max: {
        int policy = (int)(int32_t)a0;
        if (policy == 1 || policy == 2) return 99;
        if (policy == 0 || policy == 3 || policy == 5 || policy == 6) return 0;
        return -EINVAL;
    }

    case SYS_sched_get_priority_min: {
        int policy = (int)(int32_t)a0;
        if (policy == 1 || policy == 2) return 1;
        if (policy == 0 || policy == 3 || policy == 5 || policy == 6) return 0;
        return -EINVAL;
    }

    case SYS_sched_rr_get_interval: {
        pid_t pid = (pid_t)(int32_t)a0;
        if (pid < 0) return -EINVAL;
        proc_t *t = (pid == 0) ? p : proc_find(pid);
        if (!t || t->state == PROC_ZOMBIE) return -ESRCH;
        struct timespec ts = { 0, 100000000LL };
        if (copy_to_user(a1, &ts, sizeof(ts)) < 0) return -EFAULT;
        return 0;
    }

    case SYS_sched_setattr: {
        pid_t pid = (pid_t)(int32_t)a0;
        uint32_t flags = (uint32_t)a2;
        if (pid < 0 || flags != 0) return -EINVAL;
        if (!a1) return -EINVAL;
        uint32_t usize = 0;
        if (copy_from_user(&usize, a1, sizeof(usize)) < 0) return -EFAULT;
        if (usize == 0) usize = SCHED_ATTR_SIZE_VER0;
        if (usize < SCHED_ATTR_SIZE_VER0 || usize > PAGE_SIZE) {
            uint32_t ksz = SCHED_ATTR_SIZE_VER1;
            copy_to_user(a1, &ksz, sizeof(ksz));
            return -E2BIG;
        }
        struct linux_sched_attr attr;
        memset(&attr, 0, sizeof(attr));
        size_t copy_len = MIN((size_t)usize, sizeof(attr));
        if (copy_from_user(&attr, a1, copy_len) < 0) return -EFAULT;
        if (usize > sizeof(attr)) {
            uint8_t extra[64];
            size_t off = sizeof(attr);
            while (off < usize) {
                size_t ch = MIN((size_t)usize - off, sizeof(extra));
                if (copy_from_user(extra, a1 + off, ch) < 0) return -EFAULT;
                for (size_t i = 0; i < ch; i++) {
                    if (extra[i] != 0) {
                        uint32_t ksz = SCHED_ATTR_SIZE_VER1;
                        copy_to_user(a1, &ksz, sizeof(ksz));
                        return -E2BIG;
                    }
                }
                off += ch;
            }
        }
        if (attr.sched_flags & ~0x7FULL) return -EINVAL;
        proc_t *t = (pid == 0) ? p : proc_find(pid);
        if (!t || t->state == PROC_ZOMBIE) return -ESRCH;
        uint32_t pol = attr.sched_policy;
        if (pol == 0 || pol == 3 || pol == 5) {
            if (attr.sched_priority != 0) return -EINVAL;
            if (attr.sched_nice < -20 || attr.sched_nice > 19) return -EINVAL;
        } else if (pol == 1 || pol == 2) {
            if (attr.sched_priority < 1 || attr.sched_priority > 99) return -EINVAL;
        } else if (pol == 6 /* SCHED_DEADLINE */) {
            if (attr.sched_priority != 0) return -EINVAL;
            uint64_t period = attr.sched_period ? attr.sched_period : attr.sched_deadline;
            if (attr.sched_runtime == 0 || attr.sched_deadline == 0) return -EINVAL;
            if ((attr.sched_runtime | attr.sched_deadline | period) & (1ULL << 63)) return -EINVAL;
            if (attr.sched_runtime > attr.sched_deadline || attr.sched_deadline > period) return -EINVAL;
            if (attr.sched_runtime < 1024 || attr.sched_deadline < 1024 || period < 1024) return -EINVAL;
        } else {
            return -EINVAL;
        }
        if ((attr.sched_flags & 0x60ULL) && attr.sched_util_min > attr.sched_util_max) return -EINVAL;
        t->sched_policy   = (int)pol;
        t->sched_flags    = attr.sched_flags;
        t->sched_priority = (int)attr.sched_priority;
        if (pol == 0 || pol == 3 || pol == 5) {
            t->nice = attr.sched_nice;
            t->weight = 0;
        }
        t->sched_runtime  = attr.sched_runtime;
        t->sched_deadline = attr.sched_deadline;
        t->sched_period   = attr.sched_period ? attr.sched_period : attr.sched_deadline;
        sched_sync_proc(t);
        if (t != p && t->state == PROC_RUNNABLE && t->sched_priority > p->sched_priority) {
            p->need_resched = true;
        }
        return 0;
    }

    case SYS_sched_getattr: {
        pid_t pid = (pid_t)(int32_t)a0;
        uint32_t usize = (uint32_t)a2;
        uint32_t flags = (uint32_t)a3;
        if (!a1 || pid < 0 || flags != 0 || usize < SCHED_ATTR_SIZE_VER0 || usize > PAGE_SIZE) {
            return -EINVAL;
        }
        proc_t *t = (pid == 0) ? p : proc_find(pid);
        if (!t || t->state == PROC_ZOMBIE) return -ESRCH;
        struct linux_sched_attr attr;
        memset(&attr, 0, sizeof(attr));
        attr.size           = (usize >= SCHED_ATTR_SIZE_VER1) ? SCHED_ATTR_SIZE_VER1 : SCHED_ATTR_SIZE_VER0;
        attr.sched_policy   = (uint32_t)t->sched_policy;
        attr.sched_flags    = t->sched_flags;
        attr.sched_nice     = t->nice;
        attr.sched_priority = (uint32_t)t->sched_priority;
        attr.sched_runtime  = t->sched_runtime;
        attr.sched_deadline = t->sched_deadline;
        attr.sched_period   = t->sched_period;
        attr.sched_util_max = 1024;
        if (copy_to_user(a1, &attr, attr.size) < 0) return -EFAULT;
        if (usize > attr.size) {
            uint8_t zeros[64];
            memset(zeros, 0, sizeof(zeros));
            size_t off = attr.size;
            while (off < usize) {
                size_t ch = MIN((size_t)usize - off, sizeof(zeros));
                if (copy_to_user(a1 + off, zeros, ch) < 0) return -EFAULT;
                off += ch;
            }
        }
        return 0;
    }

    case SYS_setpriority: {
        int which = (int)(int32_t)a0;
        int who   = (int)(int32_t)a1;
        int prio  = (int)(int32_t)a2;
        if (which < 0 || which > 2) return -EINVAL;
        if (who < 0) return -ESRCH;
        if (prio < -20) prio = -20;
        if (prio > 19)  prio = 19;
        int64_t err = -ESRCH;
        for (int i = 0; i < MAX_PROCS; i++) {
            proc_t *t = &g_procs[i];
            if (t->state == PROC_UNUSED || t->state == PROC_ZOMBIE) continue;
            bool match = false;
            if (which == 0 /* PRIO_PROCESS */) {
                pid_t target = (who == 0) ? p->pid : (pid_t)who;
                match = (t->pid == target);
            } else if (which == 1 /* PRIO_PGRP */) {
                pid_t target = (who == 0) ? p->pgid : (pid_t)who;
                match = (t->pgid == target);
            } else { /* PRIO_USER */
                uid_t target = (who == 0) ? p->uid : (uid_t)who;
                match = (t->uid == target);
            }
            if (!match) continue;
            if (p->euid != 0 && p->euid != t->uid && p->euid != t->euid) {
                err = -EPERM;
                continue;
            }
            if (prio < t->nice && p->euid != 0) {
                err = -EACCES;
                continue;
            }
            t->nice = prio;
            t->weight = 0;
            sched_sync_proc(t);
            if (err == -ESRCH) err = 0;
        }
        return err;
    }
    case SYS_getpriority: {
        int which = (int)(int32_t)a0;
        int who   = (int)(int32_t)a1;
        if (which < 0 || which > 2) return -EINVAL;
        if (who < 0) return -ESRCH;
        bool found = false;
        int best_nice = 20;
        for (int i = 0; i < MAX_PROCS; i++) {
            proc_t *t = &g_procs[i];
            if (t->state == PROC_UNUSED || t->state == PROC_ZOMBIE) continue;
            bool match = false;
            if (which == 0 /* PRIO_PROCESS */) {
                pid_t target = (who == 0) ? p->pid : (pid_t)who;
                match = (t->pid == target);
            } else if (which == 1 /* PRIO_PGRP */) {
                pid_t target = (who == 0) ? p->pgid : (pid_t)who;
                match = (t->pgid == target);
            } else { /* PRIO_USER */
                uid_t target = (who == 0) ? p->uid : (uid_t)who;
                match = (t->uid == target);
            }
            if (!match) continue;
            found = true;
            if (t->nice < best_nice) best_nice = t->nice;
        }
        if (!found) return -ESRCH;
        return 20 - best_nice;
    }

    case SYS_nanosleep: {
        struct timespec req;
        if (copy_from_user(&req, a0, sizeof(req)) < 0) return -EFAULT;
        if (req.tv_sec < 0 || req.tv_nsec < 0 || req.tv_nsec >= 1000000000LL) return -EINVAL;
        uint64_t dt = (uint64_t)req.tv_sec * 1000000000ULL + (uint64_t)req.tv_nsec;
        if (dt > 0) {
            uint64_t now = arch_time_ns();
            uint64_t target = now + dt;
            while ((now = arch_time_ns()) < target) {
                if (proc_has_deliverable_signal(p)) {
                    if (a1) {
                        uint64_t rem = target - now;
                        struct timespec rts = { (int64_t)(rem / 1000000000ULL), (int64_t)(rem % 1000000000ULL) };
                        if (copy_to_user(a1, &rts, sizeof(rts)) < 0) return -EFAULT;
                    }
                    return -EINTR;
                }
                if (p->sched_priority > 0 && target - now <= 15000ULL) {
                    while (arch_time_ns() < target) {
                        asm volatile("" ::: "memory");
                    }
                    break;
                }
                sched_sleep_until(NULL, target);
            }
        }
        return 0;
    }

    case SYS_clock_nanosleep: {
        int clk = (int)(int32_t)a0;
        int flags = (int)a1;
        if (!clock_id_valid(clk)) return -EINVAL;
        if (clk == 3 /* CLOCK_THREAD_CPUTIME_ID */) return -EOPNOTSUPP;
        struct timespec req;
        if (copy_from_user(&req, a2, sizeof(req)) < 0) return -EFAULT;
        if (req.tv_sec < 0 || req.tv_nsec < 0 || req.tv_nsec >= 1000000000LL) return -EINVAL;
        uint64_t now = arch_time_ns();
        uint64_t target;
        if (flags & 1 /* TIMER_ABSTIME */) {
            uint64_t abs_ns = (uint64_t)req.tv_sec * 1000000000ULL + (uint64_t)req.tv_nsec;
            if (clk == 0 || clk == 5 || clk == 8 || clk == 11) {
                uint64_t real_now = clock_realtime_ns();
                target = (abs_ns > real_now) ? (now + (abs_ns - real_now)) : now;
            } else {
                target = abs_ns;
            }
        } else {
            target = now + (uint64_t)req.tv_sec * 1000000000ULL + (uint64_t)req.tv_nsec;
        }
        while ((now = arch_time_ns()) < target) {
            if (proc_has_deliverable_signal(p)) {
                if (!(flags & 1) && a3) {
                    uint64_t rem = target - now;
                    struct timespec rts = { (int64_t)(rem / 1000000000ULL), (int64_t)(rem % 1000000000ULL) };
                    if (copy_to_user(a3, &rts, sizeof(rts)) < 0) return -EFAULT;
                }
                return -EINTR;
            }
            if (p->sched_priority > 0 && target - now <= 15000ULL) {
                while (arch_time_ns() < target) {
                    asm volatile("" ::: "memory");
                }
                break;
            }
            sched_sleep_until(NULL, target);
        }
        return 0;
    }

    case SYS_clock_settime: {
        int clk = (int)(int32_t)a0;
        if (!clock_id_valid(clk)) return -EINVAL;
        if (clk != 0 /* CLOCK_REALTIME */) return -EINVAL;
        struct timespec ts;
        if (copy_from_user(&ts, a1, sizeof(ts)) < 0) return -EFAULT;
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL) return -EINVAL;
        if (p->euid != 0) return -EPERM;
        uint64_t mono = arch_time_ns();
        g_rt_offset_ns = (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec - (int64_t)mono;
        g_rt_inited = true;
        g_rt_sec_valid = false;
        return 0;
    }

    case SYS_clock_gettime: {
        int clk = (int)(int32_t)a0;
        if (!clock_id_valid(clk)) return -EINVAL;
        struct timespec ts;
        if (clk == 0 || clk == 5 || clk == 8 || clk == 11) {
            uint64_t rt = clock_realtime_ns();
            ts.tv_sec  = (int64_t)(rt / 1000000000ULL);
            ts.tv_nsec = (int64_t)(rt % 1000000000ULL);
        } else {
            uint64_t ns = arch_time_ns();
            ts.tv_sec  = (int64_t)(ns / 1000000000ULL);
            ts.tv_nsec = (int64_t)(ns % 1000000000ULL);
        }
        if (copy_to_user(a1, &ts, sizeof(ts)) < 0) return -EFAULT;
        return 0;
    }

    case SYS_clock_getres: {
        int clk = (int)(int32_t)a0;
        if (!clock_id_valid(clk)) return -EINVAL;
        if (a1) {
            struct timespec ts = { 0, 1 };
            if (copy_to_user(a1, &ts, sizeof(ts)) < 0) return -EFAULT;
        }
        return 0;
    }

    case SYS_gettimeofday: {
        if (a0) {
            uint64_t rt = clock_realtime_ns();
            struct timeval tv;
            tv.tv_sec  = (int64_t)(rt / 1000000000ULL);
            tv.tv_usec = (int64_t)((rt % 1000000000ULL) / 1000ULL);
            if (copy_to_user(a0, &tv, sizeof(tv)) < 0) return -EFAULT;
        }
        return 0;
    }

    case SYS_times: {
        uint64_t ns = arch_time_ns();
        int64_t ticks = (int64_t)(ns / 10000000ULL); /* 100 Hz CLK_TCK */
        if (a0) {
            struct tms t;
            t.tms_utime  = (int64_t)(p->utime_ns / 10000000ULL) + 1;
            t.tms_stime  = (int64_t)(p->stime_ns / 10000000ULL) + 1;
            t.tms_cutime = 0;
            t.tms_cstime = 0;
            if (copy_to_user(a0, &t, sizeof(t)) < 0) return -EFAULT;
        }
        return ticks;
    }

    case SYS_setitimer: {
        int which = (int)(int32_t)a0;
        if (which != 0 && which != 1 && which != 2) return -EINVAL;
        struct itimerval nv;
        if (a1) {
            if (copy_from_user(&nv, a1, sizeof(nv)) < 0) return -EFAULT;
            if (nv.it_value.tv_sec < 0 || nv.it_value.tv_usec < 0 || nv.it_value.tv_usec >= 1000000LL ||
                nv.it_interval.tv_sec < 0 || nv.it_interval.tv_usec < 0 || nv.it_interval.tv_usec >= 1000000LL) {
                return -EINVAL;
            }
        }
        struct itimerval oldv;
        memset(&oldv, 0, sizeof(oldv));
        uint64_t now = proc_itimer_now_ns(p, which, arch_time_ns());
        if (p->itimer_expire_ns[which] > now) {
            uint64_t rem = p->itimer_expire_ns[which] - now;
            oldv.it_value.tv_sec  = (int64_t)(rem / 1000000000ULL);
            oldv.it_value.tv_usec = (int64_t)((rem % 1000000000ULL) / 1000ULL);
        }
        oldv.it_interval.tv_sec  = (int64_t)(p->itimer_interval_ns[which] / 1000000000ULL);
        oldv.it_interval.tv_usec = (int64_t)((p->itimer_interval_ns[which] % 1000000000ULL) / 1000ULL);
        if (a2 && copy_to_user(a2, &oldv, sizeof(oldv)) < 0) return -EFAULT;
        if (a1) {
            uint64_t vns = (uint64_t)nv.it_value.tv_sec * 1000000000ULL + (uint64_t)nv.it_value.tv_usec * 1000ULL;
            uint64_t ins = (uint64_t)nv.it_interval.tv_sec * 1000000000ULL + (uint64_t)nv.it_interval.tv_usec * 1000ULL;
            p->itimer_expire_ns[which]   = vns ? (now + vns) : 0;
            p->itimer_interval_ns[which] = ins;
            sched_sync_proc(p);
        }
        return 0;
    }

    case SYS_getitimer: {
        int which = (int)(int32_t)a0;
        if (which != 0 && which != 1 && which != 2) return -EINVAL;
        struct itimerval oldv;
        memset(&oldv, 0, sizeof(oldv));
        uint64_t now = proc_itimer_now_ns(p, which, arch_time_ns());
        if (p->itimer_expire_ns[which] > now) {
            uint64_t rem = p->itimer_expire_ns[which] - now;
            oldv.it_value.tv_sec  = (int64_t)(rem / 1000000000ULL);
            oldv.it_value.tv_usec = (int64_t)((rem % 1000000000ULL) / 1000ULL);
        }
        oldv.it_interval.tv_sec  = (int64_t)(p->itimer_interval_ns[which] / 1000000000ULL);
        oldv.it_interval.tv_usec = (int64_t)((p->itimer_interval_ns[which] % 1000000000ULL) / 1000ULL);
        if (copy_to_user(a1, &oldv, sizeof(oldv)) < 0) return -EFAULT;
        return 0;
    }

    case SYS_uname: {
        struct utsname u;
        memset(&u, 0, sizeof(u));
        strcpy(u.sysname,  "Linux"); /* POSIX/glibc/busybox expect Linux ABI name */
        strncpy(u.nodename, g_hostname, sizeof(u.nodename) - 1);
        strcpy(u.release,  "6.1.0-astra");
        strcpy(u.version,  "#1 AstraOS Dual-Arch Kernel 2026");
        strcpy(u.machine,  ARCH_NAME);
        strncpy(u.domainname, g_domainname, sizeof(u.domainname) - 1);
        if (copy_to_user(a0, &u, sizeof(u)) < 0) return -EFAULT;
        return 0;
    }

    case SYS_sysinfo: {
        struct linux_sysinfo si;
        memset(&si, 0, sizeof(si));
        si.uptime   = (int64_t)(arch_time_ns() / 1000000000ULL);
        si.totalram = pmm_total_pages() * PAGE_SIZE;
        si.freeram  = pmm_free_pages_count() * PAGE_SIZE;
        si.bufferram = 4ULL << 20;
        si.procs    = 4;
        si.mem_unit = 1;
        if (copy_to_user(a0, &si, sizeof(si)) < 0) return -EFAULT;
        return 0;
    }

    case SYS_syslog: {
        int type = (int)(int32_t)a0;
        int len  = (int)(int32_t)a2;
        if (type < 0 || type > 10) return -EINVAL;
        if (p->euid != 0 && type != 3 && type != 10) return -EPERM;
        if (type == 2 || type == 3 || type == 4) {
            if (!a1 || len < 0) return -EINVAL;
            if (len == 0) return 0;
            size_t rlen = MIN((size_t)len, 16384ULL);
            char *tmp = (char *)kmalloc(rlen);
            if (!tmp) return -ENOMEM;
            size_t n = dmesg_read(tmp, rlen);
            if (copy_to_user(a1, tmp, n) < 0) { kfree(tmp); return -EFAULT; }
            kfree(tmp);
            return (int64_t)n;
        }
        if (type == 8) { /* SYSLOG_ACTION_CONSOLE_LEVEL */
            if (len < 1 || len > 8) return -EINVAL;
            return 0;
        }
        if (type == 10) return 16384; /* SYSLOG_ACTION_SIZE_BUFFER */
        return 0;
    }

    case SYS_kill: {
        pid_t pid = (pid_t)(int32_t)a0;
        int sig = (int)(int32_t)a1;
        if (sig < 0 || sig > NSIG) return -EINVAL;
        if (pid == (-2147483647 - 1)) return -ESRCH;
        if (pid > 0) {
            if (__builtin_expect(pid == p->pid && sig > 0 && sig < 32 &&
                                 sig != SIGKILL && sig != SIGTERM && sig != SIGCONT, 1)) {
                uint64_t bit = 1ULL << (sig - 1);
                p->sig_pending |= bit;
                p->sig_code[sig] = SI_USER;
                p->sig_pid[sig]  = p->tgid;
                p->sig_addr[sig] = 0;
                return 0;
            }
            proc_t *t = proc_find(pid);
            if (!t) return -ESRCH;
            if (!can_signal_proc(p, t, sig)) return -EPERM;
            if (sig == 0 || t->state == PROC_ZOMBIE) return 0;
            /* If killing a thread group leader with SIGKILL/SIGTERM, signal all threads in the group */
            if (sig == SIGKILL || sig == SIGTERM) {
                pid_t tgid = t->tgid;
                for (int i = 0; i < MAX_PROCS; i++) {
                    if (g_procs[i].state != PROC_UNUSED && g_procs[i].state != PROC_ZOMBIE &&
                        g_procs[i].tgid == tgid) {
                        proc_send_signal(&g_procs[i], sig);
                    }
                }
                return 0;
            }
            return proc_send_signal(t, sig);
        }
        if (pid == -1) {
            int matched = 0, sent = 0;
            for (int i = 0; i < MAX_PROCS; i++) {
                if (g_procs[i].state != PROC_UNUSED && g_procs[i].state != PROC_ZOMBIE &&
                    g_procs[i].pid != 1 && g_procs[i].tgid != p->tgid) {
                    matched++;
                    if (!can_signal_proc(p, &g_procs[i], sig)) continue;
                    if (sig > 0) proc_send_signal(&g_procs[i], sig);
                    sent++;
                }
            }
            if (!matched) return -ESRCH;
            return sent ? 0 : -EPERM;
        }
        /* pid == 0 or pid < -1: process group */
        pid_t pg = (pid == 0) ? p->pgid : -pid;
        int matched = 0, sent = 0;
        for (int i = 0; i < MAX_PROCS; i++) {
            if (g_procs[i].state != PROC_UNUSED && g_procs[i].state != PROC_ZOMBIE &&
                g_procs[i].pgid == pg) {
                matched++;
                if (!can_signal_proc(p, &g_procs[i], sig)) continue;
                if (sig > 0) proc_send_signal(&g_procs[i], sig);
                sent++;
            }
        }
        if (!matched) return -ESRCH;
        return sent ? 0 : -EPERM;
    }

    case SYS_tkill: {
        pid_t tid = (pid_t)(int32_t)a0;
        int sig   = (int)(int32_t)a1;
        if (tid <= 0 || sig < 0 || sig > NSIG) return -EINVAL;
        proc_t *t = proc_find(tid);
        if (!t || t->state == PROC_ZOMBIE) return -ESRCH;
        if (!can_signal_proc(p, t, sig)) return -EPERM;
        return sig ? proc_send_signal_ex(t, sig, SI_TKILL, p->tgid) : 0;
    }

    case SYS_tgkill: {
        pid_t tgid = (pid_t)(int32_t)a0;
        pid_t tid  = (pid_t)(int32_t)a1;
        int sig    = (int)(int32_t)a2;
        if (tgid <= 0 || tid <= 0 || sig < 0 || sig > NSIG) return -EINVAL;
        proc_t *t = proc_find(tid);
        if (!t || t->state == PROC_ZOMBIE || t->tgid != tgid) return -ESRCH;
        if (!can_signal_proc(p, t, sig)) return -EPERM;
        return sig ? proc_send_signal_ex(t, sig, SI_TKILL, p->tgid) : 0;
    }

    case SYS_rt_sigsuspend: {
        if (a1 != sizeof(uint64_t)) return -EINVAL;
        uint64_t new_mask = 0;
        if (copy_from_user(&new_mask, a0, sizeof(new_mask)) < 0) return -EFAULT;
        p->saved_sigmask = p->sig_mask;
        p->has_saved_sigmask = true;
        p->sig_mask = new_mask & ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
        while (!proc_has_deliverable_signal(p)) {
            sched_sleep(p, 0);
        }
        return -EINTR;
    }

    case SYS_rt_sigaction: {
        int sig = (int)(int32_t)a0;
        if (sig < 1 || sig > NSIG || a3 != sizeof(uint64_t)) return -EINVAL;
        if (a1 && (sig == SIGKILL || sig == SIGSTOP)) return -EINVAL;
        if (a2) {
            if (copy_to_user(a2, &p->sig_actions[sig], sizeof(ksigaction_t)) < 0) return -EFAULT;
        }
        if (a1) {
            ksigaction_t nact;
            if (copy_from_user(&nact, a1, sizeof(nact)) < 0) return -EFAULT;
            p->sig_actions[sig] = nact;
            p->sig_dirty = 1;
            if (p->has_threads) {
                /* Sync signal action across all threads in the same thread group (CLONE_SIGHAND) */
                for (int i = 0; i < MAX_PROCS; i++) {
                    if (g_procs[i].state != PROC_UNUSED && g_procs[i].tgid == p->tgid) {
                        g_procs[i].sig_actions[sig] = nact;
                        g_procs[i].sig_dirty = 1;
                    }
                }
            }
        }
        return 0;
    }

    case SYS_rt_sigprocmask: {
        int how = (int)(int32_t)a0;
        if (a3 != sizeof(uint64_t)) return -EINVAL;
        if (a1 && how != 0 && how != 1 && how != 2) return -EINVAL;
        if (a2) {
            if (copy_to_user(a2, &p->sig_mask, sizeof(uint64_t)) < 0) return -EFAULT;
        }
        if (a1) {
            uint64_t nset = 0;
            if (copy_from_user(&nset, a1, sizeof(uint64_t)) < 0) return -EFAULT;
            if (how == 0)      p->sig_mask |= nset;   /* SIG_BLOCK */
            else if (how == 1) p->sig_mask &= ~nset;  /* SIG_UNBLOCK */
            else if (how == 2) p->sig_mask = nset;    /* SIG_SETMASK */
            p->sig_mask &= ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
        }
        return 0;
    }

    case SYS_rt_sigpending:
        if (copy_to_user(a0, &p->sig_pending, sizeof(uint64_t)) < 0) return -EFAULT;
        return 0;

    case SYS_rt_sigtimedwait: {
        if (a3 != sizeof(uint64_t)) return -EINVAL;
        uint64_t wait_set = 0;
        if (copy_from_user(&wait_set, a0, sizeof(wait_set)) < 0) return -EFAULT;
        wait_set &= ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
        uint64_t deadline = 0;
        bool has_to = false;
        if (a2) {
            struct timespec ts;
            if (copy_from_user(&ts, a2, sizeof(ts)) < 0) return -EFAULT;
            if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL) return -EINVAL;
            has_to = true;
            uint64_t dt = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
            deadline = arch_time_ns() + dt;
        }
        int64_t sw_ret = -EAGAIN;
        p->sig_wait_mask = wait_set;
        for (;;) {
            uint64_t hit = p->sig_pending & wait_set;
            if (hit) {
                for (int s = 1; s <= NSIG; s++) {
                    if (hit & (1ULL << (s - 1))) {
                        p->sig_pending &= ~(1ULL << (s - 1));
                        int32_t  scode = p->sig_code[s];
                        pid_t    spid  = p->sig_pid[s];
                        uint64_t saddr = p->sig_addr[s];
                        p->sig_code[s] = 0;
                        p->sig_pid[s]  = 0;
                        p->sig_addr[s] = 0;
                        if (a1) {
                            linux_siginfo_t si;
                            memset(&si, 0, sizeof(si));
                            si.si_signo = s;
                            si.si_code  = scode;
                            if (s == SIGSEGV || s == SIGBUS || s == SIGILL || s == SIGFPE || s == SIGTRAP) {
                                si.si_addr = saddr;
                            } else {
                                proc_t *sp = (spid > 0) ? proc_find(spid) : NULL;
                                si.si_pid   = spid;
                                si.si_uid   = sp ? sp->uid : p->uid;
                                si.si_value = saddr;
                            }
                            if (copy_to_user(a1, &si, sizeof(si)) < 0) { sw_ret = -EFAULT; goto sw_done; }
                        }
                        sw_ret = s;
                        goto sw_done;
                    }
                }
            }
            /* Unblocked deliverable signal outside wait_set (or SIGKILL) interrupts wait with -EINTR */
            uint64_t other = (p->sig_pending & ~p->sig_mask & ~wait_set) |
                             (p->sig_pending & (1ULL << (SIGKILL - 1)));
            if (other) {
                /* Skip ignored/default-ignored signals so they don't spuriously interrupt */
                bool intr = false;
                for (int s = 1; s <= NSIG; s++) {
                    if (!(other & (1ULL << (s - 1)))) continue;
                    if (s == SIGKILL) { intr = true; break; }
                    uint64_t h = p->sig_actions[s].sa_handler;
                    if (h == SIG_IGN) continue;
                    if (h == SIG_DFL && (s == SIGCHLD || s == SIGCONT || s == 23 || s == 28)) continue;
                    intr = true;
                    break;
                }
                if (intr) { sw_ret = -EINTR; goto sw_done; }
            }
            if (has_to) {
                uint64_t now = arch_time_ns();
                if (now >= deadline) { sw_ret = -EAGAIN; goto sw_done; }
                uint64_t rem = deadline - now;
                if (rem > 100000000ULL) rem = 100000000ULL;
                sched_sleep(p, rem ? rem : 1);
            } else {
                sched_sleep(p, 100000000ULL);
            }
        }
    sw_done:
        p->sig_wait_mask = 0;
        return sw_ret;
    }

    case SYS_rt_sigreturn:
        return proc_sigreturn(tf);

    case SYS_sigaltstack: {
        struct linux_stack_t {
            uint64_t ss_sp;
            int32_t  ss_flags;
            uint32_t _pad;
            uint64_t ss_size;
        };
        _Static_assert(sizeof(struct linux_stack_t) == 24, "stack_t must be 24 bytes");
        vaddr_t cur_sp = tf_get_sp(tf);
        bool on_alt = (!(p->sas_ss_flags & SS_DISABLE) && p->sas_ss_size > 0 &&
                       cur_sp >= p->sas_ss_sp && cur_sp < p->sas_ss_sp + p->sas_ss_size);
        struct linux_stack_t ns;
        uint32_t mode = 0;
        if (a0) {
            if (copy_from_user(&ns, a0, sizeof(ns)) < 0) return -EFAULT;
            if (on_alt) return -EPERM;
            uint32_t f = (uint32_t)ns.ss_flags;
            mode = f & ~SS_AUTODISARM;
            if (mode != 0 && mode != SS_DISABLE && mode != SS_ONSTACK) return -EINVAL;
            if (mode != SS_DISABLE && ns.ss_size < MINSIGSTKSZ) return -ENOMEM;
        }
        if (a1) {
            struct linux_stack_t os;
            os.ss_sp    = p->sas_ss_sp;
            os.ss_flags = (p->sas_ss_flags & SS_DISABLE) ? SS_DISABLE : (on_alt ? SS_ONSTACK : 0);
            os._pad     = 0;
            os.ss_size  = p->sas_ss_size;
            if (copy_to_user(a1, &os, sizeof(os)) < 0) return -EFAULT;
        }
        if (a0) {
            if (mode == SS_DISABLE) {
                p->sas_ss_sp    = 0;
                p->sas_ss_size  = 0;
                p->sas_ss_flags = SS_DISABLE;
            } else {
                p->sas_ss_sp    = ns.ss_sp;
                p->sas_ss_size  = ns.ss_size;
                p->sas_ss_flags = (int)((uint32_t)ns.ss_flags & SS_AUTODISARM);
            }
        }
        return 0;
    }

    case SYS_capget:
    case SYS_capset: {
        struct cap_header {
            uint32_t version;
            int32_t  pid;
        };
        struct cap_data {
            uint32_t effective;
            uint32_t permitted;
            uint32_t inheritable;
        };
        struct cap_header hdr;
        if (!a0 || copy_from_user(&hdr, a0, sizeof(hdr)) < 0) return -EFAULT;
        int nwords = 0;
        if (hdr.version == 0x19980330U) nwords = 1;
        else if (hdr.version == 0x20071026U || hdr.version == 0x20080522U) nwords = 2;
        else {
            uint32_t v3 = 0x20080522U;
            if (copy_to_user(a0, &v3, sizeof(v3)) < 0) return -EFAULT;
            if (nr == SYS_capget && !a1) return 0;
            return -EINVAL;
        }
        if (hdr.pid < 0) return -EINVAL;
        if (nr == SYS_capget) {
            if (!a1) return 0;
            proc_t *t = (hdr.pid == 0) ? p : proc_find(hdr.pid);
            if (!t || t->state == PROC_ZOMBIE) return -ESRCH;
            struct cap_data d[2];
            memset(d, 0, sizeof(d));
            d[0].effective   = (uint32_t)(t->cap_effective & 0xFFFFFFFFULL);
            d[0].permitted   = (uint32_t)(t->cap_permitted & 0xFFFFFFFFULL);
            d[0].inheritable = (uint32_t)(t->cap_inheritable & 0xFFFFFFFFULL);
            d[1].effective   = (uint32_t)((t->cap_effective >> 32) & 0x000001FFULL);
            d[1].permitted   = (uint32_t)((t->cap_permitted >> 32) & 0x000001FFULL);
            d[1].inheritable = (uint32_t)((t->cap_inheritable >> 32) & 0x000001FFULL);
            if (copy_to_user(a1, d, (size_t)nwords * sizeof(struct cap_data)) < 0) return -EFAULT;
            return 0;
        } else {
            if (hdr.pid != 0 && hdr.pid != p->pid) return -EPERM;
            if (!a1) return -EFAULT;
            struct cap_data d[2];
            memset(d, 0, sizeof(d));
            if (copy_from_user(d, a1, (size_t)nwords * sizeof(struct cap_data)) < 0) return -EFAULT;
            uint64_t new_eff = (uint64_t)d[0].effective | ((uint64_t)(d[1].effective & 0x1FFU) << 32);
            uint64_t new_prm = (uint64_t)d[0].permitted | ((uint64_t)(d[1].permitted & 0x1FFU) << 32);
            uint64_t new_inh = (uint64_t)d[0].inheritable | ((uint64_t)(d[1].inheritable & 0x1FFU) << 32);
            if ((new_prm & ~p->cap_permitted) != 0) return -EPERM;
            if ((new_eff & ~new_prm) != 0) return -EPERM;
            if ((new_inh & ~(p->cap_inheritable | p->cap_bset)) != 0) return -EPERM;
            if (p->euid != 0 && (new_inh & ~(p->cap_inheritable | p->cap_permitted)) != 0) return -EPERM;
            p->cap_effective   = new_eff;
            p->cap_permitted   = new_prm;
            p->cap_inheritable = new_inh;
            return 0;
        }
    }

    case SYS_umask: {
        mode_t old = p->umask;
        p->umask = (mode_t)(a0 & 0777);
        return (int64_t)old;
    }

    case SYS_getrlimit: {
        uint32_t res = (uint32_t)a0;
        if (res >= 16) return -EINVAL;
        if (copy_to_user(a1, &p->rlimits[res], sizeof(struct rlimit)) < 0) return -EFAULT;
        return 0;
    }
    case SYS_setrlimit: {
        uint32_t res = (uint32_t)a0;
        if (res >= 16) return -EINVAL;
        struct rlimit rl;
        if (copy_from_user(&rl, a1, sizeof(rl)) < 0) return -EFAULT;
        if (rl.rlim_cur > rl.rlim_max) return -EINVAL;
        if (p->euid != 0 && rl.rlim_max > p->rlimits[res].rlim_max) return -EPERM;
        if (res == 7 && rl.rlim_max > 1048576ULL) return -EPERM;
        for (int i = 0; i < MAX_PROCS; i++) {
            if (g_procs[i].state != PROC_UNUSED && g_procs[i].tgid == p->tgid) {
                g_procs[i].rlimits[res] = rl;
                if (res == 0) g_procs[i].rlim_cpu_next_sec = 0;
            }
        }
        return 0;
    }
    case SYS_prlimit64: {
        pid_t pid = (pid_t)(int32_t)a0;
        uint32_t res = (uint32_t)a1;
        if (pid < 0 || res >= 16) return -EINVAL;
        proc_t *t = (pid == 0) ? p : proc_find(pid);
        if (!t || t->state == PROC_ZOMBIE) return -ESRCH;
        if (t != p && p->euid != 0 && p->uid != t->uid && p->euid != t->uid) return -EPERM;
        struct rlimit rl;
        if (a2) {
            if (copy_from_user(&rl, a2, sizeof(rl)) < 0) return -EFAULT;
            if (rl.rlim_cur > rl.rlim_max) return -EINVAL;
            if (p->euid != 0 && rl.rlim_max > t->rlimits[res].rlim_max) return -EPERM;
            if (res == 7 && rl.rlim_max > 1048576ULL) return -EPERM;
        }
        if (a3 && copy_to_user(a3, &t->rlimits[res], sizeof(struct rlimit)) < 0) return -EFAULT;
        if (a2) {
            for (int i = 0; i < MAX_PROCS; i++) {
                if (g_procs[i].state != PROC_UNUSED && g_procs[i].tgid == t->tgid) {
                    g_procs[i].rlimits[res] = rl;
                    if (res == 0) g_procs[i].rlim_cpu_next_sec = 0;
                }
            }
        }
        return 0;
    }

    case SYS_getrusage: {
        int who = (int)(int32_t)a0;
        if (who != 0 && who != -1 && who != 1) return -EINVAL;
        struct rusage ru;
        memset(&ru, 0, sizeof(ru));
        ru.ru_utime.tv_sec  = (int64_t)(p->utime_ns / 1000000000ULL);
        ru.ru_utime.tv_usec = (int64_t)((p->utime_ns % 1000000000ULL) / 1000ULL);
        ru.ru_stime.tv_sec  = (int64_t)(p->stime_ns / 1000000000ULL);
        ru.ru_stime.tv_usec = (int64_t)((p->stime_ns % 1000000000ULL) / 1000ULL);
        if (copy_to_user(a1, &ru, sizeof(ru)) < 0) return -EFAULT;
        return 0;
    }

    case SYS_getrandom: {
        size_t len = (size_t)a1;
        uint64_t x = arch_time_ticks() ^ 0xA57A202655AA1234ULL;
        uint8_t *tmp = (uint8_t *)kmalloc(MIN(len, 4096ULL));
        if (!tmp) return -ENOMEM;
        size_t done = 0;
        while (done < len) {
            size_t chunk = MIN(len - done, 4096ULL);
            for (size_t i = 0; i < chunk; i++) {
                x ^= x << 13; x ^= x >> 7; x ^= x << 17;
                tmp[i] = (uint8_t)x;
            }
            if (copy_to_user(a0 + done, tmp, chunk) < 0) { kfree(tmp); return -EFAULT; }
            done += chunk;
        }
        kfree(tmp);
        return (int64_t)done;
    }

    case SYS_prctl: {
        int option = (int)(int32_t)a0;
        switch (option) {
        case 1: /* PR_SET_PDEATHSIG */
            if ((int64_t)a1 < 0 || (int64_t)a1 > NSIG) return -EINVAL;
            p->pdeath_sig = (int)a1;
            return 0;
        case 2: { /* PR_GET_PDEATHSIG */
            int32_t s = p->pdeath_sig;
            return copy_to_user(a1, &s, sizeof(s)) < 0 ? -EFAULT : 0;
        }
        case 3: /* PR_GET_DUMPABLE */
            return p->dumpable;
        case 4: /* PR_SET_DUMPABLE */
            if (a1 != 0 && a1 != 1) return -EINVAL;
            p->dumpable = (uint8_t)a1;
            return 0;
        case 7: /* PR_GET_KEEPCAPS */
            return 0;
        case 8: /* PR_SET_KEEPCAPS */
            return (a1 <= 1) ? 0 : -EINVAL;
        case 13: /* PR_GET_TIMING */
            return 0;
        case 14: /* PR_SET_TIMING */
            return (a1 == 0) ? 0 : -EINVAL;
        case 15: { /* PR_SET_NAME */
            char name[16];
            memset(name, 0, sizeof(name));
            for (int i = 0; i < 15; i++) {
                char c = 0;
                if (copy_from_user(&c, a1 + (vaddr_t)i, 1) < 0) return -EFAULT;
                name[i] = c;
                if (c == '\0') break;
            }
            memcpy(p->comm, name, 16);
            return 0;
        }
        case 16: { /* PR_GET_NAME */
            char name[16];
            memset(name, 0, sizeof(name));
            strncpy(name, p->comm, 15);
            return copy_to_user(a1, name, 16) < 0 ? -EFAULT : 0;
        }
        case 23: /* PR_CAPBSET_READ */
            if ((int64_t)a1 < 0 || a1 > 40) return -EINVAL;
            return (p->cap_bset & (1ULL << a1)) ? 1 : 0;
        case 24: /* PR_CAPBSET_DROP */
            if ((int64_t)a1 < 0 || a1 > 40) return -EINVAL;
            if (p->euid != 0 && !(p->cap_effective & (1ULL << 8))) return -EPERM;
            p->cap_bset &= ~(1ULL << a1);
            return 0;
        case 27: /* PR_GET_SECUREBITS */
            return 0;
        case 29: /* PR_SET_TIMERSLACK */
            p->timer_slack_ns = a1 ? a1 : 50000ULL;
            return 0;
        case 30: /* PR_GET_TIMERSLACK */
            return (int64_t)p->timer_slack_ns;
        case 36: /* PR_SET_CHILD_SUBREAPER */
            p->is_subreaper = (a1 != 0);
            return 0;
        case 37: { /* PR_GET_CHILD_SUBREAPER */
            int32_t v = p->is_subreaper ? 1 : 0;
            return copy_to_user(a1, &v, sizeof(v)) < 0 ? -EFAULT : 0;
        }
        case 38: /* PR_SET_NO_NEW_PRIVS */
            if (a1 != 1 || a2 || a3 || a4) return -EINVAL;
            p->no_new_privs = true;
            return 0;
        case 39: /* PR_GET_NO_NEW_PRIVS */
            if (a1 || a2 || a3 || a4) return -EINVAL;
            return p->no_new_privs ? 1 : 0;
        case 40: { /* PR_GET_TID_ADDRESS */
            uint64_t v = p->clear_child_tid;
            return copy_to_user(a1, &v, sizeof(v)) < 0 ? -EFAULT : 0;
        }
        default:
            return -EINVAL;
        }
    }

    case SYS_rseq:
        return -ENOSYS;

    default:
        *handled = false;
        return -ENOSYS;
    }
}

__attribute__((noinline))
int64_t fast_sys_time_handle(uint64_t nr, uint64_t a0, uint64_t a1) {
    if (nr == SYS_clock_gettime) {
        int clk = (int)(int32_t)a0;
        if (!clock_id_valid(clk)) return -EINVAL;
        struct timespec ts;
        if (clk == 0 || clk == 5 || clk == 8 || clk == 11) {
            uint64_t rt = clock_realtime_ns();
            ts.tv_sec  = (int64_t)(rt / 1000000000ULL);
            ts.tv_nsec = (int64_t)(rt % 1000000000ULL);
        } else {
            uint64_t ns = arch_time_ns();
            ts.tv_sec  = (int64_t)(ns / 1000000000ULL);
            ts.tv_nsec = (int64_t)(ns % 1000000000ULL);
        }
        if (copy_to_user(a1, &ts, sizeof(ts)) < 0) return -EFAULT;
        return 0;
    }
    if (nr == SYS_gettimeofday) {
        if (a0) {
            uint64_t rt = clock_realtime_ns();
            struct timeval tv;
            tv.tv_sec  = (int64_t)(rt / 1000000000ULL);
            tv.tv_usec = (int64_t)((rt % 1000000000ULL) / 1000ULL);
            if (copy_to_user(a0, &tv, sizeof(tv)) < 0) return -EFAULT;
        }
        return 0;
    }
    return FAST_SYSCALL_FALLBACK;
}
