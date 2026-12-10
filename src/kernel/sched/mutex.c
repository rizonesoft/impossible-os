/* ============================================================================
 * mutex.c -- Kernel mutex synchronization
 *
 * Blocking mutexes with owner tracking, wait queue, and optional
 * lock-ordering deadlock detection.
 *
 * When a thread calls mutex_lock() on an already-held mutex:
 *   1. The thread is added to the mutex's wait queue
 *   2. The thread's state is set to THREAD_BLOCKED
 *   3. yield() is called -- scheduler skips blocked threads
 *   4. When mutex_unlock() fires, the first waiter is woken
 *   5. The woken thread re-checks the lock and acquires it
 *
 * Deadlock detection (optional):
 *   - Each mutex can have a "lock order" ID
 *   - Acquiring order N after already holding order M (where M >= N) is flagged
 *   - Self-deadlock (locking what you already hold) always triggers a warning
 * ============================================================================ */

#include "kernel/sched/mutex.h"
#include "kernel/sched/irql.h"
#include "kernel/sched/task.h"
#include "kernel/atomic.h"
#include "kernel/printk.h"

/* Track the highest lock order held by the current task (simple detection) */
static uint32_t current_max_lock_order = 0;

void mutex_init(mutex_t *m, const char *name)
{
    m->guard = (spinlock_t)SPINLOCK_INIT;
    atomic_set(&m->locked, 0);
    m->owner_task   = 0;
    m->owner_thread = 0;
    m->lock_order   = 0;
    m->num_waiters  = 0;
    m->name         = name;
}

void mutex_init_ordered(mutex_t *m, const char *name, uint32_t order)
{
    mutex_init(m, name);
    m->lock_order = order;
}

/* Take the mutex (1), or join its queue blocked (0): the caller yields and
 * comes back. With the queue full the thread stays runnable and polls. */
static int mutex_take_or_wait(mutex_t *m, struct task *task, struct thread *thread)
{
    uint32_t tid = thread ? thread->id : 0;
    uint64_t rflags;

    spin_lock_irqsave(&m->guard, &rflags);
    if (atomic_cmpxchg(&m->locked, 0, 1) == 0) {
        m->owner_task   = task->pid;
        m->owner_thread = tid;
        spin_unlock_irqrestore(&m->guard, rflags);
        return 1;
    }
    if (thread) {
        /* Priority inheritance: the owner runs at least as urgently as the
         * thread that waits for it. */
        thread_boost_priority(m->owner_task, m->owner_thread, thread->priority);
        if (m->num_waiters < MUTEX_MAX_WAITERS) {
            m->waiter_tasks[m->num_waiters]   = task->pid;
            m->waiter_threads[m->num_waiters] = tid;
            m->num_waiters++;
            thread->state = THREAD_BLOCKED;
        }
    }
    spin_unlock_irqrestore(&m->guard, rflags);
    return 0;
}

void mutex_lock(mutex_t *m)
{
    ASSERT_IRQL_PASSIVE_OR_APC();

    struct task *cur_task = task_current();
    uint32_t my_task = cur_task->pid;
    struct thread *cur_thread = thread_current();
    uint32_t my_thread = cur_thread ? cur_thread->id : 0;

    /* --- Self-deadlock detection --- */
    if (atomic_read(&m->locked) && m->owner_task == my_task && m->owner_thread == my_thread) {
        printk("[DEADLOCK] mutex \"%s\": thread %u (task %u) already holds this lock!\n",
               m->name ? m->name : "?",
               (uint64_t)my_thread, (uint64_t)my_task);
        return;  /* avoid actual deadlock -- just warn and return */
    }

    /* --- Lock ordering check --- */
    if (m->lock_order > 0 && current_max_lock_order >= m->lock_order) {
        printk("[DEADLOCK] mutex \"%s\" (order %u): acquired after order %u -- "
               "potential deadlock!\n",
               m->name ? m->name : "?",
               (uint64_t)m->lock_order,
               (uint64_t)current_max_lock_order);
        /* Continue anyway -- it's a warning, not a hard stop */
    }

    while (!mutex_take_or_wait(m, cur_task, cur_thread)) {
        yield();

        /* Re-read cur_thread after waking up in case scheduler state changed */
        cur_task = task_current();
        cur_thread = thread_current();
    }

    /* Update lock ordering tracker */
    if (m->lock_order > current_max_lock_order)
        current_max_lock_order = m->lock_order;
}

