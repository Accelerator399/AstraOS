#include "proc.h"
#include "elf.h"
#include "fs.h"
#include "mm.h"
#include "blk.h"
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
uint32_t g_pid_max = 32768;
pid_t g_next_pid = 1;
static pid_t g_pid_highwater = 0;
static int   g_alloc_hint = 0;
#define PID_CACHE_SIZE 2048
static proc_t *g_pid_cache[PID_CACHE_SIZE];

/* 2-level bitmaps over g_procs[MAX_PROCS] to eliminate O(MAX_PROCS) ~5.7 MB cache scans */
#define PROC_BM_WORDS (MAX_PROCS / 64)
_Static_assert((MAX_PROCS % 64) == 0 && PROC_BM_WORDS <= 64, "MAX_PROCS bitmap geometry");
static uint64_t g_proc_used_bm[PROC_BM_WORDS];
static uint64_t g_proc_used_sm = 0;
static uint64_t g_detached_bm[PROC_BM_WORDS];
static uint64_t g_detached_sm = 0;

/* 64-slot kernel stack freelist slab for fast fork/pthread_create/exit recycling */
#define KSTACK_SLAB_CAP 64
static paddr_t g_kstack_slab[KSTACK_SLAB_CAP];
static int     g_kstack_slab_cnt = 0;

static inline void proc_used_set(int idx) {
    int w = idx >> 6;
    g_proc_used_bm[w] |= (1ULL << (idx & 63));
    g_proc_used_sm |= (1ULL << w);
}

static inline void proc_used_clear(int idx) {
    int w = idx >> 6;
    g_proc_used_bm[w] &= ~(1ULL << (idx & 63));
    if (!g_proc_used_bm[w]) g_proc_used_sm &= ~(1ULL << w);
}

static inline void detached_set(int idx) {
    int w = idx >> 6;
    g_detached_bm[w] |= (1ULL << (idx & 63));
    g_detached_sm |= (1ULL << w);
}

static inline void detached_clear(int idx) {
    int w = idx >> 6;
    g_detached_bm[w] &= ~(1ULL << (idx & 63));
    if (!g_detached_bm[w]) g_detached_sm &= ~(1ULL << w);
}

static inline paddr_t kstack_alloc_pa(void) {
    if (g_kstack_slab_cnt > 0) {
        return g_kstack_slab[--g_kstack_slab_cnt];
    }
    return pmm_alloc_pages(KSTACK_SIZE >> PAGE_SHIFT);
}

static inline void kstack_free_pa(paddr_t pa) {
    if (g_kstack_slab_cnt < KSTACK_SLAB_CAP && pmm_free_pages_count() > 4096) {
        g_kstack_slab[g_kstack_slab_cnt++] = pa;
        return;
    }
    pmm_free_pages(pa, KSTACK_SIZE >> PAGE_SHIFT);
}

static inline void pid_cache_set(proc_t *p) {
    if (p && p->pid > 0) g_pid_cache[(uint32_t)p->pid & (PID_CACHE_SIZE - 1U)] = p;
}

static inline void pid_cache_clear(pid_t pid, proc_t *p) {
    if (pid > 0) {
        uint32_t h = (uint32_t)pid & (PID_CACHE_SIZE - 1U);
        if (g_pid_cache[h] == p) g_pid_cache[h] = NULL;
    }
}

static bool pid_in_use(pid_t cand) {
    if (cand > g_pid_highwater) return false;
    uint64_t sm = g_proc_used_sm;
    while (sm) {
        int w = astra_ctz64(sm);
        sm &= sm - 1;
        uint64_t m = g_proc_used_bm[w];
        while (m) {
            int b = astra_ctz64(m);
            m &= m - 1;
            proc_t *p = &g_procs[(w << 6) + b];
            if (p->state == PROC_UNUSED) continue;
            if (p->pid == cand || p->tgid == cand ||
                p->pgid == cand || p->sid == cand) {
                return true;
            }
        }
    }
    return false;
}

static pid_t alloc_pid(void) {
    if (g_next_pid == 1 && !pid_in_use(1)) {
        g_next_pid = 2;
        if (1 > g_pid_highwater) g_pid_highwater = 1;
        return 1;
    }
    uint32_t limit = (g_pid_max > 300U && g_pid_max <= 4194304U) ? g_pid_max : 32768U;
    uint32_t cand = (uint32_t)g_next_pid;
    if (cand < 2U || cand >= limit) cand = 2U;
    for (uint32_t tries = 0; tries < limit; tries++) {
        if (!pid_in_use((pid_t)cand)) {
            uint32_t next = cand + 1U;
            if (next >= limit) next = 2U;
            g_next_pid = (pid_t)next;
            if ((pid_t)cand > g_pid_highwater) g_pid_highwater = (pid_t)cand;
            return (pid_t)cand;
        }
        cand++;
        if (cand >= limit) cand = 2U;
    }
    return -1;
}

