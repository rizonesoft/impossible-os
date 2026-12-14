/* ============================================================================
 * pressure.h -- Kernel Memory Pressure Notifications & Reclaim Seam
 *
 * Polls PMM free-frame count at 1 Hz, runs a per-threshold 5-tick hysteresis
 * state machine across four severity levels, and dispatches registered
 * shrinker callbacks at PASSIVE_LEVEL (never inside an ISR or spinlock).
 *
 * Also provides the blocking frame-allocation path (pmm_alloc_frame_wait)
 * that instruments the PSI QUOTA_STALL_MEM domain around reclaim waits.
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

#define MM_PRESSURE_HYSTERESIS_TICKS   5u     /* consecutive ticks per boundary */
#define MM_PRESSURE_MAX_CALLBACKS      32u    /* static callback table slots    */
#define MM_PRESSURE_POLL_INTERVAL_MS   1000u  /* 1 Hz periodic poll             */
#define MM_PRESSURE_ALLOC_WAIT_MS      250u   /* default blocking alloc budget  */
#define MM_PRESSURE_WAIT_SLICE_MS      25u    /* max single sleep slice         */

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
 * Safe at any IRQL. On a level transition, records the transition and queues
 * PASSIVE_LEVEL dispatch on sys_wq (never runs callbacks or klog in IRQ).
 * Returns the resulting debounced pressure level. */
mm_pressure_level_t mm_pressure_sample(uint64_t free_frames);

/* Drain any pending pressure transition log and callbacks at PASSIVE_LEVEL.
 * No-op if called above PASSIVE_LEVEL or when nothing is pending. */
void mm_pressure_dispatch_pending(void);

/* ---- Blocking allocation & wakeup seam ----------------------------------- */

/* Notify waiting allocators that physical frames were returned to the PMM.
 * Called by pmm_free_frame() / pmm_free_contiguous() after releasing the PMM
 * lock. Zero-waiter fast path is a single atomic load. */
void mm_pressure_notify_frames_freed(uint64_t freed_count);

/* Blocking single-frame allocator for sleepable PASSIVE_LEVEL callers.
 * Fast path calls pmm_alloc_frame(). On exhaustion at PASSIVE_LEVEL, records a
 * QUOTA_STALL_MEM stall, runs bounded non-blocking reclaim, queues async disk
 * flush, and waits with publish-then-recheck wakeup up to timeout_ms (measured
 * from entry). Fails fast (returns 0 without sleeping) above PASSIVE_LEVEL,
 * before mm_pressure_init(), or when timeout_ms == 0. */
uintptr_t pmm_alloc_frame_wait(uint32_t timeout_ms);

#ifdef KERNEL_TESTS
/* Snapshot/restore the hysteresis state machine so unit tests can drive
 * synthetic free-frame sequences without disturbing live boot state. */
typedef struct mm_pressure_test_state {
    mm_pressure_level_t level;
    uint8_t  below_streak[MM_PRESSURE_LEVEL_COUNT - 1];
    uint8_t  above_streak[MM_PRESSURE_LEVEL_COUNT - 1];
    uint8_t  pending_valid;
    mm_pressure_level_t pending_level;
    uint64_t pending_free_frames;
} mm_pressure_test_state_t;

void mm_pressure_test_save_and_reset(mm_pressure_test_state_t *saved);
void mm_pressure_test_restore(const mm_pressure_test_state_t *saved);

/* Optional hook invoked inside pmm_alloc_frame_wait() right after the initial
 * pmm_alloc_frame() fails and right BEFORE publishing the waiter count, to
 * deterministically test the SMP free-before-waiter-publish race. */
typedef void (*mm_pressure_test_hook_t)(void *ctx);
void mm_pressure_test_set_before_wait_hook(mm_pressure_test_hook_t hook, void *ctx);

/* Read total wakeups delivered by mm_pressure_notify_frames_freed(). */
uint64_t mm_pressure_test_get_wakeups(void);

/* Read how many async disk-flush dispatches were queued by direct reclaim. */
uint64_t mm_pressure_test_get_async_flushes(void);
#endif /* KERNEL_TESTS */
