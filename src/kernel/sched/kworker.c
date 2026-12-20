/* ============================================================================
 * kworker.c -- system worker thread pool for long-period periodic callbacks
 *
 * One shared kernel thread (kworker_main) runs every registered callback at its
 * period. Cancellation is race-free via a per-slot generation + running flag
 * (the "rundown" protocol): the worker marks a slot running=1 UNDER the table
 * lock in the same critical section it checks active+deadline, so unregister --
 * which clears active under the same lock and then waits for running==0 -- can
 * never let a just-unregistered callback fire or use a freed ctx.
 *
 * A SINGLE serial worker runs all callbacks, so a slow/hung callback delays
 * every other entry (a duration watchdog warns; callbacks must be bounded). A
 * callback that unregisters on the worker thread skips the drain-wait so it
 * cannot deadlock waiting for itself.
 * ============================================================================ */

#include "kernel/types.h"
#include "kernel/sched/kworker.h"
#include "kernel/sched/event.h"
#include "kernel/sched/ktimer.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/task.h"
#include "kernel/timer.h"
#include "kernel/config.h"   /* boot_arg_resolved_ival: test_fail_kworker */
#include "kernel/klog.h"

#define NS_PER_MS  1000000ULL

/* Bound on kworker_init's wait for the worker to publish STARTED (yield count).
 * The worker runs within a few yields once scheduled; the cap only fail-closes a
 * worker that never gets scheduled. */
#define KWORKER_START_YIELD_CAP  100000u

struct kworker_entry {
    kworker_callback_t callback;
    void              *ctx;
    uint32_t           period_ms;
    uint64_t           last_fire_ns;
    uint64_t           deadline_ns;
    uint32_t           generation;  /* bumped on each register; pins the token   */
    uint8_t            active;       /* 1 = registered (mutated only under lock)  */
    uint8_t            running;      /* 1 = callback in flight (set under lock)   */
};

/* Where the start of the worker stands. WAITING belongs to the retry timer: only its
 * DPC leaves it, so a second caller can neither make a second worker nor set up a
 * timer that is armed. */
#define KWORKER_STOPPED   0   /* never asked for */
#define KWORKER_STARTING  1   /* being made, or made and not yet run */
#define KWORKER_STARTED   2
#define KWORKER_WAITING   3   /* could not be made; the timer tries again */

#define KWORKER_RETRY_FIRST_MS  1000u
#define KWORKER_RETRY_MAX_MS    60000u

struct kworker_start {
    volatile int   state;
    int          (*make)(void);     /* makes the thread; negative: it could not */
    uint32_t       wait_ms;         /* how long the next retry waits */
    uint32_t       max_ms;
    uint32_t       refused;
    uint32_t       yield_cap;       /* how long the caller waits for a thread that was made */
    kernel_timer_t timer;
    KDPC           dpc;
};

static int kworker_make(void);

static struct kworker_start s_start = {
    .make = kworker_make, .wait_ms = KWORKER_RETRY_FIRST_MS, .max_ms = KWORKER_RETRY_MAX_MS,
    .yield_cap = KWORKER_START_YIELD_CAP,
};

static struct kworker_entry s_entries[KWORKER_MAX_ENTRIES];
static spinlock_t           s_kworker_lock;
static struct thread       *s_kworker_thread;  /* dispatch THREAD identity for the */
                                               /* self-unregister guard -- a true   */
                                               /* per-thread id, NOT the task, so a */
                                               /* sibling kthread in the same task  */
                                               /* is not mistaken for the worker    */
static event_t              s_kworker_wake_ev;
static kernel_timer_t       s_kworker_timer;
static KDPC                 s_kworker_dpc;

static void kworker_timer_dpc(KDPC *dpc, void *ctx, void *arg1, void *arg2)
{
    (void)dpc;
    (void)ctx;
    (void)arg1;
    (void)arg2;
    event_set(&s_kworker_wake_ev);
}

/* token = (generation << 8) | slot. slot is < KWORKER_MAX_ENTRIES (<= 8 bits);
 * generation is masked to 23 bits (KWORKER_GEN_MASK) so the 31-bit token always
 * stays NON-NEGATIVE as an int -- a token can never alias the negative failure
 * return, so a successful register never reports failure with the slot active.
 *
 * Bounded aliasing (accepted): the 23-bit generation wraps after 2^23 (~8.4M)
 * register/unregister cycles ON THE SAME SLOT, at which point a stale token held
 * across all of those cycles could alias the live token. A monitor registers
 * once and (rarely) unregisters, so this is not reachable in practice;
 * eliminating it entirely would need a token wider than the public `int` return
 * (a uint64 token API change). */
