#include "fs.h"
#include "mm.h"
#include "proc.h"
#include "arch.h"
#include "console.h"
#include "string.h"
#include "stats.h"
#include "errno.h"

/*
 * /proc Virtual Filesystem (procfs)
 * Exposes Linux-compatible /proc entries (meminfo, cpuinfo, uptime, mounts, stat,
 * self/exe, self/maps, self/stat) AND AstraOS innovation telemetry (/proc/astra_stats).
 */

enum proc_kind {
    PROC_ROOT = 1,
    PROC_MEMINFO,
    PROC_CPUINFO,
    PROC_UPTIME,
    PROC_MOUNTS,
    PROC_STAT,
    PROC_ASTRA_STATS,
    PROC_SELF_DIR,
    PROC_SELF_EXE,
    PROC_SELF_MAPS,
    PROC_SELF_STAT,
};

static const vnode_ops_t procfs_ops;

static vnode_t *proc_make_vnode(enum proc_kind k, mode_t mode, ino_t ino) {
    vnode_t *vn = (vnode_t *)kzalloc(sizeof(vnode_t));
    if (!vn) return NULL;
    vn->ino = ino;
    vn->mode = mode;
    vn->nlink = S_ISDIR(mode) ? 2 : 1;
    vn->dev = 3;
    vn->refcount = 1;
    vn->ops = &procfs_ops;
    vn->fs_data = (void *)(uintptr_t)k;
    return vn;
}

