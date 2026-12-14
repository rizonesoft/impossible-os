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
#include "kernel/timer.h"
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
static volatile uint32_t s_norm_seq;

static void test_cb_norm(mm_pressure_level_t level)
{
    uint32_t seq = __atomic_add_fetch(&s_order_seq, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s_cb_norm_calls, 1u, __ATOMIC_RELAXED);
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
    __atomic_fetch_add(&s_cb_crit_calls, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_cb_crit_last, (int)level, __ATOMIC_RELAXED);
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
    int h_norm, h_high;
    uint32_t i;

    mm_pressure_test_save_and_reset(&saved);
    __atomic_store_n(&s_cb_norm_calls, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_cb_high_calls, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_order_seq, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_high_seq, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_norm_seq, 0u, __ATOMIC_RELAXED);

    h_norm = mm_pressure_register(MM_PRESSURE_NORMAL, test_cb_norm);
    h_high = mm_pressure_register(MM_PRESSURE_HIGH, test_cb_high);
    TEST_ASSERT(h_norm >= 0 && h_high >= 0,
                "registered NORMAL and HIGH callbacks for saturation test");

    /* Simulate sys_wq saturation across HIGH followed by NORMAL recovery. */
    mm_pressure_test_fail_enqueue_set(1);
    for (i = 0; i < MM_PRESSURE_HYSTERESIS_TICKS; i++)
        (void)mm_pressure_sample(MM_PRESSURE_THRESH_HIGH_FRAMES - 1ULL);
    for (i = 0; i < MM_PRESSURE_HYSTERESIS_TICKS; i++)
        (void)mm_pressure_sample(MM_PRESSURE_THRESH_LOW_FRAMES + 100ULL);

    TEST_ASSERT_EQ(mm_pressure_test_is_dispatch_queued(), 0,
                   "enqueue failure cleared s_dispatch_queued instead of wedging");
    TEST_ASSERT_EQ(mm_pressure_test_pending_count(), 2u,
                   "both HIGH and NORMAL transitions preserved in FIFO ring");

    /* Restore admission and drain: HIGH must deliver first, then NORMAL. */
    mm_pressure_test_fail_enqueue_set(0);
    mm_pressure_dispatch_pending();

    TEST_ASSERT_EQ(__atomic_load_n(&s_cb_high_calls, __ATOMIC_RELAXED), 1u,
                   "HIGH callback was NOT overwritten by subsequent NORMAL");
    TEST_ASSERT_EQ(__atomic_load_n(&s_cb_norm_calls, __ATOMIC_RELAXED), 2u,
                   "NORMAL-level observer saw both HIGH and NORMAL transitions");
    TEST_ASSERT(__atomic_load_n(&s_high_seq, __ATOMIC_RELAXED) > 0u &&
                __atomic_load_n(&s_norm_seq, __ATOMIC_RELAXED) >
                __atomic_load_n(&s_high_seq, __ATOMIC_RELAXED),
                "HIGH delivered before NORMAL in FIFO order");
    TEST_ASSERT_EQ(mm_pressure_test_pending_count(), 0u,
                   "pending ring empty after dispatch");

    (void)mm_pressure_unregister(h_norm);
    (void)mm_pressure_unregister(h_high);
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

    mm_pressure_test_restore(&saved);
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
}

/* ---- Test 8: Concurrent lower-priority free wakes high-priority waiter --- */

struct lowprio_freer_ctx {
    uintptr_t         reserved_frame;
    volatile int      started;
    volatile int      done;
};

