/* ============================================================================
 * timer.c -- Unified Timer Subsystem (UTS) Implementation
 *
 * All kernel timekeeping routes through g_system_timer.  This file provides
 * the hardware-agnostic wrappers that delegate to whichever backend
 * (PIT or LAPIC) was selected by timer_hal_init().
 *
 * Before g_system_timer is set, all functions are safe no-ops:
 *   - sleep_ms() returns immediately
 *   - system_get_ticks() returns 0
 *   - uptime() returns 0
 * ============================================================================ */

#include "kernel/timer.h"
#include "kernel/mm/pressure.h"
#include "kernel/boot_init.h"
#include "kernel/boot_info.h"
#include "kernel/drivers/framebuffer.h"
#include "kernel/sched/spinlock.h"
#include "kernel/smp.h"
#include "kernel/klog.h"
#include "kernel/time/mono_clock.h"
#include "kernel/boot_timing.h"
#include "kernel/acpi.h"
#include "kernel/drivers/hpet.h"

/* THE single source of truth -- set once by timer_hal_init() */
timer_driver_t *g_system_timer = (timer_driver_t *)0;

/* Pauses per millisecond when no calibrated counter exists (no hardware
 * monotonic source yet and no loader TSC rate): an uncalibrated wait, kept
 * short rather than long, since a poll loop that counts sleeps then only
 * gives up early. */
#define SLEEP_POLL_UNCALIBRATED_SPINS_PER_MS (1u << 14)

