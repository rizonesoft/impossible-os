/* ============================================================================
 * sched.h -- 40-level O(1) priority run-queue scheduler
 *
 * Per-CPU run queues with 40 priority levels (0 = highest, 39 = idle) and a
 * 64-bit occupancy bitmap. Bit N is set iff priority level N has at least one
 * queued thread; bit-scan forward (bsf / __builtin_ctzll) selects the highest
 * non-empty level in O(1) regardless of thread count.
 *
 * Each priority level is an intrusive doubly-linked FIFO list embedded in
 * struct thread, giving lossless admission (no fixed ring capacity to overflow)
 * and O(1) enqueue, dequeue, and arbitrary unlink for reprioritization,
 * suspension, and teardown.
 *
 * Each CPU owns its own run_queue_t and IRQ-safe spinlock_t (no global
 * run-queue lock). While APs park without calling schedule(), runnable
 * placement targets CPU 0 (the BSP) through sched_rq_dispatch_target().
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/sched/spinlock.h"

struct task;
struct thread;

/* ---- Priority scale (0 = highest, 39 = lowest / idle) ------------------- */

#define SCHED_PRIO_LEVELS       40u
#define SCHED_PRIO_HIGHEST      0u
#define SCHED_PRIO_LOWEST       39u

#define SCHED_PRIO_KERNEL       5u   /* default for kernel service threads */
#define SCHED_PRIO_USER         20u  /* default for user threads */
#define SCHED_PRIO_IDLE         39u  /* idle thread */

_Static_assert(SCHED_PRIO_LEVELS == 40u, "scheduler must have 40 priority levels");
_Static_assert(SCHED_PRIO_LEVELS <= 64u, "priority levels must fit uint64_t bitmap");
_Static_assert(SCHED_PRIO_HIGHEST == 0u && SCHED_PRIO_LOWEST == 39u,
               "scheduler priority bounds must be 0..39");
_Static_assert(SCHED_PRIO_KERNEL < SCHED_PRIO_USER && SCHED_PRIO_USER < SCHED_PRIO_IDLE,
               "default priority ordering: kernel < user < idle (0 = highest)");

/* ---- Per-priority intrusive FIFO queue ---------------------------------- */

typedef struct sched_prio_queue {
    struct thread *head;
    struct thread *tail;
    uint32_t       count;
} sched_prio_queue_t;

/* ---- Per-CPU run queue -------------------------------------------------- */

typedef struct run_queue {
    spinlock_t         lock;
    uint64_t           bitmap;                      /* bit N = level N non-empty */
    uint32_t           count;                       /* total threads in this rq */
    uint32_t           cpu_id;                      /* owning logical CPU index */
    sched_prio_queue_t queues[SCHED_PRIO_LEVELS];   /* 40 FIFO priority queues */
} run_queue_t;

/* ---- Initialization and accessors --------------------------------------- */

/* Initialize all per-CPU run queues and emit the boot log line. */
void sched_init(void);

/* Initialize a single run queue (usable on standalone test instances). */
void rq_init(run_queue_t *rq, uint32_t cpu_id);

/* Return the run queue for logical CPU cpu_id (NULL if out of range). */
run_queue_t *sched_rq_for_cpu(uint32_t cpu_id);

/* Return the active dispatching run queue (CPU 0 while APs park). */
run_queue_t *sched_rq_dispatch_target(void);

/* Return a lock-synchronized snapshot of the dispatch run queue's occupancy
 * bitmap (safe from any CPU without direct unlocked rq->bitmap reads). */
uint64_t sched_rq_bitmap_snapshot(void);

/* ---- O(1) run-queue primitives ------------------------------------------ */

/* Enqueue thread at the tail of its sched_prio FIFO queue and set its bitmap
 * bit. Idempotent if the thread is already queued; rejects NULL, invalid
 * priority, or DEAD/FREE threads. Returns 1 if newly enqueued, 0 otherwise. */
int rq_enqueue(run_queue_t *rq, struct thread *thr);

/* Dequeue the highest-priority thread via bsf on rq->bitmap and clear the bit
 * if that level becomes empty. Returns NULL if the queue is empty. */