static void test_lowprio_freer_thread(void *arg)
{
    struct lowprio_freer_ctx *ctx = (struct lowprio_freer_ctx *)arg;
    uint64_t stop = uptime_ns() + 15000000ULL; /* 15 ms controlled stall */

    __atomic_store_n(&ctx->started, 1, __ATOMIC_RELEASE);
    while (uptime_ns() < stop)
        yield();

    /* Release the PMM fault injection and free a frame to wake the waiter. */
    pmm_alloc_fail_countdown_clear();
    pmm_alloc_fail_max_injections_clear();
    if (ctx->reserved_frame) {
        (void)pmm_free_frame(ctx->reserved_frame);
        ctx->reserved_frame = 0;
    }
    __atomic_store_n(&ctx->done, 1, __ATOMIC_RELEASE);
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

    /* 2. Raised IRQL (DISPATCH_LEVEL) fails fast without sleeping. */
    {
        KIRQL old_irql;
        uint64_t t0, t1;

        pmm_alloc_fail_max_injections_set(1u);
        pmm_alloc_fail_countdown_set(1u);
        KeRaiseIrql(DISPATCH_LEVEL, &old_irql);
        t0 = uptime_ns();
        frame = pmm_alloc_frame_wait(100u);
        t1 = uptime_ns();
        KeLowerIrql(old_irql);
        pmm_alloc_fail_countdown_clear();
        pmm_alloc_fail_max_injections_clear();

        TEST_ASSERT_EQ((uint64_t)frame, 0ULL,
                       "pmm_alloc_frame_wait fails fast at DISPATCH_LEVEL");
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

    /* 4. Multi-waiter broadcast wakeup without signal collapse. */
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

    /* 5. Real user_vm production-path stall with LOWER-priority freeing thread:
     *    proves THREAD_BLOCKED never starves lower-priority recovery work AND
     *    produces a strictly positive QUOTA_STALL_MEM delta after aggregation. */
    {
        uintptr_t uroot = vmm_create_user_pml4();
        struct task *cur = task_current();
        struct thread *thr = thread_current();
        uint32_t orig_prio = thr ? thr->priority : THREAD_PRIO_NORMAL;
        struct lowprio_freer_ctx fctx;
        int tid;

        TEST_ASSERT(uroot != 0, "created temporary user PML4 for production PSI test");
        if (uroot) {
            uintptr_t va = 0;
            int vrc;
            uint64_t fold_ns;

            fctx.reserved_frame = pmm_alloc_frame();
            fctx.started = 0;
            fctx.done = 0;
            TEST_ASSERT(fctx.reserved_frame != 0, "reserved frame for lower-prio freer");

            (void)quota_stall_get(QUOTA_STALL_MEM, &before);

            /* Raise current thread priority above the freeing kthread so a
             * runnable yield-loop would starve the freer, while THREAD_BLOCKED
             * lets the lower-priority freer run immediately. */
            if (cur && thr)
                thread_set_priority(cur->pid, thr->id, THREAD_PRIO_HIGH);

            tid = kthread_create(test_lowprio_freer_thread, &fctx, 16384u);
            TEST_ASSERT(tid >= 0, "spawned lower-priority freeing kthread");
            if (tid >= 0 && cur)
                thread_set_priority(cur->pid, (uint32_t)tid, THREAD_PRIO_LOW);

            /* Inject exhaustion scoped to this task's user_vm_reserve commit. */
            pmm_alloc_fail_max_injections_set(1000u);
            pmm_alloc_fail_countdown_set(1u);

            vrc = user_vm_reserve(uroot, &va, 1ULL, 1,
                                  VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_USER);

            /* Restore priority BEFORE draining the freer thread so cleanup
             * can never starve the lower-priority kthread. */
            if (cur && thr)
                thread_set_priority(cur->pid, thr->id, orig_prio);
            pmm_alloc_fail_countdown_clear();
            pmm_alloc_fail_max_injections_clear();

            {
                uint64_t wait_end = uptime_ns() + 200000000ULL;
                while (tid >= 0 && !__atomic_load_n(&fctx.done, __ATOMIC_ACQUIRE) &&
                       uptime_ns() < wait_end) {
                    yield();
                }
            }

            if (fctx.reserved_frame)
                (void)pmm_free_frame(fctx.reserved_frame);

            /* Force PSI window aggregation and verify strictly positive delta. */
            fold_ns = uptime_ns() + QUOTA_STALL_UPDATE_NS + 1000000ULL;
            quota_stall_test_set_clock(fold_ns);
            (void)quota_stall_aggregate();
            quota_stall_test_set_clock(0ULL);
            (void)quota_stall_get(QUOTA_STALL_MEM, &after);

            TEST_ASSERT_EQ(__atomic_load_n(&fctx.done, __ATOMIC_ACQUIRE), 1,
                           "lower-priority freeing thread was not starved");
            TEST_ASSERT_EQ(vrc, USER_VM_OK,
                           "user_vm_reserve succeeded after lower-priority reclaim wake");
            TEST_ASSERT(after.some_total_ns > before.some_total_ns,
                        "production user_vm stall produced strictly positive QUOTA_STALL_MEM delta");

            vmm_destroy_user_pml4(uroot);
        }
    }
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
