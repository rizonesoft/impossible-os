/* ============================================================================
 * lapic.h -- Local APIC driver (per-CPU interrupt controller)
 *
 * Each CPU has its own Local APIC for receiving interrupts. On x86-64, the
 * LAPIC is accessed via MMIO at a physical address discovered from the ACPI
 * MADT (default 0xFEE00000).
 *
 * The LAPIC replaces the legacy 8259 PIC for interrupt acknowledgement (EOI)
 * and adds support for inter-processor interrupts (IPI) needed by SMP.
 *
 * Key registers (offset from LAPIC base):
 *   0x020  LAPIC ID        -- identifies this CPU
 *   0x030  LAPIC Version   -- hardware version + max LVT entry
 *   0x080  Task Priority   -- interrupt priority threshold
 *   0x0B0  EOI             -- write 0 to acknowledge interrupt
 *   0x0F0  Spurious Vector -- enable LAPIC + set spurious interrupt vector
 *   0x300  ICR Low         -- Interrupt Command Register (IPI destination)
 *   0x310  ICR High        -- IPI target APIC ID
 *   0x320  LVT Timer       -- local timer configuration
 *   0x380  Timer Initial   -- timer countdown start value
 *   0x390  Timer Current   -- timer current countdown value
 *   0x3E0  Timer Divide    -- clock divider for timer
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/vectors.h"   /* central IDT/IPI vector registry + uniqueness asserts */

/* LAPIC register offsets */
#define LAPIC_REG_ID          0x020
#define LAPIC_REG_VERSION     0x030
#define LAPIC_REG_TPR         0x080  /* Task Priority Register */
#define LAPIC_REG_EOI         0x0B0  /* End of Interrupt */
#define LAPIC_REG_SVR         0x0F0  /* Spurious Vector Register */
#define LAPIC_REG_ESR         0x280  /* Error Status Register */
#define LAPIC_REG_ICR_LO      0x300  /* Interrupt Command Register (low) */
#define LAPIC_REG_ICR_HI      0x310  /* Interrupt Command Register (high) */
#define LAPIC_REG_LVT_TIMER   0x320  /* LVT Timer */
#define LAPIC_REG_LVT_LINT0   0x350  /* LVT LINT0 */
#define LAPIC_REG_LVT_LINT1   0x360  /* LVT LINT1 */
#define LAPIC_REG_LVT_ERROR   0x370  /* LVT Error */
#define LAPIC_REG_TIMER_ICR   0x380  /* Timer Initial Count */
#define LAPIC_REG_TIMER_CCR   0x390  /* Timer Current Count */
#define LAPIC_REG_TIMER_DCR   0x3E0  /* Timer Divide Configuration */

/* SVR flags */
#define LAPIC_SVR_ENABLE      0x100  /* bit 8: APIC Software Enable */
#define LAPIC_SPURIOUS_VECTOR 0xFF   /* spurious interrupt vector */

/* ICR delivery modes */
#define ICR_FIXED             0x00000000
#define ICR_INIT              0x00000500
#define ICR_STARTUP           0x00000600
#define ICR_NMI               0x00000400  /* delivery mode NMI (vector field ignored) */

/* ICR destination shorthand */
#define ICR_DEST_FIELD        0x00000000  /* use destination field */
#define ICR_DEST_SELF         0x00040000
#define ICR_DEST_ALL          0x00080000
#define ICR_DEST_ALL_BUT_SELF 0x000C0000

/* ICR level / trigger */
#define ICR_LEVEL_ASSERT      0x00004000
#define ICR_LEVEL_DEASSERT    0x00000000
#define ICR_TRIGGER_EDGE      0x00000000
#define ICR_TRIGGER_LEVEL     0x00008000

/* LVT timer modes */
#define LVT_TIMER_ONESHOT     0x00000000
#define LVT_TIMER_PERIODIC    0x00020000
#define LVT_TIMER_TSC_DEADLINE 0x00040000  /* mode bits 18:17 = 10b */
#define LVT_MASKED            0x00010000

