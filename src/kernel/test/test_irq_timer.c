/* SPDX-License-Identifier: MIT */
/* Unit tests for the interrupt/timer architecture (TODO-11).
 *
 * All tests are pure-helper / error-path calls -- no live boot
 * infrastructure, no live IRQ registration on real GSIs (a dummy handler
 * on a live line would either steal device interrupts or trip the
 * all-IRQ_NONE storm quarantine). Validation rules, vector translation,
 * MADT consolidated info, and timer state are read-only oracles here. */

#include "kernel/types.h"
#include "kernel/test/test.h"
#include "kernel/acpi.h"
#include "kernel/irq.h"
#include "kernel/klog.h"
#include "kernel/smp.h"
#include "kernel/timer.h"
#include "kernel/sched/spinlock.h"
#include "kernel/boot_timing.h"
#include "kernel/drivers/pic.h"
#include "kernel/drivers/lapic.h"
#include "kernel/drivers/hpet.h"
#include "kernel/drivers/ioapic.h"
#include "kernel/vectors.h"
#include "kernel/time/mono_clock.h"
#include "kernel/drivers/pit.h"
#include "boot/boot_recovery_helpers.h"   /* boot_pm_ticks */

/* ---- MADT consolidated info (S1) ---------------------------------------- */

static void test_madt_info_populated(void)
{
    const struct acpi_madt_info *mi = acpi_madt_info();
    TEST_ASSERT(mi != (const struct acpi_madt_info *)0,
                "acpi_madt_info() returns non-NULL");
    TEST_ASSERT(mi->cpu_count >= 1, "consolidated cpu_count >= 1");
    TEST_ASSERT(mi->lapic_base != 0, "consolidated lapic_base nonzero");
}

static void test_madt_info_matches_legacy(void)
{
    const struct acpi_madt_info *mi = acpi_madt_info();
    uint32_t i;
    TEST_ASSERT_EQ(mi->cpu_count, acpi_get_cpu_count(),
                   "consolidated cpu_count == acpi_get_cpu_count()");
    TEST_ASSERT_EQ((uint64_t)mi->lapic_base,
                   (uint64_t)acpi_get_lapic_base(),
                   "consolidated lapic_base == acpi_get_lapic_base()");
    TEST_ASSERT_EQ((uint64_t)(mi->flags & 1u),
                   (uint64_t)acpi_pcat_compat(),
                   "consolidated PCAT bit == acpi_pcat_compat()");
    TEST_ASSERT_EQ((uint64_t)mi->ioapic_base,
                   (uint64_t)acpi_get_ioapic_base(),
                   "consolidated ioapic_base == acpi_get_ioapic_base()");
    TEST_ASSERT_EQ(mi->override_count, acpi_get_override_count(),
                   "consolidated override_count matches legacy");
    for (i = 0; i < mi->override_count && i < 24; i++) {
        const struct madt_int_override *ovr = acpi_get_override(i);
        TEST_ASSERT(ovr != (const struct madt_int_override *)0,
                    "legacy override entry exists");
        if (!ovr) break;
        TEST_ASSERT_EQ((uint64_t)mi->overrides[i].bus_irq,
                       (uint64_t)ovr->source, "override bus_irq mirrors");
        TEST_ASSERT_EQ((uint64_t)mi->overrides[i].gsi,
                       (uint64_t)ovr->gsi, "override gsi mirrors");
        TEST_ASSERT_EQ((uint64_t)mi->overrides[i].flags,
                       (uint64_t)ovr->flags, "override flags mirror");
    }
}

static void test_pcat_compat_is_boolean(void)
{
    uint8_t v = acpi_pcat_compat();
    TEST_ASSERT(v == 0 || v == 1, "acpi_pcat_compat() returns 0 or 1");
}

/* ---- ISA vector translation (S4) ----------------------------------------- */

static void test_isa_irq_to_vector_mapping(void)
{
    TEST_ASSERT_EQ(isa_irq_to_vector(0),  PIC1_OFFSET,     "IRQ0 -> 0x20");
    TEST_ASSERT_EQ(isa_irq_to_vector(7),  PIC1_OFFSET + 7, "IRQ7 -> 0x27");
    TEST_ASSERT_EQ(isa_irq_to_vector(8),  PIC2_OFFSET,     "IRQ8 -> 0x70");
    TEST_ASSERT_EQ(isa_irq_to_vector(9),  PIC2_OFFSET + 1,
                   "IRQ9 (typical ACPI SCI) -> 0x71, NOT 0x29");
    TEST_ASSERT_EQ(isa_irq_to_vector(15), PIC2_OFFSET + 7, "IRQ15 -> 0x77");
    TEST_ASSERT_EQ(isa_irq_to_vector(16), 0, "IRQ16 -> 0 (invalid)");
    TEST_ASSERT_EQ(isa_irq_to_vector(0xFF), 0, "IRQ 0xFF -> 0 (invalid)");
}

static void test_vector_to_isa_mapping(void)
{
    TEST_ASSERT_EQ(irq_vector_to_isa(PIC1_OFFSET),     0,  "0x20 -> IRQ0");
    TEST_ASSERT_EQ(irq_vector_to_isa(PIC1_OFFSET + 7), 7,  "0x27 -> IRQ7");
    TEST_ASSERT_EQ(irq_vector_to_isa(PIC2_OFFSET),     8,  "0x70 -> IRQ8");
    TEST_ASSERT_EQ(irq_vector_to_isa(PIC2_OFFSET + 7), 15, "0x77 -> IRQ15");
    TEST_ASSERT_EQ(irq_vector_to_isa(0x50), 0xFF, "0x50 -> non-ISA");
    TEST_ASSERT_EQ(irq_vector_to_isa(0x2E), 0xFF,
                   "0x2E (NT syscall) is NOT an ISA vector");
}

/* ---- Dynamic allocator reservation (S4/S5) ------------------------------- */

static void test_alloc_never_returns_isa_window(void)
{
    /* Exhaust the dynamic allocator so the reserved 0x70-0x77 window,
     * the IRQ_DYNAMIC_BASE..IRQ_DYNAMIC_END bounds, AND the depleted
     * terminal (returns 0) are all asserted; free everything after and
     * confirm the allocator recovers. Pure table walk, no routing. */
    static uint8_t got[256];
    uint32_t i, n = 0;
    uint8_t probe;
    for (i = 0; i < 256; i++) {
        uint8_t v = irq_alloc_vector();
        if (!v)
            break;
        got[n++] = v;
        TEST_ASSERT(v < PIC2_OFFSET || v > PIC2_OFFSET + 7,
                    "irq_alloc_vector() avoids the 0x70-0x77 window");
        TEST_ASSERT(v >= IRQ_DYNAMIC_BASE && v <= IRQ_DYNAMIC_END,
                    "allocated vector inside dynamic range");
        TEST_ASSERT(v != VECTOR_LINUX_SYSCALL,
                    "allocator never returns INT 0x80 (Linux syscall)");
        TEST_ASSERT(v != VECTOR_YIELD,
                    "allocator never returns INT 0x81 (yield)");
    }
    TEST_ASSERT(n > 0, "dynamic allocator yields vectors");
    TEST_ASSERT_EQ(irq_alloc_vector(), 0, "depleted allocator returns 0");
    for (i = 0; i < n; i++)
        irq_free_vector(got[i]);
    probe = irq_alloc_vector();
    TEST_ASSERT(probe != 0, "allocator recovers after frees");
    irq_free_vector(probe);
}

/* ---- GSI request validation (S5) ----------------------------------------- */

static void test_request_gsi_invalid(void)
{
    /* NULL handlers are rejected BEFORE any allocation or routing, so
     * these calls are pure validation paths on every platform (no live
     * GSI is ever programmed). */
    TEST_ASSERT_EQ(irq_request_gsi(2, (irq_handler_t)0, (void *)0,
                                   "test-null"),
                   0, "irq_request_gsi(valid gsi, NULL handler) fails");
    TEST_ASSERT_EQ(irq_request_gsi(300, (irq_handler_t)0, (void *)0,
                                   "test-range"),
                   0, "irq_request_gsi(300) out of range fails");
    TEST_ASSERT_EQ(irq_gsi_count(99), 0, "unregistered GSI count is 0");
}

static void test_request_gsi_ex_validation(void)
{
    TEST_ASSERT_EQ(irq_request_gsi_ex(300, (irq_shared_handler_t)0,
                                      (void *)0, "t", 0, 1),
                   0, "irq_request_gsi_ex(300) out of range fails");
    TEST_ASSERT_EQ(irq_request_gsi_ex(5, (irq_shared_handler_t)0,
                                      (void *)0, "t", 0, 1),
                   0, "irq_request_gsi_ex NULL handler fails");
}

/* Dummy handlers for boundary-only calls: every invocation below fails
 * the GSI range / routing lookup BEFORE registration, so these are never
 * actually called -- they exist to keep the range guard isolated from
 * the NULL-handler guard (a regression dropping only the range check
 * must not stay green). */
static void test_dummy_irq(uint8_t vector, void *ctx)
{
    (void)vector; (void)ctx;
}

static int test_dummy_shared(uint8_t vector, void *ctx)
{
    (void)vector; (void)ctx;
    return IRQ_NONE;
}

static void test_reserve_vector_collisions(void)
{
    /* Refusal paths only -- no table mutation. Static owners (set in
     * irq_init) must reject a second reservation, e.g. a firmware FADT
     * SCI value that collides with the syscall/yield gates or the ISA
     * window. Out-of-dynamic-range vectors are no-op successes. */
    TEST_ASSERT_EQ(irq_reserve_vector(VECTOR_LINUX_SYSCALL, "test"), -1,
                   "reserve refuses INT 0x80 (already reserved)");
    TEST_ASSERT_EQ(irq_reserve_vector(VECTOR_YIELD, "test"), -1,
                   "reserve refuses INT 0x81 (already reserved)");
    TEST_ASSERT_EQ(irq_reserve_vector(PIC2_OFFSET, "test"), -1,
                   "reserve refuses ISA window vector 0x70");
    TEST_ASSERT_EQ(irq_reserve_vector(VECTOR_NT_SYSCALL, "test"), 0,
                   "reserve is a no-op below the dynamic range (0x2E)");
}

static void test_gsi_range_guards(void)
{
    TEST_ASSERT_EQ(irq_request_gsi(256, test_dummy_irq, (void *)0,
                                   "range-only"),
                   0, "irq_request_gsi(256, real handler) fails on range");
    TEST_ASSERT_EQ(irq_request_gsi_ex(256, test_dummy_shared, (void *)0,
                                      "range-only", 0, 1),
                   0, "irq_request_gsi_ex(256, real handler) fails on range");
    TEST_ASSERT_EQ(irq_release_gsi_shared(256, test_dummy_shared,
                                          (void *)0),
                   -1, "irq_release_gsi_shared(256) fails on range");
    TEST_ASSERT_EQ(irq_release_gsi_shared(99, test_dummy_shared,
                                          (void *)0),
                   -1, "irq_release_gsi_shared(unrouted GSI) fails");
    TEST_ASSERT_EQ(ioapic_set_destination(0xFFFFFFFFu, 0), -1,
                   "ioapic_set_destination(out-of-range GSI) fails");
}

