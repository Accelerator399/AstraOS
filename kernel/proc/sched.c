#include "proc.h"
#include "syscall.h"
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
 *  - Uses 2-level summary bitmasks (32-bit summary + 64-bit leaf masks) and O(1)
 *    1-task / 2-task exact EEVDF fast paths to eliminate full-bitmap scans.
 *  - 512-bucket intrusive doubly-linked FIFO wait queues give O(1) wakeup & futex
 *    operations even with hundreds of sleeping tasks (hackbench / lat_ctx 96).
 *  - Strict RT priority band (SCHED_FIFO / SCHED_RR, priority 1..99) with hybrid
 *    halt-poll idle (C0-poll <=5 ms RT tail; wfi/idle until 2 ms before longer deadlines).
 *  - Supports toggling `sched_set_mode_rr(true)` for quantitative EEVDF vs RR comparison.
 */

#define NICE0_WEIGHT     1024ULL
#define DEFAULT_SLICE_NS SCHED_DEFAULT_SLICE_NS /* 24 ms */
#define BOOST_SLICE_NS   4000000ULL             /* 4 ms IPC latency nudge */
#define BM_WORDS         ((MAX_PROCS + 63) / 64)
#define CHAN_HASH_SIZE   512
#define GRP_HASH_SIZE    256

_Static_assert(BM_WORDS <= 32, "BM_WORDS exceeds 32-bit summary mask");

static bool      g_rr_mode = false;
static int       g_rr_cursor = 0;
static int       g_rt_cursor = 0;
static uint64_t  g_min_vruntime = 0;
#define g_next_timer_ns (cpu_this()->next_timer_ns)
uint64_t         g_rt_timer_earliest_ns = 0;
static int32_t   g_pm_qos_zero_refs = 0;
static uint64_t  g_sleep_seq = 0;
static volatile int g_rt_poller_cpu = -1;
static volatile uint32_t g_sched_wake_seq = 0U;

#if defined(ARCH_LOONGARCH64)
extern void la_cpu_idle(void);
#endif

static uint64_t  g_bm_runnable[BM_WORDS];
static uint64_t  g_bm_rt_runnable[BM_WORDS];
static uint64_t  g_bm_timer[BM_WORDS];
static uint64_t  g_bm_rt_timer[BM_WORDS];
static uint64_t  g_bm_multi_wait[BM_WORDS];
static uint32_t  g_sm_runnable = 0;
static uint32_t  g_sm_rt_runnable = 0;
static uint32_t  g_sm_timer = 0;
static uint32_t  g_sm_rt_timer = 0;
static uint32_t  g_sm_multi_wait = 0;
static uint32_t  g_runnable_cnt = 0;
static uint32_t  g_rt_runnable_cnt = 0;

static void     *g_tracked_chan[MAX_PROCS];
static void     *g_tracked_extra[MAX_PROCS][MAX_WAIT_CHANS];
static uint8_t   g_tracked_extra_cnt[MAX_PROCS];
static uint16_t  g_chan_waiters[CHAN_HASH_SIZE];
static int16_t   g_chan_head[CHAN_HASH_SIZE];
static int16_t   g_chan_tail[CHAN_HASH_SIZE];
static int16_t   g_chan_prev[MAX_PROCS];
static int16_t   g_chan_next[MAX_PROCS];

static pid_t     g_tracked_grp[MAX_PROCS];
static uint16_t  g_grp_cnt[GRP_HASH_SIZE];
static uint32_t  g_active_groups = 0;

static inline uint32_t chan_hash(const void *c) {
    uintptr_t x = (uintptr_t)c;
    return (uint32_t)(((x >> 4) ^ (x >> 13) ^ (x >> 22)) & (CHAN_HASH_SIZE - 1));
}

static inline void chan_list_remove(int idx, void *chan) {
    uint32_t h = chan_hash(chan);
    int16_t prev = g_chan_prev[idx];
    int16_t next = g_chan_next[idx];
    if (prev >= 0) g_chan_next[prev] = next;
    else           g_chan_head[h] = next;
    if (next >= 0) g_chan_prev[next] = prev;
    else           g_chan_tail[h] = prev;
    g_chan_prev[idx] = -1;
    g_chan_next[idx] = -1;
    if (g_chan_waiters[h] > 0) g_chan_waiters[h]--;
}

static inline void chan_list_append(int idx, void *chan) {
    uint32_t h = chan_hash(chan);
    int16_t tail = g_chan_tail[h];
    g_chan_prev[idx] = tail;
    g_chan_next[idx] = -1;
    if (tail >= 0) g_chan_next[tail] = (int16_t)idx;
    else           g_chan_head[h] = (int16_t)idx;
    g_chan_tail[h] = (int16_t)idx;
    g_chan_waiters[h]++;
}

static void sched_rearm_timer(uint64_t now_ns, bool force);

uint64_t proc_itimer_now_ns(const proc_t *p, int which, uint64_t wall_now) {
    if (which == 0 || !p) return wall_now;
    uint64_t t = p->utime_ns + p->stime_ns;
    if (p == g_current && p->state == PROC_RUNNING && wall_now > p->last_run_ns) {
        t += (wall_now - p->last_run_ns);
    }
    return t;
}

void sched_sync_proc(proc_t *p) {
    if (!p) return;
    int idx = (int)(p - g_procs);
    if (idx < 0 || idx >= MAX_PROCS) return;
    int w = idx >> 6;
    uint64_t bit = 1ULL << (idx & 63);
    uint32_t wbit = 1U << w;

    bool is_runnable    = (p->state == PROC_RUNNABLE);
    bool is_rt_runnable = (is_runnable && p->sched_priority > 0);
    bool is_sleeping    = (p->state == PROC_SLEEPING);
    bool is_alive       = (p->state != PROC_UNUSED && p->state != PROC_ZOMBIE);
    bool has_sleep_to   = (is_sleeping && p->sleep_until_ns != 0);
    bool has_itimer     = (p->itimer_expire_ns[0] != 0 || p->itimer_expire_ns[1] != 0 || p->itimer_expire_ns[2] != 0);
    bool has_timer      = has_sleep_to || (is_alive && has_itimer);
    bool has_rt_timer   = (has_sleep_to && p->sched_priority > 0);

    bool was_runnable    = (g_bm_runnable[w] & bit) != 0;
    bool was_rt_runnable = (g_bm_rt_runnable[w] & bit) != 0;
    bool had_rt_timer    = (g_bm_rt_timer[w] & bit) != 0;

    if (is_runnable != was_runnable) {
        if (is_runnable) {
            g_bm_runnable[w] |= bit;
            g_sm_runnable |= wbit;
            g_runnable_cnt++;
        } else {
            g_bm_runnable[w] &= ~bit;
            if (g_bm_runnable[w] == 0) g_sm_runnable &= ~wbit;
            if (g_runnable_cnt > 0) g_runnable_cnt--;
        }
    }

    if (is_rt_runnable != was_rt_runnable) {
        if (is_rt_runnable) {
            g_bm_rt_runnable[w] |= bit;
            g_sm_rt_runnable |= wbit;
            g_rt_runnable_cnt++;
        } else {
            g_bm_rt_runnable[w] &= ~bit;
            if (g_bm_rt_runnable[w] == 0) g_sm_rt_runnable &= ~wbit;
            if (g_rt_runnable_cnt > 0) g_rt_runnable_cnt--;
        }
    }

    if (has_timer) {
        g_bm_timer[w] |= bit;
        g_sm_timer |= wbit;
    } else if (g_bm_timer[w] & bit) {
        g_bm_timer[w] &= ~bit;
        if (g_bm_timer[w] == 0) g_sm_timer &= ~wbit;
    }

    if (has_rt_timer) {
        g_bm_rt_timer[w] |= bit;
        g_sm_rt_timer |= wbit;
    } else if (had_rt_timer) {
        g_bm_rt_timer[w] &= ~bit;
        if (g_bm_rt_timer[w] == 0) g_sm_rt_timer &= ~wbit;
    }

    if (__builtin_expect(has_rt_timer || had_rt_timer, 0)) {
        uint64_t earliest = 0;
        uint32_t sm = g_sm_rt_timer;
        while (sm) {
            int rw = astra_ctz64((uint64_t)sm);
            sm &= sm - 1U;
            uint64_t rm = g_bm_rt_timer[rw];
            while (rm) {
                int rb = astra_ctz64(rm);
                rm &= rm - 1;
                proc_t *rp = &g_procs[(rw << 6) + rb];
                if (rp->state == PROC_SLEEPING && rp->sleep_until_ns) {
                    if (earliest == 0 || rp->sleep_until_ns < earliest) {
                        earliest = rp->sleep_until_ns;
                    }
                }
            }
        }
        if (__builtin_expect(g_smp_online_cpus > 1U, 0)) {
            __atomic_store_n(&g_rt_timer_earliest_ns, earliest, __ATOMIC_RELEASE);
        } else {
            g_rt_timer_earliest_ns = earliest;
        }
    }

    void *new_chan = is_sleeping ? p->wait_chan : NULL;
    void *old_chan = g_tracked_chan[idx];
    if (old_chan != new_chan) {
        if (old_chan) chan_list_remove(idx, old_chan);
        if (new_chan) chan_list_append(idx, new_chan);
        g_tracked_chan[idx] = new_chan;
    }

    uint8_t new_ec = is_sleeping ? p->wait_chan_cnt : 0;
    uint8_t old_ec = g_tracked_extra_cnt[idx];
    if (__builtin_expect((old_ec | new_ec) != 0, 0)) {
        for (uint8_t i = 0; i < old_ec; i++) {
            void *ec = g_tracked_extra[idx][i];
            if (ec) {
                uint32_t h = chan_hash(ec);
                if (g_chan_waiters[h] > 0) g_chan_waiters[h]--;
                g_tracked_extra[idx][i] = NULL;
            }
        }
        if (new_ec > MAX_WAIT_CHANS) new_ec = MAX_WAIT_CHANS;
        for (uint8_t i = 0; i < new_ec; i++) {
            void *ec = p->wait_chans[i];
            g_tracked_extra[idx][i] = ec;
            if (ec) {
                uint32_t h = chan_hash(ec);
                g_chan_waiters[h]++;
            }
        }
        g_tracked_extra_cnt[idx] = new_ec;
        if (new_ec > 0) {
            g_bm_multi_wait[w] |= bit;
            g_sm_multi_wait |= wbit;
        } else if (g_bm_multi_wait[w] & bit) {
            g_bm_multi_wait[w] &= ~bit;
            if (g_bm_multi_wait[w] == 0) g_sm_multi_wait &= ~wbit;
        }
    }

    bool is_normal_active = ((p->state == PROC_RUNNABLE || p->state == PROC_RUNNING) &&
                             p->sched_priority == 0);
    pid_t new_grp = is_normal_active ? p->sched_group : 0;
    pid_t old_grp = g_tracked_grp[idx];
    if (old_grp != new_grp) {
        if (old_grp > 0) {
            uint32_t h = (uint32_t)old_grp & (GRP_HASH_SIZE - 1U);
            if (g_grp_cnt[h] > 0) {
                g_grp_cnt[h]--;
                if (g_grp_cnt[h] == 0 && g_active_groups > 0) g_active_groups--;
            }
        }
        if (new_grp > 0) {
            uint32_t h = (uint32_t)new_grp & (GRP_HASH_SIZE - 1U);
            if (g_grp_cnt[h] == 0) g_active_groups++;
            g_grp_cnt[h]++;
        }
        g_tracked_grp[idx] = new_grp;
    }

    if (__builtin_expect(is_alive && has_itimer, 0)) {
        uint64_t now = arch_time_ns();
        bool need_rearm = false;
        if (p->itimer_expire_ns[0] && g_next_timer_ns > p->itimer_expire_ns[0] + 20000ULL) {
            need_rearm = true;
        }
        if (p == g_current && p->state == PROC_RUNNING) {
            for (int k = 1; k <= 2; k++) {
                if (p->itimer_expire_ns[k]) {
                    uint64_t cur_t = proc_itimer_now_ns(p, k, now);
                    uint64_t exp_w = (p->itimer_expire_ns[k] > cur_t) ? (now + (p->itimer_expire_ns[k] - cur_t)) : now;
                    if (g_next_timer_ns > exp_w + 20000ULL) need_rearm = true;
                }
            }
        }
        if (need_rearm) sched_rearm_timer(now, false);
    }
}

