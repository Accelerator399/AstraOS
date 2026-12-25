#ifndef ASTRA_PROC_H
#define ASTRA_PROC_H

#include "types.h"
#include "arch.h"
#include "mm.h"
#include "fs.h"

#define MAX_PROCS      1280
#define MAX_WAIT_CHANS 16
#define KSTACK_SIZE    (40 * 1024) /* 40 KiB kernel stack per task */
#define NSIG           64
#define SCHED_DEFAULT_SLICE_NS 32000000ULL /* 32 ms default EEVDF slice */

typedef enum proc_state {
    PROC_UNUSED = 0,
    PROC_RUNNABLE,
    PROC_RUNNING,
    PROC_SLEEPING,
    PROC_STOPPED,
    PROC_ZOMBIE
} proc_state_t;

/* Exact Linux ABI siginfo_t (128 bytes) */
typedef struct linux_siginfo {
    int32_t  si_signo;   /* +0 */
    int32_t  si_errno;   /* +4 */
    int32_t  si_code;    /* +8 */
    int32_t  _pad0;      /* +12 */
    union {
        struct {
            int32_t  si_pid;    /* +16 */
            uint32_t si_uid;    /* +20 */
            int32_t  si_status; /* +24 */
            int32_t  _chld_pad; /* +28 */
            int64_t  si_utime;  /* +32 */
            int64_t  si_stime;  /* +40 */
        };
        struct {
            int32_t  _rt_pid;   /* +16 */
            uint32_t _rt_uid;   /* +20 */
            uint64_t si_value;  /* +24 (union sigval) */
        };
        uint64_t si_addr;        /* +16 (fault address for SIGSEGV/SIGBUS/SIGILL/SIGFPE/SIGTRAP) */
        uint8_t  _sifields[112]; /* +16..127 */
    };
} linux_siginfo_t;

/* POSIX signal action (Linux asm-generic/signal.h layout for RV64 & LA64: NO sa_restorer!) */
typedef struct ksigaction {
    uint64_t sa_handler;
    uint64_t sa_flags;
    uint64_t sa_mask;
} ksigaction_t;

#define SIG_DFL 0ULL
#define SIG_IGN 1ULL

#define SIGHUP    1
#define SIGINT    2
#define SIGQUIT   3
#define SIGILL    4
#define SIGTRAP   5
#define SIGABRT   6
#define SIGBUS    7
#define SIGFPE    8
#define SIGKILL   9
#define SIGUSR1   10
#define SIGSEGV   11
#define SIGUSR2   12
#define SIGPIPE   13
#define SIGALRM   14
#define SIGTERM   15
#define SIGCHLD   17
#define SIGCONT   18
#define SIGSTOP   19
#define SIGTSTP   20
#define SIGTTIN   21
#define SIGTTOU   22
#define SIGVTALRM 26
#define SIGPROF   27

#define SA_NOCLDSTOP 0x00000001
#define SA_NOCLDWAIT 0x00000002
#define SA_SIGINFO   0x00000004
#define SA_ONSTACK   0x08000000
#define SA_RESTART   0x10000000
#define SA_NODEFER   0x40000000
#define SA_RESETHAND 0x80000000

#define SI_USER      0
#define SI_TKILL     (-6)

#define SS_ONSTACK    1
#define SS_DISABLE    2
#define SS_AUTODISARM 0x80000000U
#define MINSIGSTKSZ   2048

/* Clone flags */
#define CLONE_VM             0x00000100
#define CLONE_FS             0x00000200
#define CLONE_FILES          0x00000400
#define CLONE_SIGHAND        0x00000800
#define CLONE_VFORK          0x00004000
#define CLONE_PARENT         0x00008000
#define CLONE_THREAD         0x00010000
#define CLONE_NEWNS          0x00020000
#define CLONE_SYSVSEM        0x00040000
#define CLONE_SETTLS         0x00080000
#define CLONE_PARENT_SETTID  0x00100000
#define CLONE_CHILD_CLEARTID 0x00200000
#define CLONE_CHILD_SETTID   0x01000000
#define CLONE_NEWUTS         0x04000000
#define CLONE_NEWIPC         0x08000000
#define CLONE_IO             0x80000000U

