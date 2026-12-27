/* ============================================================================
 * pressure.c -- Kernel Memory Pressure Notifications & Reclaim Seam
 *
 * Implements:
 *   - 4-level memory pressure classifier (NORMAL / LOW / HIGH / CRITICAL)
 *   - Per-threshold 5-tick consecutive hysteresis in both directions
 *   - Static 32-slot callback table protected by an irqsave spinlock
 *   - 16-entry FIFO pending-transition ring so sys_wq saturation never drops
 *     or overwrites an undelivered HIGH/CRITICAL transition
 *   - 1 Hz monotonic-time-gated single-shot timer + DPC sampler capped at
 *     MM_PRESSURE_MAX_REARM_TICKS (<= 0.5 s even after a 2000 Hz -> 64 Hz drop)
 *   - Built-in shrinkers: glyph cache eviction (LOW), disk buffer flush (HIGH),
 *     SLAB reaper hook (CRITICAL)
 *   - Blocking frame allocation path (pmm_alloc_frame_wait) with entry-captured
 *     absolute deadline, bounded non-blocking direct reclaim, async disk flush,
 *     scheduler-backed THREAD_BLOCKED generation wait with broadcast wakeup,
 *     and PSI QUOTA_STALL_MEM instrumentation
 * ============================================================================ */

#include "kernel/mm/pressure.h"
#include "kernel/mm/pmm.h"
#include "kernel/quota/quota_stall.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/irql.h"
#include "kernel/sched/ktimer.h"
#include "kernel/sched/dpc.h"
#include "kernel/sched/workqueue.h"
#include "kernel/sched/kworker.h"
#include "kernel/sched/task.h"
#include "kernel/ob/ob_job.h"
#include "kernel/fs/vfs.h"
#include "kernel/time/mono_clock.h"
#include "kernel/timer.h"
#include "kernel/klog.h"
#include "font_mgr.h"

/* System work queue created in Phase 3 (boot_desktop.c) before quota_pressure_init. */
extern workqueue_t *sys_wq;

/* ---- Parallel tables & compile-time invariants --------------------------- */

static const char *const s_level_names[MM_PRESSURE_LEVEL_COUNT] = {
    "NORMAL",
    "LOW",
    "HIGH",
    "CRITICAL"
};

_Static_assert(sizeof(s_level_names) / sizeof(s_level_names[0]) == MM_PRESSURE_LEVEL_COUNT,
               "s_level_names must match MM_PRESSURE_LEVEL_COUNT");

/* Boundary thresholds separating:
 *   [0] NORMAL <-> LOW      (64 MiB)
 *   [1] LOW    <-> HIGH     (16 MiB)
 *   [2] HIGH   <-> CRITICAL ( 4 MiB) */
static const uint64_t s_thresh_frames[MM_PRESSURE_LEVEL_COUNT - 1] = {
    MM_PRESSURE_THRESH_LOW_FRAMES,
    MM_PRESSURE_THRESH_HIGH_FRAMES,
    MM_PRESSURE_THRESH_CRIT_FRAMES
};

_Static_assert(sizeof(s_thresh_frames) / sizeof(s_thresh_frames[0]) ==
               (MM_PRESSURE_LEVEL_COUNT - 1),
               "s_thresh_frames must have one threshold per level boundary");

/* ---- Callback table, hysteresis state, & FIFO pending ring --------------- */

typedef struct mm_pressure_slot {
    uint8_t             active;
    mm_pressure_level_t min_level;
    mm_pressure_cb_t    cb;
} mm_pressure_slot_t;

typedef struct mm_pressure_pending_rec {
    mm_pressure_level_t level;
    uint64_t            free_frames;
} mm_pressure_pending_rec_t;

/* Protects s_slots, s_below_streak, s_above_streak, s_pending_ring/head/count,
 * s_last_poll_ns, and level transitions. ISR/DPC-reachable so always acquired
 * with spin_lock_irqsave. Never held across klog, VFS I/O, or callbacks. */
static spinlock_t                s_pressure_lock = SPINLOCK_INIT;
static mm_pressure_slot_t        s_slots[MM_PRESSURE_MAX_CALLBACKS];
static uint8_t                   s_below_streak[MM_PRESSURE_LEVEL_COUNT - 1];
static uint8_t                   s_above_streak[MM_PRESSURE_LEVEL_COUNT - 1];
static mm_pressure_pending_rec_t s_pending_ring[MM_PRESSURE_PENDING_RING];
static uint32_t                  s_pending_head;
static uint32_t                  s_pending_count;
static uint64_t                  s_last_poll_ns;

/* Current debounced level (atomic acquire/release for lock-free readers). */
static volatile int              s_current_level = (int)MM_PRESSURE_NORMAL;

/* Lifecycle and async dispatch coalescing flags. */
static volatile int              s_ready = 0;
static volatile int              s_subsys_wired = 0;
static volatile int              s_init_attempted = 0;
static volatile int              s_init_busy = 0;
static volatile int              s_init_retry_token = -1;
static volatile uint64_t         s_last_init_retry_ns = 0ULL;
static volatile int              s_dispatch_queued = 0;
static volatile int              s_disk_flush_queued = 0;
static volatile uint64_t         s_glyph_evict_gen = 0ULL;
static volatile uint64_t         s_glyph_restored_gen = 0ULL;
static volatile int              s_glyph_restore_queued = 0;
static uint8_t                   s_glyph_restore_streak = 0;

/* Dedicated PASSIVE_LEVEL fallback worker (spawned if boot-time sys_wq is
 * absent). Runs directly as a kthread without workqueue_create(), avoiding
 * any worker_pid startup race and never executing blocking callbacks on the
 * timed allocation path. Lock order: s_worker_lock -> s_pressure_lock. */
static spinlock_t                s_worker_lock = SPINLOCK_INIT;
static volatile int              s_worker_started = 0;
static volatile int              s_worker_ready = 0;
static volatile uint32_t         s_worker_pid = 0;
static volatile uint32_t         s_worker_tid = 0;
static volatile int              s_worker_kick = 0;
#ifdef KERNEL_TESTS
static volatile int              s_worker_stop = 0;
static int                       s_test_worker_tid = -1;
#endif

/* Optional SLAB reaper hook (atomic pointer). */
static mm_slab_reaper_fn_t       s_slab_reaper = (mm_slab_reaper_fn_t)0;

/* 1 Hz monotonic-time-gated single-shot timer and DPC (serialized by
 * s_poll_timer_lock so timer DPC and rate-change callback never race KeSetTimer). */
static spinlock_t                s_poll_timer_lock = SPINLOCK_INIT;
static kernel_timer_t            s_poll_timer;
static KDPC                      s_poll_dpc;

/* ---- Scheduler-backed generation-aware wait queue ------------------------ */

typedef struct mm_pressure_waiter {
    uint8_t  active;
    uint32_t pid;
    uint32_t tid;
    uint64_t deadline_ns;
} mm_pressure_waiter_t;

/* Protects s_waitq[] and s_waitq_timer arming. Always irqsave (pmm_free_frame
 * may notify from any IRQL). Never held across yield(). */
static spinlock_t                s_waitq_lock = SPINLOCK_INIT;
static mm_pressure_waiter_t      s_waitq[MM_PRESSURE_MAX_WAITERS];
static kernel_timer_t            s_waitq_timer;
static KDPC                      s_waitq_dpc;
static volatile uint32_t         s_waiters = 0;
static volatile uint64_t         s_free_gen = 0;

#ifdef KERNEL_TESTS
static volatile int              s_test_paused           = 0;
static volatile int              s_test_fail_enqueue       = 0;
static volatile int              s_test_hide_sys_wq        = 0;
static volatile int              s_test_fail_worker_create = 0;
static volatile int              s_test_force_miss         = 0;
static mm_pressure_test_hook_t   s_test_before_wait_hook = (mm_pressure_test_hook_t)0;
static void                     *s_test_before_wait_ctx  = (void *)0;
static mm_pressure_test_hook_t   s_test_initial_hook     = (mm_pressure_test_hook_t)0;
static void                     *s_test_initial_ctx      = (void *)0;
static volatile uint64_t         s_test_wakeups          = 0;
static volatile uint64_t         s_test_async_flushes    = 0;
static volatile uint64_t         s_test_flushes_done     = 0;
static volatile uint32_t         s_test_dispatching      = 0;
static volatile uint64_t         s_test_wait_entries     = 0;
static volatile uint64_t         s_test_blocked_entries  = 0;
#endif

