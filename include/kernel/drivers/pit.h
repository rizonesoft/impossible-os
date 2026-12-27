/* ============================================================================
 * pit.h -- Programmable Interval Timer (8253/8254) driver
 *
 * Programs PIT channel 0 to fire IRQ 0 at ~100 Hz for system timekeeping.
 *
 * NOTE: For sleep_ms(), uptime(), and system_get_ticks(), use
 *       #include "kernel/timer.h" -- the unified timer HAL.
 *       This header is for PIT-specific internals only.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* Forward declaration -- full definition in timer.h */
struct timer_driver;
typedef struct timer_driver timer_driver_t;

/* PIT frequency constants */
#define PIT_BASE_FREQ   1193182     /* PIT oscillator frequency (Hz) */
#define PIT_TARGET_FREQ 100         /* Target tick rate (Hz) */

/* Initialize PIT channel 0 at the target frequency */
void pit_init(void);

/* The counter alone, without its interrupt. */
void pit_program(void);

/* The count of channel 0. It is for a PIT that no tick needs yet. */
uint32_t pit_read_count(void);

/* Returns 1 when the platform declares a legacy 8254 PIT: no ACPI at all
 * (legacy PC assumed), or PCAT_COMPAT=1 and not hardware-reduced.
 * Touching ports 0x40-0x43 when this returns 0 reads garbage. */
int pit_present(void);

/* Increment the tick counter and fire the UTS tick callback (outside
 * pit_lock). Called from pit_irq_handler, which then runs the same
 * post-tick sequence as the LAPIC timer handler. */
void pit_tick_increment(void);

/* Set the actual timer frequency (used when LAPIC timer replaces PIT). */
void pit_set_freq(uint32_t hz);

/* Stop the PIT hardware (channel 0). Called after LAPIC timer takes over.
 * Leaves the tick counter and sleep_ms/uptime infrastructure intact. */
void pit_stop(void);

/* Get current tick count (increments at PIT_TARGET_FREQ Hz) */
uint64_t pit_get_ticks(void);

/* Get current PIT tick frequency in Hz */
uint32_t pit_get_freq(void);

/* Ticks a pit sleep of `ms` waits at `freq` Hz: the ceiling, at least one. */
uint64_t pit_sleep_ticks(uint32_t ms, uint32_t freq);

/* PIT driver vtable for timer HAL selection */
extern timer_driver_t pit_driver;