typedef struct proc {
    pid_t        pid;               /* +0  (4B): Thread ID (unique per task) */
    pid_t        tgid;              /* +4  (4B): Process ID (thread group leader PID) */
    pid_t        ppid;              /* +8  (4B): Parent PID */
    pid_t        tracer_pid;        /* +12 (4B): ptrace tracer PID (0 = untraced) */
    uint64_t     sig_pending;       /* +16 (8B): Pending signal bitmask */
    bool         has_saved_sigmask; /* +24 (1B): Restore saved_sigmask on trap exit */
    bool         syscall_restart;   /* +25 (1B): Pending ERESTARTSYS rewind */
    bool         need_resched;      /* +26 (1B): Pending scheduler yield */
    uint8_t      _hot_pad;          /* +27 (1B): Always 0 (4B load at +24 tests all 3 flags) */
    uid_t        fsuid;             /* +28 (4B): Hot filesystem UID for asm/fast VFS checks */
    pid_t        pgid;              /* Process group ID */
    pid_t        sid;               /* Session ID */
    proc_state_t state;
    int          exit_code;   /* Encoded wait status: (code << 8) | sig */
    int          exit_signal; /* Signal to send parent on exit (usually SIGCHLD) */
    bool         stop_reported;
    bool         cont_pending;
    bool         has_threads;       /* +54 (1B): Shared address/sighand threads exist */
    uint8_t      sig_dirty;         /* +55 (1B): Non-zero if any sig_actions[] entry was modified */

    /* Memory & files & hot signal state */
    mm_struct_t *mm;                /* +56 (8B) */
    fd_table_t  *fdt;               /* +64 (8B) */
    uint64_t     sig_mask;          /* +72 (8B) */
    ksigaction_t sig_actions[NSIG + 1]; /* +80 (65 * 24B = 1560B) */
    mode_t       umask;             /* +1640 (4B) */
    gid_t        fsgid;             /* +1644 (4B) */
    uid_t        uid;               /* +1648 (4B) */
    int          sas_ss_flags;      /* +1652 (4B) */
    vaddr_t      sas_ss_sp;         /* +1656 (8B) */
    size_t       sas_ss_size;       /* +1664 (8B) */
    struct rlimit rlimits[16];      /* +1672 (256B; RLIMIT_NOFILE=[7] @ +1784) */

    /* Hot scheduler & direct pipe handoff fields (+1928..+2023, <=2047 imm!) */
    struct pipe_buf *fast_pipe;     /* +1928 (8B): Active fast-path pipe wait */
    void            *wait_chan;     /* +1936 (8B): Primary sleep channel */
    uint64_t         vruntime;      /* +1944 (8B): Weighted virtual execution time */
    uint64_t         vdeadline;     /* +1952 (8B): Virtual deadline */
    uint64_t         last_run_ns;   /* +1960 (8B): Timestamp of last schedule-in */
    uint64_t         sleep_until_ns;/* +1968 (8B): 0 = indefinite sleep */
    uint64_t         slice_ns;      /* +1976 (8B): Requested latency slice */
    pid_t            sched_group;   /* +1984 (4B): Workload fair-share group */
    int              sched_priority;/* +1988 (4B): 0 for OTHER, 1..99 for FIFO/RR */
    uint32_t         weight;        /* +1992 (4B): Scheduler weight derived from nice */
    uint16_t         proc_idx;      /* +1996 (2B): Index in g_procs[] */
    uint8_t          wait_chan_cnt; /* +1998 (1B): Active count in wait_chans[] */
    bool             io_boost;      /* +1999 (1B): True when woken from short I/O/pipe wait */
    uint64_t         itimer_expire_ns[3]; /* +2000..+2023 (24B) */

    char         cwd[MAX_PATH];
    int          cwd_mount_id;
    struct vnode *cwd_vn;
    uint64_t     cwd_mflags;
    uint32_t     cwd_cache_gen;
    char         exe_path[MAX_PATH];
    char         comm[32];

    /* Kernel stack & saved contexts */
    uint8_t     *kstack;
    trapframe_t *tf;
    context_t    ctx;
    uint64_t     fpu_state[34];  /* 32 FP regs + FCSR + FCC */

    /* Threading & futex */
    vaddr_t      clear_child_tid;
    vaddr_t      set_child_tid;
    vaddr_t      robust_list_head;
    size_t       robust_list_len;
    void        *wait_chans[MAX_WAIT_CHANS]; /* Extra sleep channels for poll/select/epoll */
    uint64_t     sleep_seq;       /* Monotonic sleep sequence for FIFO futex wakeup */

    /* Credentials & personality */
    uid_t        euid, suid;
    int          stop_sig;
    gid_t        gid, egid, sgid;
    int          ngroups;
    gid_t        groups[32];
    uint64_t     cap_effective;
    uint64_t     cap_permitted;
    uint64_t     cap_inheritable;
    uint64_t     cap_bset;
    uint64_t     proc_gen;
    bool         has_ctty;
    bool         has_execed;
    bool         has_children;
    bool         has_tracees;
    bool         sleep_timed_out;
    bool         futex_woken;
    uint32_t     personality;
    int          oom_score_adj;
    int          pdeath_sig;
    uint64_t     timer_slack_ns;
    bool         is_subreaper;
    bool         no_new_privs;
    uint8_t      dumpable;
    pid_t        vfork_parent;
    uint32_t     fs_id;
    uint32_t     sighand_id;
    uint32_t     sysvsem_id;
    uint32_t     io_id;

    /* Signals */
    uint64_t     sig_wait_mask;
    uint64_t     saved_sigmask;
    int32_t      sig_code[NSIG + 1];
    pid_t        sig_pid[NSIG + 1];
    uint64_t     sig_addr[NSIG + 1];
    uint64_t     itimer_interval_ns[3];
    uint64_t     syscall_orig_a0;

    /* EEVDF Virtual-Deadline Scheduler Fields */
    int          sched_policy;   /* 0=SCHED_OTHER, 1=SCHED_FIFO, 2=SCHED_RR, 6=SCHED_DEADLINE */
    uint64_t     sched_flags;
    uint64_t     sched_runtime;
    uint64_t     sched_deadline;
    uint64_t     sched_period;
    int          nice;           /* -20 .. +19 */
    uint64_t     vlag;           /* Virtual lag (signed via int64_t cast) */
    uint64_t     utime_ns;
    uint64_t     stime_ns;

    /* Limits */
    uint64_t      rlim_cpu_next_sec;

    /* ptrace state */
    uint32_t     ptrace_opts;
    int          ptrace_resume_sig;
    uint64_t     ptrace_eventmsg;
    bool         ptrace_syscall_stop;
    bool         ptrace_in_syscall;
    linux_siginfo_t ptrace_siginfo;
    bool         fpu_used;       /* True once process executes an FPU instruction */
    struct proc **fast_wait_slot;/* Active generic fast-path wait slot (socket etc.) */
    void         *fast_wait_chan;/* Channel pointer associated with fast_wait_slot */
} proc_t;

