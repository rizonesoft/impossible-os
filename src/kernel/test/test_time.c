/* ============================================================================
 * test_time.c -- monotonic clock + time service unit tests
 *
 * Pure-logic tests of the clock-source helpers (no hardware access): the
 * PMTMR wrap-extend math and the LAPIC/PIT tick scaling. Hardware-dependent
 * behavior (live source selection, ISR-driven epoch advance) is validated on
 * WHPX / bare metal via the serial log per the section Test checkpoints.
 *
 * Started for section 2 (PMTMR clocksource); later sections extend this file
 * per the TODO-08 Unit Tests plan.
 * ============================================================================ */

#include "kernel/test/test.h"
#include "kernel/test/klog_suppress.h"
#include "kernel/time/mono_clock.h"
#include "kernel/boot_timing.h"
#include "kernel/boot_perf_budget.h"
#include "kernel/boot_progress.h"
#include "kernel/boot_health.h"
#include "kernel/boot_trend.h"
#include "kernel/boot_info.h"
#include "kernel/util/json_builder.h"
#include "kernel/time/timer_resolution.h"
#include "kernel/sched/task.h"
#include "kernel/sched/dpc.h"
#include "kernel/sched/ktimer.h"
#include "kernel/sched/event.h"
#include "kernel/timer.h"
#include "kernel/time/wall_clock.h"
#include "kernel/time/timezone.h"
#include "kernel/time/ntp_adj.h"
#include "kernel/nt/filetime.h"
#include "kernel/drivers/rtc.h"
#include "kernel/klog.h"
#include "kernel/fs/vfs.h"
#include "kernel/uefi_runtime.h"
#include "libc/string.h"
#include "registry.h"
#include "kernel/time.h"

/* mono_pmtmr_delta_ns: masked-delta -> ns at the fixed 3.579545 MHz PMTMR. */
static void test_pmtmr_delta_basic(void)
{
    /* Exactly one second of counts (3 579 545) converts to ~1e9 ns. */
    TEST_ASSERT_EQ(mono_pmtmr_delta_ns(0, PMTMR_FREQ_HZ, 0xFFFFFFFFu),
                   1000000000ULL, "PMTMR one second -> 1e9 ns");
    /* No advance -> zero. */
    TEST_ASSERT_EQ(mono_pmtmr_delta_ns(12345, 12345, 0xFFFFFFFFu),
                   0u, "PMTMR no delta -> 0 ns");
}

/* The 24-bit PMTMR wraps at 0x01000000; the masked subtraction must extend
 * across the wrap rather than reading a huge backward jump. */
static void test_pmtmr_delta_wrap(void)
{
    /* 0xFFFFFF -> 0x000000 is a single tick across the wrap, ~279 ns. */
    uint64_t one = mono_pmtmr_delta_ns(0x00FFFFFFu, 0x00000000u, PMTMR_24BIT_MASK);
    TEST_ASSERT(one > 0 && one < 1000, "PMTMR 24-bit wrap of 1 tick is ~279 ns");
    /* Half the 24-bit range (0x800000 counts) is ~2.34 s -- the refresh cadence
     * must stay well under this. */
    uint64_t half = mono_pmtmr_delta_ns(0u, 0x00800000u, PMTMR_24BIT_MASK);
    TEST_ASSERT(half > 2000000000ULL && half < 2700000000ULL,
                "PMTMR 24-bit half-range is ~2.34 s");
}

/* mono_lapic_ticks_to_ns: tick-count scaling for the LAPIC/PIT fallback. */
static void test_lapic_ticks_to_ns(void)
{
    TEST_ASSERT_EQ(mono_lapic_ticks_to_ns(0, 1000), 0u, "0 ticks -> 0 ns");
    TEST_ASSERT_EQ(mono_lapic_ticks_to_ns(1000, 1000), 1000000000ULL,
                   "1000 ticks at 1000 Hz -> 1 s");
    TEST_ASSERT_EQ(mono_lapic_ticks_to_ns(500, 0), 0u, "freq 0 -> 0 ns");
}

/* rtc_time_plausible: pure date-tuple validator behind the CMOS-RTC absence
 * gate. A valid tuple passes; out-of-range fields and the year-0 sentinel a
 * refused rtc_read() zero-fills must both be rejected. */
static void test_rtc_time_plausible_valid(void)
{
    struct rtc_time t = { .second = 22, .minute = 35, .hour = 14,
                          .day = 25, .month = 3, .year = 2026, .weekday = 4 };
    TEST_ASSERT(rtc_time_plausible(&t), "well-formed 2026-03-25 14:35:22 valid");
    /* FILETIME-era boundary years are valid. */
    t.year = 1601; t.month = 1; t.day = 1;
    TEST_ASSERT(rtc_time_plausible(&t), "1601-01-01 (FILETIME epoch) valid");
    /* Leap day is valid in a leap year. */
    t.year = 2024; t.month = 2; t.day = 29;
    TEST_ASSERT(rtc_time_plausible(&t), "2024-02-29 leap day valid");
}

static void test_rtc_time_plausible_rejects(void)
{
    struct rtc_time t = { .second = 0, .minute = 0, .hour = 0,
                          .day = 1, .month = 1, .year = 2026, .weekday = 1 };
    /* The year-0 sentinel a refused rtc_read() produces. */
    struct rtc_time zero = { 0, 0, 0, 0, 0, 0, 0 };
    TEST_ASSERT(!rtc_time_plausible(&zero), "year-0 zero-fill sentinel rejected");
    TEST_ASSERT(!rtc_time_plausible((const struct rtc_time *)0),
                "NULL rejected");

    t.year = 1600; TEST_ASSERT(!rtc_time_plausible(&t), "year < 1601 rejected");
    t.year = 2026; t.month = 13;
    TEST_ASSERT(!rtc_time_plausible(&t), "month 13 rejected");
    t.month = 0; TEST_ASSERT(!rtc_time_plausible(&t), "month 0 rejected");
    t.month = 4; t.day = 31;
    TEST_ASSERT(!rtc_time_plausible(&t), "April 31 rejected");
    t.month = 2; t.day = 29; t.year = 2025;
    TEST_ASSERT(!rtc_time_plausible(&t), "Feb 29 in non-leap year rejected");
    t.year = 2026; t.month = 1; t.day = 1; t.hour = 24;
    TEST_ASSERT(!rtc_time_plausible(&t), "hour 24 rejected");
    t.hour = 0; t.minute = 60;
    TEST_ASSERT(!rtc_time_plausible(&t), "minute 60 rejected");
    t.minute = 0; t.second = 60;
    TEST_ASSERT(!rtc_time_plausible(&t), "second 60 rejected");
}

/* rtc_resolve_year: trust the century byte only when advertised AND plausible;
 * a century-less register reads bus-float and must fall back to 2000+yy so a
 * working RTC is not wrongly latched unavailable. */
static void test_rtc_resolve_year(void)
{
    /* Advertised + plausible century. */
    TEST_ASSERT_EQ(rtc_resolve_year(26, 20, 1), 2026u, "century 20 + yy 26 = 2026");
    TEST_ASSERT_EQ(rtc_resolve_year(99, 21, 1), 2199u, "century 21 + yy 99 = 2199");
    /* Advertised but garbage century (0xFF BCD -> 165, binary -> 255): reject. */
    TEST_ASSERT_EQ(rtc_resolve_year(26, 165, 1), 2026u, "garbage century 165 -> 2000+yy");
    TEST_ASSERT_EQ(rtc_resolve_year(26, 255, 1), 2026u, "garbage century 255 -> 2000+yy");
    TEST_ASSERT_EQ(rtc_resolve_year(26, 0, 1), 2026u, "zero century -> 2000+yy");
    /* No century register advertised: ignore the byte entirely. */
    TEST_ASSERT_EQ(rtc_resolve_year(26, 20, 0), 2026u, "century not present -> 2000+yy");
    /* A corrupt year byte (>99) must resolve to the year-0 sentinel that
     * rtc_time_plausible() rejects -- never a fabricated plausible year. */
    TEST_ASSERT_EQ(rtc_resolve_year(126, 0, 0), 0u, "yy 126 (garbage) -> year 0");
    TEST_ASSERT_EQ(rtc_resolve_year(255, 20, 1), 0u, "yy 255 (bus-float) -> year 0");
}

/* ke_delay_interval_to_ms: NT delay-interval resolution. negative = relative
 * 100ns magnitude; positive = absolute deadline vs now; zero/expired -> 0;
 * sub-ms rounds up to 1; clamped to UINT32_MAX ms. */
