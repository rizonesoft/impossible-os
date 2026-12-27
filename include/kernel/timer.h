/* ============================================================================
 * timer.h -- Unified Timer Subsystem (UTS) HAL
 *
 * Single source of truth for all kernel timekeeping.  Every subsystem
 * (UI, scheduler, VFS, drivers) calls the hardware-agnostic API below.
 * Direct access to PIT or LAPIC timer hardware is FORBIDDEN outside
 * the driver files themselves.
 *
 * The global pointer `g_system_timer` is set once during early boot by
 * timer_hal_init() and never changes.  Before it is set, the
 * functions below are safe to call -- they return immediately / return 0.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* Forward declaration for interrupt frame (used by tick handler) */
struct interrupt_frame;

/* ---- Timer driver vtable ---- */

typedef struct timer_driver {
    const char *name;                                /* e.g., "LAPIC", "PIT" */
    void (*init)(uint32_t hz);                       /* start periodic ticks */
    uint64_t (*get_ticks)(void);                     /* monotonic tick counter */
    void (*sleep_ms)(uint32_t ms);                   /* blocking delay */
    uint32_t (*get_freq)(void);                      /* current tick freq (Hz) */
    uint64_t (*read_ns)(void);                       /* monotonic nanoseconds (0 if unsupported) */
    int (*arm_oneshot)(uint64_t deadline_mono_ns);   /* one-shot event at an
                                                      * absolute mono_ns()
                                                      * deadline; NULL when
                                                      * the backend has no
                                                      * one-shot support */
} timer_driver_t;

/* ---- THE single source of truth ---- */

extern timer_driver_t *g_system_timer;

/* ---- Hardware-agnostic API (all kernel code calls these) ---- */

/* Sleep for approximately the given number of milliseconds.
 * Safe to call before g_system_timer is set (returns immediately). */
void sleep_ms(uint32_t ms);

/* The counter an interrupts-off sleep_ms reads, by what exists (exposed so
 * the order can be tested): the monotonic clock on the TSC or the HPET, else
 * the ACPI PM timer read directly, else the TSC at the loader's rate, else an
 * uncalibrated spin. */
#define SLEEP_POLL_SPIN      0
#define SLEEP_POLL_MONO_TSC  1
#define SLEEP_POLL_MONO_HPET 2
#define SLEEP_POLL_PM        3
#define SLEEP_POLL_TSC       4
int sleep_poll_counter(uint32_t mono_src, int pm_present, uint64_t tsc_hz);
/* The one such a sleep would use now. */
int sleep_poll_counter_now(void);
/* What is left of a wait by a counter, in the counter's own unit. A step counts once a later look
 * gets further still, and is dropped when a look before that stands behind it: a counter that swings
 * between two values makes a step up, and never one after it, whenever the swing begins. A step that
 * was long because the host had the CPU counts in full, one look later. */
typedef struct timer_span {
    uint64_t left;
    uint64_t held;              /* the last step, not counted yet */
    uint64_t still, still_max;  /* looks in a row that counted nothing, and how many end the wait */
} timer_span_t;

/* One look, which got `step` further than the furthest, or stood behind it (`back`). 1 when the time
 * has passed, 0 while it has not, -1 when the counter gets nowhere. */
static inline int timer_span_look(timer_span_t *w, uint64_t step, int back)
{
    if (step != 0 && w->held != 0) {
        w->left -= w->held < w->left ? w->held : w->left;
        w->still = 0;
        if (w->left == 0)
            return 1;
    } else if (++w->still >= w->still_max) {
        return -1;
    }
    if (step != 0 || back)
        w->held = step;
    return 0;
}

/* Busy-wait a minimum time a device's specification demands, and say whether
 * it was measured: 0 when at least `us` microseconds passed on a hardware
 * counter (or `us` is 0), -1 when that could not be shown (the counter stopped, or at once when there is none).
 * A caller that gets -1 does not treat the device as having had its time.
 * Touches no device and works with interrupts off. */
int timer_stall_us(uint32_t us);

/* What a counter proves to have passed since the last call, in nanoseconds;
 * the first call only notes where it stands. */