static inline uint32_t effective_weight(const proc_t *p) {
    uint32_t w = p->weight ? p->weight : (uint32_t)NICE0_WEIGHT;
    if (g_active_groups > 1U && p->sched_group > 0) {
        uint32_t n = g_grp_cnt[(uint32_t)p->sched_group & (GRP_HASH_SIZE - 1U)];
        if (n > 1U) {
            w = w / n;
            if (w < 2U) w = 2U;
        }
    }
    return w;
}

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
    g_rt_cursor = 0;
    for (int i = 0; i < MAX_CPUS; i++) {
        g_cpus[i].next_timer_ns = 0;
        g_cpus[i].prev_task = NULL;
    }
    g_rt_timer_earliest_ns = 0;
    g_pm_qos_zero_refs = 0;
    g_sleep_seq = 0;
    g_rt_poller_cpu = -1;
    g_sched_wake_seq = 0U;
    g_rr_mode = false;
    memset(g_bm_runnable, 0, sizeof(g_bm_runnable));
    memset(g_bm_rt_runnable, 0, sizeof(g_bm_rt_runnable));
    memset(g_bm_timer, 0, sizeof(g_bm_timer));
    memset(g_bm_rt_timer, 0, sizeof(g_bm_rt_timer));
    memset(g_bm_multi_wait, 0, sizeof(g_bm_multi_wait));
    g_sm_runnable = 0;
    g_sm_rt_runnable = 0;
    g_sm_timer = 0;
    g_sm_rt_timer = 0;
    g_sm_multi_wait = 0;
    g_runnable_cnt = 0;
    g_rt_runnable_cnt = 0;
    memset(g_tracked_chan, 0, sizeof(g_tracked_chan));
    memset(g_tracked_extra, 0, sizeof(g_tracked_extra));
    memset(g_tracked_extra_cnt, 0, sizeof(g_tracked_extra_cnt));
    memset(g_chan_waiters, 0, sizeof(g_chan_waiters));
    for (int i = 0; i < CHAN_HASH_SIZE; i++) {
        g_chan_head[i] = -1;
        g_chan_tail[i] = -1;
    }
    for (int i = 0; i < MAX_PROCS; i++) {
        g_chan_prev[i] = -1;
        g_chan_next[i] = -1;
    }
    memset(g_tracked_grp, 0, sizeof(g_tracked_grp));
    memset(g_grp_cnt, 0, sizeof(g_grp_cnt));
    g_active_groups = 0;
    arch_fpu_reset();
}

void sched_finalize_prev_slow(void) {
    cpu_local_t *cpu = cpu_this();
    proc_t *prev = cpu->prev_task;
    if (prev) {
        cpu->prev_task = NULL;
        __atomic_store_n(&prev->on_cpu, (int8_t)-1, __ATOMIC_RELEASE);
        if (prev->state == PROC_RUNNABLE && g_smp_online_cpus > 1U) {
            __atomic_fetch_add(&g_sched_wake_seq, 1U, __ATOMIC_RELEASE);
            int other_id = cpu->cpu_id ^ 1;
            cpu_local_t *other = &g_cpus[other_id];
            if (__atomic_load_n(&other->online, __ATOMIC_ACQUIRE) &&
                __atomic_load_n(&other->idle, __ATOMIC_ACQUIRE) &&
                (prev->cpu_affinity_mask & (1U << other_id))) {
                arch_send_ipi(other_id, IPI_RESCHED);
            }
        }
    }
}

void sched_affinity_changed(proc_t *p) {
    if (g_smp_online_cpus <= 1U || !p || p->state != PROC_RUNNABLE) return;
    __atomic_fetch_add(&g_sched_wake_seq, 1U, __ATOMIC_RELEASE);
    int other_id = cpu_id() ^ 1;
    cpu_local_t *other = &g_cpus[other_id];
    if (__atomic_load_n(&other->online, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&other->idle, __ATOMIC_ACQUIRE) &&
        (p->cpu_affinity_mask & (1U << other_id))) {
        arch_send_ipi(other_id, IPI_RESCHED);
    }
}

static inline bool proc_can_run_on(const proc_t *p, int cid) {
    if (__builtin_expect(g_smp_online_cpus <= 1U, 1)) return true;
    return (p->on_cpu < 0 || p->on_cpu == cid) &&
           ((p->cpu_affinity_mask & (1U << cid)) != 0U);
}

void sched_set_mode_rr(bool rr_mode) {
    g_rr_mode = rr_mode;
}

static inline uint64_t scale_vtime(uint64_t t, uint32_t ew) {
    return (ew == NICE0_WEIGHT) ? t : (t * NICE0_WEIGHT) / ew;
}

static void update_vdeadline(proc_t *p) {
    uint64_t slice = p->io_boost ? BOOST_SLICE_NS
                                 : (p->slice_ns ? p->slice_ns : DEFAULT_SLICE_NS);
    uint32_t ew = effective_weight(p);
    p->vdeadline = p->vruntime + scale_vtime(slice, ew);
}

static inline bool any_normal_runnable_other_than(int skip_idx) {
    uint32_t normal_cnt = g_runnable_cnt - g_rt_runnable_cnt;
    if (normal_cnt == 0) return false;
    if (skip_idx >= 0) {
        int w = skip_idx >> 6;
        uint64_t bit = 1ULL << (skip_idx & 63);
        if ((g_bm_runnable[w] & ~g_bm_rt_runnable[w]) & bit) {
            return normal_cnt > 1U;
        }
    }
    return true;
}

