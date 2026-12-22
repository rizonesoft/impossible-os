<!-- docs: covers=todo/01-boot-platform/TODO-03-bootloader-error-recovery.md sources=src/boot/uefi/bootx64.c,src/boot/uefi/boot_history.c,src/boot/uefi/boot_entries_parser.c,src/kernel/main/boot_history.c,include/kernel/boot_info.h reviewed=2026-12-09 order=3 -->
# Bootloader Error Recovery

## What is it?

Bootloader error recovery is the set of `src/boot/uefi/bootx64.c` failure paths that replaced the original 15+ silent-hang points (`for (;;) hlt;`) with visible, actionable output. Almost every fatal condition now logs to serial first, persists a structured error code in UEFI NVRAM, appends to an 8-entry cross-boot history ring, renders a screen sized to whatever GOP mode the firmware actually reports, and only then resets the machine. It covers the bootloader's own hardening (ELF bounds checks, bounded `ExitBootServices` retries, kernel fallback search, serial and watchdog handling, memory map validation) as well as the pre-kernel diagnostic UX (BSOD-style screens, QR codes, NVRAM history) that ships ahead of both Windows and Linux at this boot stage. One section (24) is still open: a rejected boot-entry store notice does not yet persist across reboots or say where in the file the problem is.

## How does it work?

`boot_fatal(err_code, title, detail)` is the terminal entry point the hardening checks in `bootx64.c` funnel into. Two pre-jump refusals owned by the [boot protocol ABI roadmap](../../todo/01-boot-platform/TODO-01-boot-protocol-abi-handoff.md) use their own paths instead: an ABI mismatch between the bootloader and the kernel renders its own screen, records `ImpossibleBootProtoFault` in NVRAM and resets (`bpp_render_and_reset()`), and an anti-rollback refusal (a kernel below the persisted security floor) renders its screen and then halts with no reset, because rebooting into the same refusal would erase the only diagnostic; the operator must power-cycle and install a kernel at or above the floor (`bpp_render_rollback_and_halt()`). It logs a `[CRIT]` line to serial before anything else, so a wedged NVRAM write or GOP negotiation can never suppress the one diagnostic that always gets out. NVRAM records (`BootError`, `ImpossibleBootProtoFault`) are written only before `ExitBootServices` and only while the firmware watchdog is armed, because a `SetVariable` that never returns would otherwise keep the machine from its screen and reset. The anti-rollback check runs after `ExitBootServices`, so its refusal is shown on screen and serial but not stored; it recurs on every boot until a kernel at or above the floor is installed.

```mermaid
flowchart TD
    A[Fatal condition detected] --> B[serial CRIT log, always first]
    B --> C["nvram_write_boot_error(): BootError NVRAM variable"]
    C --> D["boot_history_append(): 8-entry ring, ring-first then cookie"]
    D --> E{"bsod_tier_for(): GOP mode vs floor"}
    E -->|">= 800x600"| F["Full graphical BSOD: icon, title, wrapped detail, QR"]
    E -->|">= 480x256, below full floor"| G["Compact tier: 4 wrapped fields + QR"]
    E -->|"no GOP or below compact floor"| H["ConOut text, or serial-only"]
    F --> I["boot_fatal_dwell(): wall-clock or Stall"]
    G --> I
    H --> I
    I --> J["ResetSystem(EfiResetCold)"]
    J -->|"absent or returned"| K["x86 reset: port 0xCF9, keyboard controller, empty-IDT triple fault"]
```

Before that terminal path, several independent hardening layers run earlier in `bootx64.c`: an ELF parser validates every `PT_LOAD` segment's file offsets and address wraparound before any byte is copied, and refuses a segment that is not linked into the high-half image window at its physical load address, aligned, inside the image's physical window and never both writable and executable (`boot_kernel_segment_linked_ok()` in [`kernel_segment.h`](../../include/boot/kernel_segment.h), so a kernel built with a stale low link stops with a named error instead of faulting at the jump), and the segments' pages are claimed by address (`claim_kernel_memory()`, all or none) before the file buffer or any memory map copy is allocated, the order the Linux EFI stub uses, so nothing the loader allocates can land on the kernel; when the claim is refused, `pt_load_destination_allowed()` checks each destination against the live UEFI memory map to name what holds it; `ExitBootServices()` is retried only on a stale map key (`EFI_INVALID_PARAMETER`), at most 4 attempts, each after the map is read again into the same pool buffer with nothing allocated in between; a missing kernel triggers a 3-path fallback search instead of an immediate halt; serial port selection prefers the ACPI SPCR table over I/O probing; and the UEFI watchdog is re-armed for 60 seconds around any operation that can take longer than that. A rejected boot-entry store (corrupt JSON, bad CRC, oversize) is deliberately non-fatal: `boot_store_reject_notice()` paints an advisory banner, dwells 8 seconds, and lets the machine boot its fallback entry, because the fallback already works and making a hand-edited config error fatal would be worse than the bug it reports.

