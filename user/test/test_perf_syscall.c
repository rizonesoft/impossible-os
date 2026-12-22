/* ============================================================================
 * test_perf_syscall.c -- perf binary: syscall latency baseline
 *
 * Measures round-trip ring 3 -> kernel -> ring 3 for the cheapest wired
 * syscall (SYS_YIELD, handler returns 0). Takes rounds of N samples for
 * SPAN_CYCLES, reports the lowest round median via UTEST_PERF as
 * `[PERF] sys_yield_ns=<n>` (scraped by the launcher's XML/JSON emit path
 * and log parsers) and GATES on the fastest sample three rounds confirm
 * (load-tolerant -- see CYCLE_CEILING).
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

/* Cycle ceiling for the fastest-of-N sys_yield round-trip. Cycle-based so
 * a 4 GHz TSC host and a 2 GHz TSC host are compared against the same
 * bound -- a 50_000 ns ceiling on the synthetic 2 GHz report would
 * fail spuriously on any > 2 GHz CPU.
 *
 * The gate uses the fastest sample, not the median: under TCG the guest TSC tracks HOST
 * time, so unrelated host load inflates most samples and drags the
 * median past any fixed bound. The fastest sample is one that
 * escaped host preemption, while a real syscall-path regression
 * inflates every sample INCLUDING it. CONFIRM_ROUNDS rounds must have
 * one as fast: a TSC that stands still once shortens samples in two
 * rounds at most, the ones it begins and ends in.
 *
 * 400k is about 3 times the settled TCG cost (126k cycles, measured
 * 2026-12-22; KVM 73k). The room is for a loaded host. Raise it only for a real,
 * understood regression -- never to mask one. */
#define CYCLE_CEILING  400000ULL

/* How long rounds are taken for, about a third of a second at 3 GHz. Under
 * TCG the same kernel's yield costs two to four times its settled value for
 * the first 150 to 200 ms of this program, and then falls by itself
 * (2026-12-15: 296k to 456k cycles, then 115k, in five runs of five). How
 * high it starts changed with kernel code that no yield runs, so one round at
 * the start says little. A slower yield path is slower in every round. */
#define SPAN_CYCLES    1000000000ULL

/* And no longer than this many changes of sys_uptime()'s second, one to two
 * seconds: a 100 MHz TSC, the slowest accepted, needs ten for SPAN_CYCLES, all
 * the launcher gives this program. */
#define SPAN_SECONDS   2

#define N_SAMPLES 32
#define CONFIRM_ROUNDS 3

/* Rounds in a row with a sample of no cycles at all, after which the counter
 * counts as stopped. The yields still take time then: about 0.4 s under TCG. */
#define STILL_ROUNDS 256u

typedef uint64_t (*counter_fn)(void);
typedef void (*yield_fn)(void);
typedef long (*seconds_fn)(void);

/* One measurement round: N samples, sorted; returns via out-params the
 * fastest and the median. Sorting is insertion sort (N=32; O(N^2) fine). 0 when the
 * counter stood still over a sample: such a round measured nothing. */
static int measure_round(counter_fn now, yield_fn yield, uint64_t *min_out, uint64_t *median_out)
{
    uint64_t samples[N_SAMPLES];
    unsigned int i, j;
    for (i = 0; i < N_SAMPLES; i++) {
        uint64_t t0 = now();
        yield();
        uint64_t t1 = now();
        samples[i] = t1 - t0;
    }
    for (i = 1; i < N_SAMPLES; i++) {
        uint64_t key = samples[i];
        j = i;
        while (j > 0 && samples[j - 1] > key) {
            samples[j] = samples[j - 1];
            j--;
        }
        samples[j] = key;
    }
    *min_out = samples[0];
    *median_out = samples[N_SAMPLES / 2];
    return samples[0] != 0;
}

/* Rounds for `span` cycles or SPAN_SECONDS. *min_out is the least that
 * CONFIRM_ROUNDS rounds' fastest samples reached (the third lowest of them),
 * *median_out the lowest round median. 0 when the counter gave fewer rounds. It
 * ends with the counter stopped too, on what was measured before. */
static int measure_span(counter_fn now, yield_fn yield, seconds_fn seconds, uint64_t span,
                        uint64_t *min_out, uint64_t *median_out)
{
    uint64_t begun = now(), low[CONFIRM_ROUNDS], min, median, t;
    long since = seconds();
    unsigned int still = 0, i;

    for (i = 0; i < CONFIRM_ROUNDS; i++)
        low[i] = ~0ULL;
    *median_out = ~0ULL;
    do {
        if (!measure_round(now, yield, &min, &median)) {
            if (++still == STILL_ROUNDS)
                break;
            continue;
        }
        still = 0;
        for (i = 0; i < CONFIRM_ROUNDS; i++) {
            if (min < low[i]) {
                t = low[i];
                low[i] = min;
                min = t;
            }
        }
        if (median < *median_out)
            *median_out = median;
    } while (now() - begun < span && seconds() - since < SPAN_SECONDS);
    *min_out = low[CONFIRM_ROUNDS - 1];
    return *min_out != ~0ULL;
}