bool sched_has_other_runnable(const proc_t *self) {
    if (g_runnable_cnt == 0) return false;
    if (self && self >= g_procs && self < g_procs + MAX_PROCS) {
        int idx = (int)(self - g_procs);
        if (g_bm_runnable[idx >> 6] & (1ULL << (idx & 63))) {
            return g_runnable_cnt > 1U;
        }
    }
    return true;
}

uint32_t sched_runnable_count(void) {
    return g_runnable_cnt;
}

static __attribute__((noinline)) void sched_kick_other_cpu(proc_t *p, bool sync_wake) {
    __atomic_fetch_add(&g_sched_wake_seq, 1U, __ATOMIC_RELEASE);
    int cid = cpu_id();
    int other_id = cid ^ 1;
    cpu_local_t *other = &g_cpus[other_id];
    if (__atomic_load_n(&other->online, __ATOMIC_ACQUIRE) &&
        (p->cpu_affinity_mask & (1U << other_id))) {
        if (__atomic_load_n(&other->idle, __ATOMIC_ACQUIRE)) {
            bool cur_running = (g_current != NULL && g_current->state == PROC_RUNNING);
            bool must_kick = !(p->cpu_affinity_mask & (1U << cid)) ||
                             (g_runnable_cnt >= 2U) ||
                             (!sync_wake && cur_running) ||
                             (p->sched_priority > 0 &&
                              ((cur_running && g_current->sched_priority == 0) ||
                               g_rt_runnable_cnt >= 2U));
            if (must_kick) {
                arch_send_ipi(other_id, IPI_RESCHED);
            }
        } else if (other->current && p->sched_priority > other->current->sched_priority) {
            other->current->need_resched = true;
            arch_send_ipi(other_id, IPI_RESCHED);
        }
    }
}

static void sched_enqueue_ex(proc_t *p, bool sync_wake) {
    if (!p) return;
    bool was_irq = arch_irq_enabled();
    arch_disable_irq();
    p->weight = nice_to_weight(p->nice);
    if (p->slice_ns == 0) p->slice_ns = DEFAULT_SLICE_NS;
    uint64_t now = 0;
    if (g_current && g_current != p && g_current->state == PROC_RUNNING &&
        g_current->sched_priority == 0 && p->sched_priority == 0 &&
        !any_normal_runnable_other_than(-1)) {
        now = arch_time_ns();
        uint64_t delta = (now > g_current->last_run_ns) ? (now - g_current->last_run_ns) : 0;
        g_current->last_run_ns = now;
        g_current->stime_ns += delta;
        if (g_current->weight == 0) g_current->weight = (uint32_t)NICE0_WEIGHT;
        uint32_t ew = effective_weight(g_current);
        g_current->vruntime += scale_vtime(delta, ew);
        if (g_current->vruntime > g_min_vruntime) g_min_vruntime = g_current->vruntime;
        update_vdeadline(g_current);
    }
    if (p->vruntime < g_min_vruntime) {
        p->vruntime = g_min_vruntime;
    }
    p->state = PROC_RUNNABLE;
    sched_sync_proc(p);
    update_vdeadline(p);
    if (g_current && g_current != p) {
        if (p->sched_priority > g_current->sched_priority) {
            g_current->need_resched = true;
        }
        if (!now) now = arch_time_ns();
        if (g_next_timer_ns > now + 1000000ULL + 20000ULL) {
            sched_rearm_timer(now, false);
        }
    }
    if (__builtin_expect(g_smp_online_cpus > 1U, 0)) {
        sched_kick_other_cpu(p, sync_wake);
    }
    if (was_irq) arch_enable_irq();
}

void sched_enqueue(proc_t *p) {
    sched_enqueue_ex(p, false);
}

void sched_enqueue_sync(proc_t *p) {
    sched_enqueue_ex(p, true);
}

static void sched_rearm_timer(uint64_t now_ns, bool force) {
    bool other_runnable = sched_has_other_runnable(
        (g_current && g_current->state == PROC_RUNNING) ? g_current : NULL);

    /* Adaptive NO_HZ_FULL: 1 ms preemption tick only when competing tasks exist;
     * otherwise 100 ms housekeeping ceiling so single-task workloads suffer zero tick jitter. */
    uint64_t default_delta = other_runnable ? 1000000ULL : 100000000ULL;
    uint64_t target = now_ns + default_delta;

    uint32_t sm = g_sm_timer;
    while (sm) {
        int w = astra_ctz64((uint64_t)sm);
        sm &= sm - 1U;
        uint64_t m = g_bm_timer[w];
        while (m) {
            int b = astra_ctz64(m);
            m &= m - 1;
            proc_t *p = &g_procs[(w << 6) + b];
            if (p->state == PROC_SLEEPING && p->sleep_until_ns) {
                if (p->sleep_until_ns < target) target = p->sleep_until_ns;
            }
            if (p->state != PROC_UNUSED && p->state != PROC_ZOMBIE && p->itimer_expire_ns[0]) {
                if (p->itimer_expire_ns[0] < target) target = p->itimer_expire_ns[0];
            }
        }
    }

    if (g_current && g_current->state == PROC_RUNNING &&
        __builtin_expect((g_current->itimer_expire_ns[1] | g_current->itimer_expire_ns[2]) != 0, 0)) {
        for (int k = 1; k <= 2; k++) {
            if (g_current->itimer_expire_ns[k]) {
                uint64_t cur_t = proc_itimer_now_ns(g_current, k, now_ns);
                uint64_t exp_w = (g_current->itimer_expire_ns[k] > cur_t)
                                 ? (now_ns + (g_current->itimer_expire_ns[k] - cur_t)) : now_ns;
                if (exp_w < target) target = exp_w;
            }
        }
    }

    uint64_t pt_exp = posix_timers_next_expire_ns(now_ns);
    if (pt_exp && pt_exp < target) target = pt_exp;

    if (target < now_ns + 5000ULL) target = now_ns + 5000ULL; /* 5 us floor */

    uint64_t slack = (g_rt_timer_earliest_ns != 0) ? 0ULL : 20000ULL;
    if (force || g_next_timer_ns <= now_ns || target + slack < g_next_timer_ns) {
        g_next_timer_ns = target;
        uint64_t arm_now = (__builtin_expect(g_rt_timer_earliest_ns != 0, 0))
                         ? arch_time_ns() : now_ns;
        uint64_t delta = (target > arm_now + 5000ULL) ? (target - arm_now) : 5000ULL;
        arch_timer_set_next(delta);
    }
}

void sched_pm_qos_dma_zero(int delta) {
    bool was_irq = arch_irq_enabled();
    arch_disable_irq();
    g_pm_qos_zero_refs += delta;
    if (g_pm_qos_zero_refs < 0) g_pm_qos_zero_refs = 0;
    if (was_irq) arch_enable_irq();
}

bool sched_pm_qos_is_zero(void) {
    return g_pm_qos_zero_refs > 0;
}

static uint64_t sched_earliest_timer_ns(uint64_t now_ns) {
    uint64_t target = 0;
    uint32_t sm = g_sm_timer;
    while (sm) {
        int w = astra_ctz64((uint64_t)sm);
        sm &= sm - 1U;
        uint64_t m = g_bm_timer[w];
        while (m) {
            int b = astra_ctz64(m);
            m &= m - 1;
            proc_t *p = &g_procs[(w << 6) + b];
            if (p->state == PROC_SLEEPING && p->sleep_until_ns) {
                if (target == 0 || p->sleep_until_ns < target) target = p->sleep_until_ns;
            }
            if (p->state != PROC_UNUSED && p->state != PROC_ZOMBIE && p->itimer_expire_ns[0]) {
                if (target == 0 || p->itimer_expire_ns[0] < target) target = p->itimer_expire_ns[0];
            }
        }
    }
    uint64_t pt_exp = posix_timers_next_expire_ns(now_ns);
    if (pt_exp && (target == 0 || pt_exp < target)) target = pt_exp;
    return target;
}

void sched_rearm_now(void) {
    bool was_irq = arch_irq_enabled();
    arch_disable_irq();
    sched_rearm_timer(arch_time_ns(), false);
    if (was_irq) arch_enable_irq();
}

static void wakeup_timers(uint64_t now_ns) {
    posix_timers_check(now_ns);
    uint32_t sm = g_sm_timer;
    while (sm) {
        int w = astra_ctz64((uint64_t)sm);
        sm &= sm - 1U;
        uint64_t m = g_bm_timer[w];
        while (m) {
            int b = astra_ctz64(m);
            m &= m - 1;
            proc_t *p = &g_procs[(w << 6) + b];
            if (p->state == PROC_UNUSED || p->state == PROC_ZOMBIE) {
                sched_sync_proc(p);
                continue;
            }

            /* Check ITIMER_REAL (SIGALRM) */
            if (p->itimer_expire_ns[0] && now_ns >= p->itimer_expire_ns[0]) {
                if (p->itimer_interval_ns[0]) {
                    p->itimer_expire_ns[0] = now_ns + p->itimer_interval_ns[0];
                } else {
                    p->itimer_expire_ns[0] = 0;
                }
                sched_sync_proc(p);
                proc_send_signal(p, SIGALRM);
            }

            /* Wake sleeping tasks whose timeout expired */
            if (p->state == PROC_SLEEPING && p->sleep_until_ns && now_ns >= p->sleep_until_ns) {
                p->sleep_until_ns = 0;
                p->wait_chan = NULL;
                p->wait_chan_cnt = 0;
                p->sleep_timed_out = true;
                p->io_boost = true;
                sched_enqueue(p);
            }
        }
    }
}

