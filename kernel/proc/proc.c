#include "proc.h"
#include "elf.h"
#include "fs.h"
#include "mm.h"
#include "arch.h"
#include "syscall.h"
#include "console.h"
#include "string.h"
#include "stats.h"
#include "errno.h"

/*
 * Process & Thread Lifecycle, POSIX Signals, and Futex Subsystem
 */

proc_t  g_procs[MAX_PROCS];
proc_t *g_current = NULL;
static pid_t g_next_pid = 1;

/* Trampoline entry for newly forked/spawned user tasks */
static void proc_user_trampoline(void) {
    proc_t *p = g_current;
    ASSERT(p != NULL && p->tf != NULL);
    if (p->mm) arch_pgtbl_switch(p->mm->pgtbl_pa);
    arch_fpu_restore(p->fpu_state);
    arch_return_to_user(p->tf);
}

/* Kernel thread trampoline for PID 1 contest runner */
static void kernel_init_trampoline(void) {
    arch_enable_irq();
    contest_runner_main();
    kprintf("[AstraOS] Runner finished; powering off.\n");
    arch_shutdown();
}

static void init_default_rlimits(proc_t *p) {
    for (int i = 0; i < 16; i++) {
        p->rlimits[i].rlim_cur = 64ULL << 20;
        p->rlimits[i].rlim_max = 64ULL << 20;
    }
    p->rlimits[3].rlim_cur = 8ULL << 20;  /* RLIMIT_STACK */
    p->rlimits[3].rlim_max = 8ULL << 20;
    p->rlimits[7].rlim_cur = MAX_FD;      /* RLIMIT_NOFILE */
    p->rlimits[7].rlim_max = MAX_FD;
}

void proc_init(void) {
    memset(g_procs, 0, sizeof(g_procs));
    g_next_pid = 1;
    g_current = NULL;

    /* Create PID 1 kernel runner thread */
    proc_t *initp = proc_alloc();
    ASSERT(initp != NULL);
    initp->ppid = 0;
    strcpy(initp->cwd, "/");
    strcpy(initp->comm, "astra-init");
    initp->fdt = fd_table_create();
    initp->ctx.ra = (uint64_t)(uintptr_t)kernel_init_trampoline;
    initp->ctx.sp = (uint64_t)(uintptr_t)(initp->kstack + KSTACK_SIZE);
    sched_enqueue(initp);
}

proc_t *proc_current(void) {
    return g_current;
}

proc_t *proc_find(pid_t pid) {
    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i].state != PROC_UNUSED && g_procs[i].pid == pid) {
            return &g_procs[i];
        }
    }
    return NULL;
}

proc_t *proc_alloc(void) {
    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i].state == PROC_UNUSED) {
            proc_t *p = &g_procs[i];
            memset(p, 0, sizeof(*p));
            p->kstack = (uint8_t *)kmalloc(KSTACK_SIZE);
            if (!p->kstack) return NULL;
            memset(p->kstack, 0, KSTACK_SIZE);
            p->pid = g_next_pid++;
            p->tgid = p->pid;
            p->pgid = p->pid;
            p->sid  = p->pid;
            p->exit_signal = SIGCHLD;
            p->umask = 0022;
            p->weight = 1024;
            p->slice_ns = 4000000ULL;
            strcpy(p->cwd, "/");
            init_default_rlimits(p);
            g_stats.procs_created++;
            return p;
        }
    }
    return NULL;
}

static void proc_reap(proc_t *p) {
    if (!p) return;
    if (p->mm)  { mm_unref(p->mm); p->mm = NULL; }
    if (p->fdt) { fd_table_unref(p->fdt); p->fdt = NULL; }
    if (p->kstack) { kfree(p->kstack); p->kstack = NULL; }
    p->state = PROC_UNUSED;
    p->pid = 0;
}