The fatal screen holds for a fixed dwell before reset, timed by the TSC against a rate the loader measures before `ExitBootServices()`. That rate comes from the ACPI PM timer when the FADT names one as an I/O port (the extended `X_PM_TMR_BLK` port, else the legacy `PM_TMR_BLK`), from UEFI `Stall` otherwise, and is published as unknown (0) when the firmware provides neither. After `ExitBootServices()` the dwell reads no firmware clock at all: the watchdog is off by then, so a runtime `GetTime` that stalled inside firmware would hold the machine forever. Both rates are taken as measured: because `Stall` guarantees only a minimum delay, an overrun makes a sample read high, which only lengthens the dwell to a finite deadline, and a TSC that stands still for a moment makes one read low. The loader therefore publishes a rate, against either clock, only once five windows in a row, not counting one that measured nothing, agree on it to 1/32, takes their median, and publishes it as unknown when sixteen windows do not agree. One pause of either clock spoils two windows in part at most, so it never moves the rate, and neither the dwell nor a CPU startup delay is cut short by it. A memory-mapped PM timer is never read: nothing the loader can see proves such a firmware-named address readable without a fault. If the TSC stops advancing during the dwell, the dwell ends after a million identical reads, so the machine still reaches reset. When the runtime table has no `ResetSystem`, or the call returns, the loader resets the machine itself (port 0xCF9, the keyboard-controller pulse, then a triple fault through an empty IDT) instead of halting with the watchdog off. The loader reads the UEFI configuration table only through `bl_config_entries()`, which refuses a NULL, oversized or unmapped array (lint Check 44 keeps it that way), and hands the kernel only the RSDP it validated itself (`bl_acpi_rsdp()`), with the ACPI version it proved (2 only when the whole extended structure is mapped and checksummed, `boot_acpi_rsdp_usable_version()`), so a bad ACPI entry boots without ACPI, or on the RSDT, instead of faulting in the kernel. The kernel's SMBIOS reader checks the entry point and the structure table against the firmware memory map before reading them, as the RT properties and ACPI readers already did. The firmware boot performance record is copied again after ExitBootServices succeeds, so its ExitBootServices times are the ones the firmware filled in. Every firmware-published pointer the loader follows (the ACPI RSDP, XSDT/RSDT and each table, SMBIOS and FPDT) is checked mapped present under the live page tables before it is read (`boot_pt_range_present()`), so a stale table pointer reads as an absent table instead of a fault; all ACPI consumers share one walker, `bl_find_acpi_table()`. Every volume and file open in the loader goes through `boot_open_volume_checked()` / `boot_file_open_checked()`, which turn a firmware "success" with a NULL handle into an error each caller already handles (lint Check 43 refuses a raw `OpenVolume` or `Open` call).

## What are its interfaces?