/* Timer divider values (for DCR register) */
#define TIMER_DIV_1           0x0B
#define TIMER_DIV_16          0x03
#define TIMER_DIV_128         0x0A

/* IPI vectors (high end to avoid conflicts with hardware IRQs) */
#define IPI_VECTOR_RESCHEDULE     0xFD
#define IPI_VECTOR_TLB_SHOOTDOWN  0xFE
#define IPI_VECTOR_CR_VERIFY      VECTOR_IPI_CR_VERIFY  /* 0xFB; central guard (S10) */
#define IPI_VECTOR_RENDEZVOUS     VECTOR_IPI_RENDEZVOUS  /* 0xF9; stop-the-world (TODO-26 S26) */

/* ---- API ---- */

/* Initialize the BSP's Local APIC. Must be called after acpi_init(). */
void lapic_init(void);

/* Initialize an AP's Local APIC (called from ap_main). */
void lapic_init_ap(void);

/* Send End-of-Interrupt to the LAPIC. Replaces pic_send_eoi(). */
void lapic_eoi(void);

/* Read the current CPU's LAPIC ID */
uint32_t lapic_id(void);

/* Read a LAPIC register */
uint32_t lapic_read(uint32_t reg);

/* Write a LAPIC register */
void lapic_write(uint32_t reg, uint32_t val);

/* Send a fixed IPI to a specific CPU (by LAPIC ID) */
void lapic_send_ipi(uint8_t target_apic_id, uint8_t vector);
/* ISR-safe best-effort send (single delivery-status check, no spin). Returns 1
 * if sent, 0 if a prior IPI is still pending. */
int  lapic_send_ipi_nowait(uint8_t target_apic_id, uint8_t vector);

/* Send a fixed IPI to all CPUs except self */
void lapic_send_ipi_all_but_self(uint8_t vector);

/* Deliver an NMI to one CPU (by LAPIC ID). The target takes vector 2, which
 * no `cli` masks: today's only caller is the crash_test=4 double-panic
 * fixture, which makes a second CPU panic while the first one does. */
void lapic_send_nmi(uint8_t target_apic_id);

/* Send INIT IPI to target CPU (for AP bringup): -1, with nothing further sent,
 * when the local APIC was still busy with an earlier IPI once `wait` was over
 * (smp.h). 0 on success. */
struct smp_wait;
int lapic_send_init(uint8_t target_apic_id, struct smp_wait *wait);

/* Send Startup IPI (SIPI) to target CPU with startup vector page.
 * Returns and takes the wait as lapic_send_init does. */
int lapic_send_sipi(uint8_t target_apic_id, uint8_t vector_page, struct smp_wait *wait);

/* ---- LAPIC Timer ---- */

/* Dedicated vector for LAPIC timer -- single-sourced from the central
 * registry (vector 0x22 = 34, the IRQ 2 cascade slot that does not
 * exist on APIC systems; within the IDT-stub-covered 32-47 range).
 * The vectors.h uniqueness asserts protect THIS value because it is
 * the same symbol, not a drifting duplicate. */
#define LAPIC_TIMER_VECTOR    VECTOR_LAPIC_TIMER

/* Calibrate the LAPIC timer via a 3-tier waterfall:
 *   Tier 1: MSR/CPUID (instant, no PIT) -- Hyper-V MSR, VMware/KVM
 *           CPUID 0x40000010, Intel CPUID 0x15 core-crystal rate
 *   Tier 2: HPET / ACPI PM Timer measurement (five 3 ms readings, no PIT)
 *   Tier 3: PIT channel 2 (five 3 ms readings, only if PCAT_COMPAT && !HW_REDUCED)
 * Every tier's value passes a plausibility range check before success.
 * On total failure ticks_per_ms stays 0 and the timer HAL halts or
 * falls back to the PIT -- no guessed frequency ever drives the tick. */
void lapic_timer_calibrate(void);