#define KWORKER_GEN_MASK  0x7FFFFFu   /* 23 bits -> token <= 0x7FFFFFFF (positive) */

static int kworker_make_token(uint32_t slot, uint32_t gen)
{
    return (int)(((gen & KWORKER_GEN_MASK) << 8) | (slot & 0xFFu));
}
static uint32_t kworker_token_slot(int token) { return (uint32_t)token & 0xFFu; }
static uint32_t kworker_token_gen(int token)  { return (uint32_t)token >> 8; }

int kworker_register(kworker_callback_t fn, void *ctx, uint32_t period_ms)
{
    uint64_t f;
    uint32_t i;
    int token = -1;

    if (!fn || period_ms == 0)
        return -1;

    spin_lock_irqsave(&s_kworker_lock, &f);
    for (i = 0; i < KWORKER_MAX_ENTRIES; i++) {
        if (!s_entries[i].active && !s_entries[i].running) {
            s_entries[i].generation =
                (s_entries[i].generation + 1) & KWORKER_GEN_MASK; /* fresh token  */
            s_entries[i].callback     = fn;
            s_entries[i].ctx          = ctx;
            s_entries[i].period_ms    = period_ms;
            s_entries[i].last_fire_ns = 0;
            s_entries[i].deadline_ns  = uptime_ns() + (uint64_t)period_ms * NS_PER_MS;
            s_entries[i].active       = 1;
            token = kworker_make_token(i, s_entries[i].generation);
            break;
        }
    }
    spin_unlock_irqrestore(&s_kworker_lock, f);

    if (token < 0)
        klog(LOG_WARN, "kworker", "register failed: no free slot (max %u)",
             (uint64_t)KWORKER_MAX_ENTRIES);
    else if (__atomic_load_n(&s_start.state, __ATOMIC_ACQUIRE) == KWORKER_STARTED)
        event_set(&s_kworker_wake_ev);
    return token;
}

int kworker_unregister(int token)
{
    uint32_t slot = kworker_token_slot(token);
    uint32_t gen  = kworker_token_gen(token);
    uint64_t f;
    int      on_worker;

    if (token < 0 || slot >= KWORKER_MAX_ENTRIES)
        return -1;

    /* Are we being called from inside a kworker callback (i.e. ON the worker
     * dispatch thread)? If so we must NOT wait for running==0 -- that is us, and
     * we would deadlock waiting for ourselves. Compare the THREAD identity (not
     * the task): a sibling kthread spawned into the same task must take the
     * normal drain path. ACQUIRE pairs the worker's RELEASE publish. */
    {
        struct thread *w = __atomic_load_n(&s_kworker_thread, __ATOMIC_ACQUIRE);
        on_worker = (w && thread_current() == w);
    }

    spin_lock_irqsave(&s_kworker_lock, &f);
    if (!s_entries[slot].active || s_entries[slot].generation != gen) {
        spin_unlock_irqrestore(&s_kworker_lock, f);
        return -1;   /* stale or already-unregistered token */
    }
    s_entries[slot].active = 0;   /* no further fire: the worker checks active    */
                                  /* under this same lock before running=1        */
    spin_unlock_irqrestore(&s_kworker_lock, f);

    if (on_worker)
        return 0;   /* the current callback finishes normally; no drain-wait     */

    /* Drain: wait until any in-flight call on this slot returns. The worker sets
     * running=0 under the lock after the callback. Yield between polls so the
     * worker can make progress (this caller is a PASSIVE thread, not the worker). */
    for (;;) {
        uint8_t busy;
        spin_lock_irqsave(&s_kworker_lock, &f);
        busy = s_entries[slot].running;
        spin_unlock_irqrestore(&s_kworker_lock, f);
        if (!busy)
            break;
        yield();
    }
    return 0;
}

uint64_t kworker_last_fire_ns(int token)
{
    uint32_t slot = kworker_token_slot(token);
    uint32_t gen  = kworker_token_gen(token);
    uint64_t f, ret = 0;

    if (token < 0 || slot >= KWORKER_MAX_ENTRIES)
        return 0;
    spin_lock_irqsave(&s_kworker_lock, &f);
    if (s_entries[slot].active && s_entries[slot].generation == gen)
        ret = s_entries[slot].last_fire_ns;
    spin_unlock_irqrestore(&s_kworker_lock, f);
    return ret;
}

