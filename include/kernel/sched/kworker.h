/* ============================================================================
 * kworker.h -- system worker thread pool for long-period periodic callbacks
 *
 * A generic "background monitor" primitive: register a callback with a period
 * and the system runs it on a shared kernel thread at that cadence. For SLOW,
 * LONG-period (1+ second) work that may block / page / call firmware -- the
 * opposite of a threaded DPC (TODO-07 threaded DPCs are sub-millisecond bottom
 * halves that must not block). Mirrors NT IoQueueWorkItem / ExpWorkerThread and
 * Linux delayed_work, but with a SINGLE serial worker (see the limitation note
 * on kworker_register), not a parallel pool.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* Periodic callback. Runs at PASSIVE_LEVEL on the shared kworker thread. */
typedef void (*kworker_callback_t)(void *ctx);

#define KWORKER_MAX_ENTRIES      16u      /* static slot table size              */
#define KWORKER_MAX_SLEEP_MS     1000u    /* cap idle sleep so a freshly         */
                                          /* registered short period is picked   */
                                          /* up within ~1s                       */
#define KWORKER_CALLBACK_WARN_MS 500u     /* warn if one callback runs longer    */
                                          /* (it delays every other entry)       */

/* Register a periodic callback. Returns a token >= 0, or negative on failure
 * (NULL fn, period_ms == 0, or no free slot).
 *
 * LIMITATION: a SINGLE shared worker thread runs all registered callbacks
 * SERIALLY. A slow or hung callback delays every other entry past its deadline,
 * so callbacks MUST be bounded and non-hanging. A per-callback duration watchdog
 * warns past KWORKER_CALLBACK_WARN_MS. This is a single-worker background-monitor
 * primitive, NOT a parallel workqueue -- do not register work that may block for
 * seconds. */
int kworker_register(kworker_callback_t fn, void *ctx, uint32_t period_ms);

/* Cancel a registered callback. After this returns: the callback will not fire
 * again AND any in-flight call has drained, so the caller may safely free ctx.
 * Returns 0 on success, negative on a stale/invalid token.
 *
 * Re-entrancy: when called from WITHIN a kworker callback (i.e. on the worker
 * thread), it marks the slot inactive but does NOT wait for the in-flight call
 * to drain -- it cannot wait for itself. The current callback finishes normally;
 * no further fire occurs. */
int kworker_unregister(int token);

/* Start the shared worker. Called by the boot once the scheduler and the threaded
 * DPC worker run; a later call reports. 0: it runs. Negative: not yet. One that could
 * not be made is tried again from a timer (after 1 s, then twice as long each time, at
 * most 60 s), so register a periodic job either way: it runs once the worker does.
 * Code that must know that its retry is being carried asks kworker_is_started(). */
int kworker_init(void);

#ifdef KERNEL_TESTS
/* The same start on a worker of the test's own. `make` stands for making the thread;
 * NULL: ask again about the one under way. */
int kworker_test_start(int (*make)(void), uint32_t first_ms, uint32_t max_ms, uint32_t yield_cap);
void kworker_test_start_end(void);              /* stops it, whatever it was doing */
void kworker_test_start_ran(void);              /* the thread that was made runs now */
uint32_t kworker_test_start_wait_ms(void);      /* how long the next retry would wait */
#endif

/* Test/diagnostic: last fire time (uptime ns) for a token; 0 if never fired or
 * the token is stale/invalid. */
uint64_t kworker_last_fire_ns(int token);

/* Non-zero when the shared worker runs. A pure query: use it where a job that only
 * waits in its slot would be worse than none, as for a retry that must report when
 * nothing carries it. */
int kworker_is_started(void);