void sched_check_rt_preempt(void) {
    uint64_t rt_exp = g_rt_timer_earliest_ns;
    if (__builtin_expect(rt_exp == 0, 1)) return;
    uint64_t now = arch_time_ns();
    if (now < rt_exp) return;
    bool was_irq = arch_irq_enabled();
    arch_disable_irq();
    wakeup_timers(now);
    if (g_current && g_current->sched_priority == 0 && g_rt_runnable_cnt > 0) {
        g_current->need_resched = true;
    }
    if (was_irq) arch_enable_irq();
}

void sched_tick(uint64_t now_ns) {
    wakeup_timers(now_ns);
    if (g_current && g_current->state == PROC_RUNNING) {
        uint64_t delta = (now_ns > g_current->last_run_ns) ? (now_ns - g_current->last_run_ns) : 0;
        g_current->last_run_ns = now_ns;
        g_current->utime_ns += delta;
        /* Enforce RLIMIT_CPU (resource 0): SIGXCPU at soft limit, SIGKILL at hard limit */
        uint64_t cpu_soft = g_current->rlimits[0].rlim_cur;
        uint64_t cpu_hard = g_current->rlimits[0].rlim_max;
        if (__builtin_expect(cpu_soft < (1ULL << 39) || cpu_hard < (1ULL << 39), 0)) {
            uint64_t cpu_sec  = (g_current->utime_ns + g_current->stime_ns) / 1000000000ULL;
            uint64_t eff_hard = (cpu_hard == 0) ? 1ULL : cpu_hard;
            uint64_t eff_soft = (cpu_soft == 0) ? 1ULL : cpu_soft;
            if (cpu_hard < (1ULL << 39) && cpu_sec >= eff_hard) {
                proc_send_signal(g_current, SIGKILL);
            } else if (cpu_soft < (1ULL << 39) && cpu_sec >= eff_soft &&
                       cpu_sec >= g_current->rlim_cpu_next_sec) {
                g_current->rlim_cpu_next_sec = cpu_sec + 1;
                proc_send_signal(g_current, 24 /* SIGXCPU */);
            }
        }
        /* Check ITIMER_VIRTUAL (SIGVTALRM) and ITIMER_PROF (SIGPROF) */
        if (__builtin_expect((g_current->itimer_expire_ns[1] | g_current->itimer_expire_ns[2]) != 0, 0)) {
            for (int k = 1; k <= 2; k++) {
                if (g_current->itimer_expire_ns[k]) {
                    uint64_t cur_t = g_current->utime_ns + g_current->stime_ns;
                    if (cur_t >= g_current->itimer_expire_ns[k]) {
                        if (g_current->itimer_interval_ns[k]) {
                            g_current->itimer_expire_ns[k] = cur_t + g_current->itimer_interval_ns[k];
                        } else {
                            g_current->itimer_expire_ns[k] = 0;
                        }
                        sched_sync_proc(g_current);
                        proc_send_signal(g_current, (k == 1) ? SIGVTALRM : SIGPROF);
                    }
                }
            }
        }
        if (g_current->weight == 0) g_current->weight = (uint32_t)NICE0_WEIGHT;
        uint32_t ew = effective_weight(g_current);
        g_current->vruntime += scale_vtime(delta, ew);
        int cur_idx = (int)(g_current - g_procs);
        if (g_current->sched_priority == 0 &&
            !any_normal_runnable_other_than(cur_idx) &&
            g_current->vruntime > g_min_vruntime) {
            g_min_vruntime = g_current->vruntime;
        }
        /* Once an io_boosted task stays CPU-bound through a tick, upgrade its
         * deadline from BOOST_SLICE_NS to its full slice_ns so sustained workers
         * (e.g. iozone -t 4 under slower cloud CPUs) are not prematurely time-sliced. */
        if (g_current->io_boost) {
            g_current->io_boost = false;
            uint64_t normal_slice = g_current->slice_ns ? g_current->slice_ns : DEFAULT_SLICE_NS;
            if (normal_slice > BOOST_SLICE_NS) {
                g_current->vdeadline += scale_vtime(normal_slice - BOOST_SLICE_NS, ew);
            }
        }

        /* O(1) / O(active RT) EEVDF slice-enforced preemption check */
        bool need_preempt = false;
        if (g_current->sched_priority == 0) {
            if (g_rt_runnable_cnt > 0) {
                need_preempt = true;
            } else if (sched_has_other_runnable(g_current)) {
                if (g_rr_mode || g_current->vruntime >= g_current->vdeadline) {
                    need_preempt = true;
                }
            } else if (g_current->vruntime >= g_current->vdeadline) {
                update_vdeadline(g_current);
            }
        } else if (g_rt_runnable_cnt > 0) {
            uint32_t sm = g_sm_rt_runnable;
            while (sm && !need_preempt) {
                int w = astra_ctz64((uint64_t)sm);
                sm &= sm - 1U;
                uint64_t m = g_bm_rt_runnable[w];
                if (w == (cur_idx >> 6)) m &= ~(1ULL << (cur_idx & 63));
                while (m) {
                    int b = astra_ctz64(m);
                    m &= m - 1;
                    int prio = g_procs[(w << 6) + b].sched_priority;
                    if (prio > g_current->sched_priority ||
                        (prio == g_current->sched_priority &&
                         g_current->sched_policy != 1 &&
                         g_current->vruntime >= g_current->vdeadline)) {
                        need_preempt = true;
                        break;
                    }
                }
            }
        }
        if (need_preempt) {
            g_current->need_resched = true;
        }
    }
    if (g_smp_online_cpus > 1U && g_runnable_cnt > 0U) {
        int other_id = cpu_id() ^ 1;
        cpu_local_t *other = &g_cpus[other_id];
        if (__atomic_load_n(&other->online, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&other->idle, __ATOMIC_ACQUIRE)) {
            arch_send_ipi(other_id, IPI_RESCHED);
        }
    }
    sched_rearm_timer(now_ns, true);
}

static proc_t *pick_next_rt(proc_t *yield_skip, int cid) {
    if (__builtin_expect(g_rt_runnable_cnt == 0, 1)) return NULL;
    proc_t *best_rt = NULL;
    int best_rt_idx = -1;
    int best_rt_prio = 0;
    int best_rt_dist = MAX_PROCS + 1;
    bool skip_is_rt = (yield_skip && yield_skip->state == PROC_RUNNABLE &&
                       yield_skip->sched_priority > 0 && proc_can_run_on(yield_skip, cid));
    uint32_t sm = g_sm_rt_runnable;
    while (sm) {
        int w = astra_ctz64((uint64_t)sm);
        sm &= sm - 1U;
        uint64_t m = g_bm_rt_runnable[w];
        while (m) {
            int b = astra_ctz64(m);
            m &= m - 1;
            int idx = (w << 6) + b;
            proc_t *p = &g_procs[idx];
            if (p->state != PROC_RUNNABLE || p->sched_priority <= 0) continue;
            if (!proc_can_run_on(p, cid)) continue;
            if (skip_is_rt && p == yield_skip) continue;
            int dist = (idx - g_rt_cursor + MAX_PROCS) % MAX_PROCS;
            if (p->sched_priority > best_rt_prio ||
                (p->sched_priority == best_rt_prio && dist < best_rt_dist)) {
                best_rt = p;
                best_rt_idx = idx;
                best_rt_prio = p->sched_priority;
                best_rt_dist = dist;
            }
        }
    }
    if (best_rt && (!skip_is_rt || best_rt_prio >= yield_skip->sched_priority)) {
        g_rt_cursor = (best_rt_idx + 1) % MAX_PROCS;
        return best_rt;
    }
    if (skip_is_rt) {
        int idx = (int)(yield_skip - g_procs);
        g_rt_cursor = (idx + 1) % MAX_PROCS;
        return yield_skip;
    }
    return NULL;
}

static inline proc_t *pick_check_rt_expired(proc_t *yield_skip, int cid) {
    if (__builtin_expect(g_rt_timer_earliest_ns != 0, 0)) {
        uint64_t rt_now = arch_time_ns();
        if (__builtin_expect(rt_now >= g_rt_timer_earliest_ns, 0)) {
            wakeup_timers(rt_now);
            if (g_rt_runnable_cnt > 0) {
                return pick_next_rt(yield_skip, cid);
            }
        }
    }
    return NULL;
}

