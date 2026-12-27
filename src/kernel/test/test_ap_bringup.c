/* ============================================================================
 * test_ap_bringup.c -- AP bringup protocol (TODO-09-boot S10)
 *
 * Two halves. The PURE half pins the helpers the protocol's safety rests on:
 * the record revoke race (ap_rec_revoke), duplicate-identity refusal
 * (ap_rec_apic_in_use), the microsecond-to-TSC conversion behind the INIT
 * settle and post-SIPI waits (smp_us_to_tsc), and the per-CPU TSS selector
 * (gdt_tss_selector). The LIVE half reads what bringup already published and
 * fails on a real boot where an AP shares a TSS, runs without IST stacks, or
 * left its record claimable. Read-only: nothing here starts, stops or re-arms
 * a CPU.
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/smp.h"
#include "kernel/timer.h"
#include "kernel/boot_timing.h"
#include "kernel/gdt.h"
#include "kernel/time/mono_clock.h"   /* MONO_TSC_HZ_MIN/MAX */
#include "kernel/boot_info.h"
#include "kernel/acpi.h"
#include "kernel/mm/memmap.h"
#include "kernel/mm/vmm.h"
#include "kernel/mm/tlb.h"
#include "boot/boot_recovery_helpers.h"   /* the loader's own PM-timer arithmetic */

static void rec_set(struct ap_rec *r, uint32_t apic, uint32_t state)
{
    r->apic_id = apic;
    r->state = state;
    r->stack = 0x1000;
}

/* The BSP wins the revoke only while the record is ARMED, and winning makes
 * it terminal. A TAKEN record must stay TAKEN: the AP is running on it. */
static void test_rec_revoke_race(void)
{
    struct ap_rec r;

    rec_set(&r, 3, AP_REC_ARMED);
    TEST_ASSERT_EQ(ap_rec_revoke(&r), 1, "ARMED record: BSP wins the revoke");
    TEST_ASSERT_EQ(r.state, AP_REC_REVOKED, "won revoke leaves REVOKED");
    TEST_ASSERT_EQ(ap_rec_revoke(&r), 0, "REVOKED is terminal: second revoke loses");

    rec_set(&r, 3, AP_REC_TAKEN);
    TEST_ASSERT_EQ(ap_rec_revoke(&r), 0, "TAKEN record: AP already claimed");
    TEST_ASSERT_EQ(r.state, AP_REC_TAKEN, "lost revoke leaves the AP's claim intact");

    rec_set(&r, 3, AP_REC_EMPTY);
    TEST_ASSERT_EQ(ap_rec_revoke(&r), 0, "EMPTY record was never armed");
    TEST_ASSERT_EQ(r.state, AP_REC_EMPTY, "EMPTY untouched");

    rec_set(&r, 3, AP_REC_PREPARED);
    TEST_ASSERT_EQ(ap_rec_revoke(&r), 0, "PREPARED was never armed: nothing to revoke");
    TEST_ASSERT_EQ(r.state, AP_REC_PREPARED, "PREPARED untouched");

    rec_set(&r, 11, AP_REC_ARMED);
    r.stack = 0xABC000;
    (void)ap_rec_revoke(&r);
    TEST_ASSERT_EQ(r.apic_id, 11u, "revoke leaves the identity intact");
    TEST_ASSERT_EQ(r.stack, 0xABC000ull, "revoke leaves the stack field intact");

    TEST_ASSERT_EQ(ap_rec_revoke((struct ap_rec *)0), 0, "NULL record refused");
}

/* The production sequence: pass 1 prepares one record per MADT entry and
 * checks the next entry's identity against what it already prepared, BEFORE
 * any record is armed. A second entry with the same APIC ID must be refused
 * at that point. */
static void test_rec_prepare_reserves_identity(void)
{
    struct ap_rec t[4];
    uint32_t i;

    for (i = 0; i < 4; i++)
        rec_set(&t[i], 0, AP_REC_EMPTY);

    TEST_ASSERT_EQ(ap_rec_apic_in_use(t, 4, 5), 0, "first entry for ID 5 is free");
    TEST_ASSERT_EQ(ap_rec_prepare(&t[1], 5, 0x200000), 0, "prepare slot 1 for ID 5");
    TEST_ASSERT_EQ(t[1].state, AP_REC_PREPARED, "prepared, not claimable");
    TEST_ASSERT_EQ(t[1].apic_id, 5u, "prepared identity");
    TEST_ASSERT_EQ(t[1].stack, 0x200000ull, "prepared stack");
    TEST_ASSERT_EQ(ap_rec_apic_in_use(t, 4, 5), 1,
                   "a duplicate MADT entry for ID 5 is refused before any record is armed");

    TEST_ASSERT_EQ(ap_rec_prepare(&t[1], 6, 0x300000), -1, "a prepared record is never re-prepared");
    TEST_ASSERT_EQ(t[1].apic_id, 5u, "refused re-prepare changes nothing");
    TEST_ASSERT_EQ(ap_rec_prepare(&t[2], 6, 0), -1, "a zero stack is refused");
    TEST_ASSERT_EQ(t[2].state, AP_REC_EMPTY, "refused prepare leaves the record EMPTY");
    TEST_ASSERT_EQ(ap_rec_prepare((struct ap_rec *)0, 6, 0x1000), -1, "NULL record refused");
}