static void attach_stdio(fd_table_t *fdt) {
    vnode_t *con = NULL;
    if (vfs_lookup_path("/", "/dev/console", true, &con, NULL) < 0) return;
    for (int fd = 0; fd < 3; fd++) {
        file_t *f = file_alloc();
        if (!f) break;
        f->type = FILE_TYPE_VNODE;
        f->flags = (fd == 0) ? O_RDONLY : O_WRONLY;
        f->vn = con;
        vnode_ref(con);
        strcpy(f->path, "/dev/console");
        fdt->entries[fd].file = f;
        fdt->entries[fd].fd_flags = 0;
    }
    vnode_unref(con);
}

static void set_comm_from_path(proc_t *p, const char *path) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    strncpy(p->comm, base, sizeof(p->comm) - 1);
    p->comm[sizeof(p->comm) - 1] = '\0';
}

/* Parse #! shebang or .sh script and rewrite to interpreter + script */
static int prepare_script_exec(const char *path, const char *cwd,
                               char *const orig_argv[],
                               char *real_path, size_t real_cap,
                               char **new_argv, int max_argv) {
    vnode_t *vn = NULL;
    int rc = vfs_lookup_path(cwd, path, true, &vn, real_path);
    if (rc < 0) return rc;
    if (!S_ISREG(vn->mode)) { vnode_unref(vn); return -EACCES; }

    uint8_t hdr[128];
    memset(hdr, 0, sizeof(hdr));
    ssize_t n = vn->ops->read(vn, hdr, sizeof(hdr) - 1, 0);
    vnode_unref(vn);
    if (n < 2) return -ENOEXEC;

    /* ELF binary */
    if (n >= 4 && hdr[0] == 0x7f && hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F') {
        int i = 0;
        while (orig_argv && orig_argv[i] && i + 1 < max_argv) {
            new_argv[i] = orig_argv[i];
            i++;
        }
        new_argv[i] = NULL;
        return 0;
    }

    /* Script (#! shebang OR text .sh fallback) */
    static char interp_buf[MAX_PATH];
    static char arg_buf[128];
    interp_buf[0] = '\0';
    arg_buf[0] = '\0';

    if (hdr[0] == '#' && hdr[1] == '!') {
        char *p = (char *)hdr + 2;
        while (*p == ' ' || *p == '\t') p++;
        char *s = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
        size_t ilen = MIN((size_t)(p - s), sizeof(interp_buf) - 1);
        memcpy(interp_buf, s, ilen);
        interp_buf[ilen] = '\0';
        while (*p == ' ' || *p == '\t') p++;
        if (*p && *p != '\r' && *p != '\n') {
            char *as = p;
            while (*p && *p != '\r' && *p != '\n') p++;
            while (p > as && (p[-1] == ' ' || p[-1] == '\t')) p--;
            size_t alen = MIN((size_t)(p - as), sizeof(arg_buf) - 1);
            memcpy(arg_buf, as, alen);
            arg_buf[alen] = '\0';
        }
    }

    /* Map /bin/sh, /bin/bash, /busybox, /bin/busybox -> active busybox binary */
    const char *sh_bin = NULL;
    vnode_t *test_vn = NULL;
    if (interp_buf[0] && vfs_lookup_path(cwd, interp_buf, true, &test_vn, NULL) == 0) {
        vnode_unref(test_vn);
        sh_bin = interp_buf;
    } else {
        /* Resolve to /musl/busybox or /glibc/busybox depending on cwd */
        const char *preferred = (strncmp(cwd, "/glibc", 6) == 0) ? "/glibc/busybox" : "/musl/busybox";
        if (vfs_lookup_path("/", preferred, true, &test_vn, NULL) == 0) {
            vnode_unref(test_vn);
            sh_bin = preferred;
            if (!arg_buf[0]) strcpy(arg_buf, "sh");
        } else {
            return -ENOEXEC;
        }
    }

    int k = 0;
    new_argv[k++] = (char *)sh_bin;
    if (arg_buf[0] && k + 1 < max_argv) new_argv[k++] = arg_buf;
    if (k + 1 < max_argv) new_argv[k++] = real_path;
    for (int i = 1; orig_argv && orig_argv[i] && k + 1 < max_argv; i++) {
        new_argv[k++] = orig_argv[i];
    }
    new_argv[k] = NULL;
    strncpy(real_path, sh_bin, real_cap - 1);
    real_path[real_cap - 1] = '\0';
    return 1;
}

