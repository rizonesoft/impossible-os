/* ============================================================================
 * test_pressure.c -- Unit tests for Memory Pressure Notifications & Reclaim
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/mm/pressure.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "kernel/mm/user_vm.h"
#include "kernel/quota/quota_stall.h"
#include "kernel/sched/irql.h"
#include "kernel/sched/task.h"
#include "kernel/sched/workqueue.h"
#include "kernel/time/mono_clock.h"
#include "kernel/time/timer_resolution.h"
#include "kernel/timer.h"
#include "kernel/klog.h"
#include "font_mgr.h"

/* ---- Shared callback test counters --------------------------------------- */

static volatile uint32_t s_cb_norm_calls;
static volatile uint32_t s_cb_low_calls;
static volatile uint32_t s_cb_high_calls;
static volatile uint32_t s_cb_crit_calls;
static volatile int      s_cb_low_last;
static volatile int      s_cb_high_last;
static volatile int      s_cb_crit_last;
static volatile uint32_t s_mock_slab_calls;
static volatile uint32_t s_order_seq;
static volatile uint32_t s_high_seq;
static volatile uint32_t s_crit_seq;
static volatile uint32_t s_norm_seq;
static volatile int      s_norm_last;

static volatile uint32_t s_storm_wq_ran;

static void test_storm_wq_cb(void *arg)
{
    (void)arg;
    __atomic_store_n(&s_storm_wq_ran, 1u, __ATOMIC_RELEASE);
}

/* When the waiting thread of this test called. Any allocation that waits runs the hook, also
 * once it is taken away, so it has no pointer to this test's stack and heeds one thread. */
static struct thread *s_entry_thread;
static uint64_t       s_entry_ns;

static void test_note_entry_ns(void *ctx)
{
    (void)ctx;
    if (thread_current() == __atomic_load_n(&s_entry_thread, __ATOMIC_ACQUIRE))
        __atomic_store_n(&s_entry_ns, mono_ns(), __ATOMIC_RELEASE);
}

/* Independent elapsed-time counter: uses calibrated TSC when available
 * (independent of LAPIC tick-epoch and PMTMR wrap-extension). When TSC is not
 * qualified on this host, reports unavailable via out_independent=0 and falls
 * back to mono_ns() so callers can log explicit coverage limits. */
static uint64_t test_independent_ns(int *out_independent)
{
    uint64_t hz = mono_tsc_hz();
    if (hz > 0ULL) {
        uint64_t raw = mono_tsc_raw();
        uint64_t sec = raw / hz;
        uint64_t rem = raw % hz;
        while (rem > (~0ULL / 1000000000ULL) && hz > 1ULL) {
            rem >>= 1;
            hz >>= 1;
        }
        if (out_independent)
            *out_independent = 1;
        return sec * 1000000000ULL + (rem * 1000000000ULL) / hz;
    }
    if (out_independent)
        *out_independent = 0;
    return mono_ns();
}

/* A blocked allocation starts a disk flush on sys_wq, or on the dedicated worker
 * when there is no sys_wq, and the flush holds a block buffer while it runs.
 * Without this wait the leak check could count that buffer (one boot in twenty,
 * 2026-12-16). */
static void test_pressure_wait_for_flush(void)
{
    uint64_t t0 = test_independent_ns((int *)0);
    uint32_t turns = 0;

    /* Counted too: without a TSC the clock stops when the ticks do. */
    while (!mm_pressure_test_flush_idle() && ++turns < 10000000u &&
           (test_independent_ns((int *)0) - t0) < 5000000000ULL)
        yield();
    TEST_ASSERT_EQ(mm_pressure_test_flush_idle(), 1,
                   "the disk flush the waits started has finished");
}

static void test_cb_norm(mm_pressure_level_t level)
{
    uint32_t seq = __atomic_add_fetch(&s_order_seq, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s_cb_norm_calls, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_norm_last, (int)level, __ATOMIC_RELAXED);
    if (level == MM_PRESSURE_NORMAL)
        __atomic_store_n(&s_norm_seq, seq, __ATOMIC_RELAXED);
}

static void test_cb_low(mm_pressure_level_t level)
{
    __atomic_fetch_add(&s_cb_low_calls, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_cb_low_last, (int)level, __ATOMIC_RELAXED);
    /* Verify lock is NOT held when callback runs: lock-free query works. */
    (void)mm_pressure_get_level();
}

static void test_cb_high(mm_pressure_level_t level)
{
    uint32_t seq = __atomic_add_fetch(&s_order_seq, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s_cb_high_calls, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_cb_high_last, (int)level, __ATOMIC_RELAXED);
    if (level == MM_PRESSURE_HIGH)
        __atomic_store_n(&s_high_seq, seq, __ATOMIC_RELAXED);
}

static void test_cb_crit(mm_pressure_level_t level)
{
    uint32_t seq = __atomic_add_fetch(&s_order_seq, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s_cb_crit_calls, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_cb_crit_last, (int)level, __ATOMIC_RELAXED);
    if (level == MM_PRESSURE_CRITICAL)
        __atomic_store_n(&s_crit_seq, seq, __ATOMIC_RELAXED);
}

static void test_cb_noop(mm_pressure_level_t level)
{
    (void)level;
}

static uint64_t test_mock_slab_reaper(void)
{
    __atomic_fetch_add(&s_mock_slab_calls, 1u, __ATOMIC_RELAXED);
    return 0ULL;
}

/* ---- Test 1: Threshold classification & level names ---------------------- */

static void test_pressure_classify_thresholds(void)
{
    TEST_ASSERT_EQ((int)mm_pressure_classify(0ULL), (int)MM_PRESSURE_CRITICAL,
                   "0 frames classifies as CRITICAL");
    TEST_ASSERT_EQ((int)mm_pressure_classify(MM_PRESSURE_THRESH_CRIT_FRAMES - 1ULL),
                   (int)MM_PRESSURE_CRITICAL,
                   "4 MiB - 1 frame classifies as CRITICAL");
    TEST_ASSERT_EQ((int)mm_pressure_classify(MM_PRESSURE_THRESH_CRIT_FRAMES),
                   (int)MM_PRESSURE_HIGH,
                   "exact 4 MiB classifies as HIGH");
    TEST_ASSERT_EQ((int)mm_pressure_classify(MM_PRESSURE_THRESH_HIGH_FRAMES - 1ULL),
                   (int)MM_PRESSURE_HIGH,
                   "16 MiB - 1 frame classifies as HIGH");
    TEST_ASSERT_EQ((int)mm_pressure_classify(MM_PRESSURE_THRESH_HIGH_FRAMES),
                   (int)MM_PRESSURE_LOW,
                   "exact 16 MiB classifies as LOW");
    TEST_ASSERT_EQ((int)mm_pressure_classify(MM_PRESSURE_THRESH_LOW_FRAMES - 1ULL),
                   (int)MM_PRESSURE_LOW,
                   "64 MiB - 1 frame classifies as LOW");
    TEST_ASSERT_EQ((int)mm_pressure_classify(MM_PRESSURE_THRESH_LOW_FRAMES),
                   (int)MM_PRESSURE_NORMAL,
                   "exact 64 MiB classifies as NORMAL");
    TEST_ASSERT_EQ((int)mm_pressure_classify(MM_PRESSURE_THRESH_LOW_FRAMES * 4ULL),
                   (int)MM_PRESSURE_NORMAL,
                   "256 MiB classifies as NORMAL");

    TEST_ASSERT(mm_pressure_level_name(MM_PRESSURE_NORMAL)[0] == 'N',
                "NORMAL name starts with N");
    TEST_ASSERT(mm_pressure_level_name(MM_PRESSURE_LOW)[0] == 'L',
                "LOW name starts with L");
    TEST_ASSERT(mm_pressure_level_name(MM_PRESSURE_HIGH)[0] == 'H',
                "HIGH name starts with H");
    TEST_ASSERT(mm_pressure_level_name(MM_PRESSURE_CRITICAL)[0] == 'C',
                "CRITICAL name starts with C");
    TEST_ASSERT(mm_pressure_level_name((mm_pressure_level_t)99)[0] == 'U',
                "out-of-range level name returns UNKNOWN");
}

