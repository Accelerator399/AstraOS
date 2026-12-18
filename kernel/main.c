#include "arch.h"
#include "console.h"
#include "mm.h"
#include "blk.h"
#include "bcache.h"
#include "fs.h"
#include "ext4.h"
#include "proc.h"
#include "string.h"
#include "stats.h"

/*
 * AstraOS — Clean-Slate Dual-Architecture OS Kernel Entry & Contest Suite Runner
 */

static void print_banner(void) {
    kprintf("\n");
    kprintf("============================================================\n");
    kprintf("  AstraOS v1.0 (%s) — Clean-Slate Dual-Arch OS Kernel\n", ARCH_NAME);
    kprintf("  Features: Unified HAL | CoW + Demand Paging | LRU-2 BCache\n");
    kprintf("            Native R/W EXT4 | EEVDF Virtual-Deadline Sched\n");
    kprintf("============================================================\n");
}

static void print_telemetry(void) {
    uint64_t bc_total = g_stats.bcache_hits + g_stats.bcache_misses;
    uint64_t bc_pct   = bc_total ? (g_stats.bcache_hits * 100ULL) / bc_total : 0;
    kprintf("\n[AstraOS Telemetry (%s)]\n", ARCH_NAME);
    kprintf("  VMM CoW    : shared=%lu faults=%lu fast_promote=%lu copies=%lu\n",
            g_stats.fork_pages_shared, g_stats.cow_faults,
            g_stats.cow_fast_upgrades, g_stats.cow_page_copies);
    kprintf("  VMM Demand : zero_faults=%lu file_mmap_faults=%lu\n",
            g_stats.demand_zero_faults, g_stats.file_mmap_faults);
    kprintf("  BCache     : hits=%lu misses=%lu hit_rate=%lu%% prefetch=%lu (hits=%lu) wb=%lu\n",
            g_stats.bcache_hits, g_stats.bcache_misses, bc_pct,
            g_stats.bcache_prefetch_issued, g_stats.bcache_prefetch_hits, g_stats.bcache_writebacks);
    kprintf("  Scheduler  : switches=%lu eevdf_picks=%lu io_boosts=%lu timer_irqs=%lu\n",
            g_stats.sched_switches, g_stats.sched_eevdf_picks,
            g_stats.sched_io_boosts, g_stats.timer_irqs);
    kprintf("  Tasks      : created=%lu execs=%lu syscalls=%lu free_pages=%lu\n",
            g_stats.procs_created, g_stats.execs_total, g_stats.syscalls_total,
            pmm_free_pages_count());
}

static int run_one_cmd(const char *path, const char *const argv[], const char *cwd) {
    static const char *const default_env[] = {
        "PATH=/musl:/glibc:/bin:/usr/bin:.",
        "HOME=/",
        "TERM=vt100",
        NULL
    };
    pid_t pid = proc_spawn_kernel_exec(path, argv, default_env, cwd);
    if (pid < 0) {
        kprintf("[runner] Failed to spawn %s (cwd=%s): err=%d\n", path, cwd, pid);
        return -1;
    }
    int status = 0;
    proc_wait4(pid, (vaddr_t)(uintptr_t)&status, 0, 0);
    return (status >> 8) & 0xFF;
}

static bool file_exists(const char *path) {
    vnode_t *vn = NULL;
    if (vfs_lookup_path("/", path, true, &vn, NULL) == 0) {
        vnode_unref(vn);
        return true;
    }
    return false;
}

static void run_script_group(const char *scope, const char *script_name) {
    char script_path[MAX_PATH];
    char cwd[MAX_PATH];
    char bb_path[MAX_PATH];

    if (strcmp(scope, "root") == 0) {
        strcpy(cwd, "/");
        ksnprintf(script_path, sizeof(script_path), "/%s", script_name);
        strcpy(bb_path, file_exists("/musl/busybox") ? "/musl/busybox" : "/busybox");
    } else {
        ksnprintf(cwd, sizeof(cwd), "/%s", scope);
        ksnprintf(script_path, sizeof(script_path), "/%s/%s", scope, script_name);
        ksnprintf(bb_path, sizeof(bb_path), "/%s/busybox", scope);
    }

    if (!file_exists(script_path)) return;

    const char *argv[] = { bb_path, "sh", script_path, NULL };
    uint64_t t0 = arch_time_ns();
    int code = run_one_cmd(bb_path, argv, cwd);
    uint64_t ms = (arch_time_ns() - t0) / 1000000ULL;
    kprintf("[AstraOS] Finished %s/%s (exit=%d, %lu ms)\n", scope, script_name, code, ms);
    proc_kill_all_except(1);
}

