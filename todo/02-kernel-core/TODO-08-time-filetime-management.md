---
schema_version: 1
id: time-filetime-management
domain: 02-kernel-core
status: active
title: "TODO-08 -- Time & FILETIME Management"
---

# TODO-08 -- Time & FILETIME Management

> **Validated:** 2026-06-26 | validate-todo-file clean (structure / IO table / XREF / test wiring)
> **Gap-audited:** 2026-06-26 | gap-audit + codex-gap-audit (4 HIGH); filed: §2 ACPI-PM/watchdog, §3 ordered-rdtsc + AP-TSC-sync, §12 KUSD QPC fields + ABI-collision, §17 NTP-QPC-independence, §14 RTC-wake XREF; §2/§3/§12 downgraded [x]->[/]

> **Goal:** Build the kernel time layer that all Win32 APIs, filesystems, logging, and the scheduler depend on. This means: a `FILETIME` type with correct epoch and 100 ns resolution; a monotonic nanosecond clock backed by invariant TSC or HPET; interrupt time and unbiased interrupt time APIs; a wall clock seeded from UEFI `GetTime()` (RTC fallback); precise sub-microsecond system time via TSC interpolation; `NtQuerySystemTime`/`NtSetSystemTime`; `QueryPerformanceCounter`; timer resolution management (`NtSetTimerResolution`); timezone/DST bias; filesystem timestamp encoders (FAT32 local-time / NTFS FILETIME); suspend/hibernate time bias tracking; and KUSER_SHARED_DATA time field updates. Without this, every `CreateFile` timestamp, every log entry, and every scheduler deadline is either zero or fabricated.

> [!IMPORTANT]
> **Current state:** `timer.c` provides `sleep_ms()`, `system_get_ticks()`, and `uptime()` in whole seconds. `boot_timing_tsc_freq()` gives the bootloader-measured TSC frequency. `uefi_get_time()` can return wall time with nanosecond precision and timezone data. `acpi_get_hpet_base()` returns the HPET MMIO base. `rtc_read()` gives CMOS date/time as a fallback. None of these are connected into a unified time service and there is no `FILETIME`, no wall clock, and no `QueryPerformanceCounter`.

## Inputs

- [`include/kernel/timer.h`](../../include/kernel/timer.h), [`src/kernel/timer.c`](../../src/kernel/timer.c)
- [`include/kernel/drivers/rtc.h`](../../include/kernel/drivers/rtc.h), [`src/kernel/drivers/rtc.c`](../../src/kernel/drivers/rtc.c)
- [`include/kernel/uefi_runtime.h`](../../include/kernel/uefi_runtime.h) -- `efi_time`, `uefi_get_time()`, `uefi_set_time()`
- [`include/kernel/boot_timing.h`](../../include/kernel/boot_timing.h) -- `boot_timing_tsc_freq()`
- [`include/kernel/acpi.h`](../../include/kernel/acpi.h) -- `acpi_get_hpet_base()`
- [`include/kernel/drivers/lapic.h`](../../include/kernel/drivers/lapic.h) -- calibrated ticks/ms
- [`include/kernel/cpuid.h`](../../include/kernel/cpuid.h) -- `CPU_FEATURE_RDTSCP`, invariant TSC detection
- [`src/kernel/fs/fat32/fat32_ops.c`](../../src/kernel/fs/fat32/fat32_ops.c) -- current FAT32 timestamp callsites
- [`src/kernel/fs/ntfs/ntfs_metadata.c`](../../src/kernel/fs/ntfs/ntfs_metadata.c) -- NTFS timestamp callsites
- → XREF: `TODO-14-registry-completion.md §1` -- registry `LastWriteTime` conversion from PIT ticks to FILETIME uses this file's FILETIME conversion math (§1)
- [`src/kernel/fs/ntfs/ntfs_data_write.c`](../../src/kernel/fs/ntfs/ntfs_data_write.c) -- NTFS data write timestamp callsites
- → XREF: `TODO-01-kernel-init-sequencing.md §4` -- time service init (`wall_clock_init()`) belongs in Phase 2 (§4) after UEFI runtime; NTP wall clock adjustment belongs in Phase 3 (§5); `wall_clock_init()` is not yet listed in §4's checklist -- add before implementing
- → XREF: `TODO-12-native-api-ssdt.md §5` -- SSDT registration; time syscalls (`NtQuerySystemTime`, `NtSetSystemTime`, `NtQueryPerformanceCounter`) in §9, timer resolution (`NtSetTimerResolution`, `NtQueryTimerResolution`) in §7
- → XREF: `TODO-07-irql-model-dpcs.md §7` -- Timer/APIC scheduling path (§7) drives monotonic tick accumulation via `KiDispatchDpc()`; `DISPATCH_LEVEL` clock interrupt is the tick source
- → XREF: `TODO-07-irql-model-dpcs.md §6` -- Timer-DPC association: KTIMER objects carry an optional KDPC pointer; when the timer fires, the DPC is auto-queued via `KeInsertQueueDpc`
- → XREF: `TODO-11-peb-teb-user-abi.md §11` -- KUSER_SHARED_DATA time fields (SystemTime, InterruptTime, QpcFrequency) are populated by §12 of this TODO; `kusd_update_time()` is called from the timer ISR
- → XREF: `TODO-26-power-management.md §3,§4` -- S3/S4 resume path calls `ke_suspend_bias_update()` (§14 of this TODO) to adjust `InterruptTimeBias` by the sleep duration
- → XREF: `TODO-12-native-api-ssdt.md §19` -- `NtSetTimerResolution` (SSDT 0x00F4) is implemented in §7 of this TODO

## Outcome

- `FILETIME` is a first-class kernel type: 100 ns intervals since `1601-01-01T00:00:00Z`.
- `KeQuerySystemTime()` returns UTC wall time as a `FILETIME` from anywhere in the kernel.
- `KeQuerySystemTimePrecise()` returns sub-microsecond UTC wall time via TSC interpolation.
- `NtQueryPerformanceCounter` returns a monotonic 64-bit counter backed by invariant TSC (HPET fallback, LAPIC last resort).
- `KeQueryInterruptTime()` / `KeQueryUnbiasedInterruptTime()` provide interrupt-time APIs matching the Windows contract (with and without suspend bias).
- Per-CPU TSC offset correction is applied on SMP so `RDTSC` reads are coherent across cores.
- The wall clock is seeded from UEFI `GetTime()` at boot, or CMOS RTC if UEFI time is unavailable.
- `NtQuerySystemTime`, `NtSetSystemTime`, `NtQueryPerformanceCounter`, `NtSetTimerResolution`, and `NtQueryTimerResolution` are implemented and registered in the SSDT.
- Timer resolution is controllable per-process (0.5–15.625 ms range), matching the Win11 behavior.
- The timer ISR updates `KUSER_SHARED_DATA` time fields (SystemTime, InterruptTime, TickCount) so user-mode reads need no syscall.
- FAT32 writes use the correctly computed DOS date/time in local time.
- NTFS writes use the correctly computed FILETIME in UTC.
- Timezone bias and DST adjustment are configurable and applied by `GetLocalTime()` and FAT32.
- Suspend/hibernate time bias is tracked so `InterruptTime` remains correct across S3/S4 transitions.
- NTP adjustment hooks exist so a future network time client can correct the wall clock and frequency.
- Leap seconds are explicitly not counted in FILETIME (matching Windows behavior), with a documented policy.

## Implementation Order

| ⭐  | Order | Deliverable                                                                          | Depends On          | Status |
| --- | :---: | ------------------------------------------------------------------------------------ | ------------------- | :----: |
| 💎  |   1   | `FILETIME` type, epoch constants, and conversion math                                | --                  |  [x]   |
| 💎  |   2   | Monotonic nanosecond clock source selection                                          | §1                  |  [x]   |
| 💎  |   3   | Invariant TSC detection and per-CPU offset calibration                               | §2                  |  [/]   |
| 💎  |   4   | HPET standalone driver                                                               | --                  |  [x]   |
| 💎  |   5   | Wall clock init from UEFI GetTime / RTC                                              | §1, §2              |  [x]   |
| 💎  |   6   | Kernel time service (`KeQuerySystemTime`, `KeSetSystemTime`)                         | §5                  |  [x]   |
| 💎  |   7   | Interrupt time and unbiased interrupt time APIs                                      | §2, §6              |  [x]   |
| 💎  |   8   | Timer resolution management (`NtSetTimerResolution`)                                 | §6, TODO-12 §5      |  [x]   |
| 💎  |   9   | `NtQuerySystemTime` / `NtSetSystemTime` / `NtQueryPerformanceCounter`                | §6, TODO-12 §5      |  [x]   |
| 💎  |  10   | Precise system time (`KeQuerySystemTimePrecise`)                                     | §6, §2              |  [x]   |
| 💎  |  11   | Timezone bias and DST management                                                     | §6                  |  [x]   |
| 💎  |  12   | KUSER_SHARED_DATA time field updates from timer ISR                                  | §6, §7, TODO-11 §11 |  [/]   |
| 💎  |  13   | Filesystem timestamp encoding (FAT32 + NTFS)                                         | §6, §11             |  [x]   |
| 💎  |  14   | Suspend/hibernate time bias tracking                                                 | §7, TODO-26 §3,§4   |  [/]   |
| 💎  |  15   | Leap second policy                                                                   | §1                  |  [x]   |
| ⭐  |  16   | Coarse time fast path (lock-free cached time)                                        | §6                  |  [x]   |
| ⭐  |  17   | NTP clock adjustment hooks                                                           | §6                  |  [/]   |
| 💎  |  18   | Clocksource quality watchdog (drift demotion)                                        | §2, §3              |  [ ]   |
| 💎  |  19   | NTP continuous wall-time discipline                                                  | §17, §18            |  [x]   |
| 💎  |  20   | CMOS RTC time basis: UTC or local (RealTimeIsUniversal)                              | §5, §11             |  [ ]   |
| 💎  |  21   | CMOS RTC read: coherent, validated, century-safe wall-clock seed                     | §5                  |  [ ]   |
| 💎  |  22   | Every processor starts when the loader measured no TSC rate                          | §2                  |  [x]   |
| ⭐  |  23   | Accurate timer calibration: the LAPIC timer, measured over the time that passed      | §2, §4, §22         |  [x]   |
| 💎  |  24   | Review follow-up: Every Processor Starts -- 2 left when its review chain stopped     | §22                 |  [x]   |
| ⭐  |  25   | Accurate timer calibration: one TSC rate from two boot snapshots                     | §23                 |  [ ]   |
| ⭐  |  26   | Review follow-up: Accurate Timer Calibration -- 3 left when its review chain stopped | §23                 |  [ ]   |

> 💎 = parity -- Windows NT and Linux both provide these capabilities.
> ⭐ = exclusive -- coarse time gives O(1) cached reads for hot-path callers without reading hardware; NTP hook API is a first-class kernel-level adjustment interface, not a userspace-only workaround.

---

## 1. `FILETIME` Type, Epoch Constants, and Conversion Math
- [x] Created `include/kernel/nt/filetime.h` with `typedef uint64_t FILETIME`, epoch constants, tick constants, `FILETIME_NOW_PLACEHOLDER`
- [x] Inline helpers: `filetime_from_unix_seconds()`, `filetime_to_unix_seconds()`, `filetime_days_from_date()`, `filetime_to_dos_datetime()`, `filetime_from_dos_datetime()`
- [x] Non-inline (in `src/kernel/nt/filetime.c`): `filetime_from_rtc()`, `filetime_from_efi_time()` -- need full struct definitions
- [x] `FILETIME_NOW_PLACEHOLDER = 0` sentinel defined
- [x] 7 unit tests: epoch offset, round-trip, DOS date round-trip, ticks/sec constants, pre-epoch guard, DOS low clamp, days year guard
- [x] Commit: `"kernel: nt -- FILETIME type, epoch constants, and conversion math"`

> **Verified:** 2026-04-14 -- `include/kernel/nt/filetime.h` and `src/kernel/nt/filetime.c` confirmed at HEAD; all 7 unit tests registered in `test_nt_types.c` under `TEST_CAT_ABI`; build clean (`=== BUILD OK ===`). Epoch constants verified: 11644473600 s = 134,774 days x 86400. DOS encode/decode round-trips correctly. `filetime_to_string` used in klog_disk.c and wer.c. No dead exports.
> **Quality reviewed:** 2026-04-14 -- Two Codex dispatches (adversarial + dead-code/consistency/perf). Four findings fixed: (1) `filetime_to_unix_seconds` pre-Unix-epoch unsigned underflow -- guard added (`ft < FILETIME_EPOCH_OFFSET_100NS` returns 0); (2) `filetime_to_dos_datetime` negative `local_ticks` wrapping -- saturation to DOS min on `local_ticks <= 0`; (3) `filetime_days_from_date_fn` year < 1601 wraps `uint64_t y = year - 1601` -- guard added; (4) DOS clamp was year-only, leaving month/day/time from wrong year -- full tuple saturation on year bounds. Accepted LOW: NULL deref on ptr args (kernel-internal callers hold non-NULL by invariant); `filetime_from_unix_seconds` overflow for unix_sec >= 1.8e12 (year 60,000+, no actionable risk). No dead code. No perf concerns (calendar loop ~425 iterations, negligible vs FAT32 I/O). **Test gap:** `filetime_from_rtc`, `filetime_from_efi_time`, `filetime_to_string` not exercised in unit tests -- covered by full `test_time.c` in Unit Tests section.

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi), 7 FILETIME suites, 0 failures expected

---

## 2. Monotonic Nanosecond Clock Source Selection
Select the best monotonic source available: invariant TSC → HPET → ACPI PMTMR → LAPIC counter.

- [x] Created `include/kernel/time/mono_clock.h` + `src/kernel/time/mono_clock.c`: `mono_ns()`, `mono_filetime_units()`, `mono_clock_source_name()`, `mono_clock_source_id()`
- [x] Selection: invariant TSC (CPU_FEATURE_TSC_INV + boot_timing_tsc_freq) -> LAPIC fallback (system_get_ticks). HPET stub ready for §4.
- [x] Scale factor: num/den pair for integer multiply without hot-path division; overflow-safe split for TSC
- [x] Logs selected source: `"Monotonic clock: TSC (N MHz, invariant)"` or `"LAPIC (N ticks/ms)"`
- [x] Commit: `"kernel: time -- monotonic nanosecond clock source selection"`
- [x] ACPI PM timer (PMTMR) clocksource before LAPIC (gap-audit): `MONO_SRC_PMTMR` priority-3 (3.579545 MHz) in `mono_clock_init`; LAPIC is a per-CPU interrupt counter, not a standalone counter (watchdog split to §18).
- [x] Wrap-safe 64-bit PMTMR epoch (design review [H]): seqlock `s_pmtmr_epoch_ns`/`last_raw` advanced from the BSP timer ISR every 8 ticks (far under the ~4.7 s 24-bit wrap); `mono_ns()` is a lock-free seqlock reader via `mono_pmtmr_delta_ns()`.
- [x] Monotonicity guards (adversarial [H]x2 + [M]): `mono_ns()` clamps through a global atomic floor (`pmtmr_mono_floor`) so a glitch/missed-wrap never steps backward; `mono_clock_init` seeds the epoch + RELEASE-publishes `s_source` last.
- [x] Centralize glitch + cheap hot path: median-of-3 `acpi_pmtimer_read_value()` (precise `mono_ns`/csprng/advance); the `read_ns`/`uptime_ns` path uses cached `mono_ns_coarse()` (no port I/O); `lapic.c` cal-loop refactor rejected.

**Test checkpoint:** Unit (`TEST_CAT_SCHED` in `test_time.c`): `mono_pmtmr_delta_ns` converts 3 579 545 counts to 1 s, extends across the 24-bit wrap (1 tick ~279 ns) and half-range ~2.34 s; `mono_lapic_ticks_to_ns` scaling. Runtime (WHPX / bare metal serial): on a no-TSC/no-HPET platform the boot log shows `"Monotonic clock: PMTMR (3.579545 MHz, 24-bit)"`, `mono_ns()` advances monotonically, and `sys_yield` stays under budget. Verify on QEMU TCG, WHPX, VirtualBox, bare metal.

> **Test runner:** `scripts\debug\kernel\run-sched-tests.bat` (SUITE=sched) | 3 time suites + sched, 0 failures (208 kernel + 16 user PASS, TCG)
> **Notes:**
> - Shipped: `MONO_SRC_PMTMR` in `mono_clock.{c,h}` (TSC>HPET>PMTMR>LAPIC), a seqlock 64-bit PMTMR epoch (`mono_pmtmr_delta_ns` wrap-extend) advanced from the BSP timer ISR, plus `acpi_pmtimer_read_raw()` + median-of-3 `acpi_pmtimer_read_value()`.
> - How it runs: `mono_clock_init` picks PMTMR when no invariant TSC + no HPET; the LAPIC/PIT timer ISR calls `mono_clock_pmtmr_advance()` (no-op unless PMTMR active); `mono_ns()` reads epoch + a single live sample lock-free.
> - Downstream: the `read_ns`/`uptime_ns` hot path uses cached `mono_ns_coarse()` (`sys_yield` 25k cycles); precise `mono_ns()` is median + monotonic-floor. Codex design (4) + adversarial (3 monotonicity) adoptions in the commit.
> - Canonical: `src/kernel/time/mono_clock.c`.
> - Scope boundary: §2 owns source selection + the PMTMR clocksource; the drift watchdog is §18; ordered-`rdtsc` / AP-TSC-sync is §3.
> **Verified:** 2026-06-27 | commit `54345492` | 8/8 items | build OK | 208 kernel + 16 user PASS | smoke PASS (TCG 2.6s)
> **Accepted:** [H] a multi-second tick quiesce can lose 24-bit PMTMR wraps (the monotonic floor blocks backward steps meanwhile) -> XREF: 02-kernel-core/TODO-08-time-filetime-management.md §18 (item: "PMTMR epoch refresh across tick quiesce" at line 543)
> **Quality reviewed:** 2026-06-27 | Codex 4x (adversarial, consistency, perf, re-adversarial) | 2H+2M fixed, 1H accepted (per-tick PMTMR-read deferral resolved in §16: read retained, amortized) | scope: kernel-code-quality

---

## 3. Invariant TSC Detection and Per-CPU Offset Calibration
On systems with invariant TSC (`CPUID 0x80000007 EDX[8]`), the TSC ticks at a constant rate regardless of C-states or frequency scaling, and is synchronized by the firmware across all cores at reset. Verify this and apply correction offsets where needed.

- [x] Invariant TSC detected via `CPU_FEATURE_TSC_INV` (already in cpuid.c); `mono_clock_init()` uses it for source selection
- [x] CPUID 0x15 TSC/crystal cross-check: `mono_clock_crosscheck_tsc()` compares CPUID value with `boot_timing_tsc_freq()`; logs OK or warns if >1% mismatch
- [x] Per-CPU `tsc_offset` field added to `per_cpu_data` struct; `mono_ns()` and `rdtsc_ns()` apply offset on AP cores
- [x] Per-AP TSC sync via IPI: deferred -- modern firmware synchronizes invariant TSC at reset; offset starts at 0; IPI sync will be added if real hardware shows drift
- [x] Fallback: if invariant TSC absent, falls through to LAPIC in `mono_clock_init()` with log warning
- [x] `rdtsc_ns()`: fast TSC read with per-CPU offset + overflow-safe scale conversion
> [!NOTE]
> **Design review (adopted, pre-code).** (1) Ordered read: a single `rdtsc_ordered()` helper -- `RDTSCP` gated on `CPU_FEATURE_RDTSCP` (capture/clobber ECX TSC_AUX), else `LFENCE;RDTSC` -- used by `rdtsc_ns()` AND the `mono_ns()` TSC branch. (2) AP sync: a BSP/AP rendezvous BEFORE the AP publishes `is_online` (shared per-AP state, bounded ping-pong samples, tolerance from round-trip latency, NO AP-side serial/logging, timeout; demotion completes before the AP services interrupts). (3) Demotion + migration: an atomic clocksource descriptor (source+scale+epoch+generation, release-published, seeded from the current mono value) PLUS generalizing §2's `pmtmr_mono_floor` into a MONO-WIDE atomic floor over TSC/HPET/PMTMR/LAPIC/coarse so demote + migration never step backward -- this machinery is SHARED with the §18 watchdog demotion. S3 resume re-verify is BLOCKED on power-management.