pid_t proc_spawn_kernel_exec(const char *path, const char *const argv[],
                             const char *const envp[], const char *cwd) {
    proc_t *p = proc_alloc();
    if (!p) return -ENOMEM;

    p->ppid = g_current ? g_current->pid : 1;
    strncpy(p->cwd, cwd ? cwd : "/", MAX_PATH - 1);
    p->fdt = fd_table_create();
    if (!p->fdt) { proc_reap(p); return -ENOMEM; }
    attach_stdio(p->fdt);

    p->mm = mm_create();
    if (!p->mm) { proc_reap(p); return -ENOMEM; }

    char real_path[MAX_PATH];
    char *new_argv[128];
    int rc = prepare_script_exec(path, p->cwd, (char *const *)argv, real_path, sizeof(real_path), new_argv, 128);
    if (rc < 0) { proc_reap(p); return rc; }

    elf_load_info_t info;
    rc = elf_load_binary(p->mm, real_path, p->cwd, new_argv, (char *const *)envp, &info);
    if (rc < 0) { proc_reap(p); return rc; }

    strncpy(p->exe_path, real_path, MAX_PATH - 1);
    set_comm_from_path(p, path);

    vaddr_t ktop = (vaddr_t)(uintptr_t)(p->kstack + KSTACK_SIZE);
    p->tf = (trapframe_t *)(ktop - 304);
    arch_init_user_tf(p->tf, info.entry, info.user_sp, ktop);

    p->ctx.ra = (uint64_t)(uintptr_t)proc_user_trampoline;
    p->ctx.sp = (uint64_t)(uintptr_t)p->tf;
    g_stats.execs_total++;
    sched_enqueue(p);
    return p->pid;
}

int64_t proc_clone(uint64_t flags, vaddr_t child_stack, vaddr_t ptid, vaddr_t tls, vaddr_t ctid) {
    proc_t *parent = g_current;
    if (!parent || !parent->mm || !parent->tf) return -EINVAL;

    proc_t *child = proc_alloc();
    if (!child) return -ENOMEM;

    if (flags & CLONE_THREAD) {
        child->tgid = parent->tgid;
        child->ppid = parent->ppid;
        child->exit_signal = 0;
    } else {
        child->tgid = child->pid;
        child->ppid = parent->pid;
        child->exit_signal = (int)(flags & 0xFF);
    }
    child->pgid = parent->pgid;
    child->sid  = parent->sid;
    child->umask = parent->umask;
    strcpy(child->cwd, parent->cwd);
    strcpy(child->exe_path, parent->exe_path);
    strcpy(child->comm, parent->comm);
    memcpy(child->sig_actions, parent->sig_actions, sizeof(parent->sig_actions));
    child->sig_mask = parent->sig_mask;
    memcpy(child->rlimits, parent->rlimits, sizeof(parent->rlimits));
    arch_fpu_save(parent->fpu_state);
    memcpy(child->fpu_state, parent->fpu_state, sizeof(child->fpu_state));

    if (flags & CLONE_VM) {
        child->mm = parent->mm;
        mm_ref(child->mm);
    } else {
        child->mm = mm_clone_cow(parent->mm);
        if (!child->mm) { proc_reap(child); return -ENOMEM; }
    }

    if (flags & CLONE_FILES) {
        child->fdt = parent->fdt;
        fd_table_ref(child->fdt);
    } else {
        child->fdt = fd_table_clone(parent->fdt);
        if (!child->fdt) { proc_reap(child); return -ENOMEM; }
    }

    vaddr_t ktop = (vaddr_t)(uintptr_t)(child->kstack + KSTACK_SIZE);
    child->tf = (trapframe_t *)(ktop - 304);
    memcpy(child->tf, parent->tf, sizeof(trapframe_t));
    child->tf->kernel_sp = ktop;
    tf_set_ret(child->tf, 0); /* Child returns 0 */
    if (child_stack) {
        tf_set_sp(child->tf, child_stack);
    }
    if (flags & CLONE_SETTLS) {
        tf_set_tp(child->tf, tls);
    }

    if (flags & CLONE_PARENT_SETTID && ptid) {
        int32_t tid = child->pid;
        copy_to_user(ptid, &tid, sizeof(tid));
    }
    if (flags & CLONE_CHILD_SETTID && ctid) {
        child->set_child_tid = ctid;
        /* Write into child's address space */
        paddr_t saved_pt = arch_pgtbl_current();
        arch_pgtbl_switch(child->mm->pgtbl_pa);
        if (mm_ensure_user_writable(child->mm, ctid, sizeof(int32_t)) == 0) {
            arch_user_access_begin();
            *(int32_t *)ctid = child->pid;
            arch_user_access_end();
        }
        arch_pgtbl_switch(saved_pt);
    }
    if (flags & CLONE_CHILD_CLEARTID) {
        child->clear_child_tid = ctid;
    }

    child->ctx.ra = (uint64_t)(uintptr_t)proc_user_trampoline;
    child->ctx.sp = (uint64_t)(uintptr_t)child->tf;

    /* Give child slight priority boost for fast fork+exec */
    child->io_boost = true;
    sched_enqueue(child);
    return child->pid;
}