static void test_set_affinity_validation(void)
{
    TEST_ASSERT_EQ(irq_set_affinity(99, 1), -1,
                   "affinity on unrouted GSI fails");
    TEST_ASSERT_EQ(irq_set_affinity(2, 0), -1,
                   "affinity with empty cpu mask fails");
    TEST_ASSERT_EQ(irq_set_affinity(300, 1), -1,
                   "affinity on out-of-range GSI fails");
}

static void test_gsi_reverse_map(void)
{
    /* Vectors that were never GSI-requested have no reverse mapping */
    TEST_ASSERT_EQ(irq_gsi_for_vector(0xEE), 0xFFFFFFFFu,
                   "unrequested vector has no GSI reverse map");
    TEST_ASSERT_EQ(irq_vector_quarantined(0xEE), 0,
                   "unrequested vector is not quarantined");
}

/* ---- Unified timer subsystem (S6/S7) ------------------------------------- */

static void test_system_timer_selected(void)
{
    TEST_ASSERT(g_system_timer != (timer_driver_t *)0,
                "g_system_timer selected");
    TEST_ASSERT(g_system_timer->name != (const char *)0,
                "timer driver has a name");
}

/* A sleep with interrupts off returns and waits its time, measured on the
 * TSC at the loader's calibrated rate (the counter the polled wait falls back
 * to): the tick-driven backends would wait on hlt for a tick that cannot
 * arrive. Interrupts stay off across it. */