/* ---- Test 2: 5-tick hysteresis up, jitter reset, and recovery down ------- */

static void test_pressure_hysteresis_up_down(void)
{
    mm_pressure_test_state_t saved;
    uint64_t high_frames = MM_PRESSURE_THRESH_HIGH_FRAMES - 10ULL;
    uint64_t norm_frames = MM_PRESSURE_THRESH_LOW_FRAMES + 100ULL;
    mm_pressure_level_t lvl = MM_PRESSURE_NORMAL;
    uint32_t i;
    int premature_up = 0;
    int premature_down = 0;

    mm_pressure_test_save_and_reset(&saved);

    for (i = 0; i < (MM_PRESSURE_HYSTERESIS_TICKS - 1u); i++) {
        lvl = mm_pressure_sample(high_frames);
        if (lvl != MM_PRESSURE_NORMAL)
            premature_up++;
    }
    TEST_ASSERT_EQ(premature_up, 0, "4 ticks below HIGH stays NORMAL");

    lvl = mm_pressure_sample(norm_frames);
    TEST_ASSERT_EQ((int)lvl, (int)MM_PRESSURE_NORMAL, "jitter tick keeps NORMAL");

    for (i = 0; i < (MM_PRESSURE_HYSTERESIS_TICKS - 1u); i++) {
        lvl = mm_pressure_sample(high_frames);
        if (lvl != MM_PRESSURE_NORMAL)
            premature_up++;
    }
    TEST_ASSERT_EQ(premature_up, 0, "4 ticks after jitter reset still stays NORMAL");

    lvl = mm_pressure_sample(high_frames);
    TEST_ASSERT_EQ((int)lvl, (int)MM_PRESSURE_HIGH, "5th consecutive HIGH tick transitions to HIGH");
    TEST_ASSERT_EQ((int)mm_pressure_get_level(), (int)MM_PRESSURE_HIGH,
                   "mm_pressure_get_level matches HIGH");

    for (i = 0; i < (MM_PRESSURE_HYSTERESIS_TICKS - 1u); i++) {
        lvl = mm_pressure_sample(norm_frames);
        if (lvl != MM_PRESSURE_HIGH)
            premature_down++;
    }
    TEST_ASSERT_EQ(premature_down, 0, "4 recovery ticks stays HIGH");

    lvl = mm_pressure_sample(norm_frames);
    TEST_ASSERT_EQ((int)lvl, (int)MM_PRESSURE_NORMAL, "5th recovery tick returns to NORMAL");

    mm_pressure_test_restore(&saved);
}

/* ---- Test 3: Per-threshold qualification on mixed-severity samples ------- */

static void test_pressure_per_threshold_qualification(void)
{
    mm_pressure_test_state_t saved;
    uint64_t f_63m = MM_PRESSURE_THRESH_LOW_FRAMES - 256ULL;
    uint64_t f_3m  = MM_PRESSURE_THRESH_CRIT_FRAMES - 256ULL;
    uint64_t f_20m = MM_PRESSURE_THRESH_HIGH_FRAMES + 1024ULL;
    mm_pressure_level_t lvl = MM_PRESSURE_NORMAL;
    uint32_t i;

    mm_pressure_test_save_and_reset(&saved);

    for (i = 0; i < 4u; i++)
        lvl = mm_pressure_sample(f_63m);
    TEST_ASSERT_EQ((int)lvl, (int)MM_PRESSURE_NORMAL, "4 ticks at 63 MiB stays NORMAL");

    lvl = mm_pressure_sample(f_3m);
    TEST_ASSERT_EQ((int)lvl, (int)MM_PRESSURE_LOW,
                   "4x 63 MiB + 1x 3 MiB qualifies LOW only, not CRITICAL");

    for (i = 0; i < 3u; i++)
        lvl = mm_pressure_sample(f_3m);
    TEST_ASSERT_EQ((int)lvl, (int)MM_PRESSURE_LOW,
                   "4 ticks at 3 MiB still stays LOW before 5th tick");

    lvl = mm_pressure_sample(f_3m);
    TEST_ASSERT_EQ((int)lvl, (int)MM_PRESSURE_CRITICAL,
                   "5 consecutive ticks at 3 MiB transitions to CRITICAL");

    for (i = 0; i < MM_PRESSURE_HYSTERESIS_TICKS; i++)
        lvl = mm_pressure_sample(f_20m);
    TEST_ASSERT_EQ((int)lvl, (int)MM_PRESSURE_LOW,
                   "5 ticks at 20 MiB recovers from CRITICAL to LOW only");

    mm_pressure_test_restore(&saved);
}

/* ---- Test 4: Callback registration, level filtering, and 32-slot cap ----- */