static void test_rec_apic_in_use(void)
{
    struct ap_rec t[4];
    uint32_t i;

    for (i = 0; i < 4; i++)
        rec_set(&t[i], 0, AP_REC_EMPTY);
    t[1].apic_id = 7;   /* EMPTY slot carrying a stale ID: not in use */
    TEST_ASSERT_EQ(ap_rec_apic_in_use(t, 4, 7), 0, "an EMPTY record claims no identity");

    t[2].apic_id = 9;
    t[2].state = AP_REC_REVOKED;
    TEST_ASSERT_EQ(ap_rec_apic_in_use(t, 4, 9), 1, "a REVOKED record still owns its ID");
    t[2].state = AP_REC_TAKEN;
    TEST_ASSERT_EQ(ap_rec_apic_in_use(t, 4, 9), 1, "a TAKEN record owns its ID");
    TEST_ASSERT_EQ(ap_rec_apic_in_use(t, 4, 10), 0, "other IDs are free");
    TEST_ASSERT_EQ(ap_rec_apic_in_use(t, 2, 9), 0, "search bounded by n");
    TEST_ASSERT_EQ(ap_rec_apic_in_use(t, 0, 9), 0, "n = 0 searches nothing");
    t[0].apic_id = 12;
    t[0].state = AP_REC_TAKEN;
    TEST_ASSERT_EQ(ap_rec_apic_in_use(t, 1, 12), 1, "a match in the first slot is found");

    t[3].apic_id = 0;
    t[3].state = AP_REC_ARMED;
    TEST_ASSERT_EQ(ap_rec_apic_in_use(t, 4, 0), 1, "APIC ID 0 is a real identity when armed");
    TEST_ASSERT_EQ(ap_rec_apic_in_use((const struct ap_rec *)0, 4, 9), 0, "NULL table refused");
}

/* Rounded UP and overflow-free: the protocol delays are minimums. */
static void test_us_to_tsc(void)
{
    TEST_ASSERT_EQ(smp_us_to_tsc(200, 1000000000ull), 200000ull, "200 us at 1 GHz");
    TEST_ASSERT_EQ(smp_us_to_tsc(200, 2400000001ull), 480001ull,
                   "a fractional tick rounds up, never down");
    TEST_ASSERT_EQ(smp_us_to_tsc(1, 999999ull), 1ull, "sub-MHz rate still waits one tick");
    TEST_ASSERT_EQ(smp_us_to_tsc(0, 3000000000ull), 0ull, "zero delay is zero ticks");
    TEST_ASSERT_EQ(smp_us_to_tsc(500, 0), 0ull, "zero Hz converts to zero (callers substitute a rate)");
    TEST_ASSERT_EQ(smp_us_to_tsc(10000, 3000000000ull), 30000000ull, "exact divisibility does not round up");
    TEST_ASSERT_EQ(smp_us_to_tsc(0xFFFFFFFFu, (1ull << 44) - 1), 75557863708317843ull,
                   "max us just below 2^44 Hz: exact ceiling, no overflow");
    TEST_ASSERT_EQ(smp_us_to_tsc(0xFFFFFFFFu, 1ull << 43), 37778931854161069ull,
                   "max us at 2^43 Hz: exact ceiling, no 64-bit overflow");
}

static uint64_t s_wait_tsc, s_wait_step;
static uint64_t wait_fake_tsc(void)
{
    s_wait_tsc += s_wait_step;
    return s_wait_tsc;
}

/* Runs for a while, then stops for good. */
static uint64_t wait_stopping_tsc(void)
{
    s_wait_tsc += s_wait_tsc < 1000u;
    return s_wait_tsc;
}

/* Changes at every read and gets nowhere. */
static uint64_t wait_swinging_tsc(void)
{
    s_wait_tsc = s_wait_tsc == 10u ? 20u : 10u;
    return s_wait_tsc;
}

static uint32_t wait_looks(smp_wait_t *w)
{
    uint32_t n = 1;

    while (n < 1000u && !smp_wait_over(w))
        n++;
    return n;
}

/* A cross-CPU wait runs with interrupts off, so its own counter is all that can
 * end it: by time while that moves, by looks once it has stopped. */
