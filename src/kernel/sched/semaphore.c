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

#define SEM_TS_OVERFLOW_POOL 256u

static sem_ts_node_t  s_sem_ts_pool[SEM_TS_OVERFLOW_POOL];
static uint8_t        s_sem_ts_pool_used[SEM_TS_OVERFLOW_POOL];
static spinlock_t     s_sem_ts_pool_lock = SPINLOCK_INIT;

static sem_ts_node_t *sem_ts_node_alloc(uint64_t ts, uint32_t count)
{
    uint64_t pf;
    uint32_t i;
    sem_ts_node_t *node = (sem_ts_node_t *)0;

    spin_lock_irqsave(&s_sem_ts_pool_lock, &pf);
    for (i = 0; i < SEM_TS_OVERFLOW_POOL; i++) {
        if (!s_sem_ts_pool_used[i]) {
            s_sem_ts_pool_used[i] = 1u;
            node = &s_sem_ts_pool[i];
            node->ts    = ts;
            node->count = count;
            node->next  = (sem_ts_node_t *)0;
            break;
        }
    }
    spin_unlock_irqrestore(&s_sem_ts_pool_lock, pf);
    return node;
}

static void sem_ts_node_free(sem_ts_node_t *node)
{
    uint64_t pf;
    uintptr_t idx;

    if (!node || node < &s_sem_ts_pool[0] ||
        node >= &s_sem_ts_pool[SEM_TS_OVERFLOW_POOL])
        return;
    idx = (uintptr_t)(node - &s_sem_ts_pool[0]);
    spin_lock_irqsave(&s_sem_ts_pool_lock, &pf);
    node->ts    = 0ULL;
    node->count = 0u;
    node->next  = (sem_ts_node_t *)0;
    s_sem_ts_pool_used[idx] = 0u;
    spin_unlock_irqrestore(&s_sem_ts_pool_lock, pf);
}

static void sem_ts_clear_overflow_locked(semaphore_t *s)
{
    sem_ts_node_t *cur = s->permit_overflow_head;
    s->permit_overflow_head = (sem_ts_node_t *)0;
    s->permit_overflow_tail = (sem_ts_node_t *)0;
    while (cur) {
        sem_ts_node_t *next = cur->next;
        sem_ts_node_free(cur);
        cur = next;
    }
}

static void sem_ts_push_locked(semaphore_t *s, uint64_t now, uint32_t n)
{
    uint64_t ts = now ? now : 1ULL;
    if (n == 0u)
        return;

    /* If overflow batches already exist, strictly append to overflow tail so
     * newer timestamps can never jump ahead of older overflow permits. */
    if (s->permit_overflow_tail) {
        if (s->permit_overflow_tail->ts == ts) {
            s->permit_overflow_tail->count += n;
            return;
        }
        {
            sem_ts_node_t *node = sem_ts_node_alloc(ts, n);
            if (node) {
                s->permit_overflow_tail->next = node;
                s->permit_overflow_tail = node;
            } else {
                s->permit_overflow_tail->count += n;
            }
        }
        return;
    }

    /* Coalesce into inline ring tail if same timestamp. */
    if (s->permit_batch_count > 0u) {
        uint32_t last = (s->permit_batch_head + s->permit_batch_count - 1u) % SEM_PERMIT_TS_RING;
        if (s->permit_batches[last].ts == ts) {
            s->permit_batches[last].count += n;
            return;
        }
    }

    if (s->permit_batch_count < SEM_PERMIT_TS_RING) {
        uint32_t tail = (s->permit_batch_head + s->permit_batch_count) % SEM_PERMIT_TS_RING;
        s->permit_batches[tail].ts    = ts;
        s->permit_batches[tail].count = n;
        s->permit_batch_count++;
        return;
    }

    /* Inline ring full (32 distinct timestamps): spill to FIFO overflow list. */
    {
        sem_ts_node_t *node = sem_ts_node_alloc(ts, n);
        if (node) {
            s->permit_overflow_head = node;
            s->permit_overflow_tail = node;
        } else {
            uint32_t last = (s->permit_batch_head + s->permit_batch_count - 1u) % SEM_PERMIT_TS_RING;
            s->permit_batches[last].count += n;
        }
    }
}