static void test_pressure_callbacks_and_cap(void)
{
    mm_pressure_test_state_t saved;
    int h_low, h_high, h_crit;
    int filler[MM_PRESSURE_MAX_CALLBACKS];
    uint32_t filler_count = 0;
    uint32_t i;

    TEST_ASSERT_EQ(mm_pressure_register(MM_PRESSURE_LOW, (mm_pressure_cb_t)0), -1,
                   "NULL callback rejected");
    TEST_ASSERT_EQ(mm_pressure_register((mm_pressure_level_t)99, test_cb_noop), -1,
                   "out-of-range level rejected");
    TEST_ASSERT_EQ(mm_pressure_unregister(-1), -1, "negative handle unregister fails");
    TEST_ASSERT_EQ(mm_pressure_unregister((int)MM_PRESSURE_MAX_CALLBACKS), -1,
                   "out-of-range handle unregister fails");

    mm_pressure_test_save_and_reset(&saved);

    __atomic_store_n(&s_cb_low_calls, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_cb_high_calls, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_cb_crit_calls, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_cb_low_last, -1, __ATOMIC_RELAXED);
    __atomic_store_n(&s_cb_high_last, -1, __ATOMIC_RELAXED);
    __atomic_store_n(&s_cb_crit_last, -1, __ATOMIC_RELAXED);

    h_low  = mm_pressure_register(MM_PRESSURE_LOW, test_cb_low);
    h_high = mm_pressure_register(MM_PRESSURE_HIGH, test_cb_high);
    h_crit = mm_pressure_register(MM_PRESSURE_CRITICAL, test_cb_crit);
    TEST_ASSERT(h_low >= 0 && h_high >= 0 && h_crit >= 0,
                "register LOW, HIGH, CRITICAL callbacks succeeded");

    for (i = 0; i < MM_PRESSURE_HYSTERESIS_TICKS; i++)
        (void)mm_pressure_sample(MM_PRESSURE_THRESH_LOW_FRAMES - 1ULL);
    mm_pressure_dispatch_pending();

    TEST_ASSERT_EQ(__atomic_load_n(&s_cb_low_calls, __ATOMIC_RELAXED), 1u,
                   "LOW callback fired once on LOW transition");
    TEST_ASSERT_EQ(__atomic_load_n(&s_cb_low_last, __ATOMIC_RELAXED), (int)MM_PRESSURE_LOW,
                   "LOW callback observed MM_PRESSURE_LOW");
    TEST_ASSERT_EQ(__atomic_load_n(&s_cb_high_calls, __ATOMIC_RELAXED), 0u,
                   "HIGH callback did not fire on LOW");
    TEST_ASSERT_EQ(__atomic_load_n(&s_cb_crit_calls, __ATOMIC_RELAXED), 0u,
                   "CRITICAL callback did not fire on LOW");

    for (i = 0; i < MM_PRESSURE_HYSTERESIS_TICKS; i++)
        (void)mm_pressure_sample(MM_PRESSURE_THRESH_HIGH_FRAMES - 1ULL);
    mm_pressure_dispatch_pending();

    TEST_ASSERT_EQ(__atomic_load_n(&s_cb_low_calls, __ATOMIC_RELAXED), 2u,
                   "LOW callback fired on HIGH transition");
    TEST_ASSERT_EQ(__atomic_load_n(&s_cb_high_calls, __ATOMIC_RELAXED), 1u,
                   "HIGH callback fired once on HIGH transition");
    TEST_ASSERT_EQ(__atomic_load_n(&s_cb_crit_calls, __ATOMIC_RELAXED), 0u,
                   "CRITICAL callback did not fire on HIGH");

    __atomic_store_n(&s_mock_slab_calls, 0u, __ATOMIC_RELAXED);
    mm_pressure_register_slab_reaper(test_mock_slab_reaper);
    for (i = 0; i < MM_PRESSURE_HYSTERESIS_TICKS; i++)
        (void)mm_pressure_sample(MM_PRESSURE_THRESH_CRIT_FRAMES - 1ULL);
    mm_pressure_dispatch_pending();
    mm_pressure_register_slab_reaper((mm_slab_reaper_fn_t)0);

    TEST_ASSERT_EQ(__atomic_load_n(&s_cb_crit_calls, __ATOMIC_RELAXED), 1u,
                   "CRITICAL callback fired once on CRITICAL transition");
    if (mm_pressure_is_ready()) {
        TEST_ASSERT(__atomic_load_n(&s_mock_slab_calls, __ATOMIC_RELAXED) >= 1u,
                    "built-in CRITICAL handler invoked registered SLAB reaper");
    }

    for (i = 0; i < MM_PRESSURE_MAX_CALLBACKS; i++) {
        int h = mm_pressure_register(MM_PRESSURE_CRITICAL, test_cb_noop);
        if (h < 0)
            break;
        filler[filler_count++] = h;
    }
    TEST_ASSERT_EQ(mm_pressure_register(MM_PRESSURE_CRITICAL, test_cb_noop), -1,
                   "33rd callback rejected when table is full");

    for (i = 0; i < filler_count; i++)
        (void)mm_pressure_unregister(filler[i]);
    TEST_ASSERT_EQ(mm_pressure_unregister(h_low), 0, "unregister LOW callback");
    TEST_ASSERT_EQ(mm_pressure_unregister(h_high), 0, "unregister HIGH callback");
    TEST_ASSERT_EQ(mm_pressure_unregister(h_crit), 0, "unregister CRITICAL callback");

    mm_pressure_test_restore(&saved);
}

/* ---- Test 5: Queue saturation preserves HIGH followed by NORMAL ---------- */

static void test_pressure_wq_exhaustion_recovery(void)
{
    mm_pressure_test_state_t saved;
    int h_norm, h_crit;
    uint32_t i;

    mm_pressure_test_save_and_reset(&saved);
    __atomic_store_n(&s_cb_norm_calls, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_cb_crit_calls, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_order_seq, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_crit_seq, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_norm_seq, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_norm_last, -1, __ATOMIC_RELAXED);

    h_norm = mm_pressure_register(MM_PRESSURE_NORMAL, test_cb_norm);
    h_crit = mm_pressure_register(MM_PRESSURE_CRITICAL, test_cb_crit);
    TEST_ASSERT(h_norm >= 0 && h_crit >= 0,
                "registered NORMAL and CRITICAL callbacks for overflow test");

    /* Fill the entire 16-slot FIFO prefix with LOW and NORMAL transitions ONLY
     * (8 cycles = 16 transitions, zero CRITICAL in the retained prefix). Then
     * place the ONLY CRITICAL transition in the overflow tail (17th), followed
     * by a final NORMAL recovery (18th). */
    mm_pressure_test_fail_enqueue_set(1);
    {
        uint32_t cycle;
        for (cycle = 0; cycle < 8u; cycle++) {
            for (i = 0; i < MM_PRESSURE_HYSTERESIS_TICKS; i++)
                (void)mm_pressure_sample(MM_PRESSURE_THRESH_LOW_FRAMES - 1ULL);
            for (i = 0; i < MM_PRESSURE_HYSTERESIS_TICKS; i++)
                (void)mm_pressure_sample(MM_PRESSURE_THRESH_LOW_FRAMES + 100ULL);
        }
    }
    for (i = 0; i < MM_PRESSURE_HYSTERESIS_TICKS; i++)
        (void)mm_pressure_sample(MM_PRESSURE_THRESH_CRIT_FRAMES - 1ULL);
    for (i = 0; i < MM_PRESSURE_HYSTERESIS_TICKS; i++)
        (void)mm_pressure_sample(MM_PRESSURE_THRESH_LOW_FRAMES + 100ULL);

    TEST_ASSERT_EQ(mm_pressure_test_is_dispatch_queued(), 0,
                   "enqueue failure cleared s_dispatch_queued instead of wedging");
    TEST_ASSERT_EQ(mm_pressure_test_pending_count(), (uint32_t)MM_PRESSURE_PENDING_RING,
                   "sustained overflow saturated FIFO ring at capacity");

    /* Restore admission and drain: the unique overflow-tail CRITICAL transition
     * must be preserved in the penultimate slot and delivered BEFORE final NORMAL. */
    mm_pressure_test_fail_enqueue_set(0);
    mm_pressure_dispatch_pending();

    TEST_ASSERT_EQ(__atomic_load_n(&s_cb_crit_calls, __ATOMIC_RELAXED), 1u,
                   "unique overflow-tail CRITICAL callback preserved and delivered once");
    TEST_ASSERT_EQ(__atomic_load_n(&s_norm_last, __ATOMIC_RELAXED), (int)MM_PRESSURE_NORMAL,
                   "final delivered state after overflow is NORMAL (recovery not dropped)");
    TEST_ASSERT(__atomic_load_n(&s_crit_seq, __ATOMIC_RELAXED) > 0u &&
                __atomic_load_n(&s_norm_seq, __ATOMIC_RELAXED) >
                __atomic_load_n(&s_crit_seq, __ATOMIC_RELAXED),
                "unique CRITICAL delivered before final NORMAL recovery");
    TEST_ASSERT_EQ(mm_pressure_test_pending_count(), 0u,
                   "pending ring empty after dispatch");

    (void)mm_pressure_unregister(h_norm);
    (void)mm_pressure_unregister(h_crit);
    mm_pressure_test_restore(&saved);
}

/* ---- Test 6: Monotonic 1 Hz cadence across 2000 Hz <-> 64 Hz changes ----- */