typedef struct timer_step {
    uint64_t last;
    uint32_t cpu;
    int      primed;
    int      revoked;   /* the kernel no longer believes this counter */
    uint32_t behind;    /* PM timer: reads in a row that stood behind `last` */
    int      back;      /* this read says nothing for the step before it: behind, or another CPU's */
} timer_step_t;
typedef uint64_t (*timer_step_fn)(timer_step_t *s);

/* The wait itself, on a given counter that is dead once `dead_reads` reads in
 * a row have proved nothing, and the step of a TSC that reads `tsc`
 * on `cpu` (exposed for their tests). */
int timer_stall_on(timer_step_fn step_ns, uint32_t us, uint32_t dead_reads);
/* A sleep with interrupts off: 1 when it lasted its time, 0 when it ended by its reads, -1 when the
 * counter was refused during it (exposed for its test). */
int sleep_poll_on(timer_step_fn step_ns, uint32_t ms, uint32_t reads_per_ms);
/* By one of SLEEP_POLL_*, and by the one that `pick` names until none is refused on the way. */
int sleep_poll_by(int counter, uint32_t ms);
void sleep_poll_across(int (*pick)(void), int (*by)(int counter, uint32_t ms), uint32_t ms);
/* The wait by one source; -1 for one that is refused (exposed for its test). */
int timer_stall_by(uint32_t src, uint32_t us);
/* The wait by the current source, again in full if that changes during it
 * (exposed for its test). */
int timer_stall_across(uint32_t (*source)(void), int (*by)(uint32_t src, uint32_t us), uint32_t us);
uint64_t timer_ns_step(timer_step_t *s, uint64_t now);     /* of a counter read in ns */
uint64_t timer_tsc_step(timer_step_t *s, uint32_t cpu, uint64_t tsc, uint64_t hz);
/* The step of a PM timer that reads `raw` (exposed for its test). One that
 * stands behind for this many reads in a row goes on from there. */
#define TIMER_PM_BEHIND_READS    64u
uint64_t timer_pm_step(timer_step_t *s, uint32_t raw, uint32_t mask);

/* Program a PIT, and let its interrupt in by tick() only when it counts: a
 * refused one that wakes up later must not be a second tick. */
int timer_pit_start(void (*program)(void), uint32_t (*read)(void), void (*tick)(void));

/* Reads in a row that prove nothing and so mean the counter has stopped. A
 * running one moves on every read or nearly so: the slowest, the PM timer,
 * counts every 280 ns and its sample is three port reads. That sample is also
 * the dearest, up to 1.5 us, and so sets what finding a dead counter costs. */
#define TIMER_STALL_DEAD_READS   1024u
#define TIMER_STALL_DEAD_MAX_NS  (TIMER_STALL_DEAD_READS * 1500ull)

/* Return the monotonic tick counter from the active timer backend.
 * Safe to call before g_system_timer is set (returns 0). */
uint64_t system_get_ticks(void);

/* Nanoseconds per second -- named for accounting math (avoid the bare literal). */
#define NSEC_PER_SEC    1000000000ULL

/* Return the current timer tick frequency in Hz.
 * Safe to call before g_system_timer is set (returns 0). */
uint32_t system_get_freq(void);

/* Return seconds elapsed since boot (ticks / freq).
 * Safe to call before g_system_timer is set (returns 0). */
uint64_t uptime(void);

/* Return nanoseconds elapsed since boot via the active timer's read_ns().
 * Falls back to ticks * (1000000000 / freq) if read_ns is not available. */
uint64_t uptime_ns(void);

/* ---- Timer tick callback (ISR-context) ----
 * One global callback invoked from the active timer ISR at configurable
 * frequency.  Used for animation (spinner), heartbeat LED, etc.
 * The callback runs in interrupt context -- keep it short, no sleeping. */

/* Register a periodic callback called every `every_n_ticks` timer ticks.
 * At 100 Hz timer, every_n_ticks=10 gives ~10 fps.
 * SINGLETON slot: a second registration silently replaces the first.
 * every_n_ticks == 0 is guarded -- the callback never fires.
 * BSP-ONLY writer: the tick ISR fires only on the BSP, and register/
 * unregister exclude it by disabling interrupts on the writer CPU --
 * which only works when the writer IS the BSP. AP callers are refused
 * with a klog warning and the slot is left unchanged. Safe to call with
 * interrupts enabled: fn is retracted, divisor/counter written, then fn
 * published with release ordering; the ISR snapshots with acquire. */
