/* ============================================================================
 * test_perf_syscall.c -- perf binary: syscall latency baseline
 *
 * Measures round-trip ring 3 -> kernel -> ring 3 for the cheapest wired
 * syscall (SYS_YIELD, handler returns 0). Times yields for SPAN_CYCLES,
 * reports the FASTEST-th fastest via UTEST_PERF (scraped by the launcher's
 * XML/JSON emit path and log parsers) and GATES on it (load-tolerant -- see
 * CYCLE_CEILING).
 *
 * Baseline policy (today, pre tests/perf-baseline.json consumer):
 *   - The binary itself owns the threshold via UTEST_ASSERT. A future
 *     libc JSON helper will read tests/perf-baseline.json and let the
 *     launcher or the test do drift detection.
 *   - One bound serves every platform (CYCLE_CEILING, in TSC cycles).
 *     Finer drift detection belongs to the baseline JSON.
 *
 * TSC -> ns conversion:
 *   - Ring 3 can read TSC directly (Impossible OS leaves CR4.TSD=0).
 *   - User mode has only `sys_uptime()` (1-second granularity) for
 *     wall-clock time. Calibrating TSC against sys_uptime would cost
 *     up to a full second of boot time -- disproportionate for a
 *     perf smoke. We use a fixed 2 GHz TSC assumption so the [PERF]
 *     ns value is APPROXIMATE (within ~2x of truth across runners).
 *     The actual PASS/FAIL assertion is cycle-based and TSC-Hz
 *     independent -- see `CYCLE_CEILING` below. When a sys_uptime_ns()
 *     syscall lands, this test can switch to it and tighten the
 *     report to true ns. Do NOT tighten the cycle ceiling to hide
 *     host-speed variance; raise it only for a real regression.
 * ============================================================================ */

#include "test.h"

UTEST_DEFINE_STATE();

/* Serialise and read TSC. LFENCE + RDTSC is the standard ordering for
 * latency measurement on modern x86. Prevents out-of-order execution
 * from polluting the delta. */
static uint64_t read_tsc(void)
{
    uint32_t lo, hi;
    __asm__ __volatile__("lfence; rdtsc"
                         : "=a"(lo), "=d"(hi)
                         :
                         : "memory");
    return ((uint64_t)hi << 32) | lo;
}

/* Assumed TSC frequency for the [PERF] ns report only. Real hardware
 * runs anywhere from 1.5 GHz to 4.5 GHz; 2 GHz lands in the middle so
 * the emitted ns value is within ~2x of wall time. The PASS/FAIL
 * assertion below is cycle-based and does not depend on this. */
#define TSC_HZ_ASSUMED  2000000000ULL

/* Cycle ceiling for a sys_yield round-trip. Cycle-based so a 4 GHz TSC host
 * and a 2 GHz TSC host are compared against the same bound -- a 50_000 ns
 * ceiling on the synthetic 2 GHz report would fail spuriously on any > 2 GHz
 * CPU.
 *
 * A pass proves that NEEDED yields truly took less, whatever one standstill of
 * the TSC did. Only a sample that holds part of a standstill reads short: the
 * two it begins and ends in, at most. Those wholly inside it read zero and are
 * not counted. So of NEEDED + FORGED samples under the ceiling, NEEDED are true.
 * With one or two fewer truly quick yields than that sum, either verdict may come.
 *
 * It takes the fastest, not the median: under TCG the guest TSC tracks HOST
 * time, so unrelated host load inflates most samples, while a real syscall-path
 * regression inflates every one.
 *
 * 400k is about 3 times the settled TCG cost (126k cycles, measured
 * 2026-12-22; KVM 73k). The room is for a loaded host. Raise it only for a real,
 * understood regression -- never to mask one. More than one standstill in
 * a run is outside what this survives. */
#define CYCLE_CEILING  400000ULL
#define NEEDED         8u
#define FORGED         2u
#define FASTEST        (NEEDED + FORGED)

