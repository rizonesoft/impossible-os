/* ============================================================================
 * sched.c -- 40-level O(1) priority run-queue scheduler
 *
 * Implements per-CPU 40-level intrusive FIFO run queues with a 64-bit occupancy
 * bitmap and O(1) bit-scan-forward (bsf) dequeue.
 * ============================================================================ */

#include "kernel/sched/sched.h"
#include "kernel/sched/task.h"
#include "kernel/sched/ktimer.h"
#include "kernel/sched/event.h"
#include "kernel/sched/semaphore.h"
#include "kernel/mm/heap.h"    /* kmalloc/kfree overflow past 16-slot sub pool */
#include "kernel/ob/ob.h"
#include "kernel/ob/ob_file.h"
#include "kernel/ob/ob_event.h"
#include "kernel/acpi.h"       /* MAX_CPUS */
#include "kernel/klog.h"

extern void nt_io_buf_put_pub(void *b, uint32_t n);

/* Per-CPU run queues, each guarded by its own IRQ-safe spinlock. */
static run_queue_t g_run_queues[MAX_CPUS];

/* Strictly decreasing mapping from NT priority (0..31, higher = more urgent)
 * to scheduler priority (0..39, 0 = highest, 39 = idle). Every distinct NT
 * priority maps to a distinct scheduler level so no two NT levels collapse
 * into a FIFO tie.
 * Anchor points:
 *   THREAD_PRIO_REALTIME (31) -> 0  (SCHED_PRIO_HIGHEST)
 *   NT 26                     -> 5  (SCHED_PRIO_KERNEL)
 *   THREAD_PRIO_HIGH     (24) -> 7
 *   THREAD_PRIO_NORMAL   (16) -> 20 (SCHED_PRIO_USER)
 *   THREAD_PRIO_LOW      (8)  -> 30
 *   THREAD_PRIO_IDLE     (0)  -> 39 (SCHED_PRIO_IDLE) */
static const uint8_t s_nt_to_sched[32] = {
    39, 38, 36, 35, 34, 33, 32, 31,   /* NT  0..7  */
    30, 29, 27, 26, 25, 23, 22, 21,   /* NT  8..15 */
    20, 19, 18, 17, 15, 13, 11,  9,   /* NT 16..23 */
     7,  6,  5,  4,  3,  2,  1,  0    /* NT 24..31 */
};

/* Monotonic compatibility mapping from scheduler priority (0..39, 0 = highest)
 * back to NT priority (0..31, higher = more urgent). Every anchor in
 * s_nt_to_sched round-trips identically: sched_prio_from_nt(sched_prio_to_nt(p)) == p
 * for p in {0, 5, 7, 20, 30, 39}. */
static const uint8_t s_sched_to_nt[SCHED_PRIO_LEVELS] = {
    31, 30, 29, 28, 27, 26, 25, 24,   /* sched  0..7  */
    23, 23, 22, 22, 21, 21, 20, 20,   /* sched  8..15 */
    19, 19, 18, 17, 16, 15, 14, 13,   /* sched 16..23 */
    12, 12, 11, 10,  9,  9,  8,  7,   /* sched 24..31 */
     6,  5,  4,  3,  2,  1,  1,  0    /* sched 32..39 */
};

_Static_assert(sizeof(s_nt_to_sched) == 32u, "NT priority table must cover 0..31");
_Static_assert(sizeof(s_sched_to_nt) == SCHED_PRIO_LEVELS,
               "scheduler-to-NT table must cover all 40 levels");

uint8_t sched_prio_from_nt(uint32_t nt_prio)
{
    if (nt_prio > THREAD_PRIO_REALTIME)
        nt_prio = THREAD_PRIO_REALTIME;
    return s_nt_to_sched[nt_prio];
}

uint32_t sched_prio_to_nt(uint8_t sched_prio)
{
    if (sched_prio >= SCHED_PRIO_LEVELS)
        sched_prio = (uint8_t)SCHED_PRIO_LOWEST;
    return (uint32_t)s_sched_to_nt[sched_prio];
}

/* ---- Internal locked run-queue operations ------------------------------- */

static int rq_enqueue_locked(run_queue_t *rq, struct thread *thr)
{
    uint8_t prio;
    uint32_t st;
    sched_prio_queue_t *q;

    if (!rq || !thr)
        return 0;
    if (thr->rq_queued)
        return 0;

    st = __atomic_load_n(&thr->state, __ATOMIC_ACQUIRE);
    if (st == THREAD_DEAD || st == THREAD_FREE)
        return 0;

    prio = thr->sched_prio;
    if (prio >= SCHED_PRIO_LEVELS)
        return 0;

    q = &rq->queues[prio];
    thr->rq_next = (struct thread *)0;
    thr->rq_prev = q->tail;

    if (q->tail)
        q->tail->rq_next = thr;
    else
        q->head = thr;
    q->tail = thr;

    q->count++;
    rq->count++;
    rq->bitmap |= (1ULL << prio);

    thr->rq_prio = prio;
    __atomic_store_n(&thr->rq_cpu, rq->cpu_id, __ATOMIC_RELEASE);
    __atomic_store_n(&thr->rq_owner, rq, __ATOMIC_RELEASE);
    __atomic_store_n(&thr->rq_queued, 1u, __ATOMIC_RELEASE);
    return 1;
}

static int rq_unlink_locked(run_queue_t *rq, struct thread *thr)
{
    uint8_t prio;
    sched_prio_queue_t *q;

    if (!rq || !thr)
        return 0;
    if (!thr->rq_queued || thr->rq_owner != rq)
        return 0;

    prio = thr->rq_prio;
    if (prio >= SCHED_PRIO_LEVELS)
        return 0;

    q = &rq->queues[prio];
    if (thr->rq_prev)
        thr->rq_prev->rq_next = thr->rq_next;
    else if (q->head == thr)
        q->head = thr->rq_next;
    else
        return 0;

    if (thr->rq_next)
        thr->rq_next->rq_prev = thr->rq_prev;
    else if (q->tail == thr)
        q->tail = thr->rq_prev;

    thr->rq_next = (struct thread *)0;
    thr->rq_prev = (struct thread *)0;
    __atomic_store_n(&thr->rq_owner, (run_queue_t *)0, __ATOMIC_RELEASE);
    __atomic_store_n(&thr->rq_queued, 0u, __ATOMIC_RELEASE);

    if (q->count > 0)
        q->count--;
    if (rq->count > 0)
        rq->count--;
    if (q->count == 0)
        rq->bitmap &= ~(1ULL << prio);

    return 1;
}