/* A counter that a yield moves by s_fake_cost, but for the yields it stands
 * still, and less by s_fake_lost in the 32nd and 33rd, which end one round and
 * begin the next. A second is s_fake_second yields, 0 for a clock that stopped. */
static uint64_t s_fake_now, s_fake_cost = 100, s_fake_lost;
static unsigned int s_fake_yields, s_fake_stop, s_fake_resume, s_fake_second = 1000;

static uint64_t fake_now(void)
{
    return s_fake_now;
}

static void fake_yield(void)
{
    s_fake_yields++;
    if (s_fake_yields < s_fake_stop || s_fake_yields >= s_fake_resume)
        s_fake_now += s_fake_cost - (s_fake_yields == 32 || s_fake_yields == 33 ? s_fake_lost : 0);
}

static long fake_seconds(void)
{
    return s_fake_second ? (long)(s_fake_yields / s_fake_second) : 0;
}

static int fake_span(unsigned int stop, unsigned int resume, uint64_t *min_out)
{
    uint64_t median;

    s_fake_now = 0;
    s_fake_yields = 0;
    s_fake_stop = stop;
    s_fake_resume = resume;
    *min_out = 0;
    return measure_span(fake_now, fake_yield, fake_seconds, 100000 * s_fake_cost, min_out, &median);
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

    uint64_t min_cycles = 0, median_cycles = 0;

    UTEST_ASSERT(fake_span(~0u, ~0u, &min_cycles) && min_cycles == 100, "a running counter is measured");
    UTEST_ASSERT(fake_span(40, 200, &min_cycles) && min_cycles == 100, "a stall adds no round of no cycles");
    UTEST_ASSERT(fake_span(140, ~0u, &min_cycles) && min_cycles == 100, "one that stops ends the measurement");
    UTEST_ASSERT(!fake_span(70, ~0u, &min_cycles), "two rounds are too few to confirm");
    s_fake_second = 0;
    UTEST_ASSERT(!fake_span(0, ~0u, &min_cycles), "a dead one gives none");
    UTEST_ASSERT(s_fake_yields == STILL_ROUNDS * N_SAMPLES, "in bounded time, with no clock either");
    s_fake_second = 1000;
    UTEST_ASSERT(fake_span(~0u, ~0u, &min_cycles) && s_fake_yields < 2100, "a slow one ends by the clock");
    s_fake_cost = 500000;
    s_fake_lost = 350000;
    UTEST_ASSERT(fake_span(~0u, ~0u, &min_cycles) && min_cycles == 500000, "a short stall hides no slow yield");

    /* Warm: exercise the syscall path once so we do not bill a cold-I$
     * miss against the measurement. */
    sys_yield();

    if (!measure_span(read_tsc, real_yield, real_seconds, SPAN_CYCLES, &min_cycles, &median_cycles)) {
        UTEST_SKIP("the TSC does not run, so there is nothing to time a yield with");
        UTEST_END();
        return g_fail;
    }

    /* cycles -> ns: ns = cycles * 1e9 / hz. Order matters to avoid
     * overflow on large cycle counts. TCG can easily hit 1e5 cycles
     * for a single syscall; 1e5 * 1e9 = 1e14, fits uint64_t
     * comfortably. Approximate (TSC_HZ_ASSUMED is a fixed 2 GHz). */
    uint64_t median_ns = (median_cycles * 1000000000ULL) / TSC_HZ_ASSUMED;

    /* The median is the lowest of any round; the minimum the gate uses is
     * reported alongside. */
    UTEST_PERF("sys_yield_ns", median_ns);
    UTEST_PERF("sys_yield_cycles", median_cycles);
    UTEST_PERF("sys_yield_min_cycles", min_cycles);

    /* Assert on the fastest cycles (TSC-Hz-independent, host-load-tolerant --
     * see CYCLE_CEILING comment). A synthetic-ns threshold would fail
     * on > 2 GHz CPUs because the 2 GHz assumption above inflates the
     * reported ns by `real_hz / 2e9`. */
    UTEST_ASSERT(min_cycles < CYCLE_CEILING,
                 "sys_yield min < 400k cycles (TSC-Hz-independent, load-tolerant)");

    UTEST_END();
    return g_fail;
}
