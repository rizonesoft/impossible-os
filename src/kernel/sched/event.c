/* ============================================================================
 * event.c -- Kernel wait/event objects
 *
 * Implements:
 *   EVENT_MANUAL_RESET -- stays signalled until event_reset(); wakes ALL waiters
 *   EVENT_AUTO_RESET   -- clears on first wake; wakes exactly ONE waiter
 *
 * event_set() is safe from IRQ context on any CPU: an irqsave spinlock guards
 * the wait queue, and waking only moves a thread to THREAD_READY. event_wait()
 * must be from thread context only (it calls yield()).
 * ============================================================================ */

#include "kernel/sched/event.h"
#include "kernel/sched/irql.h"
#include "kernel/sched/task.h"
#include "kernel/sched/ktimer.h"
#include "kernel/timer.h"         /* system_get_ticks(), system_get_freq() */

static void event_overflow_unlink_locked(event_t *ev, struct thread *thr)
{
    if (!thr)
        return;
    if (ev->overflow_head == thr)
        ev->overflow_head = thr->wait_next;
    if (ev->overflow_tail == thr)
        ev->overflow_tail = thr->wait_prev;
    if (thr->wait_prev)
        thr->wait_prev->wait_next = thr->wait_next;
    if (thr->wait_next)
        thr->wait_next->wait_prev = thr->wait_prev;
    thr->wait_next = (struct thread *)0;
    thr->wait_prev = (struct thread *)0;
}

