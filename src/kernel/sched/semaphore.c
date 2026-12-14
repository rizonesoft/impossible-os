/* ============================================================================
 * semaphore.c -- Kernel counting semaphore
 *
 * Blocking counting semaphore with FIFO wait queue.
 *
 * sem_wait():
 *   - If count > 0: decrement and return immediately
 *   - If count <= 0: add thread to wait queue, block, yield
 *
 * sem_signal():
 *   - Increment count
 *   - If waiters are queued: wake the first one (FIFO)
 * ============================================================================ */

#include "kernel/sched/semaphore.h"
#include "kernel/sched/irql.h"
#include "kernel/sched/task.h"
#include "kernel/sched/ktimer.h"
#include "kernel/timer.h"

static void sem_overflow_unlink_locked(semaphore_t *s, struct thread *thr)
{
    if (!thr)
        return;
    if (s->overflow_head == thr)
        s->overflow_head = thr->wait_next;
    if (s->overflow_tail == thr)
        s->overflow_tail = thr->wait_prev;
    if (thr->wait_prev)
        thr->wait_prev->wait_next = thr->wait_next;
    if (thr->wait_next)
        thr->wait_next->wait_prev = thr->wait_prev;
    thr->wait_next = (struct thread *)0;
    thr->wait_prev = (struct thread *)0;
}

static void sem_subs_on_signal_locked(semaphore_t *s, uint64_t now, uint32_t added)
{
    struct sched_wait_sub *sub;
    uint32_t cap = (s->count > 0) ? (uint32_t)s->count : 0u;

    if (added == 0u || cap == 0u)
        return;
    for (sub = s->multi_waiters; sub; sub = sub->next) {
        if (!sub->thr)
            continue;
        if (sub->thr->wait_deadline_ns == 0ULL || now < sub->thr->wait_deadline_ns) {
            uint64_t next = (uint64_t)sub->sem_eligible + (uint64_t)added;
            if (next > (uint64_t)cap)
                next = (uint64_t)cap;
            sub->sem_eligible = (uint32_t)next;
        }
    }
}

static void sem_batch_push_locked(semaphore_t *s, uint64_t ts_ns, uint32_t added)
{
    if (!s || added == 0u)
        return;
    if (s->batch_len > 0u) {
        uint8_t tail = (uint8_t)((s->batch_head + s->batch_len - 1u) % SEM_BATCH_RING_CAP);
        if (s->batches[tail].ts_ns == ts_ns || s->batch_len >= SEM_BATCH_RING_CAP) {
            if (ts_ns > s->batches[tail].ts_ns)
                s->batches[tail].ts_ns = ts_ns;
            s->batches[tail].count += added;
            return;
        }
    }
    {
        uint8_t idx = (uint8_t)((s->batch_head + s->batch_len) % SEM_BATCH_RING_CAP);
        s->batches[idx].ts_ns = ts_ns;
        s->batches[idx].count = added;
        s->batch_len++;
    }
}

static void sem_batch_pop_one_locked(semaphore_t *s)
{
    if (!s || s->batch_len == 0u)
        return;
    if (s->batches[s->batch_head].count > 1u) {
        s->batches[s->batch_head].count--;
    } else {
        s->batches[s->batch_head].count = 0u;
        s->batches[s->batch_head].ts_ns = 0ULL;
        s->batch_head = (uint8_t)((s->batch_head + 1u) % SEM_BATCH_RING_CAP);
        s->batch_len--;
    }
}

static uint32_t sem_batch_count_before_locked(const semaphore_t *s, uint64_t dl)
{
    uint32_t total = 0u;
    uint8_t k;
    for (k = 0u; k < s->batch_len; k++) {
        uint8_t idx = (uint8_t)((s->batch_head + k) % SEM_BATCH_RING_CAP);
        if (s->batches[idx].ts_ns < dl)
            total += s->batches[idx].count;
    }
    return total;
}

