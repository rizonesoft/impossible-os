/* ============================================================================
 * hpet.h -- HPET main counter driver
 *
 * Provides access to the HPET 64-bit main counter for monotonic time.
 * Timer comparators are NOT handled here -- those belong in the scheduler
 * timer TODO. This driver covers only the free-running counter.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/boot_info.h"

/* Initialize HPET: map MMIO, read capabilities, enable counter. Phase 1, once,
 * after acpi_init(). Returns 0 on success, -1 if HPET is absent or its counter
 * does not work. */
int hpet_init(void);

/* Stop the HPET at `regs` and take every interrupt from it. Firmware may leave
 * legacy routing on, and the PIT then has no IRQ 0. */
void hpet_counter_only(volatile uint8_t *regs);

/* The same for a page that may be no HPET, which is then left as it is.
 * Returns the period in femtoseconds, 0 when there is no valid one. */
uint32_t hpet_take(volatile uint8_t *regs);

/* 1 when the page at `phys` overlaps memory in the boot memory map. */
int hpet_addr_in_ram(uint64_t phys, const struct boot_mmap_entry *map, uint32_t count);

/* 1 when the first register read is that of an HPET. */
int hpet_id_valid(uint32_t id);

/* Returns 1 if HPET was successfully initialized. */
int hpet_available(void);

/* Returns HPET frequency in Hz (0 if not available). */
uint64_t hpet_frequency_hz(void);

/* The bits the hardware counter has: 32 or 64. */
uint64_t hpet_counter_mask(void);

/* Read the HPET main counter value (64-bit, monotonically increasing). A 32-bit
 * counter wraps in 43 s at 100 MHz; its wraps are counted as long as
 * something reads it every 3/4 of one: the timer tick does, through the clock
 * when that is the HPET and through hpet_sync() when it is not. */
uint64_t hpet_read_counter(void);
void hpet_sync(void);

/* What the counter of the HPET at `regs` holds now, 0 for the machine's own, which must be
 * available: for a caller that asks whether the device runs. One set back runs, while the
 * count above stands until it is where it was. */
uint64_t hpet_device_count(void *regs);

/* The first count at or after `last` whose low 32 bits are `raw`, or `last` where `raw`
 * is up to 1/8 of a wrap behind it: a counter that went back tells no time. */
uint64_t hpet_extend(uint64_t last, uint32_t raw);

/* The count of a 32-bit counter read by `raw`, going on from `*epoch`. It is written back
 * once `*epoch` is 1/256 of a wrap old, or always for `publish`. */
uint64_t hpet_count_from(uint64_t *epoch, uint32_t (*raw)(void), int publish);

/* Convert HPET counter value to nanoseconds. */
uint64_t hpet_ns(void);
