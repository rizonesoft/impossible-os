/* ============================================================================
 * pressure.h -- Kernel Memory Pressure Notifications & Reclaim Seam
 *
 * Polls PMM free-frame count at 1 Hz (measured in monotonic nanoseconds with
 * bounded timer re-arm so KeSetTimerResolution heartbeat changes never cause
 * premature sampling or multi-second stalls), runs a per-threshold 5-tick
 * hysteresis state machine across four severity levels, queues transitions in
 * a bounded FIFO ring, and dispatches registered shrinker callbacks at
 * PASSIVE_LEVEL (never in ISR or spinlock).
 *
 * Also provides the blocking frame-allocation path (pmm_alloc_frame_wait)
 * with scheduler-backed THREAD_BLOCKED waiting, broadcast wakeup, and PSI
 * QUOTA_STALL_MEM instrumentation.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/mm/pmm.h"

/* ---- Pressure severity levels -------------------------------------------- */

typedef enum mm_pressure_level {
    MM_PRESSURE_NORMAL   = 0,  /* >= 64 MiB free */
    MM_PRESSURE_LOW      = 1,  /* <  64 MiB free */
    MM_PRESSURE_HIGH     = 2,  /* <  16 MiB free */
    MM_PRESSURE_CRITICAL = 3,  /* <   4 MiB free */
    MM_PRESSURE_LEVEL_COUNT = 4
} mm_pressure_level_t;

_Static_assert(MM_PRESSURE_NORMAL == 0 &&
               MM_PRESSURE_LOW == 1 &&
               MM_PRESSURE_HIGH == 2 &&
               MM_PRESSURE_CRITICAL == 3 &&
               MM_PRESSURE_LEVEL_COUNT == 4,
               "mm_pressure_level_t must stay ordered 0..3");

/* ---- Thresholds and limits ----------------------------------------------- */

#define MM_PRESSURE_THRESH_LOW_BYTES   (64ULL * 1024ULL * 1024ULL)
#define MM_PRESSURE_THRESH_HIGH_BYTES  (16ULL * 1024ULL * 1024ULL)
#define MM_PRESSURE_THRESH_CRIT_BYTES  (4ULL  * 1024ULL * 1024ULL)

#define MM_PRESSURE_THRESH_LOW_FRAMES  (MM_PRESSURE_THRESH_LOW_BYTES  / PMM_FRAME_SIZE)
#define MM_PRESSURE_THRESH_HIGH_FRAMES (MM_PRESSURE_THRESH_HIGH_BYTES / PMM_FRAME_SIZE)
#define MM_PRESSURE_THRESH_CRIT_FRAMES (MM_PRESSURE_THRESH_CRIT_BYTES / PMM_FRAME_SIZE)

_Static_assert(MM_PRESSURE_THRESH_CRIT_FRAMES < MM_PRESSURE_THRESH_HIGH_FRAMES &&
               MM_PRESSURE_THRESH_HIGH_FRAMES < MM_PRESSURE_THRESH_LOW_FRAMES,
               "pressure thresholds must be strictly increasing");

#define MM_PRESSURE_HYSTERESIS_TICKS   5u            /* consecutive ticks per boundary */
#define MM_PRESSURE_MAX_CALLBACKS      32u           /* static callback table slots    */
#define MM_PRESSURE_MAX_WAITERS        32u           /* scheduler-backed wait slots    */
#define MM_PRESSURE_PENDING_RING       16u           /* FIFO transition ring capacity  */
#define MM_PRESSURE_POLL_INTERVAL_MS   1000u         /* 1 Hz periodic poll             */
#define MM_PRESSURE_POLL_INTERVAL_NS   1000000000ULL /* 1 s in monotonic nanoseconds   */
#define MM_PRESSURE_MIN_HZ             64u           /* minimum supported LAPIC Hz     */
#define MM_PRESSURE_MIN_TICK_NS        ((1000000000ULL / MM_PRESSURE_MIN_HZ) + 1ULL)
#define MM_PRESSURE_MAX_REARM_TICKS    32ULL         /* <= 0.5 s even at 64 Hz floor   */
#define MM_PRESSURE_ALLOC_WAIT_MS      250u          /* default blocking alloc budget  */