static struct thread *rq_dequeue_locked(run_queue_t *rq)
{
    uint32_t prio;
    sched_prio_queue_t *q;
    struct thread *thr;

    if (!rq || rq->bitmap == 0)
        return (struct thread *)0;

    /* bsf: lowest set bit index = highest priority non-empty level (O(1)). */
    prio = (uint32_t)__builtin_ctzll(rq->bitmap);
    if (prio >= SCHED_PRIO_LEVELS) {
        rq->bitmap &= ((1ULL << SCHED_PRIO_LEVELS) - 1ULL);
        return (struct thread *)0;
    }

    q = &rq->queues[prio];
    thr = q->head;
    if (!thr) {
        rq->bitmap &= ~(1ULL << prio);
        return (struct thread *)0;
    }

    q->head = thr->rq_next;
    if (q->head)
        q->head->rq_prev = (struct thread *)0;
    else
        q->tail = (struct thread *)0;

    thr->rq_next = (struct thread *)0;
    thr->rq_prev = (struct thread *)0;
    __atomic_store_n(&thr->rq_owner, (run_queue_t *)0, __ATOMIC_RELEASE);
    __atomic_store_n(&thr->rq_queued, 0u, __ATOMIC_RELEASE);

    if (q->count > 0)
        q->count--;
    if (rq->count > 0)
        rq->count--;
    if (q->count == 0)
        rq->bitmap &= ~(1ULL << prio);

    return thr;
}

/* ---- Initialization and accessors --------------------------------------- */

void rq_init(run_queue_t *rq, uint32_t cpu_id)
{
    uint32_t i;

    if (!rq)
        return;

    rq->lock.flag = 0;
    rq->bitmap = 0;
    rq->count = 0;
    rq->cpu_id = cpu_id;
    for (i = 0; i < SCHED_PRIO_LEVELS; i++) {
        rq->queues[i].head = (struct thread *)0;
        rq->queues[i].tail = (struct thread *)0;
        rq->queues[i].count = 0;
    }
}

void sched_init(void)
{
    uint32_t cpu;

    for (cpu = 0; cpu < MAX_CPUS; cpu++)
        rq_init(&g_run_queues[cpu], cpu);

    klog(LOG_INFO, "sched",
         "[SCHED] priority queues active: 40 levels, O(1) bitmap dispatch");
}

run_queue_t *sched_rq_for_cpu(uint32_t cpu_id)
{
    if (cpu_id >= MAX_CPUS)
        return (run_queue_t *)0;
    return &g_run_queues[cpu_id];
}

run_queue_t *sched_rq_dispatch_target(void)
{
    /* BSP (CPU 0) is the sole active dispatcher while APs park in ap_entry().
     * Cross-CPU wakeups enqueue onto CPU 0's run queue under its IRQ-safe
     * spinlock so no runnable thread is stranded on a parked AP queue. */
    return &g_run_queues[0];
}

uint64_t sched_rq_bitmap_snapshot(void)
{
    run_queue_t *rq = sched_rq_dispatch_target();
    uint64_t flags, bm;

    spin_lock_irqsave(&rq->lock, &flags);
    bm = rq->bitmap;
    spin_unlock_irqrestore(&rq->lock, flags);
    return bm;
}

/* ---- Public O(1) run-queue primitives ----------------------------------- */

int rq_enqueue(run_queue_t *rq, struct thread *thr)
{
    uint64_t flags;
    int added;

    if (!rq || !thr)
        return 0;

    spin_lock_irqsave(&rq->lock, &flags);
    added = rq_enqueue_locked(rq, thr);
    spin_unlock_irqrestore(&rq->lock, flags);
    return added;
}

struct thread *rq_dequeue(run_queue_t *rq)
{
    uint64_t flags;
    struct thread *thr;

    if (!rq)
        return (struct thread *)0;

    spin_lock_irqsave(&rq->lock, &flags);
    thr = rq_dequeue_locked(rq);
    spin_unlock_irqrestore(&rq->lock, flags);
    return thr;
}

int rq_remove(run_queue_t *rq, struct thread *thr)
{
    uint64_t flags;
    int removed;

    if (!rq || !thr)
        return 0;

    spin_lock_irqsave(&rq->lock, &flags);
    removed = rq_unlink_locked(rq, thr);
    spin_unlock_irqrestore(&rq->lock, flags);
    return removed;
}

int rq_requeue_priority_on(run_queue_t *rq, struct thread *thr, uint8_t new_prio)
{
    uint64_t flags;
    int rc = 0;

    if (!rq || !thr || new_prio >= SCHED_PRIO_LEVELS)
        return -1;

    spin_lock_irqsave(&rq->lock, &flags);
    if (thr->rq_queued) {
        if (thr->rq_owner != rq) {
            /* Thread belongs to a different queue instance: refuse without
             * mutating sched_prio so the actual owner's invariant stays intact. */
            rc = -1;
        } else if (thr->rq_prio != new_prio) {
            rq_unlink_locked(rq, thr);
            thr->sched_prio = new_prio;
            rq_enqueue_locked(rq, thr);
        } else {
            thr->sched_prio = new_prio;
        }
    } else {
        thr->sched_prio = new_prio;
    }
    spin_unlock_irqrestore(&rq->lock, flags);
    return rc;
}