static int event_prepare_block_any(event_t *ev)
{
    struct task   *cur = task_current();
    struct thread *thr = thread_current();
    uint64_t flags;
    uint32_t i;
    int result = EVENT_BLOCK_NO_SLOT;

    spin_lock_irqsave(&ev->lock, &flags);

    if (atomic_read(&ev->state)) {
        result = EVENT_BLOCK_SIGNALLED;
    } else if (cur && thr) {
        for (i = 0; i < ev->num_waiters; i++) {
            if (ev->waiter_tasks[i] == cur->pid &&
                ev->waiter_threads[i] == thr->id)
                break;
        }
        if (i == ev->num_waiters && i < EVENT_MAX_WAITERS && !ev->overflow_head) {
            ev->waiter_tasks[i]   = cur->pid;
            ev->waiter_threads[i] = thr->id;
            ev->num_waiters++;
        }
        if (i < ev->num_waiters) {
            thr->event_blocked_on = ev;
            __atomic_store_n(&thr->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
            result = EVENT_BLOCK_QUEUED;
        } else {
            /* Overflow beyond 16 array slots: link into intrusive FIFO list
             * so waiter #17+ still blocks instead of spin-yielding. */
            if (thr->event_blocked_on != ev ||
                (!thr->wait_prev && ev->overflow_head != thr)) {
                thr->wait_next = (struct thread *)0;
                thr->wait_prev = ev->overflow_tail;
                if (ev->overflow_tail)
                    ev->overflow_tail->wait_next = thr;
                else
                    ev->overflow_head = thr;
                ev->overflow_tail = thr;
            }
            thr->event_blocked_on = ev;
            __atomic_store_n(&thr->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
            result = EVENT_BLOCK_QUEUED;
        }
    }

    spin_unlock_irqrestore(&ev->lock, flags);
    return result;
}
/* ---------------------------------------------------------------------------
 * event_prepare_block: recheck state and join the queue as one step under the
 * lock. event_set() sets state and takes waiters under the same lock, so it
 * either happens first (seen here) or finds this thread queued and blocked.
 *
 * A thread woken by something other than this event may retry with its entry
 * still queued, so a retry reuses that entry instead of taking a second slot.
 * ------------------------------------------------------------------------- */
int event_prepare_block(event_t *ev)
{
    struct task   *cur = task_current();
    struct thread *thr = thread_current();
    uint64_t flags;
    uint32_t i;
    int result = EVENT_BLOCK_NO_SLOT;

    spin_lock_irqsave(&ev->lock, &flags);

    if (atomic_read(&ev->state)) {
        result = EVENT_BLOCK_SIGNALLED;
    } else if (cur && thr) {
        for (i = 0; i < ev->num_waiters; i++) {
            if (ev->waiter_tasks[i] == cur->pid &&
                ev->waiter_threads[i] == thr->id)
                break;
        }
        if (i == ev->num_waiters && i < EVENT_MAX_WAITERS && !ev->overflow_head) {
            ev->waiter_tasks[i]   = cur->pid;
            ev->waiter_threads[i] = thr->id;
            ev->num_waiters++;
        }
        if (i < ev->num_waiters) {
            thr->event_blocked_on = ev;
            __atomic_store_n(&thr->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
            result = EVENT_BLOCK_QUEUED;
        }
    }

    spin_unlock_irqrestore(&ev->lock, flags);
    return result;
}

/* ---------------------------------------------------------------------------
 * Internal: block on the event, or poll with a plain yield when no slot exists.
 * ------------------------------------------------------------------------- */
static void enqueue_and_block(event_t *ev)
{
    if (event_prepare_block_any(ev) != EVENT_BLOCK_SIGNALLED)
        yield();
}

/* ---------------------------------------------------------------------------
 * Internal: a consumer observed the signal without the lock, so the setter may
 * still be inside event_set(), which publishes state before it releases the lock.
 * Taking the lock here waits that out: once this returns the setter no longer
 * touches the event, so the caller may free it (the ALPC connect path does).
 * ------------------------------------------------------------------------- */
static void event_settle_after_consume(event_t *ev)
{
    uint64_t flags;

    spin_lock_irqsave(&ev->lock, &flags);
    spin_unlock_irqrestore(&ev->lock, flags);
}

/* Same handshake for event_wait(), which also ends this thread's wait: its entry
 * can still be queued if something other than this event woke it. */
static void event_finish_wait(event_t *ev)
{
    struct task   *cur = task_current();
    struct thread *thr = thread_current();
    uint64_t flags;
    uint32_t i;

    spin_lock_irqsave(&ev->lock, &flags);
    if (cur && thr) {
        thr->event_blocked_on = (struct event *)0;
        event_overflow_unlink_locked(ev, thr);
        for (i = 0; i < ev->num_waiters; i++) {
            if (ev->waiter_tasks[i] == cur->pid &&
                ev->waiter_threads[i] == thr->id) {
                for (; i + 1 < ev->num_waiters; i++) {
                    ev->waiter_tasks[i]   = ev->waiter_tasks[i + 1];
                    ev->waiter_threads[i] = ev->waiter_threads[i + 1];
                }
                ev->num_waiters--;
                break;
            }
        }
    }
    spin_unlock_irqrestore(&ev->lock, flags);
}

/* Is queue entry i a thread blocked on THIS event right now? Blocked alone is not
 * enough: the thread could be blocked on something else after leaving this queue
 * by another route, or be a new thread in a reused slot. */
static struct task *event_entry_live_task(const event_t *ev, uint32_t i)
{
    struct task *t = task_get_by_pid(ev->waiter_tasks[i]);
    struct thread *thr;

    if (!t || ev->waiter_threads[i] >= t->num_threads)
        return (struct task *)0;
    thr = &t->threads[ev->waiter_threads[i]];
    if (thr->event_blocked_on != ev ||
        __atomic_load_n(&thr->state, __ATOMIC_ACQUIRE) != THREAD_BLOCKED)
        return (struct task *)0;
    return t;
}

/* ---------------------------------------------------------------------------
 * event_init
 * ------------------------------------------------------------------------- */
void event_init(event_t *ev, const char *name,
                event_type_t type, int initial_state)
{
    atomic_set(&ev->state, initial_state ? 1 : 0);
    ev->type          = type;
    ev->num_waiters   = 0;
    ev->overflow_head = (struct thread *)0;
    ev->overflow_tail = (struct thread *)0;
    ev->multi_waiters = (struct sched_wait_sub *)0;
    ev->signal_gen    = 0ULL;
    ev->name          = name;
    ev->lock.flag     = 0;
}

void event_sub_attach(event_t *ev, struct sched_wait_sub *sub)
{
    uint64_t flags;
    if (!ev || !sub)
        return;
    spin_lock_irqsave(&ev->lock, &flags);
    sub->obj  = ev;
    sub->kind = SCHED_WAIT_OBJ_EVENT;
    sub->prev = (struct sched_wait_sub *)0;
    sub->next = ev->multi_waiters;
    if (ev->multi_waiters)
        ev->multi_waiters->prev = sub;
    ev->multi_waiters = sub;
    spin_unlock_irqrestore(&ev->lock, flags);
}

void event_sub_detach(event_t *ev, struct sched_wait_sub *sub)
{
    uint64_t flags;
    if (!ev || !sub)
        return;
    spin_lock_irqsave(&ev->lock, &flags);
    if (ev->multi_waiters == sub)
        ev->multi_waiters = sub->next;
    if (sub->prev)
        sub->prev->next = sub->next;
    if (sub->next)
        sub->next->prev = sub->prev;
    sub->next = (struct sched_wait_sub *)0;
    sub->prev = (struct sched_wait_sub *)0;
    spin_unlock_irqrestore(&ev->lock, flags);
}

/* ---------------------------------------------------------------------------
 * event_wait -- block until event is signalled
 *
 * MANUAL_RESET: woken along with all other waiters; event stays set.
 * AUTO_RESET:   woken alone; caller atomically "consumes" the signal.
 *
 * Must be called from thread context only.
 * ------------------------------------------------------------------------- */
void event_wait(event_t *ev)
{
    ASSERT_IRQL_PASSIVE_OR_APC();

    if (ev->type == EVENT_AUTO_RESET) {
        /* CAS-claim the signal so exactly one waiter consumes it (a
         * read-then-clear consume lets two CPUs both observe state==1 and
         * both return for one signal).  Read-before-CAS matches
         * event_try_consume / event_wait_timeout: block while unsignalled,
         * only CAS once state is observed set. */
        for (;;) {
            if (atomic_read(&ev->state) &&
                atomic_cmpxchg(&ev->state, 1, 0) == 1) {
                event_finish_wait(ev);
                return;
            }
            enqueue_and_block(ev);
        }
    }

    while (!atomic_read(&ev->state)) {
        enqueue_and_block(ev);
        /* Re-check on wake -- could have been a spurious wakeup due to
         * wait-queue overflow or scheduler reschedule. */
    }
    event_finish_wait(ev);
}

/* ---------------------------------------------------------------------------
 * event_set -- signal the event
 *
 * MANUAL_RESET: set state, wake ALL waiters.
 * AUTO_RESET:   if waiters exist, wake ONE and leave state=0;
 *               if no waiters, set state=1 (consumed by next event_wait).
 *
 * Safe from IRQ context.
 * ------------------------------------------------------------------------- */
/* Helper (caller holds ev->lock): wake one live waiter, resolving timed waits
 * atomically against their monotonic deadline so pre-deadline signals survive
 * delayed dispatch and post-deadline signals are never handed to expired waits.
 * Returns 1 if the signal was delivered/consumed by this waiter, 0 if skipped. */
static int event_deliver_to_waiter_locked(event_t *ev, struct task *t,
                                          struct thread *wthr, uint64_t now)
{
    uint8_t out = __atomic_load_n(&wthr->wait_outcome, __ATOMIC_ACQUIRE);

    if (out == THREAD_WAIT_PENDING) {
        if (wthr->wait_deadline_ns != 0ULL && now >= wthr->wait_deadline_ns) {
            uint8_t exp = THREAD_WAIT_PENDING;
            if (__atomic_compare_exchange_n(&wthr->wait_outcome, &exp,
                                            THREAD_WAIT_TIMED_OUT, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                __atomic_store_n(&wthr->wait_timed_out, 1u, __ATOMIC_RELEASE);
            }
            wthr->event_blocked_on = (struct event *)0;
            task_wake_thread(t, wthr->id);
            return 0;
        }
        {
            uint8_t exp = THREAD_WAIT_PENDING;
            if (!__atomic_compare_exchange_n(&wthr->wait_outcome, &exp,
                                             THREAD_WAIT_SIGNALED, 0,
                                             __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                wthr->event_blocked_on = (struct event *)0;
                task_wake_thread(t, wthr->id);
                return 0;
            }
        }
        if (ev->type == EVENT_AUTO_RESET)
            atomic_set(&ev->state, 0);
        wthr->event_blocked_on = (struct event *)0;
        task_wake_thread(t, wthr->id);
        return 1;
    }

    if (out == THREAD_WAIT_TIMED_OUT) {
        wthr->event_blocked_on = (struct event *)0;
        task_wake_thread(t, wthr->id);
        return 0;
    }

    task_wake_thread(t, wthr->id);
    return 1;
}

void event_set(event_t *ev)
{
    uint32_t i, consumed = 0;
    int woke_one = 0;
    uint64_t flags;
    uint64_t now;
    struct sched_wait_sub *sub;

    /* Waking is lock-free (a CAS plus relaxed counters), so it stays under the
     * lock and no blocked-state check here can go stale before the wake. Nothing
     * after the unlock touches the event: a consumer may free it from then on. */
    spin_lock_irqsave(&ev->lock, &flags);
    now = uptime_ns();
    if (!atomic_read(&ev->state))
        ev->signal_gen++;

    atomic_set(&ev->state, 1);

    for (i = 0; i < ev->num_waiters; i++) {
        struct task *t = event_entry_live_task(ev, i);

        consumed = i + 1;
        if (t) {
            struct thread *wthr = &t->threads[ev->waiter_threads[i]];
            if (event_deliver_to_waiter_locked(ev, t, wthr, now)) {
                woke_one = 1;
                /* AUTO_RESET: the oldest live non-expired waiter gets the wake. */
                if (ev->type == EVENT_AUTO_RESET)
                    break;
            }
        }
    }
    for (i = consumed; i < ev->num_waiters; i++) {
        ev->waiter_tasks[i - consumed]   = ev->waiter_tasks[i];
        ev->waiter_threads[i - consumed] = ev->waiter_threads[i];
    }
    ev->num_waiters -= consumed;

    /* Drain intrusive overflow waiters as well. */
    while (ev->overflow_head && (ev->type != EVENT_AUTO_RESET || !woke_one)) {
        struct thread *wthr = ev->overflow_head;
        event_overflow_unlink_locked(ev, wthr);
        if (wthr->event_blocked_on == ev &&
            __atomic_load_n(&wthr->state, __ATOMIC_ACQUIRE) == THREAD_BLOCKED) {
            struct task *wt = task_get_by_pid(wthr->parent_task);
            if (wt && wthr->id < wt->num_threads) {
                if (event_deliver_to_waiter_locked(ev, wt, wthr, now))
                    woke_one = 1;
            }
        }
    }

    /* Notify multi-object wait subscribers when the event remains signalled
     * (manual-reset always, auto-reset when not directly handed off above). */
    if (atomic_read(&ev->state)) {
        for (sub = ev->multi_waiters; sub; sub = sub->next) {
            struct thread *sthr = sub->thr;
            struct task *st;
            if (!sthr)
                continue;
            if (sthr->wait_deadline_ns == 0ULL || now < sthr->wait_deadline_ns) {
                __atomic_store_n(&sub->eligible_gen, ev->signal_gen, __ATOMIC_RELEASE);
                __atomic_store_n(&sub->signaled_before_deadline, 1u, __ATOMIC_RELEASE);
                __atomic_store_n(&sthr->wait_notified, 1u, __ATOMIC_RELEASE);
                st = task_get_by_pid(sthr->parent_task);
                if (st && st->state != TASK_DEAD && sthr->id < st->num_threads &&
                    __atomic_load_n(&sthr->state, __ATOMIC_ACQUIRE) == THREAD_BLOCKED)
                    task_wake_thread(st, sthr->id);
            }
        }
    }

    spin_unlock_irqrestore(&ev->lock, flags);
}

/* ---------------------------------------------------------------------------
 * event_reset -- clear a MANUAL_RESET event
 * ------------------------------------------------------------------------- */
void event_reset(event_t *ev)
{
    uint64_t flags;
    spin_lock_irqsave(&ev->lock, &flags);
    ev->signal_gen++;
    atomic_set(&ev->state, 0);
    spin_unlock_irqrestore(&ev->lock, flags);
}

int event_try_consume_before(event_t *ev, uint64_t deadline_ns,
                             const struct sched_wait_sub *sub,
                             uint8_t pre_ready, uint64_t pre_gen)
{
    uint64_t flags;
    int ok = 0;

    spin_lock_irqsave(&ev->lock, &flags);
    if (atomic_read(&ev->state)) {
        int eligible = 1;
        if (deadline_ns != 0ULL && uptime_ns() >= deadline_ns) {
            uint64_t gen = ev->signal_gen;
            int sub_ok = (sub &&
                          __atomic_load_n(&sub->signaled_before_deadline, __ATOMIC_ACQUIRE) &&
                          gen == __atomic_load_n(&sub->eligible_gen, __ATOMIC_ACQUIRE));
            int pre_ok = (pre_ready && gen == pre_gen);
            eligible = (sub_ok || pre_ok);
        }
        if (eligible) {
            if (ev->type == EVENT_AUTO_RESET) {
                atomic_set(&ev->state, 0);
                ev->signal_gen++;
            }
            ok = 1;
        }
    }
    spin_unlock_irqrestore(&ev->lock, flags);
    return ok;
}

/* ---------------------------------------------------------------------------
 * event_wait_timeout -- wait with a deadline in milliseconds
 *
 * Returns 1 if the event was signalled before timeout, 0 on timeout.
 * Must be called from thread context only.
 * ------------------------------------------------------------------------- */
/* Returns 1 if signalled before deadline, 0 if timed out, 2 if queued to block. */
static int event_prepare_block_timed(event_t *ev, struct task *cur,
                                     struct thread *thr, uint64_t deadline)
{
    uint64_t flags;
    uint32_t i;
    int res = 2;
    uint8_t out;

    spin_lock_irqsave(&ev->lock, &flags);

    out = __atomic_load_n(&thr->wait_outcome, __ATOMIC_ACQUIRE);
    if (out == THREAD_WAIT_SIGNALED) {
        res = 1;
    } else if (out == THREAD_WAIT_TIMED_OUT) {
        res = 0;
    } else if (uptime_ns() >= deadline) {
        uint8_t exp = THREAD_WAIT_PENDING;
        if (__atomic_compare_exchange_n(&thr->wait_outcome, &exp,
                                        THREAD_WAIT_TIMED_OUT, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&thr->wait_timed_out, 1u, __ATOMIC_RELEASE);
            res = 0;
        } else {
            res = (exp == THREAD_WAIT_SIGNALED) ? 1 : 0;
        }
    } else if (atomic_read(&ev->state)) {
        uint8_t exp = THREAD_WAIT_PENDING;
        if (__atomic_compare_exchange_n(&thr->wait_outcome, &exp,
                                        THREAD_WAIT_SIGNALED, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (ev->type == EVENT_AUTO_RESET)
                atomic_set(&ev->state, 0);
            res = 1;
        } else {
            res = (exp == THREAD_WAIT_SIGNALED) ? 1 : 0;
        }
    } else {
        for (i = 0; i < ev->num_waiters; i++) {
            if (ev->waiter_tasks[i] == cur->pid &&
                ev->waiter_threads[i] == thr->id)
                break;
        }
        if (i == ev->num_waiters && i < EVENT_MAX_WAITERS && !ev->overflow_head) {
            ev->waiter_tasks[i]   = cur->pid;
            ev->waiter_threads[i] = thr->id;
            ev->num_waiters++;
        }
        if (i < ev->num_waiters) {
            thr->event_blocked_on = ev;
            __atomic_store_n(&thr->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
        } else {
            if (thr->event_blocked_on != ev ||
                (!thr->wait_prev && ev->overflow_head != thr)) {
                thr->wait_next = (struct thread *)0;
                thr->wait_prev = ev->overflow_tail;
                if (ev->overflow_tail)
                    ev->overflow_tail->wait_next = thr;
                else
                    ev->overflow_head = thr;
                ev->overflow_tail = thr;
            }
            thr->event_blocked_on = ev;
            __atomic_store_n(&thr->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
        }
    }

    spin_unlock_irqrestore(&ev->lock, flags);
    return res;
}

int event_wait_timeout(event_t *ev, uint32_t timeout_ms)
{
    struct task   *cur = task_current();
    struct thread *thr = thread_current();
    uint64_t deadline;
    int res;

    if (ev->type == EVENT_AUTO_RESET) {
        if (atomic_read(&ev->state) &&
            atomic_cmpxchg(&ev->state, 1, 0) == 1) {
            event_settle_after_consume(ev);
            return 1;
        }
    } else if (atomic_read(&ev->state)) {
        event_settle_after_consume(ev);
        return 1;
    }

    if (timeout_ms == 0)
        return 0;

    deadline = uptime_ns() + (uint64_t)timeout_ms * 1000000ULL;
    if (!cur || !thr) {
        while (uptime_ns() < deadline) {
            if (event_try_consume(ev)) {
                event_settle_after_consume(ev);
                return 1;
            }
            yield();
        }
        return 0;
    }

    /* Register on the event AND arm the thread's own monotonic deadline timer.
     * Signal and expiry serialize atomically via thr->wait_outcome under
     * ev->lock so pre-deadline signals survive delayed dispatch and
     * post-deadline signals arriving before the next tick are never consumed. */
    thr->wait_deadline_ns = deadline;
    __atomic_store_n(&thr->wait_timed_out, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&thr->wait_outcome, THREAD_WAIT_PENDING, __ATOMIC_RELEASE);
    sched_wait_timer_arm(thr, deadline);

    for (;;) {
        res = event_prepare_block_timed(ev, cur, thr, deadline);
        if (res != 2)
            break;
        /* If the timer DPC fired between setting THREAD_BLOCKED and yield(),
         * re-ready ourselves immediately instead of sleeping forever. */
        if (__atomic_load_n(&thr->wait_outcome, __ATOMIC_ACQUIRE) != THREAD_WAIT_PENDING) {
            task_wake_thread(cur, thr->id);
            continue;
        }
        yield();
    }

    sched_wait_timer_disarm(thr);
    event_finish_wait(ev);
    thr->wait_deadline_ns = 0ULL;
    __atomic_store_n(&thr->wait_outcome, THREAD_WAIT_NONE, __ATOMIC_RELEASE);
    __atomic_store_n(&thr->wait_timed_out, 0u, __ATOMIC_RELEASE);
    return res;
}

/* ---------------------------------------------------------------------------
 * event_is_set -- non-blocking state query
 * ------------------------------------------------------------------------- */
void event_detach_thread(event_t *ev, struct thread *thr)
{
    uint64_t flags;
    uint32_t i;

    if (!ev || !thr)
        return;

    spin_lock_irqsave(&ev->lock, &flags);
    if (thr->event_blocked_on == ev)
        thr->event_blocked_on = (struct event *)0;
    event_overflow_unlink_locked(ev, thr);
    for (i = 0; i < ev->num_waiters; i++) {
        if (ev->waiter_tasks[i] == thr->parent_task &&
            ev->waiter_threads[i] == thr->id) {
            for (; i + 1 < ev->num_waiters; i++) {
                ev->waiter_tasks[i]   = ev->waiter_tasks[i + 1];
                ev->waiter_threads[i] = ev->waiter_threads[i + 1];
            }
            ev->num_waiters--;
            break;
        }
    }
    spin_unlock_irqrestore(&ev->lock, flags);
}

int event_is_set(const event_t *ev)
{
    return atomic_read(&ev->state) ? 1 : 0;
}

/* ---------------------------------------------------------------------------
 * event_try_consume -- non-blocking consuming acquire
 *
 * AUTO_RESET:   atomically claims the signal (CAS 1 -> 0). Exactly one
 *               concurrent caller wins a single signal.
 * MANUAL_RESET: non-consuming peek -- the event stays set for all waiters.
 * ------------------------------------------------------------------------- */
int event_try_consume(event_t *ev)
{
    if (ev->type == EVENT_AUTO_RESET) {
        /* Read-before-CAS: skip the locked compare-exchange (and its
         * cache-line exclusive-ownership traffic) when the event is not
         * signalled -- the common case for a multi-CPU poll loop. */
        if (!atomic_read(&ev->state))
            return 0;
        if (atomic_cmpxchg(&ev->state, 1, 0) != 1)
            return 0;
        event_settle_after_consume(ev);
        return 1;
    }
    if (!atomic_read(&ev->state))
        return 0;
    event_settle_after_consume(ev);
    return 1;
}