int64_t proc_execve(const char *path, char *const argv[], char *const envp[]) {
    proc_t *p = g_current;
    if (!p) return -EINVAL;

    char real_path[MAX_PATH];
    char *new_argv[128];
    int rc = prepare_script_exec(path, p->cwd, argv, real_path, sizeof(real_path), new_argv, 128);
    if (rc < 0) return rc;

    mm_struct_t *new_mm = mm_create();
    if (!new_mm) return -ENOMEM;

    elf_load_info_t info;
    rc = elf_load_binary(new_mm, real_path, p->cwd, new_argv, envp, &info);
    if (rc < 0) {
        mm_destroy(new_mm);
        return rc;
    }

    mm_struct_t *old_mm = p->mm;
    p->mm = new_mm;
    arch_pgtbl_switch(new_mm->pgtbl_pa);
    if (old_mm) mm_unref(old_mm);

    fd_close_cloexec(p->fdt);
    strncpy(p->exe_path, real_path, MAX_PATH - 1);
    set_comm_from_path(p, path);

    /* Reset caught signal handlers to SIG_DFL on execve */
    for (int s = 1; s <= NSIG; s++) {
        if (p->sig_actions[s].sa_handler != SIG_IGN) {
            p->sig_actions[s].sa_handler = SIG_DFL;
        }
    }
    p->clear_child_tid = 0;
    memset(p->fpu_state, 0, sizeof(p->fpu_state));

    vaddr_t ktop = (vaddr_t)(uintptr_t)(p->kstack + KSTACK_SIZE);
    arch_init_user_tf(p->tf, info.entry, info.user_sp, ktop);
    g_stats.execs_total++;
    return 0;
}