int rq_requeue_priority(struct thread *thr, uint8_t new_prio)
{
    run_queue_t *rq;

    if (!thr || new_prio >= SCHED_PRIO_LEVELS)
        return -1;

    rq = __atomic_load_n(&thr->rq_owner, __ATOMIC_ACQUIRE);
    if (!rq)
        rq = sched_rq_dispatch_target();
    return rq_requeue_priority_on(rq, thr, new_prio);
}

/* ---- Scheduler lifecycle helpers ---------------------------------------- */

static int sched_owner_is_runnable(const struct task *owner)
{
    uint32_t tst;

    if (!owner)
        return 0;
    tst = __atomic_load_n(&owner->state, __ATOMIC_ACQUIRE);
    return (tst == TASK_READY || tst == TASK_RUNNING);
}

int sched_enqueue_thread(struct thread *thr)
{
    struct task *owner;
    run_queue_t *rq;
    uint64_t flags;
    int added = 0;

    if (!thr || thr->id == SCHED_IDLE_TID)
        return 0;

    owner = task_get_by_pid(thr->parent_task);
    if (!owner)
        return 0;

    rq = sched_rq_dispatch_target();
    spin_lock_irqsave(&rq->lock, &flags);
    if (sched_owner_is_runnable(owner) &&
        __atomic_load_n(&thr->state, __ATOMIC_ACQUIRE) == THREAD_READY) {
        added = rq_enqueue_locked(rq, thr);
    }
    spin_unlock_irqrestore(&rq->lock, flags);
    return added;
}

int sched_dequeue_if_queued(struct thread *thr)
{
    run_queue_t *rq;
    uint64_t flags;
    int removed = 0;

    if (!thr)
        return 0;

    rq = __atomic_load_n(&thr->rq_owner, __ATOMIC_ACQUIRE);
    if (!rq)
        rq = sched_rq_dispatch_target();

    spin_lock_irqsave(&rq->lock, &flags);
    if (thr->rq_queued && thr->rq_owner == rq)
        removed = rq_unlink_locked(rq, thr);
    spin_unlock_irqrestore(&rq->lock, flags);
    return removed;
}

int sched_remove_if_not_runnable(struct thread *thr)
{
    run_queue_t *rq;
    uint64_t flags;
    uint32_t st;
    int removed = 0;

    if (!thr)
        return 0;

    rq = __atomic_load_n(&thr->rq_owner, __ATOMIC_ACQUIRE);
    if (!rq)
        rq = sched_rq_dispatch_target();

    spin_lock_irqsave(&rq->lock, &flags);
    st = __atomic_load_n(&thr->state, __ATOMIC_ACQUIRE);
    if (st != THREAD_READY && st != THREAD_RUNNING &&
        thr->rq_queued && thr->rq_owner == rq) {
        removed = rq_unlink_locked(rq, thr);
    }
    spin_unlock_irqrestore(&rq->lock, flags);
    return removed;
}

static int sched_thread_is_runnable(const struct task *t, const struct thread *thr)
{
    uint32_t thst;

    if (!t || !thr || thr->id == SCHED_IDLE_TID)
        return 0;
    /* Keep a thread inside a non-cancellable kernel region (cancel_disable > 0,
     * e.g. synchronous ObpFreeHandle) runnable even after TASK_DEAD is published
     * so it finishes its last close and retires cleanly on thread_cancel_enable. */
    if (!sched_owner_is_runnable(t) &&
        __atomic_load_n(&thr->cancel_disable, __ATOMIC_ACQUIRE) == 0u)
        return 0;
    thst = __atomic_load_n(&thr->state, __ATOMIC_ACQUIRE);
    return (thst == THREAD_READY || thst == THREAD_RUNNING);
}

struct thread *sched_pick_next_thread(struct task *prev_task,
                                      struct thread *prev_thr)
{
    run_queue_t *rq = sched_rq_dispatch_target();
    struct thread *cand = (struct thread *)0;
    uint64_t flags;

    spin_lock_irqsave(&rq->lock, &flags);

    /* If prev is a real runnable thread, place it at the tail of its priority
     * queue (idempotent if already queued by an early wake). Popping the head
     * of the highest non-empty level then yields strict priority preemption
     * and exact FIFO round-robin among equal-priority peers in O(1). */
    if (sched_thread_is_runnable(prev_task, prev_thr) && !prev_thr->rq_queued)
        rq_enqueue_locked(rq, prev_thr);

    while (rq->bitmap != 0) {
        struct thread *t_cand = rq_dequeue_locked(rq);
        struct task *owner;

        if (!t_cand)
            break;
        owner = task_get_by_pid(t_cand->parent_task);
        if (sched_thread_is_runnable(owner, t_cand)) {
            cand = t_cand;
            break;
        }
    }

    spin_unlock_irqrestore(&rq->lock, flags);
    return cand ? cand : sched_idle_thread();
}

void sched_task_wake_ready(struct task *t)
{
    uint32_t ti, n;

    if (!sched_owner_is_runnable(t))
        return;

    n = __atomic_load_n(&t->num_threads, __ATOMIC_ACQUIRE);
    if (n > THREAD_MAX)
        n = THREAD_MAX;

    for (ti = 0; ti < n; ti++) {
        if (__atomic_load_n(&t->threads[ti].state, __ATOMIC_ACQUIRE) == THREAD_READY)
            sched_enqueue_thread(&t->threads[ti]);
    }
}

void sched_task_wait_suspend_all(struct task *t)
{
    run_queue_t *rq;
    uint64_t flags;
    uint32_t ti, n;

    if (!t)
        return;

    /* Publish TASK_WAITING and unlink every queued sibling under one rq->lock
     * critical section so dispatch never observes stale entries for this task. */
    rq = sched_rq_dispatch_target();
    spin_lock_irqsave(&rq->lock, &flags);
    __atomic_store_n(&t->state, TASK_WAITING, __ATOMIC_RELEASE);
    n = __atomic_load_n(&t->num_threads, __ATOMIC_ACQUIRE);
    if (n > THREAD_MAX)
        n = THREAD_MAX;
    for (ti = 0; ti < n; ti++) {
        struct thread *thr = &t->threads[ti];
        if (thr->rq_queued && thr->rq_owner == rq)
            rq_unlink_locked(rq, thr);
    }
    spin_unlock_irqrestore(&rq->lock, flags);
}