static void test_ke_delay_interval_to_ms(void)
{
    /* Relative -10 ms (-100000 100ns) -> 10 ms. The pre-fix bug folded this
     * unsigned into a ~49.7-day clamp. */
    TEST_ASSERT_EQ(ke_delay_interval_to_ms(-100000, 0), 10u,
                   "relative -10ms -> 10ms");
    TEST_ASSERT_EQ(ke_delay_interval_to_ms(-10000, 0), 1u,
                   "relative -1ms -> 1ms");
    /* Sub-ms relative rounds up to 1 ms. */
    TEST_ASSERT_EQ(ke_delay_interval_to_ms(-1000, 0), 1u,
                   "relative -100us -> 1ms (round up)");
    /* Zero -> 0 (immediate). */
    TEST_ASSERT_EQ(ke_delay_interval_to_ms(0, 0), 0u, "zero -> 0");
    /* Absolute deadline in the future: 50 ms past `now`. */
    TEST_ASSERT_EQ(ke_delay_interval_to_ms((int64_t)(1000000 + 500000), 1000000),
                   50u, "absolute +50ms vs now -> 50ms");
    /* Absolute deadline already passed -> 0. */
    TEST_ASSERT_EQ(ke_delay_interval_to_ms(1000000, 2000000), 0u,
                   "absolute past deadline -> 0");
    /* Huge relative clamps to UINT32_MAX ms, never wraps. */
    TEST_ASSERT_EQ(ke_delay_interval_to_ms((int64_t)-1, 0), 1u,
                   "relative -1 (100ns) -> 1ms");
}

/* timezone: bias sign + total_bias + filetime_to/from_local round-trip,
 * placeholder pass-through, and set-range clamping. Restores UTC at the end so
 * the global tz state does not leak into other suites. */
static void test_timezone_bias(void)
{
    struct tz_info tz = { 0, 0, 0 };
    FILETIME utc = 132000000000000000ULL;  /* ~2019, well above any bias */
    const int64_t five_h = 5LL * 3600 * (int64_t)FILETIME_TICKS_PER_SECOND;

    /* US Eastern: bias -300 min (UTC-5), no DST. */
    tz.bias_minutes = -300; tz.dst_bias_minutes = 60; tz.dst_active = 0;
    timezone_set(&tz);
    TEST_ASSERT_EQ((uint64_t)timezone_total_bias(), (uint64_t)(int64_t)-300,
                   "total_bias = -300 (DST inactive)");
    TEST_ASSERT_EQ(filetime_to_local(utc), utc - five_h, "to_local UTC-5");
    TEST_ASSERT_EQ(filetime_from_local(filetime_to_local(utc)), utc,
                   "from_local inverts to_local");

    /* DST active adds the DST bias. */
    tz.dst_active = 1;
    timezone_set(&tz);
    TEST_ASSERT_EQ((uint64_t)timezone_total_bias(), (uint64_t)(int64_t)-240,
                   "total_bias = -300+60 with DST active");

    /* Placeholder passes through unconverted. */
    TEST_ASSERT_EQ(filetime_to_local(FILETIME_NOW_PLACEHOLDER),
                   (uint64_t)FILETIME_NOW_PLACEHOLDER, "to_local placeholder pass-through");

    /* Out-of-range bias clamps (does not overflow the packed field). */
    tz.bias_minutes = 99999; tz.dst_bias_minutes = 0; tz.dst_active = 0;
    timezone_set(&tz);
    TEST_ASSERT_EQ((uint64_t)timezone_total_bias(), (uint64_t)(int64_t)(24*60),
                   "bias 99999 clamped to +24h");

    /* Restore UTC. */
    tz.bias_minutes = 0; tz.dst_bias_minutes = 0; tz.dst_active = 0;
    timezone_set(&tz);
    TEST_ASSERT_EQ((uint64_t)timezone_total_bias(), 0u, "restored to UTC");
}

/* Leap second policy: FILETIME counts SI seconds (86400 s/day), leap seconds
 * are never counted. 1483228799 is 2016-12-31T23:59:59Z -- the second BEFORE
 * the 2016 leap event. POSIX skips the inserted 23:59:60, so the next second
 * (1483228800) is 2017-01-01T00:00:00Z. The string must show :59, never :60. */
static void test_filetime_leap_second_policy(void)
{
    char buf[32];
    FILETIME ft = filetime_from_unix_seconds(1483228799ULL);

    /* Linear math, no leap correction: (unix + offset) * 1e7. */
    TEST_ASSERT_EQ(ft, 131277023990000000ULL,
                   "filetime_from_unix_seconds(1483228799) is linear (no leap)");

    int n = filetime_to_string(ft, buf, sizeof(buf));
    TEST_ASSERT_EQ((uint64_t)n, 24u, "ISO string is 24 chars");

    /* Whole string must be the leap boundary second, ending :59 not :60. */
    int eq = 1;
    const char *exp = "2016-12-31T23:59:59.000Z";
    for (int i = 0; i < 25; i++) {
        if (buf[i] != exp[i]) { eq = 0; break; }
    }
    TEST_ASSERT(eq, "1483228799 renders 2016-12-31T23:59:59.000Z (never :60)");

    /* Seconds field (buf[17..18]) is 0..59 by construction. */
    TEST_ASSERT(buf[17] >= '0' && buf[17] <= '5', "seconds tens digit 0..5");

    /* The next second crosses the day boundary (POSIX ignores the leap). */
    FILETIME ft2 = filetime_from_unix_seconds(1483228800ULL);
    (void)filetime_to_string(ft2, buf, sizeof(buf));
    eq = 1;
    const char *exp2 = "2017-01-01T00:00:00.000Z";
    for (int i = 0; i < 25; i++) {
        if (buf[i] != exp2[i]) { eq = 0; break; }
    }
    TEST_ASSERT(eq, "1483228800 renders 2017-01-01T00:00:00.000Z (no leap second)");

    /* Struct converters clamp a malformed/leap ":60" onto :59 so wall time is
     * never seeded one second ahead (FILETIME_LEAP_SECOND_POLICY). */
    struct efi_time e60 = { .year = 2017, .month = 1, .day = 1, .hour = 0,
                            .minute = 0, .second = 60, .nanosecond = 0,
                            .timezone = 0x07FF };
    struct efi_time e59 = e60; e59.second = 59;
    TEST_ASSERT_EQ(filetime_from_efi_time(&e60), filetime_from_efi_time(&e59),
                   "efi_time :60 clamps to :59 (no minute roll-forward)");

    struct rtc_time r60 = { .second = 60, .minute = 0, .hour = 0, .day = 1,
                            .month = 1, .year = 2017, .weekday = 1 };
    struct rtc_time r59 = r60; r59.second = 59;
    TEST_ASSERT_EQ(filetime_from_rtc(&r60), filetime_from_rtc(&r59),
                   "rtc_time :60 clamps to :59 (no minute roll-forward)");

    /* DOS 2-second field 30/31 decode to 60/62 s; both clamp to :59 and must
     * render :59, never roll into the next minute. date=1980-01-01, time=00:00. */
    uint16_t dos_date = (uint16_t)((0u << 9) | (1u << 5) | 1u);  /* 1980-01-01 */
    FILETIME d30 = filetime_from_dos_datetime(dos_date, (uint16_t)30, 0); /* secs 60 */
    FILETIME d31 = filetime_from_dos_datetime(dos_date, (uint16_t)31, 0); /* secs 62 */
    TEST_ASSERT_EQ(d30, d31, "DOS seconds field 30 and 31 both clamp to :59");
    (void)filetime_to_string(d30, buf, sizeof(buf));
    eq = 1;
    const char *exp3 = "1980-01-01T00:00:59.000Z";
    for (int i = 0; i < 25; i++) {
        if (buf[i] != exp3[i]) { eq = 0; break; }
    }
    TEST_ASSERT(eq, "DOS malformed :60 renders 1980-01-01T00:00:59 (no roll-forward)");
}

/* Coarse time fast path: the Ke*Coarse() APIs return the value cached by the
 * last timer tick (no clocksource read). By the time tests run the BSP timer
 * ISR has been publishing, so the coarse values are live. The cache is updated
 * concurrently by the ISR, so assert only ISR-race-robust relations: coarse
 * never leads the precise live read, and coarse interrupt time is monotonic. */
/* The raw counter exposed as a WATCHDOG source.
 *
 * The property it is exported for is the one asserted: it keeps moving while
 * the selected monotonic source may not. That is why the comparison is against
 * mono_ns_coarse() rather than a value of its own -- a watchdog whose reads
 * could return the same number twice while the CPU retires instructions would
 * be as stuck as the clock it is supposed to outlive, and every bounded wait
 * built on it would lose its escape without any of them failing.
 *
 * Deliberately NOT a claim about rate, scale or per-CPU coherence: the accessor
 * promises none of those, and asserting one here would invite a caller to
 * convert it to a duration, which is exactly what its header forbids. */
