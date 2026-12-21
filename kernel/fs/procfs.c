#include "fs.h"
#include "mm.h"
#include "proc.h"
#include "syscall.h"
#include "arch.h"
#include "console.h"
#include "string.h"
#include "stats.h"
#include "errno.h"

/*
 * /proc Virtual Filesystem (procfs)
 * Exposes Linux-compatible /proc entries (meminfo, cpuinfo, uptime, mounts, stat,
 * cmdline, filesystems, loadavg, version, swaps, config, sys/{kernel,fs,vm}, sysvipc,
 * self, <pid>/{exe,maps,smaps,stat,status,cmdline,comm,mounts,cwd,root,oom_score_adj,fd})
 * AND AstraOS innovation telemetry (/proc/astra_stats).
 */

enum proc_kind {
    PROC_ROOT = 1,
    PROC_MEMINFO,
    PROC_CPUINFO,
    PROC_UPTIME,
    PROC_MOUNTS,
    PROC_STAT,
    PROC_ASTRA_STATS,
    PROC_CMDLINE,
    PROC_FILESYSTEMS,
    PROC_LOADAVG,
    PROC_VERSION,
    PROC_SWAPS,
    PROC_CONFIG,
    PROC_SYS_DIR,
    PROC_SYS_KERNEL_DIR,
    PROC_SYS_FS_DIR,
    PROC_SYS_FS_MQUEUE_DIR,
    PROC_SYS_FS_INOTIFY_DIR,
    PROC_SYS_VM_DIR,
    PROC_SYSCTL_FILE,
    PROC_SYSVIPC_DIR,
    PROC_SYSVIPC_SHM,
    PROC_SYSVIPC_SEM,
    PROC_SYSVIPC_MSG,
    PROC_SELF_LINK,
    PROC_THREAD_SELF_LINK,
    PROC_PID_DIR,
    PROC_PID_EXE,
    PROC_PID_MAPS,
    PROC_PID_SMAPS,
    PROC_PID_STAT,
    PROC_PID_STATUS,
    PROC_PID_CMDLINE,
    PROC_PID_COMM,
    PROC_PID_MOUNTS,
    PROC_PID_CWD,
    PROC_PID_ROOT,
    PROC_PID_OOM_ADJ,
    PROC_PID_FD_DIR,
    PROC_PID_FD_LINK,
    PROC_PID_FDINFO_DIR,
    PROC_PID_FDINFO_FILE,
    PROC_PID_NS_DIR,
    PROC_PID_NS_LINK,
    PROC_PID_TASK_DIR,
};

#define PROC_ENCODE(k, pid, arg) \
    ((void *)(uintptr_t)(((uint64_t)(uint8_t)(k) << 56) | \
                         ((uint64_t)(uint32_t)(pid) << 24) | \
                         ((uint64_t)(uint32_t)(arg) & 0xFFFFFFULL)))
#define PROC_KIND(vn) ((enum proc_kind)(((uintptr_t)(vn)->fs_data) >> 56))
#define PROC_PID(vn)  ((pid_t)((((uintptr_t)(vn)->fs_data) >> 24) & 0xFFFFFFFFULL))
#define PROC_ARG(vn)  ((uint32_t)(((uintptr_t)(vn)->fs_data) & 0xFFFFFFULL))

typedef struct sysctl_item {
    enum proc_kind dir_kind;
    const char    *name;
    char           val[64];
} sysctl_item_t;

static sysctl_item_t g_sysctls[] = {
    /* /proc/sys/kernel/ */
    { PROC_SYS_KERNEL_DIR, "pid_max",            "32768\n" },
    { PROC_SYS_KERNEL_DIR, "ns_last_pid",        "1\n" },
    { PROC_SYS_KERNEL_DIR, "tainted",            "0\n" },
    { PROC_SYS_KERNEL_DIR, "threads-max",        "1280\n" },
    { PROC_SYS_KERNEL_DIR, "msgmni",             "64\n" },
    { PROC_SYS_KERNEL_DIR, "msgmax",             "8192\n" },
    { PROC_SYS_KERNEL_DIR, "msgmnb",             "16384\n" },
    { PROC_SYS_KERNEL_DIR, "shmmax",             "33554432\n" },
    { PROC_SYS_KERNEL_DIR, "shmall",             "8192\n" },
    { PROC_SYS_KERNEL_DIR, "shmmni",             "64\n" },
    { PROC_SYS_KERNEL_DIR, "sem",                "250\t32000\t32\t128\n" },
    { PROC_SYS_KERNEL_DIR, "core_pattern",       "core\n" },
    { PROC_SYS_KERNEL_DIR, "overflowuid",        "65534\n" },
    { PROC_SYS_KERNEL_DIR, "overflowgid",        "65534\n" },
    { PROC_SYS_KERNEL_DIR, "osrelease",          "6.1.0-astra\n" },
    { PROC_SYS_KERNEL_DIR, "ostype",             "Linux\n" },
    { PROC_SYS_KERNEL_DIR, "hostname",           "astra-os\n" },
    { PROC_SYS_KERNEL_DIR, "domainname",         "(none)\n" },
    { PROC_SYS_KERNEL_DIR, "randomize_va_space", "0\n" },
    { PROC_SYS_KERNEL_DIR, "cap_last_cap",       "40\n" },
    { PROC_SYS_KERNEL_DIR, "sched_rr_timeslice_ms", "100\n" },
    /* /proc/sys/fs/ */
    { PROC_SYS_FS_DIR, "pipe-max-size",          "65536\n" },
    { PROC_SYS_FS_DIR, "file-max",               "65536\n" },
    { PROC_SYS_FS_DIR, "nr_open",                "512\n" },
    { PROC_SYS_FS_DIR, "lease-break-time",       "45\n" },
    { PROC_SYS_FS_DIR, "pipe-user-pages-soft",   "16384\n" },
    { PROC_SYS_FS_DIR, "protected_hardlinks",    "0\n" },
    { PROC_SYS_FS_DIR, "protected_symlinks",     "0\n" },
    { PROC_SYS_FS_DIR, "suid_dumpable",          "1\n" },
    /* /proc/sys/fs/mqueue/ */
    { PROC_SYS_FS_MQUEUE_DIR, "msg_max",         "10\n" },
    { PROC_SYS_FS_MQUEUE_DIR, "msgsize_max",     "8192\n" },
    { PROC_SYS_FS_MQUEUE_DIR, "queues_max",      "64\n" },
    /* /proc/sys/fs/inotify/ */
    { PROC_SYS_FS_INOTIFY_DIR, "max_user_watches",   "8192\n" },
    { PROC_SYS_FS_INOTIFY_DIR, "max_user_instances", "32\n" },
    { PROC_SYS_FS_INOTIFY_DIR, "max_queued_events",  "16384\n" },
    /* /proc/sys/vm/ */
    { PROC_SYS_VM_DIR, "overcommit_memory",      "0\n" },
    { PROC_SYS_VM_DIR, "overcommit_ratio",       "50\n" },
    { PROC_SYS_VM_DIR, "swappiness",             "60\n" },
    { PROC_SYS_VM_DIR, "max_map_count",          "65530\n" },
    { PROC_SYS_VM_DIR, "mmap_min_addr",          "4096\n" },
    { PROC_SYS_VM_DIR, "nr_hugepages",           "0\n" },
};