static proc_t *pick_next_eevdf(proc_t *yield_skip) {
    int cid = cpu_id();
    /* Strict real-time priority band (SCHED_FIFO / SCHED_RR: priority 1..99) */
    if (__builtin_expect(g_rt_runnable_cnt > 0, 0)) {
        proc_t *rt = pick_next_rt(yield_skip, cid);
        if (rt) return rt;
    }

    uint32_t runnable_cnt = g_runnable_cnt;
    if (runnable_cnt == 0) return NULL;

    /* O(1) 1-task fast path (dominant for pipe/IPC ping-pong & single active task) */
    if (__builtin_expect(runnable_cnt == 1U, 1)) {
        int w0 = astra_ctz64((uint64_t)g_sm_runnable);
        proc_t *single = &g_procs[(w0 << 6) + astra_ctz64(g_bm_runnable[w0])];
        if (!proc_can_run_on(single, cid)) return NULL;
        if (single->vruntime > g_min_vruntime) g_min_vruntime = single->vruntime;
        g_stats.sched_eevdf_picks++;
        return single;
    }

    /* O(1) 2-task exact weighted EEVDF fast path (0 loops, 0 divisions) */
    if (runnable_cnt == 2U && !g_rr_mode) {
        uint32_t sm = g_sm_runnable;
        int w0 = astra_ctz64((uint64_t)sm);
        uint64_t m0 = g_bm_runnable[w0];
        int idx0 = (w0 << 6) + astra_ctz64(m0);
        m0 &= m0 - 1;
        int idx1;
        if (m0) {
            idx1 = (w0 << 6) + astra_ctz64(m0);
        } else {
            sm &= sm - 1U;
            int w1 = astra_ctz64((uint64_t)sm);
            idx1 = (w1 << 6) + astra_ctz64(g_bm_runnable[w1]);
        }
        proc_t *p0 = &g_procs[idx0];
        proc_t *p1 = &g_procs[idx1];
        bool ok0 = proc_can_run_on(p0, cid);
        bool ok1 = proc_can_run_on(p1, cid);
        if (!ok0 && !ok1) return NULL;
        if (ok0 && !ok1) {
            if (p0->vruntime > g_min_vruntime) g_min_vruntime = p0->vruntime;
            g_stats.sched_eevdf_picks++;
            return p0;
        }
        if (ok1 && !ok0) {
            if (p1->vruntime > g_min_vruntime) g_min_vruntime = p1->vruntime;
            g_stats.sched_eevdf_picks++;
            return p1;
        }
        uint64_t v0 = p0->vruntime;
        uint64_t v1 = p1->vruntime;
        uint64_t min_v = (v0 < v1) ? v0 : v1;
        if (min_v > g_min_vruntime) g_min_vruntime = min_v;
        g_stats.sched_eevdf_picks++;
        if (yield_skip == p0) return p1;
        if (yield_skip == p1) return p0;
        if (v0 < v1) return p0;
        if (v1 < v0) return p1;
        uint64_t s0 = p0->io_boost ? BOOST_SLICE_NS : (p0->slice_ns ? p0->slice_ns : DEFAULT_SLICE_NS);
        uint64_t s1 = p1->io_boost ? BOOST_SLICE_NS : (p1->slice_ns ? p1->slice_ns : DEFAULT_SLICE_NS);
        p0->vdeadline = v0 + scale_vtime(s0, effective_weight(p0));
        p1->vdeadline = v1 + scale_vtime(s1, effective_weight(p1));
        if (p0->vdeadline < p1->vdeadline ||
            (p0->vdeadline == p1->vdeadline && p0->pid <= p1->pid)) {
            return p0;
        }
        return p1;
    }

    if (__builtin_expect(g_rr_mode, 0)) {
        int best_idx = -1;
        int best_dist = MAX_PROCS + 1;
        uint32_t sm = g_sm_runnable;
        while (sm) {
            int w = astra_ctz64((uint64_t)sm);
            sm &= sm - 1U;
            uint64_t m = g_bm_runnable[w];
            while (m) {
                int b = astra_ctz64(m);
                m &= m - 1;
                int idx = (w << 6) + b;
                proc_t *p = &g_procs[idx];
                if (!proc_can_run_on(p, cid)) continue;
                if (yield_skip && p == yield_skip) continue;
                int dist = (idx - g_rr_cursor + MAX_PROCS) % MAX_PROCS;
                if (dist < best_dist) {
                    best_dist = dist;
                    best_idx = idx;
                }
            }
        }
        if (best_idx >= 0) {
            g_rr_cursor = (best_idx + 1) % MAX_PROCS;
            return &g_procs[best_idx];
        }
        return (yield_skip && yield_skip->state == PROC_RUNNABLE && proc_can_run_on(yield_skip, cid))
               ? yield_skip : NULL;
    }

    if (g_active_groups <= 1U && runnable_cnt > 8U) {
        uint64_t min_v = ~0ULL;
        uint32_t eligible_cnt = 0;
        bool uniform_ok = true;
        proc_t *min_p = NULL;
        uint32_t sm = g_sm_runnable;
        while (sm) {
            proc_t *rt = pick_check_rt_expired(yield_skip, cid);
            if (__builtin_expect(rt != NULL, 0)) return rt;
            int w = astra_ctz64((uint64_t)sm);
            sm &= sm - 1U;
            uint64_t m = g_bm_runnable[w];
            while (m) {
                int b = astra_ctz64(m);
                m &= m - 1;
                proc_t *p = &g_procs[(w << 6) + b];
                if (!proc_can_run_on(p, cid)) continue;
                eligible_cnt++;
                if (p->vruntime < min_v) min_v = p->vruntime;
                if (p->weight != NICE0_WEIGHT ||
                    (p->slice_ns != 0 && p->slice_ns != DEFAULT_SLICE_NS)) {
                    uniform_ok = false;
                    break;
                }
                if (p != yield_skip) {
                    if (!min_p || p->vruntime < min_p->vruntime ||
                        (p->vruntime == min_p->vruntime && p->pid < min_p->pid)) {
                        min_p = p;
                    }
                }
            }
            if (!uniform_ok) break;
        }
        if (uniform_ok) {
            if (eligible_cnt == 0) return NULL;
            if (min_v > g_min_vruntime) g_min_vruntime = min_v;
            g_stats.sched_eevdf_picks++;
            if (min_p) {
                min_p->vdeadline = min_p->vruntime + DEFAULT_SLICE_NS;
                return min_p;
            }
            return (yield_skip && yield_skip->state == PROC_RUNNABLE && proc_can_run_on(yield_skip, cid))
                   ? yield_skip : NULL;
        }
    }

    /* Weighted EEVDF (2-pass merged min_v + avg_v with per-group division cache) */
    uint64_t min_v = ~0ULL;
    uint32_t eligible_cnt = 0;
    uint64_t ref_v = g_min_vruntime;
    uint64_t sum_w = 0;
    int64_t  sum_wv = 0;
    pid_t    c_grp = -1;
    uint32_t c_ew = (uint32_t)NICE0_WEIGHT;
    uint64_t c_def_delta = DEFAULT_SLICE_NS;
    uint32_t sm = g_sm_runnable;
    while (sm) {
        proc_t *rt = pick_check_rt_expired(yield_skip, cid);
        if (__builtin_expect(rt != NULL, 0)) return rt;
        int w = astra_ctz64((uint64_t)sm);
        sm &= sm - 1U;
        uint64_t m = g_bm_runnable[w];
        while (m) {
            int b = astra_ctz64(m);
            m &= m - 1;
            proc_t *p = &g_procs[(w << 6) + b];
            if (!proc_can_run_on(p, cid)) continue;
            eligible_cnt++;
            uint64_t pv = p->vruntime;
            if (pv < min_v) min_v = pv;
            uint32_t ew;
            if (__builtin_expect(p->weight == NICE0_WEIGHT && p->sched_group == c_grp, 1)) {
                ew = c_ew;
            } else {
                ew = effective_weight(p);
                if (p->weight == NICE0_WEIGHT) {
                    c_grp = p->sched_group;
                    c_ew = ew;
                    c_def_delta = scale_vtime(DEFAULT_SLICE_NS, ew);
                }
            }
            int64_t dv = (int64_t)(pv - ref_v);
            if (dv > (1LL << 40)) dv = (1LL << 40);
            else if (dv < -(1LL << 40)) dv = -(1LL << 40);
            sum_w += ew;
            sum_wv += (int64_t)ew * dv;
        }
    }
    if (eligible_cnt == 0) return NULL;
    if (min_v > g_min_vruntime) g_min_vruntime = min_v;
    int64_t avg_off = sum_w ? (sum_wv / (int64_t)sum_w) : 0LL;
    uint64_t avg_v = (avg_off >= 0 || ref_v >= (uint64_t)(-avg_off))
                   ? (uint64_t)((int64_t)ref_v + avg_off) : 0ULL;
    proc_t *best = NULL;
    proc_t *fallback = NULL;

    bool allow_boost = (runnable_cnt <= 8U);
    sm = g_sm_runnable;
    while (sm) {
        proc_t *rt = pick_check_rt_expired(yield_skip, cid);
        if (__builtin_expect(rt != NULL, 0)) return rt;
        int w = astra_ctz64((uint64_t)sm);
        sm &= sm - 1U;
        uint64_t m = g_bm_runnable[w];
        while (m) {
            int b = astra_ctz64(m);
            m &= m - 1;
            proc_t *p = &g_procs[(w << 6) + b];
            if (!proc_can_run_on(p, cid)) continue;
            uint64_t vd;
            if (__builtin_expect(p->weight == NICE0_WEIGHT && p->sched_group == c_grp &&
                                 (p->slice_ns == 0 || p->slice_ns == DEFAULT_SLICE_NS) &&
                                 !(allow_boost && p->io_boost), 1)) {
                vd = p->vruntime + c_def_delta;
            } else {
                uint64_t slice = (allow_boost && p->io_boost)
                               ? BOOST_SLICE_NS
                               : (p->slice_ns ? p->slice_ns : DEFAULT_SLICE_NS);
                uint32_t ew;
                if (p->weight == NICE0_WEIGHT && p->sched_group == c_grp) {
                    ew = c_ew;
                } else {
                    ew = effective_weight(p);
                    if (p->weight == NICE0_WEIGHT) {
                        c_grp = p->sched_group;
                        c_ew = ew;
                        c_def_delta = scale_vtime(DEFAULT_SLICE_NS, ew);
                    }
                }
                vd = p->vruntime + ((slice == DEFAULT_SLICE_NS && p->weight == NICE0_WEIGHT)
                                    ? c_def_delta : scale_vtime(slice, ew));
            }
            p->vdeadline = vd;
            if (p == yield_skip) continue;
            if (!fallback || vd < fallback->vdeadline ||
                (vd == fallback->vdeadline && p->pid < fallback->pid)) {
                fallback = p;
            }
            /* Strict weighted EEVDF eligibility: vruntime <= weighted_avg_vruntime */
            if (p->vruntime <= avg_v) {
                if (!best || vd < best->vdeadline ||
                    (vd == best->vdeadline && p->pid < best->pid)) {
                    best = p;
                }
            }
        }
    }
    g_stats.sched_eevdf_picks++;
    if (best) return best;
    if (fallback) return fallback;
    return (yield_skip && yield_skip->state == PROC_RUNNABLE && proc_can_run_on(yield_skip, cid))
           ? yield_skip : NULL;
}