static void test_cross_cpu_wait_always_ends(void)
{
    smp_wait_t w = { wait_fake_tsc, 0, { .left = 100u, .still_max = 50u }, 1 };

    s_wait_tsc = 0;
    s_wait_step = 1u;
    TEST_ASSERT_EQ(wait_looks(&w), 101u, "a counter that moves ends it by time, past the limit of looks");
    w.last = s_wait_tsc;
    w.span = (timer_span_t){ .left = 100u, .still_max = 50u };
    s_wait_step = 0;
    TEST_ASSERT_EQ(wait_looks(&w), 50u, "one that has stopped ends it after the limit");
    TEST_ASSERT(smp_wait_over(&w), "and it stays over");
    s_wait_step = 1u;
    TEST_ASSERT_EQ(wait_looks(&w), 1u, "also when the counter runs again");
    s_wait_tsc = 10u;
    w = (smp_wait_t){ wait_swinging_tsc, 10u, { .left = 100u, .still_max = 50u }, 1 };
    TEST_ASSERT_EQ(wait_looks(&w), 50u, "one that swings between two values ends it after the limit too");
    s_wait_tsc = 10u;
    w = (smp_wait_t){ wait_swinging_tsc, 10u, { .left = 5u, .still_max = 50u }, 1 };
    TEST_ASSERT_EQ(wait_looks(&w), 50u, "also when it swings by more than the whole wait");
    /* No rate: only the looks count, whatever the TSC does, and never none. */
    smp_wait_set(&w, 2u, 0);
    TEST_ASSERT_EQ(wait_looks(&w), 2u * SMP_WAIT_STILL_PER_US, "without a rate the looks alone end it");
    {
        int was = mono_clock_source_stopped(MONO_SRC_TSC);

        uint64_t rate;

        /* The TSC is refused after the start, also where smp_init() had measured its rate
         * against the tick. */
        mono_clock_test_mark_stopped(MONO_SRC_TSC, 1);
        rate = smp_test_set_tick_rate(2000000000ull);
        TEST_ASSERT_EQ(smp_ticks(1000u), 0ull, "a refused TSC has no rate, one from the tick included");
        smp_wait_begin(&w, 2u);
        TEST_ASSERT(!smp_wait_over(&w), "a TSC refused after the start does not end a wait at its first look");
        TEST_ASSERT_EQ(tlb_shootdown(MM_HHDM_BASE, 1u), 0, "and a shootdown still reaches the other CPUs");
        (void)smp_test_set_tick_rate(rate);
        mono_clock_test_mark_stopped(MONO_SRC_TSC, was);
    }
    /* A counter that steps back behind the start of the wait. */
    s_wait_tsc = 5u;
    s_wait_step = 0;
    w = (smp_wait_t){ wait_fake_tsc, 10u, { .left = 100u, .still_max = 50u }, 1 };
    TEST_ASSERT_EQ(wait_looks(&w), 50u, "a counter that steps back does not end it at once");
    smp_wait_set(&w, 2000u, 3000000000ull);
    TEST_ASSERT_EQ(w.span.left, 6000000ull, "a wait lasts the time asked");
    TEST_ASSERT_EQ(w.span.still_max, 2000ull * SMP_WAIT_STILL_PER_US, "or that many looks at a stopped counter");
}

/* One rate for every cross-CPU wait: the qualified clock, then the loader;
 * never a guess. */
static void test_pick_tsc_hz(void)
{
    const uint64_t g = 1000000000ull;

    TEST_ASSERT_EQ(smp_pick_tsc_hz(2 * g, 3 * g), 2 * g, "the qualified clock wins");
    TEST_ASSERT_EQ(smp_pick_tsc_hz(0, 3 * g), 3 * g, "then the loader");
    TEST_ASSERT_EQ(smp_pick_tsc_hz(MONO_TSC_HZ_MAX + 1, 3 * g), 3 * g, "an implausible clock is passed over");
    TEST_ASSERT_EQ(smp_pick_tsc_hz(0, MONO_TSC_HZ_MIN), MONO_TSC_HZ_MIN, "slowest accepted");
    TEST_ASSERT_EQ(smp_pick_tsc_hz(0, MONO_TSC_HZ_MAX), MONO_TSC_HZ_MAX, "fastest accepted");
    TEST_ASSERT_EQ(smp_pick_tsc_hz(0, MONO_TSC_HZ_MIN - 1), 0ull, "too slow refused");
    TEST_ASSERT_EQ(smp_pick_tsc_hz(0, MONO_TSC_HZ_MAX + 1), 0ull, "too fast refused");
    TEST_ASSERT_EQ(smp_pick_tsc_hz(0, 0), 0ull, "nothing measured: no guess");
    TEST_ASSERT_EQ(smp_delay_hz(0, 3 * g, 1), 3 * g, "a delay trusts the loader on an invariant TSC");
    TEST_ASSERT_EQ(smp_delay_hz(0, 3 * g, 0), 0ull, "and no rate on one that may speed up");
    if (smp_cpu_count() > 1 && !mono_clock_source_stopped(MONO_SRC_TSC))
        TEST_ASSERT(smp_ticks(1000) > 0, "this machine's TSC rate is known");
}

/* A machine whose loader gave no rate: five ticks' cycles times the tick rate. */
/* A clock that moves with the tick: 20,000,000 cycles for each, and one for each
 * look. What a measurement by it returns is known, whatever the host does,
 * unless two ticks came between two looks (`s_tick_jump`). */
#define TICK_CLOCK_PERIOD  20000000ull

static uint64_t s_tick_seen;
static uint32_t s_tick_looks, s_tick_jump;

static uint64_t tick_clock(void)
{
    uint64_t t = system_get_ticks();

    if (t != s_tick_seen) {
        s_tick_jump |= s_tick_seen != 0 && t - s_tick_seen > 1u;
        s_tick_seen = t;
        s_tick_looks = 0;
    }
    return t * TICK_CLOCK_PERIOD + ++s_tick_looks;
}