extern proc_t *g_current;
extern proc_t  g_procs[MAX_PROCS];
extern uint32_t g_pid_max;
extern pid_t   g_next_pid;
extern uint64_t g_rt_timer_earliest_ns;

#define SCHED_CHAN_HASH_SIZE 512U
extern uint16_t g_chan_waiters[SCHED_CHAN_HASH_SIZE];

typedef struct sched_hot {
    uint64_t  min_vruntime;    /* +0  */
    uint64_t  next_timer_ns;   /* +8  */
    proc_t   *single_runnable; /* +16 */
    uint32_t  sm_runnable;     /* +24 */
    uint32_t  runnable_cnt;    /* +28 */
    uint32_t  rt_runnable_cnt; /* +32 */
    uint32_t  sm_multi_wait;   /* +36 */
    uint32_t  active_groups;   /* +40 */
    uint32_t  _pad;            /* +44 */
} sched_hot_t;

extern sched_hot_t g_sched_hot;

static inline bool sched_chan_has_waiters(const void *chan) {
    uintptr_t x = (uintptr_t)chan;
    uint32_t h = (uint32_t)(((x >> 4) ^ (x >> 13) ^ (x >> 22)) & (SCHED_CHAN_HASH_SIZE - 1U));
    return g_chan_waiters[h] != 0;
}

