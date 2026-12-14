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
#include "kernel/sched/event.h"
#include "kernel/sched/semaphore.h"
#include "kernel/sched/irql.h"
#include "kernel/sched/task.h"
#include "kernel/sched/ktimer.h"
#include "kernel/ob/ob.h"
#include "kernel/timer.h"
#include "kernel/atomic.h"
#include "kernel/printk.h"

/* Track the highest lock order held by the current task (simple detection) */
static uint32_t current_max_lock_order = 0;

/* Lockless read-only readiness check for a WaitAll subscriber's OTHER objects:
 * returns 1 if every other subscribed object on sthr appears currently ready
 * (so this WaitAll transaction is eligible to win FIFO arbitration against
 * younger ordinary/WaitAny contenders), 0 if any other object is unsignaled. */
static int mutex_wait_all_others_ready(struct thread *sthr, struct task *st,
                                       const mutex_t *self_m)
{
    uint32_t i, n;
    struct sched_wait_sub *arr;

    if (!sthr || !st)
        return 0;
    arr = sthr->wait_subs;
    n = sthr->wait_sub_count;
    if (!arr || n == 0u)
        return 0;
    for (i = 0u; i < n; i++) {
        void *obj = arr[i].obj;
        uint8_t kind = arr[i].kind;
        if (!obj || kind == SCHED_WAIT_OBJ_NONE)
            continue;
        if (kind == SCHED_WAIT_OBJ_MUTEX) {
            const mutex_t *om = (const mutex_t *)obj;
            if (om == self_m)
                continue;
            if (atomic_read(&om->locked) &&
                !(om->owner_task == st->pid && om->owner_thread == sthr->id))
                return 0;
        } else if (kind == SCHED_WAIT_OBJ_EVENT) {
            const event_t *ev = (const event_t *)obj;
            if (!atomic_read(&ev->state))
                return 0;
        } else if (kind == SCHED_WAIT_OBJ_SEM) {
            const semaphore_t *s = (const semaphore_t *)obj;
            if (__atomic_load_n(&s->count, __ATOMIC_ACQUIRE) <= 0)
                return 0;
        }
    }
    return 1;
}

static void mutex_overflow_unlink_locked(mutex_t *m, struct thread *thr)
{
    if (!thr)
        return;
    if (m->overflow_head == thr)
        m->overflow_head = thr->wait_next;
    if (m->overflow_tail == thr)
        m->overflow_tail = thr->wait_prev;
    if (thr->wait_prev)
        thr->wait_prev->wait_next = thr->wait_next;
    if (thr->wait_next)
        thr->wait_next->wait_prev = thr->wait_prev;
    thr->wait_next = (struct thread *)0;
    thr->wait_prev = (struct thread *)0;
}

void mutex_detach_thread(mutex_t *m, struct thread *thr)
{
    uint64_t rflags, sf;
    uint32_t i;

    if (!m || !thr)
        return;

    /* Clear thr->mutex_blocked_on under thr->wait_subs_lock BEFORE releasing
     * the wait so concurrent PI traversals that pin bm->ob_owner_body under
     * thr->wait_subs_lock can never dereference a detached/freed mutex. */
    spin_lock_irqsave(&thr->wait_subs_lock, &sf);
    if (thr->mutex_blocked_on == m)
        thr->mutex_blocked_on = (mutex_t *)0;
    spin_unlock_irqrestore(&thr->wait_subs_lock, sf);

    spin_lock_irqsave(&m->guard, &rflags);
    if (thr->mutex_blocked_on == m)
        thr->mutex_blocked_on = (mutex_t *)0;
    mutex_overflow_unlink_locked(m, thr);
    for (i = 0; i < m->num_waiters; i++) {
        if (m->waiter_tasks[i] == thr->parent_task &&
            m->waiter_threads[i] == thr->id) {
            for (; i + 1 < m->num_waiters; i++) {
                m->waiter_tasks[i]   = m->waiter_tasks[i + 1];
                m->waiter_threads[i] = m->waiter_threads[i + 1];
            }
            m->num_waiters--;
            break;
        }
    }
    spin_unlock_irqrestore(&m->guard, rflags);
}

static void thread_held_mutex_add(struct thread *thr, mutex_t *m)
{
    if (!thr || !m)
        return;
    if (m->held_prev || thr->held_mutex_head == m)
        return;
    m->held_prev = (mutex_t *)0;
    m->held_next = thr->held_mutex_head;
    if (thr->held_mutex_head)
        thr->held_mutex_head->held_prev = m;
    thr->held_mutex_head = m;
}

static void thread_held_mutex_remove(struct thread *thr, mutex_t *m)
{
    if (!m)
        return;
    if (thr && thr->held_mutex_head == m)
        thr->held_mutex_head = m->held_next;
    if (m->held_prev)
        m->held_prev->held_next = m->held_next;
    if (m->held_next)
        m->held_next->held_prev = m->held_prev;
    m->held_next = (mutex_t *)0;
    m->held_prev = (mutex_t *)0;
}

void mutex_unlink_owner_on_delete(mutex_t *m)
{
    uint64_t rflags;
    if (!m)
        return;
    spin_lock_irqsave(&m->guard, &rflags);
    if (atomic_read(&m->locked)) {
        struct task *ot = task_get_by_pid(m->owner_task);
        struct thread *othr = (ot && m->owner_thread < ot->num_threads)
                                  ? &ot->threads[m->owner_thread]
                                  : (struct thread *)0;
        thread_held_mutex_remove(othr, m);
    } else {
        thread_held_mutex_remove((struct thread *)0, m);
    }
    spin_unlock_irqrestore(&m->guard, rflags);
}

void mutex_init(mutex_t *m, const char *name)
{
    m->guard = (spinlock_t)SPINLOCK_INIT;
    atomic_set(&m->locked, 0);
    m->owner_task     = 0;
    m->owner_thread   = 0;
    m->lock_order     = 0;
    m->num_waiters    = 0;
    m->overflow_head  = (struct thread *)0;
    m->overflow_tail  = (struct thread *)0;
    m->pi_active      = 0;
    m->pi_prio        = 0;
    m->multi_waiters  = (struct sched_wait_sub *)0;
    m->held_next      = (mutex_t *)0;
    m->held_prev      = (mutex_t *)0;
    m->ob_owner_body  = (void *)0;
    m->on_abandon     = (void (*)(void *))0;
    m->ready_since_ns = 1ULL;
    m->acquired_at_ns = 0ULL;
    m->pi_comp_next      = (mutex_t *)0;
    m->pi_in_comp        = 0;
    m->pi_ob_pinned      = 0;
    m->wait_all_reserved = (struct thread *)0;
    m->name              = name;
}

void mutex_sub_attach(mutex_t *m, struct sched_wait_sub *sub)
{
    uint64_t rflags;
    int need_pi = 0;
    if (!m || !sub)
        return;
    spin_lock_irqsave(&m->guard, &rflags);
    sub->obj  = m;
    sub->kind = SCHED_WAIT_OBJ_MUTEX;
    sub->prev = (struct sched_wait_sub *)0;
    sub->next = m->multi_waiters;
    if (m->multi_waiters)
        m->multi_waiters->prev = sub;
    m->multi_waiters = sub;
    if (atomic_read(&m->locked) && sub->thr)
        need_pi = 1;
    spin_unlock_irqrestore(&m->guard, rflags);
    if (need_pi)
        mutex_recompute_pi(m);
}

static void mutex_unlock_core_locked(mutex_t *m, uint32_t owner_task,
                                     uint32_t owner_tid, struct thread *owner_thr);

/* Return 1 if m is currently reserved for a live, subscribed, ready WaitAll
 * transaction belonging to a thread other than caller_thr. Clears stale or
 * unready reservations lazily under m->guard. */