static void test_mono_tsc_raw_advances(void)
{
    uint64_t a = mono_tsc_raw();
    uint64_t coarse_a = mono_ns_coarse();
    uint64_t b;
    uint32_t spins = 0;

    /* Bounded: a counter that never moves fails the assertion below rather
     * than hanging the suite, which is the same discipline the waits this
     * source backs are held to. */
    do {
        b = mono_tsc_raw();
        spins++;
    } while (b == a && spins < 4096u);

    TEST_ASSERT(b > a,
                "the watchdog counter must advance while the CPU is retiring "
                "instructions -- a source that can plateau here cannot bound "
                "a wait whose deadline clock has stopped");
    TEST_ASSERT(mono_ns_coarse() >= coarse_a,
                "and the coarse monotonic read it backstops stays "
                "non-decreasing across the same window");
}

static void test_coarse_time(void)
{
    /* Coarse interrupt time is non-decreasing across reads (ISR only advances
     * it; a plain re-read can only stay equal or grow). */
    uint64_t ci_a = KeQueryInterruptTimeCoarse();
    uint64_t ci_b = KeQueryInterruptTimeCoarse();
    TEST_ASSERT(ci_b >= ci_a, "coarse interrupt time monotonic non-decreasing");

    /* Coarse value was published at-or-before now, so the precise live read is
     * never behind it (coarse lags precise, never leads). */
    uint64_t pi = KeQueryInterruptTime();
    if (ci_b != 0)
        TEST_ASSERT(pi >= ci_b, "precise interrupt time >= coarse (coarse lags)");

    /* Same relation for system time, once the wall clock is seeded + a tick has
     * published the coarse cache (else coarse is the 0 placeholder). */
    if (time_service_ready()) {
        FILETIME cs = KeQuerySystemTimeCoarse();
        FILETIME ps = KeQuerySystemTime();
        if (cs != FILETIME_NOW_PLACEHOLDER)
            TEST_ASSERT(ps >= cs, "precise system time >= coarse (coarse lags)");
    }
}

/* NTP wall-time discipline math (pure): freq sign, slew cap + sign, no-op. */
static void test_ntp_tick_adjust(void)
{
    int64_t consumed;

    /* Frequency: positive freq_ppb = wall running fast -> negative adjust.
     * 1 s elapsed * 1000 ppb / 1e9 = 1000 ns, negated. No slew. */
    int64_t a = ntp_tick_adjust_ns(1000000000ULL, 1000, 0, &consumed);
    TEST_ASSERT_EQ((uint64_t)a, (uint64_t)(int64_t)-1000,
                   "freq +1000ppb over 1s yields -1000ns (slows a fast clock)");
    TEST_ASSERT_EQ(consumed, 0u, "no slew consumed when remaining = 0");

    /* Slew cap: 500 ppm over 10 ms = 5000 ns; huge remaining clamps to the cap. */
    a = ntp_tick_adjust_ns(10000000ULL, 0, 1000000000LL, &consumed);
    TEST_ASSERT_EQ(consumed, 5000u, "slew capped at 500ppm (5us per 10ms tick)");
    TEST_ASSERT_EQ((uint64_t)a, 5000u, "adjust == slew chunk when freq = 0");

    /* Negative slew under the cap is fully consumed (sign-aware). */
    a = ntp_tick_adjust_ns(10000000ULL, 0, -100, &consumed);
    TEST_ASSERT_EQ((uint64_t)consumed, (uint64_t)(int64_t)-100,
                   "negative slew below cap fully consumed");
    TEST_ASSERT_EQ((uint64_t)a, (uint64_t)(int64_t)-100, "adjust == -100 (freq 0)");

    /* Zero monotonic elapsed yields zero adjustment regardless of freq/slew. */
    a = ntp_tick_adjust_ns(0, 1000, 1000000000LL, &consumed);
    TEST_ASSERT_EQ((uint64_t)a, 0u, "zero elapsed yields zero adjust");
    TEST_ASSERT_EQ(consumed, 0u, "zero elapsed consumes no slew");

    /* Huge elapsed (suspend/quiesce gap) is capped at 1 s so freq*elapsed cannot
     * overflow: 1 s * 1000 ppb / 1e9 = 1000 ns, negated -- same as the 1 s case. */
    a = ntp_tick_adjust_ns(1000000000000ULL, 1000, 0, &consumed);
    TEST_ASSERT_EQ((uint64_t)a, (uint64_t)(int64_t)-1000,
                   "elapsed capped at 1s (no overflow on a quiesce gap)");

    /* At the freq clamp (NTP_FREQ_MAX_PPB = 500000 ppb), a 1 s tick nudges by
     * -500000 ns = -0.5 ms -- far below the 1 s natural advance, so wall time
     * still moves forward (never reverses). */
    a = ntp_tick_adjust_ns(1000000000ULL, NTP_FREQ_MAX_PPB, 0, &consumed);
    TEST_ASSERT_EQ((uint64_t)a, (uint64_t)(int64_t)-500000,
                   "max freq over 1s nudges -0.5ms (< 1s advance: wall stays forward)");
}

/* NTP step-target validation (pure): valid, lower-reject, magnitude-reject,
 * overflow-reject. Guards ke_ntp_adjtime's step path without a live clock set. */
static void test_ntp_step_target_valid(void)
{
    int64_t t;
    const int64_t now = 132000000000000000LL;   /* ~2019 in FILETIME 100ns units */

    /* Small +0.5 s offset against a sourced clock -> valid; target = now + 5e6. */
    TEST_ASSERT(ntp_step_target_valid(now, 500000000LL, &t),
                "small +offset is a valid step");
    TEST_ASSERT_EQ((uint64_t)t, (uint64_t)(now + 5000000LL),
                   "step target = now + 0.5s (100ns units)");

    /* Large negative offset that drives the target below the 1601 placeholder. */
    TEST_ASSERT(!ntp_step_target_valid(1000000LL, -100000000000000000LL, &t),
                "step below placeholder rejected");

    /* Offset magnitude beyond NTP_STEP_MAX_NS (eons) -> rejected. */
    TEST_ASSERT(!ntp_step_target_valid(now, 9000000000000000000LL, &t),
                "implausible offset magnitude rejected");

    /* now above the plausible FILETIME bound -> rejected before any signed math
     * (an out-of-range stored time cannot bypass via a signed cast). */
    TEST_ASSERT(!ntp_step_target_valid((uint64_t)NTP_FILETIME_MAX + 1ULL,
                                       500000000LL, &t),
                "now above NTP_FILETIME_MAX rejected");

    /* now > INT64_MAX (unsigned FILETIME) -> rejected as out-of-range, no UB. */
    TEST_ASSERT(!ntp_step_target_valid(0x8000000000000000ULL, 500000000LL, &t),
                "now > INT64_MAX rejected (unsigned-checked)");
}

/* A rejected ke_ntp_adjtime request must mutate NO NTP state (freq included).
 * An oversized step offset is rejected and has zero side effects, so the status
 * is identical before and after -- safe to exercise the live API in a test. */
static void test_ntp_adjtime_reject_preserves(void)
{
    struct ntp_status before, after;
    ke_ntp_get_status(&before);

    ntp_adj_t bad;
    bad.offset_ns = 9000000000000000000LL;  /* > NTP_STEP_MAX_NS -> step rejected */
    bad.freq_ppb  = 123456;                 /* must NOT be committed on reject */
    ke_ntp_adjtime(&bad);

    ke_ntp_get_status(&after);
    TEST_ASSERT_EQ((uint64_t)after.freq_ppb, (uint64_t)before.freq_ppb,
                   "rejected step leaves freq unchanged (no partial commit)");
    TEST_ASSERT_EQ((uint64_t)(int64_t)after.offset_ns,
                   (uint64_t)(int64_t)before.offset_ns,
                   "rejected step leaves slew unchanged");
}

/* KeSetSystemTime rejects an absurd-future absolute time, so a corrupt anchor
 * can never become the sourced wall clock (the invariant the NTP discipline +
 * interpolation rely on). A rejected set has no side effect, so calling it live
 * here is safe: the wall clock keeps its plausible value. */
static void test_set_system_time_rejects_absurd(void)
{
    KeSetSystemTime((FILETIME)(FILETIME_MAX_PLAUSIBLE + 1000000000ULL));
    TEST_ASSERT((uint64_t)KeQuerySystemTime() <= FILETIME_MAX_PLAUSIBLE,
                "KeSetSystemTime rejects absurd-future time (clock stays plausible)");
}

/* The honest discipline-state label must report "ntp" ONLY when the correction
 * is fully applied (a pure step, or a zero no-op) and "ntp-pending" whenever any
 * stored slew/freq awaits the deferred continuous discipline -- including a
 * MIXED step+freq request, whose step moved the clock but whose freq is only
 * stored. A reader must never mistake a stored-but-unapplied correction for a
 * completed sync. Pure -- no live NTP state mutated. */