static const vnode_ops_t procfs_ops;

static vnode_t *proc_make_vnode_ex(enum proc_kind k, pid_t pid, uint32_t arg, mode_t mode, ino_t ino) {
    vnode_t *vn = (vnode_t *)kzalloc(sizeof(vnode_t));
    if (!vn) return NULL;
    vn->ino = ino;
    vn->mode = mode;
    vn->nlink = S_ISDIR(mode) ? 2 : 1;
    vn->dev = 3;
    if (pid > 0) {
        proc_t *t = proc_find(pid);
        if (t) {
            vn->uid = t->euid;
            vn->gid = t->egid;
        }
    }
    vn->refcount = 1;
    vn->ops = &procfs_ops;
    vn->fs_data = PROC_ENCODE(k, pid, arg);
    return vn;
}

static vnode_t *proc_make_vnode(enum proc_kind k, mode_t mode, ino_t ino) {
    return proc_make_vnode_ex(k, 0, 0, mode, ino);
}

static proc_t *proc_resolve_target(vnode_t *vn) {
    pid_t pid = PROC_PID(vn);
    return (pid > 0) ? proc_find(pid) : proc_current();
}

pid_t procfs_vnode_pid(vnode_t *vn) {
    if (!vn || vn->ops != &procfs_ops || PROC_KIND(vn) != PROC_PID_DIR) return 0;
    return PROC_PID(vn);
}

uint64_t procfs_vnode_pid_gen(vnode_t *vn) {
    if (!vn || vn->ops != &procfs_ops || PROC_KIND(vn) != PROC_PID_DIR) return 0;
    return (uint64_t)(vn->ino >= 0x100000ULL ? (vn->ino - 0x100000ULL) : 0);
}

extern size_t g_shmmax;

bool procfs_is_magic_ns(vnode_t *vn) {
    return vn && vn->ops == &procfs_ops && PROC_KIND(vn) == PROC_PID_NS_LINK;
}

vnode_t *procfs_magic_fd_vnode(vnode_t *vn) {
    if (!vn || vn->ops != &procfs_ops || PROC_KIND(vn) != PROC_PID_FD_LINK) return NULL;
    proc_t *t = proc_resolve_target(vn);
    if (!t || !t->fdt) return NULL;
    file_t *f = fd_get(t->fdt, (int)PROC_ARG(vn));
    if (!f || f->type != FILE_TYPE_VNODE || !f->vn) return NULL;
    vnode_ref(f->vn);
    return f->vn;
}

static bool parse_u64_str(const char *s, uint64_t *out) {
    if (!s || !*s) return false;
    uint64_t v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return false;
        uint64_t d = (uint64_t)(*p - '0');
        if (v > (0xFFFFFFFFFFFFFFFFULL - d) / 10ULL) return false;
        v = v * 10ULL + d;
    }
    *out = v;
    return true;
}

static const char *const g_ns_names[] = {
    "pid", "pid_for_children", "uts", "user", "mnt", "ipc", "net", "cgroup", "time", "time_for_children"
};

static bool parse_uint_str(const char *s, uint32_t *out) {
    if (!s || !*s) return false;
    uint64_t v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return false;
        v = v * 10 + (uint64_t)(*p - '0');
        if (v > 0x7FFFFFFFULL) return false;
    }
    *out = (uint32_t)v;
    return true;
}