/* Trampoline entry for newly forked/spawned user tasks */
static void proc_user_trampoline(void) {
    proc_t *p = g_current;
    ASSERT(p != NULL && p->tf != NULL);
    if (p->mm && p->mm->pgtbl_pa != arch_pgtbl_current()) {
        arch_pgtbl_switch(p->mm->pgtbl_pa);
    }
    trapframe_t *tf = p->tf;
    arch_fpu_activate(p);
    p->tf = NULL;
    arch_return_to_user(tf);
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

_Static_assert(offsetof(proc_t, sig_dirty) == 55 &&
               offsetof(proc_t, mm) == 56 &&
               offsetof(proc_t, sig_actions) == 80 &&
               offsetof(proc_t, rlimits) == 1672,
               "proc_t asm offsets");

static uint64_t g_next_proc_gen = 1;

void proc_init(void) {
    memset(g_procs, 0, sizeof(g_procs));
    memset(g_pid_cache, 0, sizeof(g_pid_cache));
    memset(g_proc_used_bm, 0, sizeof(g_proc_used_bm));
    memset(g_detached_bm, 0, sizeof(g_detached_bm));
    g_proc_used_sm = 0;
    g_detached_sm = 0;
    g_kstack_slab_cnt = 0;
    g_next_pid = 1;
    g_pid_highwater = 0;
    g_alloc_hint = 0;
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
    if (pid <= 0) return NULL;
    proc_t *cached = g_pid_cache[(uint32_t)pid & (PID_CACHE_SIZE - 1U)];
    if (cached && cached->state != PROC_UNUSED && cached->pid == pid) {
        return cached;
    }
    uint64_t sm = g_proc_used_sm;
    while (sm) {
        int w = astra_ctz64(sm);
        sm &= sm - 1;
        uint64_t m = g_proc_used_bm[w];
        while (m) {
            int b = astra_ctz64(m);
            m &= m - 1;
            proc_t *p = &g_procs[(w << 6) + b];
            if (p->state != PROC_UNUSED && p->pid == pid) {
                pid_cache_set(p);
                return p;
            }
        }
    }
    return NULL;
}

static void proc_reap(proc_t *p);

static proc_t *proc_alloc_raw(bool for_clone) {
    /* First reap any exited detached/non-leader threads (ppid == 0 && ZOMBIE) */
    if (g_detached_sm) {
        uint64_t sm = g_detached_sm;
        while (sm) {
            int w = astra_ctz64(sm);
            sm &= sm - 1;
            uint64_t m = g_detached_bm[w];
            while (m) {
                int b = astra_ctz64(m);
                m &= m - 1;
                int idx = (w << 6) + b;
                proc_t *z = &g_procs[idx];
                if (z != g_current) {
                    if (z->state == PROC_ZOMBIE && z->ppid == 0) {
                        proc_reap(z);
                    } else {
                        detached_clear(idx);
                    }
                }
            }
        }
    }
    int start_w = g_alloc_hint >> 6;
    for (int step_w = 0; step_w < PROC_BM_WORDS; step_w++) {
        int w = start_w + step_w;
        if (w >= PROC_BM_WORDS) w -= PROC_BM_WORDS;
        uint64_t avail = ~g_proc_used_bm[w];
        if (!avail) continue;
        int b = astra_ctz64(avail);
        int i = (w << 6) + b;
        g_alloc_hint = (i + 1) % MAX_PROCS;
        proc_t *p = &g_procs[i];
        if (for_clone) {
            uint8_t old_sig_dirty = p->sig_dirty;
            memset(p, 0, offsetof(proc_t, sig_actions));
            p->sig_dirty = old_sig_dirty;
            memset(&p->fast_pipe, 0, offsetof(proc_t, cwd) - offsetof(proc_t, fast_pipe));
            p->cwd_vn = NULL;
            p->cwd_mflags = 0;
            p->cwd_cache_gen = 0;
            memset(&p->kstack, 0, offsetof(proc_t, fpu_state) - offsetof(proc_t, kstack));
            memset(&p->clear_child_tid, 0, offsetof(proc_t, wait_chans) - offsetof(proc_t, clear_child_tid));
            memset(&p->sleep_seq, 0, offsetof(proc_t, groups) - offsetof(proc_t, sleep_seq));
            memset(&p->cap_effective, 0, offsetof(proc_t, sig_code) - offsetof(proc_t, cap_effective));
            memset(&p->itimer_interval_ns, 0, offsetof(proc_t, ptrace_siginfo) - offsetof(proc_t, itimer_interval_ns));
            p->fpu_used = false;
            p->fast_wait_slot = NULL;
            p->fast_wait_chan = NULL;
        } else {
            memset(p, 0, sizeof(*p));
        }
        p->proc_idx = (uint16_t)i;
        proc_used_set(i);
        paddr_t kspa = kstack_alloc_pa();
        if (!kspa) {
            proc_used_clear(i);
            return NULL;
        }
        p->kstack = (uint8_t *)pa_to_va(kspa);
        if (!for_clone) {
            memset(p->kstack + KSTACK_SIZE - 1024, 0, 1024);
        }
        pid_t new_pid = alloc_pid();
        if (new_pid < 0) {
            kstack_free_pa(kspa);
            p->kstack = NULL;
            proc_used_clear(i);
            return NULL;
        }
        p->pid = new_pid;
        pid_cache_set(p);
        p->proc_gen = g_next_proc_gen++;
        p->has_ctty = true;
        p->cap_effective   = 0x1FFFFFFFFFFULL;
        p->cap_permitted   = 0x1FFFFFFFFFFULL;
        p->cap_inheritable = 0;
        p->cap_bset        = 0x1FFFFFFFFFFULL;
        p->tgid = p->pid;
        p->pgid = p->pid;
        p->sid  = p->pid;
        p->fs_id      = (uint32_t)p->pid;
        p->sighand_id = (uint32_t)p->pid;
        p->sysvsem_id = (uint32_t)p->pid;
        p->io_id      = (uint32_t)p->pid;
        p->sched_group = p->pid;
        p->exit_signal = SIGCHLD;
        p->umask = 0022;
        p->weight = 1024;
        p->slice_ns = SCHED_DEFAULT_SLICE_NS;
        p->timer_slack_ns = 50000ULL;
        p->dumpable = 1;
        p->sas_ss_flags = SS_DISABLE;
        if (!for_clone) {
            strcpy(p->cwd, "/");
            init_default_rlimits(p);
        }
        g_stats.procs_created++;
        return p;
    }
    return NULL;
}

proc_t *proc_alloc(void) {
    return proc_alloc_raw(false);
}

static void proc_reap(proc_t *p) {
    if (!p || p == g_current) return;
    int idx = (int)(p - g_procs);
    pid_t old_pid  = p->pid;
    pid_t old_tgid = p->tgid;
    bool was_irq = arch_irq_enabled();
    arch_disable_irq();
    arch_fpu_drop(p);
    pid_cache_clear(old_pid, p);
    p->state = PROC_UNUSED;
    p->pid = 0;
    proc_used_clear(idx);
    detached_clear(idx);
    g_alloc_hint = idx;
    p->wait_chan = NULL;
    p->wait_chan_cnt = 0;
    p->sleep_until_ns = 0;
    p->itimer_expire_ns[0] = 0;
    p->itimer_expire_ns[1] = 0;
    p->itimer_expire_ns[2] = 0;
    p->itimer_interval_ns[0] = 0;
    p->itimer_interval_ns[1] = 0;
    p->itimer_interval_ns[2] = 0;
    sched_sync_proc(p);
    if (was_irq) arch_enable_irq();

    if (old_pid > 0 && old_pid == old_tgid) {
        flock_release_pid(old_tgid);
        ipc_proc_exit(old_tgid);
    }
    if (p->mm)  { mm_unref(p->mm); p->mm = NULL; }
    if (p->fdt) { fd_table_unref(p->fdt); p->fdt = NULL; }
    if (p->cwd_vn) { vnode_t *cv = p->cwd_vn; p->cwd_vn = NULL; p->cwd_cache_gen = 0; vnode_unref(cv); }
    if (p->kstack) {
        kstack_free_pa(va_to_pa(p->kstack));
        p->kstack = NULL;
    }
}

void proc_invalidate_cwd_caches(void) {
    uint64_t sm = g_proc_used_sm;
    while (sm) {
        int w = astra_ctz64(sm);
        sm &= sm - 1;
        uint64_t m = g_proc_used_bm[w];
        while (m) {
            int b = astra_ctz64(m);
            m &= m - 1;
            proc_t *p = &g_procs[(w << 6) + b];
            if (p->cwd_vn) {
                vnode_t *cv = p->cwd_vn;
                p->cwd_vn = NULL;
                p->cwd_cache_gen = 0;
                vnode_unref(cv);
            }
        }
    }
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
        fdt_vnode_mask_set(fdt, fd, f);
        if (fd >= fdt->max_fd) fdt->max_fd = fd + 1;
        if (fd == fdt->first_free_fd) fdt->first_free_fd = fd + 1;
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
    if (g_current && g_current->mm && (vfs_path_mount_flags(real_path) & MS_NOEXEC)) {
        vnode_unref(vn);
        return -EACCES;
    }

    uint8_t hdr[128];
    memset(hdr, 0, sizeof(hdr));
    ssize_t n = vn->ops->read(vn, hdr, sizeof(hdr) - 1, 0);
    bool is_shebang = (n >= 2 && hdr[0] == '#' && hdr[1] == '!');

    if (g_current && g_current->mm) {
        bool ok = false;
        if (g_current->fsuid == 0) {
            /* Root requires at least one execute bit, except root-owned #! scripts
             * (official disk images package /musl/basic/run-all.sh as 0644). */
            ok = ((vn->mode & 0111) != 0) || (is_shebang && vn->uid == 0);
        } else if (vn->uid == g_current->fsuid) {
            ok = ((vn->mode & 0100) != 0);
        } else {
            bool in_grp = (vn->gid == g_current->fsgid);
            for (int gi = 0; !in_grp && gi < g_current->ngroups; gi++) {
                if (g_current->groups[gi] == vn->gid) in_grp = true;
            }
            ok = in_grp ? ((vn->mode & 0010) != 0) : ((vn->mode & 0001) != 0);
        }
        if (!ok) {
            vnode_unref(vn);
            return -EACCES;
        }
    }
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
        /* Busybox does not ship a "bash" applet; rewrite bash -> sh */
        if (i > 0 && strstr(real_path, "busybox")) {
            const char *a0 = new_argv[0];
            const char *base = strrchr(a0, '/');
            base = base ? (base + 1) : a0;
            if (strcmp(base, "bash") == 0) {
                new_argv[0] = (char *)"sh";
            }
        }
        return 0;
    }

    /* Script (#! shebang, or printable ASCII .sh text script without shebang) */
    bool is_sh_text = false;
    if (!is_shebang) {
        size_t rlen = strlen(real_path);
        if (rlen >= 3 && strcmp(real_path + rlen - 3, ".sh") == 0) {
            is_sh_text = true;
            for (ssize_t bi = 0; bi < n; bi++) {
                uint8_t c = hdr[bi];
                if (c == 0 || (c < 0x20 && c != '\t' && c != '\n' && c != '\r')) {
                    is_sh_text = false;
                    break;
                }
            }
        }
    }
    if (!is_shebang && !is_sh_text && g_current && g_current->mm) {
        return -ENOEXEC;
    }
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

    /* Map /bin/bash -> /bin/sh (busybox provides sh/ash, not bash) */
    if (strcmp(interp_buf, "/bin/bash") == 0 || strcmp(interp_buf, "/usr/bin/bash") == 0) {
        strcpy(interp_buf, "/bin/sh");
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
    int alloc_cnt = k;
    for (int i = 1; orig_argv && orig_argv[i] && k + 1 < max_argv; i++) {
        new_argv[k++] = orig_argv[i];
    }
    new_argv[k] = NULL;
    strncpy(real_path, interp_arg, real_cap - 1);
    real_path[real_cap - 1] = '\0';
    return alloc_cnt;
}

pid_t proc_spawn_kernel_exec(const char *path, const char *const argv[],
                             const char *const envp[], const char *cwd) {
    proc_t *p = proc_alloc();
    if (!p) return -ENOMEM;

    p->ppid = g_current ? g_current->pid : 1;
    if (g_current) g_current->has_children = true;
    strncpy(p->cwd, cwd ? cwd : "/", MAX_PATH - 1);
    p->cwd_mount_id = vfs_path_mount_id(p->cwd);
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
    p->has_execed = true;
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

    proc_t *child = proc_alloc_raw(true);
    if (!child) return -ENOMEM;

    if (flags & CLONE_THREAD) {
        child->tgid = parent->tgid;
        child->ppid = parent->ppid;
        child->exit_signal = 0;
        parent->has_threads = true;
        child->has_threads = true;
        if (parent->pid != parent->tgid) {
            proc_t *leader = proc_find(parent->tgid);
            if (leader) leader->has_threads = true;
        }
    } else {
        child->tgid = child->pid;
        child->ppid = ((flags & CLONE_PARENT) && parent->pid != 1) ? parent->ppid : parent->pid;
        child->exit_signal = (int)(flags & 0xFF);
        if (child->ppid == parent->pid) {
            parent->has_children = true;
        } else {
            proc_t *rp = proc_find(child->ppid);
            if (rp) rp->has_children = true;
        }
    }
    child->pgid = parent->pgid;
    child->sid  = parent->sid;
    child->fs_id      = (flags & CLONE_FS)      ? parent->fs_id      : (uint32_t)child->pid;
    child->sighand_id = (flags & CLONE_SIGHAND) ? parent->sighand_id : (uint32_t)child->pid;
    child->sysvsem_id = (flags & CLONE_SYSVSEM) ? parent->sysvsem_id : (uint32_t)child->pid;
    child->io_id      = (flags & CLONE_IO)      ? parent->io_id      : (uint32_t)child->pid;
    child->sched_group = parent->sched_group;
    child->umask = parent->umask;
    child->uid   = parent->uid;
    child->euid  = parent->euid;
    child->suid  = parent->suid;
    child->fsuid = parent->fsuid;
    child->gid   = parent->gid;
    child->egid  = parent->egid;
    child->sgid  = parent->sgid;
    child->fsgid = parent->fsgid;
    child->ngroups = parent->ngroups;
    if (__builtin_expect(parent->ngroups > 0, 0)) {
        size_t ng = (size_t)parent->ngroups;
        size_t max_ng = sizeof(child->groups) / sizeof(child->groups[0]);
        if (ng > max_ng) ng = max_ng;
        memcpy(child->groups, parent->groups, ng * sizeof(child->groups[0]));
    }
    child->cap_effective   = parent->cap_effective;
    child->cap_permitted   = parent->cap_permitted;
    child->cap_inheritable = parent->cap_inheritable;
    child->cap_bset        = parent->cap_bset;
    child->has_ctty        = parent->has_ctty;
    child->has_execed      = false;
    child->personality = parent->personality;
    child->oom_score_adj = parent->oom_score_adj;
    child->timer_slack_ns = parent->timer_slack_ns;
    child->dumpable = parent->dumpable;
    child->no_new_privs = parent->no_new_privs;
    child->sas_ss_sp = parent->sas_ss_sp;
    child->sas_ss_size = parent->sas_ss_size;
    child->sas_ss_flags = parent->sas_ss_flags;
    if (!(flags & CLONE_THREAD) && (parent->sched_flags & 1ULL /* SCHED_FLAG_RESET_ON_FORK */)) {
        child->sched_policy = 0;
        child->sched_priority = 0;
        child->sched_flags = 0;
        child->nice = (parent->nice < 0) ? 0 : parent->nice;
    } else {
        child->sched_policy = parent->sched_policy;
        child->sched_priority = parent->sched_priority;
        child->sched_flags = parent->sched_flags;
        child->sched_runtime = parent->sched_runtime;
        child->sched_deadline = parent->sched_deadline;
        child->sched_period = parent->sched_period;
        child->nice = parent->nice;
    }
    strcpy(child->cwd, parent->cwd);
    child->cwd_mount_id = parent->cwd_mount_id;
    strcpy(child->exe_path, parent->exe_path);
    strcpy(child->comm, parent->comm);
    if (__builtin_expect(parent->sig_dirty != 0, 0)) {
        memcpy(child->sig_actions, parent->sig_actions, sizeof(parent->sig_actions));
        child->sig_dirty = 1;
    } else {
        if (__builtin_expect(child->sig_dirty != 0, 0)) {
            memset(child->sig_actions, 0, sizeof(child->sig_actions));
        }
        child->sig_dirty = 0;
    }
    child->sig_mask = parent->sig_mask;
    memcpy(child->rlimits, parent->rlimits, sizeof(parent->rlimits));
    child->fpu_used = parent->fpu_used;
    if (__builtin_expect(parent->fpu_used, 0)) {
        arch_fpu_flush(parent);
        memcpy(child->fpu_state, parent->fpu_state, sizeof(child->fpu_state));
    }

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
        if (__builtin_expect((ptid & 3ULL) == 0 && ptid >= PAGE_SIZE && ptid <= USER_VA_MAX - 4 &&
                             arch_uaccess_write_u32((void *)ptid, (uint32_t)tid) == 0, 1)) {
        } else {
            copy_to_user(ptid, &tid, sizeof(tid));
        }
    }
    if (flags & CLONE_CHILD_SETTID && ctid) {
        child->set_child_tid = ctid;
        int32_t tid = child->pid;
        if (child->mm == parent->mm) {
            if (__builtin_expect((ctid & 3ULL) == 0 && ctid >= PAGE_SIZE && ctid <= USER_VA_MAX - 4 &&
                                 arch_uaccess_write_u32((void *)ctid, (uint32_t)tid) == 0, 1)) {
            } else {
                copy_to_user(ctid, &tid, sizeof(tid));
            }
        } else if ((ctid & 4095ULL) <= 4092ULL) {
            if (mm_ensure_user_writable(child->mm, ctid, sizeof(int32_t)) == 0) {
                pte_t *pte = arch_mmu_walk(child->mm->pgtbl_pa, ctid, false);
                if (pte && arch_pte_is_valid(*pte)) {
                    uint8_t *dst = (uint8_t *)pa_to_va(arch_pte_to_pa(*pte)) + (ctid & 4095ULL);
                    memcpy(dst, &tid, sizeof(tid));
                }
            }
        } else {
            paddr_t saved_pt = arch_pgtbl_current();
            arch_pgtbl_switch(child->mm->pgtbl_pa);
            if (mm_ensure_user_writable(child->mm, ctid, sizeof(int32_t)) == 0) {
                arch_user_access_begin();
                *(int32_t *)ctid = tid;
                arch_user_access_end();
            }
            arch_pgtbl_switch(saved_pt);
        }
    }
    if (flags & CLONE_CHILD_CLEARTID) {
        child->clear_child_tid = ctid;
    }

    child->ctx.ra = (uint64_t)(uintptr_t)proc_user_trampoline;
    child->ctx.sp = (uint64_t)(uintptr_t)child->tf;

    /* Give child slight priority boost for fast fork+exec */
    pid_t cpid = child->pid;
    bool is_vfork = (flags & CLONE_VFORK) != 0;
    if (is_vfork) {
        child->vfork_parent = parent->pid;
    }
    child->vruntime = parent->vruntime;
    child->io_boost = true;
    if (!is_vfork) {
        /* Child runs first on both fork() and thread clone() so short-lived workers exit
         * and recycle kstacks/VMAs immediately without piling up live tasks. */
        parent->io_boost = false;
        parent->need_resched = true;
    }
    sched_enqueue(child);
    if (is_vfork) {
        while (child->pid == cpid &&
               child->state != PROC_UNUSED &&
               child->state != PROC_ZOMBIE &&
               child->vfork_parent == parent->pid) {
            sched_sleep(&child->vfork_parent, 10000000ULL);
        }
    }
    return cpid;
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
    if (script_rc > 0) {
        for (int i = 0; i < script_rc && new_argv[i]; i++) kfree(new_argv[i]);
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
    p->has_execed = true;
    set_comm_from_path(p, path);
    p->sched_group = p->pid;
    sched_sync_proc(p);

    /* Reset caught signal handlers to SIG_DFL on execve */
    if (__builtin_expect(p->sig_dirty != 0, 0)) {
        bool any_ign = false;
        for (int s = 1; s <= NSIG; s++) {
            if (p->sig_actions[s].sa_handler == SIG_IGN) {
                any_ign = true;
            } else if (p->sig_actions[s].sa_handler != SIG_DFL) {
                p->sig_actions[s].sa_handler = SIG_DFL;
            }
        }
        p->sig_dirty = any_ign ? 1 : 0;
    }
    p->clear_child_tid = 0;
    p->robust_list_head = 0;
    p->robust_list_len = 0;
    p->sas_ss_sp = 0;
    p->sas_ss_size = 0;
    p->sas_ss_flags = SS_DISABLE;
    posix_timers_cleanup_tgid(p->tgid);
    arch_fpu_drop(p);
    if (p->fpu_used) {
        memset(p->fpu_state, 0, sizeof(p->fpu_state));
        p->fpu_used = false;
    }

    if (p->vfork_parent) {
        p->vfork_parent = 0;
        sched_wake(&p->vfork_parent);
    }

    vaddr_t ktop = (vaddr_t)(uintptr_t)(p->kstack + KSTACK_SIZE);
    arch_init_user_tf(p->tf, info.entry, info.user_sp, ktop);
    g_stats.execs_total++;
    if (p->tracer_pid > 0) {
        if (p->ptrace_opts & 0x10U /* PTRACE_O_TRACEEXEC */) {
            p->ptrace_eventmsg = (uint64_t)p->pid;
            memset(&p->ptrace_siginfo, 0, sizeof(p->ptrace_siginfo));
            p->ptrace_siginfo.si_signo = SIGTRAP;
            p->ptrace_siginfo.si_code  = SIGTRAP | (4 << 8);
            p->ptrace_siginfo.si_pid   = p->pid;
            p->stop_sig      = SIGTRAP | (4 << 8); /* PTRACE_EVENT_EXEC */
            p->stop_reported = false;
            p->cont_pending  = false;
            p->state         = PROC_STOPPED;
            sched_sync_proc(p);
            proc_t *tr = proc_find(p->tracer_pid);
            if (tr) {
                sched_wake(tr);
                proc_send_signal_ex(tr, SIGCHLD, 4 /* CLD_TRAPPED */, p->pid);
            }
            sched_stop();
        } else {
            proc_send_signal_ex(p, SIGTRAP, 0, p->pid);
        }
    }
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

    if (p->tracer_pid > 0 && (p->ptrace_opts & 0x40U /* PTRACE_O_TRACEEXIT */) &&
        p->state != PROC_ZOMBIE) {
        p->ptrace_opts &= ~0x40U;
        p->ptrace_eventmsg = (uint64_t)exit_status;
        memset(&p->ptrace_siginfo, 0, sizeof(p->ptrace_siginfo));
        p->ptrace_siginfo.si_signo = SIGTRAP;
        p->ptrace_siginfo.si_code  = SIGTRAP | (6 << 8);
        p->ptrace_siginfo.si_pid   = p->pid;
        p->stop_sig      = SIGTRAP | (6 << 8); /* PTRACE_EVENT_EXIT */
        p->stop_reported = false;
        p->cont_pending  = false;
        p->state         = PROC_STOPPED;
        sched_sync_proc(p);
        proc_t *tr = proc_find(p->tracer_pid);
        if (tr) {
            sched_wake(tr);
            proc_send_signal_ex(tr, SIGCHLD, 4 /* CLD_TRAPPED */, p->pid);
        }
        sched_stop();
    }

    /* Release held robust futexes and mark FUTEX_OWNER_DIED (EOWNERDEAD) */
    exit_robust_list(p);

    /* Clear child_tid and wake any futex waiter (pthread_join!) */
    if (p->clear_child_tid && p->mm) {
        vaddr_t ctid = p->clear_child_tid;
        if (__builtin_expect((ctid & 3ULL) == 0 && ctid >= PAGE_SIZE && ctid <= USER_VA_MAX - 4 &&
                             arch_uaccess_write_u32((void *)ctid, 0U) == 0, 1)) {
        } else {
            int32_t zero = 0;
            copy_to_user(ctid, &zero, sizeof(zero));
        }
        if (fast_sys_futex(p, ctid, 1 /* FUTEX_WAKE */, 1, 0) == FAST_SYSCALL_FALLBACK) {
            do_futex(ctid, 1 /* FUTEX_WAKE */, 1, 0, 0, 0);
        }
        p->clear_child_tid = 0;
    }

    if (group_exit && p->has_threads) {
        uint64_t sm = g_proc_used_sm;
        while (sm) {
            int w = astra_ctz64(sm);
            sm &= sm - 1;
            uint64_t m = g_proc_used_bm[w];
            while (m) {
                int b = astra_ctz64(m);
                m &= m - 1;
                int idx = (w << 6) + b;
                proc_t *t = &g_procs[idx];
                if (t != p && t->state != PROC_UNUSED && t->state != PROC_ZOMBIE && t->tgid == p->tgid) {
                    arch_fpu_drop(t);
                    t->exit_code = exit_status;
                    t->state = PROC_ZOMBIE;
                    /* Only auto-reap non-leader sibling threads; keep leader's ppid so parent can waitpid() it! */
                    if (t->pid != t->tgid) {
                        t->ppid = 0;
                        detached_set(idx);
                    }
                    sched_sync_proc(t);
                    if (t->mm) { mm_unref(t->mm); t->mm = NULL; }
                    if (t->fdt) { fd_table_unref(t->fdt); t->fdt = NULL; }
                    if (t->vfork_parent) {
                        t->vfork_parent = 0;
                        sched_wake(&t->vfork_parent);
                    }
                }
            }
        }
    }

    /* Detach any tracees traced by this exiting process */
    if (p->has_tracees) {
        uint64_t sm = g_proc_used_sm;
        while (sm) {
            int w = astra_ctz64(sm);
            sm &= sm - 1;
            uint64_t m = g_proc_used_bm[w];
            while (m) {
                int b = astra_ctz64(m);
                m &= m - 1;
                proc_t *t = &g_procs[(w << 6) + b];
                if (t->state == PROC_UNUSED || t->tracer_pid != p->pid) continue;
                uint32_t opts = t->ptrace_opts;
                t->tracer_pid = 0;
                t->ptrace_opts = 0;
                t->ptrace_syscall_stop = false;
                t->ptrace_in_syscall = false;
                t->ptrace_resume_sig = 0;
                if (opts & (1U << 20) /* PTRACE_O_EXITKILL */) {
                    if (t->state != PROC_ZOMBIE) proc_send_signal(t, SIGKILL);
                } else if (t->state == PROC_STOPPED) {
                    t->stop_sig = 0;
                    t->stop_reported = false;
                    sched_enqueue(t);
                }
            }
        }
    }

    /* Reparent any living children to nearest subreaper ancestor (or PID 1) */
    if (p->has_children) {
        pid_t reaper_pid = 1;
        {
            pid_t cur_ppid = p->ppid;
            for (int hop = 0; hop < 64 && cur_ppid > 1; hop++) {
                proc_t *anc = proc_find(cur_ppid);
                if (!anc || anc->state == PROC_ZOMBIE) break;
                if (anc->is_subreaper) {
                    reaper_pid = anc->pid;
                    break;
                }
                cur_ppid = anc->ppid;
            }
        }
        bool wake_reaper = false;
        bool moved_any = false;
        uint64_t sm = g_proc_used_sm;
        while (sm) {
            int w = astra_ctz64(sm);
            sm &= sm - 1;
            uint64_t m = g_proc_used_bm[w];
            while (m) {
                int b = astra_ctz64(m);
                m &= m - 1;
                proc_t *ch = &g_procs[(w << 6) + b];
                if (ch->state != PROC_UNUSED && ch->ppid == p->pid) {
                    if (ch->state != PROC_ZOMBIE && ch->pdeath_sig > 0) {
                        proc_send_signal(ch, ch->pdeath_sig);
                    }
                    ch->ppid = reaper_pid;
                    moved_any = true;
                    if (ch->state == PROC_ZOMBIE) wake_reaper = true;
                }
            }
        }
        if (moved_any) {
            proc_t *reaper = proc_find(reaper_pid);
            if (reaper) {
                reaper->has_children = true;
                if (wake_reaper) sched_wake(reaper);
            }
        }
    }

    /* Release POSIX advisory file locks, timers, and SysV SEM_UNDO when the process exits */
    if (group_exit || p->pid == p->tgid) {
        flock_release_pid(p->tgid);
        ipc_proc_exit(p->tgid);
        posix_timers_cleanup_tgid(p->tgid);
    }

    /* Release resources early to reclaim memory before parent wait4 */
    arch_fpu_drop(p);
    if (p->cwd_vn) { vnode_t *cv = p->cwd_vn; p->cwd_vn = NULL; p->cwd_cache_gen = 0; vnode_unref(cv); }
    if (p->fdt) { fd_table_unref(p->fdt); p->fdt = NULL; }
    mm_struct_t *mm = p->mm;
    p->mm = NULL;
    if (mm) {
        /* Keep active page table when sibling threads still share mm to avoid redundant TLB/ASID switches */
        if (mm->refcount <= 1) {
            arch_pgtbl_switch(0);
        }
        mm_unref(mm);
    }

    p->exit_code = exit_status;
    bool is_non_leader_thread = (p->pid != p->tgid);
    if (is_non_leader_thread) {
        /* Threads created with CLONE_THREAD are not waited on via wait4(); auto-reap! */
        p->state = PROC_ZOMBIE;
        p->ppid = 0; /* Mark for immediate reaping by scheduler/proc_alloc */
        detached_set((int)(p - g_procs));
        sched_sync_proc(p);
        /* Only need to notify leader's parent if the leader itself is already a zombie */
        proc_t *leader = proc_find(p->tgid);
        if (leader && leader->state == PROC_ZOMBIE && leader->ppid > 0) {
            bool any_other_live = false;
            if (!group_exit && p->has_threads) {
                uint64_t sm = g_proc_used_sm;
                while (sm && !any_other_live) {
                    int w = astra_ctz64(sm);
                    sm &= sm - 1;
                    uint64_t m = g_proc_used_bm[w];
                    while (m) {
                        int b = astra_ctz64(m);
                        m &= m - 1;
                        proc_t *t = &g_procs[(w << 6) + b];
                        if (t != p && t->state != PROC_UNUSED && t->state != PROC_ZOMBIE && t->tgid == p->tgid) {
                            any_other_live = true;
                            break;
                        }
                    }
                }
            }
            if (group_exit || !any_other_live) {
                if (group_exit) leader->exit_code = exit_status;
                pidfd_wake_all();
                proc_t *parent = proc_find(leader->ppid);
                if (parent) {
                    if (leader->exit_signal > 0) {
                        proc_send_signal(parent, leader->exit_signal);
                    }
                    sched_wake(parent);
                }
            }
        }
    } else {
        p->state = PROC_ZOMBIE;
        sched_sync_proc(p);
        bool any_other_live = false;
        if (!group_exit && p->has_threads) {
            uint64_t sm = g_proc_used_sm;
            while (sm && !any_other_live) {
                int w = astra_ctz64(sm);
                sm &= sm - 1;
                uint64_t m = g_proc_used_bm[w];
                while (m) {
                    int b = astra_ctz64(m);
                    m &= m - 1;
                    proc_t *t = &g_procs[(w << 6) + b];
                    if (t != p && t->state != PROC_UNUSED && t->state != PROC_ZOMBIE && t->tgid == p->tgid) {
                        any_other_live = true;
                        break;
                    }
                }
            }
        }
        if (!any_other_live) {
            pidfd_wake_all();
            proc_t *parent = proc_find(p->ppid);
            if (parent) {
                if (p->exit_signal > 0) {
                    proc_send_signal(parent, p->exit_signal);
                }
                sched_wake(parent);
            }
            if (p->tracer_pid > 0 && p->tracer_pid != p->ppid) {
                proc_t *tr = proc_find(p->tracer_pid);
                if (tr) {
                    proc_send_signal_ex(tr, SIGCHLD, 1 /* CLD_EXITED */, p->pid);
                    sched_wake(tr);
                }
            }
        }
    }
    if (p->vfork_parent) {
        p->vfork_parent = 0;
        sched_wake(&p->vfork_parent);
    }
    sched_preempt();
    for (;;) {}
}

int64_t proc_wait4(pid_t pid, vaddr_t status_uptr, int options, vaddr_t rusage_uptr) {
    proc_t *cur = g_current;
    if (!cur) return -ECHILD;
    if (options & ~(1 | 2 | 8 | 0x20000000 | 0x40000000 | 0x80000000)) return -EINVAL;
    if (pid == (-2147483647 - 1)) return -ESRCH;

    for (;;) {
        bool has_child = false;
        uint64_t sm = g_proc_used_sm;
        int only_idx = -1;
        if (pid > 0) {
            proc_t *target = proc_find(pid);
            if (!target) {
                sm = 0;
            } else {
                only_idx = (int)(target - g_procs);
                sm = 1ULL << (only_idx >> 6);
            }
        }
        while (sm) {
            int w = astra_ctz64(sm);
            sm &= sm - 1;
            uint64_t m = (only_idx >= 0) ? (1ULL << (only_idx & 63)) : g_proc_used_bm[w];
            while (m) {
                int b = astra_ctz64(m);
                m &= m - 1;
                proc_t *c = &g_procs[(w << 6) + b];
                if (c->state == PROC_UNUSED) continue;
                bool is_traced = (c->tracer_pid == cur->pid);
                if (c->pid != c->tgid && !is_traced && !(options & 0x40000000 /* __WALL */)) continue;
                if (c->ppid != cur->pid && !is_traced) continue;
                if (pid > 0 && c->pid != pid) continue;
                if (pid == 0 && c->pgid != cur->pgid) continue;
                if (pid < -1 && c->pgid != -pid) continue;

                has_child = true;
                if (c->state == PROC_ZOMBIE) {
                    bool thread_alive = false;
                    if (c->pid == c->tgid && c->has_threads) {
                        uint64_t tsm = g_proc_used_sm;
                        while (tsm && !thread_alive) {
                            int tw = astra_ctz64(tsm);
                            tsm &= tsm - 1;
                            uint64_t tm = g_proc_used_bm[tw];
                            while (tm) {
                                int tb = astra_ctz64(tm);
                                tm &= tm - 1;
                                proc_t *t = &g_procs[(tw << 6) + tb];
                                if (t != c && t->state != PROC_UNUSED && t->state != PROC_ZOMBIE && t->tgid == c->tgid) {
                                    thread_alive = true;
                                    break;
                                }
                            }
                        }
                    }
                    if (thread_alive) continue;
                    /* If traced by someone else, let tracer observe exit before real parent reaps */
                    if (!is_traced && c->tracer_pid > 0 && c->tracer_pid != cur->pid) continue;
                    pid_t cpid = c->pid;
                    int status = c->exit_code;
                    if (status_uptr) {
                        if (cur->mm) {
                            if (copy_to_user(status_uptr, &status, sizeof(status)) < 0) return -EFAULT;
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
                        if (copy_to_user(rusage_uptr, &ru, sizeof(ru)) < 0) return -EFAULT;
                    }
                    if (is_traced && c->ppid != cur->pid) {
                        c->tracer_pid = 0;
                        proc_t *rpar = proc_find(c->ppid);
                        if (rpar) sched_wake(rpar);
                    } else {
                        proc_reap(c);
                    }
                    return cpid;
                }
                if (((options & 2 /* WUNTRACED */) || is_traced) &&
                    (c->state == PROC_STOPPED || (is_traced && !c->mm && c->stop_sig != 0)) &&
                    !c->stop_reported) {
                    pid_t cpid = c->pid;
                    int status = (c->stop_sig << 8) | 0x7F;
                    if (status_uptr) {
                        if (cur->mm) {
                            if (copy_to_user(status_uptr, &status, sizeof(status)) < 0) return -EFAULT;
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
                        if (copy_to_user(rusage_uptr, &ru, sizeof(ru)) < 0) return -EFAULT;
                    }
                    c->stop_reported = true;
                    return cpid;
                }
                if ((options & 8 /* WCONTINUED */) && c->cont_pending) {
                    pid_t cpid = c->pid;
                    int status = 0xFFFF;
                    if (status_uptr) {
                        if (cur->mm) {
                            if (copy_to_user(status_uptr, &status, sizeof(status)) < 0) return -EFAULT;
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
                        if (copy_to_user(rusage_uptr, &ru, sizeof(ru)) < 0) return -EFAULT;
                    }
                    c->cont_pending = false;
                    return cpid;
                }
            }
        }
        if (!has_child) return -ECHILD;
        if (options & 1 /* WNOHANG */) return 0;
        if (cur->mm && proc_has_deliverable_signal(cur)) {
            return -ERESTARTSYS;
        }
        sched_sleep(cur, 0); /* Pure event-driven wait; woken by proc_exit or signal */
    }
}

int64_t proc_wait4_watchdog(pid_t pid, int *status_out, uint64_t idle_ns, uint64_t max_ns, uint64_t cpu_ns) {
    proc_t *cur = g_current;
    if (!cur) return -ECHILD;
    if (!max_ns || (idle_ns && max_ns < idle_ns)) max_ns = idle_ns;
    /* Read counters before wall clock so wall_el >= idle_el + iowait_el */
    uint64_t start_iowait    = blk_iowait_ns();
    uint64_t start_idle      = sched_idle_ns();
    uint64_t start_now       = arch_time_ns();
    uint64_t last_activity   = start_now;
    uint64_t last_act_iowait = start_iowait;
    uint64_t abs_wall_cap    = max_ns ? (max_ns + 60000ULL * 1000000ULL) : 0;
    uint64_t last_bytes      = console_user_bytes();

    int saved_prio = cur->sched_priority;
    if (max_ns && cur->sched_priority < 100) {
        cur->sched_priority = 100;
        sched_sync_proc(cur);
    }

    int64_t ret = -ECHILD;
    for (;;) {
        bool has_child = false;
        uint64_t sm = g_proc_used_sm;
        while (sm) {
            int w = astra_ctz64(sm);
            sm &= sm - 1;
            uint64_t m = g_proc_used_bm[w];
            while (m) {
                int b = astra_ctz64(m);
                m &= m - 1;
                proc_t *c = &g_procs[(w << 6) + b];
                if (c->state == PROC_UNUSED) continue;
                if (c->ppid != cur->pid) continue;
                if (pid > 0 && c->pid != pid) continue;

                has_child = true;
                if (c->state == PROC_ZOMBIE) {
                    pid_t cpid = c->pid;
                    if (status_out) *status_out = c->exit_code;
                    proc_reap(c);
                    ret = cpid;
                    goto done;
                }
            }
        }
        if (!has_child) { ret = -ECHILD; goto done; }

        uint64_t cur_iowait = blk_iowait_ns();
        uint64_t cur_idle   = sched_idle_ns();
        uint64_t now        = arch_time_ns();
        uint64_t cur_bytes  = console_user_bytes();
        if (cur_bytes != last_bytes) {
            last_bytes      = cur_bytes;
            last_activity   = now;
            last_act_iowait = cur_iowait;
        }

        uint64_t wall_el   = (now > start_now) ? (now - start_now) : 0;
        uint64_t iowait_el = (cur_iowait >= start_iowait) ? (cur_iowait - start_iowait) : 0;

        uint64_t rem = 0;
        if (max_ns) {
            if (abs_wall_cap && wall_el >= abs_wall_cap) { ret = -ETIMEDOUT; goto done; }
            uint64_t eff_wall = (wall_el > iowait_el) ? (wall_el - iowait_el) : 0;
            if (eff_wall >= max_ns) { ret = -ETIMEDOUT; goto done; }
            rem = max_ns - eff_wall;
        }
        if (idle_ns) {
            uint64_t sil_wall = (now > last_activity) ? (now - last_activity) : 0;
            uint64_t sil_io   = (cur_iowait >= last_act_iowait) ? (cur_iowait - last_act_iowait) : 0;
            uint64_t sil_eff  = (sil_wall > sil_io) ? (sil_wall - sil_io) : 0;
            if (sil_eff >= idle_ns) { ret = -ETIMEDOUT; goto done; }
            uint64_t idle_rem = idle_ns - sil_eff;
            if (rem == 0 || idle_rem < rem) rem = idle_rem;
        }
        if (cpu_ns) {
            uint64_t idle_el = (cur_idle >= start_idle) ? (cur_idle - start_idle) : 0;
            uint64_t non_cpu = idle_el + iowait_el;
            uint64_t cpu_el  = (wall_el > non_cpu) ? (wall_el - non_cpu) : 0;
            if (cpu_el >= cpu_ns) { ret = -ETIMEDOUT; goto done; }
            uint64_t cpu_rem = cpu_ns - cpu_el;
            if (rem == 0 || cpu_rem < rem) rem = cpu_rem;
        }
        /* Poll output-activity / CPU-quota counters at most every 150ms while waiting */
        if ((idle_ns || cpu_ns) && rem > 150000000ULL) rem = 150000000ULL;
        sched_sleep(cur, rem);
    }
done:
    if (cur->sched_priority != saved_prio) {
        cur->sched_priority = saved_prio;
        sched_sync_proc(cur);
    }
    return ret;
}

int64_t proc_wait4_timeout(pid_t pid, int *status_out, uint64_t timeout_ns) {
    return proc_wait4_watchdog(pid, status_out, 0, timeout_ns, 0);
}

void proc_kill_all_except(pid_t keep_pid) {
    uint64_t sm = g_proc_used_sm;
    while (sm) {
        int w = astra_ctz64(sm);
        sm &= sm - 1;
        uint64_t m = g_proc_used_bm[w];
        while (m) {
            int b = astra_ctz64(m);
            m &= m - 1;
            proc_t *p = &g_procs[(w << 6) + b];
            if (p->state != PROC_UNUSED && p->pid != keep_pid) {
                proc_reap(p);
            }
        }
    }
}

/* ==================== POSIX Signals ==================== */

int proc_send_signal_val(proc_t *p, int sig, int32_t si_code, pid_t sender_pid, uint64_t sival) {
    if (!p || sig < 1 || sig > NSIG) return -EINVAL;
    if (p->state == PROC_UNUSED || p->state == PROC_ZOMBIE) return -ESRCH;
    if (sig >= 32 && p->rlimits[11].rlim_cur < (1ULL << 39)) {
        uint64_t pend_cnt = 0;
        for (uint64_t m = p->sig_pending; m; m &= m - 1) pend_cnt++;
        if (pend_cnt >= p->rlimits[11].rlim_cur) {
            return -EAGAIN;
        }
    }
    if (sig == SIGCONT) {
        p->sig_pending &= ~((1ULL << (SIGSTOP - 1)) | (1ULL << (SIGTSTP - 1)) |
                            (1ULL << (SIGTTIN - 1)) | (1ULL << (SIGTTOU - 1)));
        if (p->state == PROC_STOPPED && p->tracer_pid == 0) {
            p->stop_sig      = 0;
            p->stop_reported = false;
            p->cont_pending  = true;
            sched_enqueue(p);
            proc_t *par = proc_find(p->ppid);
            if (par) {
                sched_wake(par);
                if (!(par->sig_actions[SIGCHLD].sa_flags & SA_NOCLDSTOP)) {
                    proc_send_signal_ex(par, SIGCHLD, 6 /* CLD_CONTINUED */, p->tgid);
                }
            }
        }
    }
    uint64_t bit = 1ULL << (sig - 1);
    p->sig_pending |= bit;
    p->sig_code[sig] = si_code;
    p->sig_pid[sig]  = sender_pid;
    p->sig_addr[sig] = sival;
    bool was_irq = arch_irq_enabled();
    arch_disable_irq();
    if (p->state == PROC_SLEEPING) {
        bool sig_wait = (p->wait_chan == &p->sig_pending);
        for (uint8_t wi = 0; !sig_wait && wi < p->wait_chan_cnt; wi++) {
            if (p->wait_chans[wi] == &p->sig_pending) sig_wait = true;
        }
        if (proc_has_deliverable_signal(p) || (p->sig_wait_mask & bit) || sig_wait) {
            p->wait_chan = NULL;
            p->wait_chan_cnt = 0;
            p->sleep_until_ns = 0;
            sched_enqueue(p);
        }
    } else if (sig == SIGKILL && p->state == PROC_STOPPED) {
        p->stop_sig      = 0;
        p->stop_reported = false;
        sched_enqueue(p);
    }
    if (was_irq) arch_enable_irq();
    return 0;
}

int proc_send_signal_ex(proc_t *p, int sig, int32_t si_code, pid_t sender_pid) {
    return proc_send_signal_val(p, sig, si_code, sender_pid, 0);
}

int proc_send_signal_addr(proc_t *p, int sig, int32_t si_code, uint64_t addr) {
    if (!p || sig < 1 || sig > NSIG) return -EINVAL;
    if (p->state == PROC_UNUSED || p->state == PROC_ZOMBIE) return -ESRCH;
    uint64_t bit = 1ULL << (sig - 1);
    p->sig_pending |= bit;
    p->sig_code[sig] = si_code;
    p->sig_pid[sig]  = 0;
    p->sig_addr[sig] = addr;
    bool was_irq = arch_irq_enabled();
    arch_disable_irq();
    if (p->state == PROC_SLEEPING) {
        bool sig_wait = (p->wait_chan == &p->sig_pending);
        for (uint8_t wi = 0; !sig_wait && wi < p->wait_chan_cnt; wi++) {
            if (p->wait_chans[wi] == &p->sig_pending) sig_wait = true;
        }
        if (proc_has_deliverable_signal(p) || (p->sig_wait_mask & bit) || sig_wait) {
            p->wait_chan = NULL;
            p->wait_chan_cnt = 0;
            p->sleep_until_ns = 0;
            sched_enqueue(p);
        }
    }
    if (was_irq) arch_enable_irq();
    return 0;
}

int proc_send_signal(proc_t *p, int sig) {
    pid_t spid = g_current ? g_current->tgid : 0;
    return proc_send_signal_ex(p, sig, SI_USER, spid);
}

bool proc_has_deliverable_signal(proc_t *p) {
    if (!p) return false;
    uint64_t unmask = (1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1));
    uint64_t pend = p->sig_pending & (~p->sig_mask | unmask);
    if (!pend) return false;
    for (int s = 1; s <= NSIG; s++) {
        if (!(pend & (1ULL << (s - 1)))) continue;
        if (s == SIGKILL || s == SIGSTOP) return true;
        uint64_t h = p->sig_actions[s].sa_handler;
        if (h == SIG_IGN) continue;
        if (h == SIG_DFL && (s == SIGCHLD || s == SIGCONT || s == 23 /* SIGURG */ || s == 28 /* SIGWINCH */)) {
            continue;
        }
        return true;
    }
    return false;
}

int64_t proc_waitid(int idtype, pid_t id, vaddr_t infop, int options, vaddr_t rusage_uptr) {
    proc_t *cur = g_current;
    if (!cur) return -ECHILD;
    /* P_ALL=0, P_PID=1, P_PGID=2, P_PIDFD=3; WNOHANG=1, WSTOPPED=2, WEXITED=4, WCONTINUED=8, WNOWAIT=0x01000000 */
    if (options & ~(1 | 2 | 4 | 8 | 0x01000000)) return -EINVAL;
    if (!(options & (2 | 4 | 8))) return -EINVAL;
    if (idtype != 0 && idtype != 1 && idtype != 2 && idtype != 3) return -EINVAL;
    if ((idtype == 1 || idtype == 2) && id <= 0) return -EINVAL;

    pid_t pidfd_target = 0;
    uint64_t pidfd_gen = 0;
    bool pidfd_nonblock = false;
    if (idtype == 3) {
        file_t *pf = fd_get(cur->fdt, (int)id);
        if (!pf) return -EBADF;
        if (pf->type != FILE_TYPE_PIDFD) return -EINVAL;
        pidfd_target = pf->pidfd_pid;
        pidfd_gen    = pf->pidfd_gen;
        pidfd_nonblock = (pf->flags & O_NONBLOCK) != 0;
    }

    for (;;) {
        bool has_child = false;
        uint64_t sm = g_proc_used_sm;
        while (sm) {
            int w = astra_ctz64(sm);
            sm &= sm - 1;
            uint64_t m = g_proc_used_bm[w];
            while (m) {
                int b = astra_ctz64(m);
                m &= m - 1;
                proc_t *c = &g_procs[(w << 6) + b];
                if (c->state == PROC_UNUSED) continue;
                bool is_traced = (c->tracer_pid == cur->pid);
                if (c->ppid != cur->pid && !is_traced) continue;
                if (idtype == 1 && c->pid != id) continue;
                if (idtype == 2 && c->pgid != id) continue;
                if (idtype == 3 && (c->pid != pidfd_target || (pidfd_gen && c->proc_gen != pidfd_gen))) continue;

                has_child = true;
                if (c->state == PROC_ZOMBIE && (options & 4 /* WEXITED */)) {
                    if (!is_traced && c->tracer_pid > 0 && c->tracer_pid != cur->pid) continue;
                    if (infop) {
                        linux_siginfo_t si;
                        memset(&si, 0, sizeof(si));
                        si.si_signo = SIGCHLD;
                        si.si_pid   = c->pid;
                        si.si_uid   = c->uid;
                        int code = c->exit_code;
                        int sig  = code & 0x7F;
                        if (sig == 0) {
                            si.si_code   = 1; /* CLD_EXITED */
                            si.si_status = (code >> 8) & 0xFF;
                        } else {
                            si.si_code   = (code & 0x80) ? 3 /* CLD_DUMPED */ : 2 /* CLD_KILLED */;
                            si.si_status = sig;
                        }
                        si.si_utime = (int64_t)(c->utime_ns / 10000000ULL);
                        si.si_stime = (int64_t)(c->stime_ns / 10000000ULL);
                        if (copy_to_user(infop, &si, sizeof(si)) < 0) return -EFAULT;
                    }
                    if (rusage_uptr && cur->mm) {
                        struct rusage ru;
                        memset(&ru, 0, sizeof(ru));
                        ru.ru_utime.tv_sec  = (int64_t)(c->utime_ns / 1000000000ULL);
                        ru.ru_utime.tv_usec = (int64_t)((c->utime_ns % 1000000000ULL) / 1000ULL);
                        ru.ru_stime.tv_sec  = (int64_t)(c->stime_ns / 1000000000ULL);
                        ru.ru_stime.tv_usec = (int64_t)((c->stime_ns % 1000000000ULL) / 1000ULL);
                        if (copy_to_user(rusage_uptr, &ru, sizeof(ru)) < 0) return -EFAULT;
                    }
                    if (!(options & 0x01000000 /* WNOWAIT */)) {
                        if (is_traced && c->ppid != cur->pid) {
                            c->tracer_pid = 0;
                            proc_t *rpar = proc_find(c->ppid);
                            if (rpar) sched_wake(rpar);
                        } else {
                            proc_reap(c);
                        }
                    }
                    return 0;
                }
                if ((options & 2 /* WSTOPPED */) && c->state == PROC_STOPPED && !c->stop_reported) {
                    if (infop) {
                        linux_siginfo_t si;
                        memset(&si, 0, sizeof(si));
                        si.si_signo  = SIGCHLD;
                        si.si_code   = is_traced ? 4 /* CLD_TRAPPED */ : 5 /* CLD_STOPPED */;
                        si.si_pid    = c->pid;
                        si.si_uid    = c->uid;
                        si.si_status = c->stop_sig;
                        si.si_utime  = (int64_t)(c->utime_ns / 10000000ULL);
                        si.si_stime  = (int64_t)(c->stime_ns / 10000000ULL);
                        if (copy_to_user(infop, &si, sizeof(si)) < 0) return -EFAULT;
                    }
                    if (rusage_uptr && cur->mm) {
                        struct rusage ru;
                        memset(&ru, 0, sizeof(ru));
                        ru.ru_utime.tv_sec  = (int64_t)(c->utime_ns / 1000000000ULL);
                        ru.ru_utime.tv_usec = (int64_t)((c->utime_ns % 1000000000ULL) / 1000ULL);
                        ru.ru_stime.tv_sec  = (int64_t)(c->stime_ns / 1000000000ULL);
                        ru.ru_stime.tv_usec = (int64_t)((c->stime_ns % 1000000000ULL) / 1000ULL);
                        if (copy_to_user(rusage_uptr, &ru, sizeof(ru)) < 0) return -EFAULT;
                    }
                    if (!(options & 0x01000000 /* WNOWAIT */)) {
                        c->stop_reported = true;
                    }
                    return 0;
                }
                if ((options & 8 /* WCONTINUED */) && c->cont_pending) {
                    if (infop) {
                        linux_siginfo_t si;
                        memset(&si, 0, sizeof(si));
                        si.si_signo  = SIGCHLD;
                        si.si_code   = 6; /* CLD_CONTINUED */
                        si.si_pid    = c->pid;
                        si.si_uid    = c->uid;
                        si.si_status = SIGCONT;
                        si.si_utime  = (int64_t)(c->utime_ns / 10000000ULL);
                        si.si_stime  = (int64_t)(c->stime_ns / 10000000ULL);
                        if (copy_to_user(infop, &si, sizeof(si)) < 0) return -EFAULT;
                    }
                    if (rusage_uptr && cur->mm) {
                        struct rusage ru;
                        memset(&ru, 0, sizeof(ru));
                        ru.ru_utime.tv_sec  = (int64_t)(c->utime_ns / 1000000000ULL);
                        ru.ru_utime.tv_usec = (int64_t)((c->utime_ns % 1000000000ULL) / 1000ULL);
                        ru.ru_stime.tv_sec  = (int64_t)(c->stime_ns / 1000000000ULL);
                        ru.ru_stime.tv_usec = (int64_t)((c->stime_ns % 1000000000ULL) / 1000ULL);
                        if (copy_to_user(rusage_uptr, &ru, sizeof(ru)) < 0) return -EFAULT;
                    }
                    if (!(options & 0x01000000 /* WNOWAIT */)) {
                        c->cont_pending = false;
                    }
                    return 0;
                }
            }
        }
        if (!has_child) return -ECHILD;
        if (options & 1 /* WNOHANG */) {
            if (infop) {
                linux_siginfo_t zero_si;
                memset(&zero_si, 0, sizeof(zero_si));
                if (copy_to_user(infop, &zero_si, sizeof(zero_si)) < 0) return -EFAULT;
            }
            return 0;
        }
        if (pidfd_nonblock) return -EAGAIN;
        if (cur->mm && proc_has_deliverable_signal(cur)) {
            return -ERESTARTSYS;
        }
        sched_sleep(cur, 0);
    }
}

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

/* Linux rt_sigframe layout at sp (info @ +0, uc @ +128) followed by minimal kernel metadata */
typedef struct sig_frame {
    linux_siginfo_t  info;          /* +0 (128 bytes) */
    linux_ucontext_t uc;            /* +128 (960B on RV64, 448B on LA64) */
    uint64_t         magic;
    uint64_t         saved_status;  /* sstatus (RV64) or prmd (LA64) */
} sig_frame_t;

_Static_assert(sizeof(linux_siginfo_t) == 128, "siginfo_t must be 128 bytes");
_Static_assert(offsetof(sig_frame_t, uc) == 128, "rt_sigframe uc offset must be 128");
_Static_assert(offsetof(sig_frame_t, uc.uc_stack_sp) == 144, "uc_stack_sp offset must be 144");
_Static_assert(offsetof(sig_frame_t, uc.uc_stack_flags) == 152, "uc_stack_flags offset must be 152");
_Static_assert(offsetof(sig_frame_t, uc.uc_stack_size) == 160, "uc_stack_size offset must be 160");
_Static_assert(offsetof(sig_frame_t, uc.uc_sigmask) == 168, "uc_sigmask offset must be 168");
_Static_assert(offsetof(sig_frame_t, saved_status) == offsetof(sig_frame_t, magic) + 8,
               "sig_frame magic and saved_status must be contiguous");
#if defined(ARCH_RISCV64)
_Static_assert(offsetof(sig_frame_t, uc.mc_gregs) == 304, "RV64 uc_mcontext must be at sp+304");
_Static_assert(offsetof(sig_frame_t, magic) == 1088, "RV64 sig_frame magic must be at +1088");
_Static_assert(offsetof(trapframe_t, sepc) == 256, "RV64 trapframe sepc must be at +256");
_Static_assert(offsetof(trapframe_t, sstatus) == 264, "RV64 trapframe sstatus must be at +264");
#elif defined(ARCH_LOONGARCH64)
_Static_assert(offsetof(sig_frame_t, uc.mc_pc) == 304, "LA64 mc_pc must be at sp+304");
_Static_assert(offsetof(sig_frame_t, uc.mc_gregs) == 312, "LA64 mc_gregs must be at sp+312");
_Static_assert(offsetof(sig_frame_t, magic) == 576, "LA64 sig_frame magic must be at +576");
_Static_assert(offsetof(sig_frame_t, magic) == offsetof(sig_frame_t, uc) + sizeof(linux_ucontext_t),
               "LA64 uc and magic must be contiguous");
_Static_assert(offsetof(trapframe_t, era) == 256, "LA64 trapframe era must be at +256");
_Static_assert(offsetof(trapframe_t, prmd) == 264, "LA64 trapframe prmd must be at +264");
#endif

#define SIGFRAME_MAGIC 0x516F52614D452026ULL

static bool sig_is_coredump(int sig) {
    return sig == SIGQUIT || sig == SIGILL || sig == SIGTRAP || sig == SIGABRT ||
           sig == SIGBUS  || sig == SIGFPE || sig == SIGSEGV ||
           sig == 24 /* SIGXCPU */ || sig == 25 /* SIGXFSZ */ || sig == 31 /* SIGSYS */;
}

void proc_ptrace_syscall_stop(trapframe_t *tf, bool is_exit) {
    (void)tf;
    proc_t *p = g_current;
    if (!p || !p->tracer_pid || !p->ptrace_syscall_stop) return;

    p->ptrace_in_syscall = !is_exit;
    int ssig = SIGTRAP | ((p->ptrace_opts & 1U /* PTRACE_O_TRACESYSGOOD */) ? 0x80 : 0);
    memset(&p->ptrace_siginfo, 0, sizeof(p->ptrace_siginfo));
    p->ptrace_siginfo.si_signo = SIGTRAP;
    p->ptrace_siginfo.si_code  = SIGTRAP | 0x80;
    p->ptrace_siginfo.si_pid   = p->pid;
    p->ptrace_resume_sig = 0;
    p->stop_sig      = ssig;
    p->stop_reported = false;
    p->cont_pending  = false;
    p->state         = PROC_STOPPED;
    sched_sync_proc(p);
    proc_t *tr = proc_find(p->tracer_pid);
    if (tr) {
        sched_wake(tr);
        proc_send_signal_ex(tr, SIGCHLD, 4 /* CLD_TRAPPED */, p->pid);
    }
    sched_stop();

    if (p->ptrace_resume_sig > 0) {
        int rsig = p->ptrace_resume_sig;
        p->ptrace_resume_sig = 0;
        if (rsig == SIGKILL) {
            proc_exit(SIGKILL, true);
            return;
        }
        proc_send_signal(p, rsig);
    }
}

void proc_check_signals(trapframe_t *tf) {
    proc_t *p = g_current;
    if (!p || !p->mm) return;
    if (__builtin_expect(p->sig_pending == 0 && !p->has_saved_sigmask && !p->syscall_restart, 1)) {
        return;
    }

recheck:
    /* Synchronous CPU faults (si_code > 0) for SIGSEGV/SIGILL/SIGBUS force-kill if masked or ignored
     * to prevent an infinite fault loop, whereas async kill()/tgkill() (si_code <= 0) obeys sig_mask. */
    uint64_t sync_fatal = 0;
    uint64_t fault_mask = (1ULL << (SIGSEGV - 1)) | (1ULL << (SIGILL - 1)) | (1ULL << (SIGBUS - 1));
    if (__builtin_expect((p->sig_pending & fault_mask) != 0, 0)) {
        static const int fault_sigs[3] = { SIGSEGV, SIGILL, SIGBUS };
        for (int i = 0; i < 3; i++) {
            int fs = fault_sigs[i];
            uint64_t fbit = 1ULL << (fs - 1);
            if ((p->sig_pending & fbit) && p->sig_code[fs] > 0) {
                sync_fatal |= fbit;
            }
        }
    }
    uint64_t unmask = (1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1));
    uint64_t deliverable = (p->sig_pending & ~p->sig_mask) | (p->sig_pending & unmask) | sync_fatal;
    if (__builtin_expect(!deliverable, 0)) {
        if (p->has_saved_sigmask) {
            p->sig_mask = p->saved_sigmask;
            p->has_saved_sigmask = false;
        }
        if (p->syscall_restart) {
            tf_set_pc(tf, tf_get_pc(tf) - 4);
            tf_set_arg(tf, 0, p->syscall_orig_a0);
            p->syscall_restart = false;
        }
        return;
    }

    while (deliverable) {
        int sig = astra_ctz64(deliverable) + 1;
        uint64_t bit = 1ULL << (sig - 1);
        deliverable &= ~bit;
        p->sig_pending &= ~bit;
        int32_t  scode = p->sig_code[sig];
        pid_t    spid  = p->sig_pid[sig];
        uint64_t saddr = p->sig_addr[sig];
        p->sig_code[sig] = 0;
        p->sig_pid[sig]  = 0;
        p->sig_addr[sig] = 0;

        if (__builtin_expect(sig == SIGKILL, 0)) {
            proc_exit(sig, true);
            return;
        }

        /* Ptrace signal-delivery-stop */
        if (__builtin_expect(p->tracer_pid > 0, 0)) {
            if (p->ptrace_resume_sig == sig) {
                p->ptrace_resume_sig = 0;
            } else {
                memset(&p->ptrace_siginfo, 0, sizeof(p->ptrace_siginfo));
                p->ptrace_siginfo.si_signo = sig;
                p->ptrace_siginfo.si_code  = scode;
                p->ptrace_siginfo.si_pid   = spid;
                p->ptrace_siginfo.si_uid   = p->uid;
                p->ptrace_siginfo.si_addr  = saddr;
                p->ptrace_resume_sig = 0;
                p->stop_sig      = sig;
                p->stop_reported = false;
                p->cont_pending  = false;
                p->state         = PROC_STOPPED;
                sched_sync_proc(p);
                proc_t *tr = proc_find(p->tracer_pid);
                if (tr) {
                    sched_wake(tr);
                    proc_send_signal_ex(tr, SIGCHLD, 4 /* CLD_TRAPPED */, p->pid);
                }
                sched_stop();

                if (p->sig_pending & (1ULL << (SIGKILL - 1))) {
                    proc_exit(SIGKILL, true);
                    return;
                }
                if (p->ptrace_resume_sig <= 0) {
                    goto recheck;
                }
                sig = p->ptrace_resume_sig;
                p->ptrace_resume_sig = 0;
                bit = 1ULL << (sig - 1);
                if (sig == SIGKILL) {
                    proc_exit(SIGKILL, true);
                    return;
                }
            }
        }

        ksigaction_t *act = &p->sig_actions[sig];
        if (__builtin_expect(sig == SIGSTOP ||
            (act->sa_handler == SIG_DFL && (sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU)), 0)) {
            p->stop_sig      = sig;
            p->stop_reported = false;
            p->cont_pending  = false;
            p->state         = PROC_STOPPED;
            sched_sync_proc(p);
            proc_t *par = proc_find(p->ppid);
            if (par) {
                sched_wake(par);
                if (!(par->sig_actions[SIGCHLD].sa_flags & SA_NOCLDSTOP)) {
                    proc_send_signal_ex(par, SIGCHLD, 5 /* CLD_STOPPED */, p->tgid);
                }
            }
            sched_stop();
            goto recheck;
        }
        if (__builtin_expect((sig == SIGSEGV || sig == SIGILL || sig == SIGBUS) && scode > 0 &&
            (act->sa_handler == SIG_DFL || act->sa_handler == SIG_IGN || (p->sig_mask & bit)), 0)) {
            int code = sig | ((sig_is_coredump(sig) && p->rlimits[4].rlim_cur > 0) ? 0x80 : 0);
            proc_exit(code, true);
            return;
        }
        if (__builtin_expect(act->sa_handler == SIG_IGN, 0)) continue;
        if (__builtin_expect(act->sa_handler == SIG_DFL, 0)) {
            /* Default ignore for SIGCHLD, SIGCONT, SIGURG, SIGWINCH */
            if (sig == SIGCHLD || sig == SIGCONT || sig == 23 || sig == 28) continue;
            /* Default terminate (with WCOREDUMP bit when RLIMIT_CORE > 0) */
            int code = sig | ((sig_is_coredump(sig) && p->rlimits[4].rlim_cur > 0) ? 0x80 : 0);
            proc_exit(code, true);
            return;
        }

        /* Handle restartable syscall before snapshotting trapframe into rt_sigframe */
        if (__builtin_expect(p->syscall_restart, 0)) {
            if (act->sa_flags & SA_RESTART) {
                tf_set_pc(tf, tf_get_pc(tf) - 4);
                tf_set_arg(tf, 0, p->syscall_orig_a0);
            } else {
                tf_set_ret(tf, (uint64_t)-EINTR);
            }
            p->syscall_restart = false;
        }

        /* Deliver to user handler: push exact Linux rt_sigframe onto user stack (or altstack) */
        vaddr_t cur_sp = tf_get_sp(tf);
        bool sas_dis = (p->sas_ss_flags & SS_DISABLE) != 0;
        bool on_alt = false;
        vaddr_t stack_top = cur_sp;
        bool switched_alt = false;
        if (__builtin_expect(!sas_dis && p->sas_ss_size > 0, 0)) {
            on_alt = (cur_sp >= p->sas_ss_sp && cur_sp < p->sas_ss_sp + p->sas_ss_size);
            if ((act->sa_flags & SA_ONSTACK) && !on_alt) {
                stack_top = p->sas_ss_sp + p->sas_ss_size;
                switched_alt = true;
            }
        }
        vaddr_t usp = ALIGN_DOWN(stack_top - sizeof(sig_frame_t) - 16, 16);
        if (__builtin_expect(usp < PAGE_SIZE || usp >= USER_VA_MAX ||
                             sizeof(sig_frame_t) > USER_VA_MAX - usp, 0)) {
            int code = SIGSEGV | ((p->rlimits[4].rlim_cur > 0) ? 0x80 : 0);
            proc_exit(code, true);
            return;
        }
        uint64_t base_mask = __builtin_expect(p->has_saved_sigmask, 0) ? p->saved_sigmask : p->sig_mask;
        int32_t uc_stack_flags = __builtin_expect(sas_dis, 1) ? SS_DISABLE :
                                 ((on_alt ? SS_ONSTACK : 0) | (p->sas_ss_flags & (int)SS_AUTODISARM));
        uint64_t meta[9];
        meta[0] = (uint64_t)(uint32_t)sig;
        meta[1] = (uint64_t)(uint32_t)scode;
        if (__builtin_expect((sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE || sig == SIGTRAP) && scode > 0, 0)) {
            meta[2] = saddr;
            meta[3] = 0;
        } else {
            uint32_t suid = p->uid;
            if (__builtin_expect(spid > 0 && spid != p->pid, 0)) {
                proc_t *sp = proc_find(spid);
                if (sp) suid = sp->uid;
            }
            meta[2] = (uint64_t)(uint32_t)spid | ((uint64_t)suid << 32);
            meta[3] = saddr;
        }
        meta[4] = p->sas_ss_sp;
        meta[5] = (uint64_t)(uint32_t)uc_stack_flags;
        meta[6] = p->sas_ss_size;
        meta[7] = base_mask;
        meta[8] = SIGFRAME_MAGIC;
        if (__builtin_expect(arch_sigframe_write((void *)usp, tf, meta) < 0, 0)) {
            int code = SIGSEGV | ((p->rlimits[4].rlim_cur > 0) ? 0x80 : 0);
            proc_exit(code, true);
            return;
        }

        if (__builtin_expect(switched_alt && ((uint32_t)p->sas_ss_flags & SS_AUTODISARM), 0)) {
            p->sas_ss_sp    = 0;
            p->sas_ss_size  = 0;
            p->sas_ss_flags = SS_DISABLE;
        }

        p->sig_mask = base_mask | act->sa_mask;
        if (!(act->sa_flags & SA_NODEFER)) p->sig_mask |= bit;
        p->sig_mask &= ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
        p->has_saved_sigmask = false;
        vaddr_t handler = act->sa_handler;
        if (__builtin_expect((act->sa_flags & SA_RESETHAND) != 0, 0)) act->sa_handler = SIG_DFL;

        tf_set_sp(tf, usp);
        tf_set_ra(tf, USER_SIGTRAMP_VA);
        tf_set_arg(tf, 0, (uint64_t)sig);
        tf_set_arg(tf, 1, usp + offsetof(sig_frame_t, info));
        tf_set_arg(tf, 2, usp + offsetof(sig_frame_t, uc));
        tf_set_pc(tf, handler);
        return;
    }
    if (p->has_saved_sigmask) {
        p->sig_mask = p->saved_sigmask;
        p->has_saved_sigmask = false;
    }
    if (p->syscall_restart) {
        tf_set_pc(tf, tf_get_pc(tf) - 4);
        tf_set_arg(tf, 0, p->syscall_orig_a0);
        p->syscall_restart = false;
    }
}

int64_t proc_sigreturn(trapframe_t *tf) {
    proc_t *p = g_current;
    if (__builtin_expect(!p || !p->mm, 0)) return -EINVAL;
    vaddr_t usp = tf_get_sp(tf);
    if (__builtin_expect(usp < PAGE_SIZE || usp >= USER_VA_MAX ||
                         sizeof(sig_frame_t) > USER_VA_MAX - usp, 0)) {
        return -EFAULT;
    }
    uint64_t hdr[5];
    hdr[0] = SIGFRAME_MAGIC;
    if (__builtin_expect(arch_sigframe_read((const void *)usp, tf, hdr) < 0, 0)) {
        return -EFAULT;
    }
    uint64_t uc_stack_sp    = hdr[0];
    int32_t  uc_stack_flags = (int32_t)hdr[1];
    uint64_t uc_stack_size  = hdr[2];
    uint64_t uc_sigmask0    = hdr[3];
    uint64_t saved_status   = hdr[4];

    p->sig_mask = uc_sigmask0 & ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
    if (uc_stack_flags & SS_DISABLE) {
        p->sas_ss_sp    = 0;
        p->sas_ss_size  = 0;
        p->sas_ss_flags = SS_DISABLE;
    } else if (uc_stack_size >= MINSIGSTKSZ) {
        p->sas_ss_sp    = uc_stack_sp;
        p->sas_ss_size  = uc_stack_size;
        p->sas_ss_flags = (int)((uint32_t)uc_stack_flags & SS_AUTODISARM);
    }
#if defined(ARCH_RISCV64)
    uint64_t ns = (saved_status & ~((1ULL << 8) | (1ULL << 1))) | (1ULL << 5) | (1ULL << 18);
    if (__builtin_expect(g_fpu_owner != p, 0)) {
        ns &= ~(3ULL << 13); /* FS = Off until lazy FPU trap */
    }
    tf->sstatus = ns;
#elif defined(ARCH_LOONGARCH64)
    tf->prmd = (saved_status & ~0x7ULL) | 0x7ULL;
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
    vaddr_t page_va = PAGE_ALIGN_DOWN(uaddr);
    pte_t *pte = arch_mmu_walk(mm->pgtbl_pa, page_va, false);
    if (__builtin_expect(!pte || !arch_pte_is_valid(*pte), 0)) {
        mm_ensure_user_readable(mm, uaddr, 4);
        pte = arch_mmu_walk(mm->pgtbl_pa, page_va, false);
    }
    if (__builtin_expect(pte && arch_pte_is_valid(*pte), 1)) {
        paddr_t pa = arch_pte_to_pa(*pte) | (uaddr & (PAGE_SIZE - 1));
        return (void *)(uintptr_t)(pa | 1ULL);
    }
    return (void *)(uintptr_t)uaddr;
}

int64_t do_futex(vaddr_t uaddr, int op, uint32_t val, vaddr_t timeout_or_val2,
                 vaddr_t uaddr2, uint32_t val3) {
    proc_t *p = g_current;
    if (!p || !p->mm) return -EINVAL;
    if ((uaddr & 3ULL) != 0) return -EINVAL;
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
                uint64_t now = is_rt ? clock_realtime_ns() : arch_time_ns();
                timeout_ns = (t > now) ? (t - now) : 1;
            } else {
                timeout_ns = t ? t : 1;
            }
        }
        uint64_t deadline = timeout_ns ? (arch_time_ns() + timeout_ns) : 0;
        void *ch = futex_chan(p->mm, uaddr);
        for (;;) {
            if (proc_has_deliverable_signal(p)) return timeout_or_val2 ? -EINTR : -ERESTARTSYS;
            uint64_t rem = 0;
            if (deadline) {
                uint64_t now = arch_time_ns();
                if (now >= deadline) return -ETIMEDOUT;
                rem = deadline - now;
            }
            p->futex_woken = false;
            sched_sleep(ch, rem);
            /* Check if a SIGKILL arrived while sleeping */
            if (p->sig_pending & (1ULL << (SIGKILL - 1))) {
                proc_exit(SIGKILL, true);
                return -EINTR;
            }
            if (p->futex_woken) {
                p->futex_woken = false;
                return 0;
            }
            if (proc_has_deliverable_signal(p)) return timeout_or_val2 ? -EINTR : -ERESTARTSYS;
            if (deadline && (p->sleep_timed_out || arch_time_ns() >= deadline)) {
                return -ETIMEDOUT;
            }
        }
    }

    if (cmd == FUTEX_WAKE || cmd == FUTEX_WAKE_BITSET) {
        void *ch = futex_chan(p->mm, uaddr);
        int max_w = (int)val;
        if (max_w <= 0) return 0;
        return sched_futex_wake(ch, max_w);
    }

    if (cmd == FUTEX_REQUEUE || cmd == FUTEX_CMP_REQUEUE) {
        if ((uaddr2 & 3ULL) != 0 || (int)val < 0 || (int)timeout_or_val2 < 0) return -EINVAL;
        if (cmd == FUTEX_CMP_REQUEUE) {
            uint32_t cur = 0;
            if (copy_from_user(&cur, uaddr, sizeof(cur)) < 0) return -EFAULT;
            if (cur != val3) return -EAGAIN;
        }
        void *ch1 = futex_chan(p->mm, uaddr);
        void *ch2 = futex_chan(p->mm, uaddr2);
        return sched_futex_requeue(ch1, ch2, (int)val, (int)timeout_or_val2);
    }

    return -ENOSYS;
}