static void sem_ts_push_front_locked(semaphore_t *s, uint64_t orig_ts)
{
    uint64_t ts = orig_ts ? orig_ts : 1ULL;

    if (s->permit_batch_count > 0u &&
        s->permit_batches[s->permit_batch_head].ts == ts) {
        s->permit_batches[s->permit_batch_head].count++;
        return;
    }

    if (s->permit_batch_count == SEM_PERMIT_TS_RING) {
        /* Evict newest inline batch to head of overflow list to preserve FIFO. */
        uint32_t last = (s->permit_batch_head + s->permit_batch_count - 1u) % SEM_PERMIT_TS_RING;
        sem_ts_node_t *node = sem_ts_node_alloc(s->permit_batches[last].ts,
                                                s->permit_batches[last].count);
        if (node) {
            node->next = s->permit_overflow_head;
            s->permit_overflow_head = node;
            if (!s->permit_overflow_tail)
                s->permit_overflow_tail = node;
            s->permit_batch_count--;
        } else {
            /* Pool exhausted: coalesce into head keeping the older timestamp. */
            if (ts < s->permit_batches[s->permit_batch_head].ts)
                s->permit_batches[s->permit_batch_head].ts = ts;
            s->permit_batches[s->permit_batch_head].count++;
            return;
        }
    }

    s->permit_batch_head = (s->permit_batch_head + SEM_PERMIT_TS_RING - 1u) % SEM_PERMIT_TS_RING;
    s->permit_batches[s->permit_batch_head].ts    = ts;
    s->permit_batches[s->permit_batch_head].count = 1u;
    s->permit_batch_count++;
}

static uint64_t sem_ts_peek_locked(const semaphore_t *s)
{
    if (s->permit_batch_count > 0u)
        return s->permit_batches[s->permit_batch_head].ts;
    if (s->permit_overflow_head)
        return s->permit_overflow_head->ts;
    return 1ULL;
}