static void test_tick_rate_exact(void)
{
    uint32_t i, high = 0, hz = system_get_freq();
    uint64_t want = smp_tick_rate(SMP_TICK_SPAN * TICK_CLOCK_PERIOD, hz), got;

    for (i = 0; i < 10u; i++) {
        s_tick_seen = 0;
        s_tick_jump = 0;
        got = smp_measure_tick_rate(tick_clock, SMP_TICK_BUDGET);
        TEST_ASSERT(got >= want - want / 1000u, "five ticks are never measured as fewer");
        if (got <= want + want / 1000u)
            return;
        /* A host pause just after a tick was counted hides one more tick from
         * both looks, so one high reading proves nothing. */
        if (!s_tick_jump)
            high++;
    }
    if (high < 5u) {
        TEST_SKIP("ticks came in pairs in most readings");
        return;
    }
    TEST_ASSERT(0, "five ticks are measured as five, within 0.1%");
}

static void test_tick_rate(void)
{
    const uint64_t p = 20000000ull;                 /* one 10 ms tick at 2 GHz */
    uint64_t loader = boot_timing_tsc_freq(), measured;
    uint32_t i, bits = acpi_pmtimer_is_32bit() ? 32u : 24u;

    TEST_ASSERT_EQ(smp_tick_rate(SMP_TICK_SPAN * p, 100), 2502500100ull, "on time: a quarter high");
    /* Four periods of a PIT at 1193182 / 11931 Hz, which reports 100. */
    TEST_ASSERT(smp_tick_rate((SMP_TICK_SPAN - 1u) * 19998625u, 100) >= 2000000000ull,
                "the first tick a whole period late: never low");
    TEST_ASSERT_EQ(smp_tick_rate(MONO_TSC_HZ_MAX, 100), MONO_TSC_HZ_MAX, "a long pause: the fastest accepted");
    TEST_ASSERT_EQ(smp_tick_rate(SMP_TICK_SPAN, 100), MONO_TSC_HZ_MAX, "slower than any TSC: the longest waits");
    TEST_ASSERT_EQ(smp_tick_rate(SMP_TICK_SPAN * p, 0), MONO_TSC_HZ_MAX, "no tick rate: the longest waits");
    TEST_ASSERT_EQ(smp_measure_tick_rate(mono_tsc_raw, 0), MONO_TSC_HZ_MAX, "a stopped tick ends the measurement");
    s_wait_tsc = 0;
    s_wait_step = 0;
    TEST_ASSERT_EQ(smp_measure_tick_rate(wait_fake_tsc, SMP_TICK_BUDGET), MONO_TSC_HZ_MAX,
                   "a stopped counter gives no rate");
    TEST_ASSERT_EQ(smp_measure_tick_rate(wait_stopping_tsc, SMP_TICK_BUDGET), MONO_TSC_HZ_MAX,
                   "nor does one that stops on the way");
    TEST_ASSERT_EQ(smp_min_ticks(10000u, 2000000000ull), 20000000ull, "a startup delay at a known rate");
    TEST_ASSERT_EQ(smp_min_ticks(10000u, 0), smp_us_to_tsc(10000u, MONO_TSC_HZ_MAX),
                   "and at the fastest with none, whatever was measured");

    if (loader == 0) {
        TEST_SKIP("no loader rate to compare with");
        return;
    }
    /* Never low, and high only by the time that passed. A busy host delivers a
     * tick up to several periods late, so a reading is judged by the PM timer's
     * count of the whole call, never by what five ticks should have taken. The
     * loader's rate is held to the same clock, by the 1/32 it was agreed to. */
    if (acpi_get_pmtimer_port() == 0) {
        TEST_SKIP("no PM timer to compare with");
        return;
    }
    for (i = 0; i < 10u; i++) {
        uint64_t t0a = mono_tsc_raw(), t0b, t1a, t1b, ticks, pm_hz, most;
        uint32_t p0 = acpi_pmtimer_read_value(), p1;

        t0b = mono_tsc_raw();
        measured = smp_measure_tick_rate(mono_tsc_raw, SMP_TICK_BUDGET);
        t1a = mono_tsc_raw();
        p1 = acpi_pmtimer_read_value();
        t1b = mono_tsc_raw();
        if (measured == MONO_TSC_HZ_MAX)
            continue;                       /* the tick or the TSC stopped */
        TEST_ASSERT(measured >= loader - loader / 20u, "the measured rate never cuts a wait short");
        ticks = boot_pm_ticks(p0, p1, bits);
        pm_hz = boot_tsc_hz_from_pm_sample(t0a, t0b, t1a, t1b, ticks);
        if (pm_hz == 0)
            continue;                       /* the host paused while a clock was read */
        TEST_ASSERT(pm_hz >= loader - loader / BOOT_RATE_SPREAD_DIV &&
                    pm_hz <= loader + loader / BOOT_RATE_SPREAD_DIV,
                    "the loader's rate is the PM timer's within 1/32");
        /* All the call's cycles over the periods the function counts. */
        most = smp_tick_rate(t1b - t0a, system_get_freq());
        TEST_ASSERT(measured <= most, "a reading counts no more cycles than the call took");
        return;
    }
    TEST_SKIP("the host paused in every reading");
}