__attribute__((noinline))
int64_t fast_sys_futex(proc_t *p, vaddr_t uaddr, int op, uint32_t val, vaddr_t timeout_ptr) {
    if (!p || !p->mm) return FAST_SYSCALL_FALLBACK;
    if ((uaddr & 3ULL) != 0) return -EINVAL;
    int cmd = op & FUTEX_CMD_MASK;
    if (cmd == FUTEX_WAKE || cmd == FUTEX_WAKE_BITSET) {
        int max_w = (int)val;
        if (max_w <= 0) return 0;
        void *ch = futex_chan(p->mm, uaddr);
        return sched_futex_wake(ch, max_w);
    }
    if (cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET) {
        uint32_t cur = 0;
        if (__builtin_expect(uaddr >= PAGE_SIZE && uaddr <= USER_VA_MAX - 4 &&
                             arch_uaccess_read_u32((const void *)uaddr, &cur) == 0, 1)) {
        } else if (copy_from_user(&cur, uaddr, sizeof(cur)) < 0) {
            return -EFAULT;
        }
        if (cur != val) return -EAGAIN;
        if (cmd == FUTEX_WAIT && timeout_ptr == 0 &&
            p->sig_pending == 0 && p->tracer_pid == 0 &&
            !p->has_saved_sigmask && !p->syscall_restart &&
            g_rt_timer_earliest_ns == 0) {
            void *ch = futex_chan(p->mm, uaddr);
            bool was_fpu_owner = (g_fpu_owner == p);
            for (;;) {
                p->futex_woken = false;
                p->tf = NULL;
                sched_sleep(ch, 0);
                if (__builtin_expect(p->sig_pending & (1ULL << (SIGKILL - 1)), 0)) {
                    proc_exit(SIGKILL, true);
                    return -EINTR;
                }
                if (p->futex_woken) {
                    p->futex_woken = false;
                    return 0;
                }
                if (__builtin_expect(p->sig_pending != 0 || p->tracer_pid != 0 ||
                                     p->has_saved_sigmask || p->syscall_restart ||
                                     g_rt_timer_earliest_ns != 0 ||
                                     (was_fpu_owner && g_fpu_owner != p), 0)) {
                    return FAST_SYSCALL_FALLBACK;
                }
            }
        }
        return FAST_SYSCALL_FALLBACK;
    }
    return FAST_SYSCALL_FALLBACK;
}
