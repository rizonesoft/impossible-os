/* ============================================================================
 * boot_timing.h -- Boot performance timeline
 *
 * Parses the boot timing data passed from the bootloader (TSC timestamps
 * + FPDT firmware data) and provides human-readable boot phase durations.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* Initialize boot timing -- parse boot_info.timing and log a summary. */
void boot_timing_init(void);

/* Returns TSC frequency in Hz (0 = unknown). */
uint64_t boot_timing_tsc_freq(void);

/* ---- Boot step timeline -------------------------------------------------- */

#define BOOT_TIMING_MAX_STEPS 64

/* Record a named boot step with its raw TSC timestamp and POST code.
 * Safe to call before boot_timing_init() -- captures TSC immediately.
 * phase: 0–3; step: short ASCII label; postcode: POSTCODE_* constant. */
void boot_timing_record_step(uint8_t phase, const char *step, uint16_t postcode);

/* Print all recorded step timings relative to the first step.
 * Call after boot_timing_init() so TSC frequency is calibrated. */
uint32_t boot_timing_print_steps(void);

/* Write the boot step timing report. Path resolution (codified at
 * src/kernel/boot_timing.c:188-207): primary is `X:\Perf\boot-profile
 * .log` when the BlackBox partition is mounted (klog_using_blackbox);
 * fallback is `C:\Impossible\System\Logs\boot-profile.log` if BlackBox
 * is unavailable. */
uint32_t boot_timing_write_report(void);

/* Write POST code history to X:\Diag\postcode.log (or C:\ fallback). */
uint32_t boot_postcode_write_log(void);

/* Step entry for debug bar rendering */
typedef struct {
    uint8_t     phase;
    uint16_t    postcode;
    const char *step;
} boot_timing_step_t;           /* its time comes from boot_perf_times() alone */

/* Get the recorded step array. Returns count. */
uint32_t boot_timing_get_steps(const boot_timing_step_t **out);

/* The TSC at the first step, 0 before there is one. */
uint64_t boot_timing_first_tsc(void);

/* ---- FPDT + TSC normalization (firmware + bootloader unified timeline) ---- */

/* Returns 1 when the FPDT firmware-performance record is unreliable for
 * timeline use: not present, all zero, non-monotonic, or implausibly large.
 * Consumers either skip FPDT entries or stamp them `unreliable: true`. */
int boot_timing_fpdt_unreliable(void);

/* Pure variant for synthetic testing. `available=0` always returns 1.
 * Same monotonicity/zero/sanity rules as boot_timing_fpdt_unreliable(),
 * but takes the 5 FBPT phase nanosecond fields as explicit arguments. */
int boot_timing_fpdt_unreliable_eval(int available,
                                     uint64_t reset_end,
                                     uint64_t os_loader_load_start,
                                     uint64_t os_loader_start_start,
                                     uint64_t exit_bs_entry,
                                     uint64_t exit_bs_exit);

/* UEFI bootloader total wall time in ms (kernel_jump - bl_entry). Returns 0
 * if tsc_freq or bl_entry are unset. Single source of truth for both
 * boot_timing_init() log line and the VPD "UEFI Boot:" cell, so they
 * cannot drift. */
uint32_t boot_timing_uefi_total_ms(void);

/* The ms from one reading of the TSC to a later one. Every time that the boot reports is made here,
 * and lint Check 49 refuses a subtraction of its own in the files that report one. 0, and *ms is 0,
 * when there is none: the TSC was refused or has no rate, the later reading is behind the earlier
 * one (after a wrap as after a step back), or it does not fit. Take both readings first: the
 * refusal is asked for here. */
int boot_ms_between(uint64_t earlier, uint64_t later, uint32_t *ms);
/* The same at a rate of the caller, and for two times in ms. */
int boot_ms_at(uint64_t hz, uint64_t earlier, uint64_t later, uint32_t *ms);
int boot_ms_span(uint32_t earlier, uint32_t later, uint32_t *ms);
/* From the first boot step to a reading of the TSC; 0 before that step and when there is no time. */
uint32_t boot_ms_since_start(uint64_t now);

/* The times of the loader's stages: all of them, or 0 when one went back or is missing. */
struct boot_loader_times {
    uint32_t gop, config, kernel_load, exit_bs, total;
};
int boot_loader_times(struct boot_loader_times *t);

/* Anchor for unified timeline: ms-since-firmware-reset of the bootloader
 * `bl_entry` TSC sample. Returns 0 when FPDT is unreliable, in which case
 * callers fall back to ms-since-bl_entry as the timeline base. */
uint32_t boot_timing_bl_entry_ms_since_reset(void);

/* Normalized FPDT phase entry, ms-since-reset (or 0 when unreliable). */
typedef struct {
    const char *stage;          /* "fpdt:reset_end" etc. */
    uint32_t    start_ms;       /* ms since firmware reset */
    uint32_t    duration_ms;    /* delta to next FPDT phase, 0 for last */
    uint8_t     unreliable;     /* 1 = FPDT data not trustworthy */
} boot_timing_fpdt_entry_t;

/* Fill `out[]` (max `cap` entries) with the FPDT phase timeline in
 * monotonic order. Returns the number of entries written. Always emits
 * a fixed phase set so JSON consumers see consistent fields; entries are
 * stamped `unreliable=1` when boot_timing_fpdt_unreliable() is true. */
uint32_t boot_timing_get_fpdt_entries(boot_timing_fpdt_entry_t *out, uint32_t cap);

/* ---- Boot performance regression detection ------------------------------- */