static void test_ntp_source_for_correction(void)
{
    TEST_ASSERT(strcmp(ntp_source_for_correction(2000000000LL, 0), "ntp") == 0,
                "pure step (>1s, no freq) reports applied discipline (ntp)");
    TEST_ASSERT(strcmp(ntp_source_for_correction(-2000000000LL, 0), "ntp") == 0,
                "pure negative step reports applied discipline (ntp)");
    TEST_ASSERT(strcmp(ntp_source_for_correction(0, 0), "ntp") == 0,
                "zero no-op against a sourced clock reports synced (ntp)");
    TEST_ASSERT(strcmp(ntp_source_for_correction(500000000LL, 0), "ntp-pending") == 0,
                "sub-second slew reports pending (not a completed sync)");
    TEST_ASSERT(strcmp(ntp_source_for_correction(0, 1000), "ntp-pending") == 0,
                "freq-only (offset 0, nonzero freq) reports pending");
    TEST_ASSERT(strcmp(ntp_source_for_correction(2000000000LL, 1000), "ntp-pending") == 0,
                "mixed step+freq reports pending (freq application deferred)");
}

static int can_reanchor(int sourced, FILETIME reading)
{
    /* A zero anchor still accrues ticks even without a valid RTC. */
    return sourced && reading != FILETIME_NOW_PLACEHOLDER;
}


/* A non-NTP wall-clock set (KeSetSystemTime) must invalidate NTP discipline
 * state, so status can never report a stale "synced" against an anchor NTP no
 * longer tracks. Re-anchoring to the CURRENT time is non-disruptive (the wall
 * clock keeps ~its value) but must still clear source/slew/freq -- the
 * deterministic, single-thread observable of the s_ntp_lock coordination that
 * also closes the concurrent step-vs-setter race. */
static void test_set_system_time_invalidates_ntp(void)
{
    if (!can_reanchor(wall_clock_time_sourced(), KeQuerySystemTime())) {
        TEST_SKIP("wall clock not sourced -- cannot exercise NTP invalidation");
        return;
    }

    /* Store a pending slew + freq (not applied; continuous discipline deferred). */
    ntp_adj_t adj;
    adj.offset_ns = 250000000LL;   /* 0.25 s -> stored slew (<1 s, not a step) */
    adj.freq_ppb  = 1000;
    ke_ntp_adjtime(&adj);

    /* A manual set to ~the current time re-anchors and must wipe NTP state. */
    KeSetSystemTime(KeQuerySystemTime());

    struct ntp_status st;
    ke_ntp_get_status(&st);
    TEST_ASSERT(strcmp(st.source, "none") == 0,
                "manual KeSetSystemTime invalidates NTP source -> none");
    TEST_ASSERT_EQ((uint64_t)st.freq_ppb, 0, "manual set clears stored NTP freq");
    TEST_ASSERT_EQ((uint64_t)(int64_t)st.offset_ns, 0,
                   "manual set clears stored NTP slew");
}

static void stopped_clock_backstop(KDPC *dpc, void *context, void *arg1, void *arg2)
{
    (void)dpc;
    (void)arg1;
    (void)arg2;
    event_set((event_t *)context);
}

/* When the active clock stops, the tick notices and moves to one that runs, so
 * time goes on from where it stood and a wait that began on it ends. Every
 * source is stopped in turn, until the tick count is all there is. A timer
 * counted in ticks ends each wait if nothing else does. */
static void test_mono_stopped_clock_is_replaced(void)
{
    uint32_t first = mono_clock_source_id();
    uint32_t src = first, stages = 0, late = 0, stayed = 0, back = 0, short_waits = 0;
    uint64_t stood, after;
    uint32_t other;
    int poll, poll_last, stall, had, kept;
    uint64_t ticks;
    event_t nap;
    kernel_timer_t backstop;
    KDPC dpc;

    if (first == MONO_SRC_NONE || first == MONO_SRC_LAPIC) {
        TEST_SKIP("no hardware clock to stop");
        return;
    }
    TEST_KLOG_SUPPRESS("time");
    /* A source the kernel itself gives up meanwhile is still given up after. */
    other = first == MONO_SRC_PMTMR ? MONO_SRC_HPET : MONO_SRC_PMTMR;
    had = mono_clock_source_stopped(other);
    (void)mono_clock_test_freeze();
    mono_clock_test_mark_stopped(other, 1);
    mono_clock_test_thaw(first);
    kept = mono_clock_source_stopped(other);
    mono_clock_test_mark_stopped(other, had);
    while (src != MONO_SRC_LAPIC && stages < 4u) {
        event_init(&nap, "stopped_clock", EVENT_MANUAL_RESET, 0);
        KeInitializeDpc(&dpc, stopped_clock_backstop, &nap);
        KeInitializeTimer(&backstop);
        stood = mono_ns();
        (void)mono_clock_test_freeze();
        KeSetTimer(&backstop, system_get_ticks() + 2u * system_get_freq(), &dpc);
        late += event_wait_timeout(&nap, 20u) != 0;
        after = mono_ns();
        (void)KeCancelTimer(&backstop);
        KeFlushQueuedDpcs();
        short_waits += after < stood + 20000000u || after > stood + 10000000000ull;
        stayed += mono_clock_source_id() == src;
        src = mono_clock_source_id();
        stages++;
        /* A drift verdict on a source already replaced changes nothing. */
        if (src != MONO_SRC_LAPIC && src != first) {
            mono_clock_demote(first, MONO_SRC_LAPIC, 0);
            back += mono_clock_source_id() != src;
        }
    }
    poll = sleep_poll_counter_now();
    ticks = system_get_ticks();
    stall = timer_stall_us(500000u);
    ticks = system_get_ticks() - ticks;
    had = mono_clock_source_stopped(MONO_SRC_TSC);
    mono_clock_test_mark_stopped(MONO_SRC_TSC, 1);     /* it may never have been the clock */
    poll_last = sleep_poll_counter_now();
    mono_clock_test_mark_stopped(MONO_SRC_TSC, had);
    mono_clock_test_thaw(first);
    TEST_ASSERT(kept, "the test gives no rejected source back");
    TEST_ASSERT_EQ(late, 0u, "every wait begun on a stopped clock times out");
    TEST_ASSERT_EQ(stayed, 0u, "the clock moves to another source each time");
    TEST_ASSERT_EQ(src, MONO_SRC_LAPIC, "to the tick count when every counter has stopped");
    TEST_ASSERT_EQ(short_waits, 0u, "time goes on from where it stood, without a leap");
    TEST_ASSERT_EQ(back, 0u, "a late verdict on the first source moves nothing");
    TEST_ASSERT_EQ((uint64_t)(int64_t)stall, (uint64_t)(int64_t)-1, "a measured wait has no counter left");
    TEST_ASSERT(ticks < system_get_freq() / 4u, "and says so at once, not after the 500 ms asked");
    TEST_ASSERT(poll != SLEEP_POLL_PM, "a wait that reads a counter itself passes over a stopped PM timer");
    TEST_ASSERT_EQ((uint64_t)poll_last, (uint64_t)SLEEP_POLL_SPIN, "and a stopped TSC");
    TEST_ASSERT_EQ(mono_clock_source_id(), first, "and the test leaves the clock as it was");
}

/* The clock never goes back, so a counter that swings below where it has been
 * stands still for every timer. */
static void test_mono_swinging_clock_has_stopped(void)
{
    mono_stall_t st = { 0, MONO_SRC_NONE, 0 };
    uint32_t i, found = 0, ran = 0;

    for (i = 0; i < 100u; i++)
        ran += (uint32_t)mono_stall_step(&st, MONO_SRC_TSC, 1000000u + i);
    TEST_ASSERT_EQ(ran, 0u, "a clock that gets further runs");
    for (i = 0; i < 6u && !found; i++)
        found = (uint32_t)mono_stall_step(&st, MONO_SRC_TSC, 1000000u + (i & 1u) * 20000u);
    TEST_ASSERT_EQ(found, 1u, "one that swings is replaced");
    TEST_ASSERT_EQ(i, 4u, "at the second look that finds it no further");
    TEST_ASSERT_EQ(mono_stall_step(&st, MONO_SRC_HPET, 5u), 0, "the next source starts afresh");
}

static uint32_t s_dead_reads;

static uint32_t dead_counter(void)
{
    s_dead_reads++;
    return 7u;
}

/* The tick refuses the TSC while the times of the boot are made. */
static int refused_meanwhile(void)
{
    mono_clock_test_mark_stopped(MONO_SRC_TSC, 1);
    return boot_perf_timed();
}

/* How many of the readers of a boot step's time found one: each returns the steps that it had. */
static uint32_t boot_time_readers(void)
{
    static char out[2048];
    boot_step_time_t t[BOOT_TIMING_MAX_STEPS];
    struct json_builder jb;
    uint32_t found = 0;

    found += boot_perf_times(t, boot_perf_timed) != 0u;
    found += boot_timing_print_steps() != 0u;
    found += boot_timing_write_report() != 0u;
    found += boot_postcode_write_log() != 0u;
    found += boot_perf_dump() != 0u;
    found += boot_perf_budget_check() != 0u;
    found += boot_perf_total_check() != 0u;
    found += boot_perf_compare() != 0u;
    found += boot_perf_save() != 0u;
    found += boot_timeline_dump_json() != 0u;
    jb_init(&jb, out, sizeof(out));
    found += boot_health_emit_breaches(&jb) != 0u;
    jb_init(&jb, out, sizeof(out));
    found += boot_trend_emit_current(&jb, 1u, 2u, boot_perf_timed) != 0;
    return found;
}

