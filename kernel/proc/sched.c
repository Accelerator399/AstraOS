#include "proc.h"
#include "arch.h"
#include "console.h"
#include "string.h"
#include "stats.h"

/*
 * EEVDF-Inspired Virtual-Deadline & Latency-Aware Scheduler
 *
 * Innovation:
 *  - Computes virtual runtime (vruntime), virtual eligibility against avg_vruntime,
 *    and earliest virtual deadline (vdeadline = vruntime + slice_ns * NICE0_W / weight).
 *  - Grants latency-sensitive I/O / pipe / futex wakeup boost (short 2ms slice) so
 *    interactive pipelines and IPC workloads enjoy low bounded tail latency.
 *  - Supports toggling `sched_set_mode_rr(true)` for quantitative EEVDF vs RR comparison.
 */

#define NICE0_WEIGHT     1024ULL
#define DEFAULT_SLICE_NS 4000000ULL  /* 4 ms */
#define BOOST_SLICE_NS   1500000ULL  /* 1.5 ms for I/O-boosted tasks */

static context_t g_sched_ctx;
static bool      g_rr_mode = false;
static int       g_rr_cursor = 0;
static uint64_t  g_min_vruntime = 0;

static uint32_t nice_to_weight(int nice) {
    if (nice < -20) nice = -20;
    if (nice > 19)  nice = 19;
    /* Approximate Linux prio_to_weight curve (~1.25^(-nice) * 1024) */
    uint64_t w = NICE0_WEIGHT;
    if (nice < 0) {
        for (int i = 0; i < -nice; i++) w = (w * 5) / 4;
    } else if (nice > 0) {
        for (int i = 0; i < nice; i++) w = (w * 4) / 5;
    }
    return (uint32_t)(w < 15 ? 15 : w);
}

void sched_init(void) {
    g_min_vruntime = 0;
    g_rr_cursor = 0;
    g_rr_mode = false;
}

void sched_set_mode_rr(bool rr_mode) {
    g_rr_mode = rr_mode;
}

static void update_vdeadline(proc_t *p) {
    uint64_t slice = p->io_boost ? BOOST_SLICE_NS : p->slice_ns;
    if (p->weight == 0) p->weight = (uint32_t)NICE0_WEIGHT;
    p->vdeadline = p->vruntime + (slice * NICE0_WEIGHT) / p->weight;
}

void sched_enqueue(proc_t *p) {
    if (!p) return;
    p->weight = nice_to_weight(p->nice);
    if (p->slice_ns == 0) p->slice_ns = DEFAULT_SLICE_NS;
    if (p->vruntime < g_min_vruntime) {
        p->vruntime = g_min_vruntime;
    }
    update_vdeadline(p);
    p->state = PROC_RUNNABLE;
}

static void wakeup_timers(uint64_t now_ns) {
    for (int i = 0; i < MAX_PROCS; i++) {
        proc_t *p = &g_procs[i];
        if (p->state == PROC_UNUSED || p->state == PROC_ZOMBIE) continue;

        /* Check ITIMER_REAL (SIGALRM) */
        if (p->itimer_real_expire_ns && now_ns >= p->itimer_real_expire_ns) {
            if (p->itimer_real_interval_ns) {
                p->itimer_real_expire_ns = now_ns + p->itimer_real_interval_ns;
            } else {
                p->itimer_real_expire_ns = 0;
            }
            proc_send_signal(p, SIGALRM);
        }

        /* Wake sleeping tasks whose timeout expired */
        if (p->state == PROC_SLEEPING && p->sleep_until_ns && now_ns >= p->sleep_until_ns) {
            p->sleep_until_ns = 0;
            p->wait_chan = NULL;
            p->io_boost = true;
            sched_enqueue(p);
        }
    }
}

void sched_tick(uint64_t now_ns) {
    wakeup_timers(now_ns);
    if (g_current && g_current->state == PROC_RUNNING) {
        uint64_t delta = (now_ns > g_current->last_run_ns) ? (now_ns - g_current->last_run_ns) : 0;
        g_current->last_run_ns = now_ns;
        g_current->utime_ns += delta;
        if (g_current->weight == 0) g_current->weight = (uint32_t)NICE0_WEIGHT;
        g_current->vruntime += (delta * NICE0_WEIGHT) / g_current->weight;
        g_current->io_boost = false;
        update_vdeadline(g_current);
        g_current->need_resched = true;
    }
}