static size_t procfs_generate(vnode_t *vn, char *buf, size_t cap) {
    enum proc_kind k = PROC_KIND(vn);
    switch (k) {
    case PROC_MEMINFO: {
        size_t total_kb = (pmm_total_pages() * PAGE_SIZE) / 1024;
        size_t free_kb  = (pmm_free_pages_count() * PAGE_SIZE) / 1024;
        return (size_t)ksnprintf(buf, cap,
            "MemTotal:       %8lu kB\n"
            "MemFree:        %8lu kB\n"
            "MemAvailable:   %8lu kB\n"
            "Buffers:            4096 kB\n"
            "Cached:             4096 kB\n"
            "SwapCached:            0 kB\n"
            "Active:             8192 kB\n"
            "Inactive:           4096 kB\n"
            "SwapTotal:             0 kB\n"
            "SwapFree:              0 kB\n"
            "CommitLimit:    %8lu kB\n"
            "Committed_AS:       4096 kB\n",
            total_kb, free_kb, free_kb, total_kb);
    }
    case PROC_CPUINFO: {
        size_t pos = 0;
        uint32_t ncpu = g_smp_online_cpus ? g_smp_online_cpus : 1U;
        for (uint32_t c = 0; c < ncpu && pos + 64 < cap; c++) {
            pos += (size_t)ksnprintf(buf + pos, cap - pos,
                "processor\t: %u\n"
                "isa\t\t: %s\n"
                "model name\t: AstraOS Dual-Arch Virtual CPU\n"
                "BogoMIPS\t: 1000.00\n\n",
                c, ARCH_NAME);
        }
        return pos;
    }
    case PROC_UPTIME: {
        uint64_t ns = arch_time_ns();
        uint64_t sec = ns / 1000000000ULL;
        uint64_t cs  = (ns % 1000000000ULL) / 10000000ULL;
        return (size_t)ksnprintf(buf, cap, "%lu.%02lu %lu.%02lu\n", sec, cs, sec, cs);
    }
    case PROC_MOUNTS:
    case PROC_PID_MOUNTS:
        return vfs_dump_mounts(buf, cap);
    case PROC_STAT: {
        size_t pos = 0;
        uint32_t ncpu = g_smp_online_cpus ? g_smp_online_cpus : 1U;
        uint32_t running = 0;
        for (uint32_t c = 0; c < ncpu; c++) {
            if (g_cpus[c].current != NULL) running++;
        }
        if (running == 0) running = 1;
        pos += (size_t)ksnprintf(buf + pos, cap - pos,
            "cpu  %u 0 %u %u 0 0 0 0 0 0\n",
            100U * ncpu, 50U * ncpu, 1000U * ncpu);
        for (uint32_t c = 0; c < ncpu && pos + 64 < cap; c++) {
            pos += (size_t)ksnprintf(buf + pos, cap - pos,
                "cpu%u 100 0 50 1000 0 0 0 0 0 0\n", c);
        }
        pos += (size_t)ksnprintf(buf + pos, cap - pos,
            "ctxt %lu\n"
            "btime 1765900000\n"
            "processes %lu\n"
            "procs_running %u\n"
            "procs_blocked 0\n",
            g_stats.sched_switches, g_stats.procs_created, running);
        return pos;
    }
    case PROC_CMDLINE:
        return (size_t)ksnprintf(buf, cap, "console=ttyS0 root=/dev/vda rw\n");
    case PROC_FILESYSTEMS:
        return (size_t)ksnprintf(buf, cap,
            "nodev\ttmpfs\n"
            "nodev\tproc\n"
            "nodev\tdevtmpfs\n"
            "nodev\tdevpts\n"
            "nodev\tmqueue\n"
            "\text4\n"
            "\text3\n"
            "\text2\n"
            "\tvfat\n"
            "\tmsdos\n"
            "\tminix\n");
    case PROC_LOADAVG:
        return (size_t)ksnprintf(buf, cap, "0.00 0.00 0.00 1/4 10\n");
    case PROC_VERSION:
        return (size_t)ksnprintf(buf, cap, "Linux version 6.1.0-astra (gcc) #1 AstraOS 2026\n");
    case PROC_SWAPS:
        return (size_t)ksnprintf(buf, cap, "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n");
    case PROC_CONFIG:
        return (size_t)ksnprintf(buf, cap,
            "CONFIG_64BIT=y\n"
            "CONFIG_SMP=y\n"
            "CONFIG_MMU=y\n"
            "CONFIG_POSIX_TIMERS=y\n"
            "CONFIG_POSIX_MQUEUE=y\n"
            "CONFIG_INOTIFY_USER=y\n"
            "CONFIG_TMPFS_XATTR=y\n"
            "CONFIG_EXT4_FS_XATTR=y\n"
            "CONFIG_FUTEX=y\n"
            "CONFIG_EPOLL=y\n"
            "CONFIG_SIGNALFD=y\n"
            "CONFIG_TIMERFD=y\n"
            "CONFIG_EVENTFD=y\n"
            "CONFIG_SYSVIPC=y\n"
            "CONFIG_SHMEM=y\n"
            "CONFIG_TMPFS=y\n"
            "CONFIG_MEMFD_CREATE=y\n"
            "CONFIG_PROC_FS=y\n"
            "CONFIG_EXT4_FS=y\n"
            "CONFIG_EXT2_FS=y\n"
            "CONFIG_VFAT_FS=y\n"
            "CONFIG_BLK_DEV_LOOP=y\n"
            "CONFIG_UNIX98_PTYS=y\n"
            "CONFIG_FILE_LOCKING=y\n"
            "CONFIG_UNIX=y\n"
            "CONFIG_INET=y\n"
            "CONFIG_NET=y\n"
            "CONFIG_MULTIUSER=y\n");
    case PROC_SYSVIPC_SHM:
        return procfs_dump_sysvipc_shm(buf, cap);
    case PROC_SYSVIPC_SEM:
        return procfs_dump_sysvipc_sem(buf, cap);
    case PROC_SYSVIPC_MSG:
        return procfs_dump_sysvipc_msg(buf, cap);
    case PROC_SYSCTL_FILE: {
        uint32_t idx = PROC_ARG(vn);
        if (idx >= ARRAY_SIZE(g_sysctls)) return 0;
        const sysctl_item_t *it = &g_sysctls[idx];
        if (it->dir_kind == PROC_SYS_KERNEL_DIR) {
            if (strcmp(it->name, "pid_max") == 0)     return (size_t)ksnprintf(buf, cap, "%u\n", g_pid_max);
            if (strcmp(it->name, "ns_last_pid") == 0) return (size_t)ksnprintf(buf, cap, "%d\n", (g_next_pid > 1) ? (g_next_pid - 1) : 1);
            if (strcmp(it->name, "shmmax") == 0)      return (size_t)ksnprintf(buf, cap, "%lu\n", (unsigned long)g_shmmax);
            if (strcmp(it->name, "hostname") == 0)    return (size_t)ksnprintf(buf, cap, "%s\n", g_hostname);
            if (strcmp(it->name, "domainname") == 0)  return (size_t)ksnprintf(buf, cap, "%s\n", g_domainname);
        } else if (it->dir_kind == PROC_SYS_FS_MQUEUE_DIR) {
            if (strcmp(it->name, "msg_max") == 0)     return (size_t)ksnprintf(buf, cap, "%u\n", g_mq_msg_max);
            if (strcmp(it->name, "msgsize_max") == 0) return (size_t)ksnprintf(buf, cap, "%u\n", g_mq_msgsize_max);
            if (strcmp(it->name, "queues_max") == 0)  return (size_t)ksnprintf(buf, cap, "%u\n", g_mq_queues_max);
        } else if (it->dir_kind == PROC_SYS_FS_INOTIFY_DIR) {
            if (strcmp(it->name, "max_user_watches") == 0)   return (size_t)ksnprintf(buf, cap, "%u\n", g_inotify_max_watches);
            if (strcmp(it->name, "max_user_instances") == 0) return (size_t)ksnprintf(buf, cap, "%u\n", g_inotify_max_instances);
            if (strcmp(it->name, "max_queued_events") == 0)  return (size_t)ksnprintf(buf, cap, "%u\n", g_inotify_max_queued);
        }
        size_t n = strlen(it->val);
        if (n >= cap) n = cap - 1;
        memcpy(buf, it->val, n);
        buf[n] = '\0';
        return n;
    }
    case PROC_ASTRA_STATS: {
        uint64_t bc_total = g_stats.bcache_hits + g_stats.bcache_misses;
        uint64_t bc_pct   = bc_total ? (g_stats.bcache_hits * 100ULL) / bc_total : 0;
        return (size_t)ksnprintf(buf, cap,
            "arch: %s\n"
            "cow_faults: %lu\n"
            "cow_fast_upgrades: %lu\n"
            "cow_page_copies: %lu\n"
            "fork_pages_shared: %lu\n"
            "demand_zero_faults: %lu\n"
            "file_mmap_faults: %lu\n"
            "bcache_hits: %lu\n"
            "bcache_misses: %lu\n"
            "bcache_hit_rate_pct: %lu\n"
            "bcache_prefetch_issued: %lu\n"
            "bcache_prefetch_hits: %lu\n"
            "bcache_writebacks: %lu\n"
            "sched_switches: %lu\n"
            "sched_eevdf_picks: %lu\n"
            "sched_io_boosts: %lu\n"
            "syscalls_total: %lu\n",
            ARCH_NAME,
            g_stats.cow_faults, g_stats.cow_fast_upgrades, g_stats.cow_page_copies,
            g_stats.fork_pages_shared, g_stats.demand_zero_faults, g_stats.file_mmap_faults,
            g_stats.bcache_hits, g_stats.bcache_misses, bc_pct,
            g_stats.bcache_prefetch_issued, g_stats.bcache_prefetch_hits,
            g_stats.bcache_writebacks, g_stats.sched_switches,
            g_stats.sched_eevdf_picks, g_stats.sched_io_boosts, g_stats.syscalls_total);
    }
    case PROC_PID_STAT: {
        proc_t *p = proc_resolve_target(vn);
        if (!p) return 0;
        char st_ch = (p->state == PROC_ZOMBIE) ? 'Z'
                   : (p->state == PROC_STOPPED) ? 'T'
                   : (p->state == PROC_SLEEPING ? 'S' : 'R');
        return (size_t)ksnprintf(buf, cap,
            "%d (%s) %c %d %d %d 0 -1 0 0 0 0 0 %lu %lu 0 0 %d %d 1 0 1 4096 10 0 0 0 0 0 0 0 0 0 0 0 0 0 17 0 0 0\n",
            p->pid, p->comm[0] ? p->comm : "task", st_ch, p->ppid, p->pgid, p->sid,
            (unsigned long)(p->utime_ns / 10000000ULL),
            (unsigned long)(p->stime_ns / 10000000ULL),
            20 + p->nice, p->nice);
    }
    case PROC_PID_STATUS: {
        proc_t *p = proc_resolve_target(vn);
        if (!p) return 0;
        const char *st_str = (p->state == PROC_ZOMBIE) ? "Z (zombie)"
                           : (p->state == PROC_STOPPED) ? "T (stopped)"
                           : (p->state == PROC_SLEEPING ? "S (sleeping)" : "R (running)");
        size_t vm_kb = 0;
        if (p->mm) {
            for (vma_t *v = p->mm->vmas; v; v = v->next) {
                vm_kb += (size_t)(v->end - v->start) / 1024;
            }
        }
        int threads = 0;
        for (int i = 0; i < MAX_PROCS; i++) {
            if (g_procs[i].state != PROC_UNUSED && g_procs[i].state != PROC_ZOMBIE &&
                g_procs[i].tgid == p->tgid) {
                threads++;
            }
        }
        if (threads < 1) threads = 1;
        size_t vm_lck_kb = p->mm ? (p->mm->locked_pages * PAGE_SIZE) / 1024 : 0;
        uint64_t cap_hex = (p->euid == 0) ? 0x000001ffffffffffULL : 0ULL;
        return (size_t)ksnprintf(buf, cap,
            "Name:\t%s\n"
            "State:\t%s\n"
            "Tgid:\t%d\n"
            "Pid:\t%d\n"
            "PPid:\t%d\n"
            "TracerPid:\t%d\n"
            "Uid:\t%u\t%u\t%u\t%u\n"
            "Gid:\t%u\t%u\t%u\t%u\n"
            "FDSize:\t%d\n"
            "VmSize:\t%8lu kB\n"
            "VmLck:\t%8lu kB\n"
            "VmRSS:\t%8lu kB\n"
            "Threads:\t%d\n"
            "SigPnd:\t%016lx\n"
            "SigBlk:\t%016lx\n"
            "CapInh:\t%016lx\n"
            "CapPrm:\t%016lx\n"
            "CapEff:\t%016lx\n"
            "CapBnd:\t000001ffffffffff\n",
            p->comm[0] ? p->comm : "task", st_str,
            p->tgid, p->pid, p->ppid, p->tracer_pid,
            p->uid, p->euid, p->suid, p->fsuid,
            p->gid, p->egid, p->sgid, p->fsgid,
            MAX_FD, vm_kb, vm_lck_kb, vm_kb, threads,
            p->sig_pending, p->sig_mask,
            0ULL, cap_hex, cap_hex);
    }
    case PROC_PID_CMDLINE: {
        proc_t *p = proc_resolve_target(vn);
        if (!p) return 0;
        const char *s = p->exe_path[0] ? p->exe_path : p->comm;
        size_t n = strlen(s);
        if (n + 1 >= cap) n = cap - 2;
        memcpy(buf, s, n);
        buf[n] = '\0';
        return n + 1;
    }
    case PROC_PID_COMM: {
        proc_t *p = proc_resolve_target(vn);
        if (!p) return 0;
        return (size_t)ksnprintf(buf, cap, "%s\n", p->comm[0] ? p->comm : "task");
    }
    case PROC_PID_OOM_ADJ: {
        proc_t *p = proc_resolve_target(vn);
        if (!p) return 0;
        return (size_t)ksnprintf(buf, cap, "%d\n", p->oom_score_adj);
    }
    case PROC_PID_MAPS: {
        proc_t *p = proc_resolve_target(vn);
        size_t pos = 0;
        if (p && p->mm) {
            for (vma_t *v = p->mm->vmas; v && pos + 80 < cap; v = v->next) {
                pos += (size_t)ksnprintf(buf + pos, cap - pos,
                    "%08lx-%08lx %c%c%c%c %08lx 00:00 0\n",
                    v->start, v->end,
                    (v->prot & VMA_PROT_READ) ? 'r' : '-',
                    (v->prot & VMA_PROT_WRITE) ? 'w' : '-',
                    (v->prot & VMA_PROT_EXEC) ? 'x' : '-',
                    (v->flags & VMA_MAP_SHARED) ? 's' : 'p',
                    (uint64_t)v->file_off);
            }
        }
        return pos;
    }
    case PROC_PID_SMAPS: {
        proc_t *p = proc_resolve_target(vn);
        size_t pos = 0;
        if (p && p->mm) {
            for (vma_t *v = p->mm->vmas; v && pos + 200 < cap; v = v->next) {
                size_t sz_kb = (size_t)(v->end - v->start) / 1024;
                size_t rss_pages = 0;
                for (vaddr_t va = v->start; va < v->end; va += PAGE_SIZE) {
                    pte_t *pte = arch_mmu_walk(p->mm->pgtbl_pa, va, false);
                    if (pte && arch_pte_is_valid(*pte)) rss_pages++;
                }
                size_t rss_kb = (rss_pages * PAGE_SIZE) / 1024;
                size_t lck_kb = (v->flags & VMA_LOCKED) ? rss_kb : 0;
                pos += (size_t)ksnprintf(buf + pos, cap - pos,
                    "%08lx-%08lx %c%c%c%c %08lx 00:00 0\n"
                    "Size:           %8lu kB\n"
                    "Rss:            %8lu kB\n"
                    "Pss:            %8lu kB\n"
                    "Locked:         %8lu kB\n",
                    v->start, v->end,
                    (v->prot & VMA_PROT_READ) ? 'r' : '-',
                    (v->prot & VMA_PROT_WRITE) ? 'w' : '-',
                    (v->prot & VMA_PROT_EXEC) ? 'x' : '-',
                    (v->flags & VMA_MAP_SHARED) ? 's' : 'p',
                    (uint64_t)v->file_off,
                    sz_kb, rss_kb, rss_kb, lck_kb);
            }
        }
        return pos;
    }
    case PROC_PID_FDINFO_FILE: {
        proc_t *p = proc_resolve_target(vn);
        if (!p || !p->fdt) return 0;
        file_t *f = fd_get(p->fdt, (int)PROC_ARG(vn));
        if (!f) return 0;
        size_t pos = (size_t)ksnprintf(buf, cap,
            "pos:\t%ld\nflags:\t0%o\nmnt_id:\t0\n",
            (long)f->offset, (unsigned int)f->flags);
        if (f->type == FILE_TYPE_INOTIFY && f->inotify && pos < cap) {
            pos += inotify_fdinfo(f->inotify, buf + pos, cap - pos);
        }
        return pos;
    }
    default:
        return 0;
    }
}