static void test_tss_selector(void)
{
    TEST_ASSERT_EQ(gdt_tss_selector(0), GDT_TSS_SEG, "BSP keeps the 0x28 TSS selector");
    TEST_ASSERT_EQ(gdt_tss_selector(1), 0x38u, "CPU 1 TSS follows the BSP's 16-byte descriptor");
    TEST_ASSERT_EQ(gdt_tss_selector(MAX_CPUS - 1), (uint16_t)(0x28u + 16u * (MAX_CPUS - 1)),
                   "last CPU's selector");
    TEST_ASSERT_EQ(gdt_tss_selector(MAX_CPUS), 0u, "past MAX_CPUS: no selector");
    TEST_ASSERT_EQ(gdt_tss_selector(0xFFFFFFFFu), 0u, "UINT32_MAX: no selector, no wrap");
    TEST_ASSERT((uint32_t)gdt_tss_selector(MAX_CPUS - 1) + 15u < GDT_NUM_ENTRIES * 8u,
                "the last TSS descriptor fits inside the GDT limit");
}

/* Live: every online CPU runs on its OWN TSS with its own guarded IST1-3. */
static void test_live_per_cpu_tss(void)
{
    uint32_t c, d;
    unsigned k;

    for (c = 0; c < MAX_CPUS; c++) {
        struct per_cpu_data *pc;

        if (!smp_cpu_is_online(c))
            continue;
        pc = smp_get_cpu(c);
        TEST_ASSERT(pc != (struct per_cpu_data *)0, "online CPU has a per-CPU block");
        if (!pc)
            continue;
        TEST_ASSERT_EQ(pc->tr_selector, gdt_tss_selector(c), "CPU loaded its own TSS selector");
        for (k = 1; k <= 3; k++) {
            uint64_t ist = gdt_get_cpu_ist(c, k);
            unsigned j;

            TEST_ASSERT(ist != 0, "online CPU has IST1-3 populated");
            TEST_ASSERT_EQ(ist & 0xFFFull, 0ull, "IST stack top is page aligned");
            TEST_ASSERT(mm_virt_in_hhdm(ist - 1u), "IST stack is at its direct-map address");
            /* Every (CPU, slot) pair against every earlier one, the same CPU's
             * other slots included: any alias lets a nested or concurrent
             * exception overwrite a live frame. */
            for (d = 0; d <= c; d++) {
                if (!smp_cpu_is_online(d))
                    continue;
                for (j = 1; j <= 3; j++) {
                    if (d == c && j >= k)
                        break;
                    TEST_ASSERT(ist != gdt_get_cpu_ist(d, j), "no two IST stacks alias");
                }
            }
        }
        TEST_ASSERT(mm_virt_in_hhdm((c ? pc->rsp0 : (uint64_t)bsp_entry_stack_top()) - 1u),
                    "first ring-0 entry stack is at its direct-map address");
        TEST_ASSERT(mm_virt_in_hhdm(gdt_get_cpu_rsp0(c) - 1u),
                    "the TSS's ring-0 stack is at its direct-map address");
        TEST_ASSERT_EQ(gdt_get_cpu_ist(c, 0), 0ull, "IST index 0 means no IST");
        TEST_ASSERT_EQ(gdt_get_cpu_ist(c, 4), 0ull, "IST4 is not assigned");
        TEST_ASSERT_EQ(gdt_get_cpu_ist(c, 8), 0ull, "IST index past 7 refused");
        TEST_ASSERT_EQ(gdt_get_cpu_ist(c, 0xFFFFFFFFu), 0ull, "IST index UINT_MAX refused");
    }
    /* Slots past the discovered count never had a TSS published. */
    for (c = smp_cpu_present_count(); c < MAX_CPUS; c++)
        TEST_ASSERT_EQ(gdt_get_cpu_ist(c, 1), 0ull, "a CPU with no published TSS reports no IST");
    TEST_ASSERT_EQ(gdt_get_cpu_ist(0, 1), gdt_get_ist(1), "CPU 0 IST is the BSP TSS's");
    TEST_ASSERT_EQ(gdt_get_cpu_ist(MAX_CPUS, 1), 0ull, "no TSS past MAX_CPUS");
}

/* Live: the trampoline's GS_BASE source. An AP computes &cpu_data[index] from
 * these two words before it loads the kernel IDT, so they must name the real
 * per-CPU array, and every online CPU's block must be self-consistent. */
static void test_live_percpu_handoff(void)
{
    const volatile uint8_t *env = (const volatile uint8_t *)smp_ap_envelope();
    const volatile uint8_t *data;
    uint64_t base;
    uint32_t stride;
    uint32_t c, aps = 0;

    for (c = 1; c < MAX_CPUS; c++)
        aps += smp_cpu_is_online(c) ? 1u : 0u;
    if (aps == 0 || !env) {
        TEST_SKIP("no AP was started: smp_init writes no trampoline data on one CPU");
        return;
    }
    data = env + (AP_DATA_BASE - AP_TRAMPOLINE_ADDR);
    base = *(const volatile uint64_t *)(data + AP_OFF_PERCPU);
    stride = *(const volatile uint32_t *)(data + AP_OFF_PCPU_STRIDE);
    TEST_ASSERT_EQ(base, (uint64_t)(uintptr_t)smp_get_cpu(0), "AP_DATA names the per-CPU array");
    TEST_ASSERT_EQ(stride, (uint32_t)sizeof(struct per_cpu_data), "AP_DATA stride is one per-CPU block");
    for (c = 1; c < MAX_CPUS; c++) {
        struct per_cpu_data *pc;

        if (!smp_cpu_is_online(c))
            continue;
        pc = smp_get_cpu(c);
        TEST_ASSERT_EQ((uint64_t)(uintptr_t)pc, base + (uint64_t)c * stride,
                       "trampoline arithmetic lands on this CPU's block");
        TEST_ASSERT(pc->self == pc, "online AP block's gs:0 points at itself");
        TEST_ASSERT_EQ(pc->cpu_id, c, "online AP block carries its own index");
    }
}