static void test_pressure_timer_resolution_resilience(void)
{
    mm_pressure_test_state_t saved;
    uint64_t t0 = 10ULL * MM_PRESSURE_POLL_INTERVAL_NS;
    uint64_t next_ticks = 0;
    uint64_t crit_frames = MM_PRESSURE_THRESH_CRIT_FRAMES - 1ULL;
    int early_sampled = 0;
    uint32_t i;

    mm_pressure_test_save_and_reset(&saved);
    mm_pressure_test_set_last_poll_ns(t0);

    /* Heartbeat jump 64 Hz -> 2000 Hz: 5 early firings in 250 ms must NOT
     * advance hysteresis, and re-arm ticks remain capped at <= 32 ticks
     * (so a subsequent 2000 Hz -> 64 Hz slowdown wakes in <= 0.5 s, never 31 s). */
    for (i = 1u; i <= 5u; i++) {
        int took = mm_pressure_timer_step(t0 + (uint64_t)i * 50000000ULL,
                                          2000u, crit_frames, &next_ticks);
        if (took != 0)
            early_sampled++;
    }
    TEST_ASSERT_EQ(early_sampled, 0,
                   "5 early firings in 250 ms at 2000 Hz did not advance hysteresis");
    TEST_ASSERT_EQ((int)mm_pressure_get_level(), (int)MM_PRESSURE_NORMAL,
                   "level remained NORMAL across 250 ms burst");
    TEST_ASSERT(next_ticks <= MM_PRESSURE_MAX_REARM_TICKS && next_ticks > 0ULL,
                "armed re-arm capped at <= 32 ticks (<= 0.5 s even if dropped to 64 Hz)");

    /* At t0 + 1 s (2000 Hz), one 1 Hz sample is taken and re-arm is still capped. */
    TEST_ASSERT_EQ(mm_pressure_timer_step(t0 + MM_PRESSURE_POLL_INTERVAL_NS,
                                          2000u, crit_frames, &next_ticks),
                   1, "1 s elapsed at 2000 Hz took one sample");
    TEST_ASSERT_EQ(next_ticks, MM_PRESSURE_MAX_REARM_TICKS,
                   "post-sample arm at 2000 Hz capped at 32 ticks (<= 0.5 s at 64 Hz)");

    /* Heartbeat drop 2000 Hz -> 64 Hz: at t0 + 2 s, sample taken and capped. */
    TEST_ASSERT_EQ(mm_pressure_timer_step(t0 + 2ULL * MM_PRESSURE_POLL_INTERVAL_NS,
                                          64u, crit_frames, &next_ticks),
                   1, "1 s elapsed after slowdown to 64 Hz took one sample");
    TEST_ASSERT_EQ(next_ticks, MM_PRESSURE_MAX_REARM_TICKS,
                   "64 Hz arm capped at 32 ticks (0.5 s check cadence)");

    /* Allocation wait timer policy: 250 ms budget computes against 64 Hz floor
     * (16 ticks = 250 ms worst-case), while sub-tick remainders (< 15.625 ms)
     * return 0 ticks so the final rearm never overshoots the deadline. */
    TEST_ASSERT_EQ(mm_pressure_test_waitq_ticks_for_ms(250ULL), 16ULL,
                   "250 ms wait arms <= 16 ticks (<= 250 ms at 64 Hz floor)");
    TEST_ASSERT_EQ(mm_pressure_test_waitq_ticks_for_ms(30ULL), 1ULL,
                   "30 ms wait arms 1 tick (15.625 ms at 64 Hz floor)");
    TEST_ASSERT_EQ(mm_pressure_test_waitq_ticks_for_ms(14ULL), 0ULL,
                   "14 ms sub-tick remainder returns 0 ticks (no overshoot rearm)");

    /* Reset hysteresis cleanly, then verify 5 s of alternating 64/65 Hz rate
     * changes qualifies CRITICAL (stays NORMAL before 5th sample, CRITICAL on 5th). */
    mm_pressure_test_restore(&saved);
    mm_pressure_test_save_and_reset(&saved);
    mm_pressure_test_set_last_poll_ns(t0);
    for (i = 1u; i < MM_PRESSURE_HYSTERESIS_TICKS; i++) {
        uint32_t alt_hz = (i & 1u) ? 65u : 64u;
        (void)mm_pressure_timer_step(t0 + (uint64_t)i * MM_PRESSURE_POLL_INTERVAL_NS,
                                     alt_hz, crit_frames, &next_ticks);
    }
    TEST_ASSERT_EQ((int)mm_pressure_get_level(), (int)MM_PRESSURE_NORMAL,
                   "4 s of alternating 64/65 Hz polls stays NORMAL before 5th sample");
    (void)mm_pressure_timer_step(t0 + (uint64_t)MM_PRESSURE_HYSTERESIS_TICKS *
                                 MM_PRESSURE_POLL_INTERVAL_NS,
                                 65u, crit_frames, &next_ticks);
    TEST_ASSERT_EQ((int)mm_pressure_get_level(), (int)MM_PRESSURE_CRITICAL,
                   "5th alternating 64/65 Hz rate-change poll qualifies CRITICAL");

    mm_pressure_test_restore(&saved);

    /* Live pre-expiration 64/65 Hz resolution storm WITHOUT voluntary yield:
     * verify LAPIC deadline preservation keeps timer ticks firing and lets
     * sys_wq execute queued callbacks instead of starving indefinitely. */
    if (mm_pressure_is_ready() && sys_wq) {
        uint32_t actual = 0;
        int has_ind = 0;
        uint32_t iters = 0;
        uint32_t complete_cycles = 0;
        int probe_set_ok = (KeSetTimerResolution(153846u, 1, &actual) == STATUS_SUCCESS &&
                            actual <= 153846u && system_get_freq() >= 65u);
        int probe_rel_ok = 0;

        if (probe_set_ok) {
            probe_rel_ok = (KeSetTimerResolution(153846u, 0, &actual) == STATUS_SUCCESS &&
                            actual == TIMER_RES_DEFAULT && system_get_freq() == 64u);
        } else {
            (void)KeSetTimerResolution(153846u, 0, &actual);
        }

        if (probe_set_ok && probe_rel_ok) {
            uint64_t ticks0 = system_get_ticks();
            uint64_t ind0 = test_independent_ns(&has_ind);
            int enq;
            __atomic_store_n(&s_storm_wq_ran, 0u, __ATOMIC_RELEASE);
            enq = workqueue_enqueue(sys_wq, test_storm_wq_cb, (void *)0);
            TEST_ASSERT_EQ(enq, 1, "workqueue admitted storm callback");
            if (enq == 1) {
                /* Preemptive scheduling is disabled during boot unit tests;
                 * enable it for the storm so LAPIC timer preemption can
                 * actually schedule sys_wq without voluntary yields. */
                scheduler_enable();
                do {
                    int s_ok = (KeSetTimerResolution(153846u, 1, &actual) == STATUS_SUCCESS &&
                                actual <= 153846u && system_get_freq() >= 65u);
                    int r_ok = (KeSetTimerResolution(153846u, 0, &actual) == STATUS_SUCCESS &&
                                actual == TIMER_RES_DEFAULT && system_get_freq() == 64u);
                    if (s_ok && r_ok)
                        complete_cycles++;
                    iters++;
                } while ((!__atomic_load_n(&s_storm_wq_ran, __ATOMIC_ACQUIRE) ||
                          complete_cycles == 0u) &&
                         (test_independent_ns((int *)0) - ind0) <= 500000000ULL &&
                         iters <= 5000000u);
                scheduler_disable();
                TEST_ASSERT(complete_cycles > 0u,
                            "resolution storm completed real observed 65->64 Hz cycles");
                TEST_ASSERT_EQ(__atomic_load_n(&s_storm_wq_ran, __ATOMIC_ACQUIRE), 1u,
                               "sys_wq callback ran during non-yielding 64/65 Hz resolution storm");
                TEST_ASSERT(system_get_ticks() > ticks0,
                            "system ticks advanced during non-yielding 64/65 Hz resolution storm");
            }
        } else {
            klog(LOG_INFO, "TEST",
                 "pressure: 64/65 Hz storm skipped (backend fixed or overridden, actual=%u freq=%u src=%s)",
                 (uint64_t)actual, (uint64_t)system_get_freq(), mono_clock_source_name());
        }
        if (!has_ind) {
            klog(LOG_INFO, "TEST",
                 "pressure: independent TSC counter unavailable (active src=%s)",
                 mono_clock_source_name());
        }
    }

    /* Deterministic LAPIC elapsed-time reconciliation regressions:
     * 1) Multi-expiration SMI (2000 Hz = 500 us period, 1300 us elapsed = 2
     *    expirations + 300 us reload) banks 1 pending tick + 800 us excess.
     * 2) SMI after CCR2 (ccr1=10, ccr2=5, 515 us elapsed) banks 1 pending tick
     *    + 15 us excess, never double-counting the outgoing period.
     * 3) No-TSC fallback (tsc_elapsed_ns=0, irr1=0, irr2=1, ccr2 <= ccr1)
     *    banks 1 pending tick + 0 excess without double-counting. */
    {
        extern void lapic_test_reconcile_elapsed(uint32_t old_hz, uint32_t old_icr,
                                                 uint32_t ccr1, int irr1,
                                                 uint32_t ccr2, int irr2, int was_oneshot,
                                                 uint64_t carried_unfired_counts,
                                                 uint64_t tsc_elapsed_ns, uint32_t ticks_per_ms,
                                                 uint64_t *out_extra_ticks,
                                                 uint64_t *out_bank_ns,
                                                 uint64_t *out_elapsed_counts);
        uint64_t extra = 0ULL;
        uint64_t bank_ns = 0ULL;
        uint64_t elapsed = 0ULL;

        lapic_test_reconcile_elapsed(2000u, 500u, 400u, 0, 200u, 1, 0,
                                     0ULL, 1300000ULL, 1000u,
                                     &extra, &bank_ns, &elapsed);
        TEST_ASSERT_EQ(extra, 1ULL, "multi-expiration SMI banks single pending IRR tick");
        TEST_ASSERT_EQ(bank_ns, 800000ULL,
                       "multi-expiration SMI banks missed period + reload progress (800 us)");

        /* Shortened one-shot carrying 400 us unfired counts + 300 us stall at
         * 2000 Hz (500 us period) must total 700 us = 1 tick + 200 us excess. */
        lapic_test_reconcile_elapsed(2000u, 100u, 0u, 1, 0u, 1, 1,
                                     400ULL, 300000ULL, 1000u,
                                     &extra, &bank_ns, &elapsed);
        TEST_ASSERT_EQ(extra, 1ULL, "shortened one-shot rebase banks pending IRR tick");
        TEST_ASSERT_EQ(bank_ns, 200000ULL,
                       "shortened one-shot preserves carried 400 us + 300 us = 700 us total");

        lapic_test_reconcile_elapsed(2000u, 500u, 10u, 0, 5u, 1, 0,
                                     0ULL, 515000ULL, 1000u,
                                     &extra, &bank_ns, &elapsed);
        TEST_ASSERT_EQ(extra, 1ULL, "SMI-after-CCR2 banks single pending IRR tick");
        TEST_ASSERT_EQ(bank_ns, 15000ULL,
                       "SMI-after-CCR2 banks only 15 us excess (no outgoing-period double-count)");

        lapic_test_reconcile_elapsed(2000u, 500u, 10u, 0, 5u, 1, 0,
                                     0ULL, 0ULL, 1000u,
                                     &extra, &bank_ns, &elapsed);
        TEST_ASSERT_EQ(extra, 1ULL, "no-TSC post-CCR2 expiration banks pending tick");
        TEST_ASSERT_EQ(bank_ns, 0ULL, "no-TSC post-CCR2 expiration does not double-count");

        /* Delayed ISR delivery (300 us late -> carried=300) followed by rebase
         * 100 us later before next expiration (irr=0, tsc_elapsed_ns=100 us)
         * yields 300 carried + 100 incremental = 400 us total unfired. */
        lapic_test_reconcile_elapsed(2000u, 500u, 100u, 0, 100u, 0, 0,
                                     300ULL, 100000ULL, 1000u,
                                     &extra, &bank_ns, &elapsed);
        TEST_ASSERT_EQ(extra, 0ULL, "pre-expiration rebase after delayed ISR has no pending IRR");
        TEST_ASSERT_EQ(elapsed, 400ULL,
                       "pre-expiration rebase after delayed ISR totals 300 carried + 100 us = 400 us");

        /* Combined delayed ISR (carried=300) + unavailable/demoted TSC
         * (tsc_elapsed_ns=0, periodic mode, old_icr=500, ccr2=100): CCR
         * already measures total progress (400), MUST NOT double-count 700. */
        lapic_test_reconcile_elapsed(2000u, 500u, 120u, 0, 100u, 0, 0,
                                     300ULL, 0ULL, 1000u,
                                     &extra, &bank_ns, &elapsed);
        TEST_ASSERT_EQ(extra, 0ULL, "delayed-ISR + no-TSC fallback has no pending IRR");
        TEST_ASSERT_EQ(elapsed, 400ULL,
                       "delayed-ISR + no-TSC periodic fallback reports 400 counts (no double-count)");
    }

    /* Exercise isolated first-start worker failure -> s_ready=0 -> recovery on
     * a normal successful PASSIVE_LEVEL allocation -> s_ready=1. */
    TEST_ASSERT_EQ(mm_pressure_test_exercise_init_recovery(), 1,
                   "transient init failure stays unready and recovers on successful PASSIVE alloc");

    /* Missing sys_wq regression (separate from temporary queue saturation):
     * hide sys_wq, start the dedicated fallback kthread, trigger transitions
     * from DISPATCH_LEVEL (matching the real polling DPC), and verify the
     * fallback kthread drains pending notifications at PASSIVE_LEVEL. */
    {
        mm_pressure_test_state_t wq_saved;
        uint64_t low_f = MM_PRESSURE_THRESH_LOW_FRAMES - 1ULL;
        uint64_t norm_f = MM_PRESSURE_THRESH_LOW_FRAMES + 4096ULL;
        uint64_t wait_t0;
        KIRQL old_irql;
        int reg;

        mm_pressure_test_save_and_reset(&wq_saved);
        __atomic_store_n(&s_cb_norm_calls, 0u, __ATOMIC_RELAXED);
        reg = mm_pressure_register(MM_PRESSURE_NORMAL, test_cb_norm);
        TEST_ASSERT(reg >= 0, "registered callback for missing-sys_wq regression");

        mm_pressure_test_hide_sys_wq_set(1);
        TEST_ASSERT_EQ(mm_pressure_test_start_fallback_worker(), 1,
                       "started dedicated fallback pressure kthread");
        wait_t0 = test_independent_ns((int *)0);
        while (!mm_pressure_test_has_fallback_worker() &&
               (test_independent_ns((int *)0) - wait_t0) < 250000000ULL) {
            yield();
        }
        TEST_ASSERT_EQ(mm_pressure_test_has_fallback_worker(), 1,
                       "dedicated fallback pressure kthread published readiness");

        /* Sample from DISPATCH_LEVEL (same IRQL as polling DPC). */
        KeRaiseIrql(DISPATCH_LEVEL, &old_irql);
        for (i = 0u; i < MM_PRESSURE_HYSTERESIS_TICKS; i++)
            (void)mm_pressure_sample(low_f);
        KeLowerIrql(old_irql);

        TEST_ASSERT_EQ((int)mm_pressure_get_level(), (int)MM_PRESSURE_LOW,
                       "reached LOW from DISPATCH_LEVEL with sys_wq absent");
        wait_t0 = test_independent_ns((int *)0);
        while (__atomic_load_n(&s_cb_norm_calls, __ATOMIC_ACQUIRE) < 1u &&
               (test_independent_ns((int *)0) - wait_t0) < 250000000ULL) {
            yield();
        }
        TEST_ASSERT(__atomic_load_n(&s_cb_norm_calls, __ATOMIC_ACQUIRE) >= 1u,
                    "fallback kthread delivered DPC-triggered LOW transition without sys_wq");

        KeRaiseIrql(DISPATCH_LEVEL, &old_irql);
        for (i = 0u; i < MM_PRESSURE_HYSTERESIS_TICKS; i++)
            (void)mm_pressure_sample(norm_f);
        KeLowerIrql(old_irql);

        wait_t0 = test_independent_ns((int *)0);
        while (__atomic_load_n(&s_cb_norm_calls, __ATOMIC_ACQUIRE) < 2u &&
               (test_independent_ns((int *)0) - wait_t0) < 250000000ULL) {
            yield();
        }
        TEST_ASSERT(__atomic_load_n(&s_cb_norm_calls, __ATOMIC_ACQUIRE) >= 2u,
                    "fallback kthread delivered DPC-triggered NORMAL recovery without sys_wq");

        /* A flush sent to the dedicated worker is waited for too. */
        if (mm_pressure_is_ready()) {
            uint64_t queued = mm_pressure_test_get_async_flushes();
            uint64_t done = mm_pressure_test_get_flushes_done();
            uintptr_t frame;

            mm_pressure_test_force_miss_set(1);
            frame = pmm_alloc_frame_wait(100u);
            mm_pressure_test_force_miss_set(0);
            if (frame)
                (void)pmm_free_frame(frame);
            TEST_ASSERT_EQ(mm_pressure_test_get_async_flushes(), queued + 1ULL,
                           "a missed allocation queued a flush without sys_wq");
            test_pressure_wait_for_flush();
            TEST_ASSERT(mm_pressure_test_get_flushes_done() > done,
                        "and the dedicated worker had finished it after the wait");
        }

        if (reg >= 0)
            (void)mm_pressure_unregister(reg);
        mm_pressure_test_stop_fallback_worker();
        mm_pressure_test_restore(&wq_saved);
    }

    /* Exercise live mm_pressure_on_timer_rate_change() with zero waiters. */
    if (mm_pressure_is_ready()) {
        uint64_t stale_ns = mono_ns();
        if (stale_ns > 2ULL * MM_PRESSURE_POLL_INTERVAL_NS) {
            mm_pressure_test_set_last_poll_ns(stale_ns - 2ULL * MM_PRESSURE_POLL_INTERVAL_NS);
            mm_pressure_on_timer_rate_change();
        }
    }
}