static ssize_t procfs_read(vnode_t *vn, void *buf, size_t len, off_t off) {
    size_t buf_cap = 16384;
    char *tmp = (char *)kmalloc(buf_cap);
    if (!tmp) return -ENOMEM;
    size_t total = procfs_generate(vn, tmp, buf_cap);
    if (off < 0 || (size_t)off >= total) {
        kfree(tmp);
        return 0;
    }
    size_t n = MIN(len, total - (size_t)off);
    memcpy(buf, tmp + off, n);
    kfree(tmp);
    return (ssize_t)n;
}

static ssize_t procfs_write(vnode_t *vn, const void *buf, size_t len, off_t off) {
    (void)off;
    enum proc_kind k = PROC_KIND(vn);
    proc_t *cur = proc_current();
    if (k == PROC_PID_OOM_ADJ) {
        proc_t *t = proc_resolve_target(vn);
        if (!t) return -ESRCH;
        char s[32];
        size_t n = MIN(len, sizeof(s) - 1);
        memcpy(s, buf, n);
        s[n] = '\0';
        char *p = s;
        while (*p == ' ' || *p == '\t') p++;
        bool neg = false;
        if (*p == '-') { neg = true; p++; }
        else if (*p == '+') p++;
        if (*p < '0' || *p > '9') return -EINVAL;
        int val = 0;
        while (*p >= '0' && *p <= '9') {
            val = val * 10 + (*p - '0');
            p++;
        }
        if (neg) val = -val;
        if (val < -1000 || val > 1000) return -EINVAL;
        if (val < t->oom_score_adj && cur && cur->euid != 0) return -EACCES;
        t->oom_score_adj = val;
        return (ssize_t)len;
    }
    if (k == PROC_SYSCTL_FILE) {
        if (cur && cur->euid != 0) return -EACCES;
        uint32_t idx = PROC_ARG(vn);
        if (idx >= ARRAY_SIZE(g_sysctls)) return -EINVAL;
        sysctl_item_t *it = &g_sysctls[idx];
        char tmp[64];
        size_t n = MIN(len, sizeof(tmp) - 1);
        memcpy(tmp, buf, n);
        tmp[n] = '\0';
        /* Strip trailing whitespace/newlines for parsing */
        size_t slen = n;
        while (slen > 0 && (tmp[slen - 1] == '\n' || tmp[slen - 1] == '\r' || tmp[slen - 1] == ' ' || tmp[slen - 1] == '\t')) {
            slen--;
        }
        char trimmed[64];
        memcpy(trimmed, tmp, slen);
        trimmed[slen] = '\0';

        if (it->dir_kind == PROC_SYS_KERNEL_DIR) {
            if (strcmp(it->name, "pid_max") == 0) {
                uint32_t v = 0;
                if (!parse_uint_str(trimmed, &v) || v < 301U || v > 4194304U) return -EINVAL;
                g_pid_max = v;
            } else if (strcmp(it->name, "ns_last_pid") == 0) {
                uint32_t v = 0;
                if (!parse_uint_str(trimmed, &v) || v >= g_pid_max) return -EINVAL;
                g_next_pid = (pid_t)(v + 1);
            } else if (strcmp(it->name, "shmmax") == 0) {
                uint64_t v64 = 0;
                if (!parse_u64_str(trimmed, &v64)) return -EINVAL;
                g_shmmax = (size_t)v64;
            } else if (strcmp(it->name, "hostname") == 0) {
                if (slen > 64) return -EINVAL;
                memcpy(g_hostname, trimmed, slen);
                g_hostname[slen] = '\0';
            } else if (strcmp(it->name, "domainname") == 0) {
                if (slen > 64) return -EINVAL;
                memcpy(g_domainname, trimmed, slen);
                g_domainname[slen] = '\0';
            }
        } else if (it->dir_kind == PROC_SYS_FS_MQUEUE_DIR) {
            uint32_t v = 0;
            if (!parse_uint_str(trimmed, &v) || v == 0) return -EINVAL;
            if (strcmp(it->name, "msg_max") == 0)     g_mq_msg_max = v;
            if (strcmp(it->name, "msgsize_max") == 0) g_mq_msgsize_max = v;
            if (strcmp(it->name, "queues_max") == 0)  g_mq_queues_max = v;
        } else if (it->dir_kind == PROC_SYS_FS_INOTIFY_DIR) {
            uint32_t v = 0;
            if (!parse_uint_str(trimmed, &v) || v == 0) return -EINVAL;
            if (strcmp(it->name, "max_user_watches") == 0)   g_inotify_max_watches = v;
            if (strcmp(it->name, "max_user_instances") == 0) g_inotify_max_instances = v;
            if (strcmp(it->name, "max_queued_events") == 0)  g_inotify_max_queued = v;
        }

        size_t copy_n = MIN(len, sizeof(it->val) - 2);
        memcpy(it->val, buf, copy_n);
        if (copy_n == 0 || it->val[copy_n - 1] != '\n') {
            it->val[copy_n++] = '\n';
        }
        it->val[copy_n] = '\0';
        return (ssize_t)len;
    }
    return -EACCES;
}