static int mutex_reserved_for_other_locked(mutex_t *m, struct thread *caller_thr)
{
    struct thread *r = m->wait_all_reserved;
    struct task *rt;
    struct sched_wait_sub *sub;
    int subscribed = 0;

    if (!r || r == caller_thr)
        return 0;
    rt = task_get_by_pid(r->parent_task);
    if (!rt || rt->state == TASK_DEAD || r->id >= rt->num_threads ||
        __atomic_load_n(&r->state, __ATOMIC_ACQUIRE) == THREAD_DEAD ||
        __atomic_load_n(&r->wait_outcome, __ATOMIC_ACQUIRE) == THREAD_WAIT_TIMED_OUT) {
        m->wait_all_reserved = (struct thread *)0;
        return 0;
    }
    if (r->wait_deadline_ns != 0ULL && uptime_ns() >= r->wait_deadline_ns) {
        m->wait_all_reserved = (struct thread *)0;
        return 0;
    }
    for (sub = m->multi_waiters; sub; sub = sub->next) {
        if (sub->thr == r && !sub->is_wait_any) {
            subscribed = 1;
            break;
        }
    }
    if (!subscribed || !mutex_wait_all_others_ready(r, rt, m)) {
        m->wait_all_reserved = (struct thread *)0;
        return 0;
    }
    return 1;
}

void mutex_sub_detach(mutex_t *m, struct sched_wait_sub *sub)
{
    uint64_t rflags;
    int was_locked = 0;
    if (!m || !sub)
        return;
    spin_lock_irqsave(&m->guard, &rflags);
    if (m->multi_waiters == sub)
        m->multi_waiters = sub->next;
    if (sub->prev)
        sub->prev->next = sub->next;
    if (sub->next)
        sub->next->prev = sub->prev;
    sub->next = (struct sched_wait_sub *)0;
    sub->prev = (struct sched_wait_sub *)0;
    if (m->wait_all_reserved == sub->thr) {
        m->wait_all_reserved = (struct thread *)0;
        if (!atomic_read(&m->locked) &&
            (m->num_waiters > 0u || m->overflow_head != (struct thread *)0 ||
             m->multi_waiters != (struct sched_wait_sub *)0)) {
            /* Release the reservation and hand off to the next eligible waiter. */
            atomic_set(&m->locked, 1);
            mutex_unlock_core_locked(m, 0u, 0u, (struct thread *)0);
        }
    }
    was_locked = atomic_read(&m->locked) ? 1 : 0;
    spin_unlock_irqrestore(&m->guard, rflags);
    if (was_locked)
        mutex_recompute_pi(m);
}

void mutex_init_ordered(mutex_t *m, const char *name, uint32_t order)
{
    mutex_init(m, name);
    m->lock_order = order;
}

/* Whether the caller owns m, read under the guard. The owner is two words
 * (task, thread) cleared by unlock, so an unguarded reader preempted between
 * them can pair one owner's task with a cleared thread id and mistake a
 * sibling's hold for its own. */
static int mutex_owned_by_locked(const mutex_t *m, uint32_t task, uint32_t tid)
{
    return atomic_read(&m->locked) && m->owner_task == task && m->owner_thread == tid;
}

int mutex_held_by_current(mutex_t *m)
{
    struct thread *t = thread_current();
    uint64_t rflags;
    int held;

    spin_lock_irqsave(&m->guard, &rflags);
    held = mutex_owned_by_locked(m, task_current()->pid, t ? t->id : 0);
    spin_unlock_irqrestore(&m->guard, rflags);
    return held;
}

static void mutex_propagate_pi(mutex_t *start, mutex_t *origin, uint32_t max_hops);

/* Unified guarded ownership-installation path for every successful mutex
 * acquisition (blocking, timed retry, trylock, deadline-checked trylock).
 * Caller MUST hold m->guard and have verified m is unlocked. Applies any
 * active multi-object subscriber PI boost BEFORE m->guard is released so the
 * new owner cannot be preempted before receiving its donation. */
static void mutex_install_owner_locked(mutex_t *m, struct task *task,
                                       struct thread *thr)
{
    uint64_t now = uptime_ns();
    uint32_t tid = thr ? thr->id : 0u;
    struct sched_wait_sub *sub;
    uint8_t best = (uint8_t)SCHED_PRIO_LEVELS;

    atomic_set(&m->locked, 1);
    m->owner_task        = task->pid;
    m->owner_thread      = tid;
    m->ready_since_ns    = 0ULL;
    m->acquired_at_ns    = now ? now : 1ULL;
    m->wait_all_reserved = (struct thread *)0;
    thread_held_mutex_add(thr, m);

    for (sub = m->multi_waiters; sub; sub = sub->next) {
        if (sub->thr &&
            __atomic_load_n(&sub->thr->state, __ATOMIC_ACQUIRE) != THREAD_DEAD &&
            sub->thr->sched_prio < best)
            best = sub->thr->sched_prio;
    }
    if (best < (uint8_t)SCHED_PRIO_LEVELS) {
        if (thread_boost_sched_priority_local(m->owner_task, m->owner_thread, best)) {
            m->pi_active = 1;
            m->pi_prio   = best;
        }
    }
}

/* Take the mutex (1), join its queue blocked (0), or report that the caller
 * already holds it (-1). On 0 the caller yields and comes back; with the
 * queue full the thread stays runnable and polls. */
