#include "syscall.h"
#include "proc.h"
#include "console.h"
#include "stats.h"
#include "errno.h"

astra_stats_t g_stats;

const uint8_t g_fast_syscall_tbl[296] = {
    [SYS_read]           = 2,
    [SYS_write]          = 2,
    [SYS_readv]          = 2,
    [SYS_writev]         = 2,
    [SYS_pread64]        = 2,
    [SYS_pwrite64]       = 2,
    [SYS_preadv]         = 2,
    [SYS_pwritev]        = 2,
    [SYS_lseek]          = 2,
    [SYS_fstat]          = 2,
    [SYS_fstatat]        = 9,
    [SYS_statx]          = 10,
    [SYS_openat]         = 6,
    [SYS_close]          = 2,
    [SYS_unlinkat]       = 5,
    [SYS_pselect6]       = 11,
    [SYS_futex]          = 1,
    [SYS_clock_gettime]  = 1,
    [SYS_kill]           = 8,
    [SYS_rt_sigaction]   = 3,
    [SYS_rt_sigprocmask] = 4,
    [SYS_rt_sigreturn]   = 7,
    [SYS_gettimeofday]   = 1,
    [SYS_sendto]         = 1,
    [SYS_recvfrom]       = 1,
    [SYS_brk]            = 1,
    [SYS_munmap]         = 1,
    [SYS_mremap]         = 1,
    [SYS_mmap]           = 1,
    [SYS_mprotect]       = 1,
    [SYS_madvise]        = 1,
};

static __attribute__((noinline)) int64_t
fast_sys_sig_handle(proc_t *cur, uint64_t nr, uint64_t a0, uint64_t a1,
                    uint64_t a2, uint64_t a3) {
    if (nr == SYS_rt_sigprocmask) {
        if (a3 != sizeof(uint64_t)) return FAST_SYSCALL_FALLBACK;
        int how = (int)(int32_t)a0;
        if (a1 && how != 0 && how != 1 && how != 2) return -EINVAL;
        if (a2 && copy_to_user(a2, &cur->sig_mask, sizeof(uint64_t)) < 0) return -EFAULT;
        if (a1) {
            uint64_t nset = 0;
            if (copy_from_user(&nset, a1, sizeof(uint64_t)) < 0) return -EFAULT;
            if (how == 0)      cur->sig_mask |= nset;
            else if (how == 1) cur->sig_mask &= ~nset;
            else               cur->sig_mask = nset;
            cur->sig_mask &= ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
        }
        return 0;
    }
    if (cur->has_threads || a3 != sizeof(uint64_t)) return FAST_SYSCALL_FALLBACK;
    int sig = (int)(int32_t)a0;
    if (sig < 1 || sig > NSIG || (a1 && (sig == SIGKILL || sig == SIGSTOP))) return -EINVAL;
    if (a2 && copy_to_user(a2, &cur->sig_actions[sig], sizeof(ksigaction_t)) < 0) return -EFAULT;
    if (a1) {
        ksigaction_t nact;
        if (copy_from_user(&nact, a1, sizeof(nact)) < 0) return -EFAULT;
        cur->sig_actions[sig] = nact;
        cur->sig_dirty = 1;
    }
    return 0;
}

int64_t fast_syscall_dispatch(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                              uint64_t a4, uint64_t a5, uint64_t _unused, uint64_t nr) {
    (void)_unused;
    proc_t *cur = g_current;
    if (__builtin_expect(!cur || !cur->mm, 0)) return FAST_SYSCALL_FALLBACK;

    g_stats.syscalls_total++;
    if (__builtin_expect(nr < 90 || nr == SYS_statx, 1)) {
        return fast_sys_fs_handle(cur, nr, a0, a1, a2, a3, a4, a5);
    }
    if (nr == SYS_rt_sigaction || nr == SYS_rt_sigprocmask) {
        return fast_sys_sig_handle(cur, nr, a0, a1, a2, a3);
    }
    if (nr == SYS_sendto || nr == SYS_recvfrom) {
        return fast_sys_net_handle(cur, nr, a0, a1, a2, a3, a4, a5);
    }
    if (nr >= SYS_brk && nr <= SYS_madvise) {
        return fast_sys_mm_handle(cur, nr, a0, a1, a2, a3, a4, a5);
    }
    if (nr == SYS_clock_gettime || nr == SYS_gettimeofday) {
        return fast_sys_time_handle(nr, a0, a1);
    }
    if (nr == SYS_futex) {
        return fast_sys_futex(cur, a0, (int)(int32_t)a1, (uint32_t)a2, a3);
    }
    return FAST_SYSCALL_FALLBACK;
}