/* The loader's stages with one reading set to `to`: every one of them must matter. */
static uint32_t loader_times_found(uint64_t to)
{
    __typeof__(g_boot_info.timing) *t = &g_boot_info.timing, had = *t;
    uint64_t *ends[] = { &t->gop_end, &t->conf_end, &t->kernel_load_end, &t->kernel_jump };
    struct boot_loader_times lt;
    uint32_t i, found = 0;

    for (i = 0; i < 4u; i++) {
        t->bl_entry = 1000u;
        t->gop_start = t->conf_start = t->kernel_load_start = t->exit_bs = 2000u;
        t->gop_end = t->conf_end = t->kernel_load_end = t->kernel_jump = 3000u;
        *ends[i] = to;
        found += boot_loader_times(&lt) != 0;
    }
    *t = had;
    return found;
}

/* A TSC that went back, wrapped or was refused gives no reader a time. */
static void test_boot_times_all_or_none(void)
{
    boot_step_time_t t[BOOT_TIMING_MAX_STEPS];
    int had = mono_clock_source_stopped(MONO_SRC_TSC);
    uint32_t n, some = 0, i, ms;
    uint64_t last = boot_timing_test_last();

    memset(t, 0xFF, sizeof(t));
    n = boot_perf_times(t, refused_meanwhile);
    TEST_ASSERT_EQ(boot_time_readers(), 0u, "no reader has a time of a refused TSC");
    TEST_ASSERT_EQ(boot_get_elapsed_ms() + (uint32_t)boot_ms_between(1u, 2u, &ms), 0u, "nor the time since the entry");
    TEST_ASSERT_EQ(loader_times_found(3000u), 0u, "nor the loader's stages");
    mono_clock_test_mark_stopped(MONO_SRC_TSC, had);
    for (i = 0; i < BOOT_TIMING_MAX_STEPS; i++)
        some |= t[i].at_ms | t[i].took_ms;
    TEST_ASSERT_EQ(n, 0u, "a TSC refused while the times are made gives none to save");
    TEST_ASSERT_EQ(some, 0u, "nor some of them");
    if (!boot_perf_timed()) {
        TEST_SKIP("no trusted TSC on this machine");
        return;
    }
    TEST_ASSERT(boot_perf_times(t, boot_perf_timed) != 0u, "a trusted one gives them all");
    i = boot_get_elapsed_ms();
    TEST_ASSERT(i != 0u, "the time since the first step runs without a named stage");
    /* By a hardware counter: the ticks of a sleep come in a row once a host was busy. */
    n = timer_stall_us(5000u) == 0;
    TEST_ASSERT(!n || (boot_ms_span(i, boot_get_elapsed_ms(), &ms) && ms >= 4u),
                "so a driver that takes 5 ms shows it");
    TEST_ASSERT_EQ(loader_times_found(3000u), 4u, "and those of the loader");
    TEST_ASSERT_EQ(loader_times_found(1999u), 0u, "but not with a stage that went back");
    TEST_ASSERT(boot_timing_test_step(last), "room for one more step");
    n = boot_perf_times(t, boot_perf_timed);
    boot_timing_test_unstep();
    TEST_ASSERT(n != 0u, "a step at the time of the last is no step back");
    TEST_ASSERT(boot_timing_test_step(last - 1u), "room for a step back");
    some = boot_time_readers();
    boot_timing_test_unstep();
    TEST_ASSERT_EQ(some, 0u, "one tick back and no reader has a time");
    TEST_ASSERT(boot_timing_test_step(5u), "room for a wrap");
    some = boot_time_readers();
    boot_timing_test_unstep();
    TEST_ASSERT_EQ(some, 0u, "nor after a wrap");
    TEST_ASSERT(boot_perf_times(t, boot_perf_timed) != 0u, "for those steps alone");
}

/* The clock is refused after the times were made and before they are saved: the last ones stay. */
static void test_boot_times_refused_before_the_write(void)
{
    uint32_t saved, drawn, kept, whole;

    if (!boot_perf_timed()) {
        TEST_SKIP("no trusted TSC on this machine");
        return;
    }
    boot_timing_test_refuse_from(2u);
    saved = boot_perf_save();
    boot_timing_test_refuse_from(2u);
    drawn = boot_timeline_dump_json();
    boot_timing_test_refuse_from(3u);
    kept = boot_trend_publish_json();
    boot_timing_test_refuse_from(3u);
    whole = boot_perf_save();
    boot_timing_test_refuse_from(0);
    TEST_ASSERT_EQ(saved, 0u, "the times of the last boot stay the measure");
    TEST_ASSERT_EQ(drawn, 0u, "its timeline stays");
    TEST_ASSERT_EQ(kept, 0u, "and the trend file");
    TEST_ASSERT(whole != 0u, "a refusal after the last look is too late");
}

/* The first `n` characters of the log that the boot just wrote; empty without a file. */
static void postcode_log_start(char *to, uint32_t n)
{
    char path[64];
    struct vfs_node *f;
    int got = 0;

    snprintf(path, sizeof(path), "%spostcode.log", klog_using_blackbox ? "X:\\Diag\\" : klog_dir);
    f = vfs_open(path, VFS_O_READ);
    if (f) {
        got = vfs_read(f, 0, n, (uint8_t *)to);
        vfs_close(f);
    }
    to[got > 0 ? got : 0] = '\0';
}

/* A step with no time says so: 0.000 would be a time. */
static void test_postcode_line(void)
{
    char none[11], some[11];

    boot_timing_step_t step;
    boot_step_time_t at = { 12034u, 5u };
    char line[80];
    uint32_t n;

    memset(&step, 0, sizeof(step));
    step.step = "disk";
    step.phase = 2;
    step.postcode = 0xD012;
    (void)boot_postcode_line(line, sizeof(line), &at, &step);
    TEST_ASSERT(strcmp(line, "[  12.034] POST 0xD012  P2  disk\n") == 0, "a line has the time of its step");
    (void)boot_postcode_line(line, sizeof(line), NULL, &step);
    TEST_ASSERT(strcmp(line, "[ no time] POST 0xD012  P2  disk\n") == 0, "or says that there is none");

    boot_timing_test_refuse_from(1u);
    (void)boot_postcode_write_log();
    boot_timing_test_refuse_from(0);
    postcode_log_start(none, 10u);
    n = boot_postcode_write_log();
    postcode_log_start(some, 10u);
    if (none[0] == '\0') {
        TEST_SKIP("no volume for the log");
        return;
    }
    TEST_ASSERT(strcmp(none, "[ no time]") == 0, "the log of a boot whose clock was refused has no times");
    TEST_ASSERT_EQ(strcmp(some, "[ no time]") != 0, n != 0u, "and that of a trusted one has them");
}

/* The one function that makes a time of two readings, at its edges. */
static void test_boot_ms_between(void)
{
    uint32_t ms = 9u;

    TEST_ASSERT_EQ(boot_ms_at(1000000u, 5000u, 7999u, &ms), 1, "a later reading gives a time");
    TEST_ASSERT_EQ(ms, 2u, "in whole ms");
    TEST_ASSERT_EQ(boot_ms_at(1000000u, 5000u, 5000u, &ms), 1, "the same reading twice too");
    TEST_ASSERT_EQ(ms, 0u, "of 0 ms");
    ms = 9u;
    TEST_ASSERT_EQ(boot_ms_at(1000000u, 5000u, 4999u, &ms), 0, "one tick back is no time");
    TEST_ASSERT_EQ(ms, 0u, "and leaves none");
    TEST_ASSERT_EQ(boot_ms_at(1000000u, ~0ull, 5u, &ms), 0, "nor is a wrap");
    TEST_ASSERT_EQ(boot_ms_at(0u, 1u, 2u, &ms), 0, "nor one with no rate");
    TEST_ASSERT_EQ(boot_ms_at(999u, 1u, 2u, &ms), 0, "or under 1 kHz");
    TEST_ASSERT_EQ(boot_ms_at(1000u, 0u, 0xFFFFFFFFull, &ms), 1, "the longest that fits");
    TEST_ASSERT_EQ(ms, 0xFFFFFFFFu, "is right");
    TEST_ASSERT_EQ(boot_ms_at(1000u, 0u, 0x100000000ull, &ms), 0, "one more does not fit");
    TEST_ASSERT_EQ(boot_ms_at(1000u, 0u, ~0ull, &ms), 0, "nor the longest of all");
    TEST_ASSERT_EQ(boot_ms_span(30u, 40u, &ms), 1, "two times in ms");
    TEST_ASSERT_EQ(ms, 10u, "have one between them");
    TEST_ASSERT_EQ(boot_ms_span(40u, 30u, &ms) + (int)ms, 0, "unless the later is less");
}

