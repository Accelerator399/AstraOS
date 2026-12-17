#ifndef ASTRA_STATS_H
#define ASTRA_STATS_H

#include "types.h"

/*
 * Real-time Kernel Telemetry for AstraOS Innovation Verification
 * Exposed to userspace via /proc/astra_stats and printed on shutdown.
 */
typedef struct astra_stats {
    /* VMM: CoW & Demand Paging */
    uint64_t cow_faults;
    uint64_t cow_fast_upgrades;   /* Single-owner CoW promotion without copying */
    uint64_t cow_page_copies;     /* Actual CoW page copies performed */
    uint64_t demand_zero_faults;  /* Lazy anonymous / heap / stack faults */
    uint64_t file_mmap_faults;    /* Lazy file-backed mmap faults */
    uint64_t fork_pages_shared;   /* Pages shared across fork via CoW */

    /* Adaptive Block Cache & Read-Ahead */
    uint64_t bcache_hits;
    uint64_t bcache_misses;
    uint64_t bcache_prefetch_issued;
    uint64_t bcache_prefetch_hits;
    uint64_t bcache_writebacks;
    uint64_t blk_reads;
    uint64_t blk_writes;

    /* EEVDF Scheduler & IPC */
    uint64_t sched_switches;
    uint64_t sched_eevdf_picks;
    uint64_t sched_io_boosts;
    uint64_t timer_irqs;
    uint64_t syscalls_total;
    uint64_t procs_created;
    uint64_t execs_total;
} astra_stats_t;

extern astra_stats_t g_stats;

#endif /* ASTRA_STATS_H */