struct thread *rq_dequeue(run_queue_t *rq);

/* Remove a specific thread from rq in O(1) and clear its bitmap bit if its
 * level becomes empty. Returns 1 if removed, 0 if not queued on rq. */
int rq_remove(run_queue_t *rq, struct thread *thr);

/* Move a queued thread to new_prio (0..39) atomically under its owning
 * run_queue_t lock, or simply update its effective priority if not queued.
 * Safe for both live per-CPU queues and standalone test queues.
 * Returns 0 on success, -1 on invalid arguments. */
int rq_requeue_priority(struct thread *thr, uint8_t new_prio);

/* Same as rq_requeue_priority, targeting an explicit run_queue_t instance. */
int rq_requeue_priority_on(run_queue_t *rq, struct thread *thr, uint8_t new_prio);

/* ---- Scheduler lifecycle helpers (used by task.c, nt_process.c, signal.c) */

/* Enqueue a runnable thread onto the active dispatch run queue, refusing
 * threads whose parent task is not TASK_READY or TASK_RUNNING. */
int sched_enqueue_thread(struct thread *thr);

/* Remove thr from whichever run queue holds it, if queued. */
int sched_dequeue_if_queued(struct thread *thr);

/* Remove thr from its run queue only if its current state is no longer
 * THREAD_READY or THREAD_RUNNING (race-free with concurrent resume). */
int sched_remove_if_not_runnable(struct thread *thr);

/* Pick the next runnable thread from the active dispatch run queue in O(1).
 * If prev is still runnable it is placed at the tail of its priority level
 * before popping the highest-priority runnable thread. If no runnable thread
 * exists, returns the dedicated always-runnable idle thread (never returns a
 * blocked or dead thread). */
struct thread *sched_pick_next_thread(struct task *prev_task,
                                      struct thread *prev_thr);

/* Enqueue every THREAD_READY thread of task t onto the dispatch run queue
 * (used when a TASK_WAITING or TASK_BLOCKED task transitions to TASK_READY). */
void sched_task_wake_ready(struct task *t);

/* Remove all queued threads of task t from any run queue when t enters a
 * non-runnable task state (such as TASK_WAITING in task_waitpid). */
void sched_task_wait_suspend_all(struct task *t);

/* Atomically verify child is not TASK_DEAD, publish waiter->wait_pid and
 * waiter->state = TASK_WAITING, and unlink waiter's queued threads under
 * rq->lock. Returns 1 if waiter was placed in TASK_WAITING, 0 if child is
 * already TASK_DEAD. */
int sched_task_wait_if_alive(struct task *waiter, struct task *child);

/* Mark task t TASK_DEAD and remove all of its threads from any run queues
 * before stack or TCB reclamation. */
void sched_task_retire_all(struct task *t);

/* Mark a single thread THREAD_DEAD and remove it from any run queue. */
void sched_thread_retire(struct thread *thr);

/* Dedicated always-runnable idle thread accessor (implemented in task.c). */
struct thread *sched_idle_thread(void);

/* ---- Priority conversion and control ------------------------------------ */

/* Monotonic mapping between NT priority (0..31, higher = more urgent) and
 * scheduler priority (0..39, 0 = highest, 39 = idle). */
uint8_t  sched_prio_from_nt(uint32_t nt_prio);
uint32_t sched_prio_to_nt(uint8_t sched_prio);

/* Set a thread's scheduler priority (0..39, 0 = highest) and base priority,
 * updating its NT compatibility mirror and re-bucketing if queued.
 * Returns 0 on success, -1 if prio >= 40 or thread does not exist. */
int sched_set_thread_priority(uint32_t task_pid, uint32_t thread_id, uint32_t prio);

/* Register a priority-inheritance donation at new_sched_prio (0..39) on the
 * target thread and recompute its effective priority under its run-queue lock.
 * Returns 1 if the donation was registered (caller must pair with
 * thread_unboost_sched_priority), 0 if target is invalid/dead. */
int thread_boost_sched_priority(uint32_t task_pid, uint32_t thread_id,
                                uint8_t new_sched_prio);