static inline uint64_t test_rdtsc(void)
{
    uint32_t lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* The interrupts-off sleep is measured on the counter it reads. Two counters
 * are not compared: the loader's TSC rate is calibrated against UEFI Stall and
 * can read a correct HPET wait about 1% short. */
struct sleep_mark {
    int      kind;
    uint64_t v;
};

static uint32_t test_pm_mask(void)
{
    return acpi_pmtimer_is_32bit() ? 0xFFFFFFFFu : 0x00FFFFFFu;
}

static struct sleep_mark test_sleep_mark(void)
{
    struct sleep_mark m;

    m.kind = sleep_poll_counter_now();
    switch (m.kind) {
    case SLEEP_POLL_MONO_TSC:
    case SLEEP_POLL_MONO_HPET: m.v = mono_ns(); break;
    case SLEEP_POLL_PM:        m.v = acpi_pmtimer_read_value() & test_pm_mask(); break;
    case SLEEP_POLL_TSC:       m.v = test_rdtsc(); break;
    default:                   m.v = 0; break;
    }
    return m;
}

/* Nanoseconds from a to b on a's counter, or 0 when it has none. A PM span
 * must be shorter than one wrap (4.69 s). */
static uint64_t test_sleep_span_ns(struct sleep_mark a)
{
    struct sleep_mark b = test_sleep_mark();
    uint64_t hz = boot_timing_tsc_freq();

    if (b.kind != a.kind)
        return 0;
    switch (a.kind) {
    case SLEEP_POLL_MONO_TSC:
    case SLEEP_POLL_MONO_HPET: return b.v - a.v;
    case SLEEP_POLL_PM:        return mono_pmtmr_delta_ns((uint32_t)a.v, (uint32_t)b.v, test_pm_mask());
    case SLEEP_POLL_TSC:       return (b.v - a.v) / hz * 1000000000ULL + ((b.v - a.v) % hz) * 1000000000ULL / hz;
    default:                   return 0;
    }
}

static void test_sleep_ms_with_irqs_off(void)
{
    uint64_t flags = local_irq_save();
    struct sleep_mark a = test_sleep_mark();
    uint64_t span;
    int still_off;

    sleep_ms(2);
    span = test_sleep_span_ns(a);
    still_off = !irqs_enabled();
    local_irq_restore(flags);
    TEST_ASSERT(still_off, "an interrupts-off sleep_ms leaves interrupts off");
    if (a.kind == SLEEP_POLL_SPIN) {
        TEST_SKIP("no counter: the sleep returned, its length is not measurable");
        return;
    }
    TEST_ASSERT(span >= 2000000ULL, "an interrupts-off sleep_ms(2) waits at least 2 ms on its own counter");
    TEST_ASSERT(span < 200000000ULL, "and returns");
}

/* Started behind its floor, the clock stands still until it catches up, and a
 * wait on it ends when its reads run out. */
static void test_mono_clock_starts_running(void)
{
    TEST_ASSERT_EQ(mono_clock_test_start_gap(), 0ull, "the clock goes on from the time already elapsed");
}

static uint64_t test_stopped_counter(void)
{
    return 12345u;
}

static uint64_t s_back_tsc;
static uint64_t test_backward_counter(void)
{
    return --s_back_tsc;
}

/* A counter that stops unnoticed does not hold an interrupts-off sleep. */
static uint64_t stopped_step(timer_step_t *s) { return timer_ns_step(s, test_stopped_counter()); }
static uint64_t backward_step(timer_step_t *s) { return timer_ns_step(s, test_backward_counter()); }

static void test_sleep_poll_is_bounded(void)
{
    s_back_tsc = 1000000u;
    TEST_ASSERT_EQ((uint64_t)(int64_t)sleep_poll_on(stopped_step, 1u, 5000u), 0ull,
                   "a counter that stands still cannot hold an interrupts-off sleep");
    TEST_ASSERT_EQ((uint64_t)(int64_t)sleep_poll_on(backward_step, 1u, 5000u), 0ull, "nor one that steps back");
    TEST_ASSERT_EQ(s_back_tsc, 994999ull, "after its reads");
    TEST_ASSERT_EQ((uint64_t)(int64_t)sleep_poll_on(stopped_step, 0u, 5000u), 1ull, "nothing to wait for");
}

static int s_picks, s_slept_by, s_refusals;
static int pick_next(void) { return SLEEP_POLL_MONO_TSC + s_picks++; }
static int by_refused(int counter, uint32_t ms)
{
    s_slept_by = counter;
    return ms == 7u && s_refusals-- > 0 ? -1 : 1;
}

/* The clock marks a counter before it has another. A sleep with interrupts off would read a dead one
 * 65 times as long as it was asked for, and a device delay would believe one that runs again. */
static void test_sleep_leaves_a_refused_counter(void)
{
    static const uint32_t src[3] = { MONO_SRC_TSC, MONO_SRC_HPET, MONO_SRC_PMTMR };
    static const int kind[3] = { SLEEP_POLL_MONO_TSC, SLEEP_POLL_MONO_HPET, SLEEP_POLL_PM };
    uint32_t i, picked = 0, stayed = 0, rate = 0, unmeasured = 0;
    int next;
    uint64_t flags;

    for (i = 0; i < 3u; i++) {
        int had = mono_clock_source_stopped(src[i]);

        flags = local_irq_save();
        mono_clock_test_mark_stopped(src[i], 1);
        picked += sleep_poll_counter_now() == kind[i];
        if (kind[i] != SLEEP_POLL_MONO_HPET || hpet_available())
            stayed += sleep_poll_by(kind[i], 1u) != -1 || timer_stall_by(src[i], 100u) != -1;
        rate += src[i] == MONO_SRC_TSC && mono_tsc_hz() != 0u;
        next = sleep_poll_counter_now();
        if (next != SLEEP_POLL_TSC && next != SLEEP_POLL_SPIN)
            unmeasured += timer_stall_us(100u) != 0;
        mono_clock_test_mark_stopped(src[i], had);
        local_irq_restore(flags);
    }
    TEST_ASSERT_EQ(picked, 0u, "no sleep begins by a refused counter");
    TEST_ASSERT_EQ(stayed, 0u, "and none goes on by one, nor does a device delay");
    TEST_ASSERT_EQ(rate, 0u, "a refused TSC has no rate before it is replaced");
    TEST_ASSERT_EQ(unmeasured, 0u, "and the next counter measures the delay");
    s_picks = 0;
    s_refusals = 2;
    sleep_poll_across(pick_next, by_refused, 7u);
    TEST_ASSERT_EQ(s_slept_by, SLEEP_POLL_PM, "it begins again by the next one");
    s_refusals = 99;
    sleep_poll_across(pick_next, by_refused, 7u);
    TEST_ASSERT_EQ(s_slept_by, SLEEP_POLL_SPIN, "and by none when all are refused");
}

/* A PIT sleep waits at least what it was asked: at 100 Hz a 1 ms sleep is one
 * tick, never zero (zero made a loop of sleep_ms(1) calls a tight spin). */
static void test_pit_sleep_rounds_up(void)
{
    TEST_ASSERT_EQ(pit_sleep_ticks(1, 100), 1u, "1 ms at 100 Hz waits one tick");
    TEST_ASSERT_EQ(pit_sleep_ticks(9, 100), 1u, "9 ms at 100 Hz waits one tick");
    TEST_ASSERT_EQ(pit_sleep_ticks(11, 100), 2u, "11 ms at 100 Hz waits two ticks");
    TEST_ASSERT_EQ(pit_sleep_ticks(500, 100), 50u, "a whole number of ticks is exact");
    TEST_ASSERT_EQ(pit_sleep_ticks(0, 100), 1u, "and never fewer than one");
    TEST_ASSERT_EQ(pit_sleep_ticks(1, 1000), 1u, "1 ms at 1 kHz waits one tick");
}

/* The counter order: a hardware monotonic source the timer interrupt does not
 * extend, then the PM timer read directly (before an unqualified loader TSC
 * rate, which frequency changes can move), then the loader rate. */
static void test_sleep_poll_counter_order(void)
{
    TEST_ASSERT_EQ(sleep_poll_counter(MONO_SRC_TSC, 1, 1000), SLEEP_POLL_MONO_TSC,
                   "invariant TSC: the monotonic clock");
    TEST_ASSERT_EQ(sleep_poll_counter(MONO_SRC_HPET, 1, 1000), SLEEP_POLL_MONO_HPET, "HPET: the monotonic clock");
    TEST_ASSERT_EQ(sleep_poll_counter(MONO_SRC_PMTMR, 1, 1000), SLEEP_POLL_PM,
                   "monotonic PM timer (extended by the tick): the PM timer read directly, not the loader TSC");
    TEST_ASSERT_EQ(sleep_poll_counter(MONO_SRC_LAPIC, 1, 1000), SLEEP_POLL_PM, "tick-driven clock: the PM timer");
    TEST_ASSERT_EQ(sleep_poll_counter(MONO_SRC_NONE, 1, 1000), SLEEP_POLL_PM,
                   "before the monotonic clock: the PM timer");
    TEST_ASSERT_EQ(sleep_poll_counter(MONO_SRC_NONE, 0, 1000), SLEEP_POLL_TSC, "no PM timer: the loader TSC rate");
    TEST_ASSERT_EQ(sleep_poll_counter(MONO_SRC_LAPIC, 0, 0), SLEEP_POLL_SPIN, "nothing: an uncalibrated spin");
}

/* A counter that moves 1 us a read until it has been read `s_stall_live` times. */
static uint32_t s_stall_live, s_stall_reads, s_stall_calls;
static int s_stall_revoked;                /* it is given up then, not just still */
static uint64_t stall_fake_step(timer_step_t *s)
{
    s_stall_calls++;
    if (!s->primed) {
        s->primed = 1;
        return 0;
    }
    if (s_stall_reads >= s_stall_live) {
        s->revoked = s_stall_revoked;
        return 0;
    }
    s_stall_reads++;
    return 1000u;
}

/* A measured wait lasts its time, and one whose counter stops ends and says
 * so, whether it stopped before the wait or part of the way through it. */
static void test_timer_stall_is_measured_or_fails(void)
{
    uint64_t start = mono_ns();
    int rc = timer_stall_us(200u);
    uint64_t took = mono_ns() - start;

    TEST_ASSERT_EQ((uint64_t)(int64_t)timer_stall_us(0u), 0ull, "no time at all needs no counter");
    if (mono_clock_source_id() != MONO_SRC_TSC && mono_clock_source_id() != MONO_SRC_HPET &&
        (acpi_get_pmtimer_port() == 0 || mono_clock_source_stopped(MONO_SRC_PMTMR))) {
        TEST_ASSERT_EQ((uint64_t)(int64_t)rc, (uint64_t)(int64_t)-1, "with no hardware counter a wait is not proven");
    } else {
        TEST_ASSERT_EQ((uint64_t)(int64_t)rc, 0ull, "a wait on a hardware counter is measured");
        TEST_ASSERT(took >= 200000u, "and lasts at least its time");
    }
    s_stall_reads = 0;
    s_stall_live = 100u;
    TEST_ASSERT_EQ((uint64_t)(int64_t)timer_stall_on(stall_fake_step, 50u, 500u), 0ull,
                   "a running counter ends the wait");
    TEST_ASSERT_EQ(s_stall_reads, 52u, "after its 50 us, the one its reads may be late by and one more look");
    s_stall_reads = 0;
    s_stall_live = 10u;
    TEST_ASSERT_EQ((uint64_t)(int64_t)timer_stall_on(stall_fake_step, 50u, 500u), (uint64_t)(int64_t)-1,
                   "one that stops part way fails it");
    s_stall_calls = 0;
    TEST_ASSERT_EQ((uint64_t)(int64_t)timer_stall_on(stall_fake_step, 50u, 500u), (uint64_t)(int64_t)-1,
                   "as does one that never moves");
    TEST_ASSERT_EQ(s_stall_calls, 502u, "within the reads its counter is allowed");
    s_stall_calls = 0;
    s_stall_revoked = 1;
    TEST_ASSERT_EQ((uint64_t)(int64_t)timer_stall_on(stall_fake_step, 50u, 500u), (uint64_t)(int64_t)-1,
                   "and one the kernel gave up during the wait");
    s_stall_revoked = 0;
    TEST_ASSERT_EQ(s_stall_calls, 2u, "fails it at once");
}

static uint32_t s_stall_source, s_stall_waits;
static uint32_t stall_fake_source(void)
{
    return s_stall_source;
}

/* On TSC the counter dies after 10 us and the clock moves to the HPET, which runs. */
static int stall_fake_by(uint32_t src, uint32_t us)
{
    s_stall_waits++;
    s_stall_reads = 0;
    s_stall_live = src == MONO_SRC_TSC ? 10u : 1000u;
    if (src == MONO_SRC_TSC)
        s_stall_source = MONO_SRC_HPET;
    return timer_stall_on(stall_fake_step, us, 500u);
}

static int stall_fake_by_dead(uint32_t src, uint32_t us)
{
    (void)src;
    (void)us;
    s_stall_waits++;
    return -1;
}

/* What a counter measured before it was replaced does not count: the next one
 * measures the whole wait. */
static void test_timer_stall_starts_again_on_the_next_counter(void)
{
    s_stall_waits = 0;
    s_stall_source = MONO_SRC_TSC;
    TEST_ASSERT_EQ((uint64_t)(int64_t)timer_stall_across(stall_fake_source, stall_fake_by, 50u), 0ull,
                   "a wait whose counter is replaced is measured on the new one");
    TEST_ASSERT_EQ(s_stall_waits, 2u, "in a second wait");
    TEST_ASSERT_EQ(s_stall_reads, 52u, "of its full time");
    s_stall_waits = 0;
    TEST_ASSERT_EQ((uint64_t)(int64_t)timer_stall_across(stall_fake_source, stall_fake_by_dead, 50u),
                   (uint64_t)(int64_t)-1, "one that fails with no replacement");
    TEST_ASSERT_EQ(s_stall_waits, 1u, "is not tried again");
}

/* Two CPUs' TSCs need not agree: only a step between two reads on one CPU is
 * time that passed. */
static void test_timer_stall_ignores_another_cpus_tsc(void)
{
    timer_step_t s = { .last = 0 };
    const uint64_t hz = 2000000000ull;

    TEST_ASSERT_EQ(timer_tsc_step(&s, 0u, 1000000ull, hz), 0ull, "the first read proves nothing");
    TEST_ASSERT_EQ(timer_tsc_step(&s, 0u, 1002000ull, hz), 1000ull, "2000 cycles at 2 GHz are 1 us");
    TEST_ASSERT_EQ(timer_tsc_step(&s, 1u, 9000000000ull, hz), 0ull, "a leading CPU's counter adds nothing");
    TEST_ASSERT_EQ(timer_tsc_step(&s, 1u, 9000000200ull, hz), 100ull, "its next step does");
    TEST_ASSERT_EQ(timer_tsc_step(&s, 0u, 1004000ull, hz), 0ull, "nor does coming back");
    TEST_ASSERT_EQ(timer_tsc_step(&s, 0u, 1003000ull, hz), 0ull, "nor a counter that went back");
    TEST_ASSERT_EQ(timer_tsc_step(&s, 0u, 1004000ull, hz), 0ull, "nor the way up to where it was");
    TEST_ASSERT_EQ(timer_tsc_step(&s, 0u, 1004000ull + 3ull * hz, hz), 3000000000ull, "seconds do not overflow");
    TEST_ASSERT_EQ(timer_tsc_step(&s, 0u, ~0ull, 0ull), 0ull, "a rate no longer believed proves nothing");
    TEST_ASSERT(s.revoked, "and says the counter was given up");
}

/* A counter that runs, a us a look, then swings: `s_swing_low` looks at the lower value and one at
 * the upper, `s_swing_us` away. */
static uint32_t s_swing, s_swing_from, s_swing_low;
static uint64_t s_swing_us;
static uint64_t swing_us(void)
{
    uint32_t n = s_swing++;

    if (n < s_swing_from)
        return 5000u + n;
    n = (n - s_swing_from) % (s_swing_low + 1u);
    return 5000u + s_swing_from + (n == s_swing_low ? s_swing_us : 0);
}

static uint64_t swing_tsc_step(timer_step_t *s) { return timer_tsc_step(s, 0u, swing_us() * 1000u, 1000000000ull); }
static uint64_t swing_ns_step(timer_step_t *s) { return timer_ns_step(s, swing_us() * 1000u); }
static uint64_t swing_pm_step(timer_step_t *s)
{
    return timer_pm_step(s, (uint32_t)(swing_us() * 3579545ull / 1000000u), 0x00FFFFFFu);
}
static uint64_t swing_ns(void) { return swing_us() * 1000u; }

static int swing_smp_wait(void)            /* 0 when time ended it, as the others */
{
    smp_wait_t w = { swing_ns, 5000000u, { .left = 2000000u, .still_max = 1025u }, 1 };

    while (!smp_wait_over(&w))
        ;
    return w.span.left == 0 ? 0 : -1;
}

/* A drive or a bus must not be used before its time because a counter swung: from the first look, after
 * half of the wait or just before its end, by a part of it or far past it, now and then or at each look. */
static void test_timer_stall_is_not_ended_by_a_swing(void)
{
    static const uint32_t from[4] = { 0, 1u, 1200u, 1990u }, low[4] = { 1u, 2u, 100u, 0 }, by[2] = { 20u, 300000u };
    timer_step_fn step[3] = { swing_tsc_step, swing_ns_step, swing_pm_step };
    uint32_t f, l, b, i, early = 0, late = 0;

    for (f = 0; f < 4u; f++)
        for (l = 0; l < 4u; l++)
            for (b = 0; b < 2u; b++) {
                s_swing_from = from[f];
                s_swing_low = low[l];       /* 0: it only jumps, once, and stands there */
                s_swing_us = by[b];
                for (i = 0; i < 3u; i++) {
                    s_swing = 0;
                    early += timer_stall_on(step[i], 2000u, 1024u) == 0;
                    late += s_swing > from[f] + 2100u;
                    s_swing = 0;
                    early += sleep_poll_on(step[i], 2u, 2048u) != 0;
                }
                s_swing = 0;
                early += swing_smp_wait() == 0;
                late += s_swing > from[f] + 2100u;
            }
    TEST_ASSERT_EQ(early, 0u, "a counter that swings never proves 2 ms, in any of the waits");
    TEST_ASSERT_EQ(late, 0u, "and is dead after its thousand looks");
}

/* The host has the CPU for 300 ms at the tenth look: that is time, and all of it counts. */
static uint64_t paused_tsc_step(timer_step_t *s)
{
    uint32_t n = s_swing++;

    return timer_tsc_step(s, 0u, 5000000u + n * 1000u + (n >= 10u ? 300000000u : 0), 1000000000ull);
}

static uint64_t refused_tsc_step(timer_step_t *s) { return timer_tsc_step(s, 0u, 5000000u, 0); }

static void test_timer_span_look(void)
{
    timer_span_t w = { .left = ~0ull, .still_max = ~0ull };
    uint32_t i, looks = 1;

    s_swing = 0;
    TEST_ASSERT_EQ((uint64_t)(int64_t)timer_stall_on(paused_tsc_step, 2000u, 1024u), 0ull, "a pause is time");
    TEST_ASSERT_EQ(s_swing, 12u, "known at the look after it");
    for (i = 0; i < 4u; i++)
        TEST_ASSERT_EQ((uint64_t)(int64_t)timer_span_look(&w, 1ull << 62, 0), 0ull, "the longest wait goes on");
    TEST_ASSERT_EQ((uint64_t)(int64_t)timer_span_look(&w, 1ull << 62, 0), 1ull, "and ends");
    w = (timer_span_t){ .left = 9u, .still_max = 3u };
    (void)timer_span_look(&w, 5u, 0);
    (void)timer_span_look(&w, 0, 1);
    TEST_ASSERT_EQ(w.held, 0ull, "a look behind drops the step before it");
    TEST_ASSERT_EQ((uint64_t)(int64_t)timer_span_look(&w, 7u, 0), (uint64_t)(int64_t)-1,
                   "and the third look for nothing ends it");
    TEST_ASSERT_EQ(w.left, 9ull, "with nothing counted");
    w = (timer_span_t){ .left = 1u, .still_max = 3u };
    while (looks < 9u && timer_span_look(&w, 1u, 0) == 0)
        looks++;
    TEST_ASSERT_EQ(looks, 2u, "one tick takes a second look");
    s_swing = 0;
    TEST_ASSERT_EQ((uint64_t)(int64_t)sleep_poll_on(paused_tsc_step, 2u, 2048u), 1ull, "a sleep lasts its time");
    TEST_ASSERT_EQ((uint64_t)(int64_t)sleep_poll_on(refused_tsc_step, 2u, 2048u), (uint64_t)(int64_t)-1,
                   "and says when its TSC was refused, to begin again");
}

static uint32_t s_pm_raw, s_pm_reads;
static uint64_t pm_step_back_once(timer_step_t *s)
{
    /* One count a read, and 20 us back at the tenth. */
    s_pm_raw = (s_pm_reads++ == 9u) ? s_pm_raw - 72u : s_pm_raw + 1u;
    s->revoked = 0;
    return timer_pm_step(s, s_pm_raw, 0x00FFFFFFu);
}

static void test_pm_step(void)
{
    timer_step_t s = { .last = 0 };

    TEST_ASSERT_EQ(timer_pm_step(&s, 0x00FFFFFEu, 0x00FFFFFFu), 0ull, "the first read proves nothing");
    TEST_ASSERT_EQ(timer_pm_step(&s, 1u, 0x00FFFFFFu), 838ull, "a wrap is three counts of 279 ns");
    TEST_ASSERT_EQ(timer_pm_step(&s, 0x00FFFFBAu, 0x00FFFFFFu), 0ull, "20 us back is no 4.69 s forward");
    TEST_ASSERT_EQ(timer_pm_step(&s, 0x00FFFFBBu, 0x00FFFFFFu), 0ull, "the way up to where it was is no time");
    TEST_ASSERT_EQ(timer_pm_step(&s, 2u, 0x00FFFFFFu), 279ull, "and the count goes on from there");
    s_pm_raw = 0x00001000u;
    s_pm_reads = 0;
    TEST_ASSERT_EQ((uint64_t)(int64_t)timer_stall_on(pm_step_back_once, 200u, 128u), 0ull,
                   "a startup delay is measured");
    TEST_ASSERT(s_pm_reads >= 700u, "and lasts its 200 us across the step back");
}

/* One count a read, and the host has the CPU for 2.4 s at the tenth. */
static uint64_t pm_step_paused(timer_step_t *s)
{
    s_pm_raw += s_pm_reads++ == 9u ? 0x00830000u : 1u;
    return timer_pm_step(s, s_pm_raw, 0x00FFFFFFu);
}

/* A pause of more than half the counter's range looks like a step back. */
static void test_pm_step_long_pause(void)
{
    s_pm_raw = 0x00001000u;
    s_pm_reads = 0;
    TEST_ASSERT_EQ((uint64_t)(int64_t)timer_stall_on(pm_step_paused, 1000u, TIMER_STALL_DEAD_READS), 0ull,
                   "a delay of 1 ms is still measured after a long pause");
    TEST_ASSERT(s_pm_reads >= 3580u && s_pm_reads <= 3580u + 2u * TIMER_PM_BEHIND_READS,
                "and takes its own time and little more");
}

static void test_uptime_ns_monotonic(void)
{
    uint64_t a = uptime_ns();
    uint64_t b = uptime_ns();
    TEST_ASSERT(a > 0, "uptime_ns() > 0 after boot");
    TEST_ASSERT(b >= a, "uptime_ns() monotonic non-decreasing");
}

/* A counter that stands at s_fake_raw. Its first read finds the epoch moved to s_fake_moves_to, 0 for not. */
static uint64_t s_fake_epoch, s_fake_moves_to;
static uint32_t s_fake_raw;
static uint32_t fake_hpet_raw(void)
{
    if (s_fake_moves_to)
        s_fake_epoch = s_fake_moves_to;
    s_fake_moves_to = 0;
    return s_fake_raw;
}

/* A 32-bit HPET wraps in minutes: its count goes on, from wherever firmware had it. */
static void test_hpet_narrow_counter_goes_on(void)
{
    uint64_t c = hpet_extend(0xFFFFFF00ull, 0xFFFFFFF0u);

    TEST_ASSERT_EQ(c, 0xFFFFFFF0ull, "a count goes on");
    c = hpet_extend(c, 0x10u);
    TEST_ASSERT_EQ(c, 0x100000010ull, "and past a wrap");
    TEST_ASSERT_EQ(hpet_extend(c, 0x10u), c, "and stays while the counter does");
    TEST_ASSERT_EQ(hpet_extend(c, 0x0Fu), c, "one count back is no wrap");
    TEST_ASSERT_EQ(hpet_extend(0x130000000ull, 0x10000000u), 0x130000000ull, "nor is 1/8 of one");
    TEST_ASSERT_EQ(hpet_extend(0x130000000ull, 0x0FFFFFFFu), 0x20FFFFFFFull, "a pause of the rest is counted");

    s_fake_epoch = 0x100ull;
    s_fake_raw = 0x010000FFu;
    TEST_ASSERT_EQ(hpet_count_from(&s_fake_epoch, fake_hpet_raw, 0), 0x010000FFull, "a reader has the count");
    TEST_ASSERT_EQ(s_fake_epoch, 0x100ull, "and leaves a fresh epoch alone");
    s_fake_raw = 0x01000100u;
    (void)hpet_count_from(&s_fake_epoch, fake_hpet_raw, 0);
    TEST_ASSERT_EQ(s_fake_epoch, 0x01000100ull, "but renews one 1/256 of a wrap old");
    s_fake_raw = 0x01000101u;
    (void)hpet_count_from(&s_fake_epoch, fake_hpet_raw, 1);
    TEST_ASSERT_EQ(s_fake_epoch, 0x01000101ull, "as the tick always does");

    /* Held up between the epoch and the counter while the ticks took the count past a wrap. */
    s_fake_epoch = 0ull;
    s_fake_raw = 0x32u;
    s_fake_moves_to = 0x100000010ull;
    TEST_ASSERT_EQ(hpet_count_from(&s_fake_epoch, fake_hpet_raw, 0), 0x100000032ull,
                   "a late reader is not a wrap behind");
    s_fake_epoch = 0ull;
    s_fake_moves_to = 0x100000010ull;
    TEST_ASSERT_EQ(hpet_count_from(&s_fake_epoch, fake_hpet_raw, 1), 0x100000032ull, "nor a late writer");
}

/* The tick publishes every other look. */
static uint32_t swing_hpet_raw(void) { return (uint32_t)(swing_us() - 5000u + 0x100u); }
static uint64_t swing_hpet_step(timer_step_t *s)
{
    return timer_ns_step(s, hpet_count_from(&s_fake_epoch, swing_hpet_raw, (int)(s_swing >> 1 & 1u)) * 10u);
}

static void test_hpet_narrow_swing_is_no_time(void)
{
    mono_stall_t st = { 0 };
    uint32_t i, found = 0;

    /* 20 us and 3 ms at 100 MHz, and the most that is a counter gone back, from the lower value
     * and from the upper one. */
    static const uint32_t by[3] = { 2000u, 300000u, 1u << 29 };

    for (i = 0; i < 6u; i++) {
        s_swing_us = by[i / 2u];
        s_swing_from = 0;
        s_swing_low = 1u;
        s_swing = i & 1u;
        s_fake_epoch = 0x100ull;
        TEST_ASSERT_EQ((uint64_t)(int64_t)timer_stall_on(swing_hpet_step, 2000u, 1024u), (uint64_t)(int64_t)-1,
                       "a 32-bit HPET that swings never proves 2 ms");
        TEST_ASSERT(s_fake_epoch < 0x100000000ull, "and counts no wrap");
    }
    for (i = 0; i < 8u && !found; i++)
        found = (uint32_t)mono_stall_step(&st, MONO_SRC_HPET, hpet_count_from(&s_fake_epoch, swing_hpet_raw, 1));
    TEST_ASSERT_EQ(found, 1u, "the clock replaces it");
}

static void test_hpet_consistency(void)
{
    /* hpet_ns() returns 0 when the HPET is absent/disabled */
    if (!hpet_available())
        TEST_ASSERT_EQ(hpet_ns(), 0, "hpet_ns() is 0 when HPET absent");
    else
        TEST_ASSERT(hpet_frequency_hz() > 0,
                    "HPET present implies nonzero frequency");
}

static void test_uts_clocksource_contract(void)
{
    /* Single clocksource contract: both backends delegate read_ns to the
     * cheap coarse reader mono_ns_coarse (avoids the precise PMTMR port-read on
     * the scheduler/uptime hot path; pointer equality is pure + portable) */
    TEST_ASSERT(pit_driver.read_ns == mono_ns_coarse,
                "pit_driver.read_ns delegates to mono_ns_coarse");
    TEST_ASSERT(lapic_driver.read_ns == mono_ns_coarse,
                "lapic_driver.read_ns delegates to mono_ns_coarse");
    /* When a mono source is live, uptime_ns() must be coherent with
     * mono_ns() (same clock, sampled close together) */
    if (mono_clock_source_id() != MONO_SRC_NONE) {
        uint64_t a = mono_ns();
        uint64_t b = uptime_ns();
        TEST_ASSERT(b >= a, "uptime_ns >= earlier mono_ns sample");
        TEST_ASSERT(b - a < 50000000ULL,
                    "uptime_ns within 50ms of mono_ns sample");
    }
}

static void test_uts_oneshot_surface(void)
{
    /* PIT has no one-shot; LAPIC provides the hook (vtable shape only --
     * arming the live timer from a test would perturb the system tick) */
    TEST_ASSERT(pit_driver.arm_oneshot == (int (*)(uint64_t))0,
                "PIT backend has no one-shot hook");
    TEST_ASSERT(lapic_driver.arm_oneshot != (int (*)(uint64_t))0,
                "LAPIC backend provides arm_oneshot");
    if (g_system_timer == &pit_driver)
        TEST_ASSERT_EQ(timer_arm_oneshot(0), -1,
                       "one-shot refused on the PIT backend");
}

static void test_oneshot_conversion_helpers(void)
{
    /* ns -> TSC: split multiply-divide must be exact and overflow-free */
    TEST_ASSERT_EQ(lapic_oneshot_ns_to_tsc(0, 4000000000ULL), 0,
                   "0 ns -> 0 TSC ticks");
    TEST_ASSERT_EQ(lapic_oneshot_ns_to_tsc(1000000000ULL, 4000000000ULL),
                   4000000000ULL, "1 s at 4 GHz = 4e9 TSC ticks");
    TEST_ASSERT_EQ(lapic_oneshot_ns_to_tsc(3600000000000ULL, 4000000000ULL),
                   14400000000000ULL, "1 hour at 4 GHz (would overflow u64 mul)");
    TEST_ASSERT_EQ(lapic_oneshot_ns_to_tsc(1, 1000000000ULL), 1,
                   "1 ns at 1 GHz = 1 tick");
    /* ns -> LAPIC initial-count ticks */
    TEST_ASSERT_EQ(lapic_oneshot_ns_to_ticks(0, 100000), 0,
                   "0 ns -> 0 LAPIC ticks");
    TEST_ASSERT_EQ(lapic_oneshot_ns_to_ticks(1000000000ULL, 100000),
                   100000000ULL, "1 s at 100000 ticks/ms = 1e8 ticks");
    TEST_ASSERT(lapic_oneshot_ns_to_ticks(60000000000ULL, 100000)
                    > 0xFFFFFFFFULL,
                "60 s at 100000 ticks/ms exceeds the 32-bit ICR range");
    TEST_ASSERT(lapic_oneshot_ns_to_ticks(42000000000ULL, 100000)
                    <= 0xFFFFFFFFULL,
                "42 s at 100000 ticks/ms still fits the 32-bit ICR range");
}

static void test_mono_lapic_scaling(void)
{
    TEST_ASSERT_EQ(mono_lapic_ticks_to_ns(100, 100), 1000000000ULL,
                   "100 ticks at 100 Hz = 1 s");
    TEST_ASSERT_EQ(mono_lapic_ticks_to_ns(1000, 1000), 1000000000ULL,
                   "1000 ticks at 1000 Hz = 1 s (resolution change)");
    TEST_ASSERT_EQ(mono_lapic_ticks_to_ns(123, 0), 0,
                   "freq 0 (no tick source) -> 0");
}

static int  s_fake_oneshot_rc;
static uint64_t s_fake_oneshot_deadline;
static int fake_arm_oneshot(uint64_t deadline_mono_ns)
{
    s_fake_oneshot_deadline = deadline_mono_ns;
    return s_fake_oneshot_rc;
}

static void test_oneshot_delegation(void)
{
    timer_driver_t fake = { .name = "fake", .arm_oneshot = fake_arm_oneshot };
    timer_driver_t no_hook = { .name = "nohook" };

    TEST_ASSERT_EQ(timer_arm_oneshot_on((timer_driver_t *)0, 5), -1,
                   "NULL driver refused");
    TEST_ASSERT_EQ(timer_arm_oneshot_on(&no_hook, 5), -1,
                   "driver without one-shot hook refused");
    s_fake_oneshot_rc = 0;
    TEST_ASSERT_EQ(timer_arm_oneshot_on(&fake, 0x123456789ABCDEFULL), 0,
                   "backend return value preserved (success)");
    TEST_ASSERT_EQ(s_fake_oneshot_deadline, 0x123456789ABCDEFULL,
                   "absolute deadline forwarded unmodified");
    s_fake_oneshot_rc = -1;
    TEST_ASSERT_EQ(timer_arm_oneshot_on(&fake, 7), -1,
                   "backend return value preserved (failure)");
}

static void test_lapic_calibration_state(void)
{
    /* When the LAPIC timer drives the system, calibration must have
     * been measured (the hardcoded estimate may never drive the tick) */
    if (g_system_timer && g_system_timer->name &&
        g_system_timer->name[0] == 'L') {
        TEST_ASSERT_EQ(lapic_timer_calibrated(), 1,
                       "LAPIC tick source implies measured calibration");
        TEST_ASSERT(lapic_timer_ticks_per_ms() > 0,
                    "LAPIC ticks/ms nonzero when selected");
    } else {
        TEST_SKIP("PIT tick source -- LAPIC calibration not asserted");
    }
}

/* A machine for lapic_cal_rate() with a clock of its own, and the faults of the
 * table in the roadmap section "Accurate Timer Calibration". Every register read
 * takes `read_ns`. The PM timer and the HPET run on past the restart, the PIT
 * begins there. */
struct cal_sim {
    uint64_t now, start;
    uint64_t lapic_hz, ref_hz, ref_mask, tsc_hz;
    uint64_t read_ns;
    uint32_t ref_regs;                      /* registers one read of the reference takes */
    uint64_t lapic_more_ns;                 /* what a read of the LAPIC timer takes beyond read_ns */
    int      tsc;                           /* the reference is the TSC */
    uint64_t slow_ns, slow_until;           /* a read takes slow_ns until then */
    uint64_t pause_ns;                      /* the host takes the CPU so long ... */
    uint32_t pause_at, pause_n;             /* ... at this read of the first n readings */
    uint64_t lapic_slip_ns, ref_slip_ns;    /* a counter loses so much ... */
    uint32_t slip_at, slip_in;              /* ... at this read of the readings in the bit mask */
    int      slip_kind;                     /* SIM_STOP, SIM_BACK or SIM_FREEZE */
    uint64_t freeze_end;
    uint32_t hold_at, hold_n;               /* n reads of the reference from this one on give one value */
    uint64_t held;
    uint64_t dead_ns;                       /* the reference stands still from then on */
    uint64_t lapic_lost, ref_lost;
    uint32_t reads, readings, in_reading;
    int      pit;                           /* knows its own wrap */
    int      stuck;                         /* cannot be restarted */
    int      dead;                          /* out: the calibrator found it dead */
};

#define SIM_PIT_WRAP_NS  54925401u

/* How a counter loses time: the machine stops and it does not count, it steps
 * back, or it holds its value while the machine goes on reading it. */
enum { SIM_STOP, SIM_BACK, SIM_FREEZE };

static void sim_step(struct cal_sim *s)
{
    s->now += s->now < s->slow_until ? s->slow_ns : s->read_ns;
    s->reads++;
    s->in_reading++;
    if (s->in_reading == s->pause_at && s->readings <= s->pause_n)
        s->now += s->pause_ns;
    if (s->in_reading == s->slip_at && (s->slip_in >> s->readings & 1u)) {
        s->lapic_lost += s->lapic_slip_ns;
        s->ref_lost   += s->ref_slip_ns;
        if (s->slip_kind == SIM_STOP)
            s->now += s->lapic_slip_ns + s->ref_slip_ns;
        if (s->slip_kind == SIM_FREEZE)
            s->freeze_end = s->now + s->lapic_slip_ns + s->ref_slip_ns;
    }
}

/* What is given back of `lost` while the counter only holds its value. */
static uint64_t sim_lost(const struct cal_sim *s, uint64_t lost, uint64_t slip)
{
    if (s->slip_kind == SIM_FREEZE && slip && s->now < s->freeze_end)
        return lost - (s->freeze_end - s->now);
    return lost;
}

static int sim_restart(void *ctx)
{
    struct cal_sim *s = ctx;

    s->start = s->now;
    s->lapic_lost = 0;
    s->readings++;
    s->in_reading = 0;
    if (s->pit)
        s->ref_lost = 0;
    if (s->pit || s->lapic_slip_ns)
        s->freeze_end = 0;                  /* a counter loaded anew runs */
    return !s->stuck;
}

static uint32_t sim_count(void *ctx)
{
    struct cal_sim *s = ctx;
    uint64_t ns, lost;

    s->now += s->lapic_more_ns;
    sim_step(s);
    ns = s->now - s->start;
    lost = sim_lost(s, s->lapic_lost, s->lapic_slip_ns);
    ns = (ns > lost ? ns - lost : 0) / 1000u * (s->lapic_hz / 1000000u);
    return ns >= 0xFFFFFFFFull ? 0u : 0xFFFFFFFFu - (uint32_t)ns;
}

static uint64_t sim_ref(void *ctx)
{
    struct cal_sim *s = ctx;
    uint64_t ns, lost, more;

    /* The PM timer is read three times for its median, the PIT is latched and
     * read in two halves: the value is of the middle one. */
    sim_step(s);
    more = (s->ref_regs - 1u) / 2u * (s->now < s->slow_until ? s->slow_ns : s->read_ns);
    s->now += more;
    lost = sim_lost(s, s->ref_lost, s->ref_slip_ns);
    ns = (s->dead_ns && s->now > s->dead_ns ? s->dead_ns : s->now) - (s->pit ? s->start : 0);
    ns = ns > lost ? ns - lost : 0;
    s->now += more;
    ns = (ns / 1000u * s->ref_hz / 1000000u) & s->ref_mask;
    if (s->hold_n && s->reads >= s->hold_at && s->reads < s->hold_at + 2u * s->hold_n) {
        if (s->reads < s->hold_at + 2u && s->held == 0)
            s->held = ns | 1ull << 63;
        return s->held & s->ref_mask & ~(1ull << 63);
    }
    return ns;
}

static uint64_t sim_cycles(void *ctx)
{
    struct cal_sim *s = ctx;

    return (s->now - s->start) / 1000u * (s->tsc_hz / 1000000u);
}

static int sim_wrapped(void *ctx)
{
    struct cal_sim *s = ctx;

    return s->now - s->start >= SIM_PIT_WRAP_NS;
}

/* The rate `s` is measured at. `s` is left as the measurement ended. */
static uint32_t sim_rate(struct cal_sim *s)
{
    struct lapic_cal_source src = {
        .restart = sim_restart, .count = sim_count, .ref = sim_ref,
        .cycles = s->tsc ? (uint64_t (*)(void *))0 : sim_cycles,
        .wrapped = s->pit ? sim_wrapped : (int (*)(void *))0,
        .ctx = s, .ref_hz = s->ref_hz, .ref_mask = s->ref_mask,
    };
    uint32_t rate = lapic_cal_rate(&src);

    s->dead = src.dead;
    return rate;
}

static int sim_rate_right(struct cal_sim *s)
{
    uint64_t want = s->lapic_hz / 1000u, got = sim_rate(s);

    return got >= want - want / 100u && got <= want + want / 100u;
}

#define SIM_REFS   8u
#define SIM_LAPICS 3u

/* Machine `m` of the 24: each reference at the ends of what it may be, with a
 * LAPIC timer at 1000, 100 and 5 MHz. */
static struct cal_sim sim_machine(uint32_t m)
{
    /* The last two are the TSC itself, a quarter of it, at the ends of its range. */
    static const struct { uint64_t hz, mask, tsc_hz; int pit; } refs[SIM_REFS] = {
        { 100000000u, ~0ull, 4000000000u, 0 }, { 100000000u, 0xFFFFFFFFull, 2000000000u, 0 },
        { PMTMR_FREQ_HZ, PMTMR_24BIT_MASK, 100000000u, 0 }, { PMTMR_FREQ_HZ, PMTMR_24BIT_MASK, 10000000000u, 0 },
        { PMTMR_FREQ_HZ, 0xFFFFFFFFull, 5000000000u, 0 }, { 1193182u, 0xFFFFu, 4000000000u, 1 },
        { 25000000u, ~0ull >> 2, 100000000u, 0 }, { 2500000000u, ~0ull >> 2, 10000000000u, 0 },
    };
    static const uint32_t lapic_mhz[SIM_LAPICS] = { 1000u, 100u, 5u };
    uint32_t r = m % SIM_REFS;
    struct cal_sim s = {
        .lapic_hz = lapic_mhz[m / SIM_REFS] * 1000000ull, .read_ns = 10000u, .now = 1000000000u,
        .tsc_hz = refs[r].tsc_hz, .ref_hz = refs[r].hz, .ref_mask = refs[r].mask, .pit = refs[r].pit,
        .ref_regs = refs[r].hz == PMTMR_FREQ_HZ || refs[r].pit ? 3u : 1u, .tsc = r >= 6u,
    };

    return s;
}

/* The place `k` of 16 in a reading of `one` reads: its ends and four between. */
static uint32_t sim_place(uint32_t k, uint32_t one)
{
    return k < 6u ? k + 1u : k < 10u ? one * (k - 5u) / 5u : one + k - 14u;
}

/* Row 1: the host takes the CPU, for as long as each wrap (55 ms is the PIT's,
 * 4688 ms the 24-bit PM timer's, 42950 ms a 32-bit HPET's), at any read of any
 * eleven readings. Row 2: a counter stands still or jumps in any two readings. */
static void test_lapic_calibration_survives(void)
{
    static const uint32_t pauses_ms[] = { 1u, 21u, 55u, 200u, 4688u, 42950u };
    static const uint32_t slips_us[] = { 20u, 60u, 500u, 2000u, 300000u };
    static const uint32_t pairs[] = { 0x06u, 0x0Au, 0x22u, 0x30u };     /* bit 1 is the first reading */
    uint32_t m, p, k;
    int steady = 1, paused = 1, slipped = 1, both = 1;

    for (m = 0; m < SIM_REFS * SIM_LAPICS; m++) {
        const struct cal_sim base = sim_machine(m);
        struct cal_sim s = base;
        uint32_t one;

        steady &= sim_rate_right(&s) && s.readings == 5u;
        one = s.reads / 5u;
        for (k = 0; k < 16u; k++) {
            for (p = 0; p < 6u; p++) {
                s = base;
                s.pause_ns = pauses_ms[p] * 1000000ull;
                s.pause_at = sim_place(k, one);
                s.pause_n = (k + p) % 2u ? 11u : 1u;
                paused &= sim_rate_right(&s);
            }
            for (p = 0; p < 10u; p++) {
                s = base;
                s.slip_at = sim_place(k, one);
                s.slip_in = pairs[(k + p) % 4u];
                s.slip_kind = (int)((k / 2u + p) % 3u);
                /* A reference frozen for a thousand reads is a dead one, row 3. */
                if (p == 9u && s.slip_kind == SIM_FREEZE)
                    s.slip_kind = SIM_STOP;
                if (p < 5u)
                    s.lapic_slip_ns = slips_us[p] * 1000ull;
                else
                    s.ref_slip_ns = slips_us[p - 5u] * 1000ull;
                slipped &= sim_rate_right(&s);
                /* With a pause that leaves the reading at its loosest. */
                s = base;
                s.slip_at = sim_place(k, one);
                s.slip_in = pairs[(k + p) % 4u];
                s.lapic_slip_ns = slips_us[p % 5u] * 1000ull;
                s.pause_ns = 1000u * (1u + p * 5u);
                s.pause_at = p % 2u ? 2u : one;
                s.pause_n = 16u;
                both &= sim_rate_right(&s);
            }
        }
    }
    TEST_ASSERT(steady, "every reference gives a steady timer its rate within 1% in five readings");
    TEST_ASSERT(paused, "a pause of 1 ms to 43 s at any read of eleven readings does not move it");
    TEST_ASSERT(slipped, "nor does a counter that loses time in any two readings");
    TEST_ASSERT(both, "nor both at once");
}

/* Row 3: the reference stands still, from the start or at any later time. One
 * that dies in the last of the five readings may still give the rate, which is
 * right by the other four. */
static void test_lapic_calibration_dead_reference(void)
{
    uint32_t m, i;
    int none = 1, late = 1, cheap = 1, froze = 1, slow = 1, held = 1;
    struct lapic_cal_source tsc = { .ref_hz = 0 }, other = { .ref_hz = 0 };

    for (m = 0; m < SIM_REFS * SIM_LAPICS; m++) {
        struct cal_sim s = sim_machine(m);
        uint64_t begun = s.now, took;

        (void)sim_rate(&s);
        took = s.now - begun;
        for (i = 0; i < 40u; i++) {
            /* Twenty over the whole time, twenty over the last 200 us. */
            uint64_t dead = begun + (i < 20u ? took * i / 20u : took - 200000u + (i - 20u) * 10000u);
            uint32_t rate;

            s = sim_machine(m);
            s.dead_ns = dead;
            rate = sim_rate(&s);
            if (s.dead)
                none &= rate == 0u;
            else
                late &= s.readings == 5u && rate >= s.lapic_hz / 1000u * 99u / 100u &&
                        rate <= s.lapic_hz / 1000u * 101u / 100u;
            cheap &= s.now <= dead + 12500000u * (1u + s.ref_regs);
        }
        s = sim_machine(m);
        s.slip_kind = SIM_FREEZE;
        s.slip_at = 100u;
        s.slip_in = 2u;
        s.ref_slip_ns = 300000000u;
        froze &= sim_rate(&s) == 0u && s.dead;
        /* A thousand equal reads and no more, from the first on or later. */
        for (i = 0; i < 3u; i++) {
            const uint32_t from[] = { 1u, 3u, 101u };       /* reads of the reference are the odd ones */

            s = sim_machine(m);
            s.hold_at = from[i];
            s.hold_n = 1000u;
            froze &= sim_rate(&s) == 0u && s.dead;
            s = sim_machine(m);
            s.hold_at = from[i];
            s.hold_n = 990u;
            held &= sim_rate_right(&s) && !s.dead;
        }
        /* Slow enough for the PM timer to wrap within the thousand, for all the TSC shows. */
        s = sim_machine(m);
        s.read_ns = 35000u;
        s.dead_ns = begun;
        slow &= sim_rate(&s) == 0u && s.dead;
    }
    /* A TSC that holds its value is found by counting its reads, so none may go uncounted. */
    lapic_cal_use_timer(&tsc, 1);
    lapic_cal_use_timer(&other, 0);
    TEST_ASSERT(!tsc.cycles && other.cycles, "the TSC as the reference is read as the reference only");
    TEST_ASSERT(tsc.restart && tsc.restart != other.restart, "not by the restart either");
    TEST_ASSERT(none, "a reference that stands still gives no rate and is reported");
    TEST_ASSERT(late, "unless it died in the fifth reading, and the rate is right");
    TEST_ASSERT(cheap, "it costs 25 ms with registers that take 10 us, 50 where a read takes three");
    TEST_ASSERT(slow, "slow registers do not hide it");
    TEST_ASSERT(froze, "one that holds its value for a thousand reads is as good as dead");
    TEST_ASSERT(held, "one that does for 990 is not");
}

/* Rows 4 to 6: a wrap inside a reading, slow registers, an unusable reference. */
static void test_lapic_calibration_limits(void)
{
    static const uint32_t slow_us[] = { 40u, 71u, 75u, 100u, 1000u };
    struct cal_sim s;
    uint32_t m, i;
    uint32_t wrapped = 0;
    int none = 1, wrap = 1, slow = 1, slower = 1, late = 1;

    for (m = 0; m < 300u; m++) {
        s = sim_machine(3u);
        s.now = (PMTMR_24BIT_MASK + 1u) * 1000000000ull / PMTMR_FREQ_HZ - m * 10000u;
        wrap &= sim_rate_right(&s) && s.readings == 5u;
    }
    for (m = 0; m < SIM_REFS * SIM_LAPICS; m++) {
        /* Each reference that wraps, at 60 places of the 15 ms that five readings take
         * at least. The PIT starts anew at every reading and never does. */
        for (i = 1; i <= 60u; i++) {
            uint64_t at;

            s = sim_machine(m);
            if (s.ref_mask > 0xFFFFFFFFull || s.pit)
                break;
            at = (s.ref_mask + 1u) * 1000000000ull / s.ref_hz;
            s.now = at - i * 250000u;
            wrap &= sim_rate_right(&s) && s.now > at && s.readings == 5u;
            wrapped++;
        }
        s = sim_machine(m);
        s.read_ns = s.ref_regs == 1u ? 70000u : 35000u;
        slow &= sim_rate_right(&s);
        s = sim_machine(m);
        s.read_ns = s.ref_regs == 1u ? 70000u : 35000u;
        s.lapic_more_ns = 70000u - s.read_ns;
        slow &= sim_rate_right(&s);
        for (i = 0; i < 5u; i++) {
            uint32_t rate;

            s = sim_machine(m);
            s.read_ns = slow_us[i] * 1000u;
            rate = sim_rate(&s);
            slower &= !s.dead && s.now - 1000000000u <= 16u * (25000000u + 16u * s.read_ns) &&
                      (rate == 0u || (rate >= s.lapic_hz / 1000u * 99u / 100u &&
                                      rate <= s.lapic_hz / 1000u * 101u / 100u));
            none &= i < 3u || rate == 0u;
        }
        s = sim_machine(m);
        s.slow_ns = 400000u;
        s.slow_until = s.now + 60000000u;
        late &= sim_rate_right(&s);
    }
    /* The fastest 32-bit reference that the row promises, for all a 10 GHz TSC shows. */
    s = sim_machine(1u);
    s.ref_hz = 2000000000u;
    s.tsc_hz = 10000000000u;
    s.read_ns = 70000u;
    slow &= sim_rate_right(&s);
    TEST_ASSERT(wrap, "a wrap anywhere in a reading is counted through");
    TEST_ASSERT_EQ(wrapped, 4u * SIM_LAPICS * 60u, "by the 32-bit HPET and all three PM timers");
    TEST_ASSERT(slow, "registers of 70 us give the rate, a reference of 35 us where a read takes three");
    s = sim_machine(5u);
    s.read_ns = 100u;
    TEST_ASSERT(sim_rate_right(&s) && s.readings == 5u, "as do some faster than the reference counts");
    TEST_ASSERT(slower, "slower ones give a right rate or none, in sixteen readings of 25 ms and 16 registers");
    TEST_ASSERT(none, "those of 100 us and up give none");
    TEST_ASSERT(late, "a host that is slow for 60 ms delays the rate only");
    s = sim_machine(3u);
    s.pause_ns = 4688000000ull;
    s.pause_at = 100u;
    s.pause_n = 12u;
    TEST_ASSERT_EQ(sim_rate(&s), 0u, "four good readings of sixteen are not enough");
    s = sim_machine(0u);
    s.stuck = 1;
    TEST_ASSERT(sim_rate(&s) == 0u && s.reads == 0u && s.dead, "one that cannot be restarted is not read");
    s = sim_machine(0u);
    s.ref_hz = 0;
    TEST_ASSERT(sim_rate(&s) == 0u && s.reads == 0u, "a reference without a rate is refused");
    s = sim_machine(0u);
    s.ref_hz = 100u;
    TEST_ASSERT_EQ(sim_rate(&s), 0u, "and one too slow for a reading");
    s = sim_machine(0u);
    s.lapic_hz = 0;
    TEST_ASSERT_EQ(sim_rate(&s), 0u, "a LAPIC timer that stands still has no rate");
}

/* Firmware may hand over an HPET that has IRQ 0 and 8, and comparators on. */
static void test_hpet_counter_only(void)
{
    static uint32_t regs[256];
    uint32_t i;

    for (i = 0; i < 256u; i++)
        regs[i] = 0;
    regs[0] = 2u << 8;                      /* three timers */
    regs[0x10 / 4] = 0x3u;
    for (i = 0; i < 4u; i++)
        regs[(0x100u + 0x20u * i) / 4u] = 0x3Cu;
    hpet_counter_only((volatile uint8_t *)regs);
    TEST_ASSERT_EQ(regs[0x10 / 4], 0u, "the counter is stopped and IRQ 0 is the PIT's");
    TEST_ASSERT(regs[0x100 / 4] == 0x38u && regs[0x120 / 4] == 0x38u && regs[0x140 / 4] == 0x38u,
                "no comparator raises an interrupt");
    TEST_ASSERT_EQ(regs[0x160 / 4], 0x3Cu, "a timer that is not there is left alone");
}

/* The loader's page tables are reserved memory, as an HPET may be. */
static void test_hpet_take_leaves_a_page_table(void)
{
    static uint64_t page[512];
    volatile uint32_t *regs = (volatile uint32_t *)page;
    uint32_t i, k, touched = 0, period = 0;

    for (k = 0; k < 5u; k++) {
        /* 2 MiB leaves, 4 KiB leaves above 4 GiB, a table of tables with a gap where an HPET is set up, and
         * the loader's own leaves, which allow execution: at 4 GiB and at 256 TiB. */
        static const uint64_t firsts[5] = {
            0x8000000040000083ull, 0x8000000140000063ull, 0x40000003ull, 0x100000083ull, 0x1000000000083ull
        };
        const uint64_t first = firsts[k];
        const uint64_t step = k == 1u || k == 2u ? 0x1000u : 0x200000u;

        for (i = 0; i < 512u; i++)
            page[i] = k == 2u && i == 2u ? 0 : first + i * step;
        period |= hpet_take((volatile uint8_t *)page);
        for (i = 0; i < 512u; i++)
            touched += page[i] != (k == 2u && i == 2u ? 0 : first + i * step);
    }
    TEST_ASSERT_EQ(touched, 0u, "a page table at the address is left as it was");
    TEST_ASSERT_EQ(period, 0u, "and is no HPET");
    for (i = 0; i < 512u; i++)
        page[i] = 0;
    regs[0] = 2u << 8 | 1u;
    regs[0x10 / 4] = 0x3u;
    TEST_ASSERT_EQ(hpet_take((volatile uint8_t *)page), 0u, "an HPET without a period is refused");
    TEST_ASSERT_EQ(regs[0x10 / 4], 0u, "but gives IRQ 0 back to the PIT");
    regs[1] = 69841279u;
    regs[0x10 / 4] = 0x3u;
    regs[0x100 / 4] = 0x3Cu;
    TEST_ASSERT_EQ(hpet_take((volatile uint8_t *)page), 69841279u, "one with a period is taken");
    TEST_ASSERT(regs[0x10 / 4] == 0u && regs[0x100 / 4] == 0x38u, "and stopped");
}

/* 200 ms back at 500 MHz: the count that never goes back stands, and the device runs. */
static void test_hpet_set_back_still_runs(void)
{
    static uint64_t regs[32];
    struct lapic_cal_source src = lapic_cal_hpet();
    uint32_t i, moved = 0;
    uint64_t was;

    src.ctx = regs;
    regs[0xF0 / 8] = was = 200000000u;
    TEST_ASSERT_EQ(src.ref(src.ctx), was, "the calibration reads the device");
    for (i = 0; i < 1000u; i++) {
        uint64_t now;

        regs[0xF0 / 8] = 100000000u + i * 5000u;
        now = src.ref(src.ctx);
        moved += now != was && hpet_extend(200000000u, (uint32_t)now) == 200000000u;
        was = now;
    }
    TEST_ASSERT_EQ(moved, 1000u, "and sees it run after a step back");
    if (hpet_available() && !mono_clock_source_stopped(MONO_SRC_HPET)) {
        was = hpet_device_count(0);
        for (i = 0; i < 1000u && hpet_device_count(0) == was; i++)
            ;
        TEST_ASSERT(i < 1000u, "as the machine's own does");
    }
}

static uint32_t s_pit_programmed, s_pit_ticking, s_pit_count, s_pit_runs;

static void fake_pit_program(void)
{
    s_pit_programmed++;
}

static void fake_pit_tick(void)
{
    s_pit_ticking++;
}

static uint32_t fake_pit_read(void)
{
    return s_pit_count += s_pit_runs;
}

static void test_refused_pit_has_no_interrupt(void)
{
    s_pit_programmed = s_pit_ticking = s_pit_runs = 0;
    TEST_ASSERT_EQ(timer_pit_start(fake_pit_program, fake_pit_read, fake_pit_tick), 0, "a still PIT is refused");
    TEST_ASSERT(s_pit_programmed == 1u && s_pit_ticking == 0u, "and its interrupt is never let in");
    s_pit_runs = 1u;
    TEST_ASSERT_EQ(timer_pit_start(fake_pit_program, fake_pit_read, fake_pit_tick), 1, "one that counts is taken");
    TEST_ASSERT_EQ(s_pit_ticking, 1u, "with its interrupt");
}

/* A firmware table can name any address, and the setup writes to it. */
static void test_hpet_addr_in_ram(void)
{
    static const struct boot_mmap_entry map[] = {
        { .base_addr = 0x100000u, .length = 0x700000u, .uefi_memory_type = UEFI_MMAP_CONVENTIONAL },
        { .base_addr = 0x900800u, .length = 0x1000u, .uefi_memory_type = UEFI_MMAP_RUNTIME_DATA },
        { .base_addr = 0xFED00000u, .length = 0x1000u, .uefi_memory_type = UEFI_MMAP_MMIO },
        { .base_addr = 0xFEE00000u, .length = 0x1000u, .uefi_memory_type = UEFI_MMAP_RESERVED },
    };

    TEST_ASSERT(hpet_addr_in_ram(0x100000u, map, 4u) && hpet_addr_in_ram(0x7FF000u, map, 4u),
                "the first and the last page of free memory are memory");
    TEST_ASSERT_EQ(hpet_addr_in_ram(0x800000u, map, 4u), 0, "the page after it is not");
    TEST_ASSERT(hpet_addr_in_ram(0x900000u, map, 4u) && hpet_addr_in_ram(0x901000u, map, 4u),
                "a page that memory covers in part is memory");
    TEST_ASSERT(!hpet_addr_in_ram(0xFED00000u, map, 4u) && !hpet_addr_in_ram(0xFEE00000u, map, 4u),
                "device registers and reserved ranges are not");
    TEST_ASSERT(hpet_id_valid(0x8086A201u), "an HPET names its revision");
    TEST_ASSERT(!hpet_id_valid(0x8086A200u) && !hpet_id_valid(0u) && !hpet_id_valid(0xFFFFFFFFu),
                "what does not is no HPET");
}

static uint32_t s_pit_loads_at;

static uint8_t late_pit_status(void)
{
    /* OUT and RW are set beside NULL COUNT, as in a count that is loading. */
    return s_pit_loads_at-- > 1u ? 0xF0u : 0xB0u;
}

static void test_pit_count_loads(void)
{
    s_pit_loads_at = 1u;
    TEST_ASSERT_EQ(lapic_cal_pit_loaded(late_pit_status), 1, "a count that is loaded is used");
    s_pit_loads_at = 400u;
    TEST_ASSERT_EQ(lapic_cal_pit_loaded(late_pit_status), 1, "one that loads late is waited for");
    TEST_ASSERT_EQ(s_pit_loads_at, 0u, "until then, and no longer");
    s_pit_loads_at = 1000000u;
    TEST_ASSERT_EQ(lapic_cal_pit_loaded(late_pit_status), 0, "one that never does is not");
}

static uint32_t s_still_reads, s_moves_at;

static uint32_t late_counter(void)
{
    return ++s_still_reads >= s_moves_at ? 1u : 0u;
}

static void test_counter_advances(void)
{
    s_still_reads = 0;
    s_moves_at = 500u;
    TEST_ASSERT_EQ(counter_advances(late_counter), 1, "a counter that moves in time is used");
    s_still_reads = 0;
    s_moves_at = 1000000u;
    TEST_ASSERT_EQ(counter_advances(late_counter), 0, "one that stands still is not");
    TEST_ASSERT_EQ(s_still_reads, COUNTER_STILL_READS, "after the reads that call it dead, and no more");
    s_still_reads = 0;
    s_moves_at = COUNTER_STILL_READS;
    TEST_ASSERT_EQ(counter_advances(late_counter), 1, "one that moves on the last of them does");
    s_still_reads = 0;
    s_moves_at = COUNTER_STILL_READS + 1u;
    TEST_ASSERT_EQ(counter_advances(late_counter), 0, "one that moves after them is refused");
}

/* The most TSC cycles a sample may span: over 8 ms up to 12 GHz, and under the
 * 4.6 s in which a 24-bit PM timer wraps from 22 MHz up. */
#define LAPIC_SAMPLE_CYCLES  100000000ull

/* LAPIC timer counts per ms, by the PM timer over 6 ms of one tick period, or 0
 * when the period ended or the host paused. Over 8 ms a whole period of a 100 Hz
 * tick could hide in it. No tick is waited for, so a late one cannot move the
 * result. */
static uint32_t lapic_counts_by_pm(uint32_t bits)
{
    static spinlock_t irqs_off = SPINLOCK_INIT;
    uint64_t flags, t0a, t0b, t1a, t1b, ticks, start = mono_tsc_raw();
    uint32_t c0, c1, p0;

    spin_lock_irqsave(&irqs_off, &flags);
    t0a = mono_tsc_raw();
    c0 = lapic_read(LAPIC_REG_TIMER_CCR);
    p0 = acpi_pmtimer_read_value();
    t0b = mono_tsc_raw();
    do {
        t1a = mono_tsc_raw();
        c1 = lapic_read(LAPIC_REG_TIMER_CCR);
        ticks = boot_pm_ticks(p0, acpi_pmtimer_read_value(), bits);
        t1b = mono_tsc_raw();
    } while (ticks < BOOT_PM_TIMER_HZ * 6u / 1000u && c1 <= c0 && t1b - start < SMP_TICK_BUDGET);
    spin_unlock_irqrestore(&irqs_off, flags);

    if (t1b - t0a >= LAPIC_SAMPLE_CYCLES ||
        c1 >= c0 || ticks < BOOT_PM_TIMER_HZ * 6u / 1000u || ticks > BOOT_PM_TIMER_HZ * 8u / 1000u ||
        (t0b - t0a) + (t1b - t1a) > (t1b - t0a) / 64u)
        return 0;
    return (uint32_t)((uint64_t)(c0 - c1) * BOOT_PM_TIMER_HZ / (ticks * 1000u));
}

/* The timer the tick runs on keeps the rate the boot measured for it. */
static void test_lapic_rate_holds(void)
{
    uint32_t want = lapic_timer_ticks_per_ms(), got = 0, i;
    uint64_t period_hz;

    if (!g_system_timer || !g_system_timer->name || g_system_timer->name[0] != 'L' ||
        acpi_get_pmtimer_port() == 0 || system_get_freq() > 100u) {
        TEST_SKIP("needs the LAPIC tick at 100 Hz or less and a PM timer");
        return;
    }
    for (i = 0; i < 100u && got == 0; i++) {
        got = lapic_counts_by_pm(acpi_pmtimer_is_32bit() ? 32u : 24u);
        if (got == 0)
            sleep_ms(1);                    /* on to another part of the period */
    }
    if (got == 0) {
        TEST_SKIP("the host paused in every reading");
        return;
    }
    klog(LOG_INFO, "TEST", "LAPIC timer: %u counts/ms at boot, %u by the PM timer", (uint64_t)want, (uint64_t)got);
    TEST_ASSERT(got >= want - want * 3u / 100u && got <= want + want * 3u / 100u,
                "the LAPIC timer runs within 3% of the rate measured at boot");
    /* And the tick is as many of those counts as its rate asks for. */
    period_hz = (uint64_t)got * 1000u / (lapic_read(LAPIC_REG_TIMER_ICR) | 1u);
    TEST_ASSERT(period_hz * 20u >= system_get_freq() * 19ull && period_hz * 20u <= system_get_freq() * 21ull,
                "the programmed tick period is the reported rate's within 5%");
}

static volatile uint32_t s_slow_in, s_slow_out;
static volatile uint32_t s_slow_go;
static volatile int s_slow_rc;

static void slow_handler(uint8_t vector, void *ctx)
{
    uint32_t i;

    s_slow_in = 1;
    for (i = 0; i < 2000000 && !s_slow_go; i++)     /* at most two seconds */
        __asm__ volatile("inb $0x80, %%al" ::: "al", "memory");
    for (i = 0; i < 20000; i++)     /* about 20 ms: it is being unregistered */
        __asm__ volatile("inb $0x80, %%al" ::: "al", "memory");
    s_slow_rc = irq_register(vector, slow_handler, ctx, "slow");
    *(volatile uint32_t *)ctx = 1;
}

/* A driver frees what its handler uses once the handler is unregistered. */
static void test_unregister_waits_for_the_handler(void)
{
    uint32_t me = smp_cpu_id(), t, target = MAX_CPUS, wait;
    uint8_t vec;

    for (t = 0; t < MAX_CPUS; t++)
        if (t != me && smp_cpu_is_online(t)) { target = t; break; }
    vec = target < MAX_CPUS ? irq_alloc_vector() : 0;
    if (!vec) {
        TEST_SKIP("needs another CPU and a vector");
        return;
    }
    s_slow_in = s_slow_out = s_slow_go = 0;
    s_slow_rc = IRQ_OK;
    TEST_ASSERT_EQ(irq_register(vec, slow_handler, (void *)&s_slow_out, "slow"), IRQ_OK, "a handler for a free vector");
    lapic_send_ipi((uint8_t)smp_get_cpu(target)->lapic_id, vec);
    for (wait = 0; wait < 1000000 && !s_slow_in; wait++)
        __asm__ volatile("inb $0x80, %%al" ::: "al", "memory");
    TEST_ASSERT_EQ(s_slow_in, 1u, "runs on the other CPU");
    s_slow_go = 1;
    irq_unregister(vec);
    TEST_ASSERT(s_slow_rc != IRQ_OK, "nobody can have its vector meanwhile");
    TEST_ASSERT_EQ(s_slow_out, 1u, "and is over once it is unregistered");

    /* The next owner, if any, has the vector and its interrupts. */
    t = irq_alloc_vector();
    TEST_ASSERT_EQ(t, vec, "which gives the vector back");
    s_slow_in = s_slow_out = s_slow_go = 0;
    TEST_ASSERT_EQ(irq_register((uint8_t)t, slow_handler, (void *)&s_slow_out, "slow"), IRQ_OK, "to a new owner");
    lapic_send_ipi((uint8_t)smp_get_cpu(target)->lapic_id, (uint8_t)t);
    for (wait = 0; wait < 1000000 && !s_slow_in; wait++)
        __asm__ volatile("inb $0x80, %%al" ::: "al", "memory");
    TEST_ASSERT_EQ(s_slow_in, 1u, "who is called");
    s_slow_go = 1;
    irq_free_vector((uint8_t)t);
    TEST_ASSERT_EQ(s_slow_out, 1u, "and done when it is freed");
}

void test_register_irq_timer(void)
{
    test_suite_register_cat("irq_timer: MADT info populated",
        test_madt_info_populated, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: MADT info matches legacy accessors",
        test_madt_info_matches_legacy, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: PCAT_COMPAT boolean",
        test_pcat_compat_is_boolean, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: ISA irq->vector mapping",
        test_isa_irq_to_vector_mapping, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: vector->ISA irq mapping",
        test_vector_to_isa_mapping, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: allocator avoids ISA window",
        test_alloc_never_returns_isa_window, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: unregister waits for the handler",
        test_unregister_waits_for_the_handler, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: invalid GSI requests fail",
        test_request_gsi_invalid, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: gsi_ex validation",
        test_request_gsi_ex_validation, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: GSI range guards",
        test_gsi_range_guards, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: reserve vector collisions",
        test_reserve_vector_collisions, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: affinity validation",
        test_set_affinity_validation, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: GSI reverse map",
        test_gsi_reverse_map, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: system timer selected",
        test_system_timer_selected, TEST_CAT_BOOT);
    test_suite_register_cat("HPET: a 32-bit counter goes on", test_hpet_narrow_counter_goes_on, TEST_CAT_BOOT);
    test_suite_register_cat("HPET: one set back still runs", test_hpet_set_back_still_runs, TEST_CAT_BOOT);
    test_suite_register_cat("HPET: a 32-bit counter that swings", test_hpet_narrow_swing_is_no_time, TEST_CAT_BOOT);
    test_suite_register_cat("Timer: the clock starts running", test_mono_clock_starts_running, TEST_CAT_BOOT);
    test_suite_register_cat("Timer: sleep_ms with interrupts off returns",
        test_sleep_ms_with_irqs_off, TEST_CAT_BOOT);
    test_suite_register_cat("Timer: a PM timer that steps back proves no time", test_pm_step, TEST_CAT_BOOT);
    test_suite_register_cat("Timer: an interrupts-off sleep ends when its counter stops",
        test_sleep_poll_is_bounded, TEST_CAT_BOOT);
    test_suite_register_cat("timer: a sleep leaves a refused counter",
        test_sleep_leaves_a_refused_counter, TEST_CAT_BOOT);
    test_suite_register_cat("Timer: an interrupts-off sleep reads the PM timer before the loader TSC",
        test_sleep_poll_counter_order, TEST_CAT_BOOT);
    test_suite_register_cat("Timer: a device stall is measured or fails",
        test_timer_stall_is_measured_or_fails, TEST_CAT_BOOT);
    test_suite_register_cat("Timer: a measured wait starts again on the next counter",
        test_timer_stall_starts_again_on_the_next_counter, TEST_CAT_BOOT);
    test_suite_register_cat("Timer: a device stall counts one CPU's TSC at a time",
        test_timer_stall_ignores_another_cpus_tsc, TEST_CAT_BOOT);
    test_suite_register_cat("Timer: a PIT sleep waits at least one tick",
        test_pit_sleep_rounds_up, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: uptime_ns monotonic",
        test_uptime_ns_monotonic, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: HPET consistency",
        test_hpet_consistency, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: UTS clocksource contract",
        test_uts_clocksource_contract, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: UTS one-shot surface",
        test_uts_oneshot_surface, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: one-shot conversion helpers",
        test_oneshot_conversion_helpers, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: mono LAPIC tick scaling",
        test_mono_lapic_scaling, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: one-shot delegation",
        test_oneshot_delegation, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: calibration, pauses and slips",
                            test_lapic_calibration_survives, TEST_CAT_X86);
    test_suite_register_cat("irq_timer: calibration, dead reference",
                            test_lapic_calibration_dead_reference, TEST_CAT_X86);
    test_suite_register_cat("irq_timer: calibration, limits", test_lapic_calibration_limits, TEST_CAT_X86);
    test_suite_register_cat("irq_timer: HPET as a counter only", test_hpet_counter_only, TEST_CAT_X86);
    test_suite_register_cat("irq_timer: a long pause ends no PM timer", test_pm_step_long_pause, TEST_CAT_X86);
    test_suite_register_cat("irq_timer: a page table is no HPET", test_hpet_take_leaves_a_page_table, TEST_CAT_X86);
    test_suite_register_cat("irq_timer: a refused PIT has no interrupt",
                            test_refused_pit_has_no_interrupt, TEST_CAT_X86);
    test_suite_register_cat("irq_timer: a swing ends no delay", test_timer_stall_is_not_ended_by_a_swing, TEST_CAT_X86);
    test_suite_register_cat("timer: a step counts once a later look is further", test_timer_span_look, TEST_CAT_BOOT);
    test_suite_register_cat("irq_timer: a counter that stands still", test_counter_advances, TEST_CAT_X86);
    test_suite_register_cat("irq_timer: HPET address in memory", test_hpet_addr_in_ram, TEST_CAT_X86);
    test_suite_register_cat("irq_timer: PIT count loads", test_pit_count_loads, TEST_CAT_X86);
    test_suite_register_cat("irq_timer: LAPIC rate holds", test_lapic_rate_holds, TEST_CAT_X86);
    test_suite_register_cat("irq_timer: LAPIC calibration state",
        test_lapic_calibration_state, TEST_CAT_BOOT);
}