static void kworker_main(void)
{
    int late = s_start.refused != 0;   /* jobs have waited for this thread */

    /* Publish our thread identity (RELEASE) so kworker_unregister can detect a
     * self-unregister, then mark fully started so a racing init returns success
     * only once we actually exist. */
    __atomic_store_n(&s_kworker_thread, thread_current(), __ATOMIC_RELEASE);
    __atomic_store_n(&s_start.state, KWORKER_STARTED, __ATOMIC_RELEASE);

    klog(LOG_INFO, "kworker", "system worker thread started (%u slots)",
         (uint64_t)KWORKER_MAX_ENTRIES);

    for (;;) {
        uint32_t ran  = 0, had = 0;
        uint64_t now  = uptime_ns();
        uint64_t next = now + (uint64_t)KWORKER_MAX_SLEEP_MS * NS_PER_MS;
        uint32_t i;

        for (i = 0; i < KWORKER_MAX_ENTRIES; i++) {
            kworker_callback_t cb = (kworker_callback_t)0;
            void              *ctx = (void *)0;
            uint64_t           f;
            int                fire = 0;

            spin_lock_irqsave(&s_kworker_lock, &f);
            if (s_entries[i].active) {
                had++;
                if (now >= s_entries[i].deadline_ns) {
                    /* Due: mark running + snapshot UNDER the lock (the rundown
                     * barrier), so unregister cannot slip between the active
                     * check and the call. */
                    s_entries[i].running = 1;
                    cb   = s_entries[i].callback;
                    ctx  = s_entries[i].ctx;
                    fire = 1;
                } else if (s_entries[i].deadline_ns < next) {
                    next = s_entries[i].deadline_ns;
                }
            }
            spin_unlock_irqrestore(&s_kworker_lock, f);

            if (!fire)
                continue;
            ran++;

            {
                uint64_t t0 = uptime_ns();
                if (cb)
                    cb(ctx);   /* OUTSIDE the lock: callbacks may block/page/sleep */
                uint64_t dt_ms = (uptime_ns() - t0) / NS_PER_MS;
                if (dt_ms > KWORKER_CALLBACK_WARN_MS)
                    klog(LOG_WARN, "kworker",
                         "callback in slot %u ran %lu ms -- callbacks must be "
                         "bounded (a slow one delays every other entry)",
                         (uint64_t)i, (uint64_t)dt_ms);
            }

            spin_lock_irqsave(&s_kworker_lock, &f);
            s_entries[i].running = 0;
            if (s_entries[i].active) {
                /* Coalesce missed periods: next deadline from NOW, not
                 * deadline += period, so an overrun does not burst-fire to
                 * catch up (matches NT/Linux periodic-work semantics). */
                s_entries[i].last_fire_ns = now;
                s_entries[i].deadline_ns  =
                    uptime_ns() + (uint64_t)s_entries[i].period_ms * NS_PER_MS;
                if (s_entries[i].deadline_ns < next)
                    next = s_entries[i].deadline_ns;
            }
            spin_unlock_irqrestore(&s_kworker_lock, f);
        }

        if (late) {
            klog(LOG_INFO, "kworker", "%u of %u waiting jobs run", (uint64_t)ran, (uint64_t)had);
            late = 0;
        }

        /* Block until the next monotonic deadline via KeSetTimerNs + DPC +
         * event_wait so the idle kernel worker leaves the run queue, wakes
         * once at its true deadline regardless of 64 Hz vs 2000 Hz timer rate,
         * and is immune to live KeSetTimerResolution changes. */
        now = uptime_ns();
        if (next > now) {
            uint64_t cap_ns = now + (uint64_t)KWORKER_MAX_SLEEP_MS * NS_PER_MS;
            uint64_t target_ns = (next < cap_ns) ? next : cap_ns;
            KeSetTimerNs(&s_kworker_timer, target_ns, &s_kworker_dpc);
            event_wait(&s_kworker_wake_ev);
            KeCancelTimer(&s_kworker_timer);
        }
    }
}

int kworker_is_started(void)
{
    /* Acquire pairs with the RELEASE store in kworker_main that publishes
     * STARTED, so a caller that observes started also observes the worker's
     * initialized state. No CAS, no task_create, no spin -- a caller on a
     * latency-sensitive thread can ask this question for free. */
    return (__atomic_load_n(&s_start.state, __ATOMIC_ACQUIRE) == KWORKER_STARTED)
           ? 1 : 0;
}