/* SMP context switch path (out-of-line so UP sched_switch_out has minimal register spills) */
static __attribute__((noinline)) void sched_switch_out_smp(proc_t *p, uint64_t now, proc_t *yield_skip) {
    cpu_local_t *cpu = cpu_this();
    if (cpu->next_timer_ns == 0 || now >= cpu->next_timer_ns ||
        (g_rt_timer_earliest_ns != 0 && now >= g_rt_timer_earliest_ns)) {
        wakeup_timers(now);
    }
    proc_t *next = pick_next_eevdf(yield_skip);
    if (__builtin_expect(g_rt_timer_earliest_ns != 0 && next && next->sched_priority == 0, 0)) {
        proc_t *rt = pick_check_rt_expired(yield_skip, cpu->cpu_id);
        if (rt) {
            next = rt;
            now = arch_time_ns();
        }
    }
    if (!next) {
        arch_fpu_flush(p);
        cpu->prev_task = p;
        cpu->current = NULL;
        arch_context_switch(&p->ctx, &cpu->sched_ctx);
        cpu_this_reload_barrier();
        sched_finalize_prev_slow();
        return;
    }
    if (next == p) {
        p->state = PROC_RUNNING;
        __atomic_store_n(&p->on_cpu, (int8_t)cpu->cpu_id, __ATOMIC_RELEASE);
        p->last_cpu = (int8_t)cpu->cpu_id;
        sched_sync_proc(p);
        if (p->vdeadline <= p->vruntime) {
            update_vdeadline(p);
        }
        p->last_run_ns = now;
        p->need_resched = false;
        return;
    }

    arch_fpu_flush(p);
    cpu->prev_task = p;
    cpu->current = next;
    next->state = PROC_RUNNING;
    __atomic_store_n(&next->on_cpu, (int8_t)cpu->cpu_id, __ATOMIC_RELEASE);
    next->last_cpu = (int8_t)cpu->cpu_id;
    sched_sync_proc(next);
    if (next->vdeadline <= next->vruntime) {
        update_vdeadline(next);
    }
    next->last_run_ns = now;
    next->need_resched = false;
    g_stats.sched_switches++;

    uint64_t slack = (g_rt_timer_earliest_ns != 0) ? 0ULL : 20000ULL;
    bool need_rearm = (cpu->next_timer_ns == 0 || cpu->next_timer_ns <= now ||
                       (cpu->next_timer_ns > now + 1020000ULL && sched_has_other_runnable(next)) ||
                       __builtin_expect((next->itimer_expire_ns[1] | next->itimer_expire_ns[2]) != 0, 0));
    if (!need_rearm && p->state == PROC_SLEEPING && p->sleep_until_ns &&
        p->sleep_until_ns + slack < cpu->next_timer_ns) {
        need_rearm = true;
    }
    if (!need_rearm && g_rt_timer_earliest_ns != 0 &&
        g_rt_timer_earliest_ns < cpu->next_timer_ns) {
        need_rearm = true;
    }
    if (need_rearm) {
        sched_rearm_timer(now, false);
    }

    if (next->mm && next->mm->pgtbl_pa != arch_pgtbl_current()) {
        arch_pgtbl_switch(next->mm->pgtbl_pa);
    }
    arch_fpu_activate(next);
    arch_context_switch(&p->ctx, &next->ctx);
    cpu_this_reload_barrier();
    sched_finalize_prev_slow();
}

/* Direct task-to-task context switch (IRQs disabled, g_klock held).
 * Falls back to cpu->sched_ctx only when no runnable task exists (idle). */
static void sched_switch_out(proc_t *p, uint64_t now, proc_t *yield_skip) {
    if (__builtin_expect(g_smp_online_cpus > 1U, 0)) {
        sched_switch_out_smp(p, now, yield_skip);
        return;
    }
    cpu_local_t *cpu = cpu_this();
    if (cpu->next_timer_ns == 0 || now >= cpu->next_timer_ns ||
        (g_rt_timer_earliest_ns != 0 && now >= g_rt_timer_earliest_ns)) {
        wakeup_timers(now);
    }
    proc_t *next = pick_next_eevdf(yield_skip);
    if (__builtin_expect(g_rt_timer_earliest_ns != 0 && next && next->sched_priority == 0, 0)) {
        proc_t *rt = pick_check_rt_expired(yield_skip, cpu->cpu_id);
        if (rt) {
            next = rt;
            now = arch_time_ns();
        }
    }
    if (!next) {
        cpu->current = NULL;
        arch_context_switch(&p->ctx, &cpu->sched_ctx);
        cpu_this_reload_barrier();
        return;
    }
    if (next == p) {
        p->state = PROC_RUNNING;
        sched_sync_proc(p);
        if (p->vdeadline <= p->vruntime) {
            update_vdeadline(p);
        }
        p->last_run_ns = now;
        p->need_resched = false;
        return;
    }

    cpu->current = next;
    next->state = PROC_RUNNING;
    sched_sync_proc(next);
    if (next->vdeadline <= next->vruntime) {
        update_vdeadline(next);
    }
    next->last_run_ns = now;
    next->need_resched = false;
    g_stats.sched_switches++;

    uint64_t slack = (g_rt_timer_earliest_ns != 0) ? 0ULL : 20000ULL;
    bool need_rearm = (cpu->next_timer_ns == 0 || cpu->next_timer_ns <= now ||
                       (cpu->next_timer_ns > now + 1020000ULL && sched_has_other_runnable(next)) ||
                       __builtin_expect((next->itimer_expire_ns[1] | next->itimer_expire_ns[2]) != 0, 0));
    if (!need_rearm && p->state == PROC_SLEEPING && p->sleep_until_ns &&
        p->sleep_until_ns + slack < cpu->next_timer_ns) {
        need_rearm = true;
    }
    if (!need_rearm && g_rt_timer_earliest_ns != 0 &&
        g_rt_timer_earliest_ns < cpu->next_timer_ns) {
        need_rearm = true;
    }
    if (need_rearm) {
        sched_rearm_timer(now, false);
    }

    if (next->mm && next->mm->pgtbl_pa != arch_pgtbl_current()) {
        arch_pgtbl_switch(next->mm->pgtbl_pa);
    }
    arch_fpu_activate(next);
    arch_context_switch(&p->ctx, &next->ctx);
    cpu_this_reload_barrier();
}

static void sched_resched_common(bool voluntary) {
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
        uint32_t ew = effective_weight(p);
        p->vruntime += scale_vtime(delta, ew);
        if (p->sched_priority == 0 &&
            !any_normal_runnable_other_than((int)(p - g_procs)) &&
            p->vruntime > g_min_vruntime) {
            g_min_vruntime = p->vruntime;
        }
        if (voluntary) p->io_boost = false;
        update_vdeadline(p);
        p->state = PROC_RUNNABLE;
        sched_sync_proc(p);
    }
    sched_switch_out(p, now, voluntary ? p : NULL);
    if (was_irq) arch_enable_irq();
}