/* Release undoes install on a slot no CPU uses: the lookup and IST stacks go,
 * and the slot can be installed again. Runs only on a free last slot. */
static void test_release_ap_tss(void)
{
    uint32_t slot = MAX_CPUS - 1u;
    unsigned k;

    if (smp_cpu_is_online(slot) || gdt_get_cpu_ist(slot, 1) != 0) {
        TEST_SKIP("last CPU slot is in use on this machine");
        return;
    }
    gdt_release_ap_tss(0);
    TEST_ASSERT(gdt_get_cpu_ist(0, 1) != 0, "release never touches the BSP TSS");
    gdt_release_ap_tss(slot);   /* nothing published: a no-op */

    TEST_ASSERT_EQ(gdt_install_ap_tss(slot, 0x1000ull), gdt_tss_selector(slot), "install on a free slot");
    for (k = 1; k <= 3; k++)
        TEST_ASSERT(gdt_get_cpu_ist(slot, k) != 0, "installed slot has IST1-3");
    TEST_ASSERT_EQ(gdt_install_ap_tss(slot, 0x1000ull), 0u, "a published slot refuses a second install");

    gdt_release_ap_tss(slot);
    for (k = 1; k <= 3; k++)
        TEST_ASSERT_EQ(gdt_get_cpu_ist(slot, k), 0ull, "released slot reports no IST");
    TEST_ASSERT_EQ(gdt_install_ap_tss(slot, 0x1000ull), gdt_tss_selector(slot),
                   "a released slot can be installed again");
    gdt_release_ap_tss(slot);
    TEST_ASSERT_EQ(gdt_get_cpu_ist(slot, 1), 0ull, "slot left free");
}

/* Live: after bringup no record is claimable, and every online AP's record is
 * TAKEN under its own APIC ID. */
static void test_live_records_terminal(void)
{
    const volatile uint8_t *env = (const volatile uint8_t *)smp_ap_envelope();
    const volatile struct ap_rec *recs;
    uint32_t i;

    if (!env) {
        TEST_SKIP("no AP envelope: the boot ran on the BSP alone");
        return;
    }
    recs = (const volatile struct ap_rec *)(env + (AP_REC_BASE - AP_TRAMPOLINE_ADDR));

    for (i = 0; i < AP_REC_COUNT; i++)
        TEST_ASSERT(recs[i].state != AP_REC_ARMED, "no bringup record is left ARMED");
    for (i = 1; i < MAX_CPUS; i++) {
        struct per_cpu_data *pc;

        if (!smp_cpu_is_online(i))
            continue;
        pc = smp_get_cpu(i);
        if (!pc)
            continue;
        TEST_ASSERT_EQ(recs[i].state, AP_REC_TAKEN, "online AP claimed its own record");
        TEST_ASSERT_EQ(recs[i].apic_id, pc->lapic_id, "record identity matches the AP's LAPIC ID");
    }
}

/* The envelope is reached only through the direct map, and only when the
 * loader claimed it: the published view is the HHDM alias of the trampoline
 * page when BOOT_CAP_AP_ENVELOPE is present and bringup was prepared, and
 * the kernel root keeps no identity leaf for it then; an unclaimed page stays
 * mapped. The root walk reads no frame (higher-half startup). */
static void test_envelope_view(void)
{
    volatile void *env = smp_ap_envelope();
    int claimed = (g_boot_info.caps_present & (uint64_t)BOOT_CAP_AP_ENVELOPE) != 0;

    const char *why = smp_ap_disabled_reason();

    if (env)
        TEST_ASSERT_EQ(vmm_get_physical((uintptr_t)AP_TRAMPOLINE_ADDR), 0ull,
                       "kernel root has no identity leaf for the envelope page");
    if (!claimed)
        TEST_ASSERT_EQ(vmm_get_physical((uintptr_t)AP_TRAMPOLINE_ADDR), (uint64_t)AP_TRAMPOLINE_ADDR,
                       "unclaimed envelope: the page stays mapped, it may be the firmware's");

    /* Bringup is off when the loader refused, and also when the kernel could
     * not prepare it (no frames for the bootstrap root): same end state. */
    if (!claimed || !env) {
        TEST_ASSERT_EQ((uint64_t)(uintptr_t)env, 0ull, "bringup off: no view published");
        TEST_ASSERT_EQ((uint64_t)smp_ap_boot_root(), 0ull, "bringup off: no bootstrap root");
        TEST_ASSERT_EQ((uint64_t)smp_cpu_count(), 1ull, "bringup off: the BSP runs alone");
        if (acpi_get_cpu_count() > 1)
            TEST_ASSERT(why != NULL, "bringup off: the reason is recorded");
        return;
    }
    TEST_ASSERT_EQ((uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)mm_phys_to_hhdm(AP_TRAMPOLINE_ADDR),
                   "envelope view is the direct-map alias of the trampoline page");
    TEST_ASSERT_EQ(vmm_get_physical((uintptr_t)env), (uint64_t)AP_TRAMPOLINE_ADDR,
                   "envelope alias translates to the trampoline frame");
}