/* ---- Helpers ------------------------------------------------------------- */

static uint64_t mm_pressure_ticks_for_ns(uint64_t delay_ns, uint32_t hz)
{
    uint64_t ms;
    uint64_t ticks;

    if (hz == 0u)
        hz = 100u;
    ms = (delay_ns + 999999ULL) / 1000000ULL;
    if (ms == 0ULL)
        ms = 1ULL;
    ticks = ((uint64_t)hz * ms + 999ULL) / 1000ULL;
    if (ticks == 0ULL)
        ticks = 1ULL;
    /* Bound single-shot arm length so a sudden 2000 Hz -> 64 Hz heartbeat drop
     * still wakes within <= 0.5 s instead of stalling for 31.25 s. */
    if (ticks > MM_PRESSURE_MAX_REARM_TICKS)
        ticks = MM_PRESSURE_MAX_REARM_TICKS;
    return ticks;
}

/* Deadline-aware tick budget for allocation wait timers: compute against
 * MM_PRESSURE_MIN_HZ (64 Hz) floor. Returns 0 when rem_ns is shorter than
 * one worst-case 64 Hz tick (MM_PRESSURE_MIN_TICK_NS) so the caller will not
 * block for another whole tick past its deadline. */
static uint64_t mm_pressure_waitq_ticks_for_ns(uint64_t rem_ns)
{
    uint64_t ticks;

    if (rem_ns < MM_PRESSURE_MIN_TICK_NS)
        return 0ULL;
    ticks = (rem_ns * (uint64_t)MM_PRESSURE_MIN_HZ) / 1000000000ULL;
    if (ticks > MM_PRESSURE_MAX_REARM_TICKS)
        ticks = MM_PRESSURE_MAX_REARM_TICKS;
    return ticks;
}

static void mm_pressure_pending_push_locked(mm_pressure_level_t level, uint64_t free_frames)
{
    if (s_pending_count < MM_PRESSURE_PENDING_RING) {
        uint32_t idx = (s_pending_head + s_pending_count) % MM_PRESSURE_PENDING_RING;
        s_pending_ring[idx].level = level;
        s_pending_ring[idx].free_frames = free_frames;
        s_pending_count++;
    } else {
        /* Ring full under sustained saturation: fold the prior tail into the
         * penultimate slot if it had higher severity (preserving severe
         * reclaim obligations), and always store the latest qualified state
         * in the tail slot so recovery notifications are never discarded. */
        uint32_t prev = (s_pending_head + s_pending_count - 2u) % MM_PRESSURE_PENDING_RING;
        uint32_t tail = (s_pending_head + s_pending_count - 1u) % MM_PRESSURE_PENDING_RING;
        if (s_pending_ring[tail].level >= s_pending_ring[prev].level)
            s_pending_ring[prev] = s_pending_ring[tail];
        s_pending_ring[tail].level = level;
        s_pending_ring[tail].free_frames = free_frames;
    }
}

/* ---- Built-in shrinkers -------------------------------------------------- */

static void mm_pressure_try_glyph_restore(void)
{
    uint64_t ev_gen;

    if (mm_pressure_get_level() != MM_PRESSURE_NORMAL)
        return;
    /* Require >= 64 frames (256 KiB) headroom above the LOW threshold so
     * allocating the 17-page glyph cache cannot push free frames back below
     * LOW and trigger a restore/evict oscillation loop. */
    if (pmm_get_free_frames() < (MM_PRESSURE_THRESH_LOW_FRAMES + 64ULL))
        return;

    ev_gen = __atomic_load_n(&s_glyph_evict_gen, __ATOMIC_ACQUIRE);
    if (ev_gen == __atomic_load_n(&s_glyph_restored_gen, __ATOMIC_ACQUIRE))
        return;

    if (ttf_glyph_cache_restore() > 0u) {
        /* Only mark this exact eviction generation restored; a concurrent
         * direct-reclaim eviction increments s_glyph_evict_gen past ev_gen
         * so it will still be restored after the next healthy streak. */
        __atomic_store_n(&s_glyph_restored_gen, ev_gen, __ATOMIC_RELEASE);
    }
}

static void mm_pressure_builtin_glyph_evict(mm_pressure_level_t level)
{
    if (level == MM_PRESSURE_NORMAL) {
        mm_pressure_try_glyph_restore();
        return;
    }
    if (ttf_glyph_cache_evict() > 0u)
        __atomic_fetch_add(&s_glyph_evict_gen, 1ULL, __ATOMIC_ACQ_REL);
}

static void mm_pressure_flush_all_disks(void)
{
    int drive;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;

    for (drive = 'A'; drive <= 'Z'; drive++) {
        struct vfs_node *root = vfs_get_drive_root((char)drive);
        if (root)
            (void)vfs_flush(root);
    }
#ifdef KERNEL_TESTS
    __atomic_fetch_add(&s_test_flushes_done, 1ULL, __ATOMIC_RELEASE);
#endif
}

static void mm_pressure_builtin_disk_flush(mm_pressure_level_t level)
{
    (void)level;
    /* Consume any already-queued direct-reclaim flush so simultaneous HIGH
     * transition + direct reclaim perform one full disk traversal, not two. */
    __atomic_store_n(&s_disk_flush_queued, 0, __ATOMIC_RELEASE);
    mm_pressure_flush_all_disks();
}

static void mm_pressure_builtin_slab_reap(mm_pressure_level_t level)
{
    mm_slab_reaper_fn_t fn;

    (void)level;
    fn = __atomic_load_n(&s_slab_reaper, __ATOMIC_ACQUIRE);
    if (fn)
        (void)fn();
}

static workqueue_t *mm_pressure_active_wq(void)
{
#ifdef KERNEL_TESTS
    if (__atomic_load_n(&s_test_hide_sys_wq, __ATOMIC_ACQUIRE))
        return (workqueue_t *)0;
#endif
    return __atomic_load_n(&sys_wq, __ATOMIC_ACQUIRE);
}

static void mm_pressure_dispatch_wq(void *arg)
{
    (void)arg;
    __atomic_store_n(&s_dispatch_queued, 0, __ATOMIC_RELEASE);
    mm_pressure_dispatch_pending();
    if (__atomic_exchange_n(&s_glyph_restore_queued, 0, __ATOMIC_ACQ_REL))
        mm_pressure_try_glyph_restore();
}

/* Dedicated PASSIVE_LEVEL fallback worker (used only when sys_wq is absent
 * at boot, or during missing-sys_wq unit tests). */
static void mm_pressure_worker_fn(void *arg)
{
    struct task *cur = task_current();
    struct thread *thr = thread_current();
    (void)arg;

    if (!cur || !thr)
        return;

    /* Detach from any inherited user job so job teardown can never kill the
     * global kernel pressure worker. */
    ob_job_detach_task(cur);

    {
        uint64_t flags;
        spin_lock_irqsave(&s_worker_lock, &flags);
        s_worker_pid = cur->pid;
        s_worker_tid = thr->id;
        __atomic_store_n(&s_worker_ready, 1, __ATOMIC_RELEASE);
        spin_unlock_irqrestore(&s_worker_lock, flags);
    }

    for (;;) {
        uint64_t flags;
        int should_sleep = 0;

        __atomic_store_n(&s_worker_kick, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_dispatch_queued, 0, __ATOMIC_RELEASE);
        mm_pressure_dispatch_pending();
        if (__atomic_exchange_n(&s_glyph_restore_queued, 0, __ATOMIC_ACQ_REL))
            mm_pressure_try_glyph_restore();

#ifdef KERNEL_TESTS
        if (__atomic_load_n(&s_worker_stop, __ATOMIC_ACQUIRE)) {
            spin_lock_irqsave(&s_worker_lock, &flags);
            __atomic_store_n(&s_worker_ready, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_worker_started, 0, __ATOMIC_RELEASE);
            spin_unlock_irqrestore(&s_worker_lock, flags);
            return;
        }
#endif

        spin_lock_irqsave(&s_worker_lock, &flags);
        if (!__atomic_load_n(&s_worker_kick, __ATOMIC_ACQUIRE)) {
            uint64_t pflags;
            uint32_t pending;
            spin_lock_irqsave(&s_pressure_lock, &pflags);
            pending = s_pending_count;
            spin_unlock_irqrestore(&s_pressure_lock, pflags);
            if (pending == 0u &&
                !__atomic_load_n(&s_disk_flush_queued, __ATOMIC_ACQUIRE) &&
                !__atomic_load_n(&s_glyph_restore_queued, __ATOMIC_ACQUIRE)) {
                thr->state = THREAD_BLOCKED;
                should_sleep = 1;
            }
        }
        spin_unlock_irqrestore(&s_worker_lock, flags);

        if (should_sleep)
            yield();
    }
}