/* How long yields are timed for, about a third of a second at 3 GHz. Under
 * TCG the same kernel's yield costs two to four times its settled value for
 * the first 150 to 200 ms of this program, and then falls by itself
 * (2026-12-15: 296k to 456k cycles, then 115k, in five runs of five). How
 * high it starts changed with kernel code that no yield runs, so the
 * start says little. A slower yield path is slower all the way. */
#define SPAN_CYCLES    1000000000ULL

/* And no longer than this many changes of sys_uptime()'s second, one to two
 * seconds: a 100 MHz TSC, the slowest accepted, needs ten for SPAN_CYCLES, all
 * the launcher gives this program. */
#define SPAN_SECONDS   2

/* Yields in a row of no cycles at all, after which the counter counts as
 * stopped. The yields still take time then: about 0.4 s under TCG. */
#define STILL_YIELDS 8192u

typedef uint64_t (*counter_fn)(void);
typedef void (*yield_fn)(void);
typedef long (*seconds_fn)(void);

/* Time yields for `span` cycles or SPAN_SECONDS, or until the counter counts
 * as stopped. *out is the FASTEST-th fastest, all ones when there were fewer:
 * too slow to tell is no pass. Returns how many were timed, or 0, which says
 * nothing about the yields: the counter stood still and left too few. */
static unsigned int measure(counter_fn now, yield_fn yield, seconds_fn seconds, uint64_t span, uint64_t *out)
{
    uint64_t begun = now(), low[FASTEST], t0, d, t;
    long since = seconds();
    unsigned int still = 0, stood = 0, timed = 0, i;

    for (i = 0; i < FASTEST; i++)
        low[i] = ~0ULL;
    do {
        t0 = now();
        yield();
        d = now() - t0;
        if (d == 0) {
            stood = 1;
            if (++still == STILL_YIELDS)
                break;
            continue;
        }
        still = 0;
        timed++;
        for (i = 0; i < FASTEST; i++) {
            if (d < low[i]) {
                t = low[i];
                low[i] = d;
                d = t;
            }
        }
    } while (now() - begun < span && seconds() - since < SPAN_SECONDS);
    *out = low[FASTEST - 1u];
    return stood != 0 && timed < FASTEST ? 0 : timed;
}

/* Time that a yield moves by s_fake_cost, or by 100 in the first s_fake_quick,
 * and a counter of it that stands still from s_fake_at for s_fake_still. A
 * second is s_fake_second yields, 0 for a clock that stopped. */
static uint64_t s_fake_time, s_fake_cost = 100, s_fake_at, s_fake_still;
static unsigned int s_fake_yields, s_fake_second = 1000, s_fake_quick;

static uint64_t fake_now(void)
{
    uint64_t into = s_fake_time > s_fake_at ? s_fake_time - s_fake_at : 0;

    return s_fake_time - (into < s_fake_still ? into : s_fake_still);
}

static void fake_yield(void)
{
    s_fake_yields++;
    s_fake_time += s_fake_yields <= s_fake_quick ? 100 : s_fake_cost;
}

static long fake_seconds(void)
{
    return s_fake_second ? (long)(s_fake_yields / s_fake_second) : 0;
}

static unsigned int fake_span(uint64_t at, uint64_t still, uint64_t *out)
{
    s_fake_time = 0;
    s_fake_yields = 0;
    s_fake_at = at;
    s_fake_still = still;
    return measure(fake_now, fake_yield, fake_seconds, 100000 * s_fake_cost, out);
}

/* One standstill at every half yield of a hundred, of several lengths: how
 * many change what a yield of s_fake_cost is found to cost. */
static unsigned int fake_sweep(void)
{
    static const unsigned int halves[] = { 1, 3, 20, 150 };
    unsigned int at, k, wrong = 0;
    uint64_t cycles;

    for (k = 0; k < 4; k++)
        for (at = 0; at < 200; at++)
            if (!fake_span(at * (s_fake_cost / 2), halves[k] * (s_fake_cost / 2), &cycles) || cycles != s_fake_cost)
                wrong++;
    return wrong;
}

/* The same before slow yields come after `quick` fast ones: how many runs pass
 * though fewer than NEEDED were fast, or fail though the counter never stopped
 * and FASTEST were. */