/* ---- Test 7: Isolated PMM-backed glyph LRU cache eviction ---------------- */

static void test_pressure_glyph_evict_fixture(void)
{
    uint32_t pages;
    uint32_t freed;
    int adv = 0;

    pages = ttf_test_lru_alloc_fixture();
    TEST_ASSERT(pages > 0u, "allocated isolated PMM-backed LRU glyph fixture");
    TEST_ASSERT_EQ(ttf_test_lru_insert_sample(0x00E9, 0, 16, 11), 1,
                   "inserted sample glyph into LRU fixture");
    TEST_ASSERT_EQ(ttf_test_lru_lookup_sample(0x00E9, 0, 16, &adv), 1,
                   "lookup finds sample glyph before eviction");
    TEST_ASSERT_EQ(adv, 11, "lookup returned matching glyph advance");

    freed = ttf_glyph_cache_evict();
    TEST_ASSERT_EQ(freed, pages, "ttf_glyph_cache_evict released exact LRU page count");
    TEST_ASSERT_EQ(ttf_glyph_cache_evict(), 0u,
                   "second ttf_glyph_cache_evict is idempotent and returns 0");
    TEST_ASSERT_EQ(ttf_test_lru_lookup_sample(0x00E9, 0, 16, &adv), 0,
                   "lookup after eviction safely returns miss");

    /* Verify glyph LRU cache restores cleanly after NORMAL recovery and
     * resumes serving non-ASCII glyph cache hits. */
    TEST_ASSERT_EQ(ttf_glyph_cache_restore(), pages,
                   "ttf_glyph_cache_restore reallocates exact LRU page count");
    TEST_ASSERT_EQ(ttf_test_lru_insert_sample(0x00E9, 0, 16, 11), 1,
                   "insert succeeds after glyph cache restore");
    adv = 0;
    TEST_ASSERT_EQ(ttf_test_lru_lookup_sample(0x00E9, 0, 16, &adv), 1,
                   "lookup hits resume after glyph cache restore");
    TEST_ASSERT_EQ(adv, 11, "restored glyph cache returned matching advance");
    TEST_ASSERT_EQ(ttf_glyph_cache_evict(), pages,
                   "cleanup evicts restored test LRU fixture");
}