static void mm_pressure_worker_task_entry(void)
{
    mm_pressure_worker_fn((void *)0);
}

static int mm_pressure_start_fallback_worker(void)
{
    if (__atomic_load_n(&s_worker_started, __ATOMIC_ACQUIRE))
        return 1;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return 0;
#ifdef KERNEL_TESTS
    if (__atomic_load_n(&s_test_fail_worker_create, __ATOMIC_ACQUIRE))
        return 0;
#endif
    if (__atomic_exchange_n(&s_worker_started, 1, __ATOMIC_ACQ_REL) == 0) {
        int pid = task_create(mm_pressure_worker_task_entry, "mm_pressure");
        if (pid < 0) {
            __atomic_store_n(&s_worker_started, 0, __ATOMIC_RELEASE);
            return 0;
        }
        /* Detach immediately from any user job inherited by task_create(). */
        {
            struct task *wt = task_get_by_pid((uint32_t)pid);
            if (wt)
                ob_job_detach_task(wt);
        }
    }
    return 1;
}

static int mm_pressure_wake_fallback_worker(void)
{
    uint64_t flags;
    int started;

#ifdef KERNEL_TESTS
    if (__atomic_load_n(&s_test_fail_enqueue, __ATOMIC_ACQUIRE))
        return 0;
#endif
    spin_lock_irqsave(&s_worker_lock, &flags);
    started = __atomic_load_n(&s_worker_started, __ATOMIC_ACQUIRE);
    if (started) {
        __atomic_store_n(&s_worker_kick, 1, __ATOMIC_RELEASE);
        if (__atomic_load_n(&s_worker_ready, __ATOMIC_ACQUIRE)) {
            struct task *t = task_get_by_pid(s_worker_pid);
            if (t && s_worker_tid < t->num_threads)
                task_wake_thread(t, s_worker_tid);
        }
    }
    spin_unlock_irqrestore(&s_worker_lock, flags);
    return started;
}

static int mm_pressure_dispatch_submit(void)
{
    workqueue_t *wq;

#ifdef KERNEL_TESTS
    if (__atomic_load_n(&s_test_fail_enqueue, __ATOMIC_ACQUIRE))
        return 0;
#endif
    wq = mm_pressure_active_wq();
    if (wq)
        return workqueue_enqueue(wq, mm_pressure_dispatch_wq, (void *)0);
    return mm_pressure_wake_fallback_worker();
}

static void mm_pressure_queue_async_disk_flush(void)
{
    if (__atomic_exchange_n(&s_disk_flush_queued, 1, __ATOMIC_ACQ_REL) == 0) {
        if (mm_pressure_dispatch_submit() == 0) {
            __atomic_store_n(&s_disk_flush_queued, 0, __ATOMIC_RELEASE);
        } else {
#ifdef KERNEL_TESTS
            __atomic_fetch_add(&s_test_async_flushes, 1ULL, __ATOMIC_RELAXED);
#endif
        }
    }
}

/* Bounded, non-blocking reclaim safe to run synchronously inside
 * pmm_alloc_frame_wait() without blowing its timeout budget. */
static uint64_t mm_pressure_direct_reclaim_bounded(void)
{
    uint64_t reclaimed = 0;
    uint32_t glyph_pages;
    mm_slab_reaper_fn_t reaper;

    glyph_pages = ttf_glyph_cache_evict();
    if (glyph_pages > 0u) {
        __atomic_fetch_add(&s_glyph_evict_gen, 1ULL, __ATOMIC_ACQ_REL);
        reclaimed += (uint64_t)glyph_pages;
    }
    reaper = __atomic_load_n(&s_slab_reaper, __ATOMIC_ACQUIRE);
    if (reaper)
        reclaimed += reaper();
    return reclaimed;
}

/* ---- Dedicated kthread dispatch for pressure transitions ----------------- */

static void mm_pressure_schedule_dispatch(void)
{
#ifdef KERNEL_TESTS
    if (__atomic_load_n(&s_test_paused, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&s_test_fail_enqueue, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&s_test_hide_sys_wq, __ATOMIC_ACQUIRE)) {
        return;
    }
#endif
    if (__atomic_exchange_n(&s_dispatch_queued, 1, __ATOMIC_ACQ_REL) == 0) {
        if (mm_pressure_dispatch_submit())
            return;
        /* Dispatch unavailable: release queued flag so the next sample/tick
         * retries the preserved FIFO transitions. */
        __atomic_store_n(&s_dispatch_queued, 0, __ATOMIC_RELEASE);
    }
}

/* ---- 1 Hz monotonic-time-gated timer DPC --------------------------------- */

int mm_pressure_timer_step(uint64_t now_ns, uint32_t current_hz,
                           uint64_t free_frames, uint64_t *out_next_ticks)
{
    uint64_t flags;
    uint64_t last_ns;
    uint64_t elapsed_ns;
    int due = 0;

    spin_lock_irqsave(&s_pressure_lock, &flags);
    last_ns = s_last_poll_ns;
    if (last_ns == 0ULL) {
        s_last_poll_ns = now_ns;
        elapsed_ns = 0ULL;
    } else if (now_ns >= last_ns) {
        elapsed_ns = now_ns - last_ns;
    } else {
        elapsed_ns = 0ULL;
    }

    if (elapsed_ns >= MM_PRESSURE_POLL_INTERVAL_NS) {
        s_last_poll_ns = now_ns;
        due = 1;
    }
    spin_unlock_irqrestore(&s_pressure_lock, flags);

    if (due) {
        (void)mm_pressure_sample(free_frames);
        if (out_next_ticks)
            *out_next_ticks = mm_pressure_ticks_for_ns(MM_PRESSURE_POLL_INTERVAL_NS, current_hz);
        return 1;
    }

    if (out_next_ticks) {
        uint64_t rem_ns = MM_PRESSURE_POLL_INTERVAL_NS - elapsed_ns;
        *out_next_ticks = mm_pressure_ticks_for_ns(rem_ns, current_hz);
    }
    return 0;
}

static void mm_pressure_rearm_poll_timer(uint64_t next_ticks)
{
    uint64_t flags;

    spin_lock_irqsave(&s_poll_timer_lock, &flags);
    KeSetTimer(&s_poll_timer, system_get_ticks() + next_ticks, &s_poll_dpc);
    spin_unlock_irqrestore(&s_poll_timer_lock, flags);
}

static void mm_pressure_timer_dpc(KDPC *dpc, void *ctx, void *arg1, void *arg2)
{
    uint64_t next_ticks = MM_PRESSURE_MAX_REARM_TICKS;
    uint32_t hz;

    (void)dpc;
    (void)ctx;
    (void)arg1;
    (void)arg2;

    hz = system_get_freq();

#ifdef KERNEL_TESTS
    if (__atomic_load_n(&s_test_paused, __ATOMIC_ACQUIRE)) {
        next_ticks = mm_pressure_ticks_for_ns(MM_PRESSURE_POLL_INTERVAL_NS, hz);
        mm_pressure_rearm_poll_timer(next_ticks);
        return;
    }
#endif

    (void)mm_pressure_timer_step(mono_ns(), hz, pmm_get_free_frames(), &next_ticks);
    mm_pressure_rearm_poll_timer(next_ticks);
}