void sched_preempt(void) {
    sched_resched_common(false);
}

void sched_yield(void) {
    sched_resched_common(true);
}

static void sched_sleep_impl(void *chan, uint64_t val, bool is_deadline) {
    proc_t *p = g_current;
    if (!p) return;
    bool was_irq = arch_irq_enabled();
    arch_disable_irq();
    uint64_t now = arch_time_ns();
    uint64_t deadline = is_deadline ? val : (val ? (now + val) : 0);
    if (is_deadline && deadline != 0 && now >= deadline) {
        p->sleep_timed_out = true;
        if (was_irq) arch_enable_irq();
        return;
    }
    if (p->state == PROC_RUNNING) {
        uint64_t delta = (now > p->last_run_ns) ? (now - p->last_run_ns) : 0;
        p->last_run_ns = now;
        p->stime_ns += delta;
        if (p->weight == 0) p->weight = (uint32_t)NICE0_WEIGHT;
        uint32_t ew = effective_weight(p);
        p->vruntime += scale_vtime(delta, ew);
        if (p->sched_priority == 0 &&
            !any_normal_runnable_other_than((int)(p - g_procs)) &&
            p->vruntime > g_min_vruntime) {
            g_min_vruntime = p->vruntime;
        }
        p->io_boost = false;
        update_vdeadline(p);
    }
    p->wait_chan = chan;
    p->wait_chan_cnt = 0;
    p->sleep_seq = ++g_sleep_seq;
    p->sleep_timed_out = false;
    p->sleep_until_ns = deadline;
    p->state = PROC_SLEEPING;
    sched_sync_proc(p);
    sched_switch_out(p, now, NULL);
    if (was_irq) arch_enable_irq();
}

void sched_sleep(void *chan, uint64_t timeout_ns) {
    sched_sleep_impl(chan, timeout_ns, false);
}

void sched_sleep_until(void *chan, uint64_t deadline_ns) {
    sched_sleep_impl(chan, deadline_ns, true);
}

void sched_sleep_multi(void *const *chans, int nchans, uint64_t timeout_ns) {
    if (nchans <= 0 || !chans) {
        sched_sleep(NULL, timeout_ns);
        return;
    }
    if (nchans == 1) {
        sched_sleep(chans[0], timeout_ns);
        return;
    }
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
        uint32_t ew = effective_weight(p);
        p->vruntime += scale_vtime(delta, ew);
        if (p->sched_priority == 0 &&
            !any_normal_runnable_other_than((int)(p - g_procs)) &&
            p->vruntime > g_min_vruntime) {
            g_min_vruntime = p->vruntime;
        }
        p->io_boost = false;
        update_vdeadline(p);
    }
    p->wait_chan = chans[0];
    int extra = nchans - 1;
    if (extra > MAX_WAIT_CHANS) extra = MAX_WAIT_CHANS;
    for (int i = 0; i < extra; i++) {
        p->wait_chans[i] = chans[i + 1];
    }
    p->wait_chan_cnt = (uint8_t)extra;
    p->sleep_seq = ++g_sleep_seq;
    p->sleep_timed_out = false;
    p->sleep_until_ns = timeout_ns ? (now + timeout_ns) : 0;
    p->state = PROC_SLEEPING;
    sched_sync_proc(p);
    sched_switch_out(p, now, NULL);
    if (was_irq) arch_enable_irq();
}

void sched_stop(void) {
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
        uint32_t ew = effective_weight(p);
        p->vruntime += scale_vtime(delta, ew);
        p->io_boost = false;
        update_vdeadline(p);
    }
    p->wait_chan = NULL;
    p->wait_chan_cnt = 0;
    p->sleep_until_ns = 0;
    p->state = PROC_STOPPED;
    sched_sync_proc(p);
    sched_switch_out(p, now, NULL);
    if (was_irq) arch_enable_irq();
}

static void sched_wake_n_ex(void *chan, int max_wake, bool sync_wake) {
    if (!chan) return;
    bool was_irq = arch_irq_enabled();
    arch_disable_irq();
    uint32_t h = chan_hash(chan);
    if (g_chan_waiters[h] == 0) {
        if (was_irq) arch_enable_irq();
        return;
    }
    int woken = 0;

    /* Pass 1: O(1) direct intrusive FIFO bucket walk for primary wait_chan */
    int16_t cur = g_chan_head[h];
    while (cur >= 0) {
        int16_t next = g_chan_next[cur];
        proc_t *p = &g_procs[cur];
        if (p->state == PROC_SLEEPING && p->wait_chan == chan) {
            p->wait_chan = NULL;
            p->wait_chan_cnt = 0;
            p->sleep_until_ns = 0;
            p->io_boost = true;
            g_stats.sched_io_boosts++;
            sched_enqueue_ex(p, sync_wake);
            woken++;
            if ((max_wake > 0 && woken >= max_wake) || g_chan_waiters[h] == 0) {
                if (was_irq) arch_enable_irq();
                return;
            }
        }
        cur = next;
    }

    /* Pass 2: Extra multi-channel sleepers (poll/select/epoll), only if any exist */
    if (__builtin_expect(g_sm_multi_wait != 0 && g_chan_waiters[h] > 0, 0)) {
        uint32_t sm = g_sm_multi_wait;
        while (sm) {
            int w = astra_ctz64((uint64_t)sm);
            sm &= sm - 1U;
            uint64_t m = g_bm_multi_wait[w];
            while (m) {
                int b = astra_ctz64(m);
                m &= m - 1;
                proc_t *p = &g_procs[(w << 6) + b];
                if (p->state != PROC_SLEEPING || p->wait_chan_cnt == 0) continue;
                bool matched = false;
                for (uint8_t i = 0; i < p->wait_chan_cnt; i++) {
                    if (p->wait_chans[i] == chan) {
                        matched = true;
                        break;
                    }
                }
                if (matched) {
                    p->wait_chan = NULL;
                    p->wait_chan_cnt = 0;
                    p->sleep_until_ns = 0;
                    p->io_boost = true;
                    g_stats.sched_io_boosts++;
                    sched_enqueue_ex(p, sync_wake);
                    woken++;
                    if ((max_wake > 0 && woken >= max_wake) || g_chan_waiters[h] == 0) {
                        if (was_irq) arch_enable_irq();
                        return;
                    }
                }
            }
        }
    }
    if (was_irq) arch_enable_irq();
}

void sched_wake_n(void *chan, int max_wake) {
    sched_wake_n_ex(chan, max_wake, true);
}

void sched_wake(void *chan) {
    sched_wake_n_ex(chan, 0, true);
}

void sched_wake_kick(void *chan) {
    sched_wake_n_ex(chan, 0, false);
}

int sched_futex_wake(void *chan, int max_wake) {
    if (!chan || max_wake <= 0) return 0;
    bool was_irq = arch_irq_enabled();
    arch_disable_irq();
    uint32_t h = chan_hash(chan);
    if (g_chan_waiters[h] == 0) {
        if (was_irq) arch_enable_irq();
        return 0;
    }
    int woken = 0;
    bool boost = (max_wake == 1);
    int16_t cur = g_chan_head[h];
    while (cur >= 0) {
        int16_t next = g_chan_next[cur];
        proc_t *p = &g_procs[cur];
        if (p->state == PROC_SLEEPING && p->wait_chan == chan) {
            p->wait_chan = NULL;
            p->wait_chan_cnt = 0;
            p->sleep_until_ns = 0;
            p->sleep_timed_out = false;
            p->futex_woken = true;
            if (boost) p->io_boost = true;
            sched_enqueue_ex(p, true);
            woken++;
            if (woken >= max_wake || g_chan_waiters[h] == 0) break;
        }
        cur = next;
    }
    if (was_irq) arch_enable_irq();
    return woken;
}

int sched_futex_requeue(void *ch1, void *ch2, int max_wake, int max_req) {
    if (!ch1) return 0;
    bool was_irq = arch_irq_enabled();
    arch_disable_irq();
    uint32_t h1 = chan_hash(ch1);
    if (g_chan_waiters[h1] == 0) {
        if (was_irq) arch_enable_irq();
        return 0;
    }
    int woken = 0;
    int requeued = 0;
    int16_t stop_tail = g_chan_tail[h1];
    int16_t cur = g_chan_head[h1];
    while (cur >= 0) {
        bool is_last = (cur == stop_tail);
        int16_t next = g_chan_next[cur];
        proc_t *p = &g_procs[cur];
        if (p->state == PROC_SLEEPING && p->wait_chan == ch1) {
            if (woken < max_wake) {
                p->wait_chan = NULL;
                p->wait_chan_cnt = 0;
                p->sleep_until_ns = 0;
                p->sleep_timed_out = false;
                p->futex_woken = true;
                sched_enqueue(p);
                woken++;
            } else if (requeued < max_req) {
                if (ch1 != ch2) {
                    p->wait_chan = ch2;
                    sched_sync_proc(p);
                }
                requeued++;
            } else {
                break;
            }
        }
        if (is_last || (woken >= max_wake && requeued >= max_req) || g_chan_waiters[h1] == 0) {
            break;
        }
        cur = next;
    }
    if (was_irq) arch_enable_irq();
    return woken + requeued;
}