static void sem_ts_pop_locked(semaphore_t *s)
{
    if (s->permit_batch_count > 0u) {
        sem_ts_batch_t *hb = &s->permit_batches[s->permit_batch_head];
        if (hb->count > 1u) {
            hb->count--;
        } else {
            s->permit_batch_head = (s->permit_batch_head + 1u) % SEM_PERMIT_TS_RING;
            s->permit_batch_count--;
            if (s->permit_overflow_head) {
                sem_ts_node_t *ov = s->permit_overflow_head;
                uint32_t tail = (s->permit_batch_head + s->permit_batch_count) % SEM_PERMIT_TS_RING;
                s->permit_batches[tail].ts    = ov->ts;
                s->permit_batches[tail].count = ov->count;
                s->permit_batch_count++;
                s->permit_overflow_head = ov->next;
                if (!s->permit_overflow_head)
                    s->permit_overflow_tail = (sem_ts_node_t *)0;
                sem_ts_node_free(ov);
            }
        }
    } else if (s->permit_overflow_head) {
        if (s->permit_overflow_head->count > 1u) {
            s->permit_overflow_head->count--;
        } else {
            sem_ts_node_t *ov = s->permit_overflow_head;
            s->permit_overflow_head = ov->next;
            if (!s->permit_overflow_head)
                s->permit_overflow_tail = (sem_ts_node_t *)0;
            sem_ts_node_free(ov);
        }
    }
    if (s->count <= 0) {
        s->permit_batch_head  = 0u;
        s->permit_batch_count = 0u;
        sem_ts_clear_overflow_locked(s);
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
    s->permit_batch_head = 0u;
    s->permit_batch_count = 0u;
    s->permit_overflow_head = (sem_ts_node_t *)0;
    s->permit_overflow_tail = (sem_ts_node_t *)0;
    if (initial_count > 0)
        sem_ts_push_locked(s, 1ULL, (uint32_t)initial_count);
    s->name = name;
}

void sem_sub_attach(semaphore_t *s, struct sched_wait_sub *sub)
{
    uint64_t flags;
    if (!s || !sub)
        return;
    spin_lock_irqsave(&s->lock, &flags);
    sub->obj  = s;
    sub->kind = SCHED_WAIT_OBJ_SEM;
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
            sem_ts_pop_locked(s);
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
    if (added > 0u)
        sem_ts_push_locked(s, now, added);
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
    if (added > 0u)
        sem_ts_push_locked(s, now, added);
    sem_notify_multi_locked(s, now, added);
    spin_unlock_irqrestore(&s->lock, flags);
}

int sem_wait_timeout(semaphore_t *s, uint32_t timeout_ms)
{
    struct task *cur = task_current();
    struct thread *thr = thread_current();
    uint64_t deadline;
    int res = 0;

    ASSERT_IRQL_PASSIVE_OR_APC();

    if (sem_trywait(s))
        return 1;
    if (timeout_ms == 0)
        return 0;

    deadline = uptime_ns() + (uint64_t)timeout_ms * 1000000ULL;
    if (!cur || !thr) {
        while (uptime_ns() < deadline) {
            if (sem_trywait(s))
                return 1;
            yield();
        }
        return 0;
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
        } else if (s->count > 0) {
            uint8_t exp = THREAD_WAIT_PENDING;
            if (__atomic_compare_exchange_n(&thr->wait_outcome, &exp,
                                            THREAD_WAIT_SIGNALED, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                s->count--;
                sem_ts_pop_locked(s);
                res = 1;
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

int sem_trywait(semaphore_t *s)
{
    uint64_t flags;
    int ok = 0;

    spin_lock_irqsave(&s->lock, &flags);
    if (s->count > 0) {
        s->count--;
        sem_ts_pop_locked(s);
        ok = 1;
    }
    spin_unlock_irqrestore(&s->lock, flags);
    return ok;
}

int sem_trywait_before_ex(semaphore_t *s, uint64_t deadline_ns,
                          uint64_t *out_permit_ts)
{
    uint64_t flags;
    int ok = 0;

    spin_lock_irqsave(&s->lock, &flags);
    if (s->count > 0) {
        uint64_t ts = sem_ts_peek_locked(s);
        if (deadline_ns == 0ULL || ts < deadline_ns) {
            if (out_permit_ts)
                *out_permit_ts = ts;
            s->count--;
            sem_ts_pop_locked(s);
            ok = 1;
        }
    }
    spin_unlock_irqrestore(&s->lock, flags);
    return ok;
}

int sem_trywait_before(semaphore_t *s, uint64_t deadline_ns)
{
    return sem_trywait_before_ex(s, deadline_ns, (uint64_t *)0);
}

int sem_is_ready_before(semaphore_t *s, uint64_t deadline_ns)
{
    uint64_t flags;
    int ready = 0;

    if (!s)
        return 0;
    spin_lock_irqsave(&s->lock, &flags);
    if (s->count > 0) {
        if (deadline_ns == 0ULL || sem_ts_peek_locked(s) < deadline_ns)
            ready = 1;
    }
    spin_unlock_irqrestore(&s->lock, flags);
    return ready;
}

void sem_restore_permit(semaphore_t *s, uint64_t orig_permit_ts)
{
    uint64_t flags;
    uint64_t ts = orig_permit_ts ? orig_permit_ts : 1ULL;
    struct sched_wait_sub *sub;

    if (!s)
        return;

    spin_lock_irqsave(&s->lock, &flags);
    s->count++;
    sem_ts_push_front_locked(s, ts);
    if (s->num_waiters > 0u) {
        struct task *wt = task_get_by_pid(s->waiter_tasks[0]);
        uint32_t wtid = s->waiter_threads[0];
        if (wt && wt->state != TASK_DEAD && wtid < wt->num_threads)
            task_wake_thread(wt, wtid);
    } else if (s->overflow_head) {
        struct thread *wthr = s->overflow_head;
        struct task *wt = task_get_by_pid(wthr->parent_task);
        if (wt && wt->state != TASK_DEAD && wthr->id < wt->num_threads)
            task_wake_thread(wt, wthr->id);
    }
    for (sub = s->multi_waiters; sub; sub = sub->next) {
        struct thread *sthr = sub->thr;
        if (!sthr)
            continue;
        if (sthr->wait_deadline_ns == 0ULL || ts < sthr->wait_deadline_ns) {
            struct task *st = task_get_by_pid(sthr->parent_task);
            __atomic_store_n(&sthr->wait_notified, 1u, __ATOMIC_RELEASE);
            if (st && st->state != TASK_DEAD && sthr->id < st->num_threads &&
                __atomic_load_n(&sthr->state, __ATOMIC_ACQUIRE) == THREAD_BLOCKED)
                task_wake_thread(st, sthr->id);
        }
    }
    spin_unlock_irqrestore(&s->lock, flags);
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
