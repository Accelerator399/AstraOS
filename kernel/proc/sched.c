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
 *  - Uses O(active) 64-bit state bitmasks and wait-channel hash counters so scheduling,
 *    timer wakeups, and IPC wakeups avoid full MAX_PROCS table scans.
 *  - Strict RT priority band (SCHED_FIFO / SCHED_RR, priority 1..99) with dynamic
 *    high-resolution timer rearming for low-jitter real-time workloads.
 *  - Supports toggling `sched_set_mode_rr(true)` for quantitative EEVDF vs RR comparison.
 */

#define NICE0_WEIGHT     1024ULL
#define DEFAULT_SLICE_NS 4000000ULL  /* 4 ms */
#define BOOST_SLICE_NS   3500000ULL  /* 3.5 ms gentle latency nudge without starving non-IPC tasks */
#define BM_WORDS         ((MAX_PROCS + 63) / 64)
#define CHAN_HASH_SIZE   256
#define GRP_HASH_SIZE    256

static context_t g_sched_ctx;
static bool      g_rr_mode = false;
static int       g_rr_cursor = 0;
static int       g_rt_cursor = 0;
static uint64_t  g_min_vruntime = 0;
static uint64_t  g_next_timer_ns = 0;
static uint64_t  g_rt_timer_earliest_ns = 0;
static int32_t   g_pm_qos_zero_refs = 0;
static uint64_t  g_sleep_seq = 0;
static proc_t   *g_futex_tmp[MAX_PROCS];

static uint64_t  g_bm_runnable[BM_WORDS];
static uint64_t  g_bm_rt_runnable[BM_WORDS];
static uint64_t  g_bm_sleeping[BM_WORDS];
static uint64_t  g_bm_timer[BM_WORDS];
static uint64_t  g_bm_rt_timer[BM_WORDS];
static void     *g_tracked_chan[MAX_PROCS];
static void     *g_tracked_extra[MAX_PROCS][MAX_WAIT_CHANS];
static uint8_t   g_tracked_extra_cnt[MAX_PROCS];
static uint16_t  g_chan_waiters[CHAN_HASH_SIZE];
static pid_t     g_tracked_grp[MAX_PROCS];
static uint16_t  g_grp_cnt[GRP_HASH_SIZE];
static uint32_t  g_active_groups = 0;

static inline int ctz64(uint64_t x) {
    static const uint8_t debruijn[64] = {
         0,  1, 48,  2, 57, 49, 28,  3,
        61, 58, 50, 42, 38, 29, 17,  4,
        62, 55, 59, 36, 53, 51, 43, 22,
        45, 39, 33, 30, 24, 18, 12,  5,
        63, 47, 56, 27, 60, 41, 37, 16,
        54, 35, 52, 21, 44, 32, 23, 11,
        46, 26, 40, 15, 34, 20, 31, 10,
        25, 14, 19,  9, 13,  8,  7,  6
    };
    return (int)debruijn[((x & (uint64_t)(-(int64_t)x)) * 0x03F79D71B4CB0A89ULL) >> 58];
}