static __attribute__((noinline)) void sched_idle_smp(cpu_local_t *cpu, uint64_t now,
                                                     uint64_t target, uint32_t wake_seq) {
    /* SMP idle path (g_smp_online_cpus > 1U):
     * - If runnable tasks exist (g_runnable_cnt > 0) they are pinned to or still
     *   in-flight on the other CPU: kick the other CPU if idle, skip C0-poll, and
     *   park in wfi/idle guarded by monotonic g_sched_wake_seq (zero livelock under
     *   QEMU -smp 2 -icount).
     * - Otherwise at most ONE idle CPU C0-polls up to 5 ms for RT timers while the
     *   other parks cleanly. */
    bool low_lat = (g_pm_qos_zero_refs > 0 || g_rt_timer_earliest_ns != 0);
    int other_id = cpu->cpu_id ^ 1;
    cpu_local_t *other = &g_cpus[other_id];
    bool other_idle = (__atomic_load_n(&other->idle, __ATOMIC_ACQUIRE) != 0U);
    bool other_busy = !other_idle;

    if (g_runnable_cnt > 0U) {
        if (other_idle && __atomic_load_n(&other->online, __ATOMIC_ACQUIRE)) {
            arch_send_ipi(other_id, IPI_RESCHED);
        }
        uint64_t park_dt = low_lat ? 100000000ULL : 1000000000ULL;
        cpu->next_timer_ns = now + park_dt;
        arch_timer_set_next(park_dt);
    } else {
        uint64_t poll_cap = low_lat ? 5000000ULL : (other_busy ? 0ULL : 250000ULL);
        if (target != 0 && poll_cap > 0 && (target - now) <= poll_cap) {
            int expected = -1;
            if (__atomic_compare_exchange_n(&g_rt_poller_cpu, &expected, cpu->cpu_id,
                                            false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                cpu->idle = 1U;
                klock_release();
                for (;;) {
                    uint64_t t_now = arch_time_ns();
                    uint64_t rt_e = __atomic_load_n(&g_rt_timer_earliest_ns, __ATOMIC_ACQUIRE);
                    uint64_t eff_target = (rt_e != 0 && rt_e < target) ? rt_e : target;
                    if (t_now >= eff_target) break;
                    if (__builtin_expect(__atomic_load_n(&cpu->tlb_req, __ATOMIC_ACQUIRE) != 0U, 0)) {
                        arch_tlb_service_shootdown();
                    }
                    if (__builtin_expect(__atomic_load_n(&g_sched_wake_seq, __ATOMIC_RELAXED) != wake_seq ||
                                         __atomic_load_n(&cpu->ipi_pending, __ATOMIC_RELAXED) != 0U, 0)) {
                        break;
                    }
                    if (other_idle) {
                        asm volatile("" ::: "memory");
                    } else {
                        arch_cpu_relax();
                    }
                }
                __atomic_store_n(&g_rt_poller_cpu, -1, __ATOMIC_RELEASE);
                if (low_lat) klock_acquire_rt();
                else klock_acquire();
                return;
            }
        }
        if (low_lat && target != 0) {
            bool poller_active = (__atomic_load_n(&g_rt_poller_cpu, __ATOMIC_ACQUIRE) >= 0);
            if (poller_active || (!other_busy && cpu->cpu_id != 0)) {
                cpu->next_timer_ns = now + 100000000ULL;
                arch_timer_set_next(100000000ULL);
            } else {
                uint64_t early = (target > now + 2000000ULL) ? (target - 2000000ULL) : (now + 5000ULL);
                if (early > now + 100000000ULL) early = now + 100000000ULL;
                cpu->next_timer_ns = early;
                arch_timer_set_next(early - now);
            }
        } else if (other_busy && !low_lat) {
            cpu->next_timer_ns = now + 1000000000ULL;
            arch_timer_set_next(1000000000ULL);
        } else {
            sched_rearm_timer(now, true);
        }
    }
    cpu->idle = 1U;
    klock_release();
#if defined(ARCH_RISCV64)
    /* RV64 WFI wakes on any sie-enabled pending interrupt even with SIE=0 (zero lost-wakeup window!) */
    if (!__atomic_load_n(&cpu->ipi_pending, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&cpu->tlb_req, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&g_sched_wake_seq, __ATOMIC_ACQUIRE) == wake_seq) {
        asm volatile("wfi" ::: "memory");
    }
    arch_enable_irq();
    arch_disable_irq();
#elif defined(ARCH_LOONGARCH64)
    if (!__atomic_load_n(&cpu->ipi_pending, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&cpu->tlb_req, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&g_sched_wake_seq, __ATOMIC_ACQUIRE) == wake_seq) {
        la_cpu_idle();
    }
#endif
    if (__atomic_load_n(&cpu->tlb_req, __ATOMIC_ACQUIRE) != 0U) {
        arch_tlb_service_shootdown();
    }
    if (__atomic_load_n(&g_rt_timer_earliest_ns, __ATOMIC_RELAXED) != 0ULL) {
        klock_acquire_rt();
    } else {
        klock_acquire();
    }
}

void sched_run(void) {
    cpu_local_t *cpu = cpu_this();
    arch_disable_irq();
    klock_acquire();
    for (;;) {
        if (__builtin_expect(g_smp_online_cpus > 1U, 0)) {
            sched_finalize_prev_slow();
            cpu->idle = 0U;
            __atomic_fetch_and(&cpu->ipi_pending, ~(IPI_RESCHED | IPI_KLOCK), __ATOMIC_ACQ_REL);
            if (__builtin_expect(__atomic_load_n(&cpu->tlb_flush_all, __ATOMIC_ACQUIRE) != 0U, 0)) {
                __atomic_store_n(&cpu->tlb_flush_all, 0U, __ATOMIC_RELEASE);
                arch_tlb_flush_local_all();
            }
        }
        cpu->current = NULL;
        uint64_t now = arch_time_ns();
        wakeup_timers(now);
        uint32_t wake_seq = 0U;
        if (__builtin_expect(g_smp_online_cpus > 1U, 0)) {
            wake_seq = __atomic_load_n(&g_sched_wake_seq, __ATOMIC_ACQUIRE);
        }
        proc_t *next = pick_next_eevdf(NULL);
        if (!next) {
            uint64_t target = sched_earliest_timer_ns(now);
            if (target != 0 && target <= now) {
                continue;
            }
            if (__builtin_expect(g_smp_online_cpus > 1U, 0)) {
                sched_idle_smp(cpu, now, target, wake_seq);
                continue;
            }
            bool low_lat = (g_pm_qos_zero_refs > 0 || g_rt_timer_earliest_ns != 0);
            uint64_t poll_cap = low_lat ? 5000000ULL : 250000ULL;
            if (target != 0 && (target - now) <= poll_cap) {
                while (arch_time_ns() < target) {
                    asm volatile("" ::: "memory");
                }
                continue;
            }
            if (low_lat && target != 0) {
                uint64_t early = (target > now + 2000000ULL) ? (target - 2000000ULL) : (now + 5000ULL);
                if (early > now + 100000000ULL) early = now + 100000000ULL;
                cpu->next_timer_ns = early;
                arch_timer_set_next(early - now);
            } else {
                sched_rearm_timer(now, true);
            }
#if defined(ARCH_RISCV64)
            asm volatile("wfi" ::: "memory");
            arch_enable_irq();
            arch_disable_irq();
#elif defined(ARCH_LOONGARCH64)
            la_cpu_idle();
#endif
            continue;
        }

        cpu->current = next;
        next->state = PROC_RUNNING;
        if (__builtin_expect(g_smp_online_cpus > 1U, 0)) {
            __atomic_store_n(&next->on_cpu, (int8_t)cpu->cpu_id, __ATOMIC_RELEASE);
            next->last_cpu = (int8_t)cpu->cpu_id;
        }
        sched_sync_proc(next);
        if (next->vdeadline <= next->vruntime) {
            update_vdeadline(next);
        }
        uint64_t run_now = arch_time_ns();
        next->last_run_ns = run_now;
        next->need_resched = false;
        g_stats.sched_switches++;

        if (cpu->next_timer_ns == 0 || cpu->next_timer_ns <= run_now ||
            (g_rt_timer_earliest_ns != 0 && g_rt_timer_earliest_ns < cpu->next_timer_ns) ||
            (cpu->next_timer_ns > run_now + 1020000ULL && sched_has_other_runnable(next)) ||
            __builtin_expect((next->itimer_expire_ns[1] | next->itimer_expire_ns[2]) != 0, 0)) {
            sched_rearm_timer(run_now, false);
        }

        if (next->mm && next->mm->pgtbl_pa != arch_pgtbl_current()) {
            arch_pgtbl_switch(next->mm->pgtbl_pa);
        }
        arch_fpu_activate(next);
        arch_context_switch(&cpu->sched_ctx, &next->ctx);
        cpu_this_reload_barrier();
    }
}