/* The bootstrap root APs start on: below 4 GiB for the 32-bit CR3 load, the
 * kernel root's upper half, and in the low half only the envelope's identity
 * leaf. Walked through the direct map, entry by entry. */
/* Present is the machine's enabled-CPU count on every path: AP bringup
 * disabled, an AP that could not be prepared, an AP abandoned or parked. */
static void test_present_is_discovery(void)
{
    uint32_t i, madt = 0;

    for (i = 0; i < acpi_get_cpu_count() && madt < MAX_CPUS; i++) {
        const struct cpu_info *ci = acpi_get_cpu_info(i);
        if (ci && ci->enabled)
            madt++;
    }
    TEST_ASSERT_EQ((uint64_t)smp_cpu_present_count(), (uint64_t)(madt ? madt : 1u),
                   "present counts every enabled MADT CPU");
    TEST_ASSERT(smp_cpu_count() <= smp_cpu_present_count(), "online never exceeds present");
}

static void test_boot_root_shape(void)
{
    uintptr_t root = smp_ap_boot_root();
    uint64_t kroot, *pml4, *pdpt, *pd, *pt;
    const uint64_t *kpml4;
    uint32_t i, extra = 0u;

    if (!root) {
        TEST_SKIP("no AP bringup was attempted on this boot");
        return;
    }
    __asm__ volatile("mov %%cr3, %0" : "=r"(kroot));
    kroot &= PTE_ADDR_MASK;
    TEST_ASSERT(root != (uintptr_t)kroot, "APs never start on the kernel root");
    TEST_ASSERT((uint64_t)root + 4u * VMM_PAGE_SIZE <= 0x100000000ull, "bootstrap root lies below 4 GiB");
    TEST_ASSERT_EQ((uint64_t)root & (VMM_PAGE_SIZE - 1u), 0ull, "bootstrap root is page aligned");
    pml4 = (uint64_t *)mm_phys_to_hhdm(root);
    kpml4 = (const uint64_t *)mm_phys_to_hhdm(kroot);
    TEST_ASSERT_EQ(kpml4[511], pml4[511], "kernel image PML4 slot shared");
    TEST_ASSERT_EQ(kpml4[(MM_HHDM_BASE >> 39) & 511u], pml4[(MM_HHDM_BASE >> 39) & 511u],
                   "direct-map PML4 slot shared");
    for (i = 1; i < 256; i++)
        extra += pml4[i] != 0 ? 1u : 0u;
    TEST_ASSERT_EQ(extra, 0u, "low half holds nothing but the envelope's slot");
    TEST_ASSERT(pml4[0] & VMM_FLAG_PRESENT, "envelope PML4 slot present");
    pdpt = (uint64_t *)mm_phys_to_hhdm(pml4[0] & PTE_ADDR_MASK);
    TEST_ASSERT(pdpt[0] & VMM_FLAG_PRESENT, "envelope PDPT slot present");
    TEST_ASSERT_EQ(pdpt[0] & VMM_FLAG_HUGE, 0ull, "envelope PDPT slot is a table");
    pd = (uint64_t *)mm_phys_to_hhdm(pdpt[0] & PTE_ADDR_MASK);
    TEST_ASSERT(pd[0] & VMM_FLAG_PRESENT, "envelope PD slot present");
    TEST_ASSERT_EQ(pd[0] & VMM_FLAG_HUGE, 0ull, "envelope PD slot is a table");
    extra = 0u;
    for (i = 1; i < 512; i++)
        extra += (pdpt[i] != 0 ? 1u : 0u) + (pd[i] != 0 ? 1u : 0u);
    TEST_ASSERT_EQ(extra, 0u, "the envelope's PDPT and PD hold no other entry");
    pt = (uint64_t *)mm_phys_to_hhdm(pd[0] & PTE_ADDR_MASK);
    extra = 0u;
    for (i = 0; i < 512; i++)
        if (i != (AP_TRAMPOLINE_ADDR >> 12))
            extra += pt[i] != 0 ? 1u : 0u;
    TEST_ASSERT_EQ(extra, 0u, "the envelope page is the only low leaf");
    TEST_ASSERT_EQ(pt[AP_TRAMPOLINE_ADDR >> 12] & PTE_ADDR_MASK, (uint64_t)AP_TRAMPOLINE_ADDR,
                   "envelope leaf is the identity frame");
    TEST_ASSERT(pt[AP_TRAMPOLINE_ADDR >> 12] & VMM_FLAG_WRITABLE, "envelope leaf is writable (records)");
}

/* Every online CPU's own readback, recorded before it signalled READY: GDT,
 * IDT, TSS and its stack are high, and GS_BASE is its own per-CPU block. */