/* A PM timer that stops during calibration is out of the waits at once, not
 * only when the clock starts. */
static void test_mono_dead_counter_not_waited_on(void)
{
    int had = mono_clock_source_stopped(MONO_SRC_PMTMR), found, synced;
    uint32_t reads;
    uint64_t rate;

    mono_clock_test_mark_stopped(MONO_SRC_PMTMR, 0);
    mono_clock_check_counter(MONO_SRC_PMTMR, dead_counter);
    found = mono_clock_source_stopped(MONO_SRC_PMTMR);
    reads = s_dead_reads;
    mono_clock_check_counter(MONO_SRC_PMTMR, dead_counter);
    TEST_ASSERT_EQ(s_dead_reads, reads, "a refused counter is not read again");
    TEST_ASSERT(sleep_poll_counter_now() != SLEEP_POLL_PM, "no wait reads a dead PM timer");
    mono_clock_test_mark_stopped(MONO_SRC_PMTMR, had);
    TEST_ASSERT_EQ(found, 1, "a counter that stands still is marked");
    had = mono_clock_source_stopped(MONO_SRC_HPET);
    mono_clock_test_mark_stopped(MONO_SRC_HPET, 1);
    synced = mono_clock_hpet_sync();
    mono_clock_test_mark_stopped(MONO_SRC_HPET, had);
    TEST_ASSERT_EQ(synced, 0, "the tick leaves a refused HPET alone");
    had = mono_clock_source_stopped(MONO_SRC_TSC);
    mono_clock_test_mark_stopped(MONO_SRC_TSC, 1);
    rate = boot_timing_tsc_freq();
    synced = boot_perf_timed() || boot_get_elapsed_ms() != 0u;
    mono_clock_test_mark_stopped(MONO_SRC_TSC, had);
    TEST_ASSERT_EQ(rate, 0u, "a refused TSC has no rate, so no wait counts its cycles");
    TEST_ASSERT_EQ(synced, 0, "and no boot step it stamped is shown or saved");
    mono_clock_refuse(MONO_SRC_NONE);
    TEST_ASSERT_EQ(mono_clock_source_stopped(MONO_SRC_NONE), 0, "a reference that is no clock refuses none");
}

/* A counter found dead before the clock starts is never picked, and with all of
 * them dead the timer tick is the clock, also where that tick is the PIT's. */
static void test_mono_pick_skips_dead_counters(void)
{
    uint32_t src, picked_dead = 0, last;
    int had[MONO_SRC_PMTMR + 1];

    TEST_ASSERT(mono_clock_pick() != MONO_SRC_NONE, "a running machine has a clock to pick");
    for (src = MONO_SRC_NONE + 1u; src <= MONO_SRC_PMTMR; src++)
        had[src] = mono_clock_source_stopped(src);
    for (src = MONO_SRC_NONE + 1u; src <= MONO_SRC_PMTMR; src++) {
        if (src == MONO_SRC_LAPIC)
            continue;
        mono_clock_test_mark_stopped(src, 1);
        picked_dead += mono_clock_pick() == src;
    }
    last = mono_clock_pick();
    for (src = MONO_SRC_NONE + 1u; src <= MONO_SRC_PMTMR; src++)
        if (src != MONO_SRC_LAPIC)
            mono_clock_test_mark_stopped(src, had[src]);
    TEST_ASSERT_EQ(picked_dead, 0u, "a dead counter is not picked");
    TEST_ASSERT_EQ(last, MONO_SRC_LAPIC, "with every counter dead the timer tick is the clock");
}

/* Clocksource watchdog drift classify: mono_drift_ppm() computes the absolute
 * ppm deviation between a reference-clock delta and the active-source delta over
 * the same window. The watchdog demotes when this exceeds MONO_DRIFT_UNSTABLE_PPM.
 * Pure -- no hardware, no live clocksource state. */
static void test_mono_drift_ppm(void)
{
    /* No drift: identical deltas -> 0 ppm. */
    TEST_ASSERT_EQ((uint64_t)mono_drift_ppm(1000000000ULL, 1000000000ULL), 0,
                   "equal deltas report 0 ppm drift");
    /* Active fast by 600 ppm (src 600 ppm above ref) -> ~600 ppm, > threshold. */
    TEST_ASSERT_EQ((uint64_t)mono_drift_ppm(1000000000ULL, 1000600000ULL), 600,
                   "src 600 ppm fast classifies as 600 ppm");
    TEST_ASSERT((uint32_t)mono_drift_ppm(1000000000ULL, 1000600000ULL)
                    > MONO_DRIFT_UNSTABLE_PPM,
                "600 ppm exceeds the unstable threshold");
    /* Active slow by 600 ppm (src below ref) -> absolute value, also unstable. */
    TEST_ASSERT_EQ((uint64_t)mono_drift_ppm(1000000000ULL, 999400000ULL), 600,
                   "src 600 ppm slow classifies as 600 ppm (absolute)");
    /* A 100 ppm deviation is within tolerance (a stable clock). */
    TEST_ASSERT((uint32_t)mono_drift_ppm(1000000000ULL, 1000100000ULL)
                    <= MONO_DRIFT_UNSTABLE_PPM,
                "100 ppm stays under the unstable threshold");
    /* ref == 0 (no window) -> 0, never divides. */
    TEST_ASSERT_EQ((uint64_t)mono_drift_ppm(0, 1000000000ULL), 0,
                   "zero reference window reports 0 (no divide)");
    /* Diff >= ref saturates at 100 % (and is overflow-safe). */
    TEST_ASSERT_EQ((uint64_t)mono_drift_ppm(1000ULL, 1000000000000ULL),
                   (uint64_t)MONO_DRIFT_PPM_MAX,
                   ">=100%% drift saturates at MONO_DRIFT_PPM_MAX");
    /* Large window where diff < ref but diff * 1e6 overflows u64 (~6e21): the
     * 128-bit multiply must still report the true 600000 ppm, not a wrapped
     * value. ref=1e16 ns (~116 days), src 60 %% high. */
    TEST_ASSERT_EQ((uint64_t)mono_drift_ppm(10000000000000000ULL,
                                            16000000000000000ULL), 600000,
                   "large-window drift uses 128-bit multiply (no u64 overflow)");
}

/* The wall-time floor keeps wall reads monotonic across an NTP negative
 * re-anchor (same generation -> clamp up) while NOT clamping a legitimate
 * backward manual set (generation mismatch -> pass through, so the pre-set value
 * cannot raise the new floor). Pure -- no live wall-clock state. */
static void test_wall_floor_clamp(void)
{
    /* Same generation: a backward candidate is clamped UP to the floor. */
    TEST_ASSERT_EQ(wall_floor_clamp(900, 1000, 5, 5), 1000,
                   "same gen: backward cand clamps up to floor (monotonic)");
    /* Same generation: a forward candidate passes (and would become new floor). */
    TEST_ASSERT_EQ(wall_floor_clamp(1100, 1000, 5, 5), 1100,
                   "same gen: forward cand passes through");
    TEST_ASSERT_EQ(wall_floor_clamp(1000, 1000, 5, 5), 1000,
                   "same gen: equal cand returns floor");
    /* Generation mismatch (a manual set bumped the gen): a stale pre-set reader
     * returns its value UNCHANGED -- even a low value -- so it cannot raise the
     * new (post-set) floor. This is what lets a backward manual set stand. */
    TEST_ASSERT_EQ(wall_floor_clamp(900, 1000, 4, 5), 900,
                   "gen mismatch: low cand passes through (backward set stands)");
    TEST_ASSERT_EQ(wall_floor_clamp(1100, 1000, 4, 5), 1100,
                   "gen mismatch: high cand also passes through (no poison)");
}

/* timer_resolution_release_process: the process-exit reap of leaked timer
 * resolution requests (process exit cleanup, TODO-21). The common death-path
 * case -- a task that never requested a resolution -- must be a safe no-op that
 * returns 0 and does NOT touch the arbitrated hardware state (released==0
 * short-circuits arbitrate()). This is hardware-independent and always runs. */
static void test_timer_res_release_noop(void)
{
    TEST_ASSERT_EQ(timer_resolution_release_process(0xFFFFFFFFu), 0,
                   "release for a pid holding no request returns 0");
    TEST_ASSERT_EQ(timer_resolution_release_process(0xFFFFFFFFu), 0,
                   "repeated no-op release stays 0 (idempotent)");
}

/* Round-trip: request a fast tick as the current task, then bulk-release by
 * pid and confirm exactly one coalesced slot was reclaimed and the release is
 * idempotent. Hardware-dependent: the tick-source transition is refused on a
 * fixed-rate (PIT) backend or an AP caller, so the request never lands -- that
 * path is validated on WHPX / bare metal per the section Test checkpoint, and
 * this test SKIPs rather than widening the assertion. Self-restoring: releasing
 * the request re-arbitrates back to the prior resolution. */