static uint64_t sleep_rdtsc(void)
{
    uint32_t lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* A sleep with interrupts off. The backends wait for timer ticks with hlt,
 * and with interrupts off no tick arrives to end it, so this one is timed by
 * a counter that advances on its own, read in a tight loop that nothing
 * preempts: the TSC or the HPET when the monotonic clock reads it, else the
 * ACPI PM timer read directly (the monotonic clock's PM and LAPIC sources are
 * extended by the timer interrupt, which cannot run here), else the TSC at
 * the rate the loader calibrated, else an uncalibrated spin. This is the case
 * before mono_clock_init, when storage discovery runs its probes on an AP
 * inside an interrupt-gate IPI. A counter the clock found stopped is passed
 * over, and one that stops unnoticed cannot hold the CPU: every wait also ends
 * after a bounded number of reads a millisecond, several times what a working
 * counter needs (an HPET read takes 100 ns or more, a glitch-filtered PM read
 * three port reads of 300 ns or more, a TSC read and its pause 10 ns or more).
 * The PM timer comes before the loader's TSC rate: that rate is not known to
 * hold across frequency changes. */
#define SLEEP_POLL_HPET_READS_PER_MS (1u << 16)
#define SLEEP_POLL_PM_READS_PER_MS   (1u << 13)
#define SLEEP_POLL_TSC_READS_PER_MS  (1u << 20)

int sleep_poll_counter(uint32_t mono_src, int pm_present, uint64_t tsc_hz)
{
    if (mono_src == MONO_SRC_TSC)
        return SLEEP_POLL_MONO_TSC;
    if (mono_src == MONO_SRC_HPET)
        return SLEEP_POLL_MONO_HPET;
    if (pm_present)
        return SLEEP_POLL_PM;
    return tsc_hz ? SLEEP_POLL_TSC : SLEEP_POLL_SPIN;
}

static int pm_timer_usable(void)
{
    return acpi_get_pmtimer_port() != 0 && !mono_clock_source_stopped(MONO_SRC_PMTMR);
}

/* The clock refuses a counter before it has another: until then the next one is picked here. */
int sleep_poll_counter_now(void)
{
    uint32_t src = mono_clock_source_id();

    if (mono_clock_source_stopped(src))
        src = hpet_available() && !mono_clock_source_stopped(MONO_SRC_HPET) ? MONO_SRC_HPET : MONO_SRC_NONE;
    return sleep_poll_counter(src, pm_timer_usable(), boot_timing_tsc_freq());
}

/* Two reads of the TSC say how much time passed only when the same CPU took
 * both: the counters of two CPUs need not agree, and nothing here corrects
 * them. A step across a migration counts for nothing, which lengthens the
 * wait and never shortens it.
 *
 * This and the two steps below keep the furthest value: time a counter takes
 * back is not counted again, and one that swings between two values proves
 * nothing and ends the wait as a dead one does. */
uint64_t timer_tsc_step(timer_step_t *s, uint32_t cpu, uint64_t tsc, uint64_t hz)
{
    int same = s->primed && cpu == s->cpu;
    uint64_t d = same && tsc > s->last ? tsc - s->last : 0;

    s->back = !same || tsc < s->last;
    if (!same || d)
        s->last = tsc;
    s->cpu = cpu;
    s->primed = 1;
    if (hz == 0) {
        s->revoked = 1;
        return 0;
    }
    return d / hz * NSEC_PER_SEC + d % hz * NSEC_PER_SEC / hz;
}

static uint64_t stall_step_tsc(timer_step_t *s)
{
    unsigned long flags = local_irq_save();
    uint32_t cpu = smp_cpu_id();
    uint64_t tsc = mono_tsc_raw();

    local_irq_restore(flags);
    return timer_tsc_step(s, cpu, tsc, mono_tsc_hz());
}

uint64_t timer_ns_step(timer_step_t *s, uint64_t now)
{
    uint64_t d = (s->primed && now > s->last) ? now - s->last : 0;

    s->back = now < s->last;
    if (!s->primed || d)
        s->last = now;
    s->primed = 1;
    return d;
}

static uint64_t stall_step_hpet(timer_step_t *s)
{
    return timer_ns_step(s, hpet_ns());
}

/* A wait reads the counter every microsecond or so, and half its range is 2.3 s
 * or more: a larger step is one back, which proves nothing, and not a wrap. Or
 * the host held the CPU for that long: the counter then stays there, and the
 * time goes on from where it is, or a sleep of 1 ms would read on until the
 * counter came round. One that swings is not behind at every read. */
uint64_t timer_pm_step(timer_step_t *s, uint32_t raw, uint32_t mask)
{
    uint32_t last = (uint32_t)s->last;
    int forward = s->primed && ((raw - last) & mask) <= mask / 2u;

    s->back = !forward;
    s->behind = !s->primed || forward ? 0 : s->behind + 1u;
    if (s->behind == 0 || s->behind >= TIMER_PM_BEHIND_READS) {
        s->last = raw & mask;
        s->behind = 0;
    }
    s->primed = 1;
    return forward ? mono_pmtmr_delta_ns(last, raw & mask, mask) : 0;
}

static uint64_t stall_step_pm(timer_step_t *s)
{
    return timer_pm_step(s, acpi_pmtimer_read_value(), acpi_pmtimer_is_32bit() ? 0xFFFFFFFFu : 0x00FFFFFFu);
}

/* Every wait below reads the counter itself and never mono_ns(): that one hides a step back, another
 * CPU's reading can push it ahead, and it goes on from its last value when the clock is moved to
 * another counter. 1 when the time has passed, 0 after `looks`, -1 when the counter is dead. */
static int wait_on(timer_step_fn step_ns, uint64_t ns, uint64_t still_max, uint64_t looks)
{
    timer_span_t w = { .left = ns, .still_max = still_max };
    timer_step_t s = { .last = 0 };
    int over = ns == 0;

    (void)step_ns(&s);
    while (over == 0 && looks-- != 0) {
        uint64_t step = step_ns(&s);

        over = s.revoked ? -1 : timer_span_look(&w, step, s.back);
        __asm__ volatile("pause");
    }
    return over;
}

int timer_stall_on(timer_step_fn step_ns, uint32_t us, uint32_t dead_reads)
{
    /* The first and last reads can each be up to one count late; a count of
     * the slowest counter (the PM timer) is 280 ns. */
    return wait_on(step_ns, (uint64_t)us * 1000u + 1000u, (uint64_t)dead_reads + 1u, ~0ull) > 0 ? 0 : -1;
}

int sleep_poll_on(timer_step_fn step_ns, uint32_t ms, uint32_t reads_per_ms)
{
    return wait_on(step_ns, (uint64_t)ms * 1000000u, ~0ull, (uint64_t)ms * reads_per_ms);
}

/* The same steps for a sleep, which ends when its counter is refused. */
static uint64_t sleep_step_clock_tsc(timer_step_t *s)
{
    uint64_t step = stall_step_tsc(s);

    s->revoked |= mono_clock_source_stopped(MONO_SRC_TSC);
    return step;
}

static uint64_t sleep_step_hpet(timer_step_t *s)
{
    s->revoked = mono_clock_source_stopped(MONO_SRC_HPET);
    return stall_step_hpet(s);
}

static uint64_t sleep_step_pm(timer_step_t *s)
{
    s->revoked = mono_clock_source_stopped(MONO_SRC_PMTMR);
    return stall_step_pm(s);
}

static uint64_t sleep_step_tsc(timer_step_t *s)
{
    return timer_tsc_step(s, smp_cpu_id(), sleep_rdtsc(), boot_timing_tsc_freq());
}

int sleep_poll_by(int counter, uint32_t ms)
{
    switch (counter) {
    case SLEEP_POLL_MONO_TSC:
        return sleep_poll_on(sleep_step_clock_tsc, ms, SLEEP_POLL_TSC_READS_PER_MS);
    case SLEEP_POLL_MONO_HPET:
        return sleep_poll_on(sleep_step_hpet, ms, SLEEP_POLL_HPET_READS_PER_MS);
    case SLEEP_POLL_PM:
        return sleep_poll_on(sleep_step_pm, ms, SLEEP_POLL_PM_READS_PER_MS);
    case SLEEP_POLL_TSC:
        return sleep_poll_on(sleep_step_tsc, ms, SLEEP_POLL_TSC_READS_PER_MS);
    default:
        for (uint64_t i = (uint64_t)ms * SLEEP_POLL_UNCALIBRATED_SPINS_PER_MS; i; i--)
            __asm__ volatile("pause");
        return 0;
    }
}

void sleep_poll_across(int (*pick)(void), int (*by)(int counter, uint32_t ms), uint32_t ms)
{
    uint32_t i;

    /* All of it again by the next counter when one is refused during it. That is for good, so there
     * are never more turns than counters. */
    for (i = 0; i < SLEEP_POLL_TSC; i++)
        if (by(pick(), ms) >= 0)
            return;
    (void)by(SLEEP_POLL_SPIN, ms);
}

static int timer_stall_by(uint32_t src, uint32_t us)
{
    if (src == MONO_SRC_TSC)
        return timer_stall_on(stall_step_tsc, us, TIMER_STALL_DEAD_READS);
    if (src == MONO_SRC_HPET)
        return timer_stall_on(stall_step_hpet, us, TIMER_STALL_DEAD_READS);
    if (pm_timer_usable())
        return timer_stall_on(stall_step_pm, us, TIMER_STALL_DEAD_READS);
    return -1;
}

int timer_stall_across(uint32_t (*source)(void), int (*by)(uint32_t src, uint32_t us), uint32_t us)
{
    uint32_t src = source();
    int rc = us == 0 ? 0 : by(src, us);

    /* The clock was moved to another counter during the wait: the whole wait
     * again, on that one. It moves only to a lesser source, so this ends. */
    while (rc != 0 && source() != src) {
        src = source();
        rc = by(src, us);
    }
    return rc;
}

int timer_stall_us(uint32_t us)
{
    return timer_stall_across(mono_clock_source_id, timer_stall_by, us);
}

void sleep_ms(uint32_t ms)
{
    if (!g_system_timer || !g_system_timer->sleep_ms)
        return;
    if (!irqs_enabled()) {
        sleep_poll_across(sleep_poll_counter_now, sleep_poll_by, ms);
        return;
    }
    g_system_timer->sleep_ms(ms);
}

uint64_t system_get_ticks(void)
{
    if (!g_system_timer || !g_system_timer->get_ticks)
        return 0;
    return g_system_timer->get_ticks();
}

uint32_t system_get_freq(void)
{
    if (!g_system_timer || !g_system_timer->get_freq)
        return 0;
    return g_system_timer->get_freq();
}

uint64_t uptime(void)
{
    /* Derive from the rebased monotonic source: dividing the lifetime
     * tick counter by the LIVE frequency would rewind across a
     * KeSetTimerResolution rate change (ticks accumulated at the old
     * rate reinterpreted at the new one) */
    return uptime_ns() / 1000000000ULL;
}

uint64_t uptime_ns(void)
{
    /* Prefer read_ns() if the driver provides it */
    if (g_system_timer && g_system_timer->read_ns) {
        uint64_t ns = g_system_timer->read_ns();
        if (ns > 0) return ns;
    }
    /* Fallback: ticks * (1e9 / freq) */
    {
        uint32_t freq = system_get_freq();
        if (freq == 0) return 0;
        return (system_get_ticks() * 1000000000ULL) / freq;
    }
}

/* Timer mode transitions (arm one-shot / quiesce / resume) share one
 * lock so an arm can never rewrite an LVT that a UEFI runtime call just
 * masked. The timer ISR does NOT take this lock: holders run with IRQs
 * disabled (irqsave) and the tick ISR is BSP-only, so the ISR and a
 * same-CPU holder are mutually excluded; the cross-CPU ISR-restore case
 * preserves the mask bit instead. */
static spinlock_t s_timer_mode_lock = SPINLOCK_INIT;
static int s_quiesced;   /* guarded by s_timer_mode_lock */

/* Pure delegation core (testable with a fake driver): refuses a NULL
 * driver or a backend without one-shot support, otherwise forwards the
 * absolute deadline and preserves the backend's return value. */
int timer_arm_oneshot_on(timer_driver_t *drv, uint64_t deadline_mono_ns)
{
    if (!drv || !drv->arm_oneshot)
        return -1;
    return drv->arm_oneshot(deadline_mono_ns);
}

int timer_arm_oneshot(uint64_t deadline_mono_ns)
{
    uint64_t irqf;
    int rc;

    spin_lock_irqsave(&s_timer_mode_lock, &irqf);
    if (s_quiesced) {
        /* A UEFI runtime call masked the tick: arming now would rewrite
         * the LVT unmasked while firmware may have interrupts enabled */
        spin_unlock_irqrestore(&s_timer_mode_lock, irqf);
        return -1;
    }
    rc = timer_arm_oneshot_on(g_system_timer, deadline_mono_ns);
    spin_unlock_irqrestore(&s_timer_mode_lock, irqf);
    return rc;
}

/* ---- Timer tick callback (ISR-context periodic callback) ---- */

static void (*tick_cb_fn)(void) = (void *)0;
static uint32_t tick_cb_divisor = 0;
static uint32_t tick_cb_counter = 0;

/* Register/unregister run with interrupts enabled while the timer ISR reads
 * the same slot. Writers RETRACT fn first, then update divisor/counter, then
 * publish fn LAST with release ordering -- the ISR snapshot (acquire) either
 * sees NULL (skips) or the new fn with its matching divisor already visible,
 * so a live replacement can never pair a stale fn with the new cadence.
 * s_tick_cb_lock serializes concurrent writers AND (because it is irqsave)
 * excludes the tick ISR on the writer's own CPU. The tick ISR fires only on
 * the BSP (LAPIC timer is BSP-only, PIT IRQ 0 routes to the BSP), so writers
 * MUST run on the BSP too -- an AP writer's irqsave would not stop the BSP
 * ISR mid-update and the ISR could pair a stale fn with a new divisor. The
 * gate below refuses AP callers (same pattern as lapic_timer_set_hz); the
 * slot stays unchanged so the current owner keeps its cadence. */
static spinlock_t s_tick_cb_lock = SPINLOCK_INIT;

static int tick_cb_writer_on_ap(void)
{
    struct per_cpu_data *me = smp_this_cpu();
    return me && me->cpu_id != 0;
}

void timer_register_tick_callback(void (*fn)(void), uint32_t every_n_ticks)
{
    uint64_t irqf;
    if (tick_cb_writer_on_ap()) {
        klog(LOG_WARN, "timer", "tick callback register refused on AP");
        return;
    }
    spin_lock_irqsave(&s_tick_cb_lock, &irqf);
    __atomic_store_n(&tick_cb_fn, (void (*)(void))0, __ATOMIC_RELEASE);
    tick_cb_counter = 0;
    tick_cb_divisor = every_n_ticks;
    __atomic_store_n(&tick_cb_fn, fn, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&s_tick_cb_lock, irqf);
}

void timer_unregister_tick_callback(void)
{
    uint64_t irqf;
    if (tick_cb_writer_on_ap()) {
        klog(LOG_WARN, "timer", "tick callback unregister refused on AP");
        return;
    }
    spin_lock_irqsave(&s_tick_cb_lock, &irqf);
    __atomic_store_n(&tick_cb_fn, (void (*)(void))0, __ATOMIC_RELEASE);
    tick_cb_divisor = 0;
    tick_cb_counter = 0;
    spin_unlock_irqrestore(&s_tick_cb_lock, irqf);
}

/* ---- Multi-subscriber tick callbacks ------------------------------------
 * A small fixed array of independent {fn, divisor, counter} subscribers that
 * coexist with the singleton slot above (the splash spinner keeps the
 * singleton; HID report polling and future periodic consumers use these). Same
 * discipline as the singleton: BSP-only writers (the tick ISR is BSP-only, and
 * irqsave on the BSP excludes it), the `active` flag published with release
 * ordering AFTER fn/divisor are written and snapshotted with acquire in the
 * ISR, so the ISR never pairs a live `active` with a stale fn. */
#define TIMER_TICK_MAX_SUBS 4

struct tick_sub {
    void   (*fn)(void);
    uint32_t divisor;
    uint32_t counter;   /* ISR-owned (BSP); writers hold the lock + irqsave */
    uint8_t  active;    /* release/acquire published */
};

static struct tick_sub tick_subs[TIMER_TICK_MAX_SUBS];
static spinlock_t s_tick_subs_lock = SPINLOCK_INIT;

int timer_add_tick_subscriber(void (*fn)(void), uint32_t every_n_ticks)
{
    uint64_t irqf;
    int i, slot = -1;

    if (tick_cb_writer_on_ap()) {
        klog(LOG_WARN, "timer", "tick subscriber add refused on AP");
        return -1;
    }
    if (!fn || every_n_ticks == 0)
        return -1;

    spin_lock_irqsave(&s_tick_subs_lock, &irqf);
    for (i = 0; i < TIMER_TICK_MAX_SUBS; i++) {
        if (tick_subs[i].active && tick_subs[i].fn == fn) {
            slot = i;   /* re-add same fn -> update its cadence in place */
            break;
        }
        if (slot < 0 && !tick_subs[i].active)
            slot = i;
    }
    if (slot < 0) {
        spin_unlock_irqrestore(&s_tick_subs_lock, irqf);
        return -1;      /* table full */
    }
    /* Retract first so the ISR cannot pair a live slot with a half-written
     * cadence, then publish active LAST with release ordering. */
    __atomic_store_n(&tick_subs[slot].active, 0, __ATOMIC_RELEASE);
    tick_subs[slot].fn      = fn;
    tick_subs[slot].divisor = every_n_ticks;
    tick_subs[slot].counter = 0;
    __atomic_store_n(&tick_subs[slot].active, 1, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&s_tick_subs_lock, irqf);
    return 0;
}

int timer_remove_tick_subscriber(void (*fn)(void))
{
    uint64_t irqf;
    int i;

    if (tick_cb_writer_on_ap()) {
        /* Refused: the slot stays armed. Returning -1 lets the caller avoid
         * freeing fn-owned state that the BSP ISR can still invoke. */
        klog(LOG_WARN, "timer", "tick subscriber remove refused on AP");
        return -1;
    }
    spin_lock_irqsave(&s_tick_subs_lock, &irqf);
    for (i = 0; i < TIMER_TICK_MAX_SUBS; i++) {
        if (tick_subs[i].active && tick_subs[i].fn == fn)
            __atomic_store_n(&tick_subs[i].active, 0, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&s_tick_subs_lock, irqf);
    return 0;
}

void timer_tick_callback_fire(void)
{
    /* CR0/CR4 safety-bit periodic verify (TODO-09-boot S7). Own counter, NOT
     * the singleton tick_cb_fn slot below (that is owned by the boot splash and
     * unregistered at desktop start). The LAPIC timer fires only on the BSP (AP
     * LAPIC timers are masked), so this is the BSP periodic integrity check;
     * APs are verified at ap_cpu_harden tail + on #GP. */
    {
        extern void cpu_cr_pin_tick(void);
        static uint32_t cr_pin_counter;
        if (++cr_pin_counter >= 256) {
            cr_pin_counter = 0;
            cpu_cr_pin_tick();
        }
    }

    /* Snapshot fn with acquire ordering (pairs with the release store in
     * register/unregister) and call the snapshot -- never re-read the slot
     * between the NULL check and the indirect call. */
    void (*fn)(void) = __atomic_load_n(&tick_cb_fn, __ATOMIC_ACQUIRE);
    uint32_t divisor = tick_cb_divisor;
    if (fn && divisor != 0) {
        tick_cb_counter++;
        if (tick_cb_counter >= divisor) {
            tick_cb_counter = 0;
            fn();
        }
    }

    /* Fire any multi-subscriber tick callbacks. Snapshot `active` with acquire
     * (pairs with the release store in add/remove); counter is BSP-ISR-owned. */
    {
        int i;
        for (i = 0; i < TIMER_TICK_MAX_SUBS; i++) {
            if (!__atomic_load_n(&tick_subs[i].active, __ATOMIC_ACQUIRE))
                continue;
            if (++tick_subs[i].counter >= tick_subs[i].divisor) {
                tick_subs[i].counter = 0;
                tick_subs[i].fn();
            }
        }
    }
}

#include "kernel/cpuid_platform.h"
#include "kernel/drivers/pit.h"
#include "kernel/drivers/lapic.h"
#include "kernel/drivers/ioapic.h"
#include "kernel/drivers/pic.h"
#include "kernel/klog.h"
#include "kernel/boot_halt.h"

/* Serialized tick-rate change: the rebase + LAPIC reprogram must be one
 * mode transition (an interleaved arm/quiesce could pair an old epoch
 * with a new rate). PIT backend has a fixed rate: no-op there. */
int timer_set_tick_hz(uint32_t new_hz)
{
    uint64_t irqf;
    int rc = -1;

    spin_lock_irqsave(&s_timer_mode_lock, &irqf);
    if (g_system_timer == &lapic_driver)
        rc = lapic_timer_set_hz(new_hz);
    if (rc == 0)
        mono_clock_pmtmr_sync();
    spin_unlock_irqrestore(&s_timer_mode_lock, irqf);
    if (rc == 0)
        mm_pressure_on_timer_rate_change();
    return rc;
}

/* ---- Backend-aware tick quiesce (UEFI runtime-call safety) ----
 * Single-user (serialized by the UEFI RT mutex); the mode lock below
 * additionally excludes a concurrent one-shot arm. State is "which
 * backend was masked + what to restore". */
static uint32_t s_quiesce_saved_lvt;   /* LAPIC backend: pre-mask LVT */
static int      s_quiesce_pit_masked;  /* PIT backend: 1=IOAPIC, 2=PIC */

void timer_hal_quiesce(void)
{
    uint64_t irqf;

    spin_lock_irqsave(&s_timer_mode_lock, &irqf);
    if (s_quiesced || !g_system_timer) {
        spin_unlock_irqrestore(&s_timer_mode_lock, irqf);
        return;
    }

    /* Bank the PMTMR epoch right before masking: the timer ISR that drives the
     * periodic advance is about to be silenced, so capture elapsed up to here so
     * the masked window is recovered as one masked delta on resume. No-op unless
     * PMTMR is the active monotonic source. */
    mono_clock_pmtmr_sync();

    if (g_system_timer == &lapic_driver) {
        uint32_t lvt = lapic_read(LAPIC_REG_LVT_TIMER);
        lapic_write(LAPIC_REG_LVT_TIMER, lvt | LVT_MASKED);
        s_quiesce_saved_lvt = lvt;
    } else if (g_system_timer == &pit_driver) {
        /* The PIT tick arrives through whichever controller routes ISA
         * IRQ0 -- mask at that controller, not at the 8254 itself */
        if (ioapic_available()) {
            ioapic_mask_irq(ioapic_isa_to_gsi(0));
            s_quiesce_pit_masked = 1;
        } else if (pic_available()) {
            pic_mask_irq(0);
            s_quiesce_pit_masked = 2;
        }
    }
    s_quiesced = 1;
    spin_unlock_irqrestore(&s_timer_mode_lock, irqf);
}

void timer_hal_resume(void)
{
    uint64_t irqf;

    spin_lock_irqsave(&s_timer_mode_lock, &irqf);
    if (!s_quiesced) {
        spin_unlock_irqrestore(&s_timer_mode_lock, irqf);
        return;
    }

    if (g_system_timer == &lapic_driver) {
        lapic_write(LAPIC_REG_LVT_TIMER, s_quiesce_saved_lvt);
        /* An armed one-shot whose deadline expired while masked never
         * reaches the ISR auto-restore: drop it and force periodic */
        lapic_timer_resume_fixup();
    } else if (s_quiesce_pit_masked == 1) {
        ioapic_unmask_irq(ioapic_isa_to_gsi(0));
    } else if (s_quiesce_pit_masked == 2) {
        pic_unmask_irq(0);
    }
    s_quiesce_saved_lvt = 0;
    s_quiesce_pit_masked = 0;
    s_quiesced = 0;

    /* Bank the masked-window delta now that the counter is readable again and
     * the ISR advance is about to resume: extends the epoch by the (sub-wrap)
     * time elapsed while masked so no wraps are lost. No-op unless PMTMR active. */
    mono_clock_pmtmr_sync();

    spin_unlock_irqrestore(&s_timer_mode_lock, irqf);
}

int counter_advances(uint32_t (*read)(void))
{
    uint32_t first = read(), i;

    for (i = 1; i < COUNTER_STILL_READS; i++)
        if (read() != first)
            return 1;
    return 0;
}

int timer_pit_start(void (*program)(void), uint32_t (*read)(void), void (*tick)(void))
{
    program();
    if (!counter_advances(read))
        return 0;
    tick();
    return 1;
}

/* Make the PIT the tick, if there is one, its interrupt has a way to the CPU
 * and it counts: ACPI promises one that chipsets can gate off. */
static int pit_take(const char *why)
{
    if (!pit_present() || !(ioapic_available() || pic_available()))
        return 0;
    if (!timer_pit_start(pit_program, pit_read_count, pit_init)) {
        klog(LOG_WARN, "timer", "UTS: the PIT stands still, not used");
        return 0;
    }
    g_system_timer = &pit_driver;
    klog(LOG_INFO, "timer", "UTS: %s selected (%s)", g_system_timer->name, why);
    return 1;
}

void timer_hal_init(void)
{
    platform_detect();

    /* Bare metal timer workaround REMOVED -- root cause was clac (#UD on
     * CPUs without SMAP CPUID support) in isr_common_stub, fixed 2026-03-29.
     * Hardware interrupts now work on bare metal. */

    /* QEMU TCG: the LAPIC timer there runs on counted instructions. */
    if (platform_is_tcg() && pit_take("QEMU TCG, where the PIT is wall-clock accurate"))
        return;

    if (lapic_available()) {
        /* Real HW, Hyper-V, VMware, VBox, KVM: LAPIC is the best timer.
         * The calibration waterfall finds the freq without assuming PIT. */
        lapic_timer_calibrate();   /* waterfall: MSR, CPUID, HPET, PM timer, PIT */

        if (!lapic_timer_calibrated()) {
            /* All calibration tiers failed: the hardcoded estimate must
             * never drive the system tick. Degrade to a PIT that works or
             * fail loud -- a guessed LAPIC frequency is a silent-skew boot. */
            klog(LOG_WARN, "timer", "UTS: LAPIC calibration failed");
            if (pit_take("calibration-fallback"))
                return;
            /* A tick that may run slow boots; the halt is for no rate at all. */
            if (!lapic_timer_calibrate_tsc())
                boot_halt("timer: LAPIC calibration failed and no usable PIT "
                          "fallback -- no trustworthy tick source");
        }

        lapic_timer_init(100);     /* 100 Hz periodic mode */

        g_system_timer = &lapic_driver;

        /* Suppress PIT -- never program it on non-TCG platforms.
         * Mask the PIT's routed GSI (ISA IRQ 0 is usually overridden to
         * GSI 2) to prevent ghost ticks from stale PIT state. */
        if (ioapic_available())
            ioapic_mask_irq(ioapic_isa_to_gsi(0));

        klog(LOG_INFO, "timer",
             "UTS: %s selected (%s, %u ticks/ms = %u MHz bus)",
             g_system_timer->name,
             platform_name(),
             (uint64_t)lapic_timer_ticks_per_ms(),
             (uint64_t)(lapic_timer_ticks_per_ms() / 1000));
    } else if (!pit_take("LAPIC-fallback")) {
        /* No LAPIC timer and no usable PIT: a silent timer-less boot hangs
         * later with no diagnostic. */
        boot_halt("timer: no usable tick source (LAPIC failed, PIT absent, unroutable or still)");
    }
}