void proc_exit(int exit_status, bool group_exit) {
    proc_t *p = g_current;
    if (!p) return;

    /* Clear child_tid and wake any futex waiter (pthread_join!) */
    if (p->clear_child_tid && p->mm) {
        int32_t zero = 0;
        copy_to_user(p->clear_child_tid, &zero, sizeof(zero));
        do_futex(p->clear_child_tid, 1 /* FUTEX_WAKE */, 1, 0, 0, 0);
        p->clear_child_tid = 0;
    }

    if (group_exit) {
        for (int i = 0; i < MAX_PROCS; i++) {
            proc_t *t = &g_procs[i];
            if (t != p && t->state != PROC_UNUSED && t->state != PROC_ZOMBIE && t->tgid == p->tgid) {
                t->exit_code = exit_status;
                t->state = PROC_ZOMBIE;
                if (t->mm) { mm_unref(t->mm); t->mm = NULL; }
                if (t->fdt) { fd_table_unref(t->fdt); t->fdt = NULL; }
            }
        }
    }

    /* Reparent any living children to PID 1 */
    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i].state != PROC_UNUSED && g_procs[i].ppid == p->pid) {
            g_procs[i].ppid = 1;
        }
    }

    /* Release resources early to reclaim memory before parent wait4 */
    if (p->fdt) { fd_table_unref(p->fdt); p->fdt = NULL; }
    mm_struct_t *mm = p->mm;
    p->mm = NULL;
    if (mm) {
        arch_pgtbl_switch(0);
        mm_unref(mm);
    }

    p->exit_code = exit_status;
    p->state = PROC_ZOMBIE;

    proc_t *parent = proc_find(p->ppid);
    if (parent) {
        if (p->exit_signal > 0) {
            proc_send_signal(parent, p->exit_signal);
        }
        sched_wake(parent);
    }
    /* Non-leader thread with no parent waiting: reap directly? Wait4 may reap or keep zombie */
    sched_yield();
    for (;;) {}
}

int64_t proc_wait4(pid_t pid, vaddr_t status_uptr, int options, vaddr_t rusage_uptr) {
    proc_t *cur = g_current;
    if (!cur) return -ECHILD;

    for (;;) {
        bool has_child = false;
        for (int i = 0; i < MAX_PROCS; i++) {
            proc_t *c = &g_procs[i];
            if (c->state == PROC_UNUSED) continue;
            if (c->ppid != cur->pid) continue;
            if (pid > 0 && c->pid != pid) continue;
            if (pid == 0 && c->pgid != cur->pgid) continue;
            if (pid < -1 && c->pgid != -pid) continue;

            has_child = true;
            if (c->state == PROC_ZOMBIE) {
                pid_t cpid = c->pid;
                int status = c->exit_code;
                if (status_uptr) {
                    if (cur->mm) {
                        copy_to_user(status_uptr, &status, sizeof(status));
                    } else {
                        *(int *)(uintptr_t)status_uptr = status;
                    }
                }
                if (rusage_uptr && cur->mm) {
                    struct rusage ru;
                    memset(&ru, 0, sizeof(ru));
                    ru.ru_utime.tv_sec  = (int64_t)(c->utime_ns / 1000000000ULL);
                    ru.ru_utime.tv_usec = (int64_t)((c->utime_ns % 1000000000ULL) / 1000ULL);
                    ru.ru_stime.tv_sec  = (int64_t)(c->stime_ns / 1000000000ULL);
                    ru.ru_stime.tv_usec = (int64_t)((c->stime_ns % 1000000000ULL) / 1000ULL);
                    copy_to_user(rusage_uptr, &ru, sizeof(ru));
                }
                proc_reap(c);
                return cpid;
            }
        }
        if (!has_child) return -ECHILD;
        if (options & 1 /* WNOHANG */) return 0;
        if (cur->mm && (cur->sig_pending & ~cur->sig_mask)) {
            /* Only interrupt if signal has non-ignored handler */
            uint64_t pend = cur->sig_pending & ~cur->sig_mask;
            for (int s = 1; s <= NSIG; s++) {
                if ((pend & (1ULL << (s - 1))) && s != SIGCHLD) {
                    return -EINTR;
                }
            }
        }
        sched_sleep(cur, 10000000ULL); /* 10ms fallback wakeup */
    }
}

void proc_kill_all_except(pid_t keep_pid) {
    for (int i = 0; i < MAX_PROCS; i++) {
        proc_t *p = &g_procs[i];
        if (p->state != PROC_UNUSED && p->pid != keep_pid) {
            proc_reap(p);
        }
    }
}

/* ==================== POSIX Signals ==================== */

int proc_send_signal(proc_t *p, int sig) {
    if (!p || sig < 1 || sig > NSIG) return -EINVAL;
    if (p->state == PROC_UNUSED || p->state == PROC_ZOMBIE) return -ESRCH;
    p->sig_pending |= (1ULL << (sig - 1));
    if (p->state == PROC_SLEEPING) {
        p->wait_chan = NULL;
        p->sleep_until_ns = 0;
        sched_enqueue(p);
    }
    return 0;
}

