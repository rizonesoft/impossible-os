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

void sem_init(semaphore_t *s, const char *name, int32_t initial_count)
{
    s->count = initial_count;
    s->lock.flag = 0;
    s->num_waiters = 0;
    s->overflow_head = (struct thread *)0;
    s->overflow_tail = (struct thread *)0;
    s->name = name;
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

/* Dequeue and ready one live head waiter (caller holds s->lock). */
static int sem_wake_one_locked(semaphore_t *s)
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
                wthr->sem_blocked_on = (semaphore_t *)0;
                task_wake_thread(wt, wake_thread);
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
                wthr->sem_blocked_on = (semaphore_t *)0;
                task_wake_thread(wt, wthr->id);
                return 1;
            }
        }
    }
    return 0;
}

void sem_signal(semaphore_t *s)
{
    uint64_t flags;
    spin_lock_irqsave(&s->lock, &flags);
    s->count++;
    (void)sem_wake_one_locked(s);
    spin_unlock_irqrestore(&s->lock, flags);
}

void sem_signal_n(semaphore_t *s, int32_t n)
{
    uint64_t flags;
    int32_t i;

    if (n <= 0)
        return;

    spin_lock_irqsave(&s->lock, &flags);
    s->count += n;
    for (i = 0; i < n; i++) {
        if (!sem_wake_one_locked(s))
            break;
    }
    spin_unlock_irqrestore(&s->lock, flags);
}

int sem_trywait(semaphore_t *s)
{
    uint64_t flags;
    int ok = 0;

    spin_lock_irqsave(&s->lock, &flags);
    if (s->count > 0) {
        s->count--;
        ok = 1;
    }
    spin_unlock_irqrestore(&s->lock, flags);
    return ok;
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