/* The last resort of a machine that would halt for want of a tick: measure
 * against the TSC, at the rate the loader gave it. Returns 1 with a rate. A
 * loader that had no PM timer took its rate from UEFI Stall, which may run
 * long, so the tick may run slow by as much. */
int lapic_timer_calibrate_tsc(void);

/* What a LAPIC rate is measured with. `restart` starts the LAPIC timer from
 * 0xFFFFFFFF, 0 = it could not. `count` reads it counting down, and `ref` reads
 * a counter that counts up at `ref_hz` within `ref_mask`. `cycles` are those of
 * the TSC since the restart; its rate need not be known, and it is null where the
 * reference is the TSC, which does not wrap. `wrapped` is for a
 * reference too short for the TSC to tell its wrap, which knows it itself. */
struct lapic_cal_source {
    int      (*restart)(void *ctx);
    uint32_t (*count)(void *ctx);
    uint64_t (*ref)(void *ctx);
    uint64_t (*cycles)(void *ctx);
    int      (*wrapped)(void *ctx);
    void      *ctx;
    uint64_t   ref_hz;
    uint64_t   ref_mask;
    int        dead;                        /* out: the reference stands still */
};

/* LAPIC timer counts per ms, 0 = no rate: the median of five readings, right
 * within 1% with any two of them wrong. A pause of the host only has a reading
 * taken again. */
uint32_t lapic_cal_rate(struct lapic_cal_source *src);

/* Fill in the real LAPIC timer beside the reference that `src` holds. Touches
 * no device. */
void lapic_cal_use_timer(struct lapic_cal_source *src, int ref_is_tsc);

/* The HPET as the reference; its `ctx` may name the registers of another. */
struct lapic_cal_source lapic_cal_hpet(void);

/* 1 once `status` of PIT channel 2 shows its count loaded, 0 when it never does. */
int lapic_cal_pit_loaded(uint8_t (*status)(void));

/* Let the PIC's interrupts through this CPU's LAPIC, for a machine whose IOAPIC
 * does not work: lapic_init() masked the pin they arrive on. */
void lapic_accept_pic(void);

/* Start the LAPIC timer in periodic mode at the given frequency (Hz)
 * on LAPIC_TIMER_VECTOR. Uses the calibrated frequency from
 * lapic_timer_calibrate(). */
void lapic_timer_init(uint32_t hz);

/* Reprogram the BSP heartbeat rate (KeSetTimerResolution path).
 * Returns 0 on success, -1 when refused (no LAPIC, uncalibrated, hz 0,
 * or AP caller -- the heartbeat is BSP-only). */
int lapic_timer_set_hz(uint32_t new_hz);

/* Pure one-shot conversion helpers (no hardware access; unit-testable).
 * Split multiply-divide avoids u64 overflow without 128-bit division. */
uint64_t lapic_oneshot_ns_to_tsc(uint64_t delta_ns, uint64_t freq_hz);
uint64_t lapic_oneshot_ns_to_ticks(uint64_t delta_ns, uint32_t ticks_per_ms);

/* Drop a one-shot that may have expired while the LVT was masked and
 * force periodic mode. Called by timer_hal_resume() after restoring the
 * pre-quiesce LVT -- the heartbeat must never stay silently stopped. */
void lapic_timer_resume_fixup(void);

/* Returns the calibrated LAPIC timer ticks per millisecond (0 if uncalibrated). */
uint32_t lapic_timer_ticks_per_ms(void);

/* Returns 1 when a real calibration tier measured the LAPIC frequency,
 * 0 when uncalibrated or running on the hardcoded estimate. */
int lapic_timer_calibrated(void);

/* Returns 1 if the LAPIC is available and initialized */
int lapic_available(void);

/* ---- UTS driver vtable ---- */

/* Forward declaration -- full definition in timer.h */
struct timer_driver;
typedef struct timer_driver timer_driver_t;

/* LAPIC timer driver for g_system_timer selection */
extern timer_driver_t lapic_driver;