static proc_t *pick_next_eevdf(void) {
    uint64_t sum_v = 0;
    uint64_t min_v = ~0ULL;
    int runnable_cnt = 0;

    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i].state == PROC_RUNNABLE) {
            uint64_t v = g_procs[i].vruntime;
            if (v < min_v) min_v = v;
            sum_v += v;
            runnable_cnt++;
        }
    }
    if (runnable_cnt == 0) return NULL;
    if (min_v > g_min_vruntime) g_min_vruntime = min_v;

    if (g_rr_mode) {
        for (int step = 0; step < MAX_PROCS; step++) {
            int idx = (g_rr_cursor + step) % MAX_PROCS;
            if (g_procs[idx].state == PROC_RUNNABLE) {
                g_rr_cursor = (idx + 1) % MAX_PROCS;
                return &g_procs[idx];
            }
        }
        return NULL;
    }

    uint64_t avg_v = sum_v / (uint64_t)runnable_cnt;
    proc_t *best = NULL;
    proc_t *fallback = NULL;

    for (int i = 0; i < MAX_PROCS; i++) {
        proc_t *p = &g_procs[i];
        if (p->state != PROC_RUNNABLE) continue;
        if (!fallback || p->vdeadline < fallback->vdeadline) fallback = p;
        /* Eligibility criterion: vruntime <= avg_vruntime (or I/O boosted) */
        if (p->vruntime <= avg_v || p->io_boost) {
            if (!best || p->vdeadline < best->vdeadline) {
                best = p;
            }
        }
    }
    g_stats.sched_eevdf_picks++;
    return best ? best : fallback;
}

void sched_yield(void) {
    proc_t *p = g_current;
    if (!p) return;
    bool was_irq = arch_irq_enabled();
    arch_disable_irq();
    uint64_t now = arch_time_ns();
    if (p->state == PROC_RUNNING) {
        uint64_t delta = (now > p->last_run_ns) ? (now - p->last_run_ns) : 0;
        p->last_run_ns = now;
        p->stime_ns += delta;
        if (p->weight == 0) p->weight = (uint32_t)NICE0_WEIGHT;
        p->vruntime += (delta * NICE0_WEIGHT) / p->weight;
        update_vdeadline(p);
        p->state = PROC_RUNNABLE;
    }
    arch_fpu_save(p->fpu_state);
    arch_context_switch(&p->ctx, &g_sched_ctx);
    /* Resumed */
    if (g_current && g_current->mm) {
        arch_pgtbl_switch(g_current->mm->pgtbl_pa);
    }
    arch_fpu_restore(p->fpu_state);
    if (was_irq) arch_enable_irq();
}

void sched_sleep(void *chan, uint64_t timeout_ns) {
    proc_t *p = g_current;
    if (!p) return;
    bool was_irq = arch_irq_enabled();
    arch_disable_irq();
    p->wait_chan = chan;
    p->sleep_until_ns = timeout_ns ? (arch_time_ns() + timeout_ns) : 0;
    p->state = PROC_SLEEPING;
    arch_fpu_save(p->fpu_state);
    arch_context_switch(&p->ctx, &g_sched_ctx);
    if (g_current && g_current->mm) {
        arch_pgtbl_switch(g_current->mm->pgtbl_pa);
    }
    arch_fpu_restore(p->fpu_state);
    if (was_irq) arch_enable_irq();
}

void sched_wake_n(void *chan, int max_wake) {
    if (!chan) return;
    int woken = 0;
    for (int i = 0; i < MAX_PROCS; i++) {
        proc_t *p = &g_procs[i];
        if (p->state == PROC_SLEEPING && p->wait_chan == chan) {
            p->wait_chan = NULL;
            p->sleep_until_ns = 0;
            p->io_boost = true;
            g_stats.sched_io_boosts++;
            sched_enqueue(p);
            woken++;
            if (max_wake > 0 && woken >= max_wake) break;
        }
    }
}

void sched_wake(void *chan) {
    sched_wake_n(chan, 0);
}

void sched_run(void) {
    for (;;) {
        arch_disable_irq();
        wakeup_timers(arch_time_ns());
        proc_t *next = pick_next_eevdf();
        if (!next) {
            /* Dynamic one-shot high-resolution wakeup timer for sleeping tasks */
            uint64_t now = arch_time_ns();
            uint64_t earliest = 0;
            for (int i = 0; i < MAX_PROCS; i++) {
                proc_t *p = &g_procs[i];
                if (p->state == PROC_SLEEPING && p->sleep_until_ns) {
                    if (earliest == 0 || p->sleep_until_ns < earliest) {
                        earliest = p->sleep_until_ns;
                    }
                }
                if (p->state != PROC_UNUSED && p->state != PROC_ZOMBIE && p->itimer_real_expire_ns) {
                    if (earliest == 0 || p->itimer_real_expire_ns < earliest) {
                        earliest = p->itimer_real_expire_ns;
                    }
                }
            }
            if (earliest > 0) {
                uint64_t delta = (earliest > now) ? (earliest - now) : 50000ULL;
                if (delta < 50000ULL) delta = 50000ULL;       /* 50 us floor */
                if (delta > 1000000ULL) delta = 1000000ULL;   /* 1 ms ceiling */
                arch_timer_set_next(delta);
            }
            /* No runnable process right now: enable interrupts and wait for timer tick */
            arch_enable_irq();
#if defined(ARCH_RISCV64)
            asm volatile("wfi");
#elif defined(ARCH_LOONGARCH64)
            asm volatile("idle 0");
#endif
            continue;
        }

        g_current = next;
        next->state = PROC_RUNNING;
        next->last_run_ns = arch_time_ns();
        next->need_resched = false;
        g_stats.sched_switches++;

        if (next->mm) {
            arch_pgtbl_switch(next->mm->pgtbl_pa);
        }
        arch_context_switch(&g_sched_ctx, &next->ctx);
        g_current = NULL;
    }
}
