#ifndef ASTRA_PROC_H
#define ASTRA_PROC_H

#include "types.h"
#include "arch.h"
#include "mm.h"
#include "fs.h"

#define MAX_PROCS     512
#define KSTACK_SIZE   (24 * 1024) /* 24 KiB kernel stack per task */
#define NSIG          64

typedef enum proc_state {
    PROC_UNUSED = 0,
    PROC_RUNNABLE,
    PROC_RUNNING,
    PROC_SLEEPING,
    PROC_ZOMBIE
} proc_state_t;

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

#define SA_NOCLDSTOP 0x00000001
#define SA_NOCLDWAIT 0x00000002
#define SA_SIGINFO   0x00000004
#define SA_ONSTACK   0x08000000
#define SA_RESTART   0x10000000
#define SA_NODEFER   0x40000000
#define SA_RESETHAND 0x80000000

#define SI_USER      0
#define SI_TKILL     (-6)

/* Clone flags */
#define CLONE_VM             0x00000100
#define CLONE_FS             0x00000200
#define CLONE_FILES          0x00000400
#define CLONE_SIGHAND        0x00000800
#define CLONE_PARENT         0x00008000
#define CLONE_THREAD         0x00010000
#define CLONE_SETTLS         0x00080000
#define CLONE_PARENT_SETTID  0x00100000
#define CLONE_CHILD_CLEARTID 0x00200000
#define CLONE_CHILD_SETTID   0x01000000

typedef struct proc {
    pid_t        pid;         /* Thread ID (unique per task) */
    pid_t        tgid;        /* Process ID (thread group leader PID) */
    pid_t        ppid;        /* Parent PID */
    pid_t        pgid;        /* Process group ID */
    pid_t        sid;         /* Session ID */
    proc_state_t state;
    int          exit_code;   /* Encoded wait status: (code << 8) | sig */
    int          exit_signal; /* Signal to send parent on exit (usually SIGCHLD) */

    /* Memory & files */
    mm_struct_t *mm;
    fd_table_t  *fdt;
    char         cwd[MAX_PATH];
    char         exe_path[MAX_PATH];
    char         comm[32];
    mode_t       umask;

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
    void        *wait_chan;       /* Sleep channel (futex addr, pipe, proc, etc.) */
    uint64_t     sleep_until_ns;  /* 0 = indefinite sleep */

    /* Signals */
    uint64_t     sig_pending;
    uint64_t     sig_mask;
    ksigaction_t sig_actions[NSIG + 1];
    int32_t      sig_code[NSIG + 1];
    pid_t        sig_pid[NSIG + 1];
    uint64_t     sig_addr[NSIG + 1];
    uint64_t     itimer_real_expire_ns;
    uint64_t     itimer_real_interval_ns;

    /* EEVDF Virtual-Deadline Scheduler Fields */
    int          nice;           /* -20 .. +19 */
    uint32_t     weight;         /* Scheduler weight derived from nice */
    uint64_t     slice_ns;       /* Requested latency slice (default 4ms) */
    uint64_t     vruntime;       /* Weighted virtual execution time */
    uint64_t     vlag;           /* Virtual lag (signed via int64_t cast) */
    uint64_t     vdeadline;      /* Virtual deadline = ve + slice * NICE0_WEIGHT / weight */
    uint64_t     last_run_ns;
    uint64_t     utime_ns;
    uint64_t     stime_ns;
    bool         io_boost;       /* True when woken from short I/O or pipe wait */
    bool         need_resched;

    /* Limits */
    struct rlimit rlimits[16];
} proc_t;

extern proc_t *g_current;
extern proc_t  g_procs[MAX_PROCS];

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
void    proc_kill_all_except(pid_t keep_pid);

/* Signals */
int     proc_send_signal(proc_t *p, int sig);
int     proc_send_signal_ex(proc_t *p, int sig, int32_t si_code, pid_t sender_pid);
int     proc_send_signal_addr(proc_t *p, int sig, int32_t si_code, uint64_t addr);
void    proc_check_signals(trapframe_t *tf);
int64_t proc_sigreturn(trapframe_t *tf);

/* EEVDF Scheduler */
void    sched_init(void);
void    sched_enqueue(proc_t *p);
void    sched_yield(void);
void    sched_sleep(void *chan, uint64_t timeout_ns);
void    sched_wake(void *chan);
void    sched_wake_n(void *chan, int max_wake);
void    sched_tick(uint64_t now_ns);
void    sched_run(void) __attribute__((noreturn));
void    sched_set_mode_rr(bool rr_mode); /* For EEVDF vs Round-Robin ablation benchmark */

/* Futex */
int64_t do_futex(vaddr_t uaddr, int op, uint32_t val, vaddr_t timeout_or_val2, vaddr_t uaddr2, uint32_t val3);

/* Kernel test runner entry */
void    contest_runner_main(void);

#endif /* ASTRA_PROC_H */