/* ---- Test 8: Concurrent NORMAL-priority free wakes HIGH-priority waiter -- */

struct freer_ctx {
    uintptr_t    reserved_frame;
    volatile int ready;
    volatile int go;
    volatile int done;
    volatile int saw_waiting;   /* it ran while the allocator was blocked */
    volatile int clock_stopped; /* its stall ended on the turn count */
    uint32_t     target_pid;
    uint32_t     target_tid;
};

/* Static storage so the helper thread can never dereference expired stack. */
static struct freer_ctx s_fctx;

static void test_freer_thread(void *arg)
{
    struct freer_ctx *ctx = (struct freer_ctx *)arg;
    uint64_t t0;
    uint32_t turns = 0;

    __atomic_store_n(&ctx->ready, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&ctx->go, __ATOMIC_ACQUIRE))
        yield();

    t0 = test_independent_ns((int *)0); /* 15 ms controlled stall */
    do {
        if (++turns >= 10000000u) {
            __atomic_store_n(&ctx->clock_stopped, 1, __ATOMIC_RELEASE);
            break;
        }
        if (mm_pressure_test_is_thread_waiting(ctx->target_pid, ctx->target_tid))
            __atomic_store_n(&ctx->saw_waiting, 1, __ATOMIC_RELEASE);
        yield();
    } while (test_independent_ns((int *)0) - t0 < 15000000ULL);

    if (ctx->reserved_frame) {
        (void)pmm_free_frame(ctx->reserved_frame);
        ctx->reserved_frame = 0;
    }
    __atomic_store_n(&ctx->done, 1, __ATOMIC_RELEASE);
}

/* Helper kthread that drops heartbeat resolution 2000 Hz -> 64 Hz ONLY AFTER
 * the specific target allocator (pid, tid) is live in s_waitq[] (THREAD_BLOCKED). */
static volatile int      s_res_ready;
static volatile int      s_res_go;
static volatile uint32_t s_res_target_pid;
static volatile uint32_t s_res_target_tid;
static volatile uint32_t s_res_after_release;
static volatile uint64_t s_res_release_ns;
static volatile int      s_res_fired;

static void test_res_slowdown_thread(void *arg)
{
    uint64_t deadline;
    uint32_t actual = 0;
    uint32_t tpid;
    uint32_t ttid;

    (void)arg;
    __atomic_store_n(&s_res_ready, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&s_res_go, __ATOMIC_ACQUIRE))
        yield();

    tpid = __atomic_load_n(&s_res_target_pid, __ATOMIC_ACQUIRE);
    ttid = __atomic_load_n(&s_res_target_tid, __ATOMIC_ACQUIRE);

    /* Synchronize directly on the specific blocked allocator in s_waitq[]. */
    deadline = mono_ns() + 100000000ULL;
    while (!mm_pressure_test_is_thread_waiting(tpid, ttid) && mono_ns() < deadline)
        yield();

    if (mm_pressure_test_is_thread_waiting(tpid, ttid)) {
        (void)KeSetTimerResolution(TIMER_RES_MINIMUM, 0, &actual);
        __atomic_store_n(&s_res_after_release, actual, __ATOMIC_RELEASE);
        __atomic_store_n(&s_res_release_ns, mono_ns(), __ATOMIC_RELEASE);
        __atomic_store_n(&s_res_fired, 1, __ATOMIC_RELEASE);
    }
}