/* ---- Callback types ------------------------------------------------------ */

/* Pressure notification callback. Invoked at PASSIVE_LEVEL with no pressure
 * lock held when the active level transitions to >= the registered level. */
typedef void (*mm_pressure_cb_t)(mm_pressure_level_t level);

/* Optional SLAB shrinker hook (registered by the SLAB subsystem when present).
 * Must be bounded and non-blocking; returns number of physical frames freed. */
typedef uint64_t (*mm_slab_reaper_fn_t)(void);

/* ---- Lifecycle & query API ----------------------------------------------- */

/* Initialize the pressure subsystem at Phase 3 (after dpc_start_threads,
 * sys_wq, and quota_stall_init). Idempotent. Registers built-in shrinkers,
 * declares QUOTA_STALL_MEM instrumented, and arms the 1 Hz polling timer. */
void mm_pressure_init(void);

/* Returns 1 once mm_pressure_init() has completed, 0 before. */
int mm_pressure_is_ready(void);

/* Re-declare QUOTA_STALL_MEM instrumented when mm_pressure_is_ready() is true.
 * Used by quota test teardown after quota_stall_test_reset() clears g_domain. */
void mm_pressure_redeclare_psi(void);

/* Pure classification helper: maps free 4 KiB frame count to raw level. */
mm_pressure_level_t mm_pressure_classify(uint64_t free_frames);

/* Lock-free atomic read of the current debounced pressure level. */
mm_pressure_level_t mm_pressure_get_level(void);

/* Human-readable ASCII name ("NORMAL", "LOW", "HIGH", "CRITICAL"). */
const char *mm_pressure_level_name(mm_pressure_level_t level);

/* ---- Callback registration ----------------------------------------------- */

/* Register a pressure callback triggered when the debounced level transitions
 * to a level >= min_level (or to NORMAL if min_level == MM_PRESSURE_NORMAL).
 * Returns handle >= 0 on success, -1 on invalid args or full table (max 32). */
int mm_pressure_register(mm_pressure_level_t min_level, mm_pressure_cb_t callback);

/* Unregister a previously registered callback handle. Returns 0 on success,
 * -1 if handle is out of range or inactive. */
int mm_pressure_unregister(int handle);

/* Register (or clear with NULL) the SLAB reaper invoked on CRITICAL pressure
 * and bounded direct reclaim. */
void mm_pressure_register_slab_reaper(mm_slab_reaper_fn_t reaper);

/* ---- Polling & dispatch -------------------------------------------------- */

/* Feed one free-frame sample into the per-threshold 5-tick hysteresis machine.
 * Safe at any IRQL. Appends qualified transitions to the FIFO pending ring and
 * queues PASSIVE_LEVEL dispatch on sys_wq. Returns the debounced level. */
mm_pressure_level_t mm_pressure_sample(uint64_t free_frames);

/* Monotonic-time-gated 1 Hz poll step shared by the timer DPC and unit tests.
 * Only feeds `free_frames` into mm_pressure_sample() once at least
 * MM_PRESSURE_POLL_INTERVAL_NS has elapsed since the previous sample, and
 * computes `*out_next_ticks` capped at MM_PRESSURE_MAX_REARM_TICKS so a
 * 2000 Hz -> 64 Hz heartbeat slowdown never delays the next check past 0.5 s.
 * Returns 1 if a 1 Hz sample was taken, 0 if deferred. */
int mm_pressure_timer_step(uint64_t now_ns, uint32_t current_hz,
                           uint64_t free_frames, uint64_t *out_next_ticks);

/* Drain all pending pressure transitions (logs and callbacks) in FIFO order
 * at PASSIVE_LEVEL. No-op above PASSIVE_LEVEL or when the ring is empty. */
void mm_pressure_dispatch_pending(void);

/* ---- Blocking allocation & wakeup seam ----------------------------------- */

/* Notify waiting allocators that physical frames were returned to the PMM.
 * Called by pmm_free_frame() / pmm_free_contiguous() after releasing the PMM
 * lock. Broadcast-wakes all blocked waiters; zero-waiter fast path is one
 * atomic load. */
void mm_pressure_notify_frames_freed(uint64_t freed_count);