void timer_register_tick_callback(void (*fn)(void), uint32_t every_n_ticks);

/* Unregister the tick callback. BSP-only (see register). Retracts fn
 * before clearing the divisor, so a concurrent ISR fire either runs the
 * old callback or none. */
void timer_unregister_tick_callback(void);

/* Multi-subscriber tick callbacks, independent of the singleton above (so the
 * boot-splash spinner on the singleton slot and other periodic consumers can
 * coexist). Up to a small fixed cap; each fn fires every_n_ticks. Same BSP-only
 * writer + release/acquire ISR-snapshot discipline as the singleton. Re-adding
 * the same fn updates its cadence. Returns 0 on success, -1 on AP / full / bad
 * args. timer_remove is a no-op if fn is not subscribed. */
int  timer_add_tick_subscriber(void (*fn)(void), uint32_t every_n_ticks);
/* Returns 0 if fn was removed (or was not subscribed), -1 if refused on an AP.
 * Callers MUST check this before freeing subscriber-owned state: on an AP
 * refusal the slot stays armed and the BSP ISR can still invoke fn. */
int  timer_remove_tick_subscriber(void (*fn)(void));

/* Called from PIT/LAPIC ISR to fire the registered callback at the
 * configured frequency.  Not for external use. */
void timer_tick_callback_fire(void);

/* ---- One-shot timer event (tickless-idle enabler) ----
 * Arm a single timer event at an absolute mono_ns() deadline. Past
 * deadlines fire as soon as possible. Returns 0 on success, -1 when the
 * active backend has no one-shot support (PIT) or no usable conversion.
 * MECHANISM ONLY: arming temporarily replaces the periodic tick; the
 * timer ISR auto-restores periodic mode when the one-shot fires, so the
 * scheduler heartbeat can never silently stop.
 * CANCELLATION CONTRACT: a UEFI runtime call concurrent with an armed
 * one-shot may CANCEL it (resume forces periodic instead of risking a
 * deadline lost while masked) -- callers must tolerate a periodic tick
 * arriving instead of their event and re-arm. The tickless-idle
 * governor re-arms on every idle entry, which satisfies this naturally. */
int timer_arm_oneshot(uint64_t deadline_mono_ns);

/* Pure delegation core for timer_arm_oneshot (unit-testable with a fake
 * driver): -1 on NULL driver / no one-shot hook, else the backend's
 * return value, deadline forwarded unmodified. */
int timer_arm_oneshot_on(timer_driver_t *drv, uint64_t deadline_mono_ns);

/* ---- Backend-aware tick quiesce (UEFI runtime-call safety) ----
 * Mask the ACTIVE timer backend's tick delivery (LAPIC LVT timer, or the
 * PIT's routed IOAPIC GSI / PIC line) so firmware that re-enables
 * interrupts internally (SMI) cannot take a tick in firmware context.
 * SINGLE-USER and non-reentrant: serialized by the UEFI RT mutex; not
 * for general use. resume() restores the exact pre-quiesce state. */
void timer_hal_quiesce(void);
void timer_hal_resume(void);

/* Serialized tick-rate change (KeSetTimerResolution path): banks the
 * mono_clock tick epoch and reprograms the LAPIC rate as ONE mode
 * transition. Returns 0 on success, -1 when refused (PIT backend has a
 * fixed rate; AP callers are refused -- the heartbeat is BSP-only). */
int timer_set_tick_hz(uint32_t new_hz);

/* ---- UTS initialization ---- */

/* Initialize the Unified Timer Subsystem.
 * Detects platform, selects timer backend (PIT for TCG, LAPIC for all else),
 * calibrates the LAPIC timer via 3-tier waterfall, and assigns g_system_timer.
 * Must be called AFTER lapic_init()/ioapic_init() and BEFORE boot_splash_init(). */
void timer_hal_init(void);

/* 1 when a hardware counter moves within COUNTER_STILL_READS reads. The slowest,
 * the PM timer, moves in every read; firmware can still name one that is off. */
#define COUNTER_STILL_READS 1000u
int counter_advances(uint32_t (*read)(void));