static void test_pressure_blocking_alloc_and_psi(void)
{
    uintptr_t frame;
    quota_stall_snapshot_t before;
    quota_stall_snapshot_t after;

    /* 1. Fast path succeeds immediately without stalling. */
    frame = pmm_alloc_frame_wait(50u);
    TEST_ASSERT(frame != 0, "pmm_alloc_frame_wait fast path returns a frame");
    if (frame)
        (void)pmm_free_frame(frame);

    /* 2. Raised IRQL (DISPATCH_LEVEL) fails fast without reclaiming or sleeping. */
    {
        KIRQL old_irql;
        uint64_t t0, t1;
        uint64_t waits_before = mm_pressure_test_get_wait_entries();
        uint64_t flushes_before = mm_pressure_test_get_async_flushes();

        mm_pressure_test_force_miss_set(1);
        KeRaiseIrql(DISPATCH_LEVEL, &old_irql);
        t0 = uptime_ns();
        frame = pmm_alloc_frame_wait(100u);
        t1 = uptime_ns();
        KeLowerIrql(old_irql);
        mm_pressure_test_force_miss_set(0);

        if (frame)
            (void)pmm_free_frame(frame);

        TEST_ASSERT_EQ((uint64_t)frame, 0ULL,
                       "pmm_alloc_frame_wait fails fast at DISPATCH_LEVEL");
        TEST_ASSERT_EQ(mm_pressure_test_get_wait_entries(), waits_before,
                       "DISPATCH_LEVEL miss skipped blocking wait");
        TEST_ASSERT_EQ(mm_pressure_test_get_async_flushes(), flushes_before,
                       "DISPATCH_LEVEL miss skipped async disk flush");
        TEST_ASSERT((t1 - t0) < 25000000ULL,
                    "DISPATCH_LEVEL fail-fast did not sleep");
    }

    if (!mm_pressure_is_ready())
        return;

    /* 3. QUOTA_STALL_MEM domain is declared instrumented. */
    TEST_ASSERT_EQ(quota_stall_get(QUOTA_STALL_MEM, &before), 0,
                   "quota_stall_get(QUOTA_STALL_MEM) succeeds");
    TEST_ASSERT_EQ((int)before.instrumented, 1,
                   "QUOTA_STALL_MEM is declared instrumented by mm_pressure_init");

    /* 4. Timed wait under persistent miss across a REAL mid-wait
     *    KeSetTimerResolution slowdown (2000 Hz -> 64 Hz): synchronizes the
     *    helper on actual THREAD_BLOCKED entry, checks observed rates, and
     *    measures elapsed time with precise mono_ns(). */
    {
        uint64_t t0, t1, ind0, ind1;
        uint64_t blocked_before = mm_pressure_test_get_blocked_entries();
        uint32_t actual_res = 0;
        int raised_res = (KeSetTimerResolution(TIMER_RES_MINIMUM, 1, &actual_res) == STATUS_SUCCESS &&
                          actual_res == TIMER_RES_MINIMUM);
        int rtid = -1;

        if (raised_res) {
            struct task *cur = task_current();
            struct thread *thr = thread_current();
            __atomic_store_n(&s_res_ready, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_res_go, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_res_target_pid, cur ? cur->pid : 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&s_res_target_tid, thr ? thr->id : 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&s_res_after_release, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&s_res_release_ns, 0ULL, __ATOMIC_RELEASE);
            __atomic_store_n(&s_res_fired, 0, __ATOMIC_RELEASE);
            rtid = kthread_create(test_res_slowdown_thread, (void *)0, 16384u);
            TEST_ASSERT(rtid >= 0, "spawned mid-wait timer-resolution slowdown helper");
            if (rtid >= 0) {
                while (!__atomic_load_n(&s_res_ready, __ATOMIC_ACQUIRE))
                    yield();
            }
        }

        pmm_alloc_fail_max_injections_set(1000u);
        pmm_alloc_fail_countdown_set(1u);
        if (rtid >= 0)
            __atomic_store_n(&s_res_go, 1, __ATOMIC_RELEASE);
        int ind_ok = 0;
        uint64_t entry_ns, deadline_ns = 0ULL;

        __atomic_store_n(&s_entry_ns, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&s_entry_thread, thread_current(), __ATOMIC_RELEASE);
        mm_pressure_test_set_initial_hook(test_note_entry_ns, (void *)0);
        (void)mm_pressure_test_armed_past_ns(1);
        t0 = mono_ns();
        ind0 = test_independent_ns(&ind_ok);
        frame = pmm_alloc_frame_wait_budget(40u, &deadline_ns);
        ind1 = test_independent_ns((int *)0);
        t1 = mono_ns();
        mm_pressure_test_set_initial_hook((mm_pressure_test_hook_t)0, (void *)0);
        __atomic_store_n(&s_entry_thread, (struct thread *)0, __ATOMIC_RELEASE);
        entry_ns = __atomic_load_n(&s_entry_ns, __ATOMIC_ACQUIRE);
        pmm_alloc_fail_countdown_clear();
        pmm_alloc_fail_max_injections_clear();

        if (rtid >= 0)
            (void)thread_join((uint32_t)rtid);
        if (raised_res)
            (void)KeSetTimerResolution(TIMER_RES_MINIMUM, 0, &actual_res);

        if (frame)
            (void)pmm_free_frame(frame);
        TEST_ASSERT_EQ((uint64_t)frame, 0ULL,
                       "persistent miss returns 0 on conservative deadline finish");
        TEST_ASSERT(mm_pressure_test_get_blocked_entries() > blocked_before,
                    "timed wait actually entered THREAD_BLOCKED");
        if (raised_res && rtid >= 0) {
            TEST_ASSERT_EQ(__atomic_load_n(&s_res_fired, __ATOMIC_ACQUIRE), 1,
                           "mid-wait resolution slowdown helper ran while target waiter was live");
            TEST_ASSERT(__atomic_load_n(&s_res_release_ns, __ATOMIC_ACQUIRE) <= t1,
                        "resolution slowdown occurred BEFORE target waiter completed");
            TEST_ASSERT_EQ(__atomic_load_n(&s_res_after_release, __ATOMIC_ACQUIRE),
                           (uint32_t)TIMER_RES_DEFAULT,
                           "heartbeat returned to TIMER_RES_DEFAULT (64 Hz) after release");
        } else if (!raised_res) {
            klog(LOG_INFO, "TEST",
                 "pressure: 2000->64 Hz slowdown skipped (timer backend refused 2000 Hz, actual=%u)",
                 (uint64_t)actual_res);
        }
        /* The kernel is judged by what it decides, the deadline and the ticks it
         * waits for, not by how long that took: a busy host holds ticks back, and
         * then neither a count of ticks nor a clock says what the kernel did. */
        TEST_ASSERT(entry_ns >= t0 && deadline_ns >= t0 && deadline_ns <= entry_ns + 40000000ULL,
                    "the deadline is 40 ms after the call");
        TEST_ASSERT_EQ(mm_pressure_test_armed_past_ns(0), 0ULL,
                       "40 ms blocked wait never waits for a tick past its deadline, at 64 Hz too");
        TEST_ASSERT_EQ(mm_pressure_test_ticks_past_ns(2u, 31250000ULL), 0ULL,
                       "two ticks fit in exactly two 64 Hz periods");
        TEST_ASSERT_EQ(mm_pressure_test_ticks_past_ns(2u, 31249999ULL), 1ULL,
                       "and not in a nanosecond less");
        TEST_ASSERT_EQ(mm_pressure_test_sweep_wakes(MM_PRESSURE_MIN_TICK_NS - 1u), 1,
                       "less than a 64 Hz tick before its deadline a waiter is woken");
        TEST_ASSERT_EQ(mm_pressure_test_sweep_wakes(MM_PRESSURE_MIN_TICK_NS), 0,
                       "with a whole tick left it is not");
        if (ind_ok) {
            TEST_ASSERT((ind1 - ind0) <= (t1 - t0) + 1000000ULL,
                        "the clock lost no time across the slowdown, by the independent TSC");
        } else {
            klog(LOG_INFO, "TEST",
                 "pressure: independent TSC check unavailable on active src=%s",
                 mono_clock_source_name());
        }
    }

    /* 5. Multi-waiter broadcast wakeup without signal collapse. */
    {
        uintptr_t run = pmm_alloc_contiguous(2ULL);
        uint64_t gen0;
        int w1, w2;

        TEST_ASSERT(run != 0, "allocated 2 contiguous frames for multi-waiter test");
        if (run) {
            mm_pressure_test_waiters_add(2u);
            gen0 = mm_pressure_test_get_free_gen();
            TEST_ASSERT_EQ(pmm_free_contiguous(run, 2ULL), 2ULL,
                           "freed 2 contiguous frames");
            w1 = mm_pressure_test_wait_gen_once(gen0, 10u);
            w2 = mm_pressure_test_wait_gen_once(gen0, 10u);
            mm_pressure_test_waiters_sub(2u);
            TEST_ASSERT_EQ(w1, 1, "first simultaneous waiter observed generation advance");
            TEST_ASSERT_EQ(w2, 1, "second simultaneous waiter also woke");
        }
    }

    /* 5. Real user_vm_commit production-path stall with a kernel-priority freeing
     *    thread while the allocator runs at REALTIME: proves THREAD_BLOCKED
     *    never starves lower-priority recovery work AND produces a strictly
     *    positive QUOTA_STALL_MEM delta after aggregation. */
    {
        uintptr_t uroot = vmm_create_user_pml4();
        struct task *cur = task_current();
        struct thread *thr = thread_current();
        uint32_t orig_prio = thr ? thr->priority : THREAD_PRIO_NORMAL;
        int tid = -1;

        TEST_ASSERT(uroot != 0, "created temporary user PML4 for production PSI test");
        if (uroot) {
            uintptr_t va = 0;
            int rrc;
            int crc = USER_VM_NOMEM;
            uint64_t waits_before;
            uint64_t fold_ns;

            /* Reserve metadata BEFORE enabling injection so user_vm_commit
             * enters vm_commit_held -> vm_frame_alloc -> pmm_alloc_frame_wait. */
            rrc = user_vm_reserve(uroot, &va, 1ULL, 0,
                                  VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_USER, 0);
            TEST_ASSERT_EQ(rrc, USER_VM_OK, "reserved VM region prior to injection");

            if (rrc == USER_VM_OK) {
                s_fctx.reserved_frame = pmm_alloc_frame();
                __atomic_store_n(&s_fctx.ready, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&s_fctx.go, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&s_fctx.done, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&s_fctx.saw_waiting, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&s_fctx.clock_stopped, 0, __ATOMIC_RELEASE);
                s_fctx.target_pid = cur ? cur->pid : 0u;
                s_fctx.target_tid = thr ? thr->id : 0u;
                TEST_ASSERT(s_fctx.reserved_frame != 0, "reserved frame for freer thread");

                (void)quota_stall_get(QUOTA_STALL_MEM, &before);
                waits_before = mm_pressure_test_get_wait_entries();

                /* The helper keeps the kernel-thread level sys_wq has, so neither
                 * starves the other. Only REALTIME is above it: HIGH maps below
                 * that level (sched_prio_from_nt). */
                tid = kthread_create(test_freer_thread, &s_fctx, 16384u);
                TEST_ASSERT(tid >= 0, "spawned the freeing kthread");
                if (tid >= 0) {
                    while (!__atomic_load_n(&s_fctx.ready, __ATOMIC_ACQUIRE))
                        yield();

                    if (cur && thr)
                        thread_set_priority(cur->pid, thr->id, THREAD_PRIO_REALTIME);

                    /* Fail initial attempt + pre-block recheck (2 fires); 3rd
                     * attempt after freer wakes us succeeds cleanly on any CPU. */
                    pmm_alloc_fail_max_injections_set(2u);
                    pmm_alloc_fail_countdown_set(1u);
                    __atomic_store_n(&s_fctx.go, 1, __ATOMIC_RELEASE);

                    crc = user_vm_commit(uroot, va, 1ULL,
                                         VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_USER);

                    if (cur && thr)
                        thread_set_priority(cur->pid, thr->id, orig_prio);
                    pmm_alloc_fail_countdown_clear();
                    pmm_alloc_fail_max_injections_clear();

                    (void)thread_join((uint32_t)tid);
                }

                if (s_fctx.reserved_frame) {
                    (void)pmm_free_frame(s_fctx.reserved_frame);
                    s_fctx.reserved_frame = 0;
                }

                fold_ns = uptime_ns() + QUOTA_STALL_UPDATE_NS + 1000000ULL;
                quota_stall_test_set_clock(fold_ns);
                (void)quota_stall_aggregate();
                quota_stall_test_set_clock(0ULL);
                (void)quota_stall_get(QUOTA_STALL_MEM, &after);

                TEST_ASSERT_EQ(__atomic_load_n(&s_fctx.done, __ATOMIC_ACQUIRE), 1,
                               "the lower-priority freeing thread ran and completed");
                TEST_ASSERT_EQ(__atomic_load_n(&s_fctx.clock_stopped, __ATOMIC_ACQUIRE), 0,
                               "its stall ended by the clock, not by the turn count");
                TEST_ASSERT_EQ(__atomic_load_n(&s_fctx.saw_waiting, __ATOMIC_ACQUIRE), 1,
                               "and it ran while the allocator was blocked");
                TEST_ASSERT(mm_pressure_test_get_wait_entries() > waits_before,
                            "user_vm_commit actually entered pmm_alloc_frame_wait blocking path");
                TEST_ASSERT_EQ(crc, USER_VM_OK,
                               "user_vm_commit succeeded after reclaim wakeup");
                TEST_ASSERT(after.some_total_ns > before.some_total_ns,
                            "production user_vm_commit stall accrued positive QUOTA_STALL_MEM delta");
            }

            vmm_destroy_user_pml4(uroot);
        }
    }
    test_pressure_wait_for_flush();
}

void test_register_pressure(void)
{
    test_suite_register_cat("pressure_classify", test_pressure_classify_thresholds, TEST_CAT_MM);
    test_suite_register_cat("pressure_hysteresis", test_pressure_hysteresis_up_down, TEST_CAT_MM);
    test_suite_register_cat("pressure_per_thresh", test_pressure_per_threshold_qualification, TEST_CAT_MM);
    test_suite_register_cat("pressure_callbacks", test_pressure_callbacks_and_cap, TEST_CAT_MM);
    test_suite_register_cat("pressure_wq_recovery", test_pressure_wq_exhaustion_recovery, TEST_CAT_MM);
    test_suite_register_cat("pressure_timer_res", test_pressure_timer_resolution_resilience, TEST_CAT_MM);
    test_suite_register_cat("pressure_glyph_evict", test_pressure_glyph_evict_fixture, TEST_CAT_MM);
    test_suite_register_cat("pressure_blocking_alloc", test_pressure_blocking_alloc_and_psi, TEST_CAT_MM);
}

#endif /* KERNEL_TESTS */