int sched_task_wait_if_alive(struct task *waiter, struct task *child)
{
    run_queue_t *rq;
    uint64_t flags;
    uint32_t ti, n;
    int waiting = 0;

    if (!waiter || !child)
        return 0;

    rq = sched_rq_dispatch_target();
    spin_lock_irqsave(&rq->lock, &flags);
    if (__atomic_load_n(&child->state, __ATOMIC_ACQUIRE) != TASK_DEAD) {
        waiter->wait_pid = (int32_t)child->pid;
        __atomic_store_n(&waiter->state, TASK_WAITING, __ATOMIC_RELEASE);
        n = __atomic_load_n(&waiter->num_threads, __ATOMIC_ACQUIRE);
        if (n > THREAD_MAX)
            n = THREAD_MAX;
        for (ti = 0; ti < n; ti++) {
            struct thread *thr = &waiter->threads[ti];
            if (thr->rq_queued && thr->rq_owner == rq)
                rq_unlink_locked(rq, thr);
        }
        waiting = 1;
    }
    spin_unlock_irqrestore(&rq->lock, flags);
    return waiting;
}

#define SCHED_WAIT_SUB_POOL_SLOTS 16u
#define SCHED_WAIT_SUB_MAX_OBJS   64u

struct sched_wait_sub_slot {
    volatile uint32_t     in_use;
    struct thread        *owner;
    uint32_t              count;
    struct sched_wait_sub subs[SCHED_WAIT_SUB_MAX_OBJS];
};

static volatile uint64_t s_sched_wait_seq = 0ULL;

uint64_t sched_next_wait_seq(void)
{
    return __atomic_add_fetch(&s_sched_wait_seq, 1ULL, __ATOMIC_ACQ_REL);
}

static struct sched_wait_sub_slot s_wait_sub_pool[SCHED_WAIT_SUB_POOL_SLOTS];

struct sched_wait_sub *sched_wait_sub_acquire(struct thread *thr, uint32_t count)
{
    uint32_t i, j;
    struct sched_wait_sub *subs;
    uint64_t seq;

    if (!thr || count == 0u || count > SCHED_WAIT_SUB_MAX_OBJS)
        return (struct sched_wait_sub *)0;