static size_t procfs_generate(enum proc_kind k, char *buf, size_t cap) {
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
            "SwapTotal:             0 kB\n"
            "SwapFree:              0 kB\n",
            total_kb, free_kb, free_kb);
    }
    case PROC_CPUINFO:
        return (size_t)ksnprintf(buf, cap,
            "processor\t: 0\n"
            "isa\t\t: %s\n"
            "model name\t: AstraOS Dual-Arch Virtual CPU\n"
            "BogoMIPS\t: 1000.00\n\n",
            ARCH_NAME);
    case PROC_UPTIME: {
        uint64_t ns = arch_time_ns();
        uint64_t sec = ns / 1000000000ULL;
        uint64_t cs  = (ns % 1000000000ULL) / 10000000ULL;
        return (size_t)ksnprintf(buf, cap, "%lu.%02lu %lu.%02lu\n", sec, cs, sec, cs);
    }
    case PROC_MOUNTS:
        return (size_t)ksnprintf(buf, cap,
            "/dev/vda / ext4 rw,relatime 0 0\n"
            "devfs /dev devtmpfs rw 0 0\n"
            "tmpfs /dev/shm tmpfs rw 0 0\n"
            "proc /proc proc rw 0 0\n"
            "tmpfs /tmp tmpfs rw 0 0\n");
    case PROC_STAT:
        return (size_t)ksnprintf(buf, cap,
            "cpu  100 0 50 1000 0 0 0 0 0 0\n"
            "cpu0 100 0 50 1000 0 0 0 0 0 0\n"
            "ctxt %lu\n"
            "processes %lu\n"
            "procs_running 1\n"
            "procs_blocked 0\n",
            g_stats.sched_switches, g_stats.procs_created);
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
    case PROC_SELF_STAT: {
        proc_t *p = proc_current();
        return (size_t)ksnprintf(buf, cap,
            "%d (%s) R %d %d %d 0 -1 0 0 0 0 0 1 1 0 0 20 0 1 0 1 4096 10 0 0 0 0 0 0 0 0 0 0 0 0 0 17 0 0 0\n",
            p ? p->pid : 1, p ? p->comm : "init", p ? p->ppid : 0, p ? p->pgid : 1, p ? p->sid : 1);
    }
    case PROC_SELF_MAPS: {
        proc_t *p = proc_current();
        size_t pos = 0;
        if (p && p->mm) {
            for (vma_t *v = p->mm->vmas; v && pos + 80 < cap; v = v->next) {
                pos += (size_t)ksnprintf(buf + pos, cap - pos,
                    "%012lx-%012lx %c%c%c%c %08lx 00:00 0\n",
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
    default:
        return 0;
    }
}

static ssize_t procfs_read(vnode_t *vn, void *buf, size_t len, off_t off) {
    enum proc_kind k = (enum proc_kind)(uintptr_t)vn->fs_data;
    char tmp[2048];
    size_t total = procfs_generate(k, tmp, sizeof(tmp));
    if (off < 0 || (size_t)off >= total) return 0;
    size_t n = MIN(len, total - (size_t)off);
    memcpy(buf, tmp + off, n);
    return (ssize_t)n;
}

static int procfs_readlink(vnode_t *vn, char *buf, size_t max_len) {
    enum proc_kind k = (enum proc_kind)(uintptr_t)vn->fs_data;
    if (k == PROC_SELF_EXE) {
        proc_t *p = proc_current();
        const char *exe = (p && p->exe_path[0]) ? p->exe_path : "/init";
        size_t n = MIN(strlen(exe), max_len);
        memcpy(buf, exe, n);
        return (int)n;
    }
    return -EINVAL;
}

static int procfs_lookup(vnode_t *dir, const char *name, vnode_t **out) {
    enum proc_kind k = (enum proc_kind)(uintptr_t)dir->fs_data;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        vnode_ref(dir); *out = dir; return 0;
    }
    if (k == PROC_ROOT) {
        if (strcmp(name, "meminfo") == 0)     { *out = proc_make_vnode(PROC_MEMINFO, S_IFREG | 0444, 10); return 0; }
        if (strcmp(name, "cpuinfo") == 0)     { *out = proc_make_vnode(PROC_CPUINFO, S_IFREG | 0444, 11); return 0; }
        if (strcmp(name, "uptime") == 0)      { *out = proc_make_vnode(PROC_UPTIME, S_IFREG | 0444, 12); return 0; }
        if (strcmp(name, "mounts") == 0)      { *out = proc_make_vnode(PROC_MOUNTS, S_IFREG | 0444, 13); return 0; }
        if (strcmp(name, "stat") == 0)        { *out = proc_make_vnode(PROC_STAT, S_IFREG | 0444, 14); return 0; }
        if (strcmp(name, "astra_stats") == 0) { *out = proc_make_vnode(PROC_ASTRA_STATS, S_IFREG | 0444, 15); return 0; }
        if (strcmp(name, "self") == 0 || (name[0] >= '1' && name[0] <= '9')) {
            *out = proc_make_vnode(PROC_SELF_DIR, S_IFDIR | 0555, 20);
            return 0;
        }
    } else if (k == PROC_SELF_DIR) {
        if (strcmp(name, "exe") == 0)  { *out = proc_make_vnode(PROC_SELF_EXE, S_IFLNK | 0777, 21); return 0; }
        if (strcmp(name, "maps") == 0) { *out = proc_make_vnode(PROC_SELF_MAPS, S_IFREG | 0444, 22); return 0; }
        if (strcmp(name, "stat") == 0) { *out = proc_make_vnode(PROC_SELF_STAT, S_IFREG | 0444, 23); return 0; }
        if (strcmp(name, "cmdline") == 0) { *out = proc_make_vnode(PROC_SELF_STAT, S_IFREG | 0444, 24); return 0; }
    }
    return -ENOENT;
}

static int procfs_readdir(vnode_t *dir, off_t *off, char *name_out, size_t name_max,
                          ino_t *ino_out, uint8_t *type_out) {
    static const char *root_names[] = { ".", "..", "meminfo", "cpuinfo", "uptime", "mounts", "stat", "astra_stats", "self" };
    enum proc_kind k = (enum proc_kind)(uintptr_t)dir->fs_data;
    if (k == PROC_ROOT) {
        size_t idx = (size_t)*off;
        if (idx >= ARRAY_SIZE(root_names)) return 0;
        strncpy(name_out, root_names[idx], name_max - 1);
        name_out[name_max - 1] = '\0';
        *ino_out = 10 + idx;
        *type_out = (idx < 2 || idx == 8) ? DT_DIR : DT_REG;
        *off = (off_t)(idx + 1);
        return 1;
    }
    return 0;
}

static int procfs_stat(vnode_t *vn, struct kstat *st) {
    memset(st, 0, sizeof(*st));
    st->st_dev = vn->dev;
    st->st_ino = vn->ino;
    st->st_mode = vn->mode;
    st->st_nlink = vn->nlink;
    st->st_blksize = 4096;
    return 0;
}

static void procfs_release(vnode_t *vn) { kfree(vn); }

static const vnode_ops_t procfs_ops = {
    .read     = procfs_read,
    .lookup   = procfs_lookup,
    .readdir  = procfs_readdir,
    .readlink = procfs_readlink,
    .stat     = procfs_stat,
    .release  = procfs_release,
};

vnode_t *procfs_create_root(void) {
    return proc_make_vnode(PROC_ROOT, S_IFDIR | 0555, 1);
}
