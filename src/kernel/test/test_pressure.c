/* ============================================================================
 * test_pressure.c -- Unit tests for Memory Pressure Notifications & Reclaim
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/mm/pressure.h"
#include "kernel/mm/pmm.h"
#include "kernel/quota/quota_stall.h"
#include "kernel/sched/irql.h"
#include "kernel/timer.h"
#include "font_mgr.h"

/* ---- Shared callback test counters --------------------------------------- */

static volatile uint32_t s_cb_low_calls;
static volatile uint32_t s_cb_high_calls;
static volatile uint32_t s_cb_crit_calls;
static volatile int      s_cb_low_last;
static volatile int      s_cb_high_last;
static volatile int      s_cb_crit_last;
static volatile uint32_t s_mock_slab_calls;

static void test_cb_low(mm_pressure_level_t level)
{
    __atomic_fetch_add(&s_cb_low_calls, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_cb_low_last, (int)level, __ATOMIC_RELAXED);
    /* Verify lock is NOT held when callback runs: lock-free query works. */
    (void)mm_pressure_get_level();
}

static void test_cb_high(mm_pressure_level_t level)
{
    __atomic_fetch_add(&s_cb_high_calls, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_cb_high_last, (int)level, __ATOMIC_RELAXED);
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

    /* 4 ticks below HIGH must NOT transition yet. */
    for (i = 0; i < (MM_PRESSURE_HYSTERESIS_TICKS - 1u); i++) {
        lvl = mm_pressure_sample(high_frames);
        if (lvl != MM_PRESSURE_NORMAL)
            premature_up++;
    }
    TEST_ASSERT_EQ(premature_up, 0, "4 ticks below HIGH stays NORMAL");

    /* 1 normal tick resets the streak (jitter protection). */
    lvl = mm_pressure_sample(norm_frames);
    TEST_ASSERT_EQ((int)lvl, (int)MM_PRESSURE_NORMAL, "jitter tick keeps NORMAL");

    for (i = 0; i < (MM_PRESSURE_HYSTERESIS_TICKS - 1u); i++) {
        lvl = mm_pressure_sample(high_frames);
        if (lvl != MM_PRESSURE_NORMAL)
            premature_up++;
    }
    TEST_ASSERT_EQ(premature_up, 0, "4 ticks after jitter reset still stays NORMAL");

    /* 5th consecutive tick below HIGH transitions to HIGH. */
    lvl = mm_pressure_sample(high_frames);
    TEST_ASSERT_EQ((int)lvl, (int)MM_PRESSURE_HIGH, "5th consecutive HIGH tick transitions to HIGH");
    TEST_ASSERT_EQ((int)mm_pressure_get_level(), (int)MM_PRESSURE_HIGH,
                   "mm_pressure_get_level matches HIGH");

    /* Recovery: 4 ticks at NORMAL must stay HIGH. */
    for (i = 0; i < (MM_PRESSURE_HYSTERESIS_TICKS - 1u); i++) {
        lvl = mm_pressure_sample(norm_frames);
        if (lvl != MM_PRESSURE_HIGH)
            premature_down++;
    }
    TEST_ASSERT_EQ(premature_down, 0, "4 recovery ticks stays HIGH");

    /* 5th consecutive tick at NORMAL returns to NORMAL. */
    lvl = mm_pressure_sample(norm_frames);
    TEST_ASSERT_EQ((int)lvl, (int)MM_PRESSURE_NORMAL, "5th recovery tick returns to NORMAL");

    mm_pressure_test_restore(&saved);
}

/* ---- Test 3: Per-threshold qualification on mixed-severity samples ------- */