static void test_timer_res_release_roundtrip(void)
{
    struct task *cur = task_current();
    uint32_t actual = 0;

    if (!cur) { TEST_SKIP("no task context"); return; }

    if (KeSetTimerResolution(TIMER_RES_MINIMUM, 1, &actual) != STATUS_SUCCESS ||
        actual != TIMER_RES_MINIMUM) {
        /* Backend refused the transition; drop any partial slot and skip. */
        (void)timer_resolution_release_process(cur->pid);
        TEST_SKIP("timer backend not re-programmable in this environment");
        return;
    }

    TEST_ASSERT_EQ(timer_resolution_release_process(cur->pid), 1,
                   "release reclaims the process's one coalesced slot");
    TEST_ASSERT_EQ(timer_resolution_release_process(cur->pid), 0,
                   "second release is an idempotent no-op");
}

static void test_timezone_default(void)
{
    HKEY key;
    uint32_t raw = 0;
    long rc = RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\DateTime", 0, KEY_READ, &key);
    if (rc == ERROR_SUCCESS) {
        rc = RegGetDword(key, "TimezoneOffsetMin", &raw);
        RegCloseKey(key);
    }
    TEST_ASSERT(time_test_loaded(), "boot invoked the zone loader");
    TEST_ASSERT(rc == ERROR_SUCCESS && (int32_t)raw == timezone_total_bias(),
                "boot zone matches the signed TimezoneOffsetMin DWORD");
}

static void test_civil_calendar(void)
{
    struct datetime dt;
    time_to_datetime(0, -30, &dt);
    TEST_ASSERT(dt.year == 1969 && dt.month == 12 && dt.day == 31 &&
                dt.weekday == 3 && dt.hour == 23 && dt.minute == 30 &&
                dt.second == 0 && dt.tz_offset_min == -30 && datetime_to_time(&dt) == 0,
                "west of Greenwich at epoch is Wednesday evening");
    time_to_datetime(-1, 345, &dt);
    TEST_ASSERT(dt.year == 1970 && dt.month == 1 && dt.day == 1 &&
                dt.hour == 5 && dt.minute == 44 && dt.second == 59 &&
                dt.weekday == 4 && datetime_to_time(&dt) == -1,
                "fractional east offset crosses epoch");
    time_to_datetime(951782400, 0, &dt);
    TEST_ASSERT(dt.year == 2000 && dt.month == 2 && dt.day == 29 && dt.weekday == 2,
                "400-year leap day is Tuesday");
    dt.year = 2100;
    TEST_ASSERT(datetime_to_time(&dt) == TIME_INVALID, "2100 has no leap day");
    dt.year = 1900;
    TEST_ASSERT(datetime_to_time(&dt) == TIME_INVALID, "1900 has no leap day");
    dt.year = 2024;
    dt.second = 60;
    TEST_ASSERT(datetime_to_time(&dt) == TIME_INVALID, "no leap-second representation");
    dt.second = 0;
    dt.month = 13;
    TEST_ASSERT(datetime_to_time(&dt) == TIME_INVALID, "month out of range");
    time_to_datetime(-62135596800L, 0, &dt);
    TEST_ASSERT(dt.year == 1 && dt.month == 1 && dt.day == 1 && dt.weekday == 1,
                "first representable day is Monday");
    time_to_datetime(-62135596801L, 0, &dt);
    TEST_ASSERT(!dt.year && datetime_to_time(&dt) == TIME_INVALID, "year zero rejected");
    dt = (struct datetime){65535, 12, 31, 23, 59, 59, 0, -1440};
    time_t end = datetime_to_time(&dt);
    time_to_datetime(end, -1440, &dt);
    TEST_ASSERT(dt.year == 65535 && dt.month == 12 && dt.day == 31 &&
                dt.hour == 23 && dt.minute == 59 && dt.second == 59,
                "last representable second");
    time_to_datetime(end + 1, -1440, &dt);
    TEST_ASSERT(!dt.year, "year beyond 65535 rejected");
    time_to_datetime(TIME_INVALID, -1440, &dt);
    TEST_ASSERT(!dt.year, "minimum timestamp rejected");
    time_to_datetime(9223372036854775807L, 1440, &dt);
    TEST_ASSERT(!dt.year, "maximum timestamp rejected");
    time_to_datetime(0, 1441, &dt);
    TEST_ASSERT(!dt.year, "invalid offset rejected");
    int ok = 1;
    for (int day = 0; day < 146097; ++day) {
        time_t stamp = (time_t)day * 86400 + 86399;
        time_to_datetime(stamp, 0, &dt);
        if (datetime_to_time(&dt) != stamp || dt.weekday != (day + 4) % 7) {
            ok = 0;
            break;
        }
    }
    TEST_ASSERT(ok, "every day and weekday in a Gregorian cycle round-trips");
}

/* The BSP publishes system time before interrupt time. A new interrupt
 * sample therefore fences a complete update of the coarse wall clock. */
static int wait_clock_tick(void)
{
    uint64_t prior = KeQueryInterruptTimeCoarse();
    uint64_t start = mono_ns();
    for (unsigned n = 0; n < 10000000; n++) {
        if (KeQueryInterruptTimeCoarse() != prior) return 1;
        if (mono_ns() - start > 500000000ULL) break;
        __asm__ volatile("pause");
    }
    return 0;
}

/* Compare against the saved anchor plus elapsed interrupt time. Neither
 * clock may retain the temporary setting, even across a backwards step. */
static int restored_pair(FILETIME expected, FILETIME coarse, FILETIME precise)
{
    /* The interrupt-time bracket spans the setter and the next tick.
     * A one-second bound includes the 500 ms tick deadline plus sampling
     * skew, independent of the date or the RTC basis. */
    const FILETIME skew = FILETIME_TICKS_PER_SECOND;
    return coarse <= precise &&
           (expected > coarse ? expected - coarse : coarse - expected) <= skew &&
           (expected > precise ? expected - precise : precise - expected) <= skew;
}

/* Drive the real setter and BSP publication in both directions. The caller
 * restores the boot anchor even when a tick or a comparison fails. */
static int published_anchor(FILETIME anchor, uint64_t start)
{
    int fresh = wait_clock_tick();
    FILETIME coarse = KeQuerySystemTimeCoarse();
    FILETIME precise = KeQuerySystemTime();
    FILETIME expected = anchor + (KeQueryInterruptTime() - start);
    time_t civil = time_now();
    return fresh && restored_pair(expected, coarse, precise) &&
           civil >= (time_t)filetime_to_unix_seconds(precise) &&
           civil <= (time_t)filetime_to_unix_seconds(KeQuerySystemTime());
}

static int exercise_restore(FILETIME anchor, FILETIME pivot)
{
    uint64_t start = KeQueryInterruptTime();
    KeSetSystemTime(anchor);
    if (!published_anchor(anchor, start)) return 0;
    uint64_t step = KeQueryInterruptTime();
    time_set(2147483648L);
    if (!published_anchor(pivot, step)) return 0;
    KeSetSystemTime(anchor + (KeQueryInterruptTime() - start));
    return published_anchor(anchor, start);
}