static void sem_subs_on_consume_locked(semaphore_t *s)
{
    struct sched_wait_sub *sub;
    uint32_t cap = (s->count > 0) ? (uint32_t)s->count : 0u;

    sem_batch_pop_one_locked(s);
    if (cap == 0u) {
        s->ready_since_ns = 0ULL;
        s->last_signal_ns = 0ULL;
        s->batch_head = 0u;
        s->batch_len  = 0u;
    }
    for (sub = s->multi_waiters; sub; sub = sub->next) {
        if (sub->sem_eligible > 0u)
            sub->sem_eligible--;
        if (sub->sem_eligible > cap)
            sub->sem_eligible = cap;
    }
}

void sem_init(semaphore_t *s, const char *name, int32_t initial_count)
{
    s->count = initial_count;
    s->lock.flag = 0;
    s->num_waiters = 0;
    s->overflow_head = (struct thread *)0;
    s->overflow_tail = (struct thread *)0;
    s->multi_waiters = (struct sched_wait_sub *)0;
    s->ready_since_ns = (initial_count > 0) ? 1ULL : 0ULL;
    s->last_signal_ns = (initial_count > 0) ? 1ULL : 0ULL;
    s->batch_head = 0u;
    s->batch_len  = 0u;
    if (initial_count > 0)
        sem_batch_push_locked(s, 1ULL, (uint32_t)initial_count);
    s->name = name;
}

void sem_sub_attach(semaphore_t *s, struct sched_wait_sub *sub)
{
    uint64_t flags;
    uint64_t now;
    if (!s || !sub)
        return;
    spin_lock_irqsave(&s->lock, &flags);
    now = uptime_ns();
    sub->obj  = s;
    sub->kind = SCHED_WAIT_OBJ_SEM;
    {
        uint64_t dl = sub->thr
            ? __atomic_load_n(&sub->thr->wait_deadline_ns, __ATOMIC_ACQUIRE)
            : 0ULL;
        /* Credit exact count of outstanding permits released strictly before dl
         * using the FIFO permit-batch ring (neither overcredits late permits
         * nor undercredits earlier permits when a late release arrives). */
        if (s->count > 0 && sub->thr) {
            if (dl == 0ULL || now < dl) {
                sub->sem_eligible = (uint32_t)s->count;
            } else {
                uint32_t elig = sem_batch_count_before_locked(s, dl);
                sub->sem_eligible = (elig <= (uint32_t)s->count) ? elig : (uint32_t)s->count;
            }
        } else {
            sub->sem_eligible = 0u;
        }
    }
    sub->prev = (struct sched_wait_sub *)0;
    sub->next = s->multi_waiters;
    if (s->multi_waiters)
        s->multi_waiters->prev = sub;
    s->multi_waiters = sub;
    spin_unlock_irqrestore(&s->lock, flags);
}

void sem_sub_detach(semaphore_t *s, struct sched_wait_sub *sub)
{
    uint64_t flags;
    if (!s || !sub)
        return;
    spin_lock_irqsave(&s->lock, &flags);
    if (s->multi_waiters == sub)
        s->multi_waiters = sub->next;
    if (sub->prev)
        sub->prev->next = sub->next;
    if (sub->next)
        sub->next->prev = sub->prev;
    sub->next = (struct sched_wait_sub *)0;
    sub->prev = (struct sched_wait_sub *)0;
    spin_unlock_irqrestore(&s->lock, flags);
}

