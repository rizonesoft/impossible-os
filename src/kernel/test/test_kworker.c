/* ============================================================================
 * test_kworker.c -- system worker thread pool (kworker) unit tests
 *
 * Deterministic tests of the register/unregister/rundown logic. Each entry is
 * registered with a huge period (1 hour) so the live boot-started kworker thread
 * never fires it during the brief test window -- these tests exercise the slot
 * table, token validity, and generation-rundown protocol, NOT the firing
 * cadence (that is timing-sensitive and validated at runtime on WHPX / bare
 * metal per the section's test checkpoint).
 * ============================================================================ */

#include "kernel/test/test.h"
#include "kernel/test/klog_suppress.h"
#include "kernel/sched/kworker.h"
#include "kernel/sched/irql.h"
#include "kernel/sched/task.h"
#include "kernel/timer.h"

#define KW_TEST_PERIOD_MS  (3600u * 1000u)   /* 1 hour -- never fires in-test */

static void kw_noop(void *ctx) { (void)ctx; }

/* register validation: NULL fn, period 0, and the happy path. */
static void test_kworker_register_validation(void)
{
    int bad_fn  = kworker_register((kworker_callback_t)0, (void *)0, KW_TEST_PERIOD_MS);
    int bad_per = kworker_register(kw_noop, (void *)0, 0);
    int ok      = kworker_register(kw_noop, (void *)0, KW_TEST_PERIOD_MS);

    TEST_ASSERT(bad_fn < 0,  "register with NULL fn rejected");
    TEST_ASSERT(bad_per < 0, "register with period 0 rejected");
    TEST_ASSERT(ok >= 0,     "register with valid args returns a token");
    TEST_ASSERT_EQ((uint64_t)kworker_unregister(ok), 0u, "unregister of a live token succeeds");
}

/* unregistering a token twice: the second call sees an inactive slot. */
static void test_kworker_stale_token(void)
{
    int t = kworker_register(kw_noop, (void *)0, KW_TEST_PERIOD_MS);
    TEST_ASSERT(t >= 0, "registered");
    TEST_ASSERT_EQ((uint64_t)kworker_unregister(t), 0u, "first unregister succeeds");
    TEST_ASSERT(kworker_unregister(t) < 0, "second unregister of the same token fails (inactive)");
}

/* generation rundown: a slot reused by a new registration rejects the OLD
 * token (generation mismatch), so a stale token can never cancel the new entry. */
static void test_kworker_generation(void)
{
    int t1 = kworker_register(kw_noop, (void *)0, KW_TEST_PERIOD_MS);
    TEST_ASSERT(t1 >= 0, "first register");
    TEST_ASSERT_EQ((uint64_t)kworker_unregister(t1), 0u, "unregister t1");

    int t2 = kworker_register(kw_noop, (void *)0, KW_TEST_PERIOD_MS);
    TEST_ASSERT(t2 >= 0, "re-register (reuses the freed slot)");
    TEST_ASSERT(t2 != t1, "reused slot yields a DIFFERENT token (generation bumped)");
    TEST_ASSERT(kworker_unregister(t1) < 0, "the stale t1 token cannot cancel the new entry");
    TEST_ASSERT_EQ((uint64_t)kworker_unregister(t2), 0u, "t2 unregisters cleanly");
}

/* slot exhaustion: fill every FREE slot until the table is full (other slots
 * may already be taken by boot-registered monitors, e.g. the SecureBoot drift
 * monitor), then the next register fails, and freeing one slot lets a
 * registration succeed again. */
static void test_kworker_slot_exhaustion(void)
{
    int tokens[KWORKER_MAX_ENTRIES];
    uint32_t n = 0, i;
    int tok;

    while (n < KWORKER_MAX_ENTRIES) {
        tok = kworker_register(kw_noop, (void *)0, KW_TEST_PERIOD_MS);
        if (tok < 0)
            break;
        tokens[n++] = tok;
    }
    TEST_ASSERT(n >= 1, "at least one slot was free to fill");
    TEST_ASSERT(kworker_register(kw_noop, (void *)0, KW_TEST_PERIOD_MS) < 0,
                "registration on a full table fails");

    TEST_ASSERT_EQ((uint64_t)kworker_unregister(tokens[0]), 0u, "free one slot");
    tokens[0] = kworker_register(kw_noop, (void *)0, KW_TEST_PERIOD_MS);
    TEST_ASSERT(tokens[0] >= 0, "registration succeeds after a slot is freed");

    for (i = 0; i < n; i++)
        kworker_unregister(tokens[i]);
}

/* last-fire accessor on a stale/invalid token returns 0. */
static void test_kworker_last_fire_invalid(void)
{
    int t = kworker_register(kw_noop, (void *)0, KW_TEST_PERIOD_MS);
    TEST_ASSERT(t >= 0, "registered");
    kworker_unregister(t);
    TEST_ASSERT_EQ(kworker_last_fire_ns(t), 0u, "last_fire_ns on a stale token is 0");
    TEST_ASSERT_EQ(kworker_last_fire_ns(-1), 0u, "last_fire_ns on a negative token is 0");
}

/* A maker that refuses the first `left` times; what each call saw. */
static struct {
    volatile uint32_t left, calls, high_irql;
    volatile int ran;                            /* the thread it made runs at once */
    uint64_t at[8];
} kw_maker;

static int kw_make(void)
{
    uint32_t n = kw_maker.calls;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        kw_maker.high_irql = 1;
    if (n < 8u)
        kw_maker.at[n] = uptime_ns();
    if (kw_maker.left) {
        kw_maker.left--;
        kw_maker.calls = n + 1u;
        return -1;
    }
    if (kw_maker.ran)
        kworker_test_start_ran();
    kw_maker.calls = n + 1u;
    return 1;
}