static void test_pressure_per_threshold_qualification(void)
{
    mm_pressure_test_state_t saved;
    uint64_t f_63m = MM_PRESSURE_THRESH_LOW_FRAMES - 256ULL;   /* 63 MiB (LOW)      */
    uint64_t f_3m  = MM_PRESSURE_THRESH_CRIT_FRAMES - 256ULL;  /*  3 MiB (CRITICAL) */
    uint64_t f_20m = MM_PRESSURE_THRESH_HIGH_FRAMES + 1024ULL; /* 20 MiB (LOW)      */
    mm_pressure_level_t lvl = MM_PRESSURE_NORMAL;
    uint32_t i;

    mm_pressure_test_save_and_reset(&saved);

    /* 4 samples at 63 MiB + 1 sample at 3 MiB qualifies LOW only, NOT CRITICAL. */
    for (i = 0; i < 4u; i++)
        lvl = mm_pressure_sample(f_63m);
    TEST_ASSERT_EQ((int)lvl, (int)MM_PRESSURE_NORMAL, "4 ticks at 63 MiB stays NORMAL");

    lvl = mm_pressure_sample(f_3m);
    TEST_ASSERT_EQ((int)lvl, (int)MM_PRESSURE_LOW,
                   "4x 63 MiB + 1x 3 MiB qualifies LOW only, not CRITICAL");

    /* 3 more ticks at 3 MiB (4 total below 16 MiB / 4 MiB) stays LOW. */
    for (i = 0; i < 3u; i++)
        lvl = mm_pressure_sample(f_3m);
    TEST_ASSERT_EQ((int)lvl, (int)MM_PRESSURE_LOW,
                   "4 ticks at 3 MiB still stays LOW before 5th tick");

    /* 5th consecutive tick at 3 MiB qualifies both HIGH and CRITICAL. */
    lvl = mm_pressure_sample(f_3m);
    TEST_ASSERT_EQ((int)lvl, (int)MM_PRESSURE_CRITICAL,
                   "5 consecutive ticks at 3 MiB transitions to CRITICAL");

    /* Partial recovery: 5 ticks at 20 MiB recovers to LOW, NOT NORMAL. */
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

    /* Invalid arguments rejected. */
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

    /* Drive to LOW and dispatch synchronously at PASSIVE_LEVEL. */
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

    /* Drive to HIGH and dispatch. */
    for (i = 0; i < MM_PRESSURE_HYSTERESIS_TICKS; i++)
        (void)mm_pressure_sample(MM_PRESSURE_THRESH_HIGH_FRAMES - 1ULL);
    mm_pressure_dispatch_pending();

    TEST_ASSERT_EQ(__atomic_load_n(&s_cb_low_calls, __ATOMIC_RELAXED), 2u,
                   "LOW callback fired on HIGH transition");
    TEST_ASSERT_EQ(__atomic_load_n(&s_cb_high_calls, __ATOMIC_RELAXED), 1u,
                   "HIGH callback fired once on HIGH transition");
    TEST_ASSERT_EQ(__atomic_load_n(&s_cb_crit_calls, __ATOMIC_RELAXED), 0u,
                   "CRITICAL callback did not fire on HIGH");

    /* Register mock SLAB reaper and drive to CRITICAL. */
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

    /* Verify static 32-slot table cap and clean unregister. */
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

/* ---- Test 5: Isolated PMM-backed glyph LRU cache eviction ---------------- */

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

/* ---- Test 6: Blocking allocation, publish-then-recheck, IRQL, PSI -------- */

struct race_free_ctx {
    uintptr_t reserved_frame;
    int       freed;
};

static void test_before_wait_free_hook(void *ctx)
{
    struct race_free_ctx *rc = (struct race_free_ctx *)ctx;
    if (rc && rc->reserved_frame && !rc->freed) {
        rc->freed = 1;
        (void)pmm_free_frame(rc->reserved_frame);
        rc->reserved_frame = 0;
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
        TEST_ASSERT((t1 - t0) < 50000000ULL,
                    "DISPATCH_LEVEL fail-fast did not sleep");
    }

    if (!mm_pressure_is_ready())
        return;

    /* 3. QUOTA_STALL_MEM domain is declared instrumented. */
    TEST_ASSERT_EQ(quota_stall_get(QUOTA_STALL_MEM, &before), 0,
                   "quota_stall_get(QUOTA_STALL_MEM) succeeds");
    TEST_ASSERT_EQ((int)before.instrumented, 1,
                   "QUOTA_STALL_MEM is declared instrumented by mm_pressure_init");

    /* 4. Publish-then-recheck race: frame freed between initial alloc failure
     *    and waiter registration is caught immediately on the mandatory recheck. */
    {
        struct race_free_ctx rctx;
        rctx.reserved_frame = pmm_alloc_frame();
        rctx.freed = 0;
        TEST_ASSERT(rctx.reserved_frame != 0, "reserved frame for race test");

        /* Fail only the initial pmm_alloc_frame(); recheck after publish succeeds. */
        pmm_alloc_fail_max_injections_set(1u);
        pmm_alloc_fail_countdown_set(1u);
        mm_pressure_test_set_before_wait_hook(test_before_wait_free_hook, &rctx);

        frame = pmm_alloc_frame_wait(100u);

        mm_pressure_test_set_before_wait_hook((mm_pressure_test_hook_t)0, (void *)0);
        pmm_alloc_fail_countdown_clear();
        pmm_alloc_fail_max_injections_clear();

        TEST_ASSERT_EQ(rctx.freed, 1, "race hook freed frame before waiter publish");
        TEST_ASSERT(frame != 0, "mandatory recheck after waiter publish caught freed frame");
        if (frame)
            (void)pmm_free_frame(frame);
        if (rctx.reserved_frame)
            (void)pmm_free_frame(rctx.reserved_frame);
    }

    /* 5. Bounded timeout with persistent allocation failure: deadline respected
     *    (async disk flush does not blow timeout_ms) and stall exits cleanly. */
    {
        uint64_t t0, t1;
        uint64_t flushes_before = mm_pressure_test_get_async_flushes();

        (void)quota_stall_get(QUOTA_STALL_MEM, &before);
        pmm_alloc_fail_max_injections_set(1000u);
        pmm_alloc_fail_countdown_set(1u);

        t0 = uptime_ns();
        frame = pmm_alloc_frame_wait(30u);
        t1 = uptime_ns();

        pmm_alloc_fail_countdown_clear();
        pmm_alloc_fail_max_injections_clear();
        (void)quota_stall_get(QUOTA_STALL_MEM, &after);

        TEST_ASSERT_EQ((uint64_t)frame, 0ULL,
                       "persistent exhaustion returns 0 after timeout");
        TEST_ASSERT((t1 - t0) < 500000000ULL,
                    "blocking alloc respected bounded deadline");
        TEST_ASSERT(after.some_total_ns >= before.some_total_ns,
                    "QUOTA_STALL_MEM cumulative counter monotonic across stall");
        TEST_ASSERT(mm_pressure_test_get_async_flushes() >= flushes_before,
                    "async disk flush counter monotonic");
    }
}

void test_register_pressure(void)
{
    test_suite_register_cat("pressure_classify", test_pressure_classify_thresholds, TEST_CAT_MM);
    test_suite_register_cat("pressure_hysteresis", test_pressure_hysteresis_up_down, TEST_CAT_MM);
    test_suite_register_cat("pressure_per_thresh", test_pressure_per_threshold_qualification, TEST_CAT_MM);
    test_suite_register_cat("pressure_callbacks", test_pressure_callbacks_and_cap, TEST_CAT_MM);
    test_suite_register_cat("pressure_glyph_evict", test_pressure_glyph_evict_fixture, TEST_CAT_MM);
    test_suite_register_cat("pressure_blocking_alloc", test_pressure_blocking_alloc_and_psi, TEST_CAT_MM);
}

#endif /* KERNEL_TESTS */