void sem_wait(semaphore_t *s)
{
    ASSERT_IRQL_PASSIVE_OR_APC();

    for (;;) {
        uint64_t flags;
        struct task *cur = task_current();
        struct thread *thr = thread_current();

        spin_lock_irqsave(&s->lock, &flags);
        if (s->count > 0) {
            s->count--;
            sem_subs_on_consume_locked(s);
            if (thr) {
                thr->sem_blocked_on = (semaphore_t *)0;
                sem_overflow_unlink_locked(s, thr);
            }
            spin_unlock_irqrestore(&s->lock, flags);
            return;
        }
        if (cur && thr) {
            uint32_t i;
            for (i = 0; i < s->num_waiters; i++) {
                if (s->waiter_tasks[i] == cur->pid &&
                    s->waiter_threads[i] == thr->id)
                    break;
            }
            if (i == s->num_waiters && i < SEM_MAX_WAITERS && !s->overflow_head) {
                s->waiter_tasks[i] = cur->pid;
                s->waiter_threads[i] = thr->id;
                s->num_waiters++;
            } else if (i == s->num_waiters) {
                /* Overflow beyond 16 slots: link into intrusive FIFO list so
                 * waiter #17+ still blocks instead of spin-yielding. */
                if (thr->sem_blocked_on != s ||
                    (!thr->wait_prev && s->overflow_head != thr)) {
                    thr->wait_next = (struct thread *)0;
                    thr->wait_prev = s->overflow_tail;
                    if (s->overflow_tail)
                        s->overflow_tail->wait_next = thr;
                    else
                        s->overflow_head = thr;
                    s->overflow_tail = thr;
                }
            }
            thr->sem_blocked_on = s;
            __atomic_store_n(&thr->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
        }
        spin_unlock_irqrestore(&s->lock, flags);
        yield();
    }
}

/* Helper (caller holds s->lock): deliver one permit wake to a live waiter,
 * atomically resolving timed waits against their monotonic deadline.
 * Returns 1 if a wake/permit was delivered, 0 if skipped (expired). */
static int sem_deliver_to_waiter_locked(semaphore_t *s, struct task *wt,
                                        struct thread *wthr, uint64_t now)
{
    uint8_t out = __atomic_load_n(&wthr->wait_outcome, __ATOMIC_ACQUIRE);

    wthr->sem_blocked_on = (semaphore_t *)0;
    if (out == THREAD_WAIT_PENDING) {
        if (wthr->wait_deadline_ns != 0ULL && now >= wthr->wait_deadline_ns) {
            uint8_t exp = THREAD_WAIT_PENDING;
            if (__atomic_compare_exchange_n(&wthr->wait_outcome, &exp,
                                            THREAD_WAIT_TIMED_OUT, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                __atomic_store_n(&wthr->wait_timed_out, 1u, __ATOMIC_RELEASE);
            }
            task_wake_thread(wt, wthr->id);
            return 0;
        }
        {
            uint8_t exp = THREAD_WAIT_PENDING;
            if (!__atomic_compare_exchange_n(&wthr->wait_outcome, &exp,
                                             THREAD_WAIT_SIGNALED, 0,
                                             __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                task_wake_thread(wt, wthr->id);
                return 0;
            }
        }
        /* Direct permit handoff so delayed dispatch cannot lose the permit. */
        if (s->count > 0)
            s->count--;
        task_wake_thread(wt, wthr->id);
        return 1;
    }

    if (out == THREAD_WAIT_TIMED_OUT) {
        task_wake_thread(wt, wthr->id);
        return 0;
    }

    task_wake_thread(wt, wthr->id);
    return 1;
}

static void sem_notify_multi_locked(semaphore_t *s, uint64_t now, uint32_t added)
{
    struct sched_wait_sub *sub;
    (void)added;

    if (s->count <= 0)
        return;
    for (sub = s->multi_waiters; sub; sub = sub->next) {
        struct thread *sthr = sub->thr;
        struct task *st;
        if (!sthr)
            continue;
        if (sthr->wait_deadline_ns == 0ULL || now < sthr->wait_deadline_ns) {
            __atomic_store_n(&sthr->wait_notified, 1u, __ATOMIC_RELEASE);
            st = task_get_by_pid(sthr->parent_task);
            if (st && st->state != TASK_DEAD && sthr->id < st->num_threads &&
                __atomic_load_n(&sthr->state, __ATOMIC_ACQUIRE) == THREAD_BLOCKED)
                task_wake_thread(st, sthr->id);
        }
    }
}

/* Dequeue and ready one live head waiter (caller holds s->lock). */
static int sem_wake_one_locked(semaphore_t *s, uint64_t now)
{
    while (s->num_waiters > 0) {
        uint32_t wake_task = s->waiter_tasks[0];
        uint32_t wake_thread = s->waiter_threads[0];
        uint32_t i;
        struct task *wt;

        for (i = 1; i < s->num_waiters; i++) {
            s->waiter_tasks[i - 1] = s->waiter_tasks[i];
            s->waiter_threads[i - 1] = s->waiter_threads[i];
        }
        s->num_waiters--;

        wt = task_get_by_pid(wake_task);
        if (wt && wt->state != TASK_DEAD && wake_thread < wt->num_threads) {
            struct thread *wthr = &wt->threads[wake_thread];
            if (wthr->sem_blocked_on == s &&
                __atomic_load_n(&wthr->state, __ATOMIC_ACQUIRE) == THREAD_BLOCKED) {
                if (sem_deliver_to_waiter_locked(s, wt, wthr, now))
                    return 1;
            }
        }
    }
    while (s->overflow_head) {
        struct thread *wthr = s->overflow_head;
        sem_overflow_unlink_locked(s, wthr);
        if (wthr->sem_blocked_on == s &&
            __atomic_load_n(&wthr->state, __ATOMIC_ACQUIRE) == THREAD_BLOCKED) {
            struct task *wt = task_get_by_pid(wthr->parent_task);
            if (wt && wt->state != TASK_DEAD && wthr->id < wt->num_threads) {
                if (sem_deliver_to_waiter_locked(s, wt, wthr, now))
                    return 1;
            }
        }
    }
    return 0;
}

void sem_signal(semaphore_t *s)
{
    uint64_t flags;
    uint64_t now;
    int32_t before;
    uint32_t added;
    spin_lock_irqsave(&s->lock, &flags);
    now = uptime_ns();
    before = s->count;
    s->count++;
    (void)sem_wake_one_locked(s, now);
    added = (s->count > before) ? (uint32_t)(s->count - before) : 0u;
    if (added > 0u) {
        uint64_t ts = now ? now : 1ULL;
        if (before <= 0 && s->count > 0)
            s->ready_since_ns = ts;
        s->last_signal_ns = ts;
        sem_batch_push_locked(s, ts, added);
        sem_subs_on_signal_locked(s, now, added);
    }
    sem_notify_multi_locked(s, now, added);
    spin_unlock_irqrestore(&s->lock, flags);
}

void sem_signal_n(semaphore_t *s, int32_t n)
{
    uint64_t flags;
    uint64_t now;
    int32_t i, before;
    uint32_t added;

    if (n <= 0)
        return;

    spin_lock_irqsave(&s->lock, &flags);
    now = uptime_ns();
    before = s->count;
    s->count += n;
    for (i = 0; i < n; i++) {
        if (!sem_wake_one_locked(s, now))
            break;
    }
    added = (s->count > before) ? (uint32_t)(s->count - before) : 0u;
    if (added > 0u) {
        uint64_t ts = now ? now : 1ULL;
        if (before <= 0 && s->count > 0)
            s->ready_since_ns = ts;
        s->last_signal_ns = ts;
        sem_batch_push_locked(s, ts, added);
        sem_subs_on_signal_locked(s, now, added);
    }
    sem_notify_multi_locked(s, now, added);
    spin_unlock_irqrestore(&s->lock, flags);
}

int sem_signal_checked(semaphore_t *s, int32_t n, int32_t max_count,
                       int32_t *out_prev)
{
    uint64_t flags;
    uint64_t now;
    int32_t i, before;
    uint32_t added;

    if (!s || n <= 0)
        return 0;

    spin_lock_irqsave(&s->lock, &flags);
    before = s->count;
    if ((int64_t)before + (int64_t)n > (int64_t)max_count) {
        spin_unlock_irqrestore(&s->lock, flags);
        return 0;
    }
    if (out_prev)
        *out_prev = before;
    now = uptime_ns();
    s->count += n;
    for (i = 0; i < n; i++) {
        if (!sem_wake_one_locked(s, now))
            break;
    }
    added = (s->count > before) ? (uint32_t)(s->count - before) : 0u;
    if (added > 0u) {
        uint64_t ts = now ? now : 1ULL;
        if (before <= 0 && s->count > 0)
            s->ready_since_ns = ts;
        s->last_signal_ns = ts;
        sem_batch_push_locked(s, ts, added);
        sem_subs_on_signal_locked(s, now, added);
    }
    sem_notify_multi_locked(s, now, added);
    spin_unlock_irqrestore(&s->lock, flags);
    return 1;
}

int sem_wait_deadline(semaphore_t *s, uint64_t deadline)
{
    struct task *cur = task_current();
    struct thread *thr = thread_current();
    int res = 0;

    ASSERT_IRQL_PASSIVE_OR_APC();

    if (deadline == 0ULL)
        return 0;
    if (uptime_ns() >= deadline)
        return sem_trywait_before(s, deadline);
    if (sem_trywait_before(s, deadline))
        return 1;

    if (!cur || !thr) {
        while (uptime_ns() < deadline) {
            if (sem_trywait_before(s, deadline))
                return 1;
            yield();
        }
        return sem_trywait_before(s, deadline);
    }

    thr->wait_deadline_ns = deadline;
    __atomic_store_n(&thr->wait_timed_out, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&thr->wait_outcome, THREAD_WAIT_PENDING, __ATOMIC_RELEASE);
    sched_wait_timer_arm(thr, deadline);

    for (;;) {
        uint64_t flags;
        uint8_t out;
        int queued = 0;

        spin_lock_irqsave(&s->lock, &flags);
        out = __atomic_load_n(&thr->wait_outcome, __ATOMIC_ACQUIRE);
        if (out == THREAD_WAIT_SIGNALED) {
            res = 1;
        } else if (out == THREAD_WAIT_TIMED_OUT) {
            if (sem_is_ready_before_locked(s, (const struct sched_wait_sub *)0, deadline)) {
                sem_consume_locked(s);
                res = 1;
            } else {
                res = 0;
            }
        } else if (sem_is_ready_before_locked(s, (const struct sched_wait_sub *)0, deadline)) {
            uint8_t exp = THREAD_WAIT_PENDING;
            if (__atomic_compare_exchange_n(&thr->wait_outcome, &exp,
                                            THREAD_WAIT_SIGNALED, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                sem_consume_locked(s);
                res = 1;
            } else if (exp == THREAD_WAIT_SIGNALED) {
                res = 1;
            } else {
                sem_consume_locked(s);
                res = 1;
            }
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
        } else {
            uint32_t i;
            for (i = 0; i < s->num_waiters; i++) {
                if (s->waiter_tasks[i] == cur->pid &&
                    s->waiter_threads[i] == thr->id)
                    break;
            }
            if (i == s->num_waiters && i < SEM_MAX_WAITERS && !s->overflow_head) {
                s->waiter_tasks[i] = cur->pid;
                s->waiter_threads[i] = thr->id;
                s->num_waiters++;
            } else if (i == s->num_waiters) {
                if (thr->sem_blocked_on != s ||
                    (!thr->wait_prev && s->overflow_head != thr)) {
                    thr->wait_next = (struct thread *)0;
                    thr->wait_prev = s->overflow_tail;
                    if (s->overflow_tail)
                        s->overflow_tail->wait_next = thr;
                    else
                        s->overflow_head = thr;
                    s->overflow_tail = thr;
                }
            }
            thr->sem_blocked_on = s;
            __atomic_store_n(&thr->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
            queued = 1;
        }
        spin_unlock_irqrestore(&s->lock, flags);

        if (!queued)
            break;
        if (__atomic_load_n(&thr->wait_outcome, __ATOMIC_ACQUIRE) != THREAD_WAIT_PENDING) {
            task_wake_thread(cur, thr->id);
            continue;
        }
        yield();
    }

    sched_wait_timer_disarm(thr);
    sem_detach_thread(s, thr);
    thr->wait_deadline_ns = 0ULL;
    __atomic_store_n(&thr->wait_outcome, THREAD_WAIT_NONE, __ATOMIC_RELEASE);
    __atomic_store_n(&thr->wait_timed_out, 0u, __ATOMIC_RELEASE);
    return res;
}

int sem_wait_timeout(semaphore_t *s, uint32_t timeout_ms)
{
    ASSERT_IRQL_PASSIVE_OR_APC();
    if (timeout_ms == 0)
        return sem_trywait(s);
    return sem_wait_deadline(s, uptime_ns() + (uint64_t)timeout_ms * 1000000ULL);
}

int sem_trywait(semaphore_t *s)
{
    uint64_t flags;
    int ok = 0;

    spin_lock_irqsave(&s->lock, &flags);
    if (s->count > 0) {
        s->count--;
        sem_subs_on_consume_locked(s);
        ok = 1;
    }
    spin_unlock_irqrestore(&s->lock, flags);
    return ok;
}

int sem_is_ready_before_locked(const semaphore_t *s,
                               const struct sched_wait_sub *sub,
                               uint64_t deadline_ns)
{
    if (!s || s->count <= 0)
        return 0;
    if (deadline_ns == 0ULL)
        return 1;
    if (sub)
        return sub->sem_eligible > 0u ? 1 : 0;
    if (s->batch_len > 0u)
        return sem_batch_count_before_locked(s, deadline_ns) > 0u ? 1 : 0;
    return (s->ready_since_ns != 0ULL && s->ready_since_ns < deadline_ns) ? 1 : 0;
}

void sem_consume_locked(semaphore_t *s)
{
    if (!s || s->count <= 0)
        return;
    s->count--;
    sem_subs_on_consume_locked(s);
}

int sem_trywait_before_sub(semaphore_t *s, struct sched_wait_sub *sub,
                           uint64_t deadline_ns)
{
    uint64_t flags;
    int ok = 0;

    spin_lock_irqsave(&s->lock, &flags);
    if (sem_is_ready_before_locked(s, sub, deadline_ns)) {
        sem_consume_locked(s);
        ok = 1;
    }
    spin_unlock_irqrestore(&s->lock, flags);
    return ok;
}

int sem_trywait_before(semaphore_t *s, uint64_t deadline_ns)
{
    return sem_trywait_before_sub(s, (struct sched_wait_sub *)0, deadline_ns);
}

void sem_detach_thread(semaphore_t *s, struct thread *thr)
{
    uint64_t flags;
    uint32_t i;

    if (!s || !thr)
        return;

    spin_lock_irqsave(&s->lock, &flags);
    if (thr->sem_blocked_on == s)
        thr->sem_blocked_on = (semaphore_t *)0;
    sem_overflow_unlink_locked(s, thr);
    for (i = 0; i < s->num_waiters; i++) {
        if (s->waiter_tasks[i] == thr->parent_task &&
            s->waiter_threads[i] == thr->id) {
            for (; i + 1 < s->num_waiters; i++) {
                s->waiter_tasks[i]   = s->waiter_tasks[i + 1];
                s->waiter_threads[i] = s->waiter_threads[i + 1];
            }
            s->num_waiters--;
            break;
        }
    }
    spin_unlock_irqrestore(&s->lock, flags);
}

int32_t sem_value(semaphore_t *s)
{
    return __atomic_load_n(&s->count, __ATOMIC_ACQUIRE);
}