static int kworker_make(void)
{
    extern int task_create(void (*entry)(void), const char *name);

#ifdef KERNEL_TESTS
    if (!s_start.refused && boot_arg_resolved_ival("test_fail_kworker") > 0) {
        klog(LOG_WARN, "kworker", "test_fail_kworker=1 -- refusing the first start on purpose");
        return -1;
    }
#endif
    /* Before the worker exists, so it and every registration see them ready. */
    event_init(&s_kworker_wake_ev, "kworker", EVENT_AUTO_RESET, 0);
    KeInitializeTimer(&s_kworker_timer);
    KeInitializeDpc(&s_kworker_dpc, kworker_timer_dpc, (void *)0);

    /* Its own task, not a thread of the kernel's. */
    return task_create(kworker_main, "kworker");
}

/* One attempt, by the one caller that moved the state to STARTING. A thread that was
 * made publishes STARTED itself, however late it first runs; only a refusal is tried
 * again. Never waits: the retry runs on the thread every threaded DPC shares. */
static void kworker_attempt(struct kworker_start *st)
{
    uint32_t wait = st->wait_ms;

    if (st->make() >= 0) {
        if (st->refused)
            klog(LOG_INFO, "kworker", "system worker made after %u refusals", (uint64_t)st->refused);
        return;
    }
    if (st->refused++ == 0)
        klog(LOG_ERROR, "kworker", "the system worker could not be made: periodic jobs wait, next try in %u ms",
             (uint64_t)wait);
    st->wait_ms = wait > st->max_ms / 2u ? st->max_ms : wait * 2u;
    /* WAITING before the timer is armed: its DPC must find it. */
    __atomic_store_n(&st->state, KWORKER_WAITING, __ATOMIC_RELEASE);
    KeSetTimerNs(&st->timer, uptime_ns() + (uint64_t)wait * NS_PER_MS, &st->dpc);
}

static void kworker_retry_dpc(KDPC *dpc, void *ctx, void *arg1, void *arg2)
{
    struct kworker_start *st = ctx;
    int expected = KWORKER_WAITING;

    (void)dpc;
    (void)arg1;
    (void)arg2;
    if (__atomic_compare_exchange_n(&st->state, &expected, KWORKER_STARTING, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        kworker_attempt(st);
}

static int kworker_start(struct kworker_start *st)
{
    int expected = KWORKER_STOPPED;
    uint32_t spin;

    if (__atomic_compare_exchange_n(&st->state, &expected, KWORKER_STARTING, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        KeInitializeTimer(&st->timer);
        KeInitializeThreadedDpc(&st->dpc, kworker_retry_dpc, st);   /* making a task needs PASSIVE_LEVEL */
        kworker_attempt(st);
    }

    /* Bounded: a thread that does not get to run must not hold up the boot. */
    for (spin = 0;; spin++) {
        int now = __atomic_load_n(&st->state, __ATOMIC_ACQUIRE);

        if (now == KWORKER_STARTED)
            return 0;
        if (now == KWORKER_WAITING)
            return -1;
        if (spin >= st->yield_cap)
            break;
        yield();
    }
    klog(LOG_WARN, "kworker", "the system worker has not run yet: periodic jobs wait for it");
    return -1;
}

int kworker_init(void)
{
    return kworker_start(&s_start);
}

#ifdef KERNEL_TESTS
static struct kworker_start s_test_start;

/* Nothing of the last test's start is armed, queued or running after this. An attempt
 * under way can arm the timer once more, so twice; a DPC that finds STOPPED does nothing. */
void kworker_test_start_end(void)
{
    uint32_t pass;

    if (!s_test_start.make)
        return;
    for (pass = 0; pass < 2u; pass++) {
        __atomic_store_n(&s_test_start.state, KWORKER_STOPPED, __ATOMIC_RELEASE);
        KeCancelTimer(&s_test_start.timer);
        KeFlushQueuedDpcs();
    }
}

int kworker_test_start(int (*make)(void), uint32_t first_ms, uint32_t max_ms, uint32_t yield_cap)
{
    if (make) {
        kworker_test_start_end();
        s_test_start.make = make;
        s_test_start.wait_ms = first_ms;
        s_test_start.max_ms = max_ms;
        s_test_start.refused = 0;
        s_test_start.yield_cap = yield_cap;
        __atomic_store_n(&s_test_start.state, KWORKER_STOPPED, __ATOMIC_RELEASE);
    }
    return kworker_start(&s_test_start);
}

void kworker_test_start_ran(void)
{
    __atomic_store_n(&s_test_start.state, KWORKER_STARTED, __ATOMIC_RELEASE);
}

uint32_t kworker_test_start_wait_ms(void)
{
    return s_test_start.wait_ms;
}
#endif