/* Notify the pressure wait-queue timer that the system heartbeat frequency
 * changed (called by timer_set_tick_hz() after reprogramming the LAPIC timer).
 * Wakes any waiter whose remaining budget is now below one worst-case tick and
 * re-arms remaining waiters cleanly. Zero-waiter fast path is one atomic load. */
void mm_pressure_on_timer_rate_change(void);

/* Blocking single-frame allocator for sleepable PASSIVE_LEVEL callers.
 * Captures the absolute deadline at entry (covering the initial allocation
 * attempt, bounded non-blocking reclaim, and retries). On exhaustion at
 * PASSIVE_LEVEL, records a QUOTA_STALL_MEM stall, runs bounded non-blocking
 * reclaim, queues async disk flush, and blocks (THREAD_BLOCKED) on the
 * generation-aware wait queue until woken by frame release or deadline.
 * Fails fast (returns 0 without sleeping) above PASSIVE_LEVEL, before
 * mm_pressure_init(), or when timeout_ms == 0. */
uintptr_t pmm_alloc_frame_wait(uint32_t timeout_ms);

#ifdef KERNEL_TESTS
typedef struct mm_pressure_pending_entry {
    mm_pressure_level_t level;
    uint64_t            free_frames;
} mm_pressure_pending_entry_t;

typedef struct mm_pressure_test_state {
    mm_pressure_level_t         level;
    uint8_t                     below_streak[MM_PRESSURE_LEVEL_COUNT - 1];
    uint8_t                     above_streak[MM_PRESSURE_LEVEL_COUNT - 1];
    uint32_t                    pending_head;
    uint32_t                    pending_count;
    mm_pressure_pending_entry_t pending_ring[MM_PRESSURE_PENDING_RING];
    uint64_t                    last_poll_ns;
    int                         dispatch_queued;
} mm_pressure_test_state_t;

void mm_pressure_test_save_and_reset(mm_pressure_test_state_t *saved);
void mm_pressure_test_restore(const mm_pressure_test_state_t *saved);
void mm_pressure_test_set_last_poll_ns(uint64_t ns);

typedef void (*mm_pressure_test_hook_t)(void *ctx);
void mm_pressure_test_set_before_wait_hook(mm_pressure_test_hook_t hook, void *ctx);
void mm_pressure_test_set_initial_hook(mm_pressure_test_hook_t hook, void *ctx);

void     mm_pressure_test_fail_enqueue_set(int fail);
void     mm_pressure_test_hide_sys_wq_set(int hide);
void     mm_pressure_test_fail_worker_create_set(int fail);
int      mm_pressure_test_exercise_init_recovery(void);
int      mm_pressure_test_start_fallback_worker(void);
void     mm_pressure_test_stop_fallback_worker(void);
int      mm_pressure_test_has_fallback_worker(void);
int      mm_pressure_test_is_dispatch_queued(void);
uint32_t mm_pressure_test_pending_count(void);
void     mm_pressure_test_force_miss_set(int count);

uint64_t mm_pressure_test_get_free_gen(void);
uint64_t mm_pressure_test_get_wakeups(void);
uint64_t mm_pressure_test_get_async_flushes(void);
uint64_t mm_pressure_test_get_flushes_done(void);
int      mm_pressure_test_flush_idle(void);
uint64_t mm_pressure_test_get_wait_entries(void);
uint64_t mm_pressure_test_get_blocked_entries(void);
int      mm_pressure_test_is_thread_waiting(uint32_t pid, uint32_t tid);
uint64_t mm_pressure_test_waitq_ticks_for_ms(uint64_t rem_ms);
int      mm_pressure_test_wait_gen_once(uint64_t observed_gen, uint32_t timeout_ms);
void     mm_pressure_test_waiters_add(uint32_t delta);
void     mm_pressure_test_waiters_sub(uint32_t delta);
/* The most by which a wait was armed past its deadline, its ticks taken at 64 Hz; `reset` clears it. */
uint64_t mm_pressure_test_armed_past_ns(int reset);
uint64_t mm_pressure_test_ticks_past_ns(uint64_t ticks, uint64_t rem_ns);
int      mm_pressure_test_sweep_wakes(uint64_t rem_ns);
#endif /* KERNEL_TESTS */