static int procfs_readlink(vnode_t *vn, char *buf, size_t max_len) {
    enum proc_kind k = PROC_KIND(vn);
    if (k == PROC_SELF_LINK || k == PROC_THREAD_SELF_LINK) {
        proc_t *p = proc_current();
        char s[32];
        pid_t id = p ? ((k == PROC_SELF_LINK) ? p->tgid : p->pid) : 1;
        int n = ksnprintf(s, sizeof(s), "%d", id);
        size_t c = MIN((size_t)n, max_len);
        memcpy(buf, s, c);
        return (int)c;
    }
    if (k == PROC_PID_EXE) {
        proc_t *p = proc_resolve_target(vn);
        if (!p) return -ENOENT;
        const char *exe = p->exe_path[0] ? p->exe_path : "/init";
        size_t n = MIN(strlen(exe), max_len);
        memcpy(buf, exe, n);
        return (int)n;
    }
    if (k == PROC_PID_CWD) {
        proc_t *p = proc_resolve_target(vn);
        if (!p) return -ENOENT;
        const char *cwd = p->cwd[0] ? p->cwd : "/";
        size_t n = MIN(strlen(cwd), max_len);
        memcpy(buf, cwd, n);
        return (int)n;
    }
    if (k == PROC_PID_ROOT) {
        size_t n = MIN(1ULL, max_len);
        if (n) buf[0] = '/';
        return (int)n;
    }
    if (k == PROC_PID_FD_LINK) {
        proc_t *p = proc_resolve_target(vn);
        if (!p || !p->fdt) return -ENOENT;
        file_t *f = fd_get(p->fdt, (int)PROC_ARG(vn));
        if (!f) return -ENOENT;
        const char *fp = f->path[0] ? f->path : "/dev/null";
        size_t n = MIN(strlen(fp), max_len);
        memcpy(buf, fp, n);
        return (int)n;
    }
    if (k == PROC_PID_NS_LINK) {
        uint32_t idx = PROC_ARG(vn);
        if (idx >= ARRAY_SIZE(g_ns_names)) return -ENOENT;
        char s[64];
        uint32_t ns_ino = 0xF0000000U + idx;
        int n = ksnprintf(s, sizeof(s), "%s:[%u]", g_ns_names[idx], ns_ino);
        size_t c = MIN((size_t)n, max_len);
        memcpy(buf, s, c);
        return (int)c;
    }
    return -EINVAL;
}