void contest_runner_main(void) {
    /* Verify EXT4 root is mounted and inspect official suites */
    static const char *const scopes[] = { "musl", "glibc" };

    /* Run /musl and /glibc functional suites first (fast, high-value) */
    static const char *const func_scripts[] = {
        "basic_testcode.sh",
        "busybox_testcode.sh",
        "lua_testcode.sh",
        "libctest_testcode.sh",
    };

    /* Check root-level scripts first (in case an official test disk places scripts at /) */
    bool ran_any = false;
    for (size_t s = 0; s < ARRAY_SIZE(func_scripts); s++) {
        char p[MAX_PATH];
        ksnprintf(p, sizeof(p), "/%s", func_scripts[s]);
        if (file_exists(p)) {
            run_script_group("root", func_scripts[s]);
            ran_any = true;
        }
    }

    /* Phase 1: Run all functional suites for both musl and glibc */
    for (size_t sc = 0; sc < ARRAY_SIZE(scopes); sc++) {
        for (size_t s = 0; s < ARRAY_SIZE(func_scripts); s++) {
            char p[MAX_PATH];
            ksnprintf(p, sizeof(p), "/%s/%s", scopes[sc], func_scripts[s]);
            if (file_exists(p)) {
                run_script_group(scopes[sc], func_scripts[s]);
                ran_any = true;
            }
        }
    }

    /* Phase 2: Run performance/latency benchmarks for both musl and glibc */
    static const char *const bench_order[][2] = {
        { "musl",  "iozone_testcode.sh" },
        { "glibc", "iozone_testcode.sh" },
        { "musl",  "cyclictest_testcode.sh" },
        { "glibc", "cyclictest_testcode.sh" },
        { "musl",  "libcbench_testcode.sh" },
    };
    for (size_t i = 0; i < ARRAY_SIZE(bench_order); i++) {
        char p[MAX_PATH];
        ksnprintf(p, sizeof(p), "/%s/%s", bench_order[i][0], bench_order[i][1]);
        if (file_exists(p)) {
            run_script_group(bench_order[i][0], bench_order[i][1]);
            ran_any = true;
        }
    }

    if (!ran_any) {
        kprintf("[AstraOS] No *_testcode.sh found on EXT4 disk.\n");
    }

    print_telemetry();
    ext4_sync();
    kprintf("AstraOS: all suites complete, shutting down.\n");
}

void kmain(uint64_t arg0, uint64_t arg1) {
    (void)arg0;
    (void)arg1;

    arch_early_init();
    console_init();
    print_banner();

    /* 1. Initialize Physical Memory & Kernel Heap */
    paddr_t s0 = 0, e0 = 0, s1 = 0, e1 = 0;
    arch_mem_regions(&s0, &e0, &s1, &e1);
    pmm_init(s0, e0, s1, e1);
    heap_init();

    /* 2. Initialize Traps & Timer */
    arch_init_trap();
    arch_init_timer();

    /* 3. Initialize Block Cache & VirtIO-blk Driver */
    bcache_init(2048); /* 8 MiB Adaptive LRU-2 Block Cache */
    if (arch_blk_init() < 0) {
        kpanic("No VirtIO block device found!");
    }

    /* 4. Mount Unified VFS: EXT4 root, /dev, /proc, /tmp, /var/tmp */
    vfs_init();
    vnode_t *ext4_root = ext4_mount(blk_get_primary());
    if (!ext4_root) {
        kpanic("Failed to mount EXT4 root filesystem!");
    }
    vfs_mount("/", "ext4", ext4_root);
    vnode_unref(ext4_root);

    vnode_t *dev_root = devfs_create_root();
    vfs_mount("/dev", "devtmpfs", dev_root);
    vnode_unref(dev_root);

    vnode_t *shm_root = tmpfs_create_root();
    vfs_mount("/dev/shm", "tmpfs", shm_root);
    vnode_unref(shm_root);

    vnode_t *proc_root = procfs_create_root();
    vfs_mount("/proc", "proc", proc_root);
    vnode_unref(proc_root);

    vnode_t *tmp_root = tmpfs_create_root();
    vfs_mount("/tmp", "tmpfs", tmp_root);
    vnode_unref(tmp_root);

    vnode_t *vartmp_root = tmpfs_create_root();
    vfs_mount("/var/tmp", "tmpfs", vartmp_root);
    vnode_unref(vartmp_root);

    vnode_t *loc_root = runtimefs_create_locale_root();
    vfs_mount("/usr/lib/locale", "tmpfs", loc_root);
    vfs_mount("/usr/lib64/locale", "tmpfs", loc_root);
    vnode_unref(loc_root);

    /* 5. Initialize Process Subsystem & EEVDF Scheduler */
    sched_init();
    proc_init();

    /* Enter scheduler loop (never returns) */
    sched_run();
}