/* Process management */
void    proc_init(void);
proc_t *proc_alloc(void);
proc_t *proc_find(pid_t pid);
proc_t *proc_current(void);
pid_t   proc_spawn_kernel_exec(const char *path, const char *const argv[], const char *const envp[], const char *cwd);
int64_t proc_clone(uint64_t flags, vaddr_t child_stack, vaddr_t ptid, vaddr_t tls, vaddr_t ctid);
int64_t proc_execve(const char *path, char *const argv[], char *const envp[]);
void    proc_exit(int exit_status, bool group_exit);
int64_t proc_wait4(pid_t pid, vaddr_t status_uptr, int options, vaddr_t rusage_uptr);
int64_t proc_waitid(int idtype, pid_t id, vaddr_t infop, int options, vaddr_t rusage_uptr);
int64_t proc_wait4_timeout(pid_t pid, int *status_out, uint64_t timeout_ns);
int64_t proc_wait4_watchdog(pid_t pid, int *status_out, uint64_t idle_ns, uint64_t max_ns, uint64_t cpu_ns);
void    proc_kill_all_except(pid_t keep_pid);
void    proc_invalidate_cwd_caches(void);

/* Signals */
int     proc_send_signal(proc_t *p, int sig);
int     proc_send_signal_ex(proc_t *p, int sig, int32_t si_code, pid_t sender_pid);
int     proc_send_signal_val(proc_t *p, int sig, int32_t si_code, pid_t sender_pid, uint64_t sival);
int     proc_send_signal_addr(proc_t *p, int sig, int32_t si_code, uint64_t addr);
bool    proc_has_deliverable_signal(proc_t *p);
void    proc_check_signals(trapframe_t *tf);
int64_t proc_sigreturn(trapframe_t *tf);
void    proc_ptrace_syscall_stop(trapframe_t *tf, bool is_exit);

/* EEVDF Scheduler */
void    sched_init(void);
void    sched_sync_proc(proc_t *p);
uint64_t proc_itimer_now_ns(const proc_t *p, int which, uint64_t wall_now);
void    sched_enqueue(proc_t *p);
void    sched_preempt(void);
void    sched_yield(void);
bool    sched_has_other_runnable(const proc_t *self);
uint32_t sched_runnable_count(void);
uint64_t sched_idle_ns(void);
void    sched_sleep(void *chan, uint64_t timeout_ns);
void    sched_sleep_pipe_fast(proc_t *p, struct pipe_buf *pipe);
void    sched_wake_pipe_fast(struct pipe_buf *pipe);
void    sched_sleep_slot_fast(proc_t *p, void *chan, proc_t **slot);
void    sched_wake_slot_fast(proc_t **slot);
void    sched_sleep_until(void *chan, uint64_t deadline_ns);
void    sched_sleep_multi(void *const *chans, int nchans, uint64_t timeout_ns);
void    sched_stop(void);
void    sched_wake(void *chan);
void    sched_wake_one(void *chan);
void    sched_wake_n(void *chan, int max_wake);
int     sched_futex_wake(void *chan, int max_wake);
int     sched_futex_requeue(void *ch1, void *ch2, int max_wake, int max_req);
void    sched_tick(uint64_t now_ns);
void    sched_rearm_now(void);
void    sched_pm_qos_dma_zero(int delta);
bool    sched_pm_qos_is_zero(void);
void    sched_check_rt_preempt(void);
void    sched_run(void) __attribute__((noreturn));
void    sched_set_mode_rr(bool rr_mode); /* For EEVDF vs Round-Robin ablation benchmark */

static inline void sched_cond_resched_rt(void) {
    if (__builtin_expect(g_rt_timer_earliest_ns != 0, 0)) {
        sched_check_rt_preempt();
        if (__builtin_expect(g_current && g_current->need_resched, 0)) {
            g_current->need_resched = false;
            sched_preempt();
        }
    }
}

/* Futex */
int64_t do_futex(vaddr_t uaddr, int op, uint32_t val, vaddr_t timeout_or_val2, vaddr_t uaddr2, uint32_t val3);

/* Kernel test runner entry */
void    contest_runner_main(void);

#endif /* ASTRA_PROC_H */