    {
        uint64_t acq_irq = local_irq_save();
        seq = sched_next_wait_seq();
        for (i = 0; i < SCHED_WAIT_SUB_POOL_SLOTS; i++) {
            uint32_t expected = 0u;
            if (__atomic_compare_exchange_n(&s_wait_sub_pool[i].in_use, &expected, 1u,
                                            0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                s_wait_sub_pool[i].owner = thr;
                s_wait_sub_pool[i].count = count;
                subs = s_wait_sub_pool[i].subs;
                for (j = 0; j < count; j++) {
                    subs[j].next = (struct sched_wait_sub *)0;
                    subs[j].prev = (struct sched_wait_sub *)0;
                    subs[j].thr  = thr;
                    subs[j].obj  = (void *)0;
                    subs[j].kind = SCHED_WAIT_OBJ_NONE;
                    subs[j].wait_seq = seq;
                }
                {
                    uint64_t sf;
                    spin_lock_irqsave(&thr->wait_subs_lock, &sf);
                    thr->wait_subs_heap = 0u;
                    thr->wait_subs = subs;
                    __atomic_store_n(&thr->wait_sub_count, count, __ATOMIC_RELEASE);
                    spin_unlock_irqrestore(&thr->wait_subs_lock, sf);
                }
                local_irq_restore(acq_irq);
                return subs;
            }
        }

        /* Overflow past 16 static slots: allocate up to 64*32 = 2048 B (<= 4 KB)
         * from the kernel heap while IRQs stay masked through thr->wait_subs
         * publication so cancellation can never leak the allocation. */
        subs = (struct sched_wait_sub *)kmalloc((size_t)count * sizeof(*subs));
        if (!subs) {
            local_irq_restore(acq_irq);
            return (struct sched_wait_sub *)0;
        }
        for (j = 0; j < count; j++) {
            subs[j].next = (struct sched_wait_sub *)0;
            subs[j].prev = (struct sched_wait_sub *)0;
            subs[j].thr  = thr;
            subs[j].obj  = (void *)0;
            subs[j].kind = SCHED_WAIT_OBJ_NONE;
            subs[j].wait_seq = seq;
        }
        {
            uint64_t sf;
            spin_lock_irqsave(&thr->wait_subs_lock, &sf);
            thr->wait_subs_heap = 1u;
            thr->wait_subs = subs;
            __atomic_store_n(&thr->wait_sub_count, count, __ATOMIC_RELEASE);
            spin_unlock_irqrestore(&thr->wait_subs_lock, sf);
        }
        local_irq_restore(acq_irq);
        return subs;
    }
}

void sched_wait_sub_detach_all(struct thread *thr)
{
    struct sched_wait_sub *subs = (struct sched_wait_sub *)0;
    uint32_t i;
    uint8_t is_heap = 0u;
    uint64_t outer_irq, sf;

    if (!thr)
        return;

    /* Mask local interrupts across the entire unlink + slot-claim protocol so
     * a timer tick cannot preempt mid-detach and let retirement free backing
     * storage or drop wait_pinned_objs while an object still holds a sub. */
    outer_irq = local_irq_save();

    for (i = 0; i < SCHED_WAIT_SUB_MAX_OBJS; i++) {
        void *obj = (void *)0;
        uint8_t kind = SCHED_WAIT_OBJ_NONE;
        struct sched_wait_sub *entry = (struct sched_wait_sub *)0;

        spin_lock_irqsave(&thr->wait_subs_lock, &sf);
        if (!thr->wait_subs || i >= thr->wait_sub_count) {
            spin_unlock_irqrestore(&thr->wait_subs_lock, sf);
            break;
        }
        entry = &thr->wait_subs[i];
        obj   = entry->obj;
        kind  = entry->kind;
        spin_unlock_irqrestore(&thr->wait_subs_lock, sf);

        if (!obj || kind == SCHED_WAIT_OBJ_NONE)
            continue;
        if (kind == SCHED_WAIT_OBJ_EVENT)
            event_sub_detach((event_t *)obj, entry);
        else if (kind == SCHED_WAIT_OBJ_MUTEX)
            mutex_sub_detach((mutex_t *)obj, entry);
        else if (kind == SCHED_WAIT_OBJ_SEM)
            sem_sub_detach((semaphore_t *)obj, entry);

        spin_lock_irqsave(&thr->wait_subs_lock, &sf);
        if (thr->wait_subs && i < thr->wait_sub_count && &thr->wait_subs[i] == entry) {
            entry->obj  = (void *)0;
            entry->kind = SCHED_WAIT_OBJ_NONE;
        }
        spin_unlock_irqrestore(&thr->wait_subs_lock, sf);
    }

    /* All entries unlinked: atomically claim and release the backing slot. */
    spin_lock_irqsave(&thr->wait_subs_lock, &sf);
    subs = thr->wait_subs;
    is_heap = thr->wait_subs_heap;
    thr->wait_subs = (struct sched_wait_sub *)0;
    thr->wait_sub_count = 0u;
    thr->wait_subs_heap = 0u;
    spin_unlock_irqrestore(&thr->wait_subs_lock, sf);

    if (subs && !is_heap) {
        for (i = 0; i < SCHED_WAIT_SUB_POOL_SLOTS; i++) {
            if (s_wait_sub_pool[i].subs == subs) {
                s_wait_sub_pool[i].owner = (struct thread *)0;
                s_wait_sub_pool[i].count = 0u;
                __atomic_store_n(&s_wait_sub_pool[i].in_use, 0u, __ATOMIC_RELEASE);
                break;
            }
        }
    }

    if (subs && is_heap)
        kfree(subs);

    local_irq_restore(outer_irq);
}

void sched_wait_timeout_dpc(KDPC *dpc, void *ctx, void *arg1, void *arg2)
{
    struct thread *thr = (struct thread *)ctx;
    struct task *t;
    uint8_t expected = THREAD_WAIT_PENDING;
    (void)dpc;
    (void)arg1;
    (void)arg2;

    if (!thr)
        return;

    /* Ignore stale DPCs from a prior wait generation so a queued callback
     * draining after a previous wait finished can never time out a new wait. */
    if (__atomic_load_n(&thr->wait_gen, __ATOMIC_ACQUIRE) !=
        __atomic_load_n(&thr->wait_dpc_gen, __ATOMIC_ACQUIRE))
        return;

    /* Atomically resolve PENDING -> TIMED_OUT. If a signal already won
     * (THREAD_WAIT_SIGNALED) before the deadline, this CAS fails and leaves
     * the pre-deadline signal outcome intact even under delayed dispatch. */
    if (__atomic_compare_exchange_n(&thr->wait_outcome, &expected,
                                    THREAD_WAIT_TIMED_OUT, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&thr->wait_timed_out, 1u, __ATOMIC_RELEASE);
    }

    t = task_get_by_pid(thr->parent_task);
    if (t && thr->id < t->num_threads &&
        __atomic_load_n(&thr->state, __ATOMIC_ACQUIRE) == THREAD_BLOCKED)
        task_wake_thread(t, thr->id);
}

void sched_wait_timer_arm(struct thread *thr, uint64_t deadline_ns)
{
    uint32_t gen;

    if (!thr)
        return;

    /* Cancel any prior timer only if still active (avoiding a redundant
     * timer-lock acquisition when already disarmed), unlink any queued DPC,
     * and initialize wait_dpc only once. */
    if (thr->wait_timer.active)
        KeCancelTimer(&thr->wait_timer);
    if (thr->wait_dpc_inited) {
        (void)KeRemoveQueueDpc(&thr->wait_dpc);
    } else {
        KeInitializeDpc(&thr->wait_dpc, sched_wait_timeout_dpc, thr);
        thr->wait_dpc_inited = 1u;
    }

    gen = __atomic_add_fetch(&thr->wait_gen, 1u, __ATOMIC_ACQ_REL);
    __atomic_store_n(&thr->wait_dpc_gen, gen, __ATOMIC_RELEASE);
    KeSetTimerNs(&thr->wait_timer, deadline_ns, &thr->wait_dpc);
}

void sched_wait_timer_disarm(struct thread *thr)
{
    if (!thr)
        return;

    /* Advance wait_gen first so an in-flight DPC on another CPU immediately
     * observes a generation mismatch, then cancel both timer and queued DPC. */
    (void)__atomic_add_fetch(&thr->wait_gen, 1u, __ATOMIC_ACQ_REL);
    KeCancelTimer(&thr->wait_timer);
    if (thr->wait_dpc_inited)
        (void)KeRemoveQueueDpc(&thr->wait_dpc);
}

static void sched_thread_release_pins(struct thread *thr)
{
    uint32_t npins, i;
    if (!thr)
        return;
    npins = __atomic_exchange_n(&thr->wait_pinned_count, 0u, __ATOMIC_ACQ_REL);
    if (npins > 64u)
        npins = 64u;
    for (i = 0; i < npins; i++) {
        void *obj = thr->wait_pinned_objs[i];
        thr->wait_pinned_objs[i] = (void *)0;
        if (obj)
            ObDereferenceObject(obj);
    }
}

static void sched_thread_cleanup_wait_state(struct thread *thr)
{
    struct event *ev;
    struct semaphore *sem;

    if (!thr)
        return;

    sched_wait_timer_disarm(thr);
    thr->wait_deadline_ns = 0ULL;
    __atomic_store_n(&thr->wait_outcome, THREAD_WAIT_NONE, __ATOMIC_RELEASE);
    __atomic_store_n(&thr->wait_timed_out, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&thr->wait_notified, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&thr->mutex_handed_off, 0u, __ATOMIC_RELEASE);
    ev = thr->event_blocked_on;
    if (ev)
        event_detach_thread(ev, thr);
    sem = thr->sem_blocked_on;
    if (sem)
        sem_detach_thread(sem, thr);
    /* Release every mutex owned by (or directly handed off to) this retiring
     * thread BEFORE releasing wait_pinned_objs so waiters are never stranded. */
    while (thr->held_mutex_head) {
        mutex_t *hm = thr->held_mutex_head;
        mutex_release_on_retire(hm, thr);
        if (thr->held_mutex_head == hm)
            break;
    }
    sched_wait_sub_detach_all(thr);
    task_abort_create_txn(thr);
    {
        void *io_ev = __atomic_exchange_n(&thr->nt_io_comp_event,
                                          (void *)0, __ATOMIC_ACQ_REL);
        if (io_ev) {
            event_set(&((EVENT_OBJECT *)io_ev)->event);
            ObDereferenceObject(io_ev);
        }
    }
    {
        void *io_fo = __atomic_exchange_n(&thr->nt_io_pinned_file,
                                          (void *)0, __ATOMIC_ACQ_REL);
        if (io_fo) {
            ob_file_io_end((FILE_OBJECT *)io_fo);
            ObDereferenceObject(io_fo);
        }
    }
    {
        void *io_buf = __atomic_exchange_n(&thr->nt_io_buf,
                                           (void *)0, __ATOMIC_ACQ_REL);
        uint32_t io_len = thr->nt_io_buf_len;
        thr->nt_io_buf_len = 0u;
        if (io_buf)
            nt_io_buf_put_pub(io_buf, io_len);
    }
}

void thread_cancel_disable(void)
{
    uint64_t pf = local_irq_save();
    struct thread *thr = thread_current();
    if (thr)
        __atomic_add_fetch(&thr->cancel_disable, 1u, __ATOMIC_ACQ_REL);
    local_irq_restore(pf);
}

void thread_cancel_enable(void)
{
    uint64_t pf = local_irq_save();
    struct thread *thr = thread_current();
    if (!thr) {
        local_irq_restore(pf);
        return;
    }
    if (thr->cancel_disable > 0u &&
        __atomic_sub_fetch(&thr->cancel_disable, 1u, __ATOMIC_ACQ_REL) == 0u) {
        if (__atomic_load_n(&thr->cancel_pending, __ATOMIC_ACQUIRE) != 0u) {
            int32_t code = thr->cancel_exit_code;
            struct task *cur = task_current();
            __atomic_store_n(&thr->cancel_pending, 0u, __ATOMIC_RELEASE);
            local_irq_restore(pf);
            if (cur && thr->id == 0u && cur->pid != 0u)
                task_exit_from_fault(code);
            thread_exit(code); /* non-returning */
        }
        if (thr->held_mutex_head == (mutex_t *)0 &&
            __atomic_load_n(&thr->suspend_count, __ATOMIC_ACQUIRE) > 0u) {
            uint64_t af;
            int park = 0;
            spin_lock_irqsave(&thr->apc_lock, &af);
            if (thr->suspend_count > 0u &&
                thr->held_mutex_head == (mutex_t *)0 &&
                (thr->state == THREAD_READY || thr->state == THREAD_RUNNING)) {
                thr->suspended_while_blocked = 0;
                thr->state = THREAD_BLOCKED;
                park = 1;
            }
            spin_unlock_irqrestore(&thr->apc_lock, af);
            local_irq_restore(pf);
            if (park) {
                sched_remove_if_not_runnable(thr);
                yield();
            }
            return;
        }
    }
    local_irq_restore(pf);
}

void sched_task_retire_all(struct task *t)
{
    run_queue_t *rq;
    uint64_t flags;
    uint32_t ti, n;
    mutex_t *waits[THREAD_MAX];
    uint32_t n_waits = 0;
    struct thread *self_thr = thread_current();
    uint8_t deferred[THREAD_MAX];

    if (!t)
        return;

    /* Publish TASK_DEAD, unlink every cancellable queued sibling, and record
     * mutex waits under rq->lock; siblings currently inside a non-cancellable
     * region (cancel_disable > 0, e.g. synchronous ObpFreeHandle) are marked
     * cancel_pending=1 so they finish their last close and retire themselves
     * on thread_cancel_enable(). */
    rq = sched_rq_dispatch_target();
    spin_lock_irqsave(&rq->lock, &flags);
    __atomic_store_n(&t->state, TASK_DEAD, __ATOMIC_RELEASE);
    n = __atomic_load_n(&t->num_threads, __ATOMIC_ACQUIRE);
    if (n > THREAD_MAX)
        n = THREAD_MAX;
    for (ti = 0; ti < n; ti++) {
        struct thread *thr = &t->threads[ti];
        deferred[ti] = 0;
        if (thr != self_thr &&
            __atomic_load_n(&thr->cancel_disable, __ATOMIC_ACQUIRE) > 0u) {
            thr->cancel_exit_code = t->exit_status;
            __atomic_store_n(&thr->cancel_pending, 1u, __ATOMIC_RELEASE);
            deferred[ti] = 1;
            continue;
        }
        if (thr->rq_queued && thr->rq_owner == rq)
            rq_unlink_locked(rq, thr);
        if (thr->mutex_blocked_on && n_waits < THREAD_MAX) {
            waits[n_waits++] = thr->mutex_blocked_on;
        }
    }
    spin_unlock_irqrestore(&rq->lock, flags);

    for (ti = 0; ti < n; ti++) {
        struct thread *thr = &t->threads[ti];
        if (deferred[ti])
            continue;
        if (thr->mutex_blocked_on)
            mutex_detach_thread(thr->mutex_blocked_on, thr);
        sched_thread_cleanup_wait_state(thr);
    }
    for (ti = 0; ti < n_waits; ti++)
        mutex_recompute_pi(waits[ti]);
    for (ti = 0; ti < n; ti++)
        sched_thread_release_pins(&t->threads[ti]);
}

void sched_thread_retire(struct thread *thr)
{
    mutex_t *wait_m;

    if (!thr)
        return;

    wait_m = thr->mutex_blocked_on;
    __atomic_store_n(&thr->state, THREAD_DEAD, __ATOMIC_RELEASE);
    sched_dequeue_if_queued(thr);
    sched_thread_cleanup_wait_state(thr);
    if (wait_m) {
        mutex_detach_thread(wait_m, thr);
        mutex_recompute_pi(wait_m);
    }
    sched_thread_release_pins(thr);
}

/* ---- Priority control (all mutations synchronized under rq->lock) -------- */

static uint8_t sched_effective_prio_locked(const struct thread *thr)
{
    uint8_t base = thr->sched_base_prio;
    uint8_t p;

    if (base >= SCHED_PRIO_LEVELS)
        base = (uint8_t)SCHED_PRIO_LOWEST;
    for (p = 0; p < base; p++) {
        if (thr->sched_pi_counts[p] > 0)
            return p;
    }
    return base;
}

static void sched_apply_effective_locked(run_queue_t *rq, struct thread *thr,
                                         uint8_t eff)
{
    if (thr->rq_queued && thr->rq_owner == rq && thr->rq_prio != eff) {
        rq_unlink_locked(rq, thr);
        thr->sched_prio = eff;
        rq_enqueue_locked(rq, thr);
    } else {
        thr->sched_prio = eff;
    }
    thr->priority = (eff == thr->sched_base_prio)
                        ? thr->base_priority
                        : sched_prio_to_nt(eff);
}

static int sched_thread_live_locked(const struct task *t, const struct thread *thr)
{
    uint32_t st;

    if (!t || !thr)
        return 0;
    if (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == TASK_DEAD)
        return 0;
    st = __atomic_load_n(&thr->state, __ATOMIC_ACQUIRE);
    return (st != THREAD_DEAD && st != THREAD_FREE);
}

int sched_set_thread_priority(uint32_t task_pid, uint32_t thread_id, uint32_t prio)
{
    struct task *t;
    struct thread *thr;
    run_queue_t *rq;
    uint64_t flags;
    int rc = -1;

    mutex_t *wait_m = (mutex_t *)0;

    if (prio >= SCHED_PRIO_LEVELS)
        return -1;

    t = task_get_by_pid(task_pid);
    if (!t || thread_id >= t->num_threads)
        return -1;

    thr = &t->threads[thread_id];
    rq = __atomic_load_n(&thr->rq_owner, __ATOMIC_ACQUIRE);
    if (!rq)
        rq = sched_rq_dispatch_target();

    {
        uint64_t outer_flags = local_irq_save();
        spin_lock_irqsave(&rq->lock, &flags);
        if (sched_thread_live_locked(t, thr)) {
            uint8_t eff;
            thr->sched_base_prio = (uint8_t)prio;
            thr->base_priority   = sched_prio_to_nt((uint8_t)prio);
            eff = sched_effective_prio_locked(thr);
            sched_apply_effective_locked(rq, thr, eff);
            wait_m = thr->mutex_blocked_on;
            rc = 0;
        }
        spin_unlock_irqrestore(&rq->lock, flags);
        if (rc == 0) {
            (void)wait_m;
            mutex_propagate_thread_pi(thr, 8u);
        }
        local_irq_restore(outer_flags);
    }
    return rc;
}

int sched_set_thread_nt_priority(uint32_t task_pid, uint32_t thread_id,
                                 uint32_t nt_prio)
{
    struct task *t;
    struct thread *thr;
    run_queue_t *rq;
    uint64_t flags;
    mutex_t *wait_m = (mutex_t *)0;
    int rc = -1;

    if (nt_prio > THREAD_PRIO_REALTIME)
        return -1;

    t = task_get_by_pid(task_pid);
    if (!t || thread_id >= t->num_threads)
        return -1;

    thr = &t->threads[thread_id];
    rq = __atomic_load_n(&thr->rq_owner, __ATOMIC_ACQUIRE);
    if (!rq)
        rq = sched_rq_dispatch_target();

    {
        uint64_t outer_flags = local_irq_save();
        spin_lock_irqsave(&rq->lock, &flags);
        if (sched_thread_live_locked(t, thr)) {
            uint8_t eff;
            thr->base_priority   = nt_prio;
            thr->sched_base_prio = sched_prio_from_nt(nt_prio);
            eff = sched_effective_prio_locked(thr);
            sched_apply_effective_locked(rq, thr, eff);
            wait_m = thr->mutex_blocked_on;
            rc = 0;
        }
        spin_unlock_irqrestore(&rq->lock, flags);
        if (rc == 0) {
            (void)wait_m;
            mutex_propagate_thread_pi(thr, 8u);
        }
        local_irq_restore(outer_flags);
    }
    return rc;
}

static int thread_boost_sched_priority_impl(uint32_t task_pid, uint32_t thread_id,
                                            uint8_t new_sched_prio, int propagate)
{
    struct task *t;
    struct thread *thr;
    run_queue_t *rq;
    uint64_t flags;
    mutex_t *wait_m = (mutex_t *)0;
    int eff_changed = 0;
    int registered = 0;

    if (new_sched_prio >= SCHED_PRIO_LEVELS)
        return 0;

    t = task_get_by_pid(task_pid);
    if (!t || thread_id >= t->num_threads)
        return 0;

    thr = &t->threads[thread_id];
    rq = __atomic_load_n(&thr->rq_owner, __ATOMIC_ACQUIRE);
    if (!rq)
        rq = sched_rq_dispatch_target();

    spin_lock_irqsave(&rq->lock, &flags);
    if (sched_thread_live_locked(t, thr) &&
        thr->sched_pi_counts[new_sched_prio] < 0xFFFFFFFFu) {
        uint8_t old_eff = thr->sched_prio;
        uint8_t eff;
        thr->sched_pi_counts[new_sched_prio]++;
        eff = sched_effective_prio_locked(thr);
        sched_apply_effective_locked(rq, thr, eff);
        if (eff != old_eff) {
            eff_changed = 1;
            wait_m = thr->mutex_blocked_on;
        }
        registered = 1;
    }
    spin_unlock_irqrestore(&rq->lock, flags);
    if (propagate && eff_changed) {
        (void)wait_m;
        mutex_propagate_thread_pi(thr, 8u);
    }
    return registered;
}

int thread_boost_sched_priority_local(uint32_t task_pid, uint32_t thread_id,
                                      uint8_t new_sched_prio)
{
    return thread_boost_sched_priority_impl(task_pid, thread_id, new_sched_prio, 0);
}

int thread_boost_sched_priority(uint32_t task_pid, uint32_t thread_id,
                                uint8_t new_sched_prio)
{
    return thread_boost_sched_priority_impl(task_pid, thread_id, new_sched_prio, 1);
}

static void thread_unboost_sched_priority_impl(uint32_t task_pid, uint32_t thread_id,
                                               uint8_t donated_sched_prio, int propagate)
{
    struct task *t;
    struct thread *thr;
    run_queue_t *rq;
    uint64_t flags;
    mutex_t *wait_m = (mutex_t *)0;
    int eff_changed = 0;

    if (donated_sched_prio >= SCHED_PRIO_LEVELS)
        return;

    t = task_get_by_pid(task_pid);
    if (!t || thread_id >= t->num_threads)
        return;

    thr = &t->threads[thread_id];
    rq = __atomic_load_n(&thr->rq_owner, __ATOMIC_ACQUIRE);
    if (!rq)
        rq = sched_rq_dispatch_target();

    spin_lock_irqsave(&rq->lock, &flags);
    if (thr->sched_pi_counts[donated_sched_prio] > 0)
        thr->sched_pi_counts[donated_sched_prio]--;
    {
        uint8_t old_eff = thr->sched_prio;
        uint8_t eff = sched_effective_prio_locked(thr);
        sched_apply_effective_locked(rq, thr, eff);
        if (eff != old_eff) {
            eff_changed = 1;
            wait_m = thr->mutex_blocked_on;
        }
    }
    spin_unlock_irqrestore(&rq->lock, flags);
    if (propagate && eff_changed) {
        (void)wait_m;
        mutex_propagate_thread_pi(thr, 8u);
    }
}

void thread_unboost_sched_priority_local(uint32_t task_pid, uint32_t thread_id,
                                         uint8_t donated_sched_prio)
{
    thread_unboost_sched_priority_impl(task_pid, thread_id, donated_sched_prio, 0);
}

void thread_unboost_sched_priority(uint32_t task_pid, uint32_t thread_id,
                                   uint8_t donated_sched_prio)
{
    thread_unboost_sched_priority_impl(task_pid, thread_id, donated_sched_prio, 1);
}

void sched_restore_thread_priority(uint32_t task_pid, uint32_t thread_id)
{
    struct task *t;
    struct thread *thr;
    run_queue_t *rq;
    uint64_t flags;
    uint32_t p;

    t = task_get_by_pid(task_pid);
    if (!t || thread_id >= t->num_threads)
        return;

    thr = &t->threads[thread_id];
    rq = __atomic_load_n(&thr->rq_owner, __ATOMIC_ACQUIRE);
    if (!rq)
        rq = sched_rq_dispatch_target();

    spin_lock_irqsave(&rq->lock, &flags);
    for (p = 0; p < SCHED_PRIO_LEVELS; p++)
        thr->sched_pi_counts[p] = 0;
    sched_apply_effective_locked(rq, thr, thr->sched_base_prio);
    spin_unlock_irqrestore(&rq->lock, flags);
}

/* ---- Invariant verification (for unit tests and diagnostics) ------------ */

int rq_verify_invariants(run_queue_t *rq)
{
    uint64_t flags;
    uint32_t prio;
    uint32_t total = 0;
    int err = 0;

    if (!rq)
        return -1;

    spin_lock_irqsave(&rq->lock, &flags);

    if ((rq->bitmap >> SCHED_PRIO_LEVELS) != 0) {
        err = 1;
        goto out;
    }

    for (prio = 0; prio < SCHED_PRIO_LEVELS; prio++) {
        sched_prio_queue_t *q = &rq->queues[prio];
        int bit_set = (rq->bitmap & (1ULL << prio)) != 0;

        if (bit_set != (q->count > 0)) {
            err = 2;
            goto out;
        }
        if (q->count == 0) {
            if (q->head != (struct thread *)0 || q->tail != (struct thread *)0) {
                err = 3;
                goto out;
            }
            continue;
        }
        if (!q->head || !q->tail || q->head->rq_prev != (struct thread *)0 ||
            q->tail->rq_next != (struct thread *)0) {
            err = 4;
            goto out;
        }

        {
            struct thread *cur = q->head;
            struct thread *prev = (struct thread *)0;
            uint32_t seen = 0;

            while (cur) {
                if (cur->rq_prev != prev) {
                    err = 5;
                    goto out;
                }
                if (!cur->rq_queued || cur->rq_owner != rq ||
                    cur->rq_prio != prio || cur->sched_prio != prio ||
                    cur->rq_cpu != rq->cpu_id) {
                    err = 6;
                    goto out;
                }
                prev = cur;
                cur = cur->rq_next;
                seen++;
                if (seen > q->count) {
                    err = 7;
                    goto out;
                }
            }
            if (seen != q->count || prev != q->tail) {
                err = 8;
                goto out;
            }
            total += seen;
        }
    }

    if (total != rq->count)
        err = 9;

out:
    spin_unlock_irqrestore(&rq->lock, flags);
    return err;
}