static inline uint32_t chan_hash(const void *c) {
    uintptr_t x = (uintptr_t)c;
    return (uint32_t)(((x >> 4) ^ (x >> 12) ^ (x >> 20)) & (CHAN_HASH_SIZE - 1));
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

    bool is_runnable  = (p->state == PROC_RUNNABLE);
    bool is_sleeping  = (p->state == PROC_SLEEPING);
    bool is_alive     = (p->state != PROC_UNUSED && p->state != PROC_ZOMBIE);
    bool has_sleep_to = (is_sleeping && p->sleep_until_ns != 0);
    bool has_itimer   = (p->itimer_expire_ns[0] != 0 || p->itimer_expire_ns[1] != 0 || p->itimer_expire_ns[2] != 0);
    bool has_timer    = has_sleep_to || (is_alive && has_itimer);
    bool has_rt_timer = (has_sleep_to && p->sched_priority > 0);

    bool had_rt_timer = (g_bm_rt_timer[w] & bit) != 0;
    if (is_runnable) g_bm_runnable[w] |= bit; else g_bm_runnable[w] &= ~bit;
    if (is_runnable && p->sched_priority > 0) g_bm_rt_runnable[w] |= bit; else g_bm_rt_runnable[w] &= ~bit;
    if (is_sleeping) g_bm_sleeping[w] |= bit; else g_bm_sleeping[w] &= ~bit;
    if (has_timer)   g_bm_timer[w] |= bit; else g_bm_timer[w] &= ~bit;
    if (has_rt_timer) g_bm_rt_timer[w] |= bit; else g_bm_rt_timer[w] &= ~bit;
    if (__builtin_expect(has_rt_timer || had_rt_timer, 0)) {
        uint64_t earliest = 0;
        for (int rw = 0; rw < BM_WORDS; rw++) {
            uint64_t rm = g_bm_rt_timer[rw];
            while (rm) {
                int rb = ctz64(rm);
                rm &= rm - 1;
                proc_t *rp = &g_procs[(rw << 6) + rb];
                if (rp->state == PROC_SLEEPING && rp->sleep_until_ns) {
                    if (earliest == 0 || rp->sleep_until_ns < earliest) {
                        earliest = rp->sleep_until_ns;
                    }
                }
            }
        }
        g_rt_timer_earliest_ns = earliest;
    }

    void *new_chan = is_sleeping ? p->wait_chan : NULL;
    void *old_chan = g_tracked_chan[idx];
    if (old_chan != new_chan) {
        if (old_chan) {
            uint32_t h = chan_hash(old_chan);
            if (g_chan_waiters[h] > 0) g_chan_waiters[h]--;
        }
        if (new_chan) {
            uint32_t h = chan_hash(new_chan);
            g_chan_waiters[h]++;
        }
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

    if (is_alive && has_itimer) {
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
    g_next_timer_ns = 0;
    g_rt_timer_earliest_ns = 0;
    g_pm_qos_zero_refs = 0;
    g_sleep_seq = 0;
    g_rr_mode = false;
    memset(g_bm_runnable, 0, sizeof(g_bm_runnable));
    memset(g_bm_rt_runnable, 0, sizeof(g_bm_rt_runnable));
    memset(g_bm_sleeping, 0, sizeof(g_bm_sleeping));
    memset(g_bm_timer, 0, sizeof(g_bm_timer));
    memset(g_bm_rt_timer, 0, sizeof(g_bm_rt_timer));
    memset(g_tracked_chan, 0, sizeof(g_tracked_chan));
    memset(g_tracked_extra, 0, sizeof(g_tracked_extra));
    memset(g_tracked_extra_cnt, 0, sizeof(g_tracked_extra_cnt));
    memset(g_chan_waiters, 0, sizeof(g_chan_waiters));
    memset(g_tracked_grp, 0, sizeof(g_tracked_grp));
    memset(g_grp_cnt, 0, sizeof(g_grp_cnt));
    g_active_groups = 0;
    arch_fpu_reset();
}

void sched_set_mode_rr(bool rr_mode) {
    g_rr_mode = rr_mode;
}

static inline uint64_t scale_vtime(uint64_t t, uint32_t ew) {
    return (ew == NICE0_WEIGHT) ? t : (t * NICE0_WEIGHT) / ew;
}

static void update_vdeadline(proc_t *p) {
    uint64_t slice = p->io_boost ? BOOST_SLICE_NS : p->slice_ns;
    uint32_t ew = effective_weight(p);
    p->vdeadline = p->vruntime + scale_vtime(slice, ew);
}

static bool any_normal_runnable_other_than(int skip_idx) {
    for (int w = 0; w < BM_WORDS; w++) {
        uint64_t m = g_bm_runnable[w] & ~g_bm_rt_runnable[w];
        if (skip_idx >= 0 && w == (skip_idx >> 6)) m &= ~(1ULL << (skip_idx & 63));
        if (m) return true;
    }
    return false;
}

bool sched_has_other_runnable(const proc_t *self) {
    int skip_idx = (self && self >= g_procs && self < g_procs + MAX_PROCS)
                 ? (int)(self - g_procs) : -1;
    for (int w = 0; w < BM_WORDS; w++) {
        uint64_t m = g_bm_runnable[w];
        if (skip_idx >= 0 && w == (skip_idx >> 6)) m &= ~(1ULL << (skip_idx & 63));
        if (m) return true;
    }
    return false;
}

void sched_enqueue(proc_t *p) {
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
    if (was_irq) arch_enable_irq();
}

static void sched_rearm_timer(uint64_t now_ns, bool force) {
    bool other_runnable = false;
    int cur_idx = (g_current && g_current->state == PROC_RUNNING)
                ? (int)(g_current - g_procs) : -1;
    for (int w = 0; w < BM_WORDS; w++) {
        uint64_t m = g_bm_runnable[w];
        if (cur_idx >= 0 && w == (cur_idx >> 6)) m &= ~(1ULL << (cur_idx & 63));
        if (m) { other_runnable = true; break; }
    }

    /* Adaptive NO_HZ_FULL: 1 ms preemption tick only when competing tasks exist;
     * otherwise 100 ms housekeeping ceiling so single-task workloads suffer zero tick jitter. */
    uint64_t default_delta = other_runnable ? 1000000ULL : 100000000ULL;
    uint64_t target = now_ns + default_delta;

    for (int w = 0; w < BM_WORDS; w++) {
        uint64_t m = g_bm_timer[w];
        while (m) {
            int b = ctz64(m);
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

    if (g_current && g_current->state == PROC_RUNNING) {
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
        arch_timer_set_next(target - now_ns);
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
    for (int w = 0; w < BM_WORDS; w++) {
        uint64_t m = g_bm_timer[w];
        while (m) {
            int b = ctz64(m);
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
    for (int w = 0; w < BM_WORDS; w++) {
        uint64_t m = g_bm_timer[w];
        while (m) {
            int b = ctz64(m);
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
    if (g_current && g_current->sched_priority == 0) {
        for (int w = 0; w < BM_WORDS; w++) {
            if (g_bm_rt_runnable[w]) {
                g_current->need_resched = true;
                break;
            }
        }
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
        if (cpu_soft < (1ULL << 39) || cpu_hard < (1ULL << 39)) {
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
        if (g_current->weight == 0) g_current->weight = (uint32_t)NICE0_WEIGHT;
        uint32_t ew = effective_weight(g_current);
        g_current->vruntime += scale_vtime(delta, ew);
        if (g_current->sched_priority == 0 &&
            !any_normal_runnable_other_than((int)(g_current - g_procs)) &&
            g_current->vruntime > g_min_vruntime) {
            g_min_vruntime = g_current->vruntime;
        }
        g_current->io_boost = false;

        /* O(1) / O(active RT) EEVDF slice-enforced preemption check */
        bool need_preempt = false;
        int cur_idx = (int)(g_current - g_procs);
        if (g_current->sched_priority == 0) {
            bool rt_runnable = false;
            bool other_runnable = false;
            for (int w = 0; w < BM_WORDS; w++) {
                if (g_bm_rt_runnable[w]) { rt_runnable = true; break; }
                uint64_t m = g_bm_runnable[w];
                if (w == (cur_idx >> 6)) m &= ~(1ULL << (cur_idx & 63));
                if (m) other_runnable = true;
            }
            if (rt_runnable) {
                need_preempt = true;
            } else if (other_runnable) {
                if (g_rr_mode || g_current->vruntime >= g_current->vdeadline) {
                    need_preempt = true;
                }
            } else if (g_current->vruntime >= g_current->vdeadline) {
                update_vdeadline(g_current);
            }
        } else {
            for (int w = 0; w < BM_WORDS; w++) {
                uint64_t m = g_bm_rt_runnable[w];
                if (w == (cur_idx >> 6)) m &= ~(1ULL << (cur_idx & 63));
                while (m) {
                    int b = ctz64(m);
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
                if (need_preempt) break;
            }
        }
        if (need_preempt) {
            g_current->need_resched = true;
        }
    }
    sched_rearm_timer(now_ns, true);
}

static proc_t *pick_next_eevdf(void) {
    /* Strict real-time priority band (SCHED_FIFO / SCHED_RR: priority 1..99) */
    uint64_t rt_any = 0;
    for (int w = 0; w < BM_WORDS; w++) rt_any |= g_bm_rt_runnable[w];
    if (rt_any) {
        proc_t *best_rt = NULL;
        int best_rt_idx = -1;
        int best_rt_prio = 0;
        int best_rt_dist = MAX_PROCS + 1;
        for (int w = 0; w < BM_WORDS; w++) {
            uint64_t m = g_bm_rt_runnable[w];
            while (m) {
                int b = ctz64(m);
                m &= m - 1;
                int idx = (w << 6) + b;
                proc_t *p = &g_procs[idx];
                if (p->state != PROC_RUNNABLE || p->sched_priority <= 0) continue;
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
        if (best_rt) {
            g_rt_cursor = (best_rt_idx + 1) % MAX_PROCS;
            return best_rt;
        }
    }

    uint64_t min_v = ~0ULL;
    int runnable_cnt = 0;
    proc_t *single = NULL;

    for (int w = 0; w < BM_WORDS; w++) {
        uint64_t m = g_bm_runnable[w];
        while (m) {
            int b = ctz64(m);
            m &= m - 1;
            int idx = (w << 6) + b;
            single = &g_procs[idx];
            uint64_t v = single->vruntime;
            if (v < min_v) min_v = v;
            runnable_cnt++;
        }
    }
    if (runnable_cnt == 0) return NULL;
    if (min_v > g_min_vruntime) g_min_vruntime = min_v;
    if (runnable_cnt == 1) {
        g_stats.sched_eevdf_picks++;
        return single;
    }

    if (g_rr_mode) {
        int best_idx = -1;
        int best_dist = MAX_PROCS + 1;
        for (int w = 0; w < BM_WORDS; w++) {
            uint64_t m = g_bm_runnable[w];
            while (m) {
                int b = ctz64(m);
                m &= m - 1;
                int idx = (w << 6) + b;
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
        return NULL;
    }

    uint64_t sum_w = 0;
    uint64_t sum_wv = 0;
    for (int w = 0; w < BM_WORDS; w++) {
        uint64_t m = g_bm_runnable[w];
        while (m) {
            int b = ctz64(m);
            m &= m - 1;
            proc_t *p = &g_procs[(w << 6) + b];
            uint32_t ew = effective_weight(p);
            uint64_t dv = p->vruntime - min_v;
            if (dv > (1ULL << 42)) dv = (1ULL << 42);
            sum_w += ew;
            sum_wv += (uint64_t)ew * dv;
        }
    }
    uint64_t avg_v = min_v + (sum_w ? (sum_wv / sum_w) : 0);
    proc_t *best = NULL;
    proc_t *fallback = NULL;

    for (int w = 0; w < BM_WORDS; w++) {
        uint64_t m = g_bm_runnable[w];
        while (m) {
            int b = ctz64(m);
            m &= m - 1;
            proc_t *p = &g_procs[(w << 6) + b];
            uint64_t slice = (p->io_boost && runnable_cnt <= 8)
                           ? BOOST_SLICE_NS
                           : (p->slice_ns ? p->slice_ns : DEFAULT_SLICE_NS);
            uint32_t ew = effective_weight(p);
            p->vdeadline = p->vruntime + scale_vtime(slice, ew);
            if (!fallback || p->vdeadline < fallback->vdeadline ||
                (p->vdeadline == fallback->vdeadline && p->pid < fallback->pid)) {
                fallback = p;
            }
            /* Strict weighted EEVDF eligibility: vruntime <= weighted_avg_vruntime */
            if (p->vruntime <= avg_v) {
                if (!best || p->vdeadline < best->vdeadline ||
                    (p->vdeadline == best->vdeadline && p->pid < best->pid)) {
                    best = p;
                }
            }
        }
    }
    g_stats.sched_eevdf_picks++;
    return best ? best : fallback;
}

/* Direct task-to-task context switch (IRQs must be disabled).
 * Falls back to g_sched_ctx only when no runnable task exists (idle). */
static void sched_switch_out(proc_t *p, uint64_t now) {
    if (g_next_timer_ns == 0 || now >= g_next_timer_ns ||
        (g_rt_timer_earliest_ns != 0 && now >= g_rt_timer_earliest_ns)) {
        wakeup_timers(now);
    }
    proc_t *next = pick_next_eevdf();
    if (!next) {
        arch_context_switch(&p->ctx, &g_sched_ctx);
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

    g_current = next;
    next->state = PROC_RUNNING;
    sched_sync_proc(next);
    if (next->vdeadline <= next->vruntime) {
        update_vdeadline(next);
    }
    next->last_run_ns = now;
    next->need_resched = false;
    g_stats.sched_switches++;

    uint64_t slack = (g_rt_timer_earliest_ns != 0) ? 0ULL : 20000ULL;
    bool need_rearm = (g_next_timer_ns == 0 || g_next_timer_ns <= now ||
                       (g_next_timer_ns > now + 1020000ULL && sched_has_other_runnable(next)) ||
                       __builtin_expect((next->itimer_expire_ns[1] | next->itimer_expire_ns[2]) != 0, 0));
    if (!need_rearm && p->state == PROC_SLEEPING && p->sleep_until_ns &&
        p->sleep_until_ns + slack < g_next_timer_ns) {
        need_rearm = true;
    }
    if (!need_rearm && g_rt_timer_earliest_ns != 0 &&
        g_rt_timer_earliest_ns < g_next_timer_ns) {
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
        uint32_t ew = effective_weight(p);
        p->vruntime += scale_vtime(delta, ew);
        if (p->sched_priority == 0 &&
            !any_normal_runnable_other_than((int)(p - g_procs)) &&
            p->vruntime > g_min_vruntime) {
            g_min_vruntime = p->vruntime;
        }
        update_vdeadline(p);
        p->state = PROC_RUNNABLE;
        sched_sync_proc(p);
    }
    sched_switch_out(p, now);
    if (was_irq) arch_enable_irq();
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
    sched_switch_out(p, now);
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
    sched_switch_out(p, now);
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
    sched_switch_out(p, now);
    if (was_irq) arch_enable_irq();
}

static void sort_waiters_fifo(proc_t **a, int n) {
    static const int gaps[] = {701, 301, 132, 57, 23, 10, 4, 1};
    for (int gi = 0; gi < (int)(sizeof(gaps) / sizeof(gaps[0])); gi++) {
        int gap = gaps[gi];
        if (gap >= n) continue;
        for (int i = gap; i < n; i++) {
            proc_t *tmp = a[i];
            uint64_t seq = tmp->sleep_seq;
            int j = i;
            while (j >= gap && a[j - gap]->sleep_seq > seq) {
                a[j] = a[j - gap];
                j -= gap;
            }
            a[j] = tmp;
        }
    }
}

void sched_wake_n(void *chan, int max_wake) {
    if (!chan) return;
    bool was_irq = arch_irq_enabled();
    arch_disable_irq();
    if (g_chan_waiters[chan_hash(chan)] == 0) {
        if (was_irq) arch_enable_irq();
        return;
    }
    int woken = 0;
    for (int w = 0; w < BM_WORDS; w++) {
        uint64_t m = g_bm_sleeping[w];
        while (m) {
            int b = ctz64(m);
            m &= m - 1;
            proc_t *p = &g_procs[(w << 6) + b];
            if (p->state == PROC_SLEEPING) {
                bool matched = (p->wait_chan == chan);
                if (!matched && p->wait_chan_cnt > 0) {
                    for (uint8_t i = 0; i < p->wait_chan_cnt; i++) {
                        if (p->wait_chans[i] == chan) {
                            matched = true;
                            break;
                        }
                    }
                }
                if (matched) {
                    p->wait_chan = NULL;
                    p->wait_chan_cnt = 0;
                    p->sleep_until_ns = 0;
                    p->io_boost = true;
                    g_stats.sched_io_boosts++;
                    sched_enqueue(p);
                    woken++;
                    if (max_wake > 0 && woken >= max_wake) {
                        if (was_irq) arch_enable_irq();
                        return;
                    }
                    if (g_chan_waiters[chan_hash(chan)] == 0) {
                        if (was_irq) arch_enable_irq();
                        return;
                    }
                }
            }
        }
    }
    if (was_irq) arch_enable_irq();
}

void sched_wake(void *chan) {
    sched_wake_n(chan, 0);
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
    int n = 0;
    for (int w = 0; w < BM_WORDS; w++) {
        uint64_t m = g_bm_sleeping[w];
        while (m) {
            int b = ctz64(m);
            m &= m - 1;
            proc_t *p = &g_procs[(w << 6) + b];
            if (p->state == PROC_SLEEPING && p->wait_chan == chan) {
                g_futex_tmp[n++] = p;
            }
        }
    }
    if (n > max_wake) {
        sort_waiters_fifo(g_futex_tmp, n);
    }
    int limit = (n < max_wake) ? n : max_wake;
    bool boost = (max_wake == 1);
    for (int i = 0; i < limit; i++) {
        proc_t *p = g_futex_tmp[i];
        p->wait_chan = NULL;
        p->wait_chan_cnt = 0;
        p->sleep_until_ns = 0;
        p->sleep_timed_out = false;
        p->futex_woken = true;
        if (boost) p->io_boost = true;
        sched_enqueue(p);
    }
    if (was_irq) arch_enable_irq();
    return limit;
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
    int n = 0;
    for (int w = 0; w < BM_WORDS; w++) {
        uint64_t m = g_bm_sleeping[w];
        while (m) {
            int b = ctz64(m);
            m &= m - 1;
            proc_t *p = &g_procs[(w << 6) + b];
            if (p->state == PROC_SLEEPING && p->wait_chan == ch1) {
                g_futex_tmp[n++] = p;
            }
        }
    }
    if (n > max_wake) {
        sort_waiters_fifo(g_futex_tmp, n);
    }
    int woken = 0;
    int requeued = 0;
    for (int i = 0; i < n; i++) {
        proc_t *p = g_futex_tmp[i];
        if (woken < max_wake) {
            p->wait_chan = NULL;
            p->wait_chan_cnt = 0;
            p->sleep_until_ns = 0;
            p->sleep_timed_out = false;
            p->futex_woken = true;
            sched_enqueue(p);
            woken++;
        } else if (requeued < max_req) {
            p->wait_chan = ch2;
            sched_sync_proc(p);
            requeued++;
        } else {
            break;
        }
    }
    if (was_irq) arch_enable_irq();
    return woken + requeued;
}

void sched_run(void) {
    for (;;) {
        arch_disable_irq();
        uint64_t now = arch_time_ns();
        wakeup_timers(now);
        proc_t *next = pick_next_eevdf();
        if (!next) {
            uint64_t target = sched_earliest_timer_ns(now);
            if (target != 0 && target <= now) {
                continue;
            }
            /* PM QoS (/dev/cpu_dma_latency <= 100 us), active RT timer, or short
             * cpuidle-haltpoll window: stay in C0 poll instead of wfi/idle so QEMU
             * does not park the vCPU in host ppoll(). */
            uint64_t poll_cap = (g_pm_qos_zero_refs > 0 || g_rt_timer_earliest_ns != 0)
                              ? 50000000ULL : 500000ULL;
            if (target != 0 && (target - now) <= poll_cap) {
                while (arch_time_ns() < target) {
                    asm volatile("" ::: "memory");
                }
                continue;
            }
            /* Dynamic one-shot high-resolution wakeup timer for sleeping tasks */
            sched_rearm_timer(now, true);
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
        sched_sync_proc(next);
        if (next->vdeadline <= next->vruntime) {
            update_vdeadline(next);
        }
        uint64_t run_now = arch_time_ns();
        next->last_run_ns = run_now;
        next->need_resched = false;
        g_stats.sched_switches++;

        if (g_next_timer_ns == 0 || g_next_timer_ns <= run_now ||
            (g_rt_timer_earliest_ns != 0 && g_rt_timer_earliest_ns < g_next_timer_ns) ||
            (g_next_timer_ns > run_now + 1020000ULL && sched_has_other_runnable(next)) ||
            __builtin_expect((next->itimer_expire_ns[1] | next->itimer_expire_ns[2]) != 0, 0)) {
            sched_rearm_timer(run_now, false);
        }

        if (next->mm && next->mm->pgtbl_pa != arch_pgtbl_current()) {
            arch_pgtbl_switch(next->mm->pgtbl_pa);
        }
        arch_fpu_activate(next);
        arch_context_switch(&g_sched_ctx, &next->ctx);
        g_current = NULL;
    }
}