#define BOOT_PERF_MAX_RECORDS  32
#define BOOT_PERF_NAME_LEN     16  /* truncated step name stored in NVRAM */
/* "PERG" -- bumped from "PERF" (0x50455246) on 2026-07-28 when the header grew
 * the config tag below. An old-format variable now fails the magic check and is
 * treated as "no previous boot", which costs exactly one boot without a
 * comparison and then self-heals. That is deliberately preferred to reading a
 * short record array through a longer struct. */
#define BOOT_PERF_MAGIC        0x47524550  /* "PERG" */
/* Absolute per-step regression threshold. A step that gains more than this many
 * milliseconds is reported even when it stays under the 200% ratio, so a slow
 * step with an already-large baseline is not invisible. */
#define BOOT_PERF_ABS_REGRESS_MS 500
/* Sanity ceiling for a per-step elapsed_ms (10 minutes). Applied identically on
 * save, compare, and read so a corrupt value cannot make
 * the NVRAM record non-round-trippable or overflow the regression math. */
#define BOOT_PERF_MS_SANITY_CAP 600000u

/* Per-step performance record stored in UEFI NVRAM across reboots.
 * Fixed-size so the NVRAM variable is a flat array with no pointers. */
typedef struct {
    char     name[BOOT_PERF_NAME_LEN];  /* step name (null-terminated) */
    uint32_t elapsed_ms;                /* duration from boot start */
    uint8_t  phase;                     /* boot phase 0-3 */
    uint8_t  _pad[3];                   /* alignment */
} boot_perf_record_t;

/* NVRAM variable header -- prefixed before the record array.
 *
 * CONFIG TAG (2026-07-28). A boot's step timings are only comparable to another
 * boot taken under the same machine configuration. Before this tag existed, a
 * baseline recorded under one accelerator was differenced against a boot under
 * another and every step looked ~3x slower -- a KVM-vs-WHPX comparison reported
 * as 30 kernel regressions. cpu_count and tsc_khz identify the configuration
 * cheaply and without new plumbing: tsc_khz differs across host CPUs and
 * accelerators, cpu_count across -smp settings, and both are already known here.
 * A mismatch on either means the comparison is declined, not warned about. */
typedef struct {
    uint32_t magic;                     /* BOOT_PERF_MAGIC */
    uint32_t count;                     /* number of records following */
    uint32_t cpu_count;                 /* smp_cpu_count() when saved */
    uint32_t tsc_khz;                   /* TSC frequency in kHz when saved */
} boot_perf_header_t;

/* Layer 1 of the 5-layer defense: this struct is serialized into a UEFI NVRAM
 * variable and read back by a LATER BOOT, possibly of a different kernel build,
 * so its layout is a cross-boot ABI contract. Pin the offsets and the total
 * size; adding a field without bumping BOOT_PERF_MAGIC would make an old
 * variable deserialize as garbage. */
_Static_assert(__builtin_offsetof(boot_perf_header_t, magic)     == 0,  "perf hdr magic offset");
_Static_assert(__builtin_offsetof(boot_perf_header_t, count)     == 4,  "perf hdr count offset");
_Static_assert(__builtin_offsetof(boot_perf_header_t, cpu_count) == 8,  "perf hdr cpu_count offset");
_Static_assert(__builtin_offsetof(boot_perf_header_t, tsc_khz)   == 12, "perf hdr tsc_khz offset");
_Static_assert(sizeof(boot_perf_header_t) == 16, "perf hdr size pinned (bump MAGIC if this changes)");
_Static_assert(sizeof(boot_perf_record_t) == 24, "perf record size pinned (bump MAGIC if this changes)");

/* Read previous boot perf from NVRAM into internal buffer.
 * Call early in boot (after uefi_runtime_init). */
void boot_perf_read_prev(void);

/* 1 when the steps of this boot were timed by a TSC that is still believed. Whoever replaces a
 * record that was saved asks once more right before the write, so only a refusal during the write
 * itself comes too late. */
int boot_perf_timed(void);

/* A step of this boot: when it was, in ms since the first, and how long until the next one (0 for
 * the last). */
typedef struct {
    uint32_t at_ms;
    uint32_t took_ms;
} boot_step_time_t;

/* The times of all steps, and their number. All or none: 0 and only zeros when the TSC was refused
 * by the time the last was made (`timed`, which is boot_perf_timed), or went back from one step to
 * the next. Every reader of a step's time takes it here, and those that report one return the
 * number of steps that they had, 0 for none. */
uint32_t boot_perf_times(boot_step_time_t t[BOOT_TIMING_MAX_STEPS], int (*timed)(void));

/* A line of the POST code log, of a step whose time is `time`, or NULL for none (exposed for its test). */
int boot_postcode_line(char *line, uint32_t size, const boot_step_time_t *time, const boot_timing_step_t *step);

#ifdef KERNEL_TESTS
/* One more step, whose TSC is `tsc`, until boot_timing_test_unstep(). 0 when there is no room. */
int boot_timing_test_step(uint64_t tsc);
void boot_timing_test_unstep(void);
/* The TSC of the last step. */
uint64_t boot_timing_test_last(void);
/* boot_perf_timed() says no from the given ask on, 1 for the next; 0 ends it. */
void boot_timing_test_refuse_from(uint32_t ask);
#endif

/* Compare current boot timings against previous and log regressions.
 * Call after boot_timing_print_steps() when all timings are finalized. */
uint32_t boot_perf_compare(void);

/* Write current boot timings to NVRAM for next-boot comparison.
 * Call once at end of Phase 3 (one NVRAM write per boot). */
uint32_t boot_perf_save(void);

/* Print all subsystem timings as a sorted table to serial. */
uint32_t boot_perf_dump(void);
