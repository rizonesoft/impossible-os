/* ============================================================================
 * mutex.h -- Kernel mutex synchronization
 *
 * Provides mutual exclusion primitives for kernel threads. Mutexes support
 * blocking lock (yield-based sleep), non-blocking trylock, and basic
 * deadlock detection via lock-ordering checks.
 *
 * Design:
 *   - Non-recursive: locking a mutex you already hold triggers deadlock warning
 *   - Owner-tracked: only the owning thread/task can unlock
 *   - Wait queue: blocked threads yield() until released; `guard` makes
 *     finding the mutex taken, queueing and blocking one step, so no unlock
 *     falls between them and wakes nobody
 *   - Lock order: optional sequential ID for detecting potential deadlocks
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/atomic.h"   /* atomic_t, atomic_read, atomic_set, atomic_cmpxchg */
#include "kernel/sched/spinlock.h"

struct task;
struct thread;
struct sched_wait_sub;

/* Maximum number of threads that can wait on a single mutex */
#define MUTEX_MAX_WAITERS  16

/* Mutex structure */
typedef struct mutex {
    spinlock_t        guard;               /* over every field below but the name */
    atomic_t          locked;              /* 1 = locked, 0 = unlocked */
    uint32_t          owner_task;          /* task index of current owner */
    uint32_t          owner_thread;        /* thread index of current owner */
    uint32_t          lock_order;          /* ordering ID for deadlock detection (0 = unchecked) */
    /* Wait queue: tasks/threads blocked waiting for this mutex */
    uint32_t          waiter_tasks[MUTEX_MAX_WAITERS];
    uint32_t          waiter_threads[MUTEX_MAX_WAITERS];
    uint32_t          num_waiters;
    struct thread    *overflow_head;       /* intrusive FIFO overflow queue (>16 waiters) */
    struct thread    *overflow_tail;
    uint8_t           pi_active;           /* 1 if this mutex registered a PI donation */
    uint8_t           pi_prio;             /* donated scheduler priority level (0..39) */
    struct sched_wait_sub *multi_waiters;  /* NtWaitForMultipleObjects subscribers */
    struct mutex     *held_next;           /* intrusive owner held_mutex_head list */
    struct mutex     *held_prev;
    void             *ob_owner_body;       /* containing MUTEX_OBJECT* (NULL for raw kernel mutex) */
    void            (*on_abandon)(void *ob_body); /* NT mutant abandonment hook on retire */
    uint64_t          ready_since_ns;      /* monotonic ns when unlocked (0 if locked) */
    uint64_t          acquired_at_ns;      /* monotonic ns when current owner acquired */
    struct mutex     *pi_comp_next;        /* intrusive PI component list (s_pi_lock) */
    uint8_t           pi_in_comp;          /* 1 while linked in active PI component */
    uint8_t           pi_ob_pinned;        /* 1 if ob_owner_body pinned by PI walk */
    struct thread    *wait_all_reserved;  /* ready WaitAll thread holding FIFO reservation on unlock */
    const char       *name;               /* debug name (e.g., "heap_lock") */
} mutex_t;

/* Static initializer macro */
#define MUTEX_INIT(n) { .guard = SPINLOCK_INIT, .locked = ATOMIC_INIT(0), .owner_task = 0, .owner_thread = 0, \
                        .lock_order = 0, .num_waiters = 0, \
                        .overflow_head = (struct thread *)0, .overflow_tail = (struct thread *)0, \
                        .pi_active = 0, .pi_prio = 0, \
                        .multi_waiters = (struct sched_wait_sub *)0, \
                        .held_next = (struct mutex *)0, .held_prev = (struct mutex *)0, \
                        .ob_owner_body = (void *)0, .on_abandon = (void (*)(void *))0, \
                        .ready_since_ns = 1ULL, .acquired_at_ns = 0ULL, \
                        .pi_comp_next = (struct mutex *)0, .pi_in_comp = 0, .pi_ob_pinned = 0, \
                        .wait_all_reserved = (struct thread *)0, \
                        .name = (n) }

/* --- API --- */

/* Initialize a mutex at runtime. */
void mutex_init(mutex_t *m, const char *name);

/* Initialize a mutex with a lock ordering ID for deadlock detection.
 * Lock order must be acquired in ascending order (lower ID first). */
void mutex_init_ordered(mutex_t *m, const char *name, uint32_t order);

/* Acquire the mutex. Blocks (yields) if already locked by another thread.
 * Detects self-deadlock (locking a mutex you already hold). */
void mutex_lock(mutex_t *m);

/* Release the mutex. Must be called by the owning thread.
 * Wakes one waiter if any are blocked. */
void mutex_unlock(mutex_t *m);

/* Try to acquire the mutex without blocking.
 * Returns 1 on success (lock acquired), 0 on failure (already locked). */
int mutex_trylock(mutex_t *m);

/* Check if the mutex is currently locked (for debugging). */
int mutex_is_locked(mutex_t *m);

/* 1 when the calling thread owns m, read under the mutex's guard so a
 * concurrent unlock cannot present a half-cleared owner. */
int mutex_held_by_current(mutex_t *m);

/* Acquire the mutex with a monotonic millisecond timeout.
 * Returns 1 if acquired before deadline, 0 on timeout. */
int mutex_lock_timeout(mutex_t *m, uint32_t timeout_ms);

/* Subscribe/unsubscribe a multi-object wait block on this mutex. */
void mutex_sub_attach(mutex_t *m, struct sched_wait_sub *sub);
void mutex_sub_detach(mutex_t *m, struct sched_wait_sub *sub);

/* Atomic deadline-checked trylock under m->guard for NtWaitForMultipleObjects,
 * plus locked check/acquire helpers for lock-ordered atomic WaitAll commits. */
int mutex_trylock_before(mutex_t *m, uint64_t deadline_ns);
int mutex_is_ready_before_locked(const mutex_t *m, uint64_t deadline_ns);
void mutex_acquire_locked(mutex_t *m, struct task *task, struct thread *thr);

/* Release a mutex owned by (or handed off to) a retiring thread, sharing the
 * full FIFO/deadline/PI unlock path so waiters are never stranded. */
void mutex_release_on_retire(mutex_t *m, struct thread *thr);

/* Unlink m from its owner's intrusive held list when the containing OB mutant
 * is being destroyed (prevents dangling pointers in held_mutex_head). */
void mutex_unlink_owner_on_delete(mutex_t *m);

/* Detach a retiring thread from this mutex's array or overflow queue under
 * m->guard so slot reuse can never corrupt an active overflow chain. */
void mutex_detach_thread(mutex_t *m, struct thread *thr);

/* Recompute m's priority-inheritance donation from its current live blocked
 * waiters (called when a blocked waiter's priority changes or it terminates).
 * Compacts retired waiters out of the wait array and propagates transitively
 * up to a bounded depth. */
void mutex_recompute_pi(mutex_t *m);
void mutex_recompute_pi_depth(mutex_t *m, uint32_t depth);
void mutex_propagate_thread_pi(struct thread *thr, uint32_t max_depth);