static unsigned int fake_edges(void)
{
    /* 500000 and 1000000 from the middle of a slow yield end in the middle of
     * another: two samples read short, the most that one standstill can do. */
    static const uint64_t lengths[] = { 0, 50, 150, 1000, 250000, 500000, 750000, 1000000, 1750000 };
    unsigned int at, k, pass, wrong = 0;
    uint64_t cycles, begin;

    for (s_fake_quick = 0; s_fake_quick <= FASTEST + 2u; s_fake_quick++) {
        for (at = 0; at < 2u * (s_fake_quick + 4u); at++) {
            begin = at < 2u * s_fake_quick ? at * 50u
                                           : s_fake_quick * 100u + (at - 2u * s_fake_quick) * (s_fake_cost / 2);
            for (k = 0; k < sizeof(lengths) / sizeof(lengths[0]); k++) {
                pass = fake_span(begin, lengths[k], &cycles) && cycles < CYCLE_CEILING;
                if (pass ? s_fake_quick < NEEDED : lengths[k] == 0 && s_fake_quick >= FASTEST)
                    wrong++;
            }
        }
    }
    s_fake_quick = 0;
    return wrong;
}

/* A counter that runs again for the last yields before the clock ends the run:
 * how many of those runs, all of fast yields, fail. */
static unsigned int fake_late(void)
{
    unsigned int left, wrong = 0;
    uint64_t cycles;

    for (left = 0; left <= 2u * FASTEST; left++)
        if (fake_span(0, 20000u - left * 50u, &cycles) && cycles >= CYCLE_CEILING)
            wrong++;
    return wrong;
}

static long real_seconds(void)
{
    return sys_uptime();
}

static void real_yield(void)
{
    sys_yield();
}

int main(void)
{
    UTEST_BEGIN("test_perf_syscall");

    uint64_t cycles = 0;

    UTEST_ASSERT(fake_span(0, 0, &cycles) && cycles == 100, "a running counter is measured");
    UTEST_ASSERT(fake_span(3900, ~0ULL, &cycles) == 39 && cycles == 100, "one that stops ends the measurement");
    UTEST_ASSERT(!fake_span(300, ~0ULL, &cycles), "one that stops too soon to tell gives none");
    s_fake_second = 0;
    UTEST_ASSERT(!fake_span(0, ~0ULL, &cycles), "nor does a dead one");
    UTEST_ASSERT(s_fake_yields == STILL_YIELDS, "in bounded time, with no clock either");
    s_fake_second = 100;
    UTEST_ASSERT(fake_span(0, 0, &cycles) && s_fake_yields <= 200, "a slow one ends by the clock");
    UTEST_ASSERT(fake_sweep() == 0, "one standstill changes no fast yield");
    UTEST_ASSERT(fake_late() == 0, "nor fails them when it leaves too few to tell");
    s_fake_cost = 500000;
    UTEST_ASSERT(fake_edges() == 0, "and passes no run without the yields it needs");
    UTEST_ASSERT(measure(fake_now, fake_yield, fake_seconds, 3 * s_fake_cost, &cycles) == 3 &&
                 cycles >= CYCLE_CEILING, "too few yields to tell are no pass");

    /* Warm: exercise the syscall path once so we do not bill a cold-I$
     * miss against the measurement. */
    sys_yield();

    if (!measure(read_tsc, real_yield, real_seconds, SPAN_CYCLES, &cycles)) {
        UTEST_SKIP("the TSC stood still and left too few yields to tell");
        UTEST_END();
        return g_fail;
    }

    /* Approximate: TSC_HZ_ASSUMED is a fixed 2 GHz. */
    UTEST_PERF("sys_yield_ns", cycles / (TSC_HZ_ASSUMED / 1000000000ULL));
    UTEST_PERF("sys_yield_cycles", cycles);

    /* In cycles, so that neither the TSC rate nor the host's load decides it
     * (see CYCLE_CEILING). */
    UTEST_ASSERT(cycles < CYCLE_CEILING,
                 "sys_yield < 400k cycles (TSC-Hz-independent, load-tolerant)");

    UTEST_END();
    return g_fail;
}