| Interface | Purpose |
| --------- | ------- |
| `boot_fatal(err_code, title, detail)` | Terminal fatal path: serial, NVRAM, history ring, tiered screen, reset ([`bootx64.c`](../../src/boot/uefi/bootx64.c)) |
| `nvram_write_boot_error()` / `nvram_read_boot_error()` | Single-slot `BootError` NVRAM variable, self-repairing on malformed attrs/size when a watchdog bounds the repair ([`bootx64.c`](../../src/boot/uefi/bootx64.c)) |
| `boot_history_append()` (bootloader) / `boot_history_kernel_mark_phase3()` (kernel) | Writers for the 8-entry cross-boot history ring ([`boot_history.c`](../../src/boot/uefi/boot_history.c), [`src/kernel/main/boot_history.c`](../../src/kernel/main/boot_history.c)) |
| `boot_history_read()` / `boot_history_render()` | Kernel-side ring reader and the "Recent boot history" klog block ([`src/kernel/main/boot_history.c`](../../src/kernel/main/boot_history.c)) |
| `bsod_tier_for()`, `bsod_render_graphical()`, `bsod_render_compact()` | GOP-mode-aware error screen tier selection and renderers ([`bootx64.c`](../../src/boot/uefi/bootx64.c)) |
| `boot_store_reject_notice()`, `boot_entries_reject_cause()` | Advisory, non-fatal rejected boot-entry store banner ([`bootx64.c`](../../src/boot/uefi/bootx64.c), [`boot_entries_parser.c`](../../src/boot/uefi/boot_entries_parser.c)) |
| `boot_store_record_sync()`, `boot_store_record_intent()`, `boot_store_record_decide()` | Durable `BootStoreReject` record of a rejected store, written only on change and cleared once a searched filesystem shows the store is fine ([schema and policy](boot-error-history.md#rejected-store-record-bootstorereject)) |
| `claim_kernel_memory()` | Claims every PT_LOAD page by address before the loader allocates anything else, all or none ([`bootx64.c`](../../src/boot/uefi/bootx64.c)) |
| `pt_load_destination_allowed()` | When that claim is refused, names the firmware or loader memory a destination falls in ([`bootx64.c`](../../src/boot/uefi/bootx64.c)) |
| `BOOT_ERR_*` registry, `BOOT_ERR_REGISTRY_MAX` | Structured error code namespace in `efi.h`, currently up to `BOOT_ERR_AB_METADATA` (`0x001C`) |
| `boot_info.h` header (`magic`/`version`/`size`) | Handoff struct this file's hardening protects; canonical owner is now the [boot protocol ABI roadmap](../../todo/01-boot-platform/TODO-01-boot-protocol-abi-handoff.md) |
| `error_screen_test=1`, `firmware_quirk_disable=` in `boot.conf` | Trigger a fatal screen for visual testing without a real failure |

## How do I use it?

```bash
bash scripts/build.sh                          # rebuild bootloader + kernel together
bash scripts/test-smoke.sh                     # normal boot; asserts required/absent serial patterns
SMOKE_CORRUPT_STORE=1 bash scripts/test-smoke.sh   # asserts the store-reject notice renders and names a position, on a copied image
SMOKE_VALID_STORE=1 bash scripts/test-smoke.sh     # asserts a valid store is accepted and selected, and that the loader's policy, entry-kind, sticky and history code ran, on a copied image
SMOKE_LOWRES=1 SMOKE_ERROR_SCREEN=1 bash scripts/test-smoke.sh  # forces a sub-floor GOP mode, asserts compact tier
SMOKE_ES_SELFTEST=1 bash scripts/test-smoke.sh # error-screen oracle self-test against synthetic transcripts, boots nothing
SMOKE_EBS_FAIL=1 bash scripts/test-smoke.sh     # ebs_fail_test=2: firmware refuses all 4 ExitBootServices attempts; asserts BOOT_ERR_EXIT_BS_FAIL, the TSC-only dwell exit (exit=2) and a second boot after the cold reset
SMOKE_EBS_FAIL=1 SMOKE_EBS_NORESET=1 bash scripts/test-smoke.sh  # ebs_fail_test=3: the same, with ResetSystem treated as absent; asserts the loader's x86 reset reboots the guest
bash scripts/test-smoke-history.sh             # cascade: 3 missing-kernel boots, 1 malformed-kernel boot, 1 allocation-exhaustion boot (alloc_fail_test=1) and 1 clean boot; asserts each fatal boot's own reason in the rendered ring
bash scripts/test.sh SUITE=boot                # boot_info, history-ring, error-screen-tier unit tests
```

A normal boot's serial log shows no `[FAIL]` or `BOOT HALT` lines; a deliberately broken one (`error_screen_test=1` in `boot.conf`, or a deleted `\boot\kernel.exe`) shows a `[CRIT] BOOT FATAL (0xNNNNNNNN)` line, then on QEMU with a display, a rendered BSOD with an error code, a QR code linking `https://impossibleos.co/err/<4-hex>`, and recovery steps.

## What is not implemented yet?

- The rejected-store advisory notice (section 22) is visible on screen for 8 seconds and then gone: it bypasses `nvram_write_boot_error()` and the history ring, so a headless or absent user never learns their configured boot entry was rejected, and the failure has no position (byte offset or line) to make repair mechanical: [A Rejected Store Leaves No Trace the User Can Act On Afterwards](../../todo/01-boot-platform/TODO-03-bootloader-error-recovery.md#24-a-rejected-store-leaves-no-trace-the-user-can-act-on-afterwards).
- The error-screen smoke assertions read the bootloader's own reports of what it drew (tier, QR fit, truncation), not the rendered pixels; three degraded paths (post-EBS fatal, the compact anti-rollback refusal, the pool-exhaustion notice) have no fixture at all. A pixel-content oracle over captured `.ppm` frames is parked and owned by [Error-Screen Pixel Oracle in the boot validation certification matrix](../../todo/01-boot-platform/TODO-28-boot-validation-certification-matrix.md#12-error-screen-pixel-oracle----assert-what-was-drawn-not-what-the-loader-says-it-drew), not this file.
- Full offline recovery (a WinRE-style repair environment reachable after an unrecoverable boot failure) is out of scope here by design; it is tracked in [recovery partition roadmap](../../todo/01-boot-platform/TODO-22-recovery-partition.md).

Every other section of the roadmap file has shipped and been quality-reviewed.

## How does it compare with Windows 11 and Linux?

The parity rows (ELF bounds checking, bounded `ExitBootServices` retries, kernel fallback search, SPCR-first serial detection, watchdog re-arm, memory map validation) track what `bootmgfw.efi` and GRUB2's `efi-stub` already do, closing gaps this bootloader used to have relative to both. The exclusive rows go further than either: a graphical, QR-coded, pre-kernel BSOD (Windows only draws its stop screen once the OS is running; GRUB's rescue menu is text-only), a structured `BOOT_ERR_*` code persisted in UEFI NVRAM across reboots (neither competitor persists a bootloader-level error code), and an 8-entry cross-boot history ring for cascade failures (Windows keeps only the last 4 `BootStatusData` entries; Linux keeps none at this stage).

## See also

- [Bootloader Error Recovery & ELF Hardening roadmap](../../todo/01-boot-platform/TODO-03-bootloader-error-recovery.md)
- [Boot Error History Ring: Schema and Operator Guide](boot-error-history.md)
- [struct boot_info: Canonical Field Ownership Matrix](boot-info-fields.md)