typedef struct sig_frame {
    uint64_t    magic;
    uint64_t    saved_mask;
    trapframe_t saved_tf;
    uint32_t    trampoline[4]; /* rt_sigreturn syscall instructions */
} sig_frame_t;

#define SIGFRAME_MAGIC 0x516F52614D452026ULL

void proc_check_signals(trapframe_t *tf) {
    proc_t *p = g_current;
    if (!p || !p->mm) return;

    uint64_t deliverable = p->sig_pending & ~p->sig_mask;
    if (!deliverable) return;

    for (int sig = 1; sig <= NSIG; sig++) {
        uint64_t bit = 1ULL << (sig - 1);
        if (!(deliverable & bit)) continue;
        p->sig_pending &= ~bit;

        if (sig == SIGKILL) {
            proc_exit(sig, true);
            return;
        }

        ksigaction_t *act = &p->sig_actions[sig];
        if (act->sa_handler == SIG_IGN) continue;
        if (act->sa_handler == SIG_DFL) {
            /* Default ignore for SIGCHLD, SIGCONT */
            if (sig == SIGCHLD || sig == SIGCONT) continue;
            /* Default terminate */
            proc_exit(sig, true);
            return;
        }

        /* Deliver to user handler: push sig_frame_t onto user stack */
        vaddr_t usp = ALIGN_DOWN(tf_get_sp(tf) - sizeof(sig_frame_t) - 16, 16);
        sig_frame_t sf;
        memset(&sf, 0, sizeof(sf));
        sf.magic = SIGFRAME_MAGIC;
        sf.saved_mask = p->sig_mask;
        sf.saved_tf = *tf;

        /* Architecture-specific rt_sigreturn (nr = 139) trampoline */
#if defined(ARCH_RISCV64)
        /* addi a7, zero, 139 (0x08b00893); ecall (0x00000073) */
        sf.trampoline[0] = 0x08b00893U;
        sf.trampoline[1] = 0x00000073U;
#elif defined(ARCH_LOONGARCH64)
        /* ori $a7($r11), $zero, 139 (0x03822c0b); syscall 0 (0x002b0000) */
        sf.trampoline[0] = 0x03822c0bU;
        sf.trampoline[1] = 0x002b0000U;
#endif
        if (copy_to_user(usp, &sf, sizeof(sf)) < 0) {
            proc_exit(SIGSEGV, true);
            return;
        }

        vaddr_t tramp_va = usp + offsetof(sig_frame_t, trampoline);
        p->sig_mask |= act->sa_mask;
        if (!(act->sa_flags & SA_NODEFER)) p->sig_mask |= bit;
        if (act->sa_flags & SA_RESETHAND) act->sa_handler = SIG_DFL;

        tf_set_sp(tf, usp);
        tf_set_ra(tf, (act->sa_restorer) ? act->sa_restorer : tramp_va);
        tf_set_arg(tf, 0, (uint64_t)sig);
        tf_set_arg(tf, 1, 0);
        tf_set_arg(tf, 2, usp);
        tf_set_pc(tf, act->sa_handler);
        arch_icache_flush();
        return;
    }
}

int64_t proc_sigreturn(trapframe_t *tf) {
    proc_t *p = g_current;
    if (!p || !p->mm) return -EINVAL;
    vaddr_t usp = tf_get_sp(tf);
    sig_frame_t sf;
    if (copy_from_user(&sf, usp, sizeof(sf)) < 0 || sf.magic != SIGFRAME_MAGIC) {
        return -EFAULT;
    }
    p->sig_mask = sf.saved_mask;
    uint64_t ksp = tf->kernel_sp;
    *tf = sf.saved_tf;
    tf->kernel_sp = ksp;
    return (int64_t)tf_get_ret(tf);
}

/* ==================== Futex ==================== */