static int procfs_lookup(vnode_t *dir, const char *name, vnode_t **out) {
    enum proc_kind k = PROC_KIND(dir);
    pid_t pid = PROC_PID(dir);

    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        vnode_ref(dir);
        *out = dir;
        return 0;
    }

    if (k == PROC_ROOT) {
        if (strcmp(name, "meminfo") == 0)     { *out = proc_make_vnode(PROC_MEMINFO, S_IFREG | 0444, 10); return 0; }
        if (strcmp(name, "cpuinfo") == 0)     { *out = proc_make_vnode(PROC_CPUINFO, S_IFREG | 0444, 11); return 0; }
        if (strcmp(name, "uptime") == 0)      { *out = proc_make_vnode(PROC_UPTIME, S_IFREG | 0444, 12); return 0; }
        if (strcmp(name, "mounts") == 0)      { *out = proc_make_vnode(PROC_MOUNTS, S_IFREG | 0444, 13); return 0; }
        if (strcmp(name, "stat") == 0)        { *out = proc_make_vnode(PROC_STAT, S_IFREG | 0444, 14); return 0; }
        if (strcmp(name, "astra_stats") == 0) { *out = proc_make_vnode(PROC_ASTRA_STATS, S_IFREG | 0444, 15); return 0; }
        if (strcmp(name, "cmdline") == 0)     { *out = proc_make_vnode(PROC_CMDLINE, S_IFREG | 0444, 16); return 0; }
        if (strcmp(name, "filesystems") == 0) { *out = proc_make_vnode(PROC_FILESYSTEMS, S_IFREG | 0444, 17); return 0; }
        if (strcmp(name, "loadavg") == 0)     { *out = proc_make_vnode(PROC_LOADAVG, S_IFREG | 0444, 18); return 0; }
        if (strcmp(name, "version") == 0)     { *out = proc_make_vnode(PROC_VERSION, S_IFREG | 0444, 19); return 0; }
        if (strcmp(name, "swaps") == 0)       { *out = proc_make_vnode(PROC_SWAPS, S_IFREG | 0444, 20); return 0; }
        if (strcmp(name, "config") == 0)      { *out = proc_make_vnode(PROC_CONFIG, S_IFREG | 0444, 25); return 0; }
        if (strcmp(name, "sys") == 0)         { *out = proc_make_vnode(PROC_SYS_DIR, S_IFDIR | 0555, 21); return 0; }
        if (strcmp(name, "sysvipc") == 0)     { *out = proc_make_vnode(PROC_SYSVIPC_DIR, S_IFDIR | 0555, 22); return 0; }
        if (strcmp(name, "self") == 0)        { *out = proc_make_vnode(PROC_SELF_LINK, S_IFLNK | 0777, 23); return 0; }
        if (strcmp(name, "thread-self") == 0) { *out = proc_make_vnode(PROC_THREAD_SELF_LINK, S_IFLNK | 0777, 24); return 0; }

        uint32_t npid = 0;
        if (parse_uint_str(name, &npid) && npid > 0) {
            proc_t *t = proc_find((pid_t)npid);
            if (!t) return -ENOENT;
            *out = proc_make_vnode_ex(PROC_PID_DIR, (pid_t)npid, 0, S_IFDIR | 0555,
                                      0x100000ULL + (ino_t)t->proc_gen);
            return *out ? 0 : -ENOMEM;
        }
        return -ENOENT;
    }

    if (k == PROC_SYS_DIR) {
        if (strcmp(name, "kernel") == 0) { *out = proc_make_vnode(PROC_SYS_KERNEL_DIR, S_IFDIR | 0555, 101); return 0; }
        if (strcmp(name, "fs") == 0)     { *out = proc_make_vnode(PROC_SYS_FS_DIR, S_IFDIR | 0555, 102); return 0; }
        if (strcmp(name, "vm") == 0)     { *out = proc_make_vnode(PROC_SYS_VM_DIR, S_IFDIR | 0555, 103); return 0; }
        return -ENOENT;
    }

    if (k == PROC_SYS_FS_DIR) {
        if (strcmp(name, "mqueue") == 0)  { *out = proc_make_vnode(PROC_SYS_FS_MQUEUE_DIR, S_IFDIR | 0555, 104); return 0; }
        if (strcmp(name, "inotify") == 0) { *out = proc_make_vnode(PROC_SYS_FS_INOTIFY_DIR, S_IFDIR | 0555, 105); return 0; }
    }

    if (k == PROC_SYS_KERNEL_DIR || k == PROC_SYS_FS_DIR || k == PROC_SYS_VM_DIR ||
        k == PROC_SYS_FS_MQUEUE_DIR || k == PROC_SYS_FS_INOTIFY_DIR) {
        for (uint32_t i = 0; i < ARRAY_SIZE(g_sysctls); i++) {
            if (g_sysctls[i].dir_kind == k && strcmp(g_sysctls[i].name, name) == 0) {
                *out = proc_make_vnode_ex(PROC_SYSCTL_FILE, 0, i, S_IFREG | 0644, 200 + i);
                return *out ? 0 : -ENOMEM;
            }
        }
        return -ENOENT;
    }

    if (k == PROC_SYSVIPC_DIR) {
        if (strcmp(name, "shm") == 0) { *out = proc_make_vnode(PROC_SYSVIPC_SHM, S_IFREG | 0444, 301); return 0; }
        if (strcmp(name, "sem") == 0) { *out = proc_make_vnode(PROC_SYSVIPC_SEM, S_IFREG | 0444, 302); return 0; }
        if (strcmp(name, "msg") == 0) { *out = proc_make_vnode(PROC_SYSVIPC_MSG, S_IFREG | 0444, 303); return 0; }
        return -ENOENT;
    }

    if (k == PROC_PID_DIR) {
        proc_t *t = proc_resolve_target(dir);
        if (!t) return -ENOENT;
        ino_t base_ino = (ino_t)(20000 + pid * 32);
        if (strcmp(name, "exe") == 0)           { *out = proc_make_vnode_ex(PROC_PID_EXE, pid, 0, S_IFLNK | 0777, base_ino + 1); return 0; }
        if (strcmp(name, "maps") == 0)          { *out = proc_make_vnode_ex(PROC_PID_MAPS, pid, 0, S_IFREG | 0444, base_ino + 2); return 0; }
        if (strcmp(name, "smaps") == 0)         { *out = proc_make_vnode_ex(PROC_PID_SMAPS, pid, 0, S_IFREG | 0444, base_ino + 12); return 0; }
        if (strcmp(name, "stat") == 0)          { *out = proc_make_vnode_ex(PROC_PID_STAT, pid, 0, S_IFREG | 0444, base_ino + 3); return 0; }
        if (strcmp(name, "status") == 0)        { *out = proc_make_vnode_ex(PROC_PID_STATUS, pid, 0, S_IFREG | 0444, base_ino + 4); return 0; }
        if (strcmp(name, "cmdline") == 0)       { *out = proc_make_vnode_ex(PROC_PID_CMDLINE, pid, 0, S_IFREG | 0444, base_ino + 5); return 0; }
        if (strcmp(name, "comm") == 0)          { *out = proc_make_vnode_ex(PROC_PID_COMM, pid, 0, S_IFREG | 0644, base_ino + 6); return 0; }
        if (strcmp(name, "mounts") == 0)        { *out = proc_make_vnode_ex(PROC_PID_MOUNTS, pid, 0, S_IFREG | 0444, base_ino + 7); return 0; }
        if (strcmp(name, "cwd") == 0)           { *out = proc_make_vnode_ex(PROC_PID_CWD, pid, 0, S_IFLNK | 0777, base_ino + 8); return 0; }
        if (strcmp(name, "root") == 0)          { *out = proc_make_vnode_ex(PROC_PID_ROOT, pid, 0, S_IFLNK | 0777, base_ino + 9); return 0; }
        if (strcmp(name, "oom_score_adj") == 0) { *out = proc_make_vnode_ex(PROC_PID_OOM_ADJ, pid, 0, S_IFREG | 0644, base_ino + 10); return 0; }
        if (strcmp(name, "fd") == 0)            { *out = proc_make_vnode_ex(PROC_PID_FD_DIR, pid, 0, S_IFDIR | 0500, base_ino + 11); return 0; }
        if (strcmp(name, "fdinfo") == 0)        { *out = proc_make_vnode_ex(PROC_PID_FDINFO_DIR, pid, 0, S_IFDIR | 0500, base_ino + 13); return 0; }
        if (strcmp(name, "ns") == 0)            { *out = proc_make_vnode_ex(PROC_PID_NS_DIR, pid, 0, S_IFDIR | 0511, base_ino + 14); return 0; }
        if (strcmp(name, "task") == 0)          { *out = proc_make_vnode_ex(PROC_PID_TASK_DIR, pid, 0, S_IFDIR | 0555, base_ino + 15); return 0; }
        return -ENOENT;
    }

    if (k == PROC_PID_TASK_DIR) {
        proc_t *t = proc_resolve_target(dir);
        if (!t) return -ENOENT;
        uint32_t tid = 0;
        if (parse_uint_str(name, &tid) && tid > 0) {
            proc_t *th = proc_find((pid_t)tid);
            if (!th || th->tgid != t->tgid) return -ENOENT;
            *out = proc_make_vnode_ex(PROC_PID_DIR, (pid_t)tid, 0, S_IFDIR | 0555,
                                      0x100000ULL + (ino_t)th->proc_gen);
            return *out ? 0 : -ENOMEM;
        }
        return -ENOENT;
    }

    if (k == PROC_PID_NS_DIR) {
        proc_t *t = proc_resolve_target(dir);
        if (!t) return -ENOENT;
        for (uint32_t i = 0; i < ARRAY_SIZE(g_ns_names); i++) {
            if (strcmp(name, g_ns_names[i]) == 0) {
                *out = proc_make_vnode_ex(PROC_PID_NS_LINK, pid, i, S_IFLNK | 0777, 0xF0000000ULL + i);
                return *out ? 0 : -ENOMEM;
            }
        }
        return -ENOENT;
    }

    if (k == PROC_PID_FD_DIR) {
        proc_t *t = proc_resolve_target(dir);
        if (!t || !t->fdt) return -ENOENT;
        uint32_t fd = 0;
        if (!parse_uint_str(name, &fd) || fd >= MAX_FD) return -ENOENT;
        if (!fd_get(t->fdt, (int)fd)) return -ENOENT;
        *out = proc_make_vnode_ex(PROC_PID_FD_LINK, pid, fd, S_IFLNK | 0700, 100000 + pid * 1024 + fd);
        return *out ? 0 : -ENOMEM;
    }

    if (k == PROC_PID_FDINFO_DIR) {
        proc_t *t = proc_resolve_target(dir);
        if (!t || !t->fdt) return -ENOENT;
        uint32_t fd = 0;
        if (!parse_uint_str(name, &fd) || fd >= MAX_FD) return -ENOENT;
        if (!fd_get(t->fdt, (int)fd)) return -ENOENT;
        *out = proc_make_vnode_ex(PROC_PID_FDINFO_FILE, pid, fd, S_IFREG | 0400, 200000 + pid * 1024 + fd);
        return *out ? 0 : -ENOMEM;
    }

    return -ENOENT;
}