void mutex_unlock(mutex_t *m)
{
    struct task *cur_task = task_current();
    uint32_t my_task = cur_task->pid;
    struct thread *cur_thread = thread_current();
    uint32_t my_thread = cur_thread ? cur_thread->id : 0;
    uint32_t i;

    int wake = 0;
    uint64_t rflags;

    spin_lock_irqsave(&m->guard, &rflags);
    if (!atomic_read(&m->locked)) {
        spin_unlock_irqrestore(&m->guard, rflags);
        printk("[MUTEX] unlock \"%s\": not locked!\n",
               m->name ? m->name : "?");
        return;
    }
    if (m->owner_task != my_task || m->owner_thread != my_thread) {
        uint32_t owner_task = m->owner_task, owner_thread = m->owner_thread;

        spin_unlock_irqrestore(&m->guard, rflags);
        printk("[MUTEX] unlock \"%s\": thread %u (task %u) is not the owner "
               "(owner: thread %u, task %u)!\n",
               m->name ? m->name : "?",
               (uint64_t)my_thread, (uint64_t)my_task,
               (uint64_t)owner_thread, (uint64_t)owner_task);
        return;
    }

    /* Restore owner's priority to base_priority (undo any PI boost). */
    thread_restore_priority(my_task, my_thread);

    /* Reset lock ordering (simplified -- only tracks one level) */
    if (m->lock_order > 0 && current_max_lock_order == m->lock_order)
        current_max_lock_order = 0;

    /* Wake the most urgent waiter. One that was terminated while it waited is
     * still queued: it is dropped, and the wake goes to the next. Every other
     * one is blocked (mutex_take_or_wait). */
    while (m->num_waiters > 0 && !wake) {
        uint32_t best_idx = 0;
        uint32_t best_prio = 0;

        for (i = 0; i < m->num_waiters; i++) {
            struct task *wt = task_get_by_pid(m->waiter_tasks[i]);
            if (wt && m->waiter_threads[i] < wt->num_threads) {
                uint32_t wp = wt->threads[m->waiter_threads[i]].priority;
                if (wp > best_prio) {
                    best_prio = wp;
                    best_idx  = i;
                }
            }
        }
        {
            struct task *wt = task_get_by_pid(m->waiter_tasks[best_idx]);
            uint32_t thread = m->waiter_threads[best_idx];

            if (wt && thread < wt->num_threads && wt->threads[thread].state == THREAD_BLOCKED) {
                task_wake_thread(wt, thread);
                wake = 1;
            }
        }
        for (i = best_idx + 1; i < m->num_waiters; i++) {
            m->waiter_tasks[i - 1]   = m->waiter_tasks[i];
            m->waiter_threads[i - 1] = m->waiter_threads[i];
        }
        m->num_waiters--;
    }

    /* Release the lock */
    m->owner_task   = 0;
    m->owner_thread = 0;
    atomic_set(&m->locked, 0);
    spin_unlock_irqrestore(&m->guard, rflags);
}

int mutex_trylock(mutex_t *m)
{
    struct task   *cur_task;
    struct thread *cur_thread;
    uint64_t rflags;

    spin_lock_irqsave(&m->guard, &rflags);
    /* Attempt CAS: if locked == 0, set to 1 and return success. */
    if (atomic_cmpxchg(&m->locked, 0, 1) != 0) {
        spin_unlock_irqrestore(&m->guard, rflags);
        return 0;  /* already locked -- CAS returned non-zero (current value) */
    }

    cur_task   = task_current();
    cur_thread = thread_current();

    m->owner_task   = cur_task->pid;
    m->owner_thread = cur_thread ? cur_thread->id : 0;
    spin_unlock_irqrestore(&m->guard, rflags);

    if (m->lock_order > current_max_lock_order)
        current_max_lock_order = m->lock_order;

    return 1;  /* success */
}

int mutex_is_locked(mutex_t *m)
{
    return atomic_read(&m->locked) ? 1 : 0;
}