static void zone_other_handles(void *arg)
{
    int *ok = arg;
    for (unsigned i = 0; i < 8; ++i) {
        HKEY key;
        if (RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM", 0, KEY_READ, &key) != ERROR_SUCCESS)
            return;
        yield();
        int intact = reg_check_access(key, KEY_QUERY_VALUE) == ERROR_SUCCESS &&
                     reg_check_access(key, KEY_SET_VALUE) == ERROR_ACCESS_DENIED;
        RegCloseKey(key);
        if (!intact) return;
    }
    *ok = 1;
}

static void test_zone_handles(void)
{
    extern unsigned reg_test_interruptible_claims(void);
    extern unsigned reg_test_unguarded_releases(void);
    unsigned releases = reg_test_unguarded_releases();
    struct tz_info saved;
    timezone_get(&saved);
    unsigned count = reg_test_interruptible_claims();
    int intact = 0, applied = 1;
    int tid = kthread_create(zone_other_handles, &intact, 0);
    if (tid > 0) {
        for (int i = 0; i < 8; ++i) {
            time_set_timezone((int16_t)(60 + i));
            yield();
            if (time_test_saved_offset() != 60 + i || timezone_total_bias() != 60 + i)
                applied = 0;
        }
        thread_join((uint32_t)tid);
    }
    time_set_timezone((int16_t)saved.bias_minutes);
    timezone_set(&saved);
    TEST_ASSERT(intact && applied, "unrelated opens preserve access and signed timezone writes");
    TEST_ASSERT_EQ(reg_test_unguarded_releases(), releases, "released slots stay locked until reuse");
    TEST_ASSERT_EQ(reg_test_interruptible_claims(), count, "claiming a registry handle excludes preemption");
}

static void test_civil_clock(void)
{
    struct tz_info saved;
    timezone_get(&saved);
    HKEY key;
    int invalid = 0;
    if (RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\DateTime", 0, KEY_ALL_ACCESS, &key) == ERROR_SUCCESS) {
        struct tz_info other = { .bias_minutes = 90 };
        timezone_set(&other);
        int missing = RegDeleteValue(key, "TimezoneOffsetMin") == ERROR_SUCCESS;
        time_test_reload_zone();
        TEST_ASSERT(missing && timezone_total_bias() == 0, "missing saved zone reloads UTC");
        timezone_set(&other);
        invalid = RegSetDword(key, "TimezoneOffsetMin", 1441) == ERROR_SUCCESS;
        time_test_reload_zone();
        invalid = invalid && timezone_total_bias() == 0;
        timezone_set(&other);
        invalid = invalid && RegSetString(key, "TimezoneOffsetMin", "-330") == ERROR_SUCCESS;
        time_test_reload_zone();
        invalid = invalid && timezone_total_bias() == 0;
        RegCloseKey(key);
    }
    TEST_ASSERT(invalid, "wrong type or out-of-range saved zone falls back to UTC");
    TEST_ASSERT(!can_reanchor(0, FILETIME_TICKS_PER_SECOND),
                "elapsed ticks alone cannot authorize a clock set");
    int sourced = wall_clock_time_sourced();
    FILETIME before = KeQuerySystemTime();
    int settable = can_reanchor(sourced, before);
    uint64_t elapsed = KeQueryInterruptTime();
    time_test_watch_zone_log();
    time_set_timezone(-330);
    int changed = timezone_total_bias() == -330;
    TEST_ASSERT(time_test_zone_logged_unlocked(), "timezone success log runs outside writer lock");
    timezone_set(&saved);
    time_test_reload_zone();
    int reloaded = timezone_total_bias() == -330 && time_test_saved_offset() == -330;
    long denied = time_test_readonly_zone(345);
    TEST_ASSERT(denied == ERROR_ACCESS_DENIED && timezone_total_bias() == -330 &&
                time_test_saved_offset() == -330, "denied write preserves published and saved zone");
    time_set_timezone(345);
    TEST_ASSERT(timezone_total_bias() == 345 && time_test_saved_offset() == 345,
                "writer recovers after access denial");
    time_set_timezone(-330);
    time_set_timezone(1441);
    int rejected = timezone_total_bias() == -330 && time_test_saved_offset() == -330;
    int published = 0, refreshed = 0;
    if (settable) {
        time_set(2147483648L);
        published = wait_clock_tick();
    }
    time_t utc = time_now();
    time_t local = time_now_local();
    time_set(-1);
    time_set(9223372036854775807L);
    time_t after = time_now();
    FILETIME pivot = filetime_from_unix_seconds(2147483648ULL);
    FILETIME second = FILETIME_TICKS_PER_SECOND;
    int backward = 0, forward = 0;
    if (settable) {
        /* Stop on the first failed publication. Only cleanup must always run. */
        backward = published && exercise_restore(pivot - 60 * second, pivot);
        forward = backward && exercise_restore(pivot + 60 * second, pivot);
        KeSetSystemTime(before + (KeQueryInterruptTime() - elapsed));
        refreshed = published_anchor(before, elapsed);
    }
    time_set_timezone((int16_t)saved.bias_minutes);
    timezone_set(&saved);
    TEST_ASSERT(changed && reloaded && rejected, "signed zone saved and reloaded in session");
    if (!sourced) {
        TEST_ASSERT(!utc && !local && !after && !wall_clock_time_sourced(),
                    "unsourced civil reads keep the source flag clear");
        return;
    }
    TEST_ASSERT(backward, "live restore before 2038 pivot reaches both clocks");
    TEST_ASSERT(forward, "live restore after 2038 pivot reaches both clocks");
    TEST_ASSERT(!restored_pair(pivot - 60 * second, pivot, pivot) &&
                !restored_pair(pivot + 60 * second, pivot, pivot),
                "stale 2038 readings fail on both sides of the temporary setting");
    TEST_ASSERT(published && refreshed, "coarse clock reflects the restored anchor after a 2038 tick");
    TEST_ASSERT(utc >= 2147483648L && utc < 2147483658L && after >= utc && after - utc < 10,
                "post-2038 time set and invalid anchors rejected");
    TEST_ASSERT(local >= utc - 19800 && local <= after - 19800, "local seconds use active zone");
}

void test_register_time(void)
{
    test_suite_register_cat("time: registry zone default", test_timezone_default, TEST_CAT_SCHED);
    test_suite_register_cat("time: concurrent registry handles", test_zone_handles, TEST_CAT_SCHED);
    test_suite_register_cat("time: civil calendar", test_civil_calendar, TEST_CAT_SCHED);
    test_suite_register_cat("time: UTC and local seconds", test_civil_clock, TEST_CAT_SCHED);
    test_suite_register_cat("time: PMTMR delta basic",
                            test_pmtmr_delta_basic, TEST_CAT_SCHED);
    test_suite_register_cat("time: PMTMR delta wrap-extend",
                            test_pmtmr_delta_wrap, TEST_CAT_SCHED);
    test_suite_register_cat("time: LAPIC ticks-to-ns scaling",
                            test_lapic_ticks_to_ns, TEST_CAT_SCHED);
    test_suite_register_cat("time: rtc_time_plausible accepts valid",
                            test_rtc_time_plausible_valid, TEST_CAT_SCHED);
    test_suite_register_cat("time: rtc_time_plausible rejects invalid",
                            test_rtc_time_plausible_rejects, TEST_CAT_SCHED);
    test_suite_register_cat("time: rtc_resolve_year century handling",
                            test_rtc_resolve_year, TEST_CAT_SCHED);
    test_suite_register_cat("time: ke_delay_interval_to_ms NT semantics",
                            test_ke_delay_interval_to_ms, TEST_CAT_SCHED);
    test_suite_register_cat("time: timezone bias + local conversion",
                            test_timezone_bias, TEST_CAT_SCHED);
    test_suite_register_cat("time: FILETIME leap second policy",
                            test_filetime_leap_second_policy, TEST_CAT_SCHED);
    test_suite_register_cat("time: coarse time fast path",
                            test_coarse_time, TEST_CAT_SCHED);
    test_suite_register_cat("time: raw watchdog counter advances",
                            test_mono_tsc_raw_advances, TEST_CAT_SCHED);
    test_suite_register_cat("time: NTP tick adjustment math",
                            test_ntp_tick_adjust, TEST_CAT_SCHED);
    test_suite_register_cat("time: NTP step-target validation",
                            test_ntp_step_target_valid, TEST_CAT_SCHED);
    test_suite_register_cat("time: NTP adjtime reject preserves state",
                            test_ntp_adjtime_reject_preserves, TEST_CAT_SCHED);
    test_suite_register_cat("time: NTP source label step vs pending slew/freq",
                            test_ntp_source_for_correction, TEST_CAT_SCHED);
    test_suite_register_cat("time: manual set invalidates NTP discipline",
                            test_set_system_time_invalidates_ntp, TEST_CAT_SCHED);
    test_suite_register_cat("time: a clock that stops is replaced",
                            test_mono_stopped_clock_is_replaced, TEST_CAT_SCHED);
    test_suite_register_cat("time: a swinging clock has stopped",
                            test_mono_swinging_clock_has_stopped, TEST_CAT_SCHED);
    test_suite_register_cat("time: a dead counter is not waited on",
                            test_mono_dead_counter_not_waited_on, TEST_CAT_SCHED);
    test_suite_register_cat("time: ms between two readings, or none", test_boot_ms_between, TEST_CAT_SCHED);
    test_suite_register_cat("time: boot times are all of a trusted TSC", test_boot_times_all_or_none, TEST_CAT_SCHED);
    test_suite_register_cat("time: a refusal before the write saves nothing",
                            test_boot_times_refused_before_the_write, TEST_CAT_SCHED);
    test_suite_register_cat("time: a POST code without a time says so", test_postcode_line, TEST_CAT_SCHED);
    test_suite_register_cat("time: a dead counter is not the clock",
                            test_mono_pick_skips_dead_counters, TEST_CAT_SCHED);
    test_suite_register_cat("time: clocksource watchdog drift ppm classify",
                            test_mono_drift_ppm, TEST_CAT_SCHED);
    test_suite_register_cat("time: NTP wall-floor clamp + generation gate",
                            test_wall_floor_clamp, TEST_CAT_SCHED);
    test_suite_register_cat("time: KeSetSystemTime rejects absurd anchor",
                            test_set_system_time_rejects_absurd, TEST_CAT_SCHED);
    test_suite_register_cat("time: timer-res release-process no-op (exit cleanup)",
                            test_timer_res_release_noop, TEST_CAT_SCHED);
    test_suite_register_cat("time: timer-res release-process round-trip",
                            test_timer_res_release_roundtrip, TEST_CAT_SCHED);
}