static int procfs_readdir(vnode_t *dir, off_t *off, char *name_out, size_t name_max,
                          ino_t *ino_out, uint8_t *type_out) {
    static const char *root_names[] = {
        ".", "..", "meminfo", "cpuinfo", "uptime", "mounts", "stat",
        "astra_stats", "cmdline", "filesystems", "loadavg", "version",
        "swaps", "sys", "sysvipc", "self"
    };
    static const uint8_t root_types[] = {
        DT_DIR, DT_DIR, DT_REG, DT_REG, DT_REG, DT_REG, DT_REG,
        DT_REG, DT_REG, DT_REG, DT_REG, DT_REG,
        DT_REG, DT_DIR, DT_DIR, DT_LNK
    };
    enum proc_kind k = PROC_KIND(dir);
    size_t idx = (size_t)*off;

    if (k == PROC_ROOT) {
        if (idx < ARRAY_SIZE(root_names)) {
            strncpy(name_out, root_names[idx], name_max - 1);
            name_out[name_max - 1] = '\0';
            *ino_out = 10 + idx;
            *type_out = root_types[idx];
            *off = (off_t)(idx + 1);
            return 1;
        }
        /* List live PIDs after static entries */
        size_t pi = idx - ARRAY_SIZE(root_names);
        while (pi < MAX_PROCS) {
            if (g_procs[pi].state != PROC_UNUSED && g_procs[pi].pid > 0) {
                ksnprintf(name_out, name_max, "%d", g_procs[pi].pid);
                *ino_out = 10000 + (ino_t)g_procs[pi].pid;
                *type_out = DT_DIR;
                *off = (off_t)(ARRAY_SIZE(root_names) + pi + 1);
                return 1;
            }
            pi++;
        }
        return 0;
    }

    if (k == PROC_SYS_DIR) {
        static const char *sys_names[] = { ".", "..", "kernel", "fs", "vm" };
        if (idx >= ARRAY_SIZE(sys_names)) return 0;
        strncpy(name_out, sys_names[idx], name_max - 1);
        name_out[name_max - 1] = '\0';
        *ino_out = 100 + idx;
        *type_out = DT_DIR;
        *off = (off_t)(idx + 1);
        return 1;
    }

    if (k == PROC_SYS_KERNEL_DIR || k == PROC_SYS_FS_DIR || k == PROC_SYS_VM_DIR ||
        k == PROC_SYS_FS_MQUEUE_DIR || k == PROC_SYS_FS_INOTIFY_DIR) {
        if (idx == 0) { strncpy(name_out, ".", name_max); *ino_out = dir->ino; *type_out = DT_DIR; *off = 1; return 1; }
        if (idx == 1) { strncpy(name_out, "..", name_max); *ino_out = (k == PROC_SYS_FS_MQUEUE_DIR || k == PROC_SYS_FS_INOTIFY_DIR) ? 102 : 21; *type_out = DT_DIR; *off = 2; return 1; }
        size_t cur = 2;
        if (k == PROC_SYS_FS_DIR) {
            if (idx == 2) { strncpy(name_out, "mqueue", name_max); *ino_out = 104; *type_out = DT_DIR; *off = 3; return 1; }
            if (idx == 3) { strncpy(name_out, "inotify", name_max); *ino_out = 105; *type_out = DT_DIR; *off = 4; return 1; }
            cur = 4;
        }
        for (size_t i = 0; i < ARRAY_SIZE(g_sysctls); i++) {
            if (g_sysctls[i].dir_kind == k) {
                if (cur == idx) {
                    strncpy(name_out, g_sysctls[i].name, name_max - 1);
                    name_out[name_max - 1] = '\0';
                    *ino_out = 200 + i;
                    *type_out = DT_REG;
                    *off = (off_t)(idx + 1);
                    return 1;
                }
                cur++;
            }
        }
        return 0;
    }

    if (k == PROC_PID_NS_DIR) {
        if (idx == 0) { strncpy(name_out, ".", name_max); *ino_out = dir->ino; *type_out = DT_DIR; *off = 1; return 1; }
        if (idx == 1) { strncpy(name_out, "..", name_max); *ino_out = dir->ino - 14; *type_out = DT_DIR; *off = 2; return 1; }
        size_t ni = idx - 2;
        if (ni >= ARRAY_SIZE(g_ns_names)) return 0;
        strncpy(name_out, g_ns_names[ni], name_max - 1);
        name_out[name_max - 1] = '\0';
        *ino_out = 0xF0000000ULL + ni;
        *type_out = DT_LNK;
        *off = (off_t)(idx + 1);
        return 1;
    }

    if (k == PROC_PID_TASK_DIR) {
        proc_t *t = proc_resolve_target(dir);
        if (!t) return 0;
        if (idx == 0) { strncpy(name_out, ".", name_max); *ino_out = dir->ino; *type_out = DT_DIR; *off = 1; return 1; }
        if (idx == 1) { strncpy(name_out, "..", name_max); *ino_out = dir->ino - 15; *type_out = DT_DIR; *off = 2; return 1; }
        size_t pi = idx - 2;
        while (pi < MAX_PROCS) {
            if (g_procs[pi].state != PROC_UNUSED && g_procs[pi].state != PROC_ZOMBIE &&
                g_procs[pi].pid > 0 && g_procs[pi].tgid == t->tgid) {
                ksnprintf(name_out, name_max, "%d", g_procs[pi].pid);
                *ino_out = 0x100000ULL + (ino_t)g_procs[pi].proc_gen;
                *type_out = DT_DIR;
                *off = (off_t)(pi + 3);
                return 1;
            }
            pi++;
        }
        return 0;
    }

    if (k == PROC_PID_FD_DIR || k == PROC_PID_FDINFO_DIR) {
        proc_t *t = proc_resolve_target(dir);
        if (!t || !t->fdt) return 0;
        if (idx == 0) { strncpy(name_out, ".", name_max); *ino_out = dir->ino; *type_out = DT_DIR; *off = 1; return 1; }
        if (idx == 1) { strncpy(name_out, "..", name_max); *ino_out = dir->ino - ((k == PROC_PID_FD_DIR) ? 11 : 13); *type_out = DT_DIR; *off = 2; return 1; }
        int fd = (int)(idx - 2);
        while (fd < MAX_FD) {
            if (t->fdt->entries[fd].file) {
                ksnprintf(name_out, name_max, "%d", fd);
                *ino_out = ((k == PROC_PID_FD_DIR) ? 100000 : 200000) + (ino_t)t->pid * 1024 + (ino_t)fd;
                *type_out = (k == PROC_PID_FD_DIR) ? DT_LNK : DT_REG;
                *off = (off_t)(fd + 3);
                return 1;
            }
            fd++;
        }
        return 0;
    }

    return 0;
}

static int procfs_stat(vnode_t *vn, struct kstat *st) {
    memset(st, 0, sizeof(*st));
    st->st_dev = vn->dev;
    st->st_ino = vn->ino;
    st->st_mode = vn->mode;
    st->st_nlink = vn->nlink;
    st->st_uid = vn->uid;
    st->st_gid = vn->gid;
    st->st_blksize = 4096;
    return 0;
}

static void procfs_release(vnode_t *vn) { kfree(vn); }

static const vnode_ops_t procfs_ops = {
    .read     = procfs_read,
    .write    = procfs_write,
    .lookup   = procfs_lookup,
    .readdir  = procfs_readdir,
    .readlink = procfs_readlink,
    .stat     = procfs_stat,
    .release  = procfs_release,
};

vnode_t *procfs_create_root(void) {
    return proc_make_vnode(PROC_ROOT, S_IFDIR | 0555, 1);
}