/* ---- Scheduler-backed generation wait & timeout DPC ---------------------- */

#ifdef KERNEL_TESTS
static uint64_t s_test_armed_past_ns;

uint64_t mm_pressure_test_armed_past_ns(int reset)
{
    return reset ? __atomic_exchange_n(&s_test_armed_past_ns, 0ULL, __ATOMIC_ACQ_REL)
                 : __atomic_load_n(&s_test_armed_past_ns, __ATOMIC_ACQUIRE);
}

/* By how much `ticks` ticks at 64 Hz last longer than `rem_ns`, rounded up. Exact, as the
 * conversion to ticks is: MM_PRESSURE_MIN_TICK_NS has a nanosecond to spare. */
uint64_t mm_pressure_test_ticks_past_ns(uint64_t ticks, uint64_t rem_ns)
{
    uint64_t span = ticks * 1000000000ULL, rem = rem_ns * (uint64_t)MM_PRESSURE_MIN_HZ;

    return span > rem ? (span - rem + MM_PRESSURE_MIN_HZ - 1u) / MM_PRESSURE_MIN_HZ : 0ULL;
}

static void mm_pressure_test_note_arm(uint64_t ticks, uint64_t rem_ns)
{
    uint64_t past = mm_pressure_test_ticks_past_ns(ticks, rem_ns);

    if (past > s_test_armed_past_ns)
        __atomic_store_n(&s_test_armed_past_ns, past, __ATOMIC_RELEASE);
}
#endif

/* `swept`: the waiters that are due have just been woken, so each one left has a tick or more. */
static void mm_pressure_arm_waitq_timer_locked(uint64_t now_ns, int swept)
{
    uint32_t i;
    uint64_t min_rem_ns = ~0ULL;
    int any = 0;

    for (i = 0; i < MM_PRESSURE_MAX_WAITERS; i++) {
        if (!s_waitq[i].active)
            continue;
        any = 1;
        if (now_ns >= s_waitq[i].deadline_ns) {
            min_rem_ns = 1000000ULL;
            break;
        }
        if ((s_waitq[i].deadline_ns - now_ns) < min_rem_ns)
            min_rem_ns = s_waitq[i].deadline_ns - now_ns;
    }

    if (any) {
        uint64_t ticks = mm_pressure_waitq_ticks_for_ns(min_rem_ns);
        if (ticks == 0ULL)
            ticks = 1ULL;
#ifdef KERNEL_TESTS
        if (swept || ticks > 1ULL)
            mm_pressure_test_note_arm(ticks, min_rem_ns);
#else
        (void)swept;
#endif
        KeSetTimer(&s_waitq_timer, system_get_ticks() + ticks, &s_waitq_dpc);
    }
}

static void mm_pressure_waitq_sweep_locked(uint64_t now_ns)
{
    uint32_t i;

    for (i = 0; i < MM_PRESSURE_MAX_WAITERS; i++) {
        /* Wake any waiter that expired OR has less than one worst-case 64 Hz
         * tick remaining so it finishes conservatively without overshooting. */
        if (s_waitq[i].active &&
            (now_ns >= s_waitq[i].deadline_ns ||
             (s_waitq[i].deadline_ns - now_ns) < MM_PRESSURE_MIN_TICK_NS)) {
            struct task *t = task_get_by_pid(s_waitq[i].pid);
            if (t && s_waitq[i].tid < t->num_threads)
                task_wake_thread(t, s_waitq[i].tid);
            s_waitq[i].active = 0;
        }
    }
    mm_pressure_arm_waitq_timer_locked(now_ns, 1);
}

#ifdef KERNEL_TESTS
/* 1 when a sweep wakes a waiter with `rem_ns` left, 0 when it leaves it, -1 with no slot free.
 * The waiter names no task, so nothing is woken. */
int mm_pressure_test_sweep_wakes(uint64_t rem_ns)
{
    uint64_t flags, now_ns = mono_ns();
    uint32_t i;
    int woken = -1;

    spin_lock_irqsave(&s_waitq_lock, &flags);
    for (i = 0; i < MM_PRESSURE_MAX_WAITERS && s_waitq[i].active; i++)
        ;
    if (i < MM_PRESSURE_MAX_WAITERS) {
        s_waitq[i].pid = ~0u;
        s_waitq[i].tid = 0;
        s_waitq[i].deadline_ns = now_ns + rem_ns;
        s_waitq[i].active = 1;
        mm_pressure_waitq_sweep_locked(now_ns);
        woken = s_waitq[i].active ? 0 : 1;
        s_waitq[i].active = 0;
    }
    spin_unlock_irqrestore(&s_waitq_lock, flags);
    return woken;
}
#endif

static void mm_pressure_waitq_dpc(KDPC *dpc, void *ctx, void *arg1, void *arg2)
{
    uint64_t flags;
    uint64_t now_ns;

    (void)dpc;
    (void)ctx;
    (void)arg1;
    (void)arg2;

    now_ns = mono_ns();
    spin_lock_irqsave(&s_waitq_lock, &flags);
    mm_pressure_waitq_sweep_locked(now_ns);
    spin_unlock_irqrestore(&s_waitq_lock, flags);
}

void mm_pressure_on_timer_rate_change(void)
{
    uint64_t flags;
    uint64_t now_ns;
    uint64_t next_ticks = MM_PRESSURE_MAX_REARM_TICKS;

    if (!mm_pressure_is_ready())
        return;

    now_ns = mono_ns();

    /* Service overdue 1 Hz pressure sampling independently of waiter presence
     * so rapid repeated rate changes cannot starve pressure detection. */
#ifdef KERNEL_TESTS
    if (!__atomic_load_n(&s_test_paused, __ATOMIC_ACQUIRE))
#endif
    {
        if (mm_pressure_timer_step(now_ns, system_get_freq(),
                                   pmm_get_free_frames(), &next_ticks)) {
            mm_pressure_rearm_poll_timer(next_ticks);
        }
    }

    if (__atomic_load_n(&s_waiters, __ATOMIC_SEQ_CST) == 0u)
        return;

    spin_lock_irqsave(&s_waitq_lock, &flags);
    mm_pressure_waitq_sweep_locked(now_ns);
    spin_unlock_irqrestore(&s_waitq_lock, flags);
}

/* Scheduler-backed timed wait: marks the current thread THREAD_BLOCKED under
 * s_waitq_lock whenever >= MM_PRESSURE_MIN_TICK_NS remains (arming against the
 * 64 Hz floor so ticks/64Hz <= rem_ns). Never enters a runnable yield loop:
 * once less than one worst-case 64 Hz tick remains (below fallback tick-clock
 * resolution), finishes conservatively (returns 0) so the caller neither
 * overshoots its deadline nor starves lower-priority reclaim threads. */