static void kw_maker_set(uint32_t refuse, int ran)
{
    __builtin_memset(&kw_maker, 0, sizeof kw_maker);
    kw_maker.left = refuse;
    kw_maker.ran = ran;
}

static int kw_wait(volatile uint32_t *count, uint32_t want, uint32_t ms)
{
    uint64_t end = uptime_ns() + (uint64_t)ms * 1000000ULL;

    while (*count < want && uptime_ns() < end)
        thread_yield();
    return *count >= want;
}

/* A worker that cannot be made is made later, through the timer and the DPC thread. */
static void test_kworker_start_again(void)
{
    uint32_t wait_after;

    kw_maker_set(3u, 1);
    TEST_KLOG_EXPECT("kworker", "could not be made");
    TEST_ASSERT(kworker_test_start(kw_make, 100u, 200u, 1000u) < 0, "a refused start is reported");
    TEST_ASSERT(kworker_test_start(0, 0u, 0u, 0u) < 0, "asking again reports it too");
    TEST_ASSERT(kw_wait(&kw_maker.calls, 4u, 5000u), "the start is tried until it works");
    TEST_ASSERT_EQ((uint64_t)kw_maker.high_irql, 0u, "and always where a task may be made");
    TEST_ASSERT(kw_maker.at[1] - kw_maker.at[0] >= 100000000ULL, "the first retry waits");
    TEST_ASSERT(kw_maker.at[2] - kw_maker.at[1] >= 200000000ULL, "the second waits twice as long");
    TEST_ASSERT(kw_maker.at[3] - kw_maker.at[2] >= 200000000ULL, "the third waits too");
    wait_after = kworker_test_start_wait_ms();
    TEST_ASSERT_EQ((uint64_t)wait_after, 200u, "and no wait passes the limit");
    TEST_ASSERT_EQ((uint64_t)kworker_test_start(0, 0u, 0u, 1u), 0u, "then the worker is reported running");
    TEST_ASSERT(!kw_wait(&kw_maker.calls, 5u, 500u), "and no second one is made");
    kworker_test_start_end();
}

/* One that was made but has not run yet is waited for, not made again. */
static void test_kworker_start_slow(void)
{
    kw_maker_set(0u, 0);
    TEST_ASSERT(kworker_test_start(kw_make, 50u, 50u, 10u) < 0, "a thread that has not run is not running");
    TEST_ASSERT(!kw_wait(&kw_maker.calls, 2u, 300u), "it is not made a second time");
    TEST_ASSERT(kworker_test_start(0, 0u, 0u, 10u) < 0, "nor by a second caller");
    TEST_ASSERT_EQ((uint64_t)kw_maker.calls, 1u, "one thread was made");
    kworker_test_start_ran();
    TEST_ASSERT_EQ((uint64_t)kworker_test_start(0, 0u, 0u, 1u), 0u, "and it counts once it runs");

    kw_maker_set(0u, 1);
    TEST_ASSERT_EQ((uint64_t)kworker_test_start(kw_make, 50u, 50u, 0u), 0u,
                   "one that ran by the last look is reported running");
    kworker_test_start_end();
}

/* A start that is still being refused can be ended: its timer makes nothing more. */
static void test_kworker_start_ended(void)
{
    kw_maker_set(100u, 0);
    TEST_KLOG_EXPECT("kworker", "could not be made");
    TEST_ASSERT(kworker_test_start(kw_make, 20u, 20u, 1u) < 0, "refused");
    TEST_ASSERT(kw_wait(&kw_maker.calls, 3u, 5000u), "and tried again");
    kworker_test_start_end();
    kw_maker.calls = 0;
    TEST_ASSERT(!kw_wait(&kw_maker.calls, 1u, 200u), "no more once it was ended");
}

static void kw_count(void *ctx)
{
    (*(volatile uint32_t *)ctx)++;
}

/* The machine's own worker runs a job that only waits in its slot. */
static void test_kworker_job_runs(void)
{
    static volatile uint32_t ran;
    int t;

    ran = 0;
    t = kworker_register(kw_count, (void *)&ran, 20u);
    TEST_ASSERT(t >= 0, "registered");
    TEST_ASSERT(kw_wait(&ran, 2u, 5000u), "the job runs, and runs again");
    TEST_ASSERT(kworker_last_fire_ns(t) != 0u, "and says when");
    TEST_ASSERT_EQ((uint64_t)kworker_unregister(t), 0u, "unregistered");
}

void test_register_kworker(void)
{
    test_suite_register_cat("kworker: a worker refused at boot is made later",
                            test_kworker_start_again, TEST_CAT_SCHED);
    test_suite_register_cat("kworker: a worker slow to run is made once",
                            test_kworker_start_slow, TEST_CAT_SCHED);
    test_suite_register_cat("kworker: a start that is ended stays ended",
                            test_kworker_start_ended, TEST_CAT_SCHED);
    test_suite_register_cat("kworker: a registered job runs",
                            test_kworker_job_runs, TEST_CAT_SCHED);
    test_suite_register_cat("kworker: register validation",
                            test_kworker_register_validation, TEST_CAT_SCHED);
    test_suite_register_cat("kworker: stale token rejected",
                            test_kworker_stale_token, TEST_CAT_SCHED);
    test_suite_register_cat("kworker: generation rundown",
                            test_kworker_generation, TEST_CAT_SCHED);
    test_suite_register_cat("kworker: slot exhaustion",
                            test_kworker_slot_exhaustion, TEST_CAT_SCHED);
    test_suite_register_cat("kworker: last_fire_ns invalid token",
                            test_kworker_last_fire_invalid, TEST_CAT_SCHED);
}