static int mutex_take_or_wait(mutex_t *m, struct task *task, struct thread *thread)
{
    uint32_t tid = thread ? thread->id : 0;
    uint64_t outer_flags = local_irq_save();
    uint64_t rflags;
    struct thread *pi_owner_thr = (struct thread *)0;

    spin_lock_irqsave(&m->guard, &rflags);
    if (mutex_owned_by_locked(m, task->pid, tid)) {
        spin_unlock_irqrestore(&m->guard, rflags);
        local_irq_restore(outer_flags);
        return -1;
    }
    if (!atomic_read(&m->locked) && !mutex_reserved_for_other_locked(m, thread)) {
        mutex_install_owner_locked(m, task, thread);
        spin_unlock_irqrestore(&m->guard, rflags);
        local_irq_restore(outer_flags);
        return 1;
    }
    if (thread) {
        /* Priority inheritance: register this mutex's single strongest waiter
         * donation using the local (non-propagating) helper while m->guard is
         * held, then propagate transitively after releasing m->guard so a
         * cyclic wait chain can never reenter m->guard. */
        uint8_t wprio = thread->sched_prio;
        int pi_changed = 0;
        if (!m->pi_active) {
            if (thread_boost_sched_priority_local(m->owner_task, m->owner_thread, wprio)) {
                m->pi_active = 1;
                m->pi_prio = wprio;
                pi_changed = 1;
            }
        } else if (wprio < m->pi_prio) {
            uint8_t old_prio = m->pi_prio;
            if (thread_boost_sched_priority_local(m->owner_task, m->owner_thread, wprio)) {
                thread_unboost_sched_priority_local(m->owner_task, m->owner_thread, old_prio);
                m->pi_prio = wprio;
                pi_changed = 1;
            }
        }
        if (pi_changed) {
            struct task *ot = task_get_by_pid(m->owner_task);
            if (ot && ot->state != TASK_DEAD && m->owner_thread < ot->num_threads)
                pi_owner_thr = &ot->threads[m->owner_thread];
        }
        {
            uint32_t i;
            if (thread->mutex_blocked_on != m)
                thread->wait_seq = sched_next_wait_seq();
            for (i = 0; i < m->num_waiters; i++) {
                if (m->waiter_tasks[i] == task->pid &&
                    m->waiter_threads[i] == tid)
                    break;
            }
            if (i == m->num_waiters && i < MUTEX_MAX_WAITERS && !m->overflow_head) {
                m->waiter_tasks[i]   = task->pid;
                m->waiter_threads[i] = tid;
                m->num_waiters++;
            } else if (i == m->num_waiters) {
                /* Intrusive FIFO overflow beyond 16 slots so waiter #17+
                 * still blocks instead of spin-yielding. */
                if (thread->mutex_blocked_on != m ||
                    (!thread->wait_prev && m->overflow_head != thread)) {
                    thread->wait_next = (struct thread *)0;
                    thread->wait_prev = m->overflow_tail;
                    if (m->overflow_tail)
                        m->overflow_tail->wait_next = thread;
                    else
                        m->overflow_head = thread;
                    m->overflow_tail = thread;
                }
            }
            thread->mutex_blocked_on = m;
            __atomic_store_n(&thread->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
        }
    }
    spin_unlock_irqrestore(&m->guard, rflags);
    if (pi_owner_thr)
        mutex_propagate_thread_pi(pi_owner_thr, 7u);
    local_irq_restore(outer_flags);
    return 0;
}

void mutex_lock(mutex_t *m)
{
    ASSERT_IRQL_PASSIVE_OR_APC();

    struct task *cur_task = task_current();
    uint32_t my_task = cur_task->pid;
    struct thread *cur_thread = thread_current();
    uint32_t my_thread = cur_thread ? cur_thread->id : 0;
    int r;

    /* --- Lock ordering check --- */
    if (m->lock_order > 0 && current_max_lock_order >= m->lock_order) {
        printk("[DEADLOCK] mutex \"%s\" (order %u): acquired after order %u -- "
               "potential deadlock!\n",
               m->name ? m->name : "?",
               (uint64_t)m->lock_order,
               (uint64_t)current_max_lock_order);
        /* Continue anyway -- it's a warning, not a hard stop */
    }

    /* Self-deadlock is detected under the guard, in the same step that would
     * take the mutex: warn and return rather than wait on ourselves. */
    if (cur_thread)
        __atomic_store_n(&cur_thread->mutex_handed_off, 0u, __ATOMIC_RELEASE);
    while ((r = mutex_take_or_wait(m, cur_task, cur_thread)) != 1) {
        if (r < 0) {
            printk("[DEADLOCK] mutex \"%s\": thread %u (task %u) already holds this lock!\n",
                   m->name ? m->name : "?",
                   (uint64_t)my_thread, (uint64_t)my_task);
            return;
        }
        yield();

        /* Re-read cur_thread after waking up in case scheduler state changed */
        cur_task = task_current();
        cur_thread = thread_current();
        if (cur_thread) {
            cur_thread->mutex_blocked_on = (mutex_t *)0;
            if (__atomic_exchange_n(&cur_thread->mutex_handed_off, 0u,
                                    __ATOMIC_ACQ_REL))
                break;
        }
    }

    if (cur_thread)
        cur_thread->mutex_blocked_on = (mutex_t *)0;

    /* Update lock ordering tracker */
    if (m->lock_order > current_max_lock_order)
        current_max_lock_order = m->lock_order;
}

/* Shared guarded release implementation used by both mutex_unlock() and
 * mutex_release_on_retire() so FIFO order, deadlines, PI, and multi-object
 * subscriber arbitration are always identical. Caller holds m->guard. */
static void mutex_unlock_core_locked(mutex_t *m, uint32_t owner_task,
                                     uint32_t owner_tid, struct thread *owner_thr)
{
    uint64_t now = uptime_ns();
    uint64_t oldest_sub_seq = ~0ULL;
    int handed_off = 0;
    uint32_t handoff_idx = 0;
    uint32_t new_owner_task = 0, new_owner_tid = 0;
    uint32_t i;
    struct sched_wait_sub *sub;

    thread_held_mutex_remove(owner_thr, m);

    if (m->pi_active) {
        uint8_t donated = m->pi_prio;
        m->pi_active = 0;
        m->pi_prio = 0;
        thread_unboost_sched_priority_local(owner_task, owner_tid, donated);
    }

    int retried_ordinary = 0;
    uint64_t oldest_ready_wait_all_seq = ~0ULL;
    struct sched_wait_sub *best_ready_wait_all = (struct sched_wait_sub *)0;
    uint64_t blocked_ord_seq = ~0ULL;

    /* Both eligible WaitAny subscribers and ready WaitAll subscribers (whose
     * other subscribed objects are currently ready) compete in FIFO sequence
     * order against ordinary/overflow mutex waiters. Unsatisfied WaitAll
     * subscribers never stall FIFO handoff to eligible WaitAny/ordinary waiters. */
    for (sub = m->multi_waiters; sub; sub = sub->next) {
        struct thread *sthr = sub->thr;
        struct task *st;
        if (!sthr)
            continue;
        st = task_get_by_pid(sthr->parent_task);
        if (!st || st->state == TASK_DEAD || sthr->id >= st->num_threads ||
            __atomic_load_n(&sthr->state, __ATOMIC_ACQUIRE) == THREAD_DEAD)
            continue;
        if (__atomic_load_n(&sthr->wait_outcome, __ATOMIC_ACQUIRE) == THREAD_WAIT_TIMED_OUT)
            continue;
        if (sthr->wait_deadline_ns != 0ULL && now >= sthr->wait_deadline_ns)
            continue;
        if (sub->is_wait_any) {
            if (__atomic_load_n(&sthr->wait_any_claimed, __ATOMIC_ACQUIRE) != 0u)
                continue;
            if (sub->wait_seq < oldest_sub_seq)
                oldest_sub_seq = sub->wait_seq;
        } else if (mutex_wait_all_others_ready(sthr, st, m)) {
            if (sub->wait_seq < oldest_ready_wait_all_seq) {
                oldest_ready_wait_all_seq = sub->wait_seq;
                best_ready_wait_all = sub;
            }
            if (sub->wait_seq < oldest_sub_seq)
                oldest_sub_seq = sub->wait_seq;
        }
    }

retry_ordinary_handoff:
    for (i = 0; i < m->num_waiters; i++) {
        struct task *wt = task_get_by_pid(m->waiter_tasks[i]);
        uint32_t wtid = m->waiter_threads[i];
        struct thread *wthr;
        uint8_t out;

        if (!wt || wt->state == TASK_DEAD || wtid >= wt->num_threads)
            continue;
        wthr = &wt->threads[wtid];
        if (wthr->mutex_blocked_on != m ||
            __atomic_load_n(&wthr->state, __ATOMIC_ACQUIRE) != THREAD_BLOCKED)
            continue;

        out = __atomic_load_n(&wthr->wait_outcome, __ATOMIC_ACQUIRE);
        if (out == THREAD_WAIT_PENDING) {
            if (wthr->wait_deadline_ns != 0ULL && now >= wthr->wait_deadline_ns) {
                uint8_t exp = THREAD_WAIT_PENDING;
                if (__atomic_compare_exchange_n(&wthr->wait_outcome, &exp,
                                                THREAD_WAIT_TIMED_OUT, 0,
                                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                    __atomic_store_n(&wthr->wait_timed_out, 1u, __ATOMIC_RELEASE);
                }
                wthr->mutex_blocked_on = (mutex_t *)0;
                task_wake_thread(wt, wtid);
                continue;
            }
            if (oldest_sub_seq < wthr->wait_seq) {
                if (wthr->wait_seq < blocked_ord_seq)
                    blocked_ord_seq = wthr->wait_seq;
                break;
            }
            {
                uint8_t exp = THREAD_WAIT_PENDING;
                if (__atomic_compare_exchange_n(&wthr->wait_outcome, &exp,
                                                THREAD_WAIT_SIGNALED, 0,
                                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                    wthr->mutex_blocked_on = (mutex_t *)0;
                    thread_held_mutex_add(wthr, m);
                    m->owner_task     = wt->pid;
                    m->owner_thread   = wtid;
                    m->acquired_at_ns = now ? now : 1ULL;
                    new_owner_task    = wt->pid;
                    new_owner_tid     = wtid;
                    handed_off        = 1;
                    handoff_idx       = i;
                    task_wake_thread(wt, wtid);
                    break;
                }
            }
            wthr->mutex_blocked_on = (mutex_t *)0;
            task_wake_thread(wt, wtid);
        } else if (out == THREAD_WAIT_TIMED_OUT) {
            wthr->mutex_blocked_on = (mutex_t *)0;
            task_wake_thread(wt, wtid);
        } else {
            if (oldest_sub_seq < wthr->wait_seq) {
                if (wthr->wait_seq < blocked_ord_seq)
                    blocked_ord_seq = wthr->wait_seq;
                break;
            }
            wthr->mutex_blocked_on = (mutex_t *)0;
            thread_held_mutex_add(wthr, m);
            __atomic_store_n(&wthr->mutex_handed_off, 1u, __ATOMIC_RELEASE);
            m->owner_task     = wt->pid;
            m->owner_thread   = wtid;
            m->acquired_at_ns = now ? now : 1ULL;
            new_owner_task    = wt->pid;
            new_owner_tid     = wtid;
            handed_off        = 1;
            handoff_idx       = i;
            task_wake_thread(wt, wtid);
            break;
        }
    }

    if (!handed_off && blocked_ord_seq == ~0ULL) {
        /* All inline slots were dead/expired/stale; clear them before scanning
         * the overflow FIFO so live overflow waiters participate in handoff
         * and contribute to blocked_ord_seq. */
        m->num_waiters = 0u;
        while (m->overflow_head) {
            struct thread *wthr = m->overflow_head;
            struct task *wt;
            uint8_t out;
            if (oldest_sub_seq < wthr->wait_seq) {
                if (wthr->wait_seq < blocked_ord_seq)
                    blocked_ord_seq = wthr->wait_seq;
                break;
            }
            mutex_overflow_unlink_locked(m, wthr);
            if (wthr->mutex_blocked_on != m ||
                __atomic_load_n(&wthr->state, __ATOMIC_ACQUIRE) != THREAD_BLOCKED)
                continue;
            wt = task_get_by_pid(wthr->parent_task);
            if (!wt || wt->state == TASK_DEAD || wthr->id >= wt->num_threads)
                continue;
            out = __atomic_load_n(&wthr->wait_outcome, __ATOMIC_ACQUIRE);
            if (out == THREAD_WAIT_PENDING) {
                if (wthr->wait_deadline_ns != 0ULL && now >= wthr->wait_deadline_ns) {
                    uint8_t exp = THREAD_WAIT_PENDING;
                    if (__atomic_compare_exchange_n(&wthr->wait_outcome, &exp,
                                                    THREAD_WAIT_TIMED_OUT, 0,
                                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                        __atomic_store_n(&wthr->wait_timed_out, 1u, __ATOMIC_RELEASE);
                    wthr->mutex_blocked_on = (mutex_t *)0;
                    task_wake_thread(wt, wthr->id);
                    continue;
                }
                {
                    uint8_t exp = THREAD_WAIT_PENDING;
                    if (!__atomic_compare_exchange_n(&wthr->wait_outcome, &exp,
                                                     THREAD_WAIT_SIGNALED, 0,
                                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                        wthr->mutex_blocked_on = (mutex_t *)0;
                        task_wake_thread(wt, wthr->id);
                        continue;
                    }
                }
            } else if (out == THREAD_WAIT_TIMED_OUT) {
                wthr->mutex_blocked_on = (mutex_t *)0;
                task_wake_thread(wt, wthr->id);
                continue;
            } else {
                __atomic_store_n(&wthr->mutex_handed_off, 1u, __ATOMIC_RELEASE);
            }
            wthr->mutex_blocked_on = (mutex_t *)0;
            thread_held_mutex_add(wthr, m);
            m->owner_task     = wt->pid;
            m->owner_thread   = wthr->id;
            m->acquired_at_ns = now ? now : 1ULL;
            new_owner_task    = wt->pid;
            new_owner_tid     = wthr->id;
            handed_off        = 1;
            handoff_idx       = MUTEX_MAX_WAITERS;
            task_wake_thread(wt, wthr->id);
            break;
        }
    }

    /* Direct handoff to the oldest claimable WaitAny subscriber that precedes
     * BOTH any competing ordinary/overflow waiter (blocked_ord_seq) AND any
     * ready WaitAll subscriber (oldest_ready_wait_all_seq). A younger WaitAny
     * subscriber can therefore never bypass an older ordinary waiter or ready
     * WaitAll after a concurrent claim loss. */
    while (!handed_off) {
        struct sched_wait_sub *cand = (struct sched_wait_sub *)0;
        uint64_t seq_cap = (blocked_ord_seq < oldest_ready_wait_all_seq)
                           ? blocked_ord_seq
                           : oldest_ready_wait_all_seq;
        uint64_t cand_seq = seq_cap;
        for (sub = m->multi_waiters; sub; sub = sub->next) {
            struct thread *sthr = sub->thr;
            struct task *st;
            if (!sthr || !sub->is_wait_any)
                continue;
            st = task_get_by_pid(sthr->parent_task);
            if (!st || st->state == TASK_DEAD || sthr->id >= st->num_threads ||
                __atomic_load_n(&sthr->state, __ATOMIC_ACQUIRE) == THREAD_DEAD)
                continue;
            if (__atomic_load_n(&sthr->wait_any_claimed, __ATOMIC_ACQUIRE) != 0u ||
                __atomic_load_n(&sthr->wait_outcome, __ATOMIC_ACQUIRE) == THREAD_WAIT_TIMED_OUT)
                continue;
            if (sthr->wait_deadline_ns != 0ULL && now >= sthr->wait_deadline_ns)
                continue;
            if (sub->wait_seq < cand_seq) {
                cand_seq = sub->wait_seq;
                cand = sub;
            }
        }
        if (!cand)
            break;
        {
            struct thread *sthr = cand->thr;
            struct task *st = task_get_by_pid(sthr->parent_task);
            uint8_t out = __atomic_load_n(&sthr->wait_outcome, __ATOMIC_ACQUIRE);
            uint8_t zero = 0u;
            if (out == THREAD_WAIT_TIMED_OUT ||
                !__atomic_compare_exchange_n(&sthr->wait_any_claimed, &zero, 1u, 0,
                                             __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                continue;
            if (out == THREAD_WAIT_PENDING) {
                uint8_t exp = THREAD_WAIT_PENDING;
                if (!__atomic_compare_exchange_n(&sthr->wait_outcome, &exp,
                                                 THREAD_WAIT_SIGNALED, 0,
                                                 __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                    __atomic_store_n(&sthr->wait_any_claimed, 0u, __ATOMIC_RELEASE);
                    continue;
                }
            }
            thread_held_mutex_add(sthr, m);
            m->owner_task     = st->pid;
            m->owner_thread   = sthr->id;
            m->acquired_at_ns = now ? now : 1ULL;
            new_owner_task    = st->pid;
            new_owner_tid     = sthr->id;
            handed_off        = 1;
            handoff_idx       = MUTEX_MAX_WAITERS;
            __atomic_store_n(&cand->handed_off, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&sthr->wait_notified, 1u, __ATOMIC_RELEASE);
            if (__atomic_load_n(&sthr->state, __ATOMIC_ACQUIRE) == THREAD_BLOCKED)
                task_wake_thread(st, sthr->id);
        }
    }

    /* If an older WaitAny subscriber lost a concurrent claim/timeout race and
     * the next oldest eligible contender is an ordinary/overflow waiter (ahead
     * of any ready WaitAll), retry ordinary/overflow FIFO handoff once. */
    if (!handed_off && !retried_ordinary &&
        blocked_ord_seq < oldest_ready_wait_all_seq &&
        (m->num_waiters > 0u || m->overflow_head != (struct thread *)0)) {
        retried_ordinary = 1;
        oldest_sub_seq = oldest_ready_wait_all_seq;
        blocked_ord_seq = ~0ULL;
        goto retry_ordinary_handoff;
    }

    if (handed_off) {
        uint32_t w = 0;
        uint8_t best = (uint8_t)SCHED_PRIO_LEVELS;
        struct thread *ot;
        for (i = 0; i < m->num_waiters; i++) {
            struct task *wt;
            uint32_t wtid;
            if (i == handoff_idx)
                continue;
            wt = task_get_by_pid(m->waiter_tasks[i]);
            wtid = m->waiter_threads[i];
            if (!wt || wt->state == TASK_DEAD || wtid >= wt->num_threads)
                continue;
            if (wt->threads[wtid].mutex_blocked_on == m &&
                __atomic_load_n(&wt->threads[wtid].state, __ATOMIC_ACQUIRE) == THREAD_BLOCKED) {
                m->waiter_tasks[w]   = m->waiter_tasks[i];
                m->waiter_threads[w] = wtid;
                w++;
                if (wt->threads[wtid].sched_prio < best)
                    best = wt->threads[wtid].sched_prio;
            }
        }
        m->num_waiters = w;
        for (ot = m->overflow_head; ot; ot = ot->wait_next) {
            if (ot->mutex_blocked_on == m &&
                __atomic_load_n(&ot->state, __ATOMIC_ACQUIRE) == THREAD_BLOCKED &&
                ot->sched_prio < best)
                best = ot->sched_prio;
        }
        for (sub = m->multi_waiters; sub; sub = sub->next) {
            if (sub->thr &&
                __atomic_load_n(&sub->thr->state, __ATOMIC_ACQUIRE) != THREAD_DEAD &&
                sub->thr->sched_prio < best)
                best = sub->thr->sched_prio;
        }
        if (best < (uint8_t)SCHED_PRIO_LEVELS) {
            if (thread_boost_sched_priority_local(new_owner_task, new_owner_tid, best)) {
                m->pi_active = 1;
                m->pi_prio   = best;
            }
        }
        return;
    }

    /* If an older ready WaitAll won FIFO arbitration, reserve the mutex for it
     * while keeping younger ordinary/overflow waiters queued (zero thundering
     * herd and zero starvation by younger high-priority contenders). */
    if (best_ready_wait_all && best_ready_wait_all->thr) {
        struct thread *sthr = best_ready_wait_all->thr;
        struct task *st = task_get_by_pid(sthr->parent_task);
        if (st && st->state != TASK_DEAD && sthr->id < st->num_threads &&
            __atomic_load_n(&sthr->state, __ATOMIC_ACQUIRE) != THREAD_DEAD) {
            m->owner_task        = 0;
            m->owner_thread      = 0;
            m->acquired_at_ns    = 0ULL;
            m->ready_since_ns    = now ? now : 1ULL;
            m->wait_all_reserved = sthr;
            atomic_set(&m->locked, 0);
            __atomic_store_n(&sthr->wait_notified, 1u, __ATOMIC_RELEASE);
            if (__atomic_load_n(&sthr->state, __ATOMIC_ACQUIRE) == THREAD_BLOCKED)
                task_wake_thread(st, sthr->id);
            return;
        }
    }

    for (i = 0; i < m->num_waiters; i++) {
        struct task *wt = task_get_by_pid(m->waiter_tasks[i]);
        uint32_t wtid = m->waiter_threads[i];
        if (!wt || wt->state == TASK_DEAD || wtid >= wt->num_threads)
            continue;
        if (wt->threads[wtid].mutex_blocked_on == m) {
            wt->threads[wtid].mutex_blocked_on = (mutex_t *)0;
            task_wake_thread(wt, wtid);
        }
    }
    m->num_waiters = 0;
    while (m->overflow_head) {
        struct thread *wthr = m->overflow_head;
        mutex_overflow_unlink_locked(m, wthr);
        if (wthr->mutex_blocked_on == m) {
            struct task *wt = task_get_by_pid(wthr->parent_task);
            wthr->mutex_blocked_on = (mutex_t *)0;
            if (wt && wt->state != TASK_DEAD && wthr->id < wt->num_threads)
                task_wake_thread(wt, wthr->id);
        }
    }

    m->owner_task     = 0;
    m->owner_thread   = 0;
    m->acquired_at_ns = 0ULL;
    m->ready_since_ns = now ? now : 1ULL;
    atomic_set(&m->locked, 0);

    for (sub = m->multi_waiters; sub; sub = sub->next) {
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

void mutex_unlock(mutex_t *m)
{
    struct task *cur_task = task_current();
    uint32_t my_task = cur_task->pid;
    struct thread *cur_thread = thread_current();
    uint32_t my_thread = cur_thread ? cur_thread->id : 0;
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

    if (m->lock_order > 0 && current_max_lock_order == m->lock_order)
        current_max_lock_order = 0;

    mutex_unlock_core_locked(m, my_task, my_thread, cur_thread);
    spin_unlock_irqrestore(&m->guard, rflags);
}

void mutex_release_on_retire(mutex_t *m, struct thread *thr)
{
    uint64_t rflags;
    if (!m || !thr)
        return;
    spin_lock_irqsave(&m->guard, &rflags);
    if (atomic_read(&m->locked) &&
        m->owner_task == thr->parent_task &&
        m->owner_thread == thr->id) {
        if (m->on_abandon)
            m->on_abandon(m->ob_owner_body);
        mutex_unlock_core_locked(m, thr->parent_task, thr->id, thr);
    } else {
        thread_held_mutex_remove(thr, m);
    }
    spin_unlock_irqrestore(&m->guard, rflags);
}

int mutex_lock_timeout(mutex_t *m, uint32_t timeout_ms)
{
    struct task *cur = task_current();
    struct thread *thr = thread_current();
    uint64_t deadline;
    int res = 0;

    ASSERT_IRQL_PASSIVE_OR_APC();

    if (mutex_trylock(m))
        return 1;
    if (timeout_ms == 0)
        return 0;

    deadline = uptime_ns() + (uint64_t)timeout_ms * 1000000ULL;
    if (!cur || !thr) {
        while (uptime_ns() < deadline) {
            if (mutex_trylock(m))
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
        uint64_t outer_flags = local_irq_save();
        uint64_t rflags;
        uint8_t out;
        int queued = 0;
        struct thread *pi_owner_thr = (struct thread *)0;

        spin_lock_irqsave(&m->guard, &rflags);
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
        } else if (mutex_owned_by_locked(m, cur->pid, thr->id)) {
            res = 0;
        } else if (!atomic_read(&m->locked) && !mutex_reserved_for_other_locked(m, thr)) {
            uint8_t exp = THREAD_WAIT_PENDING;
            if (__atomic_compare_exchange_n(&thr->wait_outcome, &exp,
                                            THREAD_WAIT_SIGNALED, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                mutex_install_owner_locked(m, cur, thr);
                res = 1;
            } else {
                res = (exp == THREAD_WAIT_SIGNALED) ? 1 : 0;
            }
        } else {
            uint8_t wprio = thr->sched_prio;
            int pi_changed = 0;
            uint32_t i;
            if (!m->pi_active) {
                if (thread_boost_sched_priority_local(m->owner_task, m->owner_thread, wprio)) {
                    m->pi_active = 1;
                    m->pi_prio   = wprio;
                    pi_changed   = 1;
                }
            } else if (wprio < m->pi_prio) {
                uint8_t old_prio = m->pi_prio;
                if (thread_boost_sched_priority_local(m->owner_task, m->owner_thread, wprio)) {
                    thread_unboost_sched_priority_local(m->owner_task, m->owner_thread, old_prio);
                    m->pi_prio = wprio;
                    pi_changed = 1;
                }
            }
            if (pi_changed) {
                struct task *ot = task_get_by_pid(m->owner_task);
                if (ot && ot->state != TASK_DEAD && m->owner_thread < ot->num_threads)
                    pi_owner_thr = &ot->threads[m->owner_thread];
            }
            if (thr->mutex_blocked_on != m)
                thr->wait_seq = sched_next_wait_seq();
            for (i = 0; i < m->num_waiters; i++) {
                if (m->waiter_tasks[i] == cur->pid &&
                    m->waiter_threads[i] == thr->id)
                    break;
            }
            if (i == m->num_waiters && m->num_waiters < MUTEX_MAX_WAITERS && !m->overflow_head) {
                m->waiter_tasks[m->num_waiters]   = cur->pid;
                m->waiter_threads[m->num_waiters] = thr->id;
                m->num_waiters++;
            } else if (i == m->num_waiters) {
                if (thr->mutex_blocked_on != m ||
                    (!thr->wait_prev && m->overflow_head != thr)) {
                    thr->wait_next = (struct thread *)0;
                    thr->wait_prev = m->overflow_tail;
                    if (m->overflow_tail)
                        m->overflow_tail->wait_next = thr;
                    else
                        m->overflow_head = thr;
                    m->overflow_tail = thr;
                }
            }
            thr->mutex_blocked_on = m;
            __atomic_store_n(&thr->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
            queued = 1;
        }
        spin_unlock_irqrestore(&m->guard, rflags);
        if (pi_owner_thr)
            mutex_propagate_thread_pi(pi_owner_thr, 7u);
        local_irq_restore(outer_flags);

        if (!queued)
            break;
        if (__atomic_load_n(&thr->wait_outcome, __ATOMIC_ACQUIRE) != THREAD_WAIT_PENDING) {
            task_wake_thread(cur, thr->id);
            continue;
        }
        yield();
    }

    sched_wait_timer_disarm(thr);
    mutex_detach_thread(m, thr);
    if (!res)
        mutex_recompute_pi(m);

    thr->wait_deadline_ns = 0ULL;
    __atomic_store_n(&thr->wait_outcome, THREAD_WAIT_NONE, __ATOMIC_RELEASE);
    __atomic_store_n(&thr->wait_timed_out, 0u, __ATOMIC_RELEASE);

    if (res && m->lock_order > current_max_lock_order)
        current_max_lock_order = m->lock_order;
    return res;
}

int mutex_trylock(mutex_t *m)
{
    struct task   *cur_task;
    struct thread *cur_thread;
    uint64_t rflags;

    spin_lock_irqsave(&m->guard, &rflags);
    cur_task   = task_current();
    cur_thread = thread_current();
    if (atomic_read(&m->locked) || mutex_reserved_for_other_locked(m, cur_thread)) {
        spin_unlock_irqrestore(&m->guard, rflags);
        return 0;
    }

    mutex_install_owner_locked(m, cur_task, cur_thread);
    spin_unlock_irqrestore(&m->guard, rflags);

    if (m->lock_order > current_max_lock_order)
        current_max_lock_order = m->lock_order;

    return 1;  /* success */
}

int mutex_is_ready_before_locked(const mutex_t *m, uint64_t deadline_ns)
{
    if (!m || atomic_read(&m->locked))
        return 0;
    if (deadline_ns == 0ULL)
        return 1;
    return (m->ready_since_ns != 0ULL && m->ready_since_ns < deadline_ns) ? 1 : 0;
}

void mutex_acquire_locked(mutex_t *m, struct task *task, struct thread *thr)
{
    if (!m || !task)
        return;
    mutex_install_owner_locked(m, task, thr);
    if (m->lock_order > current_max_lock_order)
        current_max_lock_order = m->lock_order;
}

int mutex_trylock_before(mutex_t *m, uint64_t deadline_ns)
{
    struct task   *cur_task;
    struct thread *cur_thread;
    uint64_t rflags;

    spin_lock_irqsave(&m->guard, &rflags);
    cur_task   = task_current();
    cur_thread = thread_current();
    if (!mutex_is_ready_before_locked(m, deadline_ns) ||
        mutex_reserved_for_other_locked(m, cur_thread)) {
        spin_unlock_irqrestore(&m->guard, rflags);
        return 0;
    }
    mutex_install_owner_locked(m, cur_task, cur_thread);
    spin_unlock_irqrestore(&m->guard, rflags);

    if (m->lock_order > current_max_lock_order)
        current_max_lock_order = m->lock_order;
    return 1;
}

int mutex_is_locked(mutex_t *m)
{
    return atomic_read(&m->locked) ? 1 : 0;
}

/* Two-phase iterative PI propagation over the FULL reachable mutex component,
 * serialized by s_pi_lock (spin_lock_irqsave) across BOTH phases so a sibling
 * can never preempt or cancel mid-strip, zero kernel stack is consumed by the
 * worklist, and component membership uses intrusive mutex_t::pi_comp_next
 * links (ZERO fixed mutex cap -- handles arbitrary multi-wait fanout):
 *   Phase 1 (Discover & Strip): collect EVERY reachable mutex from the start
 *     set into wl->comp_head (pinning each ob_owner_body under wait_subs_lock)
 *     and strip its pi_active donation so cyclic boosts never self-sustain.
 *   Phase 2 (Monotone Recompute): recompute every mutex in wl->comp_head and
 *     relax to fixpoint (each of the at most PI_WALK_SLOTS threads can strictly
 *     improve priority at most SCHED_PRIO_LEVELS times). */
#define PI_WALK_SLOTS       (TASK_MAX * THREAD_MAX)
#define PI_WALK_WORDS       ((PI_WALK_SLOTS + 63u) / 64u)
#define PI_WALK_MAX_ITERS   (PI_WALK_SLOTS * SCHED_PRIO_LEVELS)

struct pi_worklist {
    uint16_t queue[PI_WALK_SLOTS];
    uint8_t  last_prio[PI_WALK_SLOTS];
    uint64_t visited[PI_WALK_WORDS];
    uint64_t in_queue[PI_WALK_WORDS];
    mutex_t *comp_head;
    uint32_t head;
    uint32_t tail;
};

static spinlock_t        s_pi_lock = SPINLOCK_INIT;
static struct pi_worklist s_pi_wl;

static void pi_wl_init(struct pi_worklist *wl)
{
    uint32_t i;
    wl->head = 0u;
    wl->tail = 0u;
    wl->comp_head = (mutex_t *)0;
    for (i = 0; i < PI_WALK_WORDS; i++) {
        wl->visited[i]  = 0ULL;
        wl->in_queue[i] = 0ULL;
    }
    for (i = 0; i < PI_WALK_SLOTS; i++)
        wl->last_prio[i] = 0xFFu;
}

static void pi_wl_reset_visit(struct pi_worklist *wl)
{
    uint32_t i;
    wl->head = 0u;
    wl->tail = 0u;
    for (i = 0; i < PI_WALK_WORDS; i++) {
        wl->visited[i]  = 0ULL;
        wl->in_queue[i] = 0ULL;
    }
    for (i = 0; i < PI_WALK_SLOTS; i++)
        wl->last_prio[i] = 0xFFu;
}

static void pi_wl_release_comp(struct pi_worklist *wl)
{
    mutex_t *m = wl->comp_head;
    wl->comp_head = (mutex_t *)0;
    while (m) {
        mutex_t *next = m->pi_comp_next;
        void *pin_body = m->pi_ob_pinned ? m->ob_owner_body : (void *)0;
        m->pi_comp_next = (mutex_t *)0;
        m->pi_in_comp   = 0;
        m->pi_ob_pinned = 0;
        if (pin_body)
            ObDereferenceObject(pin_body);
        m = next;
    }
}

static void pi_wl_push_slot(struct pi_worklist *wl, uint32_t pid, uint32_t tid,
                            uint8_t eff_prio)
{
    uint32_t slot, w;
    uint64_t bit;

    if (pid >= TASK_MAX || tid >= THREAD_MAX)
        return;
    slot = pid * THREAD_MAX + tid;
    w = slot >> 6u;
    bit = 1ULL << (slot & 63u);

    if ((wl->visited[w] & bit) && wl->last_prio[slot] == eff_prio)
        return;
    wl->visited[w] |= bit;
    wl->last_prio[slot] = eff_prio;

    if (!(wl->in_queue[w] & bit)) {
        wl->in_queue[w] |= bit;
        wl->queue[wl->tail] = (uint16_t)slot;
        wl->tail = (wl->tail + 1u) % PI_WALK_SLOTS;
    }
}

/* Record mutex m (already pinned via body if body != NULL) in wl->comp_head
 * (intrusive list, zero fixed cap), strip any active PI donation so cycles
 * cannot self-sustain, and enqueue its owner for component discovery.
 * Transfers body's ref to wl if newly added, or drops body's ref if already
 * present or unlocked. */
static void pi_discover_and_strip_mutex(mutex_t *m, void *body,
                                        struct thread *source_thr,
                                        struct pi_worklist *wl)
{
    uint64_t rflags;
    uint32_t owner_pid = 0u, owner_tid = 0u;
    struct task *ot;
    struct thread *owner_thr = (struct thread *)0;
    uint8_t owner_eff = (uint8_t)SCHED_PRIO_LEVELS;

    if (!m || m->pi_in_comp) {
        if (body)
            ObDereferenceObject(body);
        return;
    }

    spin_lock_irqsave(&m->guard, &rflags);
    if (!atomic_read(&m->locked)) {
        spin_unlock_irqrestore(&m->guard, rflags);
        if (body)
            ObDereferenceObject(body);
        return;
    }
    owner_pid = m->owner_task;
    owner_tid = m->owner_thread;
    if (source_thr &&
        source_thr->parent_task == owner_pid && source_thr->id == owner_tid) {
        spin_unlock_irqrestore(&m->guard, rflags);
        if (body)
            ObDereferenceObject(body);
        return;
    }
    if (m->pi_active) {
        uint8_t old_prio = m->pi_prio;
        m->pi_active = 0;
        m->pi_prio = 0;
        thread_unboost_sched_priority_local(owner_pid, owner_tid, old_prio);
    }
    ot = task_get_by_pid(owner_pid);
    if (ot && ot->state != TASK_DEAD && owner_tid < ot->num_threads) {
        owner_thr = &ot->threads[owner_tid];
        owner_eff = owner_thr->sched_prio;
    }
    spin_unlock_irqrestore(&m->guard, rflags);

    m->pi_in_comp   = 1;
    m->pi_ob_pinned = body ? 1 : 0;
    m->pi_comp_next = wl->comp_head;
    wl->comp_head   = m;

    if (owner_thr && owner_thr != source_thr)
        pi_wl_push_slot(wl, owner_pid, owner_tid, owner_eff);
}

/* Safely capture thr->mutex_blocked_on and all thr->wait_subs[] mutexes under
 * thr->wait_subs_lock (pinning ob_owner_body BEFORE releasing the lock so
 * concurrent retirement can never free a mutant under our feet). */
static void pi_expand_thread_discover(struct thread *thr, struct pi_worklist *wl)
{
    uint64_t sf;
    mutex_t *bm = (mutex_t *)0;
    void *bm_body = (void *)0;
    uint32_t idx;

    if (!thr)
        return;

    spin_lock_irqsave(&thr->wait_subs_lock, &sf);
    bm = thr->mutex_blocked_on;
    if (bm) {
        bm_body = bm->ob_owner_body;
        if (bm_body && ObReferenceObjectSafe(bm_body) != 0) {
            bm = (mutex_t *)0;
            bm_body = (void *)0;
        }
    }
    spin_unlock_irqrestore(&thr->wait_subs_lock, sf);

    if (bm)
        pi_discover_and_strip_mutex(bm, bm_body, thr, wl);

    for (idx = 0; idx < 64u; idx++) {
        mutex_t *sm = (mutex_t *)0;
        void *body = (void *)0;
        int done = 0;

        spin_lock_irqsave(&thr->wait_subs_lock, &sf);
        if (!thr->wait_subs || idx >= thr->wait_sub_count) {
            done = 1;
        } else if (thr->wait_subs[idx].kind == SCHED_WAIT_OBJ_MUTEX &&
                   thr->wait_subs[idx].obj) {
            sm = (mutex_t *)thr->wait_subs[idx].obj;
            body = sm->ob_owner_body;
            if (body && ObReferenceObjectSafe(body) != 0) {
                sm = (mutex_t *)0;
                body = (void *)0;
            }
        }
        spin_unlock_irqrestore(&thr->wait_subs_lock, sf);

        if (done)
            break;
        if (sm)
            pi_discover_and_strip_mutex(sm, body, thr, wl);
    }
}

/* Recompute PI on a single mutex cur and enqueue its owner onto wl if its
 * owner's effective priority changed or has not been expanded yet. */
static void pi_recompute_one_mutex(mutex_t *cur, struct thread *source_thr,
                                   struct pi_worklist *wl)
{
    uint64_t rflags;
    uint32_t i, write_idx = 0;
    uint8_t best = (uint8_t)SCHED_PRIO_LEVELS;
    uint32_t owner_pid = 0u, owner_tid = 0u;
    struct task *ot;
    struct thread *owner_thr = (struct thread *)0;
    uint8_t owner_eff = (uint8_t)SCHED_PRIO_LEVELS;

    if (!cur)
        return;

    spin_lock_irqsave(&cur->guard, &rflags);
    if (!atomic_read(&cur->locked)) {
        spin_unlock_irqrestore(&cur->guard, rflags);
        return;
    }
    owner_pid = cur->owner_task;
    owner_tid = cur->owner_thread;

    if (source_thr &&
        source_thr->parent_task == owner_pid && source_thr->id == owner_tid) {
        spin_unlock_irqrestore(&cur->guard, rflags);
        return;
    }

    for (i = 0; i < cur->num_waiters; i++) {
        struct task *wt = task_get_by_pid(cur->waiter_tasks[i]);
        uint32_t wtid = cur->waiter_threads[i];
        if (!wt || wt->state == TASK_DEAD || wtid >= wt->num_threads)
            continue;
        {
            struct thread *wthr = &wt->threads[wtid];
            if (__atomic_load_n(&wthr->state, __ATOMIC_ACQUIRE) == THREAD_BLOCKED &&
                wthr->mutex_blocked_on == cur) {
                cur->waiter_tasks[write_idx]   = cur->waiter_tasks[i];
                cur->waiter_threads[write_idx] = cur->waiter_threads[i];
                write_idx++;
                if (wthr->sched_prio < best)
                    best = wthr->sched_prio;
            }
        }
    }
    cur->num_waiters = write_idx;
    {
        struct thread *ot_w = cur->overflow_head;
        while (ot_w) {
            struct thread *next = ot_w->wait_next;
            if (__atomic_load_n(&ot_w->state, __ATOMIC_ACQUIRE) == THREAD_BLOCKED &&
                ot_w->mutex_blocked_on == cur) {
                if (ot_w->sched_prio < best)
                    best = ot_w->sched_prio;
            } else {
                mutex_overflow_unlink_locked(cur, ot_w);
            }
            ot_w = next;
        }
    }
    {
        struct sched_wait_sub *sub;
        for (sub = cur->multi_waiters; sub; sub = sub->next) {
            if (sub->thr &&
                !(sub->thr->parent_task == owner_pid && sub->thr->id == owner_tid) &&
                __atomic_load_n(&sub->thr->state, __ATOMIC_ACQUIRE) != THREAD_DEAD &&
                sub->thr->sched_prio < best)
                best = sub->thr->sched_prio;
        }
    }

    if (best < SCHED_PRIO_LEVELS) {
        if (!cur->pi_active) {
            if (thread_boost_sched_priority_local(owner_pid, owner_tid, best)) {
                cur->pi_active = 1;
                cur->pi_prio = best;
            }
        } else if (best != cur->pi_prio) {
            uint8_t old_prio = cur->pi_prio;
            if (thread_boost_sched_priority_local(owner_pid, owner_tid, best)) {
                thread_unboost_sched_priority_local(owner_pid, owner_tid, old_prio);
                cur->pi_prio = best;
            }
        }
    } else if (cur->pi_active) {
        uint8_t old_prio = cur->pi_prio;
        cur->pi_active = 0;
        cur->pi_prio = 0;
        thread_unboost_sched_priority_local(owner_pid, owner_tid, old_prio);
    }

    ot = task_get_by_pid(owner_pid);
    if (ot && ot->state != TASK_DEAD && owner_tid < ot->num_threads) {
        owner_thr = &ot->threads[owner_tid];
        owner_eff = owner_thr->sched_prio;
    }
    spin_unlock_irqrestore(&cur->guard, rflags);

    if (owner_thr && owner_thr != source_thr)
        pi_wl_push_slot(wl, owner_pid, owner_tid, owner_eff);
}

static void pi_worklist_recompute_all(struct pi_worklist *wl)
{
    uint32_t iters = 0u;
    mutex_t *cm;

    /* Phase 1b: finish discovering & stripping all reachable mutexes. */
    while (wl->head != wl->tail && iters < PI_WALK_MAX_ITERS) {
        uint32_t slot = wl->queue[wl->head];
        uint32_t w = slot >> 6u;
        uint64_t bit = 1ULL << (slot & 63u);
        uint32_t pid = slot / THREAD_MAX;
        uint32_t tid = slot % THREAD_MAX;
        struct task *t;

        wl->head = (wl->head + 1u) % PI_WALK_SLOTS;
        wl->in_queue[w] &= ~bit;
        iters++;

        t = task_get_by_pid(pid);
        if (!t || t->state == TASK_DEAD || tid >= t->num_threads)
            continue;
        if (__atomic_load_n(&t->threads[tid].state, __ATOMIC_ACQUIRE) == THREAD_DEAD)
            continue;
        pi_expand_thread_discover(&t->threads[tid], wl);
    }

    /* Phase 2: monotone recompute from base + external donations to fixpoint. */
    pi_wl_reset_visit(wl);
    for (cm = wl->comp_head; cm; cm = cm->pi_comp_next)
        pi_recompute_one_mutex(cm, (struct thread *)0, wl);

    iters = 0u;
    while (wl->head != wl->tail && iters < PI_WALK_MAX_ITERS) {
        uint32_t slot = wl->queue[wl->head];
        uint32_t w = slot >> 6u;
        uint64_t bit = 1ULL << (slot & 63u);
        uint32_t pid = slot / THREAD_MAX;
        uint32_t tid = slot % THREAD_MAX;
        struct task *t;
        struct thread *thr;
        uint64_t sf;
        mutex_t *bm = (mutex_t *)0;
        void *bm_body = (void *)0;
        uint32_t idx;

        wl->head = (wl->head + 1u) % PI_WALK_SLOTS;
        wl->in_queue[w] &= ~bit;
        iters++;

        t = task_get_by_pid(pid);
        if (!t || t->state == TASK_DEAD || tid >= t->num_threads)
            continue;
        thr = &t->threads[tid];
        if (__atomic_load_n(&thr->state, __ATOMIC_ACQUIRE) == THREAD_DEAD)
            continue;

        spin_lock_irqsave(&thr->wait_subs_lock, &sf);
        bm = thr->mutex_blocked_on;
        if (bm) {
            bm_body = bm->ob_owner_body;
            if (bm_body && ObReferenceObjectSafe(bm_body) != 0) {
                bm = (mutex_t *)0;
                bm_body = (void *)0;
            }
        }
        spin_unlock_irqrestore(&thr->wait_subs_lock, sf);

        if (bm) {
            pi_recompute_one_mutex(bm, thr, wl);
            if (bm_body)
                ObDereferenceObject(bm_body);
        }

        for (idx = 0; idx < 64u; idx++) {
            mutex_t *sm = (mutex_t *)0;
            void *body = (void *)0;
            int done = 0;

            spin_lock_irqsave(&thr->wait_subs_lock, &sf);
            if (!thr->wait_subs || idx >= thr->wait_sub_count) {
                done = 1;
            } else if (thr->wait_subs[idx].kind == SCHED_WAIT_OBJ_MUTEX &&
                       thr->wait_subs[idx].obj) {
                sm = (mutex_t *)thr->wait_subs[idx].obj;
                body = sm->ob_owner_body;
                if (body && ObReferenceObjectSafe(body) != 0) {
                    sm = (mutex_t *)0;
                    body = (void *)0;
                }
            }
            spin_unlock_irqrestore(&thr->wait_subs_lock, sf);

            if (done)
                break;
            if (sm) {
                pi_recompute_one_mutex(sm, thr, wl);
                if (body)
                    ObDereferenceObject(body);
            }
        }
    }

    pi_wl_release_comp(wl);
}

static void mutex_propagate_pi(mutex_t *start, mutex_t *origin, uint32_t max_hops)
{
    uint64_t pi_irq;
    void *body = (void *)0;
    (void)origin;
    (void)max_hops;
    if (!start)
        return;
    spin_lock_irqsave(&s_pi_lock, &pi_irq);
    body = start->ob_owner_body;
    if (body && ObReferenceObjectSafe(body) != 0) {
        spin_unlock_irqrestore(&s_pi_lock, pi_irq);
        return;
    }
    pi_wl_init(&s_pi_wl);
    pi_discover_and_strip_mutex(start, body, (struct thread *)0, &s_pi_wl);
    pi_worklist_recompute_all(&s_pi_wl);
    spin_unlock_irqrestore(&s_pi_lock, pi_irq);
}

void mutex_propagate_thread_pi(struct thread *thr, uint32_t max_depth)
{
    uint64_t pi_irq;
    (void)max_depth;
    if (!thr)
        return;
    spin_lock_irqsave(&s_pi_lock, &pi_irq);
    pi_wl_init(&s_pi_wl);
    /* Expand thr directly first (handles both canonical task threads and
     * standalone test-fixture threads), then drain the full component. */
    pi_expand_thread_discover(thr, &s_pi_wl);
    pi_worklist_recompute_all(&s_pi_wl);
    spin_unlock_irqrestore(&s_pi_lock, pi_irq);
}

void mutex_recompute_pi_depth(mutex_t *m, uint32_t depth)
{
    (void)depth;
    if (!m)
        return;
    mutex_propagate_pi(m, (mutex_t *)0, 0u);
}

void mutex_recompute_pi(mutex_t *m)
{
    mutex_recompute_pi_depth(m, 0u);
}
