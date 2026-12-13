/* ============================================================================
 * semaphore.h -- Kernel counting semaphore
 *
 * Classic Dijkstra counting semaphore. Threads call sem_wait() to decrement
 * the count (blocking if it would go negative) and sem_signal() to increment
 * it (waking one blocked waiter).
 *
 * Use cases:
 *   - Binary semaphore (init count = 1): mutual exclusion (like a mutex)
 *   - Counting semaphore (init count = N): limit concurrent access to N slots
 *   - Event signaling (init count = 0): producer signals, consumer waits
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/sched/spinlock.h"

struct thread;
struct sched_wait_sub;

/* Maximum number of threads in the inline array before intrusive overflow */
#define SEM_MAX_WAITERS  16

#define SEM_PERMIT_TS_RING 32u

typedef struct sem_ts_batch {
    uint64_t ts;
    uint32_t count;
} sem_ts_batch_t;

typedef struct sem_ts_node {
    uint64_t ts;
    uint32_t count;
    struct sem_ts_node *next;
} sem_ts_node_t;

/* Semaphore structure */
typedef struct semaphore {
    volatile int32_t  count;                          /* current count */
    spinlock_t        lock;                           /* serializes count + wait queue */
    uint32_t          waiter_tasks[SEM_MAX_WAITERS];  /* blocked task indices */
    uint32_t          waiter_threads[SEM_MAX_WAITERS];/* blocked thread indices */
    uint32_t          num_waiters;                    /* number of array waiters */
    struct thread    *overflow_head;                  /* intrusive overflow FIFO head */
    struct thread    *overflow_tail;                  /* intrusive overflow FIFO tail */
    struct sched_wait_sub *multi_waiters;             /* NtWaitForMultipleObjects subscribers */
    sem_ts_batch_t    permit_batches[SEM_PERMIT_TS_RING]; /* FIFO timestamped permit batches */
    uint32_t          permit_batch_head;
    uint32_t          permit_batch_count;
    sem_ts_node_t    *permit_overflow_head;           /* FIFO overflow batches beyond ring */
    sem_ts_node_t    *permit_overflow_tail;
    const char       *name;                           /* debug name */
} semaphore_t;

/* Static initializer macro */
#define SEM_INIT(n, c) { .count = (c), .lock = SPINLOCK_INIT, .num_waiters = 0, \
                         .overflow_head = (struct thread *)0, \
                         .overflow_tail = (struct thread *)0, \
                         .multi_waiters = (struct sched_wait_sub *)0, \
                         .permit_batches = { { ((c) > 0 ? 1ULL : 0ULL), ((c) > 0 ? (uint32_t)(c) : 0u) } }, \
                         .permit_batch_head = 0u, \
                         .permit_batch_count = ((c) > 0 ? 1u : 0u), \
                         .permit_overflow_head = (sem_ts_node_t *)0, \
                         .permit_overflow_tail = (sem_ts_node_t *)0, \
                         .name = (n) }

/* --- API --- */

/* Initialize a semaphore with an initial count. */
void sem_init(semaphore_t *s, const char *name, int32_t initial_count);

/* Decrement the semaphore. Blocks (yields) if count would go below 0. */
void sem_wait(semaphore_t *s);

/* Increment the semaphore. Wakes one blocked waiter if any. */
void sem_signal(semaphore_t *s);

/* Increment the semaphore by n in one step and wake up to min(n, waiters)
 * blocked waiters. O(waiters), NOT O(n) -- use for a batched release with
 * a large (possibly caller-supplied) count instead of looping sem_signal(). */
void sem_signal_n(semaphore_t *s, int32_t n);

/* Try to decrement without blocking. Returns 1 on success, 0 if would block. */
int sem_trywait(semaphore_t *s);

/* Decrement the semaphore with a monotonic millisecond timeout.
 * Returns 1 if acquired before deadline, 0 on timeout. */
int sem_wait_timeout(semaphore_t *s, uint32_t timeout_ms);

/* Subscribe/unsubscribe a multi-object wait block on this semaphore. */
void sem_sub_attach(semaphore_t *s, struct sched_wait_sub *sub);
void sem_sub_detach(semaphore_t *s, struct sched_wait_sub *sub);

/* Atomic deadline-checked trywait under s->lock for NtWaitForMultipleObjects. */
int sem_trywait_before(semaphore_t *s, uint64_t deadline_ns);
int sem_trywait_before_ex(semaphore_t *s, uint64_t deadline_ns,
                          uint64_t *out_permit_ts);
int sem_is_ready_before(semaphore_t *s, uint64_t deadline_ns);
void sem_restore_permit(semaphore_t *s, uint64_t orig_permit_ts);

/* Detach a retiring thread from this semaphore's array or overflow queue
 * under s->lock so slot reuse can never corrupt an active overflow chain. */
void sem_detach_thread(semaphore_t *s, struct thread *thr);

/* Get the current count (for debugging). */
int32_t sem_value(semaphore_t *s);