static int mm_pressure_wait_gen_until(uint64_t observed_gen, uint64_t deadline_ns)
{
    struct task *cur = task_current();
    struct thread *thr = thread_current();

    for (;;) {
        uint64_t flags;
        uint64_t now_ns;
        uint64_t rem_ns;
        uint32_t slot = MM_PRESSURE_MAX_WAITERS;
        uint32_t i;

        if (__atomic_load_n(&s_free_gen, __ATOMIC_SEQ_CST) != observed_gen)
            return 1;
        now_ns = mono_ns();
        if (now_ns >= deadline_ns)
            return 0;

        rem_ns = deadline_ns - now_ns;
        if (!cur || !thr || rem_ns < MM_PRESSURE_MIN_TICK_NS)
            return 0;

        spin_lock_irqsave(&s_waitq_lock, &flags);
        if (__atomic_load_n(&s_free_gen, __ATOMIC_SEQ_CST) != observed_gen) {
            spin_unlock_irqrestore(&s_waitq_lock, flags);
            return 1;
        }
        now_ns = mono_ns();
        if (now_ns >= deadline_ns ||
            (deadline_ns - now_ns) < MM_PRESSURE_MIN_TICK_NS) {
            spin_unlock_irqrestore(&s_waitq_lock, flags);
            return 0;
        }

        for (i = 0; i < MM_PRESSURE_MAX_WAITERS; i++) {
            if (!s_waitq[i].active) {
                slot = i;
                break;
            }
        }

        if (slot >= MM_PRESSURE_MAX_WAITERS) {
            spin_unlock_irqrestore(&s_waitq_lock, flags);
            return 0;
        }

        s_waitq[slot].active = 1;
        s_waitq[slot].pid = cur->pid;
        s_waitq[slot].tid = thr->id;
        s_waitq[slot].deadline_ns = deadline_ns;
        __atomic_store_n(&thr->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
#ifdef KERNEL_TESTS
        __atomic_fetch_add(&s_test_blocked_entries, 1ULL, __ATOMIC_RELAXED);
#endif
        mm_pressure_arm_waitq_timer_locked(now_ns, 0);
        spin_unlock_irqrestore(&s_waitq_lock, flags);

        yield();

        spin_lock_irqsave(&s_waitq_lock, &flags);
        if (s_waitq[slot].active &&
            s_waitq[slot].pid == cur->pid &&
            s_waitq[slot].tid == thr->id) {
            s_waitq[slot].active = 0;
        }
        spin_unlock_irqrestore(&s_waitq_lock, flags);
    }
}

/* ---- Public API ---------------------------------------------------------- */

mm_pressure_level_t mm_pressure_classify(uint64_t free_frames)
{
    if (free_frames < MM_PRESSURE_THRESH_CRIT_FRAMES)
        return MM_PRESSURE_CRITICAL;
    if (free_frames < MM_PRESSURE_THRESH_HIGH_FRAMES)
        return MM_PRESSURE_HIGH;
    if (free_frames < MM_PRESSURE_THRESH_LOW_FRAMES)
        return MM_PRESSURE_LOW;
    return MM_PRESSURE_NORMAL;
}

mm_pressure_level_t mm_pressure_get_level(void)
{
    return (mm_pressure_level_t)__atomic_load_n(&s_current_level, __ATOMIC_ACQUIRE);
}

const char *mm_pressure_level_name(mm_pressure_level_t level)
{
    if ((uint32_t)level >= (uint32_t)MM_PRESSURE_LEVEL_COUNT)
        return "UNKNOWN";
    return s_level_names[level];
}

int mm_pressure_is_ready(void)
{
    return __atomic_load_n(&s_ready, __ATOMIC_ACQUIRE) ? 1 : 0;
}

void mm_pressure_redeclare_psi(void)
{
    if (mm_pressure_is_ready())
        quota_stall_declare_instrumented(QUOTA_STALL_MEM);
}

int mm_pressure_register(mm_pressure_level_t min_level, mm_pressure_cb_t callback)
{
    uint64_t flags;
    uint32_t i;
    int slot = -1;

    if (!callback || (uint32_t)min_level >= (uint32_t)MM_PRESSURE_LEVEL_COUNT)
        return -1;

    spin_lock_irqsave(&s_pressure_lock, &flags);
    for (i = 0; i < MM_PRESSURE_MAX_CALLBACKS; i++) {
        if (!s_slots[i].active) {
            s_slots[i].active = 1;
            s_slots[i].min_level = min_level;
            s_slots[i].cb = callback;
            slot = (int)i;
            break;
        }
    }
    spin_unlock_irqrestore(&s_pressure_lock, flags);
    return slot;
}

int mm_pressure_unregister(int handle)
{
    uint64_t flags;
    int rc = -1;

    if (handle < 0 || (uint32_t)handle >= MM_PRESSURE_MAX_CALLBACKS)
        return -1;

    spin_lock_irqsave(&s_pressure_lock, &flags);
    if (s_slots[handle].active) {
        s_slots[handle].active = 0;
        s_slots[handle].min_level = MM_PRESSURE_NORMAL;
        s_slots[handle].cb = (mm_pressure_cb_t)0;
        rc = 0;
    }
    spin_unlock_irqrestore(&s_pressure_lock, flags);
    return rc;
}

void mm_pressure_register_slab_reaper(mm_slab_reaper_fn_t reaper)
{
    __atomic_store_n(&s_slab_reaper, reaper, __ATOMIC_RELEASE);
}

mm_pressure_level_t mm_pressure_sample(uint64_t free_frames)
{
    uint64_t flags;
    uint32_t b;
    mm_pressure_level_t cur;
    mm_pressure_level_t next;
    int should_dispatch = 0;

    spin_lock_irqsave(&s_pressure_lock, &flags);

    for (b = 0; b < (MM_PRESSURE_LEVEL_COUNT - 1); b++) {
        if (free_frames < s_thresh_frames[b]) {
            if (s_below_streak[b] < MM_PRESSURE_HYSTERESIS_TICKS)
                s_below_streak[b]++;
            s_above_streak[b] = 0;
        } else {
            if (s_above_streak[b] < MM_PRESSURE_HYSTERESIS_TICKS)
                s_above_streak[b]++;
            s_below_streak[b] = 0;
        }
    }

    cur = (mm_pressure_level_t)__atomic_load_n(&s_current_level, __ATOMIC_RELAXED);
    next = cur;

    while (next < MM_PRESSURE_CRITICAL &&
           s_below_streak[next] >= MM_PRESSURE_HYSTERESIS_TICKS) {
        next = (mm_pressure_level_t)((int)next + 1);
    }
    while (next > MM_PRESSURE_NORMAL &&
           s_above_streak[next - 1] >= MM_PRESSURE_HYSTERESIS_TICKS) {
        next = (mm_pressure_level_t)((int)next - 1);
    }

    if (next != cur) {
        __atomic_store_n(&s_current_level, (int)next, __ATOMIC_RELEASE);
        mm_pressure_pending_push_locked(next, free_frames);
    }

    if (next == MM_PRESSURE_NORMAL &&
        free_frames >= (MM_PRESSURE_THRESH_LOW_FRAMES + 64ULL) &&
        __atomic_load_n(&s_glyph_evict_gen, __ATOMIC_ACQUIRE) !=
        __atomic_load_n(&s_glyph_restored_gen, __ATOMIC_ACQUIRE)) {
        if (++s_glyph_restore_streak >= MM_PRESSURE_HYSTERESIS_TICKS) {
            s_glyph_restore_streak = 0;
            __atomic_store_n(&s_glyph_restore_queued, 1, __ATOMIC_RELEASE);
            should_dispatch = 1;
        }
    } else {
        s_glyph_restore_streak = 0;
        __atomic_store_n(&s_glyph_restore_queued, 0, __ATOMIC_RELEASE);
    }

    if (s_pending_count > 0u)
        should_dispatch = 1;

    spin_unlock_irqrestore(&s_pressure_lock, flags);

    if (should_dispatch)
        mm_pressure_schedule_dispatch();

    return next;
}

void mm_pressure_dispatch_pending(void)
{
    mm_pressure_pending_rec_t logs[MM_PRESSURE_PENDING_RING];
    uint32_t log_count = 0;
    uint32_t k;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
#ifdef KERNEL_TESTS
    __atomic_fetch_add(&s_test_dispatching, 1u, __ATOMIC_SEQ_CST);
#endif

    for (;;) {
        mm_pressure_cb_t snapshot[MM_PRESSURE_MAX_CALLBACKS];
        uint32_t count = 0;
        mm_pressure_level_t level = MM_PRESSURE_NORMAL;
        uint64_t free_frames = 0;
        uint64_t flags;
        uint32_t i;
        int have_work = 0;

        spin_lock_irqsave(&s_pressure_lock, &flags);
        if (s_pending_count > 0u) {
            have_work = 1;
            level = s_pending_ring[s_pending_head].level;
            free_frames = s_pending_ring[s_pending_head].free_frames;
            s_pending_head = (s_pending_head + 1u) % MM_PRESSURE_PENDING_RING;
            s_pending_count--;

            for (i = 0; i < MM_PRESSURE_MAX_CALLBACKS; i++) {
                if (s_slots[i].active && s_slots[i].cb &&
                    s_slots[i].min_level <= level) {
                    snapshot[count++] = s_slots[i].cb;
                }
            }
        }
        spin_unlock_irqrestore(&s_pressure_lock, flags);

        if (!have_work)
            break;

        /* Run all shrinker callbacks across all pending transitions BEFORE
         * serial klog() output so slow UART transmission never delays
         * queued HIGH/CRITICAL reclamation. */
        for (i = 0; i < count; i++)
            snapshot[i](level);

        if (log_count < MM_PRESSURE_PENDING_RING) {
            logs[log_count].level = level;
            logs[log_count].free_frames = free_frames;
            log_count++;
        }
    }

    /* Service any queued direct-reclaim disk flush BEFORE synchronous serial
     * klog() output so slow UART transmission never delays disk reclamation. */
    if (__atomic_exchange_n(&s_disk_flush_queued, 0, __ATOMIC_ACQ_REL))
        mm_pressure_flush_all_disks();

    for (k = 0; k < log_count; k++) {
        uint32_t free_mib = (uint32_t)(logs[k].free_frames / (1024ULL * 1024ULL / PMM_FRAME_SIZE));
        log_level_t log_lvl = (logs[k].level == MM_PRESSURE_NORMAL) ? LOG_INFO : LOG_WARN;
        /* Service any newly arrived direct-reclaim disk flush before emitting
         * the next diagnostic record so slow UART output never delays it. */
        if (__atomic_exchange_n(&s_disk_flush_queued, 0, __ATOMIC_ACQ_REL))
            mm_pressure_flush_all_disks();
        klog(log_lvl, "MM", "PRESSURE %s -- %u MiB free",
             mm_pressure_level_name(logs[k].level), (uint64_t)free_mib);
    }
#ifdef KERNEL_TESTS
    __atomic_fetch_sub(&s_test_dispatching, 1u, __ATOMIC_SEQ_CST);
#endif
}

void mm_pressure_notify_frames_freed(uint64_t freed_count)
{
    uint64_t flags;
    uint32_t i;

    if (freed_count == 0ULL)
        return;

    /* Zero-waiter fast path: single seq-cst load pairs with the waiter's
     * seq-cst increment in pmm_alloc_frame_wait() before its recheck. */
    if (__atomic_load_n(&s_waiters, __ATOMIC_SEQ_CST) == 0u)
        return;

    /* Advance generation and broadcast-wake all blocked waiters atomically
     * under s_waitq_lock so no waiter can block after observing a stale gen. */
    spin_lock_irqsave(&s_waitq_lock, &flags);
    __atomic_fetch_add(&s_free_gen, 1ULL, __ATOMIC_SEQ_CST);
    for (i = 0; i < MM_PRESSURE_MAX_WAITERS; i++) {
        if (s_waitq[i].active) {
            struct task *t = task_get_by_pid(s_waitq[i].pid);
            if (t && s_waitq[i].tid < t->num_threads)
                task_wake_thread(t, s_waitq[i].tid);
            s_waitq[i].active = 0;
        }
    }
    spin_unlock_irqrestore(&s_waitq_lock, flags);

#ifdef KERNEL_TESTS
    __atomic_fetch_add(&s_test_wakeups, 1ULL, __ATOMIC_RELAXED);
#endif
}

uintptr_t pmm_alloc_frame_wait_budget(uint32_t timeout_ms, uint64_t *io_deadline_ns)
{
    uintptr_t phys;
    uint64_t entry_coarse = 0ULL;
    uint64_t deadline_ns;
    quota_stall_token_t stall_tok;

    /* Cheap entry timestamp (zero PMTMR port reads on uncontended fast path)
     * so the initial pmm_alloc_frame() attempt is included in timeout_ms. */
    if (timeout_ms > 0u && (!io_deadline_ns || *io_deadline_ns == 0ULL))
        entry_coarse = mono_ns_coarse();

#ifdef KERNEL_TESTS
    {
        mm_pressure_test_hook_t init_hook =
            __atomic_load_n(&s_test_initial_hook, __ATOMIC_ACQUIRE);
        if (init_hook)
            init_hook(__atomic_load_n(&s_test_initial_ctx, __ATOMIC_RELAXED));
    }
#endif

    /* Uncontended fast path: zero precise mono_ns() / PMTMR port reads, zero
     * stall accounting, and zero reclaim overhead. */
#ifdef KERNEL_TESTS
    if (__atomic_load_n(&s_test_force_miss, __ATOMIC_ACQUIRE) > 0 &&
        __atomic_sub_fetch(&s_test_force_miss, 1, __ATOMIC_ACQ_REL) >= 0) {
        phys = 0;
    } else {
        phys = pmm_alloc_frame();
    }
#else
    phys = pmm_alloc_frame();
#endif
    if (phys) {
        /* If boot-time mm_pressure_init() failed AND no kworker retry is
         * scheduled, perform at most one rate-limited (1 Hz) recovery attempt
         * on a normal PASSIVE_LEVEL allocation while frames are available. */
        if (__builtin_expect(!mm_pressure_is_ready(), 0) &&
            __atomic_load_n(&s_init_attempted, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&s_init_retry_token, __ATOMIC_ACQUIRE) < 0 &&
            KeGetCurrentIrql() == PASSIVE_LEVEL) {
            uint64_t now_coarse = mono_ns_coarse();
            uint64_t prev = __atomic_load_n(&s_last_init_retry_ns, __ATOMIC_RELAXED);
            if (prev == 0ULL || (now_coarse >= prev &&
                                 (now_coarse - prev) >= MM_PRESSURE_POLL_INTERVAL_NS)) {
                __atomic_store_n(&s_last_init_retry_ns, now_coarse, __ATOMIC_RELAXED);
                mm_pressure_init();
            }
        }
        return phys;
    }

    /* Slow path: non-sleepable contexts or zero budget fail fast without
     * touching the precise clock. */
    if (timeout_ms == 0u || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return 0;

    /* Share one absolute deadline anchored at entry_coarse across bulk pages. */
    if (io_deadline_ns && *io_deadline_ns != 0ULL) {
        deadline_ns = *io_deadline_ns;
    } else {
        deadline_ns = entry_coarse + (uint64_t)timeout_ms * 1000000ULL;
        if (io_deadline_ns)
            *io_deadline_ns = deadline_ns;
    }
    if (mono_ns() >= deadline_ns)
        return 0;

    /* Never invoke task_create()/klog() recovery on a timed allocation miss;
     * honor the scheduled kworker retry or rate-limited fast-path recovery. */
    if (!mm_pressure_is_ready())
        return 0;

#ifdef KERNEL_TESTS
    __atomic_fetch_add(&s_test_wait_entries, 1ULL, __ATOMIC_RELAXED);
#endif
    stall_tok = quota_stall_task_stalled(QUOTA_STALL_MEM);

    /* Bounded, non-blocking direct reclaim (glyph LRU + slab reaper), plus
     * asynchronous disk flush so slow storage I/O cannot blow timeout_ms. */
    (void)mm_pressure_direct_reclaim_bounded();
    mm_pressure_queue_async_disk_flush();

#ifdef KERNEL_TESTS
    {
        mm_pressure_test_hook_t hook =
            __atomic_load_n(&s_test_before_wait_hook, __ATOMIC_ACQUIRE);
        if (hook)
            hook(__atomic_load_n(&s_test_before_wait_ctx, __ATOMIC_RELAXED));
    }
#endif

    /* Publish-then-recheck protocol: publish waiter count with SEQ_CST BEFORE
     * rechecking pmm_alloc_frame(), pairing with mm_pressure_notify_frames_freed()
     * so a frame freed concurrently cannot be missed. */
    __atomic_fetch_add(&s_waiters, 1u, __ATOMIC_SEQ_CST);

    for (;;) {
        uint64_t gen;

        if (mono_ns() >= deadline_ns)
            break;

        gen = __atomic_load_n(&s_free_gen, __ATOMIC_SEQ_CST);
        phys = pmm_alloc_frame();
        if (phys)
            break;

        if (!mm_pressure_wait_gen_until(gen, deadline_ns)) {
            if (mono_ns() < deadline_ns)
                phys = pmm_alloc_frame();
            break;
        }
    }

    __atomic_fetch_sub(&s_waiters, 1u, __ATOMIC_SEQ_CST);
    quota_stall_task_unstalled(&stall_tok);
    return phys;
}

uintptr_t pmm_alloc_frame_wait(uint32_t timeout_ms)
{
    uint64_t deadline_ns = 0ULL;
    return pmm_alloc_frame_wait_budget(timeout_ms, &deadline_ns);
}

static void mm_pressure_init_retry_cb(void *ctx)
{
    (void)ctx;
    mm_pressure_init();
}

void mm_pressure_init(void)
{
    uint64_t first_ticks;

    __atomic_store_n(&s_init_attempted, 1, __ATOMIC_RELEASE);
    if (__atomic_load_n(&s_ready, __ATOMIC_ACQUIRE))
        return;

    /* Serialize concurrent recovery retries so shrinkers, timers, and PSI
     * instrumentation are registered exactly once. */
    if (__atomic_exchange_n(&s_init_busy, 1, __ATOMIC_ACQ_REL) != 0)
        return;
    if (__atomic_load_n(&s_ready, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&s_init_busy, 0, __ATOMIC_RELEASE);
        return;
    }

    /* Prefer sys_wq (already running at boot with zero extra TASK_MAX slots or
     * PID-0 threads). Only spawn our dedicated fallback task if boot-time
     * sys_wq creation failed. */
    if (!mm_pressure_active_wq() && !mm_pressure_start_fallback_worker()) {
        int scheduled_kworker = 0;
        if (__atomic_load_n(&s_init_retry_token, __ATOMIC_ACQUIRE) < 0 &&
            kworker_is_started()) {
            int tok = kworker_register(mm_pressure_init_retry_cb, (void *)0, 1000u);
            if (tok >= 0) {
                __atomic_store_n(&s_init_retry_token, tok, __ATOMIC_RELEASE);
                scheduled_kworker = 1;
            }
        } else if (__atomic_load_n(&s_init_retry_token, __ATOMIC_ACQUIRE) >= 0) {
            scheduled_kworker = 1;
        }
        klog(LOG_WARN, "MM",
             scheduled_kworker
                 ? "pressure: dedicated worker task failed -- remaining unready (kworker retry scheduled)"
                 : "pressure: dedicated worker task failed -- remaining unready (will retry on next PASSIVE alloc)");
        __atomic_store_n(&s_init_busy, 0, __ATOMIC_RELEASE);
        return;
    }

    /* Register built-in shrinkers and initialize kernel_timer_t / KDPC objects
     * EXACTLY ONCE so recovery retries never double-register callbacks or
     * call KeInitializeTimer() on an already-linked live timer. */
    first_ticks = mm_pressure_ticks_for_ns(MM_PRESSURE_POLL_INTERVAL_NS, system_get_freq());
    if (__atomic_exchange_n(&s_subsys_wired, 1, __ATOMIC_ACQ_REL) == 0) {
        /* Register at NORMAL so glyph cache evicts on LOW+ and restores after
         * sustained NORMAL recovery (5 ticks >= 64 MiB). */
        if (mm_pressure_register(MM_PRESSURE_NORMAL, mm_pressure_builtin_glyph_evict) < 0)
            klog(LOG_WARN, "MM", "pressure: failed to register glyph cache shrinker");
        if (mm_pressure_register(MM_PRESSURE_HIGH, mm_pressure_builtin_disk_flush) < 0)
            klog(LOG_WARN, "MM", "pressure: failed to register disk buffer flusher");
        if (mm_pressure_register(MM_PRESSURE_CRITICAL, mm_pressure_builtin_slab_reap) < 0)
            klog(LOG_WARN, "MM", "pressure: failed to register SLAB reaper hook");

        /* Declare the PSI memory stall domain instrumented now that user_vm.c
         * (and mmap.c) route sleepable page allocations through pmm_alloc_frame_wait(). */
        quota_stall_declare_instrumented(QUOTA_STALL_MEM);

        /* Initialize the wait-queue timeout timer + DPC. */
        KeInitializeDpc(&s_waitq_dpc, mm_pressure_waitq_dpc, (void *)0);
        KeInitializeTimer(&s_waitq_timer);

        /* Initialize the 1 Hz single-shot timer + DPC gated on mono_ns(). */
        KeInitializeDpc(&s_poll_dpc, mm_pressure_timer_dpc, (void *)0);
        KeInitializeTimer(&s_poll_timer);
    }

    s_last_poll_ns = mono_ns();
    mm_pressure_rearm_poll_timer(first_ticks);

    __atomic_store_n(&s_ready, 1, __ATOMIC_RELEASE);
    {
        int tok = __atomic_exchange_n(&s_init_retry_token, -1, __ATOMIC_ACQ_REL);
        if (tok >= 0)
            (void)kworker_unregister(tok);
    }
    __atomic_store_n(&s_init_busy, 0, __ATOMIC_RELEASE);
    klog(LOG_INFO, "MM",
         "pressure: 4 levels armed (LOW<64M HIGH<16M CRIT<4M, 1 Hz, %u-tick hysteresis)",
         (uint64_t)MM_PRESSURE_HYSTERESIS_TICKS);
}

#ifdef KERNEL_TESTS
void mm_pressure_test_save_and_reset(mm_pressure_test_state_t *saved)
{
    uint64_t flags;
    uint32_t i;

    __atomic_store_n(&s_test_paused, 1, __ATOMIC_RELEASE);
    spin_lock_irqsave(&s_pressure_lock, &flags);
    if (saved) {
        saved->level = (mm_pressure_level_t)__atomic_load_n(&s_current_level, __ATOMIC_RELAXED);
        for (i = 0; i < (MM_PRESSURE_LEVEL_COUNT - 1); i++) {
            saved->below_streak[i] = s_below_streak[i];
            saved->above_streak[i] = s_above_streak[i];
        }
        saved->pending_head = s_pending_head;
        saved->pending_count = s_pending_count;
        for (i = 0; i < MM_PRESSURE_PENDING_RING; i++) {
            saved->pending_ring[i].level = s_pending_ring[i].level;
            saved->pending_ring[i].free_frames = s_pending_ring[i].free_frames;
        }
        saved->last_poll_ns = s_last_poll_ns;
        saved->dispatch_queued = __atomic_load_n(&s_dispatch_queued, __ATOMIC_RELAXED);
    }

    __atomic_store_n(&s_current_level, (int)MM_PRESSURE_NORMAL, __ATOMIC_RELEASE);
    for (i = 0; i < (MM_PRESSURE_LEVEL_COUNT - 1); i++) {
        s_below_streak[i] = 0;
        s_above_streak[i] = 0;
    }
    s_pending_head = 0;
    s_pending_count = 0;
    __atomic_store_n(&s_dispatch_queued, 0, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&s_pressure_lock, flags);
}

void mm_pressure_test_restore(const mm_pressure_test_state_t *saved)
{
    uint64_t flags;
    uint32_t i;

    if (saved) {
        spin_lock_irqsave(&s_pressure_lock, &flags);
        __atomic_store_n(&s_current_level, (int)saved->level, __ATOMIC_RELEASE);
        for (i = 0; i < (MM_PRESSURE_LEVEL_COUNT - 1); i++) {
            s_below_streak[i] = saved->below_streak[i];
            s_above_streak[i] = saved->above_streak[i];
        }
        s_pending_head = saved->pending_head;
        s_pending_count = saved->pending_count;
        for (i = 0; i < MM_PRESSURE_PENDING_RING; i++) {
            s_pending_ring[i].level = saved->pending_ring[i].level;
            s_pending_ring[i].free_frames = saved->pending_ring[i].free_frames;
        }
        s_last_poll_ns = saved->last_poll_ns;
        __atomic_store_n(&s_dispatch_queued, saved->dispatch_queued, __ATOMIC_RELEASE);
        spin_unlock_irqrestore(&s_pressure_lock, flags);
    }
    __atomic_store_n(&s_test_fail_enqueue, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_test_hide_sys_wq, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_test_fail_worker_create, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_test_paused, 0, __ATOMIC_RELEASE);
}

void mm_pressure_test_set_last_poll_ns(uint64_t ns)
{
    uint64_t flags;
    spin_lock_irqsave(&s_pressure_lock, &flags);
    s_last_poll_ns = ns;
    spin_unlock_irqrestore(&s_pressure_lock, flags);
}

void mm_pressure_test_set_before_wait_hook(mm_pressure_test_hook_t hook, void *ctx)
{
    __atomic_store_n(&s_test_before_wait_ctx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&s_test_before_wait_hook, hook, __ATOMIC_RELEASE);
}

void mm_pressure_test_set_initial_hook(mm_pressure_test_hook_t hook, void *ctx)
{
    __atomic_store_n(&s_test_initial_ctx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&s_test_initial_hook, hook, __ATOMIC_RELEASE);
}

void mm_pressure_test_fail_enqueue_set(int fail)
{
    __atomic_store_n(&s_test_fail_enqueue, fail ? 1 : 0, __ATOMIC_RELEASE);
}

void mm_pressure_test_hide_sys_wq_set(int hide)
{
    __atomic_store_n(&s_test_hide_sys_wq, hide ? 1 : 0, __ATOMIC_RELEASE);
}

void mm_pressure_test_fail_worker_create_set(int fail)
{
    __atomic_store_n(&s_test_fail_worker_create, fail ? 1 : 0, __ATOMIC_RELEASE);
}

int mm_pressure_test_exercise_init_recovery(void)
{
    int orig_ready = __atomic_load_n(&s_ready, __ATOMIC_ACQUIRE);
    int orig_started = __atomic_load_n(&s_worker_started, __ATOMIC_ACQUIRE);
    int failed_as_expected = 0;
    int recovered = 0;
    uintptr_t f;

    __atomic_store_n(&s_ready, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_worker_started, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_test_hide_sys_wq, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&s_test_fail_worker_create, 1, __ATOMIC_RELEASE);

    mm_pressure_init();
    if (!mm_pressure_is_ready())
        failed_as_expected = 1;

    /* Clean up any kworker retry token registered during the injected failure
     * so we deterministically exercise the no-kworker PASSIVE_LEVEL allocation
     * recovery path without leaking a periodic callback. */
    {
        int tok = __atomic_exchange_n(&s_init_retry_token, -1, __ATOMIC_ACQ_REL);
        if (tok >= 0)
            (void)kworker_unregister(tok);
    }

    /* Restore sys_wq visibility and clear failure injection, leaving s_ready=0
     * so a normal successful PASSIVE_LEVEL allocation drives recovery back to
     * s_ready=1 without consuming a TASK_MAX slot. */
    __atomic_store_n(&s_worker_started, orig_started, __ATOMIC_RELEASE);
    __atomic_store_n(&s_test_hide_sys_wq, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_test_fail_worker_create, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_last_init_retry_ns, 0ULL, __ATOMIC_RELEASE);

    f = pmm_alloc_frame_wait(0u);
    if (f)
        (void)pmm_free_frame(f);
    if (mm_pressure_is_ready())
        recovered = 1;

    if (!mm_pressure_is_ready() && orig_ready)
        __atomic_store_n(&s_ready, orig_ready, __ATOMIC_RELEASE);
    return (failed_as_expected && recovered) ? 1 : 0;
}

int mm_pressure_test_start_fallback_worker(void)
{
    if (__atomic_load_n(&s_worker_started, __ATOMIC_ACQUIRE))
        return 1;
    __atomic_store_n(&s_worker_stop, 0, __ATOMIC_RELEASE);
    if (__atomic_exchange_n(&s_worker_started, 1, __ATOMIC_ACQ_REL) == 0) {
        int tid = kthread_create(mm_pressure_worker_fn, (void *)0, 16384u);
        if (tid < 0) {
            __atomic_store_n(&s_worker_started, 0, __ATOMIC_RELEASE);
            return 0;
        }
        s_test_worker_tid = tid;
    }
    return 1;
}

void mm_pressure_test_stop_fallback_worker(void)
{
    if (s_test_worker_tid >= 0) {
        int tid = s_test_worker_tid;
        s_test_worker_tid = -1;
        __atomic_store_n(&s_worker_stop, 1, __ATOMIC_RELEASE);
        (void)mm_pressure_wake_fallback_worker();
        (void)thread_join((uint32_t)tid);
        __atomic_store_n(&s_worker_stop, 0, __ATOMIC_RELEASE);
    }
}

int mm_pressure_test_has_fallback_worker(void)
{
    return __atomic_load_n(&s_worker_ready, __ATOMIC_ACQUIRE);
}

void mm_pressure_test_force_miss_set(int count)
{
    __atomic_store_n(&s_test_force_miss, count > 0 ? count : 0, __ATOMIC_RELEASE);
}

int mm_pressure_test_is_dispatch_queued(void)
{
    return __atomic_load_n(&s_dispatch_queued, __ATOMIC_ACQUIRE);
}

uint32_t mm_pressure_test_pending_count(void)
{
    uint64_t flags;
    uint32_t cnt;
    spin_lock_irqsave(&s_pressure_lock, &flags);
    cnt = s_pending_count;
    spin_unlock_irqrestore(&s_pressure_lock, flags);
    return cnt;
}

uint64_t mm_pressure_test_get_free_gen(void)
{
    return __atomic_load_n(&s_free_gen, __ATOMIC_SEQ_CST);
}

uint64_t mm_pressure_test_get_wakeups(void)
{
    return __atomic_load_n(&s_test_wakeups, __ATOMIC_RELAXED);
}

uint64_t mm_pressure_test_get_async_flushes(void)
{
    return __atomic_load_n(&s_test_async_flushes, __ATOMIC_RELAXED);
}

uint64_t mm_pressure_test_get_flushes_done(void)
{
    return __atomic_load_n(&s_test_flushes_done, __ATOMIC_ACQUIRE);
}

/* No asynchronous disk flush is queued or running, on either worker. A dispatch
 * counts itself before it takes the queued flag, so reading the flag first never
 * misses a flush in between. */
int mm_pressure_test_flush_idle(void)
{
    if (__atomic_load_n(&s_disk_flush_queued, __ATOMIC_SEQ_CST))
        return 0;
    return __atomic_load_n(&s_test_dispatching, __ATOMIC_SEQ_CST) == 0u;
}

uint64_t mm_pressure_test_get_wait_entries(void)
{
    return __atomic_load_n(&s_test_wait_entries, __ATOMIC_RELAXED);
}

uint64_t mm_pressure_test_get_blocked_entries(void)
{
    return __atomic_load_n(&s_test_blocked_entries, __ATOMIC_RELAXED);
}

int mm_pressure_test_is_thread_waiting(uint32_t pid, uint32_t tid)
{
    uint64_t flags;
    uint32_t i;
    int found = 0;

    spin_lock_irqsave(&s_waitq_lock, &flags);
    for (i = 0; i < MM_PRESSURE_MAX_WAITERS; i++) {
        if (s_waitq[i].active && s_waitq[i].pid == pid && s_waitq[i].tid == tid) {
            found = 1;
            break;
        }
    }
    spin_unlock_irqrestore(&s_waitq_lock, flags);
    return found;
}

uint64_t mm_pressure_test_waitq_ticks_for_ms(uint64_t rem_ms)
{
    return mm_pressure_waitq_ticks_for_ns(rem_ms * 1000000ULL);
}

int mm_pressure_test_wait_gen_once(uint64_t observed_gen, uint32_t timeout_ms)
{
    uint64_t deadline = mono_ns() + (uint64_t)timeout_ms * 1000000ULL;
    return mm_pressure_wait_gen_until(observed_gen, deadline);
}

void mm_pressure_test_waiters_add(uint32_t delta)
{
    __atomic_fetch_add(&s_waiters, delta, __ATOMIC_SEQ_CST);
}

void mm_pressure_test_waiters_sub(uint32_t delta)
{
    __atomic_fetch_sub(&s_waiters, delta, __ATOMIC_SEQ_CST);
}
#endif /* KERNEL_TESTS */
