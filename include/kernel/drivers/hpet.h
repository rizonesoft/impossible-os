/* ============================================================================
 * hpet.h -- HPET main counter driver
 *
 * Provides access to the HPET 64-bit main counter for monotonic time.
 * Timer comparators are NOT handled here -- those belong in the scheduler
 * timer TODO. This driver covers only the free-running counter.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* Initialize HPET: map MMIO, read capabilities, enable counter.
 * Returns 0 on success, -1 if HPET is absent or non-functional. */
int hpet_init(void);

/* Returns 1 if HPET was successfully initialized. */
int hpet_available(void);

/* Returns HPET frequency in Hz (0 if not available). */
uint64_t hpet_frequency_hz(void);

/* Read the HPET main counter value (64-bit, monotonically increasing). A 32-bit
 * counter wraps in 43 s at 100 MHz; its wraps are counted as long as
 * something reads it every 255/256 of one: the timer tick does, through the clock
 * when that is the HPET and through hpet_sync() when it is not. */
uint64_t hpet_read_counter(void);
void hpet_sync(void);

/* The first count at or after `last` whose low 32 bits are `raw`. */
uint64_t hpet_extend(uint64_t last, uint32_t raw);

/* The count of a 32-bit counter read by `raw`, going on from `*epoch`. It is written back
 * once `*epoch` is 1/256 of a wrap old, or always for `publish`. */
uint64_t hpet_count_from(uint64_t *epoch, uint32_t (*raw)(void), int publish);

/* Convert HPET counter value to nanoseconds. */
uint64_t hpet_ns(void);