void syscall_dispatch(trapframe_t *tf) {
    uint64_t nr = tf_get_sysno(tf);
    uint64_t a0 = tf_get_arg(tf, 0);
    uint64_t a1 = tf_get_arg(tf, 1);
    uint64_t a2 = tf_get_arg(tf, 2);
    uint64_t a3 = tf_get_arg(tf, 3);
    uint64_t a4 = tf_get_arg(tf, 4);
    uint64_t a5 = tf_get_arg(tf, 5);

    g_stats.syscalls_total++;

    proc_t *cur = g_current;
    if (cur) {
        cur->syscall_orig_a0 = a0;
        cur->syscall_restart = false;
        if (__builtin_expect(cur->tracer_pid != 0 && cur->ptrace_syscall_stop, 0)) {
            proc_ptrace_syscall_stop(tf, false);
            /* Tracer may have modified registers/syscall number */
            nr = tf_get_sysno(tf);
            a0 = tf_get_arg(tf, 0);
            a1 = tf_get_arg(tf, 1);
            a2 = tf_get_arg(tf, 2);
            a3 = tf_get_arg(tf, 3);
            a4 = tf_get_arg(tf, 4);
            a5 = tf_get_arg(tf, 5);
            cur->syscall_orig_a0 = a0;
        }
    }

    bool handled = false;
    int64_t ret = 0;

    /* Fast-route high-frequency syscalls directly to their subsystem dispatcher */
    switch (nr) {
    case SYS_getppid:
        if (cur) { ret = cur->ppid; handled = true; }
        break;
    case SYS_getpid:
        if (cur) { ret = cur->tgid; handled = true; }
        break;
    case SYS_gettid:
        if (cur) { ret = cur->pid; handled = true; }
        break;
    case SYS_getuid:
        if (cur) { ret = (int64_t)cur->uid; handled = true; }
        break;
    case SYS_geteuid:
        if (cur) { ret = (int64_t)cur->euid; handled = true; }
        break;
    case SYS_getgid:
        if (cur) { ret = (int64_t)cur->gid; handled = true; }
        break;
    case SYS_getegid:
        if (cur) { ret = (int64_t)cur->egid; handled = true; }
        break;
    case SYS_read:
    case SYS_write:
    case SYS_readv:
    case SYS_writev:
    case SYS_fstat:
    case SYS_fstatat:
    case SYS_statx:
    case SYS_openat:
    case SYS_close:
    case SYS_unlinkat:
    case SYS_lseek:
    case SYS_pread64:
    case SYS_pwrite64:
    case SYS_preadv:
    case SYS_pwritev:
    case SYS_pselect6:
    case SYS_ppoll:
    case SYS_ioctl:
    case SYS_fcntl:
    case SYS_pipe2:
        ret = sys_fs_dispatch(nr, a0, a1, a2, a3, a4, a5, &handled);
        break;
    case SYS_rt_sigprocmask:
        if (cur && a3 == sizeof(uint64_t)) {
            int how = (int)(int32_t)a0;
            if (a1 && how != 0 && how != 1 && how != 2) { ret = -EINVAL; handled = true; break; }
            if (a2 && copy_to_user(a2, &cur->sig_mask, sizeof(uint64_t)) < 0) { ret = -EFAULT; handled = true; break; }
            if (a1) {
                uint64_t nset = 0;
                if (copy_from_user(&nset, a1, sizeof(uint64_t)) < 0) { ret = -EFAULT; handled = true; break; }
                if (how == 0)      cur->sig_mask |= nset;
                else if (how == 1) cur->sig_mask &= ~nset;
                else               cur->sig_mask = nset;
                cur->sig_mask &= ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
            }
            ret = 0; handled = true; break;
        }
        ret = sys_proc_dispatch(tf, nr, a0, a1, a2, a3, a4, a5, &handled);
        break;
    case SYS_rt_sigaction:
        if (cur && !cur->has_threads && a3 == sizeof(uint64_t)) {
            int sig = (int)(int32_t)a0;
            if (sig < 1 || sig > NSIG || (a1 && (sig == SIGKILL || sig == SIGSTOP))) {
                ret = -EINVAL; handled = true; break;
            }
            if (a2 && copy_to_user(a2, &cur->sig_actions[sig], sizeof(ksigaction_t)) < 0) {
                ret = -EFAULT; handled = true; break;
            }
            if (a1) {
                ksigaction_t nact;
                if (copy_from_user(&nact, a1, sizeof(nact)) < 0) {
                    ret = -EFAULT; handled = true; break;
                }
                cur->sig_actions[sig] = nact;
                cur->sig_dirty = 1;
            }
            ret = 0; handled = true; break;
        }
        ret = sys_proc_dispatch(tf, nr, a0, a1, a2, a3, a4, a5, &handled);
        break;
    case SYS_rt_sigreturn:
        ret = proc_sigreturn(tf);
        handled = true;
        break;
    case SYS_kill:
        if (cur) {
            pid_t pid = (pid_t)(int32_t)a0;
            int sig = (int)(int32_t)a1;
            if (pid == cur->pid && sig > 0 && sig < 32 &&
                sig != SIGKILL && sig != SIGTERM && sig != SIGCONT) {
                uint64_t bit = 1ULL << (sig - 1);
                cur->sig_pending |= bit;
                cur->sig_code[sig] = SI_USER;
                cur->sig_pid[sig]  = cur->tgid;
                cur->sig_addr[sig] = 0;
                ret = 0;
                handled = true;
                break;
            }
        }
        ret = sys_proc_dispatch(tf, nr, a0, a1, a2, a3, a4, a5, &handled);
        break;
    case SYS_tkill:
    case SYS_tgkill:
    case SYS_clock_gettime:
    case SYS_gettimeofday:
    case SYS_futex:
    case SYS_sched_yield:
    case SYS_nanosleep:
    case SYS_clock_nanosleep:
        ret = sys_proc_dispatch(tf, nr, a0, a1, a2, a3, a4, a5, &handled);
        break;
    case SYS_sendto:
    case SYS_recvfrom:
        ret = sys_net_dispatch(nr, a0, a1, a2, a3, a4, a5, &handled);
        break;
    default:
        break;
    }

    if (!handled) {
        ret = sys_fs_dispatch(nr, a0, a1, a2, a3, a4, a5, &handled);
    }
    if (!handled) {
        ret = sys_mm_dispatch(nr, a0, a1, a2, a3, a4, a5, &handled);
    }
    if (!handled) {
        ret = sys_ipc_dispatch(nr, a0, a1, a2, a3, a4, a5, &handled);
    }
    if (!handled) {
        ret = sys_proc_dispatch(tf, nr, a0, a1, a2, a3, a4, a5, &handled);
    }
    if (!handled) {
        ret = sys_net_dispatch(nr, a0, a1, a2, a3, a4, a5, &handled);
    }
    if (!handled) {
        ret = sys_posix_dispatch(nr, a0, a1, a2, a3, a4, a5, &handled);
    }
    if (!handled) {
        ret = -ENOSYS;
    }

    /* execve, execveat and rt_sigreturn replace the entire trapframe directly */
    if (__builtin_expect(nr == SYS_execve || nr == SYS_execveat, 0) && ret == 0) {
        if (cur && cur->tracer_pid && cur->ptrace_syscall_stop) {
            proc_ptrace_syscall_stop(tf, true);
        }
        return;
    }
    if (nr == SYS_rt_sigreturn) {
        return;
    }

    if (__builtin_expect(ret == -ERESTARTSYS && cur != NULL, 0)) {
        cur->syscall_restart = true;
        return;
    }

    tf_set_ret(tf, (uint64_t)ret);
    if (__builtin_expect(cur != NULL && cur->tracer_pid != 0 && cur->ptrace_syscall_stop, 0)) {
        proc_ptrace_syscall_stop(tf, true);
    }
}