- [x] Ordered TSC read: `rdtsc_ordered()` -- `RDTSCP` gated on `cpu_feature_global_mask()` (the all-online intersection, NOT `cpu_has()`, so a feature-skewed AP cannot #UD), else `LFENCE;RDTSC` -- used by `rdtsc_ns()` + the `mono_ns()` TSC branch.
- [/] AP TSC sync + warp detection (PARKED, design review [H]): BSP/AP rendezvous before `is_online` -- bounded ping-pong, latency tolerance, no AP logging, timeout (Linux `tsc_sync.c` parity).
  - Blocker: needs a synchronisation point in AP bringup before `is_online` is published, which the shared-trampoline handoff does not currently provide -> XREF: `01-boot-platform/TODO-09 §10` (item: "AP_DATA consume-ack handshake"). The atomic-descriptor + mono-wide-floor half of this section's own deferral already shipped in §18; only the rendezvous remains.
- [x] Atomic demote-on-warp + mono-wide floor (design review [H], shipped in §18): immutable per-source `mono_desc` table + atomic `s_active_src` index + mono-wide `mono_floor()` so demote/migration never step backward.
- [/] Resume monotonicity (PARKED) -- blocked on the power-management S3 resume path; reuses this section's sync/demote machinery. -> XREF: 02-kernel-core/TODO-26-power-management.md §3 (item: "`pm_s3_wakeup_entry`")
- [x] Commit: `"kernel: time -- invariant TSC detection and per-CPU offset calibration"`

**Test checkpoint:** Unit: existing `test_time.c` mono/PMTMR suites still pass (the ordered read changes only ordering, not values; RDTSCP/LFENCE serialization is not directly unit-testable). Runtime (WHPX / bare metal serial): `mono_ns()` advances monotonically; on invariant-TSC SMP no QPC backward step across thread migration. Verify on QEMU WHPX SMP, TCG, VirtualBox, bare metal.

> **Test runner:** `scripts\debug\kernel\run-sched-tests.bat` (SUITE=sched) | time + sched suites, 0 failures (208 kernel + 16 user PASS, TCG)
> **Notes:**
> - Shipped: `rdtsc_ordered()` in `mono_clock.c` (RDTSCP gated on the all-online `cpu_feature_global_mask()`, else `LFENCE;RDTSC`), replacing bare `rdtsc` for `rdtsc_ns()` + the `mono_ns()` TSC branch.
> - How it runs: every TSC read serializes against prior instructions so a monotonic/QPC read never samples earlier than its surrounding code; the global-mask gate (not `cpu_has`) avoids an #UD on a feature-skewed AP.
> - Downstream: the atomic-descriptor demotion + mono-wide floor shipped in the §18 watchdog; AP TSC sync rendezvous remains the one deferred item. Codex adversarial adoption (RDTSCP AP-skew #UD) in the commit.
> - Canonical: `src/kernel/time/mono_clock.c`.
> - Scope boundary: §3 ships the ordered read; AP sync + demotion machinery is the deferred items (shared with §18); resume re-verify is power-management.
> **Verified:** 2026-06-27 | commit `13f02ffe` | 7/10 items | build OK | 208 kernel + 16 user PASS | smoke PASS (TCG)
> **Deferred:** [H] AP TSC sync rendezvous -- BSP/AP bounded ping-pong (Linux `tsc_sync.c` parity); the atomic-descriptor + mono-wide-floor portion shipped in §18 -> XREF: 01-boot-platform/TODO-09 §10 (item: "AP_DATA consume-ack handshake")
> **Deferred:** [M] resume TSC re-verify blocked on power-management S3 -> XREF: 02-kernel-core/TODO-26-power-management.md §3
> **Quality reviewed:** 2026-06-27 | Codex 2x (design, adversarial) | 1H fixed (RDTSCP AP-skew gate), 2H+1M deferred | scope: kernel-code-quality

---

## 4. HPET Standalone Driver
The HPET provides a single 64-bit main counter that increments at a fixed frequency (typically 14–100 MHz). Used as the QPC fallback source when invariant TSC is absent.

- [x] Created `include/kernel/drivers/hpet.h` + `src/kernel/drivers/hpet.c`: `hpet_init()`, `hpet_available()`, `hpet_frequency_hz()`, `hpet_read_counter()`, `hpet_ns()`
- [x] Maps HPET MMIO as UC via `vmm_map_mmio_uc()`; reads `GCAP_ID` for period (fs/tick); computes frequency
- [x] Enables main counter via `ENABLE_CNF` bit; validates probe read and period range
- [x] Wired into `mono_clock_init()` priority 2 (TSC > HPET > PMTMR > LAPIC); `hpet_init()` is now CALLED in `boot_storage.c` before it (gated on `acpi_is_ready()`) -- the review found it was never invoked, so HPET was unreachable.
- [x] `hpet_ns()` overflow-safe (review): split the `ticks * period_fs / 1e6` so the intermediate cannot overflow u64 (it did after ~5 h on the lifetime counter).
- [x] No timer comparators -- main counter only (comparators for scheduler timer TODO)
- [x] Commit: `"kernel: drivers -- HPET main counter driver"`

**Test checkpoint:** Unit: existing `test_time.c` mono suites pass. Runtime (WHPX / bare metal serial): on a no-invariant-TSC box with an HPET, the boot log shows `hpet: HPET: N MHz ... counter enabled` then `Monotonic clock: HPET (N MHz)` (confirmed in smoke: HPET 100 MHz selected); `mono_ns()` advances monotonically for hours (no overflow). Verify on QEMU WHPX, TCG, VirtualBox, bare metal.

> **Test runner:** `scripts\debug\kernel\run-sched-tests.bat` (SUITE=sched) | time + sched suites, 0 failures (208 kernel + 16 user PASS, TCG)
> **Notes:**
> - Shipped earlier: `hpet.{c,h}` standalone driver (`hpet_init`/`hpet_available`/`hpet_frequency_hz`/`hpet_read_counter`/`hpet_ns`), UC-mapped via `vmm_map_mmio_uc`, period from `GCAP_ID`, `ENABLE_CNF`.
> - Review fixes: `hpet_init()` is now actually called in `boot_storage.c` (gated on `acpi_is_ready()` so degraded ACPI falls through to PMTMR/LAPIC) -- it was dead before; `hpet_ns()` is overflow-safe (split division).
> - Downstream: HPET is the QPC/mono fallback when no invariant TSC; the per-tick UC-MMIO read in `kusd_update_time()` is retained (resolved in §16: one read feeds KUSD + the coarse cache, amortized across all coarse readers).
> - Canonical: `src/kernel/drivers/hpet.c`.
> - Scope boundary: §4 owns the main-counter driver; HPET timer comparators (scheduler timer) are out of scope; coarse-read migration is §16.
> **Verified:** 2026-06-27 | commit `5c2ec338` | 6/6 items | build OK | 208 kernel + 16 user PASS | smoke PASS (HPET selected, TCG 2.5s)
> **Quality reviewed:** 2026-06-27 | Codex 4x (adversarial, consistency, perf, re-adversarial x2) | 2H+1M fixed (1H per-tick-read deferral resolved in §16: read retained for KUSD accuracy, amortized) | scope: kernel-code-quality

---

## 5. Wall Clock Init from UEFI GetTime / RTC
Seed the kernel wall clock at boot. The wall clock is a `FILETIME` anchor point paired with the monotonic counter reading at that instant.

- [x] Created `include/kernel/time/wall_clock.h` + `src/kernel/time/wall_clock.c`
- [x] `wall_clock_init()`: tries UEFI GetTime (year 2000-2100 plausibility check), falls back to RTC; logs seeded time with ISO-style format and source name
- [x] `KeQuerySystemTime()`: returns `base_time + (mono_ns() - base_mono_ns) / 100` -- seqlock lock-free read
- [x] `KeSetSystemTime(new_time)`: updates anchor + re-latches mono_ns(); seqlock write-protected
- [x] `wall_clock_ready()`: returns 1 after init
- [x] Protected by `seqlock_t` (SEQLOCK_INIT) for SMP-safe concurrent reads
- [x] CMOS-RTC absence gating: hard gate in `rtc.c` `cmos_read()` + fail-closed `s_rtc_available` latch + status-bearing `rtc_try_read()`/`rtc_time_plausible()`; `wall_clock_init()` + `klog_disk` seed via `rtc_try_read()`. Consumer of `D01 T10 §4`.

> [!NOTE]
> **Design review (adopted, pre-code).** (1) HARD GATE in `rtc.c` `cmos_read()` -- the single `outb 0x70` / `inb 0x71` site is the safety boundary; refuse before ANY port I/O when unavailable, so a missed consumer can never touch the ports (callers include `wall_clock.c:48`, `compositor.c:220`, `desktop.c:584` -- more than the original list). Consumer gates only choose fallback behavior, not hardware safety. (2) FAIL-CLOSED latch: `s_rtc_available` defaults UNAVAILABLE; set true only when `acpi_is_ready() && acpi_has_cmos_rtc()` -- `acpi_has_cmos_rtc()` returns present on `!fadt_ptr`/short-FADT (fail-open), so the latch must add the readiness gate. (3) STATUS-BEARING read: add `rtc_try_read()` returning success + full date-tuple validation; `rtc_read()` (void) zero-fills look like year-2000 (passes `wall_clock`'s 2000-2100 check) and underflow `filetime_from_rtc` on `day-1`. `wall_clock_init()` seeds from RTC only on `rtc_try_read()` success, else stays UEFI-only / unavailable.

- [x] Commit: `"kernel: time -- wall clock init from UEFI GetTime with RTC fallback"`

> **Test runner:** `scripts\debug\kernel\run-sched-tests.bat` (SUITE=sched) | 5 time suites (PMTMR/LAPIC + 2 rtc_time_plausible), 0 failures (221 kernel + 16 user PASS, TCG)
> **Notes:**
> - Shipped: CMOS-absence gating -- `cmos_read()` hard gate (the lone 0x70/0x71 site) + fail-closed `s_rtc_available` latch + status-bearing `rtc_try_read()` + pure `rtc_time_plausible()` validator in `rtc.c`/`rtc.h`.
> - How it runs: latch set by `rtc_probe_availability()` (`acpi_is_ready() && acpi_has_cmos_rtc()`); `rtc_read()` zero-fills a year-0 sentinel when unavailable; `wall_clock_init()` seeds from RTC only on `rtc_try_read()` success.
> - Downstream: `klog_disk` `pick_log_number()` reads via `rtc_try_read()` with a parser-valid 00/01/01 fallback (Codex H: year-0 broke daily sequencing + retention on RTC-less platforms; wall clock not yet seeded there).
> - Canonical: `src/kernel/drivers/rtc.c`; consumer seam `src/kernel/time/wall_clock.c`.
> - Scope boundary: the hard gate is the hardware-safety boundary for all CMOS consumers (compositor/desktop call `rtc_read()` directly, protected, no port I/O); §6+ own the higher-level time service.
> **Verified:** 2026-06-27 | commit `d2930860` | 7/7 items | build OK | 229 kernel + 16 user PASS | smoke PASS (TCG 2.56s, RTC present -> Serial_26062701.log)
> **Accepted:** [M] no-RTC serial-log rotation deletes by seq not recency (cap bounds growth, so not a leak; needs a cross-boot counter) -> XREF: 02-kernel-core/TODO-04-system-logging.md §4 (item: "No-RTC serial-log recency rotation" at line 178)
> **Quality reviewed:** 2026-06-27 | Codex 5x (adversarial, consistency, perf, re-adversarial x2) + kernel-quality-auditor | 2H+2M+1L fixed, 1M accepted-XREF | scope: kernel-code-quality

---

## 6. Kernel Time Service
Provide the stable kernel-level time API used by everything above PASSIVE_LEVEL: filesystems, logging, scheduler, and the native API layer.

- [x] `KeQuerySystemTime()` -- lock-free seqlock read, callable from any IRQL (verified in §5)
- [x] `KeQueryTickCount(tick_count)` -- returns `system_get_ticks()` (timer-tick counter; review fix: was 100 ns units, breaking `tick * increment`)
- [x] `KeQueryTimeIncrement(increment)` -- returns 100000 (10 ms at 100 Hz in 100 ns units)
- [x] `KeDelayExecutionThread(int64_t interval)` -- NT semantics via pure `ke_delay_interval_to_ms()` (negative=relative, positive=absolute), PASSIVE_LEVEL IRQL guard (review fix: was unsigned -> 50-day hang)
- [x] `time_service_ready()` -- returns 1 after `wall_clock_init()`
- [x] Commit: `"kernel: time -- kernel time service API"`

**Test checkpoint:** Unit (`TEST_CAT_SCHED` in `test_time.c`): `ke_delay_interval_to_ms` resolves NT intervals (relative -10ms -> 10ms, sub-ms round-up, zero/expired -> 0, absolute deadline vs now, UINT32_MAX clamp). Runtime (WHPX / bare metal serial): `KeQuerySystemTime()` advances monotonically; `KeQueryTickCount() * KeQueryTimeIncrement()` tracks uptime; a relative `KeDelayExecutionThread` sleeps the requested ms (not 49 days). Verify on QEMU TCG, WHPX, VirtualBox, bare metal.

> **Test runner:** `scripts\debug\kernel\run-sched-tests.bat` (SUITE=sched) | time + sched suites, 0 failures (236 kernel + 16 user PASS, TCG)
> **Notes:**
> - Shipped: kernel time service in `wall_clock.c` -- `KeQuerySystemTime` (lock-free seqlock), `KeQueryTickCount`, `KeQueryTimeIncrement`, `KeDelayExecutionThread`, `time_service_ready`.
> - Review fixes: `KeQueryTickCount` -> tick counter; `KeDelayExecutionThread` signed NT interval + PASSIVE_LEVEL guard (was unsigned -> 50-day hang); seqlock seq u64; `s_ready`/`s_time_sourced` atomic; mono backward-clamp.
> - Downstream: absolute deadlines gated on a real wall-clock source + placeholder rejection in `KeSetSystemTime`/`NtSetSystemTime` so a bogus anchor can't re-open the 49-day clamp.
> - Canonical: `src/kernel/time/wall_clock.c`.
> - Scope boundary: §6 owns the Ke* service; the Nt* SSDT handlers' user-pointer probing is §9; the coarse cached-read fast path is §16.
> **Verified:** 2026-06-27 | ship `8ba23931` + review fixes | 6/6 items | build OK | 236 kernel + 16 user PASS | smoke PASS (TCG 2.47s)
> **Accepted:** [H] the three time SSDT handlers deref user pointers without probe/copy (a `prev_ptr` can fault the kernel or write to a kernel address) -> XREF: 02-kernel-core/TODO-08-time-filetime-management.md §9 (item: "User-pointer safety" at line 310)
> **Quality reviewed:** 2026-06-27 | Codex 7x (adversarial, consistency, perf, re-adversarial x4) + kernel-quality-auditor | 3H+3M+2L fixed, 1H accepted-XREF | scope: kernel-code-quality

---

## 7. Interrupt Time and Unbiased Interrupt Time APIs
Windows exposes interrupt time (100 ns since boot, including sleep bias) and unbiased interrupt time (excluding sleep bias) as core kernel APIs. `GetTickCount64()`, scheduler deadlines, and driver timeouts all depend on these. Linux's `CLOCK_BOOTTIME` (includes suspend) vs `CLOCK_MONOTONIC` (excludes suspend) is the equivalent split.

- [x] `KeQueryInterruptTime()` -- returns `mono_filetime_units() + s_interrupt_time_bias` (includes suspend)
- [x] `KeQueryInterruptTimePrecise(qpc_value)` -- same + returns QPC value at same instant
- [x] `KeQueryUnbiasedInterruptTime()` -- returns `mono_filetime_units()` only (no bias)
- [x] `s_interrupt_time_bias` tracked as an atomic counter (`__atomic_fetch_add`/`__atomic_load_n` SEQ_CST); `ke_suspend_bias_update()` for §14 resume path
- [x] Commit: `"kernel: time -- interrupt time and unbiased interrupt time APIs"`

**Test checkpoint:** Unit: covered by the `test_time.c` monotonic helpers (the interrupt-time APIs themselves read the live `mono_filetime_units()` source, not unit-testable without mocking the clock). Runtime (WHPX / bare metal serial): `KeQueryInterruptTime()` >= `KeQueryUnbiasedInterruptTime()`; both advance monotonically; `GetTickCount64()` tracks. Verify on QEMU TCG, WHPX, VirtualBox, bare metal.

> **Test runner:** `scripts\debug\kernel\run-sched-tests.bat` (SUITE=sched) | time + sched suites, 0 failures (236 kernel + 16 user PASS, TCG)
> **Notes:**
> - Shipped: interrupt-time APIs in `wall_clock.c` -- `KeQueryInterruptTime` (mono + bias), `KeQueryInterruptTimePrecise` (+ QPC out), `KeQueryUnbiasedInterruptTime` (mono only), `ke_suspend_bias_update`.
> - Review fixes: `KeQueryInterruptTimePrecise` takes ONE mono sample so interrupt-time + QPC share an instant; `s_interrupt_time_bias` read via `__atomic_load_n` (matched to the writer; dropped `volatile`).
> - Downstream: biased vs unbiased split = Win11 InterruptTime/UnbiasedInterruptTime, Linux CLOCK_BOOTTIME/CLOCK_MONOTONIC; the bias is fed by the §14 S3/S4 resume path.
> - Canonical: `src/kernel/time/wall_clock.c`.
> - Scope boundary: §7 owns the interrupt-time APIs; suspend-bias production (resume delta) is §14; the QPC raw source is §2/§9.
> **Verified:** 2026-06-27 | ship `96f4c305` + review fixes | 5/5 items | build OK | 236 kernel + 16 user PASS | smoke PASS (TCG 2.74s)
> **Test gap:** the interrupt-time query APIs read the live monotonic source and are not unit-testable without mocking `mono_ns()`; covered by runtime serial validation.
> **Quality reviewed:** 2026-06-27 | Codex 4x (adversarial, consistency, perf, re-adversarial) + kernel-quality-auditor | 1H+1M fixed | scope: kernel-code-quality

---

## 8. Timer Resolution Management
Windows allows processes to request higher timer interrupt frequency (down to 0.5 ms) via `NtSetTimerResolution` / `timeBeginPeriod`. This affects scheduler quantum, `Sleep()` granularity, and multimedia timing. Win11 scopes this per-process; background/occluded processes don't get elevated resolution.

- [x] `timer_resolution.h`: constants `TIMER_RES_DEFAULT` (156250 = 15.625 ms) and `TIMER_RES_MINIMUM` (5000 = 0.5 ms)
- [x] `KeSetTimerResolution(desired, set, *actual)` -> NTSTATUS: per-process request/release (records pid, releases by owner), clamp-normalized both paths, shortest-wins arbitration, full-slot rollback on refused transition
- [x] `NtSetTimerResolution` (SSDT 0x00F4) + `NtQueryTimerResolution` (SSDT 0x00F3) registered; out-pointers via `ProbeForWriteIfUser` + `copy_to_user` (set probes before mutating)
- [x] 16-slot request table; per-process coalescing (one slot per pid); `arbitrate()` shortest-wins; table-full -> `STATUS_INSUFFICIENT_RESOURCES`
- [x] `KeQueryTimerResolution(max, min, current)` returns all three values
- [x] Per-process tracking: moved to `TODO-21-process-model-extensions.md §14` (Process Exit Cleanup) -- releases timer resolution requests on process exit
- [x] Timer ICR update: `lapic_timer_set_hz()` reprograms LAPIC ICR when resolution changes; called from `arbitrate()` in timer_resolution.c
- [x] Commit: `"kernel: time -- timer resolution management (NtSetTimerResolution)"`

**Test checkpoint:** Unit: the arbitration path uses live task context + `timer_set_tick_hz`, not unit-testable without mocking both. Runtime (WHPX / bare metal serial): `NtSetTimerResolution(5000,TRUE,&a)` raises the LAPIC rate (boot log "Timer resolution: 500 us"), the matching release reverts to 15625 us, a 17th distinct-owner request returns `STATUS_INSUFFICIENT_RESOURCES`. Verify on QEMU TCG, WHPX, VirtualBox, bare metal.

> **Test runner:** `scripts\debug\kernel\run-sched-tests.bat` (SUITE=sched) | time + sched suites, 0 failures (236 kernel + 16 user PASS, TCG)
> **Notes:**
> - Shipped: timer-resolution arbitration in `timer_resolution.c` -- `KeSetTimerResolution`/`KeQueryTimerResolution` + `NtSetTimerResolution` (0x00F4) / `NtQueryTimerResolution` (0x00F3), 16-slot table, shortest-wins `arbitrate()`.
> - Review fixes (detail in commit): SSDT out-pointers probed+copied (were raw user writes); per-pid ownership/release/coalescing; clamp both paths; full-slot rollback; atomic resolution; transition-only log; table-full status.
> - Downstream: `KeSetTimerResolution` is `NTSTATUS` with `*actual` (no external callers); SSDT set-handler is non-transactional (mutation authoritative, actual-copy best-effort).
> - Canonical: `src/kernel/time/timer_resolution.c`.
> - Scope boundary: §8 owns arbitration + its two SSDT handlers; process-exit reaping is TODO-21 §14; fault-safe usercopy is TODO-23 §13.
> **Verified:** 2026-06-27 | ship `c5b618ec` + review fixes | 8/8 items | build OK | 236 kernel + 16 user PASS | smoke PASS (TCG 2.49s)
> **Accepted:** [H] per-process nested begin/end refcount for timer resolution -- a repeated `KeSetTimerResolution` set/release does not stack (interim one-coalesced-slot-per-pid model). (Process-exit reaping of leaked requests shipped in TODO-21 §14 via `timer_resolution_release_process`.)
> **Accepted:** [H] `copy_to_user` is not fault-safe (a probed-but-unmapped user page #PFs in the kernel) -- systemic across all SSDT handlers, not §8-specific -> XREF: 02-kernel-core/TODO-23-exception-dispatch-seh.md §13 (item: "`include/kernel/probe.h` -- `try_copy_to_user`" at line 376)
> **Test gap:** arbitration needs live task + timer context; not unit-testable without mocking. Covered by runtime serial validation.
> **Quality reviewed:** 2026-06-27 | Codex 6x (adversarial, consistency, perf, re-adversarial x3) + kernel-quality-auditor | 1C+5H+3M+1L fixed, 2H accepted-XREF | scope: kernel-code-quality

---

## 9. `NtQuerySystemTime`, `NtSetSystemTime`, `NtQueryPerformanceCounter`
Register Win32-named syscalls in the SSDT (→ XREF TODO-12 §5).

> [!NOTE]
> QPC (`NtQueryPerformanceCounter`) returns RAW `mono_filetime_units()` and MUST stay independent of NTP / wall-clock discipline (Win11 contract: QPC is unaffected by Windows Time; Linux `CLOCK_MONOTONIC_RAW`). §17's NTP slew/frequency correction adjusts wall-clock conversion only -- see the §17 [H] gap-audit item.

- [x] `NtQuerySystemTime` (SSDT 0x00F0): calls `KeQuerySystemTime()`, writes FILETIME to user pointer
- [x] `NtSetSystemTime` (SSDT 0x00F1): calls `KeSetSystemTime()`; optional previous-time out-param
- [x] `NtQueryPerformanceCounter` (SSDT 0x00F2): returns `mono_filetime_units()` with fixed 10 MHz frequency
- [x] Registered via `wall_clock_register_ssdt()` in boot Phase 3
- [x] User-pointer safety: the three `wall_clock.c` handlers use `ProbeForRead/WriteIfUser` + `copy_from_user`/`copy_to_user` (`write_u64_out`); `NtSetSystemTime` also kernel-only (`ASSERT_KERNEL_CALLER`) pending `SeSystemtimePrivilege`.
- [x] Commit: `"kernel: nt -- NtQuerySystemTime, NtSetSystemTime, NtQueryPerformanceCounter"`

**Test checkpoint:** Unit: covered by the §1 FILETIME conversion + the mono helpers (the SSDT handlers wrap `KeQuerySystemTime`/`mono_filetime_units` + user-buffer guards, not unit-testable without a syscall harness). Runtime (WHPX / bare metal serial): `NtQuerySystemTime`/`NtQueryPerformanceCounter` return monotonic values to a user buffer; an invalid user pointer yields `STATUS_ACCESS_VIOLATION` (not a kernel fault); `NtSetSystemTime` from user mode returns `STATUS_PRIVILEGE_NOT_HELD`. Verify on QEMU TCG, WHPX, VirtualBox, bare metal.

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | FILETIME + time syscall suites, 0 failures (236 kernel + 16 user PASS, TCG)
> **Notes:**
> - Shipped: time SSDT handlers in `wall_clock.c` -- `NtQuerySystemTime` (0x00F0), `NtSetSystemTime` (0x00F1), `NtQueryPerformanceCounter` (0x00F2), registered in Phase 3 via `wall_clock_register_ssdt()`.
> - Review fixes: out-pointers via `ProbeFor*IfUser` + `copy_from_user`/`copy_to_user` (`write_u64_out`) not raw deref; `NtSetSystemTime` rejects placeholder + gated kernel-only pending `SeSystemtimePrivilege`.
> - Downstream: QPC stays raw `mono_filetime_units` (NTP/wall discipline never applies); fixed 10 MHz frequency is the cross-app stability edge.
> - Canonical: `src/kernel/time/wall_clock.c`.
> - Scope boundary: §9 owns the three SSDT handlers + their user-buffer safety; the `SeSystemtimePrivilege` check is TODO-15 §8; fault-safe usercopy is TODO-23 §13.
> **Verified:** 2026-06-27 | ship `d9b7cc13` + review fixes | 6/6 items | build OK | 236 kernel + 16 user PASS | smoke PASS (TCG 2.52s)
> **Accepted:** [H] `NtSetSystemTime` is kernel-only pending a real `SeSystemtimePrivilege` check (no SMP-safe per-token privilege check wired yet) -> XREF: 02-kernel-core/TODO-15-security-reference-monitor.md §8 (item: "`SeSinglePrivilegeCheck(Privilege, AccessMode)`" at line 471)
> **Accepted:** [H] `copy_to_user` is not fault-safe (a probed-but-unmapped user page #PFs in the kernel) -- systemic across all SSDT handlers -> XREF: 02-kernel-core/TODO-23-exception-dispatch-seh.md §13 (item: "`include/kernel/probe.h` -- `try_copy_to_user`" at line 376)
> **Test gap:** the SSDT handlers wrap live time sources + the syscall user-buffer path; not unit-testable without a syscall harness. Covered by runtime serial validation.
> **Quality reviewed:** 2026-06-27 | Codex 4x (adversarial, consistency, perf, re-adversarial) + kernel-quality-auditor | 2M fixed, 2H accepted-XREF | scope: kernel-code-quality

---

## 10. Precise System Time (`KeQuerySystemTimePrecise`)
`GetSystemTimePreciseAsFileTime` (Win8+) returns sub-microsecond UTC wall time by interpolating between timer ticks using the TSC/HPET performance counter. Without this, `KeQuerySystemTime()` is only accurate to the timer tick period (1–15 ms). Databases, distributed systems, and logging all need sub-microsecond timestamps.

- [x] `KeQuerySystemTimePrecise()`: implemented -- currently identical to `KeQuerySystemTime()` since both use `mono_ns()` TSC/HPET interpolation; will diverge when §12 adds coarse KUSER_SHARED_DATA path
- [x] No separate SSDT entry -- `NtQuerySystemTime` (0x00F0) already returns precise time; Win8+ `GetSystemTimePreciseAsFileTime` uses the same syscall
- [x] Commit: `"kernel: time -- KeQuerySystemTimePrecise sub-microsecond wall time"`

**Test checkpoint:** Unit: precision is delivered by `mono_ns()` (covered by the §2 mono helpers); the wrapper has no own logic to unit-test. Runtime (WHPX / bare metal serial): on a TSC/HPET/PMTMR box `KeQuerySystemTimePrecise()` advances at sub-microsecond granularity; `GetSystemTimePreciseAsFileTime` (via `NtQuerySystemTime` 0x00F0) returns the same. Verify on QEMU TCG, WHPX, VirtualBox, bare metal.

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | FILETIME + time syscall suites, 0 failures (236 kernel + 16 user PASS, TCG)
> **Notes:**
> - Shipped: `KeQuerySystemTimePrecise()` in `wall_clock.c` -- sub-microsecond UTC via the same `mono_ns()` interpolation as `KeQuerySystemTime()`; no separate SSDT entry (`NtQuerySystemTime` 0x00F0 already returns precise time).
> - How it runs: precision tracks the selected clocksource -- sub-us on TSC/HPET/PMTMR, tick-granular only on the LAPIC last-resort source (where no sub-us source exists, so nothing can do better); review clarified the contract in the code comment.
> - Downstream: diverges from `KeQuerySystemTime()` only when the §12 coarse KUSER_SHARED_DATA tick path lands (precise keeps full `mono_ns()`); satisfies `GetSystemTimePreciseAsFileTime` (Win8+).
> - Canonical: `src/kernel/time/wall_clock.c`.
> - Scope boundary: §10 owns the precise read; the coarse/precise split is §12; the mono clocksource is §2.
> **Verified:** 2026-06-27 | ship `946d3654` + review fix | 2/2 items | build OK | 236 kernel + 16 user PASS | smoke PASS (TCG 2.77s)
> **Quality reviewed:** 2026-06-27 | Codex 3x (adversarial, consistency, perf) + kernel-quality-auditor | 1M fixed (precision-source contract clarified in comment), 0 open | scope: kernel-code-quality; re-adversarial skipped (comment-only fix)

---

## 11. Timezone Bias and DST Management
`GetLocalTime()` and FAT32 timestamps require a local-time offset. Store the bias in the registry (or a kernel global until registry is ready).

- [x] `struct tz_info` with `bias_minutes`, `dst_bias_minutes`, `dst_active` in `timezone.h`
- [x] `timezone_init()`: defaults to UTC; registry read deferred until registry integration
- [x] `timezone_set()` / `timezone_get()` / `timezone_total_bias()`
- [x] `filetime_to_local(utc)` / `filetime_from_local(local)` -- apply total bias (bias + DST)
- [x] Commit: `"kernel: time -- timezone bias and DST management"`

**Test checkpoint:** Unit (`TEST_CAT_SCHED` in `test_time.c`): `timezone_set(-300)` -> `total_bias -300`, `filetime_to_local` = UTC-5h, `from_local` inverts; DST active adds the DST bias; placeholder passes through; an out-of-range bias clamps to +/-24h. Runtime (serial): boot log shows `Timezone: UTC`; FAT32/NTFS stamps reflect the set bias. Verify on QEMU TCG, WHPX, VirtualBox, bare metal.

> **Test runner:** `scripts\debug\kernel\run-sched-tests.bat` (SUITE=sched) | time + sched suites incl. timezone, 0 failures (243 kernel + 16 user PASS, TCG)
> **Notes:**
> - Shipped: timezone bias/DST in `timezone.c` -- `timezone_init/set/get`, `timezone_total_bias`, `filetime_to_local`/`from_local`; default UTC.
> - Review fixes: `s_tz` now ONE atomic u64 snapshot (coherent lock-free read for the CLOCK_LEVEL kusd consumer); `set` range-clamps; converters pass placeholder + clamp underflow; signed klog; documented west-negative convention.
> - Downstream: consumed by FAT32/NTFS stamping (§13), KUSD TimeZoneBias (§12), and the desktop clock; registry import (positive-west) is deferred to registry integration.
> - Canonical: `src/kernel/time/timezone.c`.
> - Scope boundary: §11 owns the bias model + UTC<->local math; registry-backed tz load + Win32 positive-west import is registry-integration scope.
> **Verified:** 2026-06-27 | ship `00f207c3` + review fixes | 4/4 items | build OK | 243 kernel + 16 user PASS | smoke PASS (TCG 2.55s)
> **Quality reviewed:** 2026-06-27 | Codex 4x (adversarial, consistency, perf, re-adversarial) + kernel-quality-auditor | 2H+2M fixed, 0 open | scope: kernel-code-quality

---

## 12. KUSER_SHARED_DATA Time Field Updates
The timer ISR must update the `KUSER_SHARED_DATA` time fields (SystemTime, InterruptTime, TickCount) on every tick so user-mode code can read time without a syscall. This is the hottest path in the entire time subsystem -- `GetTickCount64()`, ntdll's `NtQuerySystemTime` fast path, and `QueryInterruptTime` all read from this shared page. Linux's vDSO serves the same purpose.

> [!NOTE]
> Full static field population (NtSystemRoot, ProcessorFeatures, Cookie, etc.) is owned by `TODO-11-peb-teb-user-abi.md §11` (`kusd_init()`). This section provides the page allocation, minimal static fields, and ISR-driven time update.

- [x] `kusd_page_init()` in `kusd_time.c`: allocates physical frame, maps at `0x7FFE0000` user read-only, kernel writes via identity-mapped alias
- [x] Minimal static fields: `TickCountMultiplier`, `NtMajorVersion` (10), `NtMinorVersion` (0), `NtBuildNumber`
- [x] `KSYSTEM_TIME` triple-write protocol in `ksystem_time_write()` inline helper (High1Time, LowPart, High2Time)
- [x] `kusd_update_time()` writes `InterruptTime` (0x008), `SystemTime` (0x014), `TimeZoneBias` (0x020), `TickCount` (0x320)
- [x] Wired into LAPIC timer ISR (`lapic.c`) and PIT ISR (`pit.c`) -- called on every tick
- [x] Volatile writes only, no locks -- runs at CLOCK_LEVEL IRQL
- [x] Also wired `mono_clock_init()`, `wall_clock_init()`, `timezone_init()` into Phase 2 boot (were previously defined but never called)
- [/] Win11 24H2 KUSD QPC fast-path fields -- DEFERRED (design): `QpcBypassEnabled` stays 0 (bypass not needed; NtQueryPerformanceCounter returns raw mono); gated on the user-mode `QueryPerformanceCounter` reader (10-platform-services/TODO-09 §1).
- [/] Reconcile ABI-header / Win11-QPC-tail collision -- DEFERRED (design): move the Impossible-OS ABI header OUT of `KUSER_SHARED_DATA` to a private page (a higher offset only postpones it); needs the authoritative Win11 24H2 tail.
- [x] Commit: `"kernel: time -- KUSER_SHARED_DATA time field updates from timer ISR"`

**Test checkpoint:** Unit: the ISR updater + KUSD page writes are not unit-testable without a live timer/page; the underlying time math is covered by the §2/§6/§11 suites. Runtime (WHPX / bare metal serial): boot log shows `KUSER_SHARED_DATA: user=0x7FFE0000 ...`; user-mode `GetTickCount64()`/`NtQuerySystemTime` fast path advances; a user write to 0x7FFE0000 faults. Verify on QEMU TCG, WHPX, VirtualBox, bare metal.

> **Test runner:** `scripts\debug\kernel\run-sched-tests.bat` (SUITE=sched) | time + sched suites, 0 failures (243 kernel + 16 user PASS, TCG)
> **Notes:**
> - Shipped: KUSD page in `kusd_time.c` -- `kusd_page_init` (frame at 0x7FFE0000 user-RO + kernel alias, static fields, AbiMagic last), `kusd_update_time` (CLOCK_LEVEL ISR triple-write of InterruptTime/SystemTime/TimeZoneBias/TickCount).
> - Review fixes: one `wall_clock_snapshot()` mono sample/tick (was two); TimeZoneBias now Win32 positive-west; TickCountMultiplier 10<<24; `ksystem_time_write` `smp_wmb()`; split-return checked.
> - Downstream: user-mode time fast path (no syscall); the QPC-bypass + ABI-header relocation stay deferred (below).
> - Canonical: `src/kernel/time/kusd_time.c`; ABI `include/kernel/nt/kusd.h`.
> - Scope boundary: §12 owns the page + ISR time update; full static-field population is TODO-11 §11; coarse cached reads are §16; the QPC fast path is gated on 10-platform-services/TODO-09 §1.
> **Verified:** 2026-06-27 | ship `da9c78f3` + review fixes | 7/9 items | build OK | 243 kernel + 16 user PASS | smoke PASS (TCG 2.49s)
> **Accepted:** [H] the KUSD huge-page split leaves the 511 identity siblings user-accessible (the KUSD leaf itself is user-RO) -- the global SMEP-disabled boot map (User on all identity pages), not §12-specific -> XREF: 03-memory-concurrency/TODO-02-memory-security.md §3 (item: "set CR4 bit 20 (`CR4.SMEP`)" at line 109)
> **Deferred:** [H] move the Impossible-OS ABI header out of `KUSER_SHARED_DATA` to a private page (Win11-QPC-tail collision) -> XREF: 02-kernel-core/TODO-08-time-filetime-management.md §12 (item: "Reconcile ABI-header / Win11-QPC-tail collision" at line 388)
> **Deferred:** [M] Win11 24H2 QPC-bypass fields (QpcBypassEnabled stays 0 until a user-mode reader exists) -> XREF: 10-platform-services/TODO-09 §1 (the user-mode `QueryPerformanceCounter` reader)
> **Quality reviewed:** 2026-06-27 | Codex 6x (design, adversarial, consistency, perf, re-adversarial x2) + kernel-quality-auditor | 1H+4M+1L fixed, 1H accepted-XREF, 1H+1M deferred | scope: kernel-code-quality

---

## 13. Filesystem Timestamp Encoding (FAT32 + NTFS)
Replace all zero/stub timestamps in FAT32 and NTFS with correctly computed values.

> [!NOTE]
> **Unblocks:** `05-storage-filesystems/TODO-04-fat32-hardening-vfs-semantics.md §5` -- FAT32 interim timestamps replaced with spec-correct FILETIME-based encoding.

- [x] **FAT32**: `fat32_stamp_create()` / `fat32_stamp_modify()` now use `KeQuerySystemTime()` + `filetime_to_dos_datetime()` with timezone bias; `CrtTimeTenth` populated with 10ms sub-second component
- [x] **NTFS**: `ntfs_data_write.c` -- `unix_to_filetime(0)` placeholder replaced with `KeQuerySystemTime()` for real UTC timestamps in `$STANDARD_INFORMATION` on all write/truncate paths
- [x] **klog_disk**: `format_entry()` now uses ISO 8601 timestamps via `filetime_to_string()` when wall clock is ready, falls back to tick count for early boot entries
- [x] `filetime_to_string(FILETIME ft, char *buf, uint32_t len)` -- ISO 8601 UTC format: `"2026-03-25T14:35:22.123Z"` with millisecond precision
- [x] Commit: `"kernel: fs -- wire FILETIME timestamps into FAT32, NTFS, and klog"`

**Test checkpoint:** Unit: `filetime_to_string` calendar math + bounds are exercised by the §1 FILETIME suite; the FS stamp helpers need a live volume (not unit-testable). Runtime (serial / mounted FS): a file created/modified shows a real local DOS date in FAT32 + a UTC `$STANDARD_INFORMATION` time in NTFS; `kernel.log` lines carry per-entry ISO 8601 timestamps. Verify on QEMU TCG, WHPX, VirtualBox, bare metal.

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | FILETIME suites, 0 failures (243 kernel + 16 user PASS, TCG)
> **Notes:**
> - Shipped: FILETIME timestamp wiring -- FAT32 `fat32_stamp_create/modify` (local DOS date + CrtTimeTenth), NTFS `$STANDARD_INFORMATION` UTC FILETIME, `klog_disk` ISO 8601 lines, `filetime_to_string` formatter.
> - Review fixes: `klog_disk format_entry` reconstructs the EVENT FILETIME from `e->timestamp` (was flush-time, collapsing batched lines); FAT32 `CrtTimeTenth` now `(sec&1)*100 + centiseconds` (was `(ms/10)*2`, even-only + dropped odd second).
> - Downstream: unblocks 05-storage/TODO-04 §5 FAT32 timestamps; FAT is local time, NTFS is UTC (correct split).
> - Canonical: `src/kernel/nt/filetime.c` (`filetime_to_string`); FS sites in `fat32_dir.c` / `ntfs_data_write.c` / `klog_disk.c`.
> - Scope boundary: §13 wires the timestamps; rate-stable klog capture is TODO-04 §9; NTFS compressed-write stamping is 05-storage/TODO-02 §2.
> **Verified:** 2026-06-27 | ship `2bf8ba15` + review fixes | 5/5 items | build OK | 243 kernel + 16 user PASS | smoke PASS (TCG 2.53s)
> **Accepted:** [H] NTFS compressed-write path skips the `$STANDARD_INFORMATION` timestamp update -> XREF: 05-storage-filesystems/TODO-02-ntfs-readwrite.md §2 (item: "Compressed-write `$STANDARD_INFORMATION` timestamps" at line 84)
> **Accepted:** [M] klog disk-log event-time reconstruction assumes 100 Hz (drifts after NtSetTimerResolution); needs a rate-stable capture -> XREF: 02-kernel-core/TODO-04-system-logging.md §9 (item: "Rate-stable `klog_entry_t.timestamp`" at line 494)
> **Quality reviewed:** 2026-06-27 | Codex 4x (adversarial, consistency, perf, re-adversarial) + kernel-quality-auditor | 1H+1M fixed, 1H+1M accepted-XREF | scope: kernel-code-quality

---

## 14. Suspend/Hibernate Time Bias Tracking
When the system enters S3 (suspend-to-RAM) or S4 (hibernate), the timer interrupt stops firing and `InterruptTime` freezes. On resume, the kernel must compute how long the system was asleep (from the RTC delta or UEFI time) and add that duration to `InterruptTimeBias` so that `KeQueryInterruptTime()` (which includes bias) continues to advance smoothly. `KeQueryUnbiasedInterruptTime()` deliberately excludes the bias, so it reflects actual CPU-awake time only.

- [x] `ke_suspend_bias_update(uint64_t bias_100ns)` -- shipped in `wall_clock.c` (atomic `__atomic_fetch_add` to `s_interrupt_time_bias`); the S3/S4 resume path is its caller (→ XREF TODO-26)
- [/] On resume: read UEFI `GetTime()` or RTC; compute delta against pre-suspend wall time; pass to `ke_suspend_bias_update()` -- DEFERRED: needs the S3/S4 resume path (greenfield in power management)
- [/] Update `wall_clock` base_mono to account for the monotonic clock gap during suspend -- DEFERRED: same resume-path dependency
- [/] Log the bias adjustment and total sleep duration on resume -- DEFERRED: same resume-path dependency
- [/] RTC wake alarm (gap-audit): program the RTC/ACPI wake timer to resume at a future time (Win11 `RtlSetSystemWakeTime`, Linux `wakealarm`). Owned by power management. -> XREF: 02-kernel-core/TODO-26-power-management.md §3
- [x] Commit: `"kernel: time -- suspend/hibernate time bias tracking (primitive; resume path deferred)"`

> **Test runner:** N/A (resume-path blocked) | the shipped `ke_suspend_bias_update` primitive is exercised by the §7 interrupt-time suite.
> **Notes:**
> - Shipped: `ke_suspend_bias_update(uint64_t)` in `wall_clock.c` -- atomic add into the suspend bias `s_interrupt_time_bias` that `KeQueryInterruptTime` includes (already reviewed under §7).
> - Blocked: the actual resume bias tracking (read RTC/UEFI delta, advance the bias + wall-clock base, log, RTC wake alarm) needs the S3/S4 resume path, which is greenfield in power management.
> - Downstream: once the resume path lands, it calls `ke_suspend_bias_update` with the measured sleep duration so biased interrupt time advances across suspend.
> - Canonical: `src/kernel/time/wall_clock.c` (primitive); resume owner is power management.
> - Scope boundary: §14 owns the bias-application primitive; the S3/S4 resume hook + RTC wake alarm are TODO-26 (power management).
> **Verified:** 2026-06-27 | primitive shipped (§7) | 1/5 items | build OK | resume path deferred
> **Deferred:** [H] resume bias tracking (RTC/UEFI sleep-delta -> `ke_suspend_bias_update`, wall-clock base advance, logging, RTC wake alarm) -- needs the S3/S4 resume path -> XREF: 02-kernel-core/TODO-26-power-management.md §3 (item: "`pm_s3_wakeup_entry`" at line 264)
> **Quality reviewed:** 2026-06-27 | scope: N/A (infra-blocked defer; the shipped `ke_suspend_bias_update` primitive was quality-reviewed under §7)

---

## 15. Leap Second Policy
FILETIME does not count leap seconds -- this matches Windows behavior exactly. The 100 ns count since 1601-01-01 assumes every day has exactly 86400 seconds. `FileTimeToSystemTime` returns seconds 0–59 only; the 60th second during a leap event is never represented. This must be explicitly documented and enforced so that FILETIME arithmetic and round-trip conversions remain correct.

- [x] `FILETIME_LEAP_SECOND_POLICY` doc block added to `filetime.h` -- FILETIME counts SI seconds (86400 s/day), leap seconds never counted (Win32 + POSIX), NTP disciplines wall time only
- [x] `filetime_from_unix_seconds()` confirmed leap-correction-free (pure linear `(unix+offset)*1e7`) + one-line policy reference comment
- [x] `filetime_to_string()` confirmed never emits `:60` (seconds = `secs_in_day % 60`, always 0..59) + one-line policy comment in `filetime.c`
- [x] Enforce at conversion (review): `filetime_clamp_second()` (+ `FILETIME_MAX_SECOND`) routes RTC/EFI/DOS converters so a `:60` (incl. DOS field 30/31 = 60/62 s) collapses onto :59, never rolling into the next minute
- [x] Unit test `test_filetime_leap_second_policy` (`test_time.c`): `1483228799` -> `2016-12-31T23:59:59.000Z`, next second -> `2017-01-01T00:00:00.000Z`, plus efi/rtc/DOS `:60` clamp-to-:59 cases
- [x] Commit: `"kernel: time -- document and enforce leap second policy"`

> **Test runner:** `scripts\debug\kernel\run-sched-tests.bat` (SUITE=sched) | time suite +1 (`time: FILETIME leap second policy`), 252 kernel tests, 0 failures
> **Notes:**
> - Shipped: `FILETIME_LEAP_SECOND_POLICY` doc block + `filetime_clamp_second()`/`FILETIME_MAX_SECOND` in `filetime.h`; policy comments at `filetime_from_unix_seconds`/`filetime_to_string`; `test_filetime_leap_second_policy`.
> - Enforced at conversion: review added the clamp so every seconds-ingest converter (RTC, EFI GetTime, DOS datetime) maps a `:60` onto :59 instead of advancing wall time by a second; valid 0..59 inputs unchanged.
> - Downstream: locks the contract the §17 NTP hooks rely on -- wall-time discipline only, no leap smearing, monotonic clock stays raw.
> - Canonical: `include/kernel/nt/filetime.h` leap-second policy block.
> - Scope boundary: §15 owns the SI-second invariant; broader EFI/RTC field-range validation (minute/hour/day) lives in §5's `rtc_try_read`/seed path, not here.
> **Verified:** 2026-06-27 | ship `f4891b42` + review clamp fixes | 5/5 items | build OK | tests 252 PASS
> **Quality reviewed:** 2026-06-27 | Codex 4x (adversarial, consistency, perf, re-adversarial) | 2M fixed | scope: kernel-code-quality

---

## 16. Coarse Time Fast Path
Hot paths like klog timestamping, scheduler accounting, and network packet timestamping call `KeQuerySystemTime()` thousands of times per second. A "coarse" variant avoids the seqlock read and TSC access by returning the last ISR-cached value. Linux provides `ktime_get_coarse()` for the same reason -- 10x faster than the precise variant, accurate to the timer tick period.

> [!TIP]
> Neither Windows nor Linux exposes a single API that explicitly distinguishes "coarse kernel time" -- Windows uses KUSER_SHARED_DATA reads implicitly, and Linux has `ktime_get_coarse()` internally. Impossible OS can provide a clean `KeQuerySystemTimeCoarse()` API for kernel drivers.

- [x] `FILETIME KeQuerySystemTimeCoarse(void)` in `wall_clock.c` -- lock-free `__atomic` ACQUIRE read of the ISR-cached SystemTime (no clocksource read, no seqlock); return-by-value matching `KeQuerySystemTime`/`Precise`
- [x] `uint64_t KeQueryInterruptTimeCoarse(void)` -- same lock-free ISR-cached read via `s_coarse_interrupt_time` (the spec's `g_interrupt_time` never existed; interrupt time is derived)
- [x] `wall_clock_tick_cache()` takes ONE precise `mono_ns()` per tick, publishes both coarse statics, and feeds KUSD; the read is amortized across KUSD + every coarse reader (a `mono_ns_coarse` cache would freeze KUSD ~80 ms on PMTMR)
- [x] `klog()` ring + crash-dump timestamps use `KeQueryInterruptTimeCoarse()` (10 ms units) -- lock-free single atomic read (panic-safe, no seqlock hang) + rate-safe; `klog_disk` reconstructs from the same coarse interrupt-time unit
- [x] Migrated raw `system_get_ticks()` consumers to rebased sources: `etw.c`, `registry.c` (`reg_get_uptime_ns`), `wer.c`, `virtio` adaptive window (absolute-ns) -- removes the `KeSetTimerResolution` rewind
- [x] Commit: `"kernel: time -- coarse time fast path for hot-path callers"`

> **Test runner:** `scripts\debug\kernel\run-sched-tests.bat` (SUITE=sched) | time suite +1 (`time: coarse time fast path`), 255 kernel tests, 0 failures
> **Notes:**
> - Shipped: `KeQuerySystemTimeCoarse`/`KeQueryInterruptTimeCoarse` + `wall_clock_tick_cache` in `wall_clock.c` (BSP-ISR-published lock-free coarse cache fed by ONE precise `mono_ns()` per tick).
> - How it runs: the BSP timer ISR (`kusd_update_time`) is the single publisher of the cache (`__atomic` RELEASE, one precise `mono_ns()` sample); readers do one ACQUIRE load -- the fast path is reader-side (no per-call clocksource/seqlock read); coarse reflects a clock set within one tick.
> - Downstream: closes the `TODO-11 §6` rate-change rewind -- klog/etw/registry/wer/virtio stamps use rebased `uptime_ns()`/coarse, not raw `system_get_ticks()`.
> - Canonical: `include/kernel/time/wall_clock.h` Ke*Coarse APIs.
> - Scope boundary: §16 owns the coarse read path + consumer migration; the clocksource demotion feeding `mono_ns_coarse` is §18; precise sub-us reads stay on `KeQuerySystemTime`/`...Precise`.
> **Verified:** 2026-06-27 | ship `377c2aec` + review fixes | 5/5 items | build OK | tests 255 sched + 422 storage PASS | smoke PASS (TCG 2.66s)
> **Quality reviewed:** 2026-06-27 | Codex 7x (adversarial, consistency, perf, re-adversarial) + kernel-explorer + kernel-quality-auditor | 1H+4M+2L fixed | scope: kernel-code-quality

---

## 17. NTP Clock Adjustment Hooks
The NTP protocol client (network stack TODO) needs a kernel interface to correct both the wall clock phase (offset) and frequency (skew). Provide the hooks now so the network stack can call them later.

- [x] Defined `ntp_adj_t` + `struct ntp_status` in `include/kernel/time/ntp_adj.h`:
  - `int64_t  offset_ns` -- signed wall-clock phase correction
  - `int32_t  freq_ppb` -- parts-per-billion frequency correction (positive = clock running fast)
- [x] `ke_ntp_adjtime()` (`wall_clock.c`) -- THREAD-context hook; `mono_ns`/QPC/interrupt time stay RAW (gap-audit [H]: QPC independent of system time):
  - Phase step: `|offset_ns| > 1s` -> `KeSetSystemTime()` (monotonicity-safe), clears pending slew
  - Frequency + slew: clamped (freq to `+/-NTP_FREQ_MAX_PPB`) and STORED for the status query + the watchdog's continuous discipline
- [x] `ke_ntp_get_status(struct ntp_status *out)` -- slew-remaining offset, freq, last-sync FILETIME, source (`"ntp"`/`"ntp-pending"`/`"none"`)
- [x] Contract documented in `ntp_adj.h` + the wall_clock.c block: `ke_ntp_adjtime()` is THREAD (PASSIVE) context only; the kernel never initiates network calls
- [x] Honest discipline-state via pure tested `ntp_source_for_correction(off,freq)`: `"ntp"` only when fully applied (pure step / zero no-op); any stored slew or nonzero freq (incl. mixed step+freq) -> `"ntp-pending"`
- [x] All anchor writers coordinate on `s_ntp_lock` (order `s_ntp_lock -> s_lock`): a non-NTP `KeSetSystemTime` clears NTP status (`source="none"`, slew/freq 0) atomically with the swap, so a manual set never leaves a stale `"ntp"`
- [x] Continuous per-tick freq/slew APPLICATION: shipped in §19 (`ke_ntp_discipline_tick` applier behind the generation-aware wall floor).
- [x] Commit: `"kernel: time -- NTP clock phase and frequency adjustment hooks"`
- [/] Generation-checked `ke_ntp_adjtime` variant and set-only-while-unsourced bootstrap: owned by its first consumer -> XREF: `07-networking/TODO-06-ntp-status-winsock.md` §2 (item: "Discard a measurement that spans a local clock change")

> **Test runner:** `scripts\debug\kernel\run-sched-tests.bat` (SUITE=sched) | NTP tests (tick adjust, step-target valid, reject preserves, source label, manual-set invalidates) + absurd-set reject, 283 kernel tests, 0 failures
> **Notes:**
> - Shipped: `include/kernel/time/ntp_adj.h` (ntp_adj_t/ntp_status + API) + `ke_ntp_adjtime`/`ke_ntp_get_status` + pure tested `ntp_tick_adjust_ns`/`ntp_step_target_valid`/`ntp_source_for_correction` in `wall_clock.c`.
> - How it runs: `ke_ntp_adjtime` (thread context) steps the wall clock for a large offset (`KeSetSystemTime`, monotonicity-safe) and stores a clamped freq + slew; the monotonic clock (`mono_ns`/QPC/`KeQueryInterruptTime`) is never touched.
> - Honest state: step -> `source="ntp"`; stored slew/freq -> `"ntp-pending"` (never read as completed sync); `KeSetSystemTime` rejects placeholder/`>FILETIME_MAX_PLAUSIBLE` so a corrupt anchor cannot be sourced.
> - Deferred: the continuous per-tick freq/slew application needs a wall-time monotonic floor (a discrete anchor nudge regresses precise wall reads) -- built with the clocksource watchdog's mono-wide floor (§18).
> - Canonical: `include/kernel/time/ntp_adj.h`.
> - Scope boundary: §17 owns the adjustment hooks; the NTP protocol client + network I/O are a network-stack TODO; the mono-wide floor is §18; the continuous wall-time discipline + wall floor are §19.
> **Verified:** 2026-06-27 | commit `0fb1743f` | 7/8 items | build OK | tests 283/283 PASS
> **Quality reviewed:** 2026-06-27 | Codex 3x (adversarial, consistency, perf) | 2M+1L fixed (doc/contract), 2 deferred | scope: kernel-code-quality

---

## 18. Clocksource Quality Watchdog

**Release:** later

Continuously cross-check the active monotonic clock source against a reference and demote a drifting source (an unstable TSC) to HPET/PMTMR, matching Linux `clocksource.c` (watchdog ~every 0.5 s, "Marking TSC unstable") and the Win11 HAL silent demotion. Replaces the boot-time `platform_is_tcg()` gate in `timer_hal_init()`. Split out of §2 by the gap-audit + design review.

- [x] Boot-time source qualification (design review [H]): `mono_source_qualify()` rejects an implausible-frequency candidate so `mono_clock_init()` selects the highest-priority QUALIFIED source by measurement, not a platform guess.
- [x] Ongoing watchdog on the kworker pool (design review [H]): `mono_clock_watchdog_init` registers `mono_watchdog_tick` (~0.5 s Phase-3 PASSIVE) comparing active-TSC vs an HPET reference (wrap-free), demoting after 2 over-threshold windows.
- [x] Atomic coherent demotion (design review [H], shared with §3): immutable per-source `mono_desc` table + atomic `s_active_src` index (loaded once by `mono_ns`) so source+scale never tear; demotion re-anchors then RELEASE-publishes the index last.
- [x] Anchor new source to old `mono_ns()` on switch: mono-wide `mono_floor()` ALWAYS applied (demotion raises it before publish) + per-source `mono_source_reanchor` (HPET offset / PMTMR + LAPIC epoch) so time never steps back across a demotion.
- [x] PMTMR epoch refresh across tick quiesce (review [H]): `mono_clock_pmtmr_sync()` from `timer_hal_quiesce`/`timer_hal_resume` around the mask so a sub-wrap quiesce loses no wraps (the mono floor blocks longer-quiesce backward steps).
- [x] Log the demotion with old/new source + measured drift ppm in `mono_clock_demote()` (`LOG_WARN "clocksource: demoting %s -> %s (%u ppm)"`).
- [/] PMTMR-reference watchdog monitoring (PARKED, review [H]): bounding the 24-bit PMTMR wrap needs a TSC-independent + rate-correct + mask-continuous clock, so auto-monitoring stays HPET-reference-only.
  - Blocker: no such clock exists in the tree today, and none is on any roadmap -- this is genuinely waiting on a fourth clocksource, not on a scheduled item. Re-open when one lands; until then the HPET-reference path is the shipped behaviour, not a stopgap.
- [/] Optimization (PARKED, perf review [M]): a per-CPU / batched `mono_floor` fast path for steady-state TSC reads -- the global `cmpxchg` on `s_mono_floor` bounces a cacheline under cross-CPU polling.
  - Blocker: needs a measured cross-CPU polling workload to justify and validate the change, which no bench in the tree produces yet. Monotonicity MUST stay global, so a per-CPU floor is only correct with a reconciliation step -- the design risk is why this is parked rather than attempted opportunistically.
- [ ] PMTMR is selected on the presence of a FADT port alone, with no probe that the counter actually advances (`src/kernel/time/mono_clock.c:234`)
  - `mono_clock_init()` publishes `MONO_SRC_PMTMR` when `acpi_get_pmtimer_port() != 0`; unlike the TSC path it never range-checks a measured rate, so a wedged or absent-but-decoded PM timer is selected and `mono_ns()` then returns a constant. Found while building the PCI D-state recovery delay, which has to trust that a qualified source advances.
  - Blocker/owner: this section owns clocksource qualification, and the fix is a boot-time progress probe (sample the counter twice across a known interval and refuse a source that did not move) rather than a change in any consumer. Consumers currently defend themselves individually -> XREF: `02-kernel-core/TODO-26-power-management.md` §8 (item: "A transition that cannot observe its recovery interval POISONS the module rather than reporting success")
- [ ] TPM steps and the boot prompt end when the TSC has stopped, as every other raw-TSC wait now does
  - `src/kernel/tpm_transport.c`: a step outside a sequence budget ends only by its TSC deadline. `src/kernel/main/boot_confirm.c`: a timed prompt drops its spin limit, so it would wait for a key for ever.
  - Use the shared cross-CPU wait of `include/kernel/smp.h`, or its limit of looks at a counter that does not move, and test each with a stopped counter. Found by the reconciliation pass of `02-kernel-core/TODO-12` section 44 at `a279c82c4`.
- [x] An active clock that stops after boot is noticed and replaced: a check in the timer tick (`src/kernel/time/mono_clock.c`) moves to the next source that advances, the tick count last (built with `02-kernel-core/TODO-12` section 44)
  - Found by the performance pass of `02-kernel-core/TODO-12` section 44: an ATA owner waiting for a reset would hold the channel for ever (decision Q156 in `todo/answers.md`).
  - Two checks of eight ticks that find the source where it was replace it. `mono_watchdog_tick` could not do it: it watches only an active TSC, and its worker sleeps on the same clock.
  - Proof: `test_mono_stopped_clock_is_replaced` stops the active source; a wait begun on it times out and time goes on from where it stood. Not proven: a real HPET or PM timer that dies.
- [x] Continuous NTP freq/slew APPLICATION + per-tick lock-hold audit: shipped in §19 (the §17-deferred wall-time discipline, behind the generation-aware wall floor).
- [x] Commit: `"kernel: time -- clocksource quality watchdog with drift demotion"`

**Test checkpoint:** Unit (`TEST_CAT_SCHED` in `test_time.c`): `mono_drift_ppm` classifies a +/-600 ppm skew as over-threshold, a 100 ppm skew as under, saturates a >=100 % diff, and returns 0 for a zero window. Runtime (WHPX / bare metal serial, not unit-testable without live drift): boot logs the qualified source; an unstable TSC logs `"clocksource: demoting TSC -> HPET (N ppm)"` and `mono_ns()` stays monotonic across the demotion. Verify on QEMU WHPX, TCG, VirtualBox, bare metal.

> **Test runner:** `scripts\debug\kernel\run-sched-tests.bat` (SUITE=sched) | time suites incl. `clocksource watchdog drift ppm classify`, 291 kernel tests, 0 failures
> **Notes:**
> - Shipped: immutable per-source `mono_desc` table + atomic `s_active_src` index, mono-wide `mono_floor()`, `mono_clock_demote()` + `mono_watchdog_tick`/`mono_clock_watchdog_init`, pure `mono_drift_ppm`, `mono_clock_pmtmr_sync` -- all in `mono_clock.c`.
> - How it runs: `mono_ns()` acquire-loads `s_active_src` once for a coherent scale; the Phase-3 kworker (~0.5 s) compares active TSC vs an HPET reference and after 2 over-threshold windows demotes via re-anchor + floor + RELEASE-publish.
> - Downstream: satisfies §3's deferred atomic-descriptor + mono-wide-floor unit; the §17-deferred continuous NTP application is split to §19. Codex design adoptions (immutable descriptor over seqlock; wall floor for NTP) in the commit.
> - Canonical: `src/kernel/time/mono_clock.c`.
> - Scope boundary: §18 owns clocksource qualification + drift demotion; NTP wall-time discipline is §19; AP TSC sync stays §3-deferred; S3 resume is power-management.
> **Verified:** 2026-06-27 | commit `10613f9a` | 6/9 items | build OK | tests 291/291 PASS | smoke PASS (TCG 2.53s)
> **Notes:** Reopened 2026-11-07, was Deferred: [H] PMTMR-reference watchdog monitoring (auto-monitoring is HPET-reference-only; PMTMR wrap unboundable by an independent continuous clock). The stamp named this section's own item. A fourth clocksource and a polling bench are still absent, so both items stay parked on those with their reasons; the stamp was hiding the open PMTMR progress-probe item beside them.
> **Notes:** Reopened 2026-11-07, was Deferred: [M] per-CPU/batched `mono_floor` fast path for the always-on TSC read. The stamp named this section's own item. A fourth clocksource and a polling bench are still absent, so both items stay parked on those with their reasons; the stamp was hiding the open PMTMR progress-probe item beside them.
> **Quality reviewed:** 2026-06-27 | Codex 12x (design, adversarial, consistency, perf, re-adversarial) | 8H+3M+1L fixed, 3 deferred | scope: kernel-code-quality

---

## 19. NTP Continuous Wall-Time Discipline
Apply the stored NTP frequency/slew correction (from §17 `ke_ntp_adjtime`) to the wall clock continuously, so a disciplined clock actually tracks the reference instead of only storing the correction. The §17 hooks store freq/slew and report `source="ntp-pending"`; this section adds the per-tick applier (built on the §18 mono floor) that consumes them and flips the status to `"ntp"`. Split from §18 because it needs its own wall-time floor and design pass. -> XREF: 02-kernel-core/TODO-08 §17 (item: "Continuous per-tick freq/slew APPLICATION deferred")

- [x] Wall-time floor (design review [H]): generation-aware WRITER-ONLY `s_wall_floor`/`s_wall_floor_gen`, read-only `wall_floor_read` clamps `KeQuerySystemTime`/`Coarse`/`Precise`; `KeSetSystemTimeEx` bumps gen + resets it (no stale-reader poison).
- [x] Per-tick NTP applier `ke_ntp_discipline_tick` (~0.25 s PASSIVE kworker) samples `mono_ns()` outside `s_ntp_lock`, then under `s_ntp_lock -> s_lock` raises the floor + re-anchors `s_base_time` via `ntp_tick_adjust_ns()` + decrements slew.
- [x] Flip §17 status `"ntp-pending"` -> `"ntp"` once applied; a manual `KeSetSystemTimeEx` still resets to `"none"` (the §17 invalidation path).
- [x] Unit tests (`TEST_CAT_SCHED`): pure `wall_floor_clamp` -- same-gen clamps up across a backward re-anchor, gen-mismatch passes through (no poison).
- [x] Commit: `"kernel: time -- NTP continuous wall-time discipline"`

**Test checkpoint:** Unit (`TEST_CAT_SCHED` in `test_time.c`): pure `wall_floor_clamp` clamps a backward candidate up to the floor at the same generation and passes a candidate through on a generation mismatch (so a backward manual set stands without poisoning). Runtime (WHPX / bare metal serial): after `ke_ntp_adjtime` with a sub-second slew, `ke_ntp_get_status` reports `"ntp"` and `KeQuerySystemTime` advances monotonically while the slew is consumed. Verify on QEMU WHPX, TCG, VirtualBox, bare metal.

> **Test runner:** `scripts\debug\kernel\run-sched-tests.bat` (SUITE=sched) | time suites incl. `NTP wall-floor clamp + generation gate`, 296 kernel tests, 0 failures
> **Notes:**
> - Shipped: generation-aware WRITER-ONLY wall floor (`s_wall_floor`/`s_wall_floor_gen`, pure `wall_floor_clamp` + read-only `wall_floor_read`) + the `ke_ntp_discipline_tick` kworker applier (`ke_ntp_discipline_init`) in `wall_clock.c`.
> - How it runs: a ~0.25 s Phase-3 PASSIVE kworker (mono sampled outside `s_ntp_lock`) re-anchors `s_base_time` by `ntp_tick_adjust_ns()` under `s_ntp_lock -> s_lock`; a negative correction is a brief floor-clamped slow, then status flips to `"ntp"`.
> - Downstream: closes the §17-deferred continuous NTP application + per-tick lock-hold audit; the floor is gen-reset by `KeSetSystemTimeEx` so a backward manual set is not clamped. Codex design + adversarial adoptions in the commit.
> - Canonical: `src/kernel/time/wall_clock.c`.
> - Scope boundary: §19 owns the applier + wall floor; the NTP protocol client + network I/O are a network-stack TODO; the mono floor is §18.
> **Verified:** 2026-06-27 | commit `1b3085bd` | 4/4 items | build OK | tests 296/296 PASS | smoke PASS (TCG 2.85s)
> **Quality reviewed:** 2026-06-27 | Codex 7x (design, adversarial, consistency, perf, re-adversarial) | 3H+2M fixed | scope: kernel-code-quality

---

## 20. CMOS RTC Time Basis: UTC or Local (RealTimeIsUniversal)

**Release:** 1

> **Spawned-by:** root -- from the review of `01-boot-platform/TODO-03-bootloader-error-recovery.md` section 25 (Astra round 27), a different file.

The boot wall clock reads only the CMOS RTC and publishes it as UTC (no firmware GetTime after ExitBootServices: a call that never returns has nothing behind it, todo/answers.md Q81). A machine whose CMOS keeps local civil time, the Windows default, then runs offset by its zone. Windows reads the RTC as local unless `HKLM\SYSTEM\CurrentControlSet\Control\TimeZoneInformation\RealTimeIsUniversal` is 1; Linux reads it as UTC unless `/etc/adjtime` says LOCAL.

> **WHPX evidence (2026-12-13, `d6a7c5d6f`).** The guest logged `05:13:19 UTC (RTC)` at 03:13 UTC on the host. QEMU used `-rtc base=localtime` on a SAST (UTC+2) host.
- [ ] Read `RealTimeIsUniversal` once the registry is up and re-anchor the wall clock: local basis subtracts `timezone_total_bias()` from the seeded CMOS time; default UTC until then
- [ ] Write the RTC back in the same basis when the time is set (`KeSetSystemTimeEx`), so a dual-boot machine keeps one convention
- [ ] Unit tests (`TEST_CAT_SCHED`): a UTC+2 local-basis RTC at 14:00 publishes 12:00 UTC, across a date boundary; UTC basis passes through
- [ ] Commit: `"kernel: time -- CMOS RTC time basis from RealTimeIsUniversal"`

**Test checkpoint:** Unit (`TEST_CAT_SCHED` in `test_time.c`): the pure basis conversion maps a local-basis 2026-12-02 01:00 at UTC+2 to 2026-12-01 23:00 UTC and leaves a UTC-basis reading unchanged; boot log names the basis (`wall_clock: RTC basis local|utc`).

---

## 21. CMOS RTC Read: Coherent, Validated, Century-Safe Wall-Clock Seed

**Release:** 1

> **Spawned-by:** root -- moved out of `01-boot-platform/TODO-03-bootloader-error-recovery.md` section 25 (rounds 26-29), whose recovery history no longer reads any clock (todo/answers.md Q81).

The boot wall clock is seeded only from the CMOS RTC (firmware GetTime is off the boot path). Shipped with that move (commits 2f3e150a0, 5efee03e0): `rtc_snapshot` (two matching full reads, each after update-in-progress clears, four tries, injectable reader), `rtc_decode_raw` (12-hour PM before decode, BCD digit check, 24-hour bit 7 invalid, status B SET refused), one locked index/data transaction per register with the NMI gate bit clear, and a release-flavor build of `rtc.c`. Open, from Astra round 29 of the old home:

- [ ] An unreadable or invalid optional century byte must fall back to the two-digit year, not fail the whole read and latch a working RTC unavailable (`src/kernel/drivers/rtc.c`, `rtc_decode_raw`)
- [ ] A stopped oscillator is not a time: refuse a snapshot when status D VRT is clear or status A's divider bits are not the running value, with tests
- [ ] Bound the FADT century index to a real CMOS RAM register (0x0E..0x7F) so an unsupported value cannot alias status or time registers
- [ ] Commit: `"kernel: time -- century-safe and oscillator-checked CMOS read"`

**Test checkpoint:** Unit (`TEST_CAT_BOOT`, scripted CMOS in `test_boot_info.c`): an invalid century byte decodes with the two-digit year; VRT clear and a halted divider both fail the snapshot; a century index of 0x0A is ignored.

## 22. Every Processor Starts

> **Spawned-by:** root

> **User impact:** Every processor starts on every machine, as on Windows and Linux. Since the higher-half descriptor-table work, a machine whose loader measured no TSC rate runs on one (operator, 2026-12-10).

`smp_init()` keeps the machine on one processor when the loader gave no TSC rate. The rate is never really unknown there: `timer_hal_init()` has already started a working tick and interrupts are on, or the boot has stopped. So `smp_init()` measures the TSC against that tick, and every deadline keeps working as it does today. No list of fallback clocks, and no guessed rate.

**Files:** `src/kernel/smp/smp.c`, `src/kernel/test/test_ap_bringup.c`

- [x] With no loader rate, `smp_init()` measures one over 5 whole ticks, starting on a tick edge, and only `smp_tsc_hz()` uses it
  - `boot_timing_tsc_freq()` stays unchanged: it is called with interrupts off, where waiting for a tick hangs, and the other clocks need the accurate rate of section 23
- [x] A virtual machine paused in those ticks makes the rate high, so clamp it to the highest rate accepted: waits get longer, never zero
  - Today `smp_pick_tsc_hz()` turns a rate above that limit into 0, and a rate of 0 makes every wait 0
- [x] Remove the one-processor fallback in `smp_init()`; keep the batched startup and protocol delays
- [x] Boot test with the loader rate forced to 0: every processor online on 2 and 4 CPUs, with 1 ms converting to more than 0 ticks
  - One processor held silent must cost the same 150 polls as on a normal boot, and at least 140 ms, so a zero-length wait fails
- [x] Commit: `"smp: every processor starts when the loader measured no TSC rate"`

**Test checkpoint:** The forced-zero boot passes on TCG and KVM, and on a normal boot the tick-measured rate is within 5% of the loader's and the quarter it adds.

> **Test runner:** `bash scripts/test.sh SUITE=x86` (the rate's unit test) and `SMOKE_NO_TSC_RATE=1 bash scripts/test-smoke.sh`, alone or with `SMOKE_LATE_AP=1`; the matrix runs it as `kvm-no-rate`, `tcg-no-rate` and `no-rate-silent`.

- [x] A delivered tick can make the measured interval too short
  - P2, plan pass at `ba64550f2`, `smp.c:1176-1186`
  - Answered: five ticks are counted as four periods, because the first can be a whole period late: the rate reads up to a quarter high and never low.
- [x] A non-invariant TSC can accelerate after measurement
  - P2, plan pass at `ba64550f2`, `smp.c:418-431`
  - Answered: rejected: the loader's rate times the same waits on such a processor today, and this section changes only where the rate comes from.
- [x] A high estimate stretches both silent-AP response windows
  - P2, plan pass at `ba64550f2`, `smp.c:1193-1250`
  - Answered: the windows are the same 150 polls with and without a loader rate, each up to a quarter longer without one: 37 ms more, only when a processor is silent. A plain rate read low on a loaded host and cut them to 130 ms. A pause during the five ticks does lengthen them, as the operator decided.
- [x] The shared getter turns a high deadline estimate into persistent benchmark data
  - P2, plan pass at `ba64550f2`, `hw_profile.c:459-511`
  - Answered: only `smp_tsc_hz()` uses the measured rate.

- [x] [plan-delivery] The INIT settle can end before 10 ms
  - P2, completion pass at `7207797d9`, `src/kernel/smp/smp.c:442-446`
  - Answered: the rate never reads low (above), so no wait is cut short; the unit test checks the worst case.
- [x] [plan-delivery] One VM pause can bypass the estimator and persist the 100 GHz ceiling
  - P2, completion pass at `7207797d9`, `src/kernel/smp/smp.c:454-465`
  - Answered: rejected: the operator decided that a pause reads high and is clamped to the highest accepted rate, so waits get longer. The estimator it bypassed is gone.
- [x] [plan-delivery] A multiprocessor machine can still convert 1 ms to zero
  - P2, completion pass at `7207797d9`, `src/kernel/smp/smp.c:1014-1023`
  - Answered: the rate is measured whenever more than one processor is present, startup area or not; the boot with both faults forced gives 1 ms its cycles.
- [x] [plan-delivery] Serial logging extends the AP claim window beyond its reported end
  - P3, completion pass at `7207797d9`, `src/kernel/smp/smp.c:1308-1317`
  - Answered: the tick is read at the last poll and every line is printed after the last record is resolved.
- [x] [plan-delivery] The smoke check does not compare silent-AP cost with a normal boot
  - P3, completion pass at `7207797d9`, `scripts/test-smoke.sh:2235-2243`
  - Answered: a boot with a silent processor must take the same 150 polls with and without a loader rate, and at least 140 ms.
- [x] [plan-delivery] Best-of-three testing can hide the rate production would use
  - P3, completion pass at `7207797d9`, `src/kernel/test/test_ap_bringup.c:189-197`
  - Answered: every reading must be high enough; one a late tick or a paused host moved is taken again, three at most.
- [x] [record] Two closure statements overstate what the estimator guarantees
  - P3, completion pass at `7207797d9`, `todo/02-kernel-core/TODO-08-time-filetime-management.md:645-653`
  - Answered: both are corrected above.

- [x] A low reading shortens the IPI delivery deadline before AP response polling begins
  - P2, reconciliation pass at `87774687d`, `src/kernel/smp/smp.c:1225-1229`
  - Answered: the rate never reads low, so every wait (startup, TLB shootdown, rendezvous) lasts at least its time.
- [x] The late-AP probe leaves later records open after the reported close
  - P2, reconciliation pass at `87774687d`, `src/kernel/smp/smp.c:1297-1305`
  - Answered: both injected probes run after every record has its verdict.
- [x] The smoke bounds can pass with an entire response window missing
  - P3, reconciliation pass at `87774687d`, `scripts/test-smoke.sh:2239-2250`
  - Answered: the windows are counted in polls, 150 exactly, so a missing one fails.
- [x] The timing check omits INIT settling and final resolution
  - P3, reconciliation pass at `87774687d`, `scripts/test-smoke.sh:2239-2249`
  - Answered: rejected: how long INIT takes is the protocol's 10 ms settle, and a time limit on a host that may pause only fails correct boots.
- [x] The accuracy checkpoint treats every high reading as evidence of a pause
  - P3, reconciliation pass at `87774687d`, `src/kernel/test/test_ap_bringup.c:174-179`
  - Answered: rejected as a defect, reworded: a late tick or a paused host moves a reading, so up to three are taken; one that would cut a wait short fails at once.

- [x] The timing assertion fails a correct BSP-only fallback
  - P2, reconciliation pass at `dabdd2688`, `scripts/test-smoke.sh:2238-2254`
  - Answered: a boot whose startup area is refused starts nothing, so the smoke test times nothing there; both flags together pass.
- [x] Independent timing bounds still miss a regression against the normal boot
  - P3, reconciliation pass at `dabdd2688`, `scripts/test-smoke.sh:2247-2252`
  - Answered: rejected: the bound is the windows plus the resolution of the 10 ms tick and a loaded host; comparing two boots would compare two hosts' loads.
- [x] The startup measurement ends before the late-AP probe
  - P3, reconciliation pass at `dabdd2688`, `src/kernel/smp/smp.c:1312-1315`
  - Answered: rejected: the probe is the test's own, and its 200 ms limit already fails the leg by printing that the refusal was not seen.
- [x] Another late CPU can supply the injected AP's refusal evidence
  - P3, reconciliation pass at `dabdd2688`, `src/kernel/smp/smp.c:896-908`
  - Answered: rejected: it needs a second processor that fails to start in the same test boot, and the leg's count of processors online fails that boot.

- [x] A genuinely missing loader rate makes the smoke ceiling reject an accepted pause
  - P2, reconciliation pass at `ffb23e714`, `scripts/test-smoke.sh:2240-2246`
  - Answered: the smoke test has no upper time limit any more.
- [x] The smoke matrix misses the combination that exposed the BSP-only regression
  - P3, reconciliation pass at `ffb23e714`, `scripts/test-smoke-matrix.sh:437-441`
  - Answered: the matrix's refused-startup-area leg now drops the rate too.

- [x] A valid zero-reference boot still fails the smoke ceiling
  - P2, reconciliation pass at `fbeab7a95`, `scripts/test-smoke.sh:2253-2255`
  - Answered: the upper time limit is gone: the kernel reports how many 1 ms polls the windows took and the smoke test requires 150, which no host pause changes.
- [x] A missing loader-rate log silently weakens the timing check
  - P2, reconciliation pass at `fbeab7a95`, `scripts/test-smoke.sh:2243-2245`
  - Answered: gone with it: no bound depends on the loader's rate.

- [x] The poll count violates klog’s 64-bit argument contract
  - P3, reconciliation pass at `c0c57471e`, `src/kernel/smp/smp.c:1327`
  - Answered: the count is passed as 64 bits.

- [x] [plan-delivery] The PIT’s integer frequency can shorten the INIT settle
  - P2, completion pass at `261289e22`, `src/kernel/smp/smp.c:456`
  - Answered: a thousandth is added to the rate, fifteen times the PIT's error; the unit test checks that divisor.
- [x] [record] The checked silent-AP requirement promises a tighter bound than the decision allows
  - P3, completion pass at `261289e22`, `todo/02-kernel-core/TODO-08-time-filetime-management.md:639`
  - Answered: the item asks for the same 150 polls and at least 140 ms.

- [x] The documented 25% upper bound excludes the new PIT margin
  - P3, reconciliation pass at `efc04c177`, `include/kernel/smp.h:154-156`
  - Answered: a comment only, moved to section 24 so the reviewed code stays as reviewed.

> **Verified:** 2026-12-10 | commit `efc04c177` ("smp: the measured TSC rate covers a PIT that ticks a little fast") | all section items [x] | build OK | suite 40945+17 PASS | smoke matrix 50/50 (TCG and KVM, three legs with no loader rate; bare metal and WHPX owed) | static analysis clean

> **Quality reviewed:** 2026-12-10 | Astra from base `03816dab0`: plan, rounds until the spiral stop (its findings are section 24), performance at `efc04c177` (none), completion at `261289e22` (1 P2 and 1 P3, fixed), reconciliation at `efc04c177` (one P3, a comment, in section 24) | scope: kernel-code-quality

## 23. Accurate Timer Calibration

**Release:** 1

> **Spawned-by:** root

> **User impact:** The tick runs at its right speed on every machine, and a busy or paused virtual machine cannot skew it.

The one owner of timer calibration, with [section 25](#25-one-tsc-rate-from-two-boot-snapshots), which has the TSC. This section has the LAPIC timer, which drives the tick, and the reference clocks it is measured with. One sample used to be divided by a nominal 10 ms, so a paused virtual machine skewed the tick; one host reported 4939, 5000 and 7056 MHz on three boots (`01-boot-platform/TODO-29` section 16). An earlier repair inside another section added case after case until it could halt the boot, so this one removes cases instead.

The measurement survives these faults. The `irq_timer: calibration` suites run rows 1 to 5 on 24 simulated machines, eight references with three LAPIC rates each, and row 6 on one of them, a case for each fault. Rows 1 and 2 are samples: 16 places in a reading (its ends and four between), six pauses, five slips and four pairs of readings, not every combination. A wrap is crossed at 60 places of the 15 ms that five readings take at least, by the 32-bit HPET and the PM timers of both widths (the PIT starts anew at every reading, the 64-bit counters take years), and registers at 40, 70, 71, 75, 100 and 1000 us. Row 7 has tests of its own beside each wait. On real clocks there are the ten boots of the test checkpoint:

| #   | Fault                                                                                                                                                                               | How long, how many                                                                                                                                                                                         | Outcome                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           |
| --- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| 1   | The host takes the CPU                                                                                                                                                              | 1 ms to 43 s (each reference's wrap included), at any read, in up to 11 of 16 readings                                                                                                                     | Right within 1%                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   |
| 2   | One counter loses time: the machine stops and it does not count, it steps back, or it holds its value                                                                               | 20 us to 300 ms, the LAPIC timer or the reference, in any 2 of the 5 readings that count (one that a pause spoiled does not), a pause beside it; a reference holds its value for under 1000 reads in a row | Right within 1%                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   |
| 3   | The reference holds its value for 1000 reads in a row, for good or not                                                                                                              | From the first read or at any later time                                                                                                                                                                   | No rate, within 25 ms at 10 us a register (50 ms where a read takes three), and nothing keeps time by the clock again this boot. One that dies in the fifth reading may still give the rate, right by the other four, and the check after the calibration refuses it, the TSC included                                                                                                                                                                                                            |
| 4   | The reference wraps                                                                                                                                                                 | Anywhere in a reading                                                                                                                                                                                      | Right within 1%                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   |
| 5   | Registers are slow                                                                                                                                                                  | Up to 70 us a register, 35 us for the PM timer and the PIT, which take three for one read, with a LAPIC timer of up to 70 us beside them; a 32-bit reference up to 2 GHz                                   | Right within 1%; slower ones give a right rate or none, within 16 readings of 25 ms and 16 registers                                                                                                                                                                                                                                                                                                                                                                                              |
| 6   | The reference has no usable rate, or the LAPIC timer stands still                                                                                                                   | Always                                                                                                                                                                                                     | No rate, one that CPUID or a hypervisor names included; the next source runs, down to the PIT                                                                                                                                                                                                                                                                                                                                                                                                     |
| 7   | A clock was refused, and something else waits by it: the TPM, the start of a processor, the panic wait, the deadline timer, the DPC watchdog, a sleep, a question at boot, the tick | From the refusal to the end of the boot                                                                                                                                                                    | A wait that begins after the refusal gets no rate and ends by its own count, however late the clock refuses. One already running ends too: by time while the TSC gets further, by its count once it does not. A TSC that nobody refused and that stops or swings ends a wait too: only one that gets further counts as running. Lint Check 49 refuses a loop that waits by a raw counter in any other way; a refused HPET or PM timer is not read by the tick, and the clock takes another source |

When a clock can still be refused: any of them by the calibration in Phase 1, by the check right after it, and by `mono_clock_init()` in Phase 2; from then on only the clock in use, by the tick, when two checks in a row find it no further than it was, for the rest of the boot. A refusal is final. So nobody keeps the rate: each user asks the owner at each use and gets 0 after a refusal, and Check 49 refuses a kept copy. The times of the boot steps go with the TSC that stamped them: after a refusal none is shown, compared or saved (the table of the boot's own times is below).

What counts as running: only a counter that gets further than it has been. One that swings between two values has stopped, for the clock, for a wait and for a minimum delay, and the time a counter takes back is not counted twice. A step up counts in a wait once a later look is further still, and is dropped when a look before that stands behind it: a swing makes one step up and none after it, whenever it begins. A step that was real, because the host had the CPU, counts in full one look later. A 32-bit HPET up to 1/8 of its range behind went back, and did not wrap: 5.4 s at 100 MHz, and over the 300 ms of row 2 at every rate up to 1.7 GHz. Its count stands until it is where it was, so whoever asks if the device runs reads the device itself. A PM timer that stands behind for 64 reads in a row was not read for more than half its range, because the host had the CPU: the time goes on from where it stands.

Outside: a counter that shows a false value ahead and is further still at a later look, before it falls back, which nothing tells from a pause of the host; a clock that is not in use and stops after Phase 2 (nothing keeps time by it, and a wait that reads the TSC ends by its looks); an ACPI PM timer that steps back (the chipsets known for it give one wrong read, which the median of three drops; a step back that gets through proves no time); what a refused TSC does afterwards, since nothing waits by it; three wrong readings of five; a TSC under 100 MHz or over 10 GHz; a counter that runs steadily at another rate than firmware names (the suite compares the HPET with the PM timer); the time that slow registers add on a reference that is also dead; a hold that spans the last reading and the check that follows it, and ends before either has counted 1000 equal reads: that clock runs again and stays in use. A clock that once held its value for 1000 reads is refused for good on purpose: nothing tells it from a dead one, and a clock that stops keeps no time.

The boot reports times too, and each is made of two readings of the TSC. One function makes them all: it gives the time, or says that there is none, because the TSC was refused, the later reading is behind the earlier one (a wrap looks the same) or the time does not fit. Lint Check 49 refuses any other subtraction of readings in these files, and one test runs the readers of a step's time with a step back of one tick, a wrap and a refusal. Whoever replaces a record of the last boot asks for the clock once more right before the write, so only a refusal during the write itself comes too late.

| Place                                        | What it takes from what                           | Without a time                                             |
| -------------------------------------------- | ------------------------------------------------- | ---------------------------------------------------------- |
| Boot steps, made once for all readers        | Each step from the first, and from the one before | None of this boot's steps has one                          |
| Step list, report file, sorted table         | Nothing, they show those                          | Not shown; the last boot's report stays                    |
| Log of the POST codes                        | Nothing, it shows those                           | The code, with "no time" in its place                      |
| Budgets, health report, trend file, timeline | Nothing, they show those                          | No line; the trend file and the timeline stay as they were |
| Comparison with the last boot, and saving it | Two saved times of the last boot                  | No comparison; the saved times stay                        |
| Stages of the loader                         | The end of each from its begin                    | None of them is shown                                      |
| Step 0 on the timeline                       | The first step from the start of the loader       | The records say unreliable                                 |
| Named stages, on the serial port             | Now from the first step                           | 0 ms                                                       |
| Drivers of the disks                         | The end of a probe from its begin, both in ms     | 0 ms                                                       |
| The stages on the screen                     | The end from the begin                            | No number                                                  |
| Mouse, SMBIOS, calls of the firmware         | The end from the begin                            | 0 ms, 0 ms, no warning                                     |

Outside that table: the hardware profile, which counts in ns and has the same three checks of its own; the times of firmware (the FPDT), which firmware makes and one function judges as a whole; the difference of two durations, as in the trend and the comparison; the waits and the calibration, which the other tables hold.

A wait for the TPM has a table of its own, since a sequence of commands arms, checks and swaps its time in several places. There is no deadline and no count beside it: a command, a sequence and its cleanup each have one amount of time, and every look takes from it what the TSC says has passed since the last one, or one poll when the TSC is refused or no further than it has been. `tpm: a wait outlives no dead TSC` runs all 105 cells: each clock below, refused never, before the wait is armed, before the first check of what is left, right after that check trusted a reading, and near the end; for one command, a sequence with a cleanup before each command, and a cleanup with work between its attempts. What the first check is depends on the kind. For a sequence it is the check before its command, and for a cleanup the moment it hands its time back. One command has no check of its own before its looks: "before" is then the first look of all, and "right after" the first trusted look past half of the wait. A refusal near the end does not come in a cell whose wait has ended by then, which is the clock that swings from its lower value. A command also runs with each clock at 125 and 150 MHz, where a poll is no whole number of ticks. The moment of the refusal and the kind of wait change no outcome.

| Clock                                             | The wait lasts, of the time asked for | Why not exactly                                                                                        |
| ------------------------------------------------- | ------------------------------------- | ------------------------------------------------------------------------------------------------------ |
| Steady                                            | 100%                                  |                                                                                                        |
| Stops                                             | 100%                                  |                                                                                                        |
| Crawls, one tick a look                           | 100% to 200%                          | A look takes half a poll at least                                                                      |
| Swings between two values, begun at the upper one | 100%                                  |                                                                                                        |
| Swings, begun at the lower one                    | 50% to 100%                           | The first rise looks like time that passed, and no one look takes more than half                       |
| Set back, and runs on                             | 100%                                  | Polls count until it is where it was                                                                   |
| The host holds the CPU                            | 50% to 100%, the pause not counted    | The pause takes half at most, so the TPM is asked again after it; a sequence may last that much longer |

Work and cleanup each have their own time, and neither pays for the other: at each change between them one reading of the TSC parts the two, so the one in use pays up to it and the next from it on, and a sequence lasts no longer than both together. What is allowed there: the test takes one look for 20 ns, the time a poll stands for. On a machine whose TPM registers answer in 1 us, the part of a wait that goes by polls lasts 50 times as long, as it always did without a TSC. Outside: the time between the last look and a refusal, which nothing tells, so it is not counted; a second rise or a second pause in one wait, which may end it; a TSC set back by more than the rest of the wait, which ends by polls.

Every place that reads the TSC for a TPM wait, or arms, puts aside or takes up a budget (`src/kernel/tpm_transport.c`). In each, the time up to the reading goes to one budget, and the next look begins there:

| Place                                                           | The time up to its reading goes to                                                                                                 |
| --------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------- |
| A wait begins (`tpm_t_wait_begin`)                              | Nothing yet: the wait begins there. The budget keeps its own last look, so its next look still takes the time in between           |
| A poll (`tpm_t_wait_tick`)                                      | The budget in use, and the limit of the one command beside it, from the same reading                                               |
| The check before a command (`tpm_t_budget_spent`)               | The budget in use                                                                                                                  |
| A sequence begins (`tpm_t_seq_begin`)                           | Nothing: the work budget begins there                                                                                              |
| Work to cleanup (`tpm_t_cleanup_enter`)                         | The work budget; cleanup begins at the same reading, whether it is armed or taken up again                                         |
| Cleanup to work (`tpm_t_cleanup_leave`)                         | The cleanup allowance; work goes on from the same reading                                                                          |
| The abort of a command (`tpm_t_quiesce`)                        | Itself: 2 s at most, by polls, with the budget off, once after work and once after cleanup. The budget it follows is spent by then |
| Waiting for the gate outside a sequence (`tpm2_submit_waiting`) | Its own limit; no sequence runs in that context, so no budget is touched                                                           |
| A sequence ends (`tpm_t_seq_end`)                               | Nothing: it reads no clock, and no wait follows that could use the rest                                                            |

The allowed error comes from the clock: every percentage above, and every wait on a TSC that runs, may be off by 1% of the time asked for, and by one poll at least, because no wait is more exact than the rate it is counted by, and the calibration promises that within 1% (0.02% to 0.29% measured). The test holds every cell to it. A deviation inside it is no defect.

What the limits need of that, on a TSC that runs and a host that does not pause. One command: the limits of the TCG PC Client specification (750 ms, 2 s, 200 ms and 30 ms) are the longest that a working TPM may take, and one that is given up too early is marked failed until the next boot, so nothing but the rate may cut a wait short. Longer does no harm but the time: a tenth is allowed. A sequence or a cleanup: a tenth of its time either way, 300 ms of 3 s and 200 ms of 2 s, over all its commands together. Those two are a choice of this system and no limit of the specification, a sequence may already last 4 s longer by its two aborts, and a tenth less of the 3 s still leaves room for the longest single wait. So a gap of a few instructions between two readings, even one in which the thread loses the CPU for a turn, is inside the bound. A gap that grows with the number of commands or polls is not.

**Files:** `src/kernel/acpi.c`, `src/kernel/cpuid_platform.c`, `src/kernel/drivers/hpet.c`, `src/kernel/drivers/lapic.c`, `src/kernel/main/boot_interrupts.c`, `src/kernel/main/boot_storage.c`, `src/kernel/time/mono_clock.c`, `src/kernel/timer.c`

- [x] Start HPET right after `acpi_init()` in Phase 1 and use that one driver everywhere; remove the private mapping in `cal_try_hpet()`, which leaks
  - Refuse an HPET or PM timer that does not advance, and mask by its real width (32-bit HPET, 24-bit PM timer)
- [x] Measure the LAPIC timer over the time that really passed; take a sample again when its two ends are not tight, and keep the median of five
  - Seen 2026-12-22 on a busy host: one boot calibrated to 1070 MHz where others gave 1001 and 1004, its tick ran about 7% slow, and `ap_bringup: TSC rate from the tick` failed
  - `ap_bringup: TSC rate from the tick` refused two of four pushes that day, but not for this: under TCG the loader's rate was within 0.06% of the PM timer's, and the host delivered ticks late. The test now judges a reading by the PM timer.
  - Under KVM the rate itself was wrong (2026-12-26, load 20): one boot took 5261 MHz for a 1000 MHz timer, its tick ran five times slow and `pressure_timer_res` failed. `cal_try_hpet()` divides by the 10 ms it asked for, not the time that passed.
- [x] Take the LAPIC rate from CPUID only where it is exact: leaf `0x15` with its crystal rate given, on bare metal; drop the approximate leaf `0x16` guess
  - `platform_has_apic_freq_msr()` follows the same rule
  - A hypervisor's LAPIC timer has a rate of its own (KVM: 1 GHz), so the crystal rate a guest reads in leaf `0x15` is not its timer's
- [x] Before halting for want of a LAPIC rate, measure it against the TSC; keep the PIT fallback as it is
- [x] Nobody keeps the TSC's rate: the TPM, the DPC watchdog, the hardware profile, the disk driver and the firmware call timer ask the clock's owner at each use
  - The disk driver had a rate of its own, guessed from 1000 port reads; it is gone. Check 49 refuses a kept copy, with a control for each of the five found.
- [x] Only a counter that gets further counts as running, for the clock in use, a wait and a minimum delay
  - One that swings between two values held the clock still for every timer, and let a 2 ms device delay end after 202 reads; the questions at boot had no end on a stopped TSC and fed the watchdog meanwhile
- [x] A reading may take 25 ms, so a LAPIC timer of 70 us beside a PM timer or PIT of 35 us gives a rate and the machine starts
- [x] The TSC as the reference is read as the reference only, so a hold of 1000 reads is seen
- [x] Nothing is written at the HPET's address before the page there reads as an HPET, and a refused PIT keeps its interrupt masked
- [x] After a refused TSC no time of a boot step is shown, compared or saved for the next boot
- [x] A host pause of 2.4 s or more does not hold a sleep by the PM timer until the counter comes round
  - A sleep of 1 ms with interrupts off read on for about 250 ms more, and a device delay ended as not measured
- [x] A TPM wait and a sequence of commands have one amount of time that every look takes from, so a TSC that is refused, stops or is set back leaves only what was left
  - A deadline with a count beside it was mended three times, and each time another moment was found: a 2 s command could still take 50 s more, and a sequence 100 s
- [x] Without a rate a disk request waits for its interrupt at once, and the DPC watchdog takes no timestamps
- [x] Commit: `"time: the LAPIC timer is measured over the time that passed"`

**Test checkpoint:** Unit tests over a simulated clock cover a pause at any read, the wraps of all three references and a stopped one. On KVM with a busy host, ten boots calibrate within 1% of the PM timer's rate.

- [x] A missing TSC rate makes reference wraps indistinguishable from short samples
  - P2, plan pass at `1c5786a78`, `todo/02-kernel-core/TODO-08-time-filetime-management.md:774-775`
  - Recommendation: Require an independent bound on elapsed time before accepting a wrapping reference, including when the loader rate is zero. Reject ambiguous samples and exercise repeated full-wrap pauses with no loader rate.
  - Fixed: the PIT reports its own wrap by its output bit; for a longer reference the TSC bounds the time at 100 MHz, the slowest it can run, whatever the loader says. Tests: a pause of one wrap at every read, three wraps in a row.
- [x] The tightest rejected sample can still have an arbitrarily large endpoint error
  - P2, plan pass at `1c5786a78`, `todo/02-kernel-core/TODO-08-time-filetime-management.md:775-778`
  - Recommendation: Make endpoint uncertainty a hard acceptance bound. Return no rate when the required good samples cannot be collected, then try the next reference. Test all 16 attempts with loose endpoints and assert that no rejected rate is published.
  - Fixed: the open ends are at most 1/64 of a reading, which puts its rate within 0.8%. With no five good readings of sixteen the next reference runs.
- [x] The last-resort TSC measurement inherits systematic loader error
  - P2, plan pass at `1c5786a78`, `todo/02-kernel-core/TODO-08-time-filetime-management.md:781`
  - Recommendation: Define which loader rate sources and TSC stability guarantees qualify for LAPIC calibration. Carry or obtain that qualification at the fallback boundary and test a plausible but systematically inflated loader rate. Explicitly define the degraded boot outcome when no trustworthy rate remains.
  - Decided: the boot goes on with a warning that names the rate and says the tick may run slow, since the other outcome is a halt. The rate must lie in the 100 MHz to 10 GHz the loader promises. Reversal: one call in `timer_hal_init()`.
- [x] The proposed regression threshold does not establish the section's 1% checkpoint
  - P3, plan pass at `1c5786a78`, `todo/02-kernel-core/TODO-08-time-filetime-management.md:784`
  - Recommendation: Specify a ten-boot KVM check that requires a valid independent PM measurement on every counted boot and compares the logged rates against 1%. Keep the broader regression tolerance separate if needed.
  - Done 2026-12-26 on KVM at load 4 to 13: ten boots, each with its own PM timer measurement, 0.02% to 0.29% apart. The suite's own check is 3%.
  - Counts per ms at boot and by the PM timer: 999958/999385, 1000014/1002771, 1001066/1003980, 999826/1000384, 999985/999422, 999866/999696, 999986/1001435, 1000086/1000891, 999846/999335, 999894/1001202.
- [x] Round on `2c2ddc612`: the calibrator trusts nothing but the TSC's range
  - A window that had grown could lose a healthy PM timer, an inflated loader rate hid wraps, and a slow dead counter cost 320 ms. The TSC now only has to run between 100 MHz and 10 GHz, and a dead reference costs one reading.
  - Two readings that were 2.5% low won the vote; the next round replaced the vote.
  - A pause before the first reference read no longer passes for a dead reference (found by the widened sweep).
- [x] Round on `2c2ddc612`: a machine without the better clocks keeps its time
  - With the PIT as the tick and no counter, the clock had no source and waits never ended; the tick count is now picked (`mono_clock_pick()`), and a dead HPET or PM timer is marked stopped for every wait.
  - The HPET gives IRQ 0 back before anything can refuse it, and a PIT that stands still is not taken as the tick.
- [x] Round on `90a675a62`: the reading rule is replaced, not repaired
  - Agreement of three, long readings and a time limit are gone. Each LAPIC read lies between two reads of the reference, and the median of five is right with any two wrong, whichever way.
  - A dead reference is one that gives the same value 1000 times, not one that is late. The new table found one more fault: a reference that jumps back divided by zero.
- [x] Round on `90a675a62`: one place refuses a clock
  - `mono_clock_refuse()`: the calibration, the clock, its fallbacks and every wait ask it. A boot with a dead HPET calibrates by the PM timer and keeps its time by it.
  - On a PIT tick with no counter the clock started 1.2 s behind and stood still until it caught up; the elapsed time is now read before the tick epoch starts.
- [x] Round on `90a675a62`: a machine without an IOAPIC gets its tick
  - The LAPIC setup masks LINT0, the pin of the 8259, and nothing opened it again: such a boot hung. `lapic_accept_pic()` does.
  - One function takes the PIT, on all three paths, and only when its count moves. The PIT's loading protocol has its own test.
- [x] Round on `90a675a62`: the HPET setup writes to an HPET only
  - An address the boot memory map calls memory, or a device without a revision, is refused before the first write.

> **Test runner:** `bash scripts/test.sh SUITE=x86`: the `irq_timer` calibration suites pass on KVM and TCG. `LAPIC rate holds` compares the hardware on KVM only: on TCG the PIT ticks, and it skips.

> **Notes:**
> - Shipped: one measurement, `lapic_cal_rate()`, for the HPET, the PM timer, the PIT and the TSC, tested over a simulated clock.
> - The HPET driver starts in Phase 1, as a counter only: legacy routing left on by firmware would take IRQ 0 from the PIT.
> - `counter_advances()` finds a dead counter, and `mono_clock_refuse()` takes it from the calibration, the clock and every wait.
> - With the better ones switched off in turn, the PM timer and the PIT measured a KVM boot within 0.2%; the TSC, the last resort, within 1.1%.
> - Docs: [Interrupt Architecture and Timers](../../docs/boot/interrupt-timer-architecture.md).
> - Scope: the TSC's own rate is section 25's.
> **Verified:** 2026-12-27 | commit `7a5714d10` | 68/68 items | build OK | suite 122352+17 PASS on KVM; sched, boot, security, x86 PASS on TCG; boot and x86 PASS with the TSC refused | smoke matrix 51/53: `map:tcg-96M` is red since 2026-12-21 (`03-memory-concurrency/TODO-03` section 3), `store:recovered-tmp` ran out of its 30 s on a full host and passed in 3 of 4 more boots, the fourth ran out too | WHPX boots to the desktop | bare metal not run
> **Accepted:** [L] Lint Check 49 misses a function whose attribute stands before its type -> XREF: 02-kernel-core/TODO-08 §25 (item: "Lint Check 49 sees a function whose attribute stands before its type, or has brackets inside its arguments" at line 1150)
> **Quality reviewed:** 2026-12-27 | Astra from base `1c5786a78`: plan, rounds until the spiral stop (section 26), performance at `7a5714d10` (approve, 2 P3), completion at `8943848a2` (1 P2 and 2 P3, fixed), reconciliation at `7a5714d10` (2 P3: one in the record, fixed; one in section 25) | scope: kernel-code-quality

- [x] Tier 1 accepts a LAPIC timer that cannot count
  - P1, plan pass at `1358ee917`, `src/kernel/drivers/lapic.c:819-825`
  - Recommendation: Require bounded evidence that the LAPIC countdown advances before accepting any advertised frequency. Exercise the complete selection path with a valid advertised rate, frozen countdown and working PIT.
  - Fixed: a rate from CPUID or a hypervisor counts only for a timer seen to run. Boots with such a rate took it with a running timer and went on to the HPET with a stuck one.
- [x] A permitted temporary stall permanently disqualifies a healthy reference
  - P2, plan pass at `1358ee917`, `src/kernel/drivers/lapic.c:622-630`
  - Recommendation: Reconcile the conflicting recovery and permanent-refusal guarantees. Separate immediate fallback from permanent disqualification, and simulate a frozen counter across successive reads while the other clocks continue advancing.
  - Fixed: rows 2 and 3 of the table now part at 1000 equal reads, and the permanent refusal is stated as a choice. The simulator holds a counter still while the others run on.
- [x] A reference dying at the fifth closing sample escapes refusal
  - P2, plan pass at `1358ee917`, `src/kernel/drivers/lapic.c:625-637`
  - Recommendation: Define the precise liveness observation boundary and require progress after the final accepted endpoint before publishing. Add a death sweep through the last reading and specify how subsequent clock users handle failures after publication.
  - Fixed: row 3 states it: the rate is right, and the check after the calibration refuses the clock. The sweep covers the last 200 us in steps of one read.
- [x] Slow-register rejection neither enforces 70 us nor bounds total latency
  - P2, plan pass at `1358ee917`, `src/kernel/drivers/lapic.c:636-639`
  - Recommendation: Specify and enforce a cumulative calibration budget with a bounded register-access assumption. Decide whether 70 us is a hard refusal threshold or a guaranteed success threshold, then test 71 us, 75 us and 1 ms reads against the resulting contract.
  - Fixed: 70 us is what is promised to work; slower registers give a right rate or none, and the time has a formula. Tested at 71, 75, 100 and 1000 us.

- [x] Row 3 misses a TSC that dies in the final gap
  - P2, plan pass at `704dbd5af`, `src/kernel/time/mono_clock.c:234-240`
  - Recommendation: Probe the eligible TSC for progress during the post-calibration check and refuse it through mono_clock_refuse() before source selection. Extend the final-gap death test through mono_clock_pick().
  - Fixed: the check after the calibration reads the TSC too, before the clock is chosen.
- [x] Row 3 leaves a refused 32-bit HPET in the tick path
  - P2, plan pass at `704dbd5af`, `src/kernel/time/mono_clock.c:571-583`
  - Recommendation: Make the HPET synchronization and counter probing paths honor the shared refusal state. Add a regression that counts physical reads after refusal across initialization, periodic ticks and timer-mode changes.
  - Fixed: the tick and the check pass over a refused clock.
- [x] Row 5's 70 us guarantee fails on the real PM timer reader
  - P2, plan pass at `704dbd5af`, `src/kernel/drivers/lapic.c:762-766`
  - Recommendation: Account for physical register transactions in the measurement design and simulator. Reconcile the endpoint uncertainty and 20 ms budget with the three-read PM timer protocol, then demonstrate the advertised bound using the actual access sequence.
  - Fixed: the simulator charges three registers for a read of the PM timer and the PIT, and the row promises 35 us for them. It showed that a dead PM timer beside a 10 GHz TSC was never called dead; equal reads now count on across readings.

- [x] Row 3 misses a reference that recovers after 1001 identical reads
  - P2, plan pass at `90604783f`, `src/kernel/drivers/lapic.c:619-629`
  - Recommendation: Track every reference observation, including opening reads and transitions between attempts, against the previous value. Test finite holds of 999, 1000 and 1001 identical reads beginning at each opening position and crossing an attempt boundary.
  - Fixed: one function makes every read of the reference and counts it, the opening ones and those of the next reading too. Holds of 1000 and 990 reads are tested from the first, the second and a later read.
- [x] Row 5 rejects a healthy fast 32-bit HPET at the promised 70 us latency
  - P2, plan pass at `90604783f`, `src/kernel/drivers/lapic.c:613-640`
  - Recommendation: Reconcile the wrap proof with the endpoint budget across the entire accepted HPET frequency range. Add the 4 GHz 32-bit HPET, 10 GHz TSC and 70 us register combination to the regression matrix, and explicitly define any narrower supported hardware envelope.
  - Fixed: the row names its limit, a 32-bit reference up to 2 GHz, and that corner is tested. No HPET comes near it: they run at 10 to 100 MHz.
- [x] Row 3 still reads a refused PM timer during clock initialization
  - P3, plan pass at `90604783f`, `src/kernel/time/mono_clock.c:293-302`
  - Recommendation: Skip PM timer epoch initialization for a refused source and make remaining consumers observe the same refusal state. Extend the physical-read regression through mono_clock_init() and subsequent consumers.
  - Fixed: the clock checks its counters first and seeds only one that runs. The random generator goes on mixing the raw value in: it keeps no time by it, and the source is never credited.

- [x] A refused TSC can still hang TPM initialization
  - P1, plan pass at `803fdb753`, `src/kernel/tpm_transport.c:1644-1650`
  - Recommendation: Make TPM deadline selection honor mono_clock_source_stopped(MONO_SRC_TSC), including initialization before the cumulative budget is armed. Exercise a refused TSC with a nonzero loader rate and a TIS device that withholds locality, and verify that boot continues after bounded failure.
  - Fixed: the function that hands out the TSC rate gives 0 for a refused TSC. The TPM, the processor startup, the panic wait, the deadline timer and the sleeps all take the rate there and have a counted bound for 0.
- [x] The post-calibration probe accepts exactly 1000 identical readings
  - P2, plan pass at `803fdb753`, `src/kernel/timer.c:601-608`
  - Recommendation: Count the initial observation toward COUNTER_STILL_READS and use identical threshold semantics throughout qualification. Add boundary tests for movement on reads 1000 and 1001, including verification of the resulting refusal state and clock selection.
  - Fixed: the first read counts, as in the calibrator. A counter that moves on the 1000th read runs, one that moves on the 1001st is refused.

- [x] Row 7 still permits an endless processor-startup wait on a refused TSC
  - P1, plan pass at `fda616bab`, `src/kernel/smp/smp.c:493-510`
  - Recommendation: Give every SMP wait an independent total observation budget that never resets on movement. Honor permanent refusal when selecting the timing source and test an alternating counter after refusal through the AP polling path.
  - Fixed: a wait on another processor takes only a counter that gets further for a running one. One that swings between two values ends the wait after the same number of looks as one that stands still, for the startup, the TLB shootdown and every other wait of that kind. The block and panic waits now use the same helper.
  - The list of such waits made by hand was wrong twice, so a lint check keeps it now. Making it found two more in the TPM, whose waits had a deadline and no count: a TSC that stopped after the transport came up would have held them for good.
- [x] Row 3 loses consecutive-read evidence when the fifth reading finishes
  - P2, plan pass at `fda616bab`, `src/kernel/drivers/lapic.c:671-693`
  - Recommendation: Carry the final reference value and consecutive observation count into the post-calibration qualification probe, or complete that probe within the calibration owner using the existing state. Test 999, 1000 and 1001 identical observations spanning the fifth closing endpoint and the actual subsequent clock selection.
  - Fixed: in the table, not the code. The check after the calibration counts for itself, and a clock that stays stuck is refused by whichever of the two counts it; only one that runs again before either count is full stays in use. The paragraph after the table says so.
- [x] No kernel loop waits by a raw counter outside the shared wait, and lint Check 49 refuses a new one
  - `scripts/lint/check_counter_wait.py`: every loop in `src/kernel` that reads a TSC, HPET or PM timer, also through a function of its own file or a counter handed in; the exceptions stand in it with the bound of each
  - Its selftest holds a control for each shape of loop that must be found, the one of the TPM among them, and four that must not; run on the commit before, it finds the block and the panic wait
- [x] The loader measures the TSC against a PM timer that answers slowly
  - Every KVM boot refused all windows of 2 ms, because a read of 4 us or more leaves their ends too uncertain, and took the rate from the firmware's delay: 0.3 to 3.3 percent high in 46 boots
  - A window now goes on until it is long enough for its ends (`boot_tsc_calibrate_pm_run()`), up to its budget; KVM and TCG boots both read 3912 MHz, which is the host's rate

- [x] Late TSC refusal can crash SMP memory-management recovery
  - P1, plan pass at `b1dd7e180`, `src/kernel/smp/smp.c:478-504`
  - Fixed: a wait that has no rate counts looks alone (`smp_wait_set()`); before, its budget was 0 cycles and it was over at the first look. The test refuses the TSC after the start: without the fix a shootdown to the second CPU timed out, with it the CPU answers

- [x] SMP resurrects a refused TSC through its tick-derived rate
  - P2, plan pass at `28f23b3d4`, `src/kernel/smp/smp.c:450-455`
  - Fixed: a refused TSC has no rate for a wait, the one measured against the tick included, and `smp_init()` does not measure it. A wait takes the signed time since its start, so a counter that steps back ends neither a processor wait nor an interrupts-off sleep early. A boot with the TSC refused from the start brings both processors up

- [x] TPM retains a refused TSC rate across clock replacement
  - P2, plan pass at `bcfd4b346`, `src/kernel/tpm_transport.c:284-312`
  - Recommendation: Make individual and cumulative TPM deadlines honor permanent refusal both when armed and when checked, including restored cleanup deadlines. Test a transport initialized with a valid rate followed by refusal and a forward jump during a later command.
  - Fixed: every TPM deadline, a wait's own, the budget of a sequence and one saved for its cleanup, is armed and read in one place each, and none counts once the TSC is refused; the iteration limits beside them end the waits. The test refuses the TSC after the transport took its rate and lets it jump
- [x] A backward PM timer satisfies the AP startup minimum delay immediately
  - P2, plan pass at `bcfd4b346`, `src/kernel/timer.c:176-184`
  - Recommendation: Reject ambiguous backward PM deltas before crediting elapsed time and restart the minimum delay on a usable alternative. Exercise a 20 us backward step and a legitimate wrap through the actual processor-startup delay selection path.
  - Fixed: a wait reads the PM timer every microsecond or so, so a step of more than half its range is one back and proves no time (`timer_pm_step()`), in the startup delays and in the interrupts-off sleep. The test steps back 20 us in a 200 us delay, and wraps

- [x] Rejected readings can concentrate counter faults into the winning median
  - Answered with the table: row 2 counts the readings that count. Three losses in nine tries, each between two pauses, are the "three wrong readings of five" that stand outside.
  - P3, plan pass at `47b58c344`, `src/kernel/drivers/lapic.c:679-693`
  - Recommendation: Define whether the fault allowance applies to attempted or accepted readings. If it applies to attempts, preserve that relationship when selecting the median and test interleaved rejected attempts and counter losses. Reconcile the claimed shared agreement rule with the kernel implementation.
- [x] An already armed SMP wait continues using a subsequently refused TSC
  - Answered with the table: row 7 says how a wait already running ends. Both ways end it, and what a refused TSC does afterwards stands outside.
  - P3, plan pass at `47b58c344`, `src/kernel/smp/smp.c:498-542`
  - Recommendation: Make an in-flight wait transition permanently to counted observations when refusal becomes visible. Test refusal between smp_wait_begin and smp_wait_over while the counter continues advancing, including a cross-CPU wait.

- [x] Two LAPIC stalls and one loose endpoint still publish a biased rate
  - P2, round pass at `90a675a62`, `src/kernel/drivers/lapic.c:637-673`
  - Recommendation: Account for endpoint uncertainty in the agreement decision and require additional independent readings when the combined error can exceed the accuracy target. Add the reproduced combined-stall case to the simulator.
  - Fixed: the ends of a reading that counts are within 1/64 of its length, so two bad readings of five leave a median within 1%. The simulator runs two losses beside a pause that leaves every reading at its loosest.
- [x] The tick fallback discards time accumulated before clock initialization
  - P2, round pass at `90a675a62`, `src/kernel/time/mono_clock.c:292-305`
  - Recommendation: Initialize the tick epoch with the already elapsed boot time or re-anchor MONO_SRC_LAPIC before publishing it. Assert continuity and immediate progress with nonzero initial PIT ticks, both with and without a stopped PM timer.
  - Fixed: the tick clock starts from the time already passed, as the HPET does.
- [x] The wrap check defeats dead-reference termination on long readings
  - P2, round pass at `90a675a62`, `src/kernel/drivers/lapic.c:617-632`
  - Recommendation: Track sustained lack of counter progress independently of wrap ambiguity and preserve that evidence across attempts. Bound the total work spent on a stopped source. Test a stop after window growth and at the minimum supported TSC rate.
  - Fixed: equal reads are counted through all readings of one calibration and looked at before the wrap check, so a dead reference ends it after 1000 reads.
- [x] Stopped PM timers remain eligible during early storage probes
  - P2, round pass at `90a675a62`, `src/kernel/time/mono_clock.c:285-292`
  - Recommendation: Publish confirmed reference failure during calibration, before storage dispatch, or requalify the PM timer at that boundary. Keep ambiguous sample rejection separate from confirmed stoppage. Test sleep_poll_counter_now() before mono_clock_init() after a simulated calibration-time stop.
  - Fixed: the calibration refuses the clock at once, and every wait asks. The test marks a dead PM timer and sees no wait take it.

- [x] [plan-delivery] A swinging 32-bit HPET manufactures elapsed time
  - P2, completion pass at `df480f708`, `src/kernel/drivers/hpet.c:213-230`
  - Recommendation: Distinguish ambiguous backward movement from a genuine wrap before publishing elapsed time. Preserve legitimate long-pause recovery and add narrow-HPET oscillation tests through hpet_count_from, timer_stall_on and clock replacement.
  - Fixed: a count of up to 1/8 of a wrap behind, that one included (5.4 s at 100 MHz), is a counter that went back and tells no time; a pause that ends just there loses that much more. Tested for one count, at both sides of the limit, in a minimum delay and in the replacement of the clock. The calibration and the check after it ask whether the device runs, so they read its own count, which moves while the other stands
- [x] [plan-delivery] Late TSC refusal can overwrite the last valid boot baseline
  - P2, completion pass at `df480f708`, `src/kernel/boot_timing.c:714-757`
  - Recommendation: Build the timing series from a consistent qualified snapshot and invalidate publication when refusal occurs during preparation. Define a synchronized publication boundary and inject refusal between records and immediately before persistence in a regression test.
  - Fixed: one function makes the times of all steps and asks after the last one whether the TSC is still trusted; if not, it gives none, and the saved times and the report of the last boot stay. Every reader goes through it: the saved times, the report, the comparison, the budgets, the health report, the timeline and the trend file. The raw TSC of a step is no longer handed out, so no other time can be made of it. A TSC that went back from one step to the next gives none either. Every other time of the boot comes from the same function (table above)
- [x] [plan-delivery] Check 49 accepts ordinary raw-counter waits and retained rates
  - P3, completion pass at `df480f708`, `scripts/lint/check_counter_wait.py:68-81`
  - Recommendation: Recognize counter callbacks by their declarations and use, inspect complete assembly instruction sequences, and distinguish static storage from automatic locals in rates(). Add the three reproductions as failing controls.
  - Fixed: a function handed in counts by its type and not by its name, an instruction anywhere in its string, and a static variable of a function as a copy. All three are controls; three loops of the kernel that end by something else were found and stand with their reasons
- [x] [record] The calibration coverage claims exceed the committed tests
  - P3, completion pass at `df480f708`, `todo/02-kernel-core/TODO-08-time-filetime-management.md:772`
  - Recommendation: Make the record distinguish sampled combinations, dedicated boundary tests and hardware evidence. Add the missing 71 us control and explicit wrap-position coverage for the promised references, or identify separately recorded evidence for those claims.
  - Fixed: 71 us and the wrap of every reference that can wrap in a reading are tested, and each is seen to be crossed, and the text says what is a sample
- [x] The time a disk driver takes was always 0 ms
  - P2, performance pass at `3c4469a89`, `src/kernel/main/boot_progress.c:484-490`
  - Fixed: the clock of the named stages started at a stage that nothing reports. It starts at the first boot step now, so the status file of the drivers shows when each began and how long it took.
- [x] Without trusted times the trend file is not prepared either
  - P3, performance pass at `3c4469a89`, `src/kernel/main/boot_trend.c:267-307`
  - Fixed: the boot asks before it takes memory and reads the firmware's history, and once more when the times are made.

- [x] An unpublished HPET high reading lets a minimum delay finish immediately
  - P2, reconciliation pass at `dac763b53`, `src/kernel/drivers/hpet.c:223-235`
  - Recommendation: Retain the highest observed narrow-counter value across readers, or provide an equivalent qualified high-water mark for minimum delays. Test both swing starting positions after a prior nonpublishing high read through the production HPET delay path.
  - Fixed: A counter of any kind that swings ended a minimum delay with one step up. The rule is in the wait and not in the HPET: a step counts once a later look is further still (`timer_span_look()`), in the minimum delays, the sleeps with interrupts off and the waits on another processor. One table of tests has the swing begin at the first look, after half of the wait and just before its end, by a part of it and far past it, for each kind of wait and each counter. A sleep with interrupts off reads the counter itself, as the delays do: the monotonic clock hides a step back, and goes on from a false value when it is moved to another counter. When its counter is refused, before the sleep or during it, the sleep takes the next one and begins again: the clock marks a counter before it has another.
- [x] TSC refusal after conversion still permits baseline replacement
  - P2, reconciliation pass at `dac763b53`, `src/kernel/boot_timing.c:778-819`
  - Fixed: The saved times, the timeline and the trend file ask for the clock once more right before the write. The test refuses it between the last time made and the write, and none of the three is replaced. A refusal during the write stands outside, as the table says.
- [x] The POST history presents unavailable step times as measured zeros
  - P2, reconciliation pass at `dac763b53`, `src/kernel/boot_timing.c:501-511`
  - Recommendation: Preserve POST codes without a numeric timestamp when the timing series is unavailable. Include this writer in the section table and test its emitted records on refusal and reversal.
  - Fixed: A step without a time says "no time" in the log of the POST codes, and the code stays. The log is in the table and in the test of the readers.
- [x] The trend regression fails on a supported boot without a TSC rate
  - P2, reconciliation pass at `dac763b53`, `src/kernel/test/test_boot_trend.c:63-67`
  - Recommendation: Supply a deterministic valid timing series for the positive control, or condition it on actual trusted times while retaining the refusal assertions. Run the boot suite with the loader rate disabled.
  - Fixed: The test asks first whether this machine has times and expects an entry only then. The boot suite passes with the TSC refused from the start.
- [x] Check 49 misses the new raw HPET accessor and typed callbacks
  - P3, reconciliation pass at `dac763b53`, `scripts/lint/check_counter_wait.py:40`
  - Recommendation: Register all public raw HPET readers and recognize function-pointer typedefs when resolving handed-in counter readers. Add failing controls for all three examples.
  - Fixed: The three are readers and controls now: the count of the device, its time in ns, and a function handed in by the name of its type. So is a difference of two locals that each keep a time of the boot, which the performance pass at `dac763b53` found.
- [x] The calibration record still overstates row 6 coverage
  - P3, reconciliation pass at `dac763b53`, `todo/02-kernel-core/TODO-08-time-filetime-management.md:772`
  - Recommendation: Describe row 6 as dedicated controls on one simulated machine or run its applicable cases across the matrix. Update the lint control count.
  - Fixed: The text says rows 1 to 5 on all machines and row 6 on one, and the lint record counts no controls.
- [x] Abort-only polling state leaks into the independent TPM gate wait
  - P3, reconciliation pass at `dac763b53`, `src/kernel/tpm_transport.c:298-306`
  - Recommendation: Pass count-only mode explicitly to the abort's own wait initialization so it cannot alter deadline selection for other callers. Add a gate-wait control during an abort.
  - Fixed: The state is gone: the abort arms its own waits without a rate, so there is nothing for another caller to read.

- [x] Minimum delays can still use a refused clock before replacement
  - P2, completion pass at `8943848a2`, `src/kernel/timer.c:252-279`
  - Recommendation: Make minimum-delay selection and measurement honor the permanent refusal flag, including the interval before the replacement is published. Make mono_tsc_hz() return zero for a stopped TSC. Exercise a delay begun with the active source already marked stopped and its replacement still pending.
  - Fixed: The refusal is asked for in the step of each counter, so a delay and a sleep cannot differ: a refused counter gives no time (the HPET and the PM timer are not read at all; the TSC may be, once), the wait begins again by the next one, and a refused TSC has no rate from that moment. This also ends the few reads that a sleep made of a counter refused at its first look.
- [x] Check 49 skips functions carrying ordinary GCC attributes
  - P3, completion pass at `8943848a2`, `scripts/lint/check_counter_wait.py:118-125`
  - Recommendation: Recognize balanced GCC attribute groups in function declarations before identifying function bodies. Add a control using the kernel's existing attribute placement and a raw counter loop.
  - Fixed: An attribute is taken out of the text before the functions are found, with a control that has one.
- [x] The TPM matrix does not inject every claimed refusal at the pre-command check
  - P3, completion pass at `8943848a2`, `todo/02-kernel-core/TODO-08-time-filetime-management.md:808`
  - Recommendation: Describe the actual refusal point for each wait kind, or inject refusal explicitly at the applicable pre-command check and verify which production boundary consumed it.
  - Fixed: The text above the table names what the first check is for each kind of wait.

- [x] Check 49 still skips ordinary attributed function definitions
  - P3, reconciliation pass at `7a5714d10`, `scripts/lint/check_counter_wait.py:104-125`
  - Recommendation: Use the existing balanced-parenthesis scanner to consume attribute groups and permit horizontal whitespace before the declaration. Add controls for leading attributes and nested arguments.
  - Moved: open as an item of section 25, whose rates the same check judges. No function of the kernel that reads a counter in a loop has such an attribute today.
- [x] The TPM record still conflates two different command refusal points
  - P3, reconciliation pass at `7a5714d10`, `todo/02-kernel-core/TODO-08-time-filetime-management.md:808`
  - Recommendation: Describe the command cases separately as refusal before the first poll's trust decision and refusal after a trusted poll at the halfway threshold. Preserve the distinct sequence and cleanup boundaries.
  - Fixed: the text above the table names the two moments of a single command apart.

---

## 24. Review follow-up: Every Processor Starts

> **Spawned-by:** section 22 (review)

> **User impact:** None left here: the one finding still in the code is section 25's.

Section 22 (Every Processor Starts) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [x] Replayed PIT interrupts can shorten both protocol minimums
  - P2, round pass at `f1ca9b41d`, `src/kernel/smp/smp.c:445-456`
  - Answered: the tick is the PIT only where the LAPIC timer would not calibrate; [section 25](#25-one-tsc-rate-from-two-boot-snapshots) removes the measurement, the one sound fix (item: "`smp_init()` takes its rate from the same snapshots").
- [x] The header says a measured rate reads at most a quarter high; with the PIT margin it is a quarter and a thousandth
  - P3, reconciliation pass at `efc04c177`, `include/kernel/smp.h:154-156`
- [x] A legal low reading revokes a responsive AP before its deadline
  - P2, round pass at `f1ca9b41d`, `src/kernel/smp/smp.c:1292-1299`
  - Answered: the rate no longer reads low: five ticks are counted as four periods.
- [x] The smoke ceiling rejects the accepted pause-high behavior
  - P2, round pass at `f1ca9b41d`, `scripts/test-smoke.sh:2237-2243`
  - Answered: the smoke test has no upper time limit any more; it counts the polls.

> **Verified:** 2026-12-10 | all section items [x] | code changed here: one header comment; build OK | section 22's suite and matrix stand

> **Quality reviewed:** 2026-12-10 | no Codex pass: a comment, and findings section 22's passes read fixed (performance and reconciliation at `efc04c177`) or section 23 owns

---

## 25. One TSC Rate From Two Boot Snapshots

**Release:** 1

> **Spawned-by:** §23 (split)

> **User impact:** The clock is right on every machine and costs no boot time (operator, 2026-12-10).

The design, reviewed by Astra and Gemini (2026-12-10): read the TSC and the reference clock together once early in boot and once at the end of Phase 2. The boot work in between, 300 ms or more, is the measuring time. Windows waits for its calibration and Linux corrects its clock a second after boot; this does neither, and the published rate never changes afterwards. [Section 23](#23-accurate-timer-calibration) has the LAPIC timer and starts the HPET early.

**Files:** `src/kernel/time/mono_clock.c`, `src/kernel/boot_timing.c`, `src/kernel/smp/smp.c`

- [ ] Measure the TSC from the two snapshots and publish it once, before `mono_clock_init()`; every user of the rate reads that one value
  - A snapshot whose reads are not tight is taken again; under 200 ms between them waits for the rest; longer than 2 s uses HPET, or the last snapshot that cannot have wrapped
- [ ] Use a rate the hypervisor or CPUID declares only where it is exact, and check that the leaf exists (`cpuid15_tsc_freq()` does not)
  - Order: hypervisor, then the two snapshots, then CPUID `0x15`, then the loader; log any two that differ by more than 0.1%
- [ ] `smp_init()` takes its rate from the same snapshots, and `smp_measure_tick_rate()` goes: ticks a hypervisor replays after a pause read it low -> XREF: section 24
- [ ] The boot matrix keeps `map:late-ap` and `map:abandon-ap` green on a busy host with the bound as it is, and the boot log prints both rates
  - Seen in the boot matrix on a busy host (2026-12-26): `map:late-ap` read 120 ms and `map:abandon-ap` 130 ms for 150 polls of 1 ms, where 140 is the least; other boots of the same image read 160 to 230 ms.
  - A stalled host only makes that window longer, so one of the two rates was wrong.
- [ ] Lint Check 49 sees a function whose attribute stands before its type, or has brackets inside its arguments
  - `scripts/lint/check_counter_wait.py`: `functions()` wants the first word at the start of the line, and the attribute leaves blanks there; `aligned(sizeof(void *))` is not taken out. Found by the reconciliation pass of section 23 at `7a5714d10` (P3). Add a control for each.
- [ ] Commit: `"time: calibration from two boot snapshots, one published rate"`

**Test checkpoint:** Over five minutes the guest clock stays within 50 ppm of the host's, on ten boots. Unit tests over scripted counters cover a pause in either counter, both wraps and a stopped reference. Linux on the same host is recorded beside ours, and ours is no worse.

---

## 26. Review follow-up: Accurate Timer Calibration

> **Spawned-by:** section 23 (review)

**Release:** 1

> **User impact:** HPET discovery writes through an unverified firmware address, and the other findings below, are fixed: nothing is left here.

Section 23 (Accurate Timer Calibration) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [x] HPET discovery writes through an unverified firmware address
  - P1, round pass at `90a675a62`, `src/kernel/drivers/hpet.c:99-117`
  - Recommendation: Reject addresses overlapping known RAM or other owned regions and validate HPET identity against the ACPI block ID before any register write. Preserve routing cleanup for an identified HPET with an invalid period. Test both cases.
  - Fixed: done in section 23: an address in memory, or a device without a revision, is refused before the first write. The block ID of the ACPI table is not compared, since Linux does not compare it either.
- [x] A counting PIT can still have no interrupt route
  - P1, round pass at `90a675a62`, `src/kernel/timer.c:634-643`
  - Recommendation: Establish a working PIC-to-LAPIC ExtINT route when IOAPIC initialization fails, or reject that PIT route and continue to the TSC calibration. Exercise a counting PIT with LINT0 masked and an unavailable IOAPIC.
  - Fixed: done in section 23: LINT0 lets the 8259 through when the IOAPIC does not work. A boot without the IOAPIC hung before and passes its suite now.
- [x] Two PIT selection paths bypass the new movement check
  - P1, round pass at `90a675a62`, `src/kernel/timer.c:619-624`
  - Recommendation: Use one PIT qualification and selection function on every branch. Require counter movement and usable IRQ routing before publishing the driver, then use an available alternative or fail explicitly.
  - Fixed: done in section 23: one function takes the PIT on all three paths, and only when its count moves.

- [x] HPET discovery can corrupt live page tables
  - P1, round pass at `366b6712b`, `src/kernel/drivers/hpet.c:77-89`
  - Recommendation: Exclude live direct-map and page-table frames even when tagged reserved. Validate the device against the ACPI HPET block identity before writing registers. Add a regression using a loader-retagged page directory.
  - Fixed: done in section 23: nothing is written before the page gives a period of 0.1 to 100 ns (the limits Linux has). The upper half of a page table entry is far below that for all memory under 400 TiB, so a table reads as no HPET. The test puts five kinds of table there, the loader's own leaves among them.
- [x] Check 49 exempts an unbounded boot confirmation wait
  - P1, round pass at `366b6712b`, `scripts/lint/check_counter_wait.py:48`
  - Recommendation: Give calibrated confirmation waits an independent no-progress bound that preserves the requested timeout on a running clock. Remove the exception or restrict it to the corrected implementation. Exercise a frozen and oscillating TSC with no keyboard input.
  - Fixed: done in section 23: the questions at boot wait by the shared wait with a bound of looks, and the check has no exception for them.
- [x] Supported mixed register latencies exhaust every calibration attempt
  - P1, round pass at `366b6712b`, `src/kernel/drivers/lapic.c:653-656`
  - Recommendation: Reconcile the endpoint uncertainty rule and measurement budget with independently timed LAPIC and reference accesses. Test mixed latencies through the complete selection waterfall, including the zero-loader-rate case.
  - Fixed: done in section 23: a reading may take 25 ms, so a LAPIC timer of 70 us beside a reference of 35 us gives a rate.
- [x] An oscillating active TSC can freeze every monotonic deadline
  - P1, round pass at `366b6712b`, `src/kernel/time/mono_clock.c:942-952`
  - Recommendation: Track the furthest valid observation for the active source and count consecutive checks without forward progress. Exercise an alternating TSC through actual source replacement and a nanosecond deadline with HPET unavailable.
  - Fixed: done in section 23: the tick keeps the furthest value of the clock in use, and replaces it when two checks in a row find it no further.
- [x] Oscillating TSC values falsely satisfy minimum device delays
  - P2, round pass at `366b6712b`, `src/kernel/timer.c:139-150`
  - Recommendation: Retain the furthest observation on the same CPU or invalidate the measurement after a backward step. Preserve migration handling and test repeated oscillation through timer_stall_on with a real device-delay duration.
  - Fixed: done in section 23: a delay counts only what gets further than before on the same CPU.
- [x] TSC calibration misses a finite hold of 1,000 physical reads
  - P2, round pass at `366b6712b`, `src/kernel/drivers/lapic.c:636-646`
  - Recommendation: Route observations of a TSC reference through one liveness tracker, or derive the elapsed-cycle bound from the same observed counter. Test finite holds using one shared TSC model for restart, reference and elapsed-cycle reads.
  - Fixed: done in section 23: as the reference, the TSC is read by the counted read alone.
- [x] A rejected PIT remains armed on the PIC fallback path
  - P2, round pass at `366b6712b`, `src/kernel/timer.c:622-626`
  - Recommendation: Keep IRQ0 masked until PIT qualification succeeds, or explicitly undo the registration and routing on failure. Test PIT recovery after rejection with PIC routing and a working LAPIC.
  - Fixed: done in section 23: its interrupt is let in only once it counts.
- [x] Boot timing persists measurements from a refused TSC
  - P2, round pass at `366b6712b`, `src/kernel/boot_timing.c:706-739`
  - Recommendation: Invalidate the current boot timing series on refusal and suppress comparison and baseline replacement when its timestamps are unreliable. Verify that refusal preserves the previous valid NVRAM baseline.
  - Fixed: done in section 23: the times go with the TSC: none is shown, compared or saved, so the last good record stays.

---

## OS Comparison

| ⭐  | Feature               | 🪟 Win11                 | 🐧 Linux                  | 🚀 Impossible OS           |
| --- | --------------------- | ------------------------ | ------------------------- | -------------------------- |
| 💎  | 100 ns wall time      | ✅ FILETIME API          | ⚠️ timespec, diff epoch   | ✅ §1,§5,§6 done           |
| 💎  | Monotonic counter     | ✅ QPC via TSC/HPET      | ✅ CLOCK_MONOTONIC vDSO   | ✅ §2/§4/§18, AP-sync §3   |
| 💎  | Invariant TSC detect  | ✅ CPUID 0x15            | ✅ tsc_khz calibration    | ✅ §3 -- invariant+offset  |
| 💎  | Per-CPU TSC sync      | ✅ TSC sync at INIT      | ✅ check_tsc_sync         | ⬜ §3 -- AP sync deferred  |
| 💎  | Clocksource watchdog  | ✅ HAL silent demote     | ✅ clocksource.c watchdog | ✅ §18 -- drift demotion   |
| 💎  | Ordered TSC read      | ✅ QPC abstracts rdtscp  | ✅ rdtsc_ordered LFENCE   | ✅ §3 -- rdtsc_ordered     |
| 💎  | NTP clock discipline  | ✅ W32Time service       | ✅ adjtimex / ntpd        | ✅ §17 hooks + §19 apply   |
| 💎  | HPET fallback         | ✅ when TSC unreliable   | ✅ hpet_clocksource       | ✅ §4 -- hpet.c driver     |
| 💎  | Wall clock UEFI/RTC   | ✅ GetSystemTime         | ✅ efi_get_time           | ✅ §5 -- wall_clock_init   |
| 💎  | Interrupt time        | ✅ KeQueryInterruptTime  | ✅ CLOCK_BOOTTIME         | ✅ §7 -- biased+unbiased   |
| 💎  | Timer resolution      | ✅ NtSetTimerResolution  | ✅ timer_settime NO_HZ    | ✅ §8 -- SSDT 0xF3/0xF4    |
| 💎  | Precise wall time     | ✅ PreciseAsFileTime     | ✅ CLOCK_REALTIME vDSO    | ✅ §10 -- TSC interpolated |
| 💎  | Timezone + DST        | ✅ registry TZ info      | ✅ /etc/localtime         | ✅ §11                     |
| 💎  | KUSD / vDSO time page | ✅ KUSD 0x7FFE0000       | ✅ vDSO clock_gettime     | ✅ §12 -- ISR-updated      |
| 💎  | FAT32 timestamps      | ✅ kernel32 -> FAT dir   | ✅ fat inode time         | ✅ §13 -- FILETIME-based   |
| 💎  | NTFS FILETIME         | ✅ $STANDARD_INFO        | ✅ ntfs3 current_time     | ✅ §13                     |
| 💎  | Suspend time bias     | ✅ InterruptTimeBias     | ✅ CLOCK_BOOTTIME         | ⬜ §14                     |
| 💎  | Leap second policy    | ✅ skips leap seconds    | ✅ 86400 s/day            | ✅ documented + tested     |
| 💎  | NTP adjustment        | ✅ W32tm + SetSystemTime | ✅ adjtimex syscall       | ✅ ke_ntp_adjtime hooks    |
| ⭐  | Fixed 10 MHz QPC      | ⚠️ varies by hardware    | ❌ no fixed-freq API      | ✅ §9 -- 10 MHz fixed      |
| ⭐  | Coarse time API       | ⚠️ implicit KUSD         | ⚠️ ktime_get_coarse       | ✅ explicit Ke*Coarse      |

> **After §1–§15:** Impossible OS matches Windows NT exactly on FILETIME semantics, QPC, interrupt time, timer resolution, precise time, timezone handling, KUSD time updates, suspend bias, and filesystem timestamp accuracy.
> **§9** locks `QueryPerformanceFrequency` to 10 MHz (FILETIME ticks/second), making it constant and hardware-independent -- Windows still returns variable hardware frequencies and apps must handle this; Linux has no equivalent fixed-frequency API.
> **§16** provides a clean `KeQuerySystemTimeCoarse()` API that neither Windows nor Linux explicitly exposes as a named kernel function -- drivers and hot-path code get a documented O(1) cached-read path.

## Unit Tests

> Wire into `test_runner_init()` via `test_register_time()` (XREF: `00-infrastructure/TODO-03-kernel-test-harness.md`).
> Boot tests run with `debug=1` or `test=1` in boot.conf.

- [ ] Create `src/kernel/test/test_time.c` with:
  - `filetime_from_unix_seconds(0)` returns `116444736000000000ULL` (epoch offset)
  - `filetime_to_unix_seconds(116444736000000000ULL)` returns `0`
  - `filetime_from_unix_seconds(1)` returns `116444736010000000ULL` (1 second = 10M ticks)
  - Round-trip: `filetime_to_unix_seconds(filetime_from_unix_seconds(N)) == N` for N = 0, 1000, 1700000000
  - `filetime_to_dos_datetime` on known FILETIME produces correct DOS date and time words
  - `filetime_from_dos_datetime` round-trips back to the original FILETIME (within 2-second FAT32 resolution)
  - `filetime_from_rtc` on a known `rtc_time` struct produces the expected FILETIME
  - `filetime_from_efi_time` on a known `efi_time` struct produces the expected FILETIME
  - `mono_ns()` returns monotonically increasing values across two consecutive calls
  - `mono_clock_source_name()` returns one of `"TSC"`, `"HPET"`, or `"LAPIC"` (not NULL)
  - `KeQuerySystemTime` returns a plausible FILETIME (year 2024+ encoded)
  - `KeQuerySystemTime` called twice ~1 ms apart returns increasing values
  - `NtQueryPerformanceCounter` returns non-zero, monotonically increasing value
  - `KeQueryInterruptTime` returns non-zero, monotonically increasing value
  - `KeQueryUnbiasedInterruptTime` returns value <= `KeQueryInterruptTime` (no suspend bias yet)
  - `KeQuerySystemTimePrecise` returns value >= `KeQuerySystemTime` (interpolation adds precision, never subtracts)
  - `KeQuerySystemTimeCoarse` returns a plausible FILETIME (may lag precise by up to one tick)
  - `NtQueryTimerResolution` returns minimum <= current <= maximum
  - `filetime_to_local` with `bias_minutes = -300` subtracts 5 hours from UTC FILETIME
  - `filetime_from_local` is inverse of `filetime_to_local` for same timezone
  - `filetime_to_string` produces ISO 8601 format string with `T` and `Z` markers
  - `filetime_from_unix_seconds(1483228799)` produces a value where `filetime_to_string` shows `23:59:59` (not `:60`, leap second policy)
- [ ] Register in `test_runner_init()`: `test_register_time()`
- [ ] Commit: `"test: add time and FILETIME management test suite"`

## Verification

- [ ] `bash scripts/build.sh clean` → `tail -1 build/build.log` → `=== BUILD OK ===`
- [ ] `filetime_from_unix_seconds(0)` returns `116444736000000000ULL`
- [ ] `filetime_from_efi_time()` on a known `efi_time` struct produces the correct FILETIME
- [ ] Boot log shows time source (`TSC`, `HPET`, or `LAPIC`) and wall clock seed value
- [ ] `KeQuerySystemTime()` called twice 1 second apart returns values differing by ~`10000000` (1 s at 100 ns resolution)
- [ ] `NtQuerySystemTime` from ring 3 returns `STATUS_SUCCESS` and a plausible UTC FILETIME (year 2024+)
- [ ] `NtQueryPerformanceCounter` returns monotonically increasing values across repeated calls
- [ ] `NtQueryPerformanceFrequency` returns `10000000` (fixed 10 MHz)
- [ ] `KeQueryInterruptTime()` increases monotonically across calls
- [ ] `KeQueryInterruptTimePrecise()` has sub-tick precision (differs from coarse by < one tick period)
- [ ] `NtSetTimerResolution(5000, TRUE, &actual)` returns `STATUS_SUCCESS` and `actual <= 5000`
- [ ] `NtQueryTimerResolution` reports minimum <= current <= maximum
- [ ] `KeQuerySystemTimePrecise()` returns sub-microsecond precision timestamps
- [ ] KUSER_SHARED_DATA `InterruptTime` at offset 0x008 advances over time (user-mode read, no syscall) -- page mapped, ISR updates wired
- [ ] KUSER_SHARED_DATA `SystemTime` at offset 0x014 matches `NtQuerySystemTime` within one tick -- page mapped, ISR updates wired
- [ ] FAT32 directory entry timestamps after file write show current date/time in local time, not zero
- [ ] NTFS `$STANDARD_INFORMATION` timestamps after file create show current UTC FILETIME, not zero
- [ ] klog entries carry an ISO 8601 timestamp prefix
- [ ] `ke_ntp_adjtime()` with a +500 ms phase offset advances the wall clock by 500 ms within the slew window
- [ ] Commit: `"kernel: time -- FILETIME, wall clock, QPC, interrupt time, timer resolution, timezone, and filesystem timestamps"`