#define FUTEX_WAIT            0
#define FUTEX_WAKE            1
#define FUTEX_REQUEUE         3
#define FUTEX_CMP_REQUEUE     4
#define FUTEX_WAIT_BITSET     9
#define FUTEX_WAKE_BITSET     10
#define FUTEX_CMD_MASK        (~(128 | 256))

static void *futex_chan(mm_struct_t *mm, vaddr_t uaddr) {
    pte_t *pte = arch_mmu_walk(mm->pgtbl_pa, PAGE_ALIGN_DOWN(uaddr), false);
    if (pte && arch_pte_is_valid(*pte)) {
        paddr_t pa = arch_pte_to_pa(*pte) | (uaddr & (PAGE_SIZE - 1));
        return (void *)(uintptr_t)(pa | 1ULL);
    }
    return (void *)(uintptr_t)uaddr;
}

int64_t do_futex(vaddr_t uaddr, int op, uint32_t val, vaddr_t timeout_or_val2,
                 vaddr_t uaddr2, uint32_t val3) {
    proc_t *p = g_current;
    if (!p || !p->mm) return -EINVAL;
    int cmd = op & FUTEX_CMD_MASK;

    if (cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET) {
        uint32_t cur = 0;
        if (copy_from_user(&cur, uaddr, sizeof(cur)) < 0) return -EFAULT;
        if (cur != val) return -EAGAIN;

        uint64_t timeout_ns = 0;
        if (timeout_or_val2) {
            struct timespec ts;
            if (copy_from_user(&ts, timeout_or_val2, sizeof(ts)) < 0) return -EFAULT;
            if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL) return -EINVAL;
            uint64_t t = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
            if (cmd == FUTEX_WAIT_BITSET) {
                uint64_t now = arch_time_ns();
                timeout_ns = (t > now) ? (t - now) : 1;
            } else {
                timeout_ns = t ? t : 1;
            }
        }
        void *ch = futex_chan(p->mm, uaddr);
        uint64_t start = arch_time_ns();
        sched_sleep(ch, timeout_ns);
        if (timeout_ns && arch_time_ns() >= start + timeout_ns) {
            return -ETIMEDOUT;
        }
        return 0;
    }

    if (cmd == FUTEX_WAKE || cmd == FUTEX_WAKE_BITSET) {
        void *ch = futex_chan(p->mm, uaddr);
        int max_w = (int)val;
        if (max_w <= 0) return 0;
        int woken = 0;
        for (int i = 0; i < MAX_PROCS && woken < max_w; i++) {
            proc_t *t = &g_procs[i];
            if (t->state == PROC_SLEEPING && t->wait_chan == ch) {
                t->wait_chan = NULL;
                t->sleep_until_ns = 0;
                t->io_boost = true;
                sched_enqueue(t);
                woken++;
            }
        }
        return woken;
    }

    if (cmd == FUTEX_REQUEUE || cmd == FUTEX_CMP_REQUEUE) {
        if (cmd == FUTEX_CMP_REQUEUE) {
            uint32_t cur = 0;
            if (copy_from_user(&cur, uaddr, sizeof(cur)) < 0) return -EFAULT;
            if (cur != val3) return -EAGAIN;
        }
        void *ch1 = futex_chan(p->mm, uaddr);
        void *ch2 = futex_chan(p->mm, uaddr2);
        int woken = 0;
        int requeued = 0;
        int max_wake = (int)val;
        int max_req  = (int)timeout_or_val2;
        for (int i = 0; i < MAX_PROCS; i++) {
            proc_t *t = &g_procs[i];
            if (t->state == PROC_SLEEPING && t->wait_chan == ch1) {
                if (woken < max_wake) {
                    t->wait_chan = NULL;
                    t->sleep_until_ns = 0;
                    sched_enqueue(t);
                    woken++;
                } else if (requeued < max_req) {
                    t->wait_chan = ch2;
                    requeued++;
                }
            }
        }
        return woken + requeued;
    }

    return -ENOSYS;
}
