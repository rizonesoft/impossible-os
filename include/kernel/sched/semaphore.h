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

/* Semaphore structure */
/* Bounded FIFO ring of permit release batches for exact pre-deadline
 * eligibility accounting in sem_sub_attach(). */
#define SEM_BATCH_RING_CAP 8

typedef struct sem_permit_batch {
    uint64_t ts_ns;
    uint32_t count;
} sem_permit_batch_t;

typedef struct semaphore {
    volatile int32_t  count;                          /* current count */
    spinlock_t        lock;                           /* serializes count + wait queue */
    uint32_t          waiter_tasks[SEM_MAX_WAITERS];  /* blocked task indices */
    uint32_t          waiter_threads[SEM_MAX_WAITERS];/* blocked thread indices */
    uint32_t          num_waiters;                    /* number of array waiters */
    struct thread    *overflow_head;                  /* intrusive overflow FIFO head */
    struct thread    *overflow_tail;                  /* intrusive overflow FIFO tail */
    struct sched_wait_sub *multi_waiters;             /* NtWaitForMultipleObjects subscribers */
    uint64_t          ready_since_ns;                 /* monotonic ns of 0->positive transition */
    uint64_t          last_signal_ns;                 /* monotonic ns of most recent permit signal */
    sem_permit_batch_t batches[SEM_BATCH_RING_CAP];   /* FIFO ring of permit release timestamps */
    uint8_t           batch_head;
    uint8_t           batch_len;
    const char       *name;                           /* debug name */
} semaphore_t;

/* Static initializer macro */
#define SEM_INIT(n, c) { .count = (c), .lock = SPINLOCK_INIT, .num_waiters = 0, \
                         .overflow_head = (struct thread *)0, \
                         .overflow_tail = (struct thread *)0, \
                         .multi_waiters = (struct sched_wait_sub *)0, \
                         .ready_since_ns = ((c) > 0 ? 1ULL : 0ULL), \
                         .last_signal_ns = ((c) > 0 ? 1ULL : 0ULL), \
                         .batches = { { .ts_ns = ((c) > 0 ? 1ULL : 0ULL), .count = ((c) > 0 ? (uint32_t)(c) : 0u) } }, \
                         .batch_head = 0u, \
                         .batch_len = ((c) > 0 ? 1u : 0u), \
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

/* Atomically check (count + n <= max_count), capture previous count, add n
 * permits, wake waiters, and update multi-wait subscribers under one s->lock.
 * Returns 1 on success, 0 if count + n would exceed max_count (or n <= 0). */
int sem_signal_checked(semaphore_t *s, int32_t n, int32_t max_count,
                       int32_t *out_prev);

/* Try to decrement without blocking. Returns 1 on success, 0 if would block. */
int sem_trywait(semaphore_t *s);

/* Decrement the semaphore with a monotonic millisecond timeout.
 * Returns 1 if acquired before deadline, 0 on timeout. */
int sem_wait_timeout(semaphore_t *s, uint32_t timeout_ms);
int sem_wait_deadline(semaphore_t *s, uint64_t deadline_ns);

/* Subscribe/unsubscribe a multi-object wait block on this semaphore. */
void sem_sub_attach(semaphore_t *s, struct sched_wait_sub *sub);
void sem_sub_detach(semaphore_t *s, struct sched_wait_sub *sub);

/* Atomic deadline-checked trywait under s->lock for NtWaitForMultipleObjects.
 * Uses per-subscriber sem_eligible accounting (zero global pool, exact FIFO). */
int sem_trywait_before(semaphore_t *s, uint64_t deadline_ns);
int sem_trywait_before_sub(semaphore_t *s, struct sched_wait_sub *sub,
                           uint64_t deadline_ns);
int sem_is_ready_before_locked(const semaphore_t *s,
                               const struct sched_wait_sub *sub,
                               uint64_t deadline_ns);
void sem_consume_locked(semaphore_t *s);

/* Detach a retiring thread from this semaphore's array or overflow queue
 * under s->lock so slot reuse can never corrupt an active overflow chain. */
void sem_detach_thread(semaphore_t *s, struct thread *thr);

/* Get the current count (for debugging). */
int32_t sem_value(semaphore_t *s);
