/* ============================================================================
 * workqueue.h -- Kernel deferred-work (work queue) API
 *
 * Work queues decouple time-critical IRQ top-halves from slow processing.
 * An IRQ handler calls workqueue_enqueue() (IRQ-safe, < 1 µs) and returns.
 * A dedicated kernel thread picks up the work item and executes it in a
 * normal, yieldable context where it can call VFS, allocate memory, etc.
 *
 * IRQL TIER -- this is PASSIVE_LEVEL deferred THREAD work, NOT a DPC.
 * It is the third tier of the NT top-half/bottom-half split, distinct from
 * (and a complement to, never a replacement for) the DPC tier:
 *   ISR (DIRQL):           claim/ack the device, KeRequestDpcFromIsr(), return
 *   DPC (DISPATCH_LEVEL):  short bounded processing, interrupts on, no blocking
 *   work item (PASSIVE):   blocking/paging/allocation/VFS -- THIS queue
 * A callback here runs in a yieldable kernel thread and MAY block; a DPC
 * callback (kernel/sched/dpc.h) runs at DISPATCH_LEVEL and MUST NOT. Use a DPC
 * for fast deferral and a work item only when the work must block.
 *
 * Equivalent to: Linux  workqueue_struct / INIT_WORK / schedule_work
 *                Windows system work threads / ExQueueWorkItem (PASSIVE_LEVEL)
 *                -- the Windows DPC analogue is kernel/sched/dpc.h, not this.
 *
 * Usage:
 *   // At boot (thread context):
 *   workqueue_t *wq = workqueue_create("my_wq");
 *
 *   // From IRQ handler (or any context):
 *   workqueue_enqueue(wq, my_callback, arg_ptr);
 *
 *   // my_callback(arg) runs in the work queue thread -- may yield, alloc, etc.
 *   static void my_callback(void *arg) {
 *       net_rx(arg, len);  // safe -- in thread context
 *   }
 *
 * System work queue:
 *   extern workqueue_t *sys_wq;     // default queue, created at boot
 *   workqueue_enqueue(sys_wq, fn, arg);
 *
 * IRQ safety rules:
 *   workqueue_enqueue() -- IRQ-safe (spinlock + no yield)
 *   workqueue_create()  -- thread context only (spawns a kernel task)
 *   workqueue_flush()   -- thread context only (blocks until queue drains)
 *   workqueue_destroy() -- thread context only
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/sched/event.h"

/* ---------------------------------------------------------------------------
 * Work item callback type
 * ------------------------------------------------------------------------- */
typedef void (*work_fn_t)(void *arg);

/* ---------------------------------------------------------------------------
 * work_item_t -- singly-linked node in the pending work list
 * ------------------------------------------------------------------------- */
typedef struct work_item {
    work_fn_t        fn;    /* callback to invoke */
    void            *arg;   /* opaque argument passed to fn */
    struct work_item *next; /* intrusive linked-list pointer */
} work_item_t;

/* ---------------------------------------------------------------------------
 * workqueue_t -- owns the pending list, spinlock, and semaphore
 * ------------------------------------------------------------------------- */
#define WQ_POOL_SIZE  64   /* pre-allocated work item nodes (avoids kmalloc in IRQ) */

typedef struct workqueue {
    /* Pending work list -- protected by lock */
    work_item_t *head;   /* oldest item (next to execute) */
    work_item_t *tail;   /* newest item (last enqueued)   */

    /* Free-list pool -- pre-allocated work_item_t nodes.
     * workqueue_enqueue() takes a node from the free list (IRQ-safe).
     * The worker thread returns nodes to the free list after calling fn. */
    work_item_t *free_head;
    work_item_t  pool[WQ_POOL_SIZE];  /* static allocation -- no kmalloc in IRQ */

    /* Spinlock protecting head, tail, free_head */
    volatile uint32_t lock_flag;   /* raw spinlock (avoids circular include) */

    /* Semaphore count -- incremented by enqueue, decremented by worker */
    volatile int32_t  sem_count;   /* > 0: work available; <= 0: worker sleeps */

    /* Blocking wake event so an idle worker leaves the run queue instead of
     * spin-yielding at kernel priority and starving lower-priority threads. */
    event_t wake_ev;

    /* Worker PID (for flush/destroy) */
    int worker_pid;

    /* Debug name */
    const char *name;
} workqueue_t;

/* ---------------------------------------------------------------------------
 * Global system work queue -- created at boot, usable from any driver
 * ------------------------------------------------------------------------- */
extern workqueue_t *sys_wq;

/* ---------------------------------------------------------------------------
 * API
 * ------------------------------------------------------------------------- */

/* Create a work queue and spawn its kernel worker thread.
 * Returns a pointer to the new queue, or NULL on failure.
 * MUST be called from thread context. */
workqueue_t *workqueue_create(const char *name);

/* Enqueue a work item.  fn(arg) will be called in the worker thread.
 * IRQ-safe -- uses a spinlock, no yield, no allocation.
 * Returns 1 on success, 0 if the work item pool is exhausted. */
int workqueue_enqueue(workqueue_t *wq, work_fn_t fn, void *arg);

/* Enqueue a CALLER-OWNED work item: no pool node is taken, so it cannot fail
 * for lack of one, which is what a delivery that must happen needs. The caller
 * owns `item` for the queue's lifetime and must not enqueue it again while it
 * is still queued (once fn has started it may). IRQ-safe. Returns 1, or 0 on
 * a NULL argument or a pool node. */
int workqueue_enqueue_item(workqueue_t *wq, work_item_t *item, work_fn_t fn, void *arg);

/* 1 when `item` is one of `wq`'s own pool nodes. */
int workqueue_item_is_pooled(const workqueue_t *wq, const work_item_t *item);

/* Block until all currently-pending items have been processed.
 * MUST be called from thread context. */
void workqueue_flush(workqueue_t *wq);

/* Destroy a work queue (flushes first). Thread context only. */
void workqueue_destroy(workqueue_t *wq);