/* Remove one priority-inheritance donation at donated_sched_prio and recompute
 * the target thread's effective priority under its run-queue lock. */
void thread_unboost_sched_priority(uint32_t task_pid, uint32_t thread_id,
                                   uint8_t donated_sched_prio);

/* Non-propagating local variants for mutex_recompute_pi_depth, which performs
 * its own bounded cycle-aware propagation after releasing m->guard. */
int  thread_boost_sched_priority_local(uint32_t task_pid, uint32_t thread_id,
                                       uint8_t new_sched_prio);
void thread_unboost_sched_priority_local(uint32_t task_pid, uint32_t thread_id,
                                         uint8_t donated_sched_prio);

/* Atomically update a thread's NT base priority and recompute its effective
 * scheduler priority (preserving active PI donations) under its rq lock. */
int sched_set_thread_nt_priority(uint32_t task_pid, uint32_t thread_id,
                                 uint32_t nt_prio);

/* Clear all active PI donations on a thread and restore its base priority
 * under its run-queue lock. */
void sched_restore_thread_priority(uint32_t task_pid, uint32_t thread_id);

/* Verify run-queue invariants (bitmap matches non-empty queues, counts match,
 * every queued thread has rq_queued == 1 and valid links). Returns 0 if valid,
 * non-zero error code otherwise. */
int rq_verify_invariants(run_queue_t *rq);

/* ---- Atomic timed-wait outcome + multi-object wait subscriptions -------- */

#define THREAD_WAIT_NONE       0u  /* not in an outcome-tracked timed wait */
#define THREAD_WAIT_PENDING    1u  /* waiting; neither signal nor timeout won */
#define THREAD_WAIT_SIGNALED   2u  /* signal won before deadline */
#define THREAD_WAIT_TIMED_OUT  3u  /* deadline expired before signal */

#define SCHED_WAIT_OBJ_NONE    0u
#define SCHED_WAIT_OBJ_EVENT   1u
#define SCHED_WAIT_OBJ_MUTEX   2u
#define SCHED_WAIT_OBJ_SEM     3u

struct sched_wait_sub {
    struct sched_wait_sub *next;
    struct sched_wait_sub *prev;
    struct thread         *thr;
    void                  *obj;
    uint8_t                kind;
    uint32_t               sem_eligible; /* per-subscriber pre-deadline permit count */
    uint64_t               wait_seq;
};

/* Monotonic wait arrival sequence for fair FIFO arbitration across mixed
 * single-object and multi-object waiters. */
uint64_t sched_next_wait_seq(void);

/* Acquire a permanent-lifetime subscription array (up to 64 entries) for thr
 * from the static scheduler pool. Returns NULL only if count == 0 or > 64 or
 * all pool slots are simultaneously occupied. */
struct sched_wait_sub *sched_wait_sub_acquire(struct thread *thr, uint32_t count);

/* Detach every active multi-object subscription on thr under its owning object
 * lock and return the pool slot (safe from both normal wait exit and retire). */
void sched_wait_sub_detach_all(struct thread *thr);

/* Shared timer DPC for timed waits: atomically transitions thr->wait_outcome
 * from THREAD_WAIT_PENDING to THREAD_WAIT_TIMED_OUT and wakes thr if blocked. */
struct _KDPC;
void sched_wait_timeout_dpc(struct _KDPC *dpc, void *ctx, void *arg1, void *arg2);

/* Centralized per-thread wait timer arm/disarm: initializes wait_dpc once,
 * cancels both the timer and any queued DPC before re-arming or returning,
 * and binds callbacks to thr->wait_gen so stale DPCs never affect a new wait. */
void sched_wait_timer_arm(struct thread *thr, uint64_t deadline_ns);
void sched_wait_timer_disarm(struct thread *thr);

/* Non-cancellable kernel region (e.g. synchronous last-handle close in
 * ObpFreeHandle and process reap in task_cleanup): defers remote termination
 * and suspension until cancel_disable drops to 0. */
void thread_cancel_disable(void);
void thread_cancel_enable(void);