static void test_cpu_tables_high(void)
{
    uint32_t c, seen = 0u;

    for (c = 0; c < MAX_CPUS; c++) {
        const struct cpu_table_readback *rb;

        if (!smp_cpu_is_online(c))
            continue;
        rb = smp_cpu_recorded_readback(c);
        TEST_ASSERT(rb != (const struct cpu_table_readback *)0, "online CPU has a recorded readback");
        if (!rb)
            continue;
        TEST_ASSERT_EQ((uint64_t)(uintptr_t)smp_cpu_tables_fault(rb, c), 0ull,
                       "readback is high and self-consistent");
        TEST_ASSERT_EQ(rb->gs_base, (uint64_t)(uintptr_t)smp_get_cpu(c), "GS_BASE names its own block");
        if (c != 0 && smp_ap_boot_root()) {
            struct cpu_table_readback on_boot_root = *rb;
            uint64_t kroot;

            __asm__ volatile("mov %%cr3, %0" : "=r"(kroot));
            TEST_ASSERT_EQ(rb->cr3, kroot & PTE_ADDR_MASK, "AP signalled READY on the kernel root");
            on_boot_root.cr3 = (uint64_t)smp_ap_boot_root();
            TEST_ASSERT(smp_cpu_tables_fault(&on_boot_root, c) != (const char *)0,
                        "a readback still on the bootstrap root is refused");
        }
        seen++;
    }
    TEST_ASSERT_EQ(seen, smp_cpu_count(), "every online CPU recorded a readback");
}

/* gdt_ist_guard_reason names an IST guard only for a fault at that stack's
 * own guard page with RSP inside the stack's run; the guard is found by its
 * registration, walking down from the published top. */
static void test_ist_guard_reason(void)
{
    uint64_t top = gdt_get_cpu_ist(0, 1);
    uint64_t guard = 0, p;
    unsigned k;

    if (!top) { TEST_SKIP("BSP has no IST1 published"); return; }
    for (k = 1, p = top - VMM_PAGE_SIZE; k <= 8u; k++, p -= VMM_PAGE_SIZE)
        if (vmm_guard_page_label((uintptr_t)p)) { guard = p; break; }
    TEST_ASSERT(guard != 0, "IST1 has a registered guard below its top");
    if (!guard)
        return;
    TEST_ASSERT(guard >= MM_HHDM_BASE, "IST1 guard is a direct-map address");
    TEST_ASSERT(gdt_ist_guard_reason((uintptr_t)guard, (uintptr_t)guard + 8u) != (const char *)0,
                "fault at the guard with RSP in the run is named");
    TEST_ASSERT_EQ((uint64_t)(uintptr_t)gdt_ist_guard_reason((uintptr_t)guard, (uintptr_t)top), 0ull,
                   "RSP at the top is outside the run");
    TEST_ASSERT_EQ((uint64_t)(uintptr_t)gdt_ist_guard_reason((uintptr_t)guard + VMM_PAGE_SIZE,
                                                           (uintptr_t)guard + 8u), 0ull,
                   "a fault above the guard is not a guard hit");
    TEST_ASSERT_EQ((uint64_t)(uintptr_t)gdt_ist_guard_reason((uintptr_t)guard, 0), 0ull,
                   "an RSP outside every IST run is not corroboration");
}

void test_register_ap_bringup(void)
{
    test_suite_register_cat("ap_bringup: a cross-CPU wait always ends", test_cross_cpu_wait_always_ends, TEST_CAT_X86);
    test_suite_register_cat("ap_bringup: envelope via direct map", test_envelope_view, TEST_CAT_X86);
    test_suite_register_cat("ap_bringup: bootstrap root shape", test_boot_root_shape, TEST_CAT_X86);
    test_suite_register_cat("ap_bringup: present is the discovery count", test_present_is_discovery, TEST_CAT_X86);
    test_suite_register_cat("ap_bringup: tables high on every CPU", test_cpu_tables_high, TEST_CAT_X86);
    test_suite_register_cat("ap_bringup: IST guard reason", test_ist_guard_reason, TEST_CAT_X86);
    test_suite_register_cat("ap_bringup: record revoke race", test_rec_revoke_race, TEST_CAT_X86);
    test_suite_register_cat("ap_bringup: duplicate APIC identity", test_rec_apic_in_use, TEST_CAT_X86);
    test_suite_register_cat("ap_bringup: prepare reserves identity", test_rec_prepare_reserves_identity,
                            TEST_CAT_X86);
    test_suite_register_cat("ap_bringup: us-to-TSC rounding", test_us_to_tsc, TEST_CAT_X86);
    test_suite_register_cat("ap_bringup: one TSC rate for every wait", test_pick_tsc_hz, TEST_CAT_X86);
    test_suite_register_cat("ap_bringup: tick measurement is exact", test_tick_rate_exact, TEST_CAT_X86);
    test_suite_register_cat("ap_bringup: TSC rate from the tick", test_tick_rate, TEST_CAT_X86);
    test_suite_register_cat("ap_bringup: per-CPU TSS selector", test_tss_selector, TEST_CAT_X86);
    test_suite_register_cat("ap_bringup: live per-CPU TSS + IST", test_live_per_cpu_tss, TEST_CAT_X86);
    test_suite_register_cat("ap_bringup: live records terminal", test_live_records_terminal, TEST_CAT_X86);
    test_suite_register_cat("ap_bringup: release AP TSS", test_release_ap_tss, TEST_CAT_X86);
    test_suite_register_cat("ap_bringup: live per-CPU handoff", test_live_percpu_handoff, TEST_CAT_X86);
}

#endif /* KERNEL_TESTS */
