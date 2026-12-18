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
        p->rlimits[i].rlim_cur = 1ULL << 40; /* RLIM_INFINITY-equivalent default */
        p->rlimits[i].rlim_max = 1ULL << 40;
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

static void proc_reap(proc_t *p);

proc_t *proc_alloc(void) {
    /* First reap any exited detached/non-leader threads (ppid == 0 && ZOMBIE) */
    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i].state == PROC_ZOMBIE && g_procs[i].ppid == 0 && &g_procs[i] != g_current) {
            proc_reap(&g_procs[i]);
        }
    }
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

/* Strip trailing whitespace and parse shebang */

/* Parse #! shebang or .sh script and rewrite to interpreter + script */
static int prepare_script_exec(const char *path, const char *cwd,
                               char *const orig_argv[],
                               char *real_path, size_t real_cap,
                               char **new_argv, int max_argv) {
    /* Also ensure /bin/busybox and /bin/sh resolve seamlessly in execve */
    vnode_t *vn = NULL;
    int rc = vfs_lookup_path(cwd, path, true, &vn, real_path);
    if (rc < 0 && (strcmp(path, "/bin/sh") == 0 || strcmp(path, "/bin/busybox") == 0 ||
                   strcmp(path, "/busybox") == 0 || strcmp(path, "/bin/ash") == 0 ||
                   strcmp(path, "/bin/bash") == 0)) {
        const char *bb = (strncmp(cwd, "/glibc", 6) == 0) ? "/glibc/busybox" : "/musl/busybox";
        rc = vfs_lookup_path("/", bb, true, &vn, real_path);
    }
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
    char *interp_buf = (char *)kzalloc(MAX_PATH);
    char *arg_buf    = (char *)kzalloc(128);
    if (!interp_buf || !arg_buf) {
        if (interp_buf) kfree(interp_buf);
        if (arg_buf) kfree(arg_buf);
        return -ENOMEM;
    }

    if (hdr[0] == '#' && hdr[1] == '!') {
        char *p = (char *)hdr + 2;
        while (*p == ' ' || *p == '\t') p++;
        char *s = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
        size_t ilen = MIN((size_t)(p - s), MAX_PATH - 1);
        memcpy(interp_buf, s, ilen);
        interp_buf[ilen] = '\0';
        while (*p == ' ' || *p == '\t') p++;
        if (*p && *p != '\r' && *p != '\n') {
            char *as = p;
            while (*p && *p != '\r' && *p != '\n') p++;
            while (p > as && (p[-1] == ' ' || p[-1] == '\t')) p--;
            size_t alen = MIN((size_t)(p - as), 127ULL);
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
        const char *preferred = (strncmp(cwd, "/glibc", 6) == 0) ? "/glibc/busybox" : "/musl/busybox";
        if (vfs_lookup_path("/", preferred, true, &test_vn, NULL) == 0) {
            vnode_unref(test_vn);
            sh_bin = preferred;
            if (!arg_buf[0]) strcpy(arg_buf, "sh");
        } else {
            kfree(interp_buf);
            kfree(arg_buf);
            return -ENOEXEC;
        }
    }

    /* Preserve original script path in a separate heap string so overwriting real_path won't clobber new_argv! */
    char *script_arg = kstrdup(real_path);
    char *interp_arg = kstrdup(sh_bin);
    char *opt_arg    = arg_buf[0] ? kstrdup(arg_buf) : NULL;
    kfree(interp_buf);
    kfree(arg_buf);

    int k = 0;
    new_argv[k++] = interp_arg;
    if (opt_arg && k + 1 < max_argv) new_argv[k++] = opt_arg;
    if (k + 1 < max_argv) new_argv[k++] = script_arg;
    for (int i = 1; orig_argv && orig_argv[i] && k + 1 < max_argv; i++) {
        new_argv[k++] = orig_argv[i];
    }
    new_argv[k] = NULL;
    strncpy(real_path, interp_arg, real_cap - 1);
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
    int script_rc = prepare_script_exec(path, p->cwd, (char *const *)argv, real_path, sizeof(real_path), new_argv, 128);
    if (script_rc < 0) { proc_reap(p); return script_rc; }

    elf_load_info_t info;
    int rc = elf_load_binary(p->mm, real_path, p->cwd, new_argv, (char *const *)envp, &info);
    if (script_rc == 1) {
        int lim = (new_argv[1] && new_argv[2] && (!argv || new_argv[1] != argv[1])) ? 3 : 2;
        for (int i = 0; i < lim && new_argv[i]; i++) kfree(new_argv[i]);
    }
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
    /* On LoongArch64 Linux (NO CONFIG_CLONE_BACKWARDS), SYS_clone order is:
     * (flags, newsp, parent_tidptr, child_tidptr, tls) — tls is a4, ctid is a3!
     * On RISC-V64 Linux (CONFIG_CLONE_BACKWARDS), SYS_clone order is:
     * (flags, newsp, parent_tidptr, tls, child_tidptr) — tls is a3, ctid is a4! */
#if defined(ARCH_LOONGARCH64)
    {
        vaddr_t tmp_tls = ctid;
        ctid = tls;
        tls  = tmp_tls;
    }
#endif
    if (flags & CLONE_SETTLS) {
        tf_set_tp(child->tf, tls);
    }

    if (flags & CLONE_PARENT_SETTID && ptid) {
        int32_t tid = child->pid;
        copy_to_user(ptid, &tid, sizeof(tid));
    }
    if (flags & CLONE_CHILD_SETTID && ctid) {
        child->set_child_tid = ctid;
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
    int script_rc = prepare_script_exec(path, p->cwd, argv, real_path, sizeof(real_path), new_argv, 128);
    if (script_rc < 0) return script_rc;

    mm_struct_t *new_mm = mm_create();
    if (!new_mm) return -ENOMEM;

    elf_load_info_t info;
    int rc = elf_load_binary(new_mm, real_path, p->cwd, new_argv, envp, &info);
    if (script_rc == 1) {
        int lim = (new_argv[1] && new_argv[2] && (!argv || new_argv[1] != argv[1])) ? 3 : 2;
        for (int i = 0; i < lim && new_argv[i]; i++) kfree(new_argv[i]);
    }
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
    p->robust_list_head = 0;
    p->robust_list_len = 0;
    memset(p->fpu_state, 0, sizeof(p->fpu_state));

    vaddr_t ktop = (vaddr_t)(uintptr_t)(p->kstack + KSTACK_SIZE);
    arch_init_user_tf(p->tf, info.entry, info.user_sp, ktop);
    g_stats.execs_total++;
    return 0;
}

#define FUTEX_WAITERS    0x80000000U
#define FUTEX_OWNER_DIED 0x40000000U
#define FUTEX_TID_MASK   0x3FFFFFFFU

struct robust_list_head_u {
    uint64_t list_next;
    int64_t  futex_offset;
    uint64_t list_op_pending;
};

static void handle_futex_death(proc_t *p, vaddr_t uaddr) {
    uint32_t uval = 0;
    if (copy_from_user(&uval, uaddr, sizeof(uval)) < 0) return;
    if ((uval & FUTEX_TID_MASK) == (uint32_t)p->pid) {
        uint32_t nval = (uval & FUTEX_WAITERS) | FUTEX_OWNER_DIED;
        if (copy_to_user(uaddr, &nval, sizeof(nval)) == 0) {
            do_futex(uaddr, 1 /* FUTEX_WAKE */, 1, 0, 0, 0);
        }
    }
}

static void exit_robust_list(proc_t *p) {
    if (!p || !p->mm || !p->robust_list_head) return;
    vaddr_t head_va = p->robust_list_head;
    p->robust_list_head = 0;

    struct robust_list_head_u head;
    if (copy_from_user(&head, head_va, sizeof(head)) < 0) return;

    vaddr_t pending = head.list_op_pending & ~1ULL;
    vaddr_t entry   = head.list_next & ~1ULL;
    int limit = 2048;

    while (entry && entry != head_va && limit-- > 0) {
        uint64_t next_raw = 0;
        if (copy_from_user(&next_raw, entry, sizeof(next_raw)) < 0) break;
        if (entry != pending) {
            handle_futex_death(p, (vaddr_t)((int64_t)entry + head.futex_offset));
        }
        entry = next_raw & ~1ULL;
    }
    if (pending) {
        handle_futex_death(p, (vaddr_t)((int64_t)pending + head.futex_offset));
    }
}

void proc_exit(int exit_status, bool group_exit) {
    proc_t *p = g_current;
    if (!p) return;

    /* Release held robust futexes and mark FUTEX_OWNER_DIED (EOWNERDEAD) */
    exit_robust_list(p);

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
                t->ppid = 0;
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
    bool is_non_leader_thread = (p->pid != p->tgid);
    if (is_non_leader_thread) {
        /* Threads created with CLONE_THREAD are not waited on via wait4(); auto-reap! */
        p->state = PROC_ZOMBIE;
        p->ppid = 0; /* Mark for immediate reaping by scheduler/proc_alloc */
    } else {
        p->state = PROC_ZOMBIE;
        proc_t *parent = proc_find(p->ppid);
        if (parent) {
            if (p->exit_signal > 0) {
                proc_send_signal(parent, p->exit_signal);
            }
            sched_wake(parent);
        }
    }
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
            uint64_t pend = cur->sig_pending & ~cur->sig_mask;
            for (int s = 1; s <= NSIG; s++) {
                if ((pend & (1ULL << (s - 1))) && s != SIGCHLD) {
                    return -EINTR;
                }
            }
        }
        if (cur->sig_pending & (1ULL << (SIGKILL - 1))) {
            return -EINTR;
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

int proc_send_signal_ex(proc_t *p, int sig, int32_t si_code, pid_t sender_pid) {
    if (!p || sig < 1 || sig > NSIG) return -EINVAL;
    if (p->state == PROC_UNUSED || p->state == PROC_ZOMBIE) return -ESRCH;
    p->sig_pending |= (1ULL << (sig - 1));
    p->sig_code[sig] = si_code;
    p->sig_pid[sig]  = sender_pid;
    p->sig_addr[sig] = 0;
    if (p->state == PROC_SLEEPING) {
        p->wait_chan = NULL;
        p->sleep_until_ns = 0;
        sched_enqueue(p);
    }
    return 0;
}

int proc_send_signal_addr(proc_t *p, int sig, int32_t si_code, uint64_t addr) {
    if (!p || sig < 1 || sig > NSIG) return -EINVAL;
    if (p->state == PROC_UNUSED || p->state == PROC_ZOMBIE) return -ESRCH;
    p->sig_pending |= (1ULL << (sig - 1));
    p->sig_code[sig] = si_code;
    p->sig_pid[sig]  = 0;
    p->sig_addr[sig] = addr;
    if (p->state == PROC_SLEEPING) {
        p->wait_chan = NULL;
        p->sleep_until_ns = 0;
        sched_enqueue(p);
    }
    return 0;
}

int proc_send_signal(proc_t *p, int sig) {
    pid_t spid = g_current ? g_current->tgid : 0;
    return proc_send_signal_ex(p, sig, SI_USER, spid);
}

/* Exact Linux ABI siginfo_t (128 bytes) */
typedef struct linux_siginfo {
    int32_t  si_signo;   /* +0 */
    int32_t  si_errno;   /* +4 */
    int32_t  si_code;    /* +8 */
    int32_t  _pad0;      /* +12 */
    union {
        struct {
            int32_t  si_pid; /* +16 */
            uint32_t si_uid; /* +20 */
        };
        uint64_t si_addr;    /* +16 (fault address for SIGSEGV/SIGBUS/SIGILL/SIGFPE/SIGTRAP) */
    };
    uint8_t  _pad1[104]; /* +24..127 */
} linux_siginfo_t;

/* Exact Linux ABI ucontext_t for RISC-V64 and LoongArch64.
 * uc_mcontext starts at offset 176 (0xb0), so inside rt_sigframe (info[128] + uc)
 * uc_mcontext is at sp + 304 — matching libgcc_s _Unwind_ForcedUnwind fallback! */
typedef struct linux_ucontext {
    uint64_t uc_flags;         /* +0 */
    uint64_t uc_link;          /* +8 */
    uint64_t uc_stack_sp;      /* +16 */
    int32_t  uc_stack_flags;   /* +24 */
    uint32_t _stack_pad;       /* +28 */
    uint64_t uc_stack_size;    /* +32 */
    uint64_t uc_sigmask[16];   /* +40..167 (128 bytes) */
    uint64_t _mcontext_pad;    /* +168..175 (aligns mcontext to 176) */
#if defined(ARCH_RISCV64)
    uint64_t mc_gregs[32];     /* +176..431: [0]=pc, [1]=ra, [2]=sp, ..., [31]=t6 */
    uint8_t  mc_fstate[528];   /* +432..959 -> total 960 bytes */
#elif defined(ARCH_LOONGARCH64)
    uint64_t mc_pc;            /* +176 */
    uint64_t mc_gregs[32];     /* +184..439: [0]=zero, [1]=ra, [2]=tp, [3]=sp, ... */
    uint32_t mc_flags;         /* +440 */
    uint32_t _mc_pad;          /* +444 -> total 448 bytes */
#endif
} linux_ucontext_t;

/* Linux rt_sigframe layout at sp (info @ +0, uc @ +128) followed by kernel metadata & trampoline */
typedef struct sig_frame {
    linux_siginfo_t  info;          /* +0 (128 bytes) */
    linux_ucontext_t uc;            /* +128 (960B on RV64, 448B on LA64) */
    uint32_t         trampoline[4]; /* 16-byte aligned rt_sigreturn stub */
    uint64_t         magic;
    trapframe_t      saved_tf;
} sig_frame_t;

_Static_assert(sizeof(linux_siginfo_t) == 128, "siginfo_t must be 128 bytes");
_Static_assert(offsetof(sig_frame_t, uc) == 128, "rt_sigframe uc offset must be 128");
#if defined(ARCH_RISCV64)
_Static_assert(offsetof(sig_frame_t, uc.mc_gregs) == 304, "RV64 uc_mcontext must be at sp+304");
#elif defined(ARCH_LOONGARCH64)
_Static_assert(offsetof(sig_frame_t, uc.mc_pc) == 304, "LA64 mc_pc must be at sp+304");
_Static_assert(offsetof(sig_frame_t, uc.mc_gregs) == 312, "LA64 mc_gregs must be at sp+312");
#endif

#define SIGFRAME_MAGIC 0x516F52614D452026ULL

void proc_check_signals(trapframe_t *tf) {
    proc_t *p = g_current;
    if (!p || !p->mm) return;

    /* Check if SIGSEGV/SIGILL/SIGBUS is ignored or masked: kill immediately to prevent infinite fault loop */
    uint64_t sync_fatal = p->sig_pending & ((1ULL << (SIGSEGV - 1)) | (1ULL << (SIGILL - 1)) | (1ULL << (SIGBUS - 1)));
    uint64_t deliverable = (p->sig_pending & ~p->sig_mask) | (p->sig_pending & (1ULL << (SIGKILL - 1))) | sync_fatal;
    if (!deliverable) return;

    for (int sig = 1; sig <= NSIG; sig++) {
        uint64_t bit = 1ULL << (sig - 1);
        if (!(deliverable & bit)) continue;
        p->sig_pending &= ~bit;
        int32_t  scode = p->sig_code[sig];
        pid_t    spid  = p->sig_pid[sig];
        uint64_t saddr = p->sig_addr[sig];
        p->sig_code[sig] = 0;
        p->sig_pid[sig]  = 0;
        p->sig_addr[sig] = 0;

        if (sig == SIGKILL) {
            proc_exit(sig, true);
            return;
        }

        ksigaction_t *act = &p->sig_actions[sig];
        if ((sig == SIGSEGV || sig == SIGILL || sig == SIGBUS) &&
            (act->sa_handler == SIG_DFL || act->sa_handler == SIG_IGN || (p->sig_mask & bit))) {
            proc_exit(sig, true);
            return;
        }
        if (act->sa_handler == SIG_IGN) continue;
        if (act->sa_handler == SIG_DFL) {
            /* Default ignore for SIGCHLD, SIGCONT */
            if (sig == SIGCHLD || sig == SIGCONT) continue;
            /* Default terminate */
            proc_exit(sig, true);
            return;
        }

        /* Deliver to user handler: push exact Linux rt_sigframe onto user stack */
        vaddr_t usp = ALIGN_DOWN(tf_get_sp(tf) - sizeof(sig_frame_t) - 16, 16);
        sig_frame_t sf;
        memset(&sf, 0, sizeof(sf));
        sf.info.si_signo = sig;
        sf.info.si_errno = 0;
        sf.info.si_code  = scode;
        if (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE || sig == SIGTRAP) {
            sf.info.si_addr = saddr;
        } else {
            sf.info.si_pid   = spid;
            sf.info.si_uid   = 0;
        }
        sf.uc.uc_sigmask[0] = p->sig_mask;
        sf.magic    = SIGFRAME_MAGIC;
        sf.saved_tf = *tf;
#if defined(ARCH_RISCV64)
        sf.uc.mc_gregs[0] = tf->sepc;
        for (int r = 1; r < 32; r++) sf.uc.mc_gregs[r] = tf->regs[r];
        /* addi a7, zero, 139 (0x08b00893); ecall (0x00000073) */
        sf.trampoline[0] = 0x08b00893U;
        sf.trampoline[1] = 0x00000073U;
#elif defined(ARCH_LOONGARCH64)
        sf.uc.mc_pc = tf->era;
        for (int r = 0; r < 32; r++) sf.uc.mc_gregs[r] = tf->regs[r];
        /* ori $a7($r11), $zero, 139 (0x03822c0b); syscall 0 (0x002b0000) */
        sf.trampoline[0] = 0x03822c0bU;
        sf.trampoline[1] = 0x002b0000U;
#endif
        if (copy_to_user(usp, &sf, sizeof(sf)) < 0) {
            proc_exit(SIGSEGV, true);
            return;
        }

        vaddr_t tramp_va = usp + offsetof(sig_frame_t, trampoline);
        for (vaddr_t pg = PAGE_ALIGN_DOWN(tramp_va); pg <= PAGE_ALIGN_DOWN(tramp_va + 8); pg += PAGE_SIZE) {
            pte_t *pte = arch_mmu_walk(p->mm->pgtbl_pa, pg, false);
            if (pte && arch_pte_is_valid(*pte)) {
                *pte = arch_make_pte(arch_pte_to_pa(*pte), arch_pte_to_flags(*pte) | PTE_FLAG_X);
                arch_tlb_flush_va(pg);
            }
        }
        p->sig_mask |= act->sa_mask;
        if (!(act->sa_flags & SA_NODEFER)) p->sig_mask |= bit;
        if (act->sa_flags & SA_RESETHAND) act->sa_handler = SIG_DFL;

        tf_set_sp(tf, usp);
        tf_set_ra(tf, tramp_va);
        tf_set_arg(tf, 0, (uint64_t)sig);
        tf_set_arg(tf, 1, usp + offsetof(sig_frame_t, info));
        tf_set_arg(tf, 2, usp + offsetof(sig_frame_t, uc));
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
    p->sig_mask = sf.uc.uc_sigmask[0] & ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
    uint64_t ksp = tf->kernel_sp;
    *tf = sf.saved_tf;
    tf->kernel_sp = ksp;
    /* Restore full mcontext so handler/unwinder modifications to PC & GPRs take effect */
#if defined(ARCH_RISCV64)
    tf->sepc = sf.uc.mc_gregs[0];
    for (int r = 1; r < 32; r++) tf->regs[r] = sf.uc.mc_gregs[r];
#elif defined(ARCH_LOONGARCH64)
    tf->era = sf.uc.mc_pc;
    for (int r = 1; r < 32; r++) tf->regs[r] = sf.uc.mc_gregs[r];
#endif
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
                bool is_rt = ((op & 256) != 0) || (t > 1000000000000000000ULL);
                uint64_t now = is_rt
                    ? (arch_rtc_epoch_sec() * 1000000000ULL + (arch_time_ns() % 1000000000ULL))
                    : arch_time_ns();
                timeout_ns = (t > now) ? (t - now) : 1;
            } else {
                timeout_ns = t ? t : 1;
            }
        }
        if (p->sig_pending & ((1ULL << (SIGKILL - 1)) | ~p->sig_mask)) return -EINTR;
        void *ch = futex_chan(p->mm, uaddr);
        uint64_t start = arch_time_ns();
        sched_sleep(ch, timeout_ns);
        /* Check if a SIGKILL arrived while sleeping */
        if (p->sig_pending & (1ULL << (SIGKILL - 1))) {
            proc_exit(SIGKILL, true);
            return -EINTR;
        }
        if (p->sig_pending & ((1ULL << (SIGKILL - 1)) | ~p->sig_mask)) return -EINTR;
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
