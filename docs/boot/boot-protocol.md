<!-- docs: covers=todo/01-boot-platform/TODO-01-boot-protocol-abi-handoff.md sources=include/kernel/boot_info.h,src/boot/uefi/boot_info_mirror.h,src/boot/uefi/bootx64.c,src/kernel/main/boot_hw.c,tools/boot-info-manifest reviewed=2026-12-09 -->
# Boot Protocol Reference

> Canonical reference for the Impossible OS bootloader to kernel
> handoff ABI. Pairs with:
>
> - [`boot-info-fields.md`](boot-info-fields.md): per-field ownership matrix (which subsystem reads each field, which consumer validates it).
> - [`boot-protocol-changelog.md`](boot-protocol-changelog.md): `BOOT_INFO_VERSION`-keyed history of every schema change with owning TODO section + commit.
> - [`include/kernel/boot_info.h`](../../include/kernel/boot_info.h): C contract (struct layout + version macro + validator prototypes).
> - [`src/boot/uefi/boot_info_mirror.h`](../../src/boot/uefi/boot_info_mirror.h): bootloader mirror of the struct, kept byte-identical with the kernel header.
>
> This document describes **what the handoff looks like, when each field is valid, and how to populate a minimal supported version**. Field-by-field semantics live in `boot-info-fields.md`.

## 1. Layout at a Glance

```
Physical address 0x10000  ────┐
                              │
        struct boot_info {    │  <-- bootloader writes here before jumping
          struct boot_info_header header;   (offset 0, 8 bytes)
          ... all ABI fields ...            (v26: see boot_info.h sizeof for total)
        }                     │
```

- **Handoff base**: `BOOT_INFO_PHYS_ADDR = 0x10000`.
- **Version gate**: `BOOT_INFO_VERSION = 26` (current; this prose is updated alongside every bump but the authoritative live value lives in [`include/kernel/boot_info.h`](../../include/kernel/boot_info.h) and [`src/boot/uefi/boot_info_mirror.h`](../../src/boot/uefi/boot_info_mirror.h) -- check the changelog for the field-level history).
- **Magic gate**: `BOOT_INFO_MAGIC = 0x49504F53` (`"IPOS"`, little-endian).
- **Size gate**: `sizeof(struct boot_info)` is ABI-pinned via `_Static_assert`. The kernel refuses any handoff whose `header.size` does not equal this exact value.
- **Early map bound**: `BOOT_INFO_EARLY_MAP_END` is the bootloader's 4 GiB identity map. The kernel rejects handoff pointers outside `[0x1000 .. BOOT_INFO_EARLY_MAP_END)`.

The mirror in `src/boot/uefi/boot_info_mirror.h` uses UEFI typedefs (`UINT8`, `UINT64`, etc.) while the kernel header uses freestanding `kernel/types.h` typedefs (`uint8_t`, `uint64_t`). The physical byte layout is identical; the `_Static_assert`s on both sides enforce this, and the [Generated ABI Manifest](../../todo/01-boot-platform/TODO-01-boot-protocol-abi-handoff.md#2-generated-abi-manifest-and-offset-fingerprint) tooling (`tools/boot-info-manifest/`) emits a canonical SHA-256 fingerprint that must match between the two compilation units.

## 2. Lifecycle

```
  UEFI firmware
      │
      ▼
  [BOOTX64.EFI entry]  ─── parse boot.conf, load kernel ELF, populate
                             g_boot_info at 0x10000, sample timing.exit_bs
      │
      ▼
  [ExitBootServices]  ─── UEFI Boot Services protocol handles invalidate
      │                     (up to 4 attempts refreshing mmap/rt_mmap on
      │                     stale map keys; fatal halt on exhaustion);
      │                     RuntimeServices and EfiLoaderData regions survive
      │
      ▼
  [Final handoff seal] ── snapshot final FPDT, write timing.kernel_jump,
                            write header magic + version + size, seal
                            body_crc32c via boot_handoff_seal_bytes(),
                            then jump to kernel without further payload writes
      │
      ▼
  [Kernel entry (`boot_phase0` in `src/kernel/main/boot_hw.c`)]
      │       │
      │       ├── boot_info_validate_addr(mbi, size, BOOT_INFO_EARLY_MAP_END)
      │       │       reject NULL, misaligned, out-of-map, wrap
      │       │
      │       ├── boot_info_validate_base(mbi)
      │       │       reject handoff base != BOOT_INFO_PHYS_ADDR before reading
      │       │
      │       ├── Single-copy sizeof(struct boot_info) into kernel's g_boot_info
      │       │   (closes post-EBS TOCTOU with <512 B stack frame and zero extra .bss)
      │       │
      │       ├── boot_version_classify(&g_boot_info.header, sizeof(struct boot_info), &fault)
      │       │       reject magic/version/size drift, zero-scrub g_boot_info,
      │       │       emit POST16_HANDOFF_BAD_{PTR,MAGIC,VERSION,SIZE} (port 0x80
      │       │       0xF0..0xF3), suppress untrusted UART I/O, and
      │       │       halt via boot_version_render_fatal -> boot_halt
      │       │       (framebuffer and serial are unavailable until a handoff
      │       │       is validated).
      │       │
      │       ├── boot_info_validate_body(&g_boot_info, sizeof(struct boot_info), &obs, &exp)
      │       │       verify Castagnoli CRC-32C over the entire header.size
      │       │       copy (with body_crc32c zeroed); mismatch zero-scrubs
      │       │       g_boot_info, emits POST16_HANDOFF_BAD_BODY (0xF4), suppresses
      │       │       untrusted UART I/O, records LOG_ERROR naming the body
      │       │       CRC-32C, and halts via boot_halt before any consumer
      │       │       reads a field.
      │       │
      │       ├── boot_payload_validate(&g_boot_info)
      │       │       reject overlapping / malformed payload_descriptors[]
      │       │
      │       ├── (later in phase 0) uefi_runtime_init()
      │       │       SetVirtualAddressMap, wire GetVariable/SetVariable
      │       │
      │       └── pmm_init()
      │               walk mmap, mark free, then
      │               boot_reserved_populate_from_info(&g_boot_info, &err)
      │               boot_reserved_check_payloads_disjoint(...) x4
      │               boot_reserved_apply() (apply reservations to bitmap)
      │
      ▼
  [Phase 1/2/3 hardware bring-up + subsystem init]
      │
      └── late Phase 3 in `src/kernel/main/boot_desktop.c`:
            hw_dump_write_file()              --> X:\Diag\hwdump.txt
            boot_reserved_blackbox_dump()     --> X:\Diag\boot-reserved.json
            boot_version_blackbox_transcribe() --> X:\Diag\boot-proto-fault.txt
                                                     (only if a PRIOR caller
                                                      with uefi_runtime
                                                      already live persisted
                                                      a fault record to
                                                      NVRAM; today that is
                                                      section 13 anti-
                                                      rollback when it
                                                      ships -- the Phase 0
                                                      stale-loader path
                                                      does not produce
                                                      such a record)
```

Every validator above is defined in [`include/kernel/boot_info.h`](../../include/kernel/boot_info.h) or [`include/kernel/boot_version.h`](../../include/kernel/boot_version.h). The validators run BEFORE any consumer reads `g_boot_info` fields beyond the header, so downstream code can rely on invariants (no overlap, no range wrap, packed prefix, etc.).

## 3. Pointer Validity

Pointer fields inside `struct boot_info` fall into four classes:

| Class | Examples | Validity window |
|---|---|---|
| **Bootloader-owned transient** | Addresses below 1 MiB, `BootServices`-era handles | Dead at ExitBootServices. `struct boot_info` MUST NOT store any of these. |
| **RuntimeServices-survived** | `uefi_runtime_services`, every `rt_mmap[].phys_addr` | Valid across EBS. The kernel calls `uefi_runtime_init()` then `SetVirtualAddressMap()` to rebind RT pointers to kernel virtual addresses. |
| **EfiLoaderData** | USB DMA pages, TPM event log copy, typed payload descriptors, UKI `.initrd`/`.recovery`/`.modules` copies, scratchpad base | Survives EBS but is reclaimable by PMM unless added to the `boot_reserved` table (see the [Handoff Memory Ownership section](../../todo/01-boot-platform/TODO-01-boot-protocol-abi-handoff.md#6-handoff-memory-ownership-and-pmm-reservation-table)). Bootloader sets `BOOT_PAYLOAD_FLAG_RESERVED` on any descriptor whose bytes must not be reclaimed. |
| **Framebuffer MMIO** | `fb.addr` | Survives EBS. The kernel maps it write-combining in its MMIO window in Phase 0 (`fb_vram_map()`), before the loader's identity map is retired. |

The kernel never trusts a pointer until the matching validator has run. `boot_info_validate_addr()` covers the `struct boot_info` itself; `boot_payload_validate()` covers every payload descriptor range; `boot_reserved_populate_from_info()` covers every retained region (including USB DMA pages, TPM log, framebuffer, runtime memory regions, and payload descriptors with `FLAG_RESERVED`) -- with one deliberate exception, and it inverts what the flag means to a consumer. Since 2026-08-29 the pass SKIPS pinning a `BOOT_PAYLOAD_RANDOM_SEED` descriptor whose declared `length` fails `boot_seed_length_reservable()`, even though `FLAG_RESERVED` is set (`src/kernel/mm/boot_reserved.c`), because reserving an attacker-declared span permanently starves the PMM and kills the boot in `heap_init` instead of degrading. So `FLAG_RESERVED` is a PRODUCER's request, not proof the kernel honored it: every consumer of a length-bounded type must apply the same predicate before dereferencing, or it reads memory nothing pinned. Extending that per-type length contract to the other eight payload types is [`TODO-01` section 28](../../todo/01-boot-platform/TODO-01-boot-protocol-abi-handoff.md#28-per-type-payload-length-contract-before-reserving).

Since 2026-11-08 the pass also declines any payload whose range is not memory the kernel may read: `boot_reserved_range_backing()` refuses a range that ends beyond the 4 GiB identity map, intersects any memory-map entry outside the readable types (loader, boot-services and runtime code and data, conventional, ACPI reclaim and NVS), or has a byte no entry describes. Map type 15 is admitted only for the sealed warm-update extent, because it is also `EfiUnacceptedMemoryType`. A truncated map is checked against the entries it carries and an absent map refuses every payload; there is no fallback to the PMM ceiling, which sizes the bitmap from the highest RAM endpoint and so passes every hole below it. So a 1 from `boot_reserved_payload_is_pinned()` means the range is map-described readable RAM inside the identity map; it does not promise the range is inside `pmm_get_total_frames()` ([`TODO-01` section 30](../../todo/01-boot-platform/TODO-01-boot-protocol-abi-handoff.md#30-handoff-memory-claims-must-match-what-pmm-actually-tracks)).

The UKI signed-payload copies (`boot_info.uki_*_addr` / `_size`, v14) are pinned by the same pass under the same backing rule, as `BOOT_RESERVED_UKI_PAYLOAD` entries, and only on a handoff carrying `BOOT_FLAG_INVOKED_VIA_UKI`. Before 2026-11-08 they were never pinned, so the PMM could hand out the frames of a signed `.initrd` as soon as it initialised. Ask `boot_reserved_uki_payload_is_pinned()` before reading one ([`TODO-02` section 16](../../todo/01-boot-platform/TODO-02-uefi-hardening-secureboot.md#16-signed-initrd--recovery--module-pe-sections-in-uki)).

## 4. Minimum Supported Handoff

A third-party bootloader that wants to invoke Impossible OS must populate the fields below at `0x10000` BEFORE jumping to the kernel ELF entry point. Anything not in these tables can be left zero (the kernel's validators accept zero as "absent" and reject only structurally-invalid values), with one important exception below: the capability classification in `caps_present` / `caps_degraded` is a Phase 0 hard requirement for v7+ handoffs because `boot_caps_validate` halts on any known capability bit left unclassified.

### Required (kernel halts via Phase 0 validator if wrong)

| Field | Type | Requirement |
|---|---|---|
| `header.magic` | `uint32_t` | Must equal `BOOT_INFO_MAGIC = 0x49504F53`. |
| `header.version` | `uint16_t` | Must equal the `BOOT_INFO_VERSION` the kernel was built against. |
| `header.size` | `uint16_t` | Must equal `sizeof(struct boot_info)` for that version. |
| `body_crc32c`, `_body_crc_pad` (v26+) | `uint32_t` each | `body_crc32c` MUST equal the Castagnoli CRC-32C (reflected `0x82F63B78`) over all `header.size` bytes of `struct boot_info` with `body_crc32c` zeroed during computation (`_body_crc_pad` set to 0 and covered by the CRC). Computed as the final write before jumping to the kernel; mismatch halts in `boot_phase0` before any consumer reads a field. |
| `caps_present`, `caps_degraded` (v7+) | `uint64_t` each | Every bit in `BOOT_CAP_MASK_KNOWN` MUST be classified as present (the loader populated the underlying field) OR degraded (the loader could not populate it and the kernel must use a fallback). A bit set in NEITHER halts via `boot_caps_validate`, except `PANIC_PAGE`, where it means the page was not claimed. A bit set in BOTH also halts. `caps_required` may be zero; if non-zero, every required bit must be in `caps_present`. The native UEFI loader at `src/boot/uefi/bootx64.c` populates this block explicitly; alternate adapters that leave it zero will halt regardless of the rest of their handoff. |
| `boot_path`, `boot_reason`, `boot_media_role` (v8+/v17+) | `uint32_t` each | Non-zero decision record (`BOOT_PATH_*`, `BOOT_REASON_*`, `BOOT_MEDIA_ROLE_*`). Minimum valid tuple: `BOOT_PATH_NORMAL` (1), `BOOT_REASON_NORMAL` (1), `BOOT_MEDIA_ROLE_NORMAL` (1). `boot_decision_validate()` halts in Phase 0 if any of the three is 0 (`UNKNOWN`/`UNSET`). |
| `selection_reason`, `selected_entry_id` (v19+) | `uint32_t`, `char[64]` | Why the loader chose the entry it booted, and that entry's id. `selection_reason` MUST be in `BOOT_SELECTION_STORE_DEFAULT` (1) .. `BOOT_SELECTION_UNKNOWN_BOOTCURRENT` (9); `BOOT_SELECTION_UNSET` (0) halts Phase 0 (Rule 9). `selected_entry_id` MUST be NUL-terminated within its 64 bytes and non-empty, except that it is empty exactly when the reason is `BOOT_SELECTION_FALLBACK_STORE_INVALID` (8) (Rule 10). A loader with no boot store of its own writes `BOOT_SELECTION_FALLBACK_STORE_INVALID` and an empty id; the tested minimum is `BOOT_SELECTION_STORE_DEFAULT` with id `"def"`. |
| `kstack_base`, `kstack_size`, `kstack_guard_size` (v24+) | `uint64_t`, `uint32_t`, `uint32_t` | Loader-owned below-4-GiB page-aligned kernel boot stack: `kstack_size` MUST be a 4 KiB multiple in `[BOOT_KSTACK_MIN_SIZE .. BOOT_KSTACK_MAX_SIZE]` (`132 KiB` = `128 KiB` usable + `4 KiB` guard, up to `1 MiB` inclusive; the native loader allocates `256 KiB`), `kstack_guard_size == BOOT_KSTACK_GUARD_BYTES` (`4096`) at base, clear of low 1 MiB, kernel image, and user PT window, and pre-filled with `BOOT_KSTACK_POISON`. Both fields are physical. The loader MUST invoke `kernel_main` via a SysV AMD64 `call` from the 16-byte-aligned stack top through the direct map (`MM_HHDM_BASE + kstack_base + kstack_size`, a writable alias the handoff page tables must map), leaving `RSP % 16 == 8` at entry; an RSP on the physical identity address is outside the run `boot_stack_init()` checks. `boot_stack_init()` halts at the first handoff consumer if invalid. |
| `mmap[]` + `mmap_count` | `struct boot_mmap_entry[]`, `uint32_t` | Usable physical memory map (`1 <= mmap_count <= BOOT_MMAP_MAX_ENTRIES`): non-empty entries MUST be sorted by ascending physical `base_addr`, non-overlapping, and non-wrapping, with sufficient conventional RAM for `pmm_init()` to place its frame bitmap and satisfy early allocations. Out-of-order, overlapping, wrapping, or zero-entry maps halt in `pmm_init()`. |
| `esp_size_mb`, `esp_filesystem_type`, `esp_type_guid_valid` (v11+) | `uint32_t`, `uint8_t`, `uint8_t` | Bootloader's pre-load ESP integrity attestation. The native UEFI loader populates these via `esp_integrity_check()` before `load_kernel()`. The kernel currently logs them but does not halt on zero today; future attestation consumers WILL halt on `esp_type_guid_valid=0`, so adapters SHOULD populate honestly even if the values are best-effort. |

### Required for full UEFI parity (degrades cleanly if absent)

These fields are required by a native UEFI loader that wants every Impossible OS feature (GOP splash, desktop, `GetVariable`/`SetVariable` for POST-codes and anti-rollback NVRAM, etc.). A non-UEFI adapter may zero any of them; the kernel degrades each one separately with a klog warning instead of halting.

| Field | Type | Purpose | Degraded behavior when zeroed |
|---|---|---|---|
| `fb.addr`, `fb.pitch`, `fb.width`, `fb.height`, `fb.bpp`, `fb.pixel_format` + `fb_available=1` | `struct boot_framebuffer` | Linear GOP framebuffer for the kernel splash and desktop. | `fb_available=0` puts the kernel in headless mode: no splash, no desktop, serial still works. Supported path. |
| `uefi_runtime_services` + `uefi_rt_available=1` | `uintptr_t`/`uint8_t` | EFI RuntimeServices table pointer (must point at a RUNTSERV-signature table). Needed for `GetVariable` / `SetVariable` / `GetTime`. | `uefi_runtime_init()` returns `BOOT_DEGRADED` and logs the limitation. POST-code NVRAM writes, anti-rollback reads, and RT time calls become no-ops; kernel boots without them. |

### Optional (consumed if populated)

| Field | Purpose | If absent |
|---|---|---|
| `rt_mmap[]` + `rt_mmap_count` | UEFI runtime memory regions for SVAM. | Kernel degrades RT services; logs warning. |
| `tpm_event_log` + `tpm_event_log_size` + `tpm_available` | Measured boot event log from `EFI_TCG2_PROTOCOL`. | TPM measurement is unavailable. |
| `usb_controller` + `usb_devices[]` | xHCI handover state (DCBAA, scratchpad, DMA pages). | Kernel re-enumerates USB with higher latency. |
| `payload_descriptors[]` + `payload_count` | Typed payloads (module / initrd / recovery_image; see [Module and initrd Handoff Contract](../../todo/01-boot-platform/TODO-01-boot-protocol-abi-handoff.md#5-module-and-initrd-handoff-contract)). Must pass `boot_payload_validate()`: packed prefix, no overlap, no range wrap. | No modules loaded. |
| `boot_device_*`, `uefi_boot_*` | Boot device identification and BootOrder inspection. | Kernel uses the default drive search path. |
| `timing.*` | FPDT and TSC timestamps for boot timeline diagnostics. | Timeline starts at kernel entry. |
| `config` (boot.conf parsed form) | Runtime configuration knobs: debug, verbose, test_suite, etc. | The kernel has NO fallback for this field today: `boot_phase0` consumes whatever bytes were handed off. A zeroed `config` gives `serial_debug=0`, `splash_timeout=0`, `deferred=0`, `utest_isolation=0`, etc., which differs from the native UEFI loader's `boot_config_defaults()` (applied in-loader BEFORE parsing boot.conf). Third-party loaders SHOULD populate `config` with the same defaults the UEFI loader emits (see `src/boot/uefi/bootx64.c::boot_config_defaults`) unless they deliberately want the zeroed values. |

### Writer contract

The bootloader MUST:

1. Allocate `struct boot_info` at physical address `0x10000` (either a fixed allocation or ensure it lands there via AllocatePages + memmove).
2. `efi_memset(g_boot_info_ptr, 0, sizeof(struct boot_info))` before populating any field. This guarantees every unused slot is zero (a required precondition for `boot_payload_validate()`'s NONE-empty-slot invariant, and for every `*_count` field that is read without a prior store).
3. Populate the boot-services-era fields (config, framebuffer, ACPI/SMBIOS, devices, payloads, memory map, runtime map, decision record, kernel boot stack), sample `timing.exit_bs = boot_rdtsc()` immediately before the first `ExitBootServices()` attempt, and call `ExitBootServices()` (the native loader sizes one pool buffer from `GetMemoryMap` with descriptor headroom; on a stale map key, `EFI_INVALID_PARAMETER`, it reads the map again into that same buffer with no allocation in between, refreshes `mmap` and `rt_mmap`, and retries, up to 4 attempts in all; any other status, or 4 failures, halts via `boot_fatal()`). The PT_LOAD destination check, when the kernel's pages could not be claimed, reads the map the same way: there is no static map buffer and no grown copy. The boot stack and handoff page come from the firmware's own allocator (one AllocateMaxAddress below 4 GiB, after the kernel's pages are claimed); a run in the low 1 MiB, the kernel image or the user page-table window is given back and the boot halts with the reason. The buffer is sized once with room to spare, and the last read before ExitBootServices must leave eight spare descriptors in it, or the boot halts with the reason while the error screen still works: the retry never frees or allocates pool, because UEFI 2.8 allows only GetMemoryMap there (the Linux EFI stub keeps the same eight slots). The boot halts if a firmware event grows the map past that room.
4. After `ExitBootServices()` succeeds, finish post-EBS telemetry (final FPDT snapshot and `timing.kernel_jump = boot_rdtsc()`), write the header block (`header.magic = BOOT_INFO_MAGIC`, `header.version = BOOT_INFO_VERSION`, `header.size = sizeof(struct boot_info)`), and seal the handoff via `boot_handoff_seal_bytes()` (zero `body_crc32c` and `_body_crc_pad`, compute Castagnoli CRC-32C over all `header.size` bytes, store the digest in `body_crc32c`). No field of `struct boot_info` -- including `timing.*` -- may be mutated after `body_crc32c` is stored, or `boot_phase0()` will refuse the handoff on CRC-32C mismatch. Then set `RSP` to the 16-byte-aligned stack top through the direct map (`MM_HHDM_BASE + kstack_base + kstack_size`; the `boot_info` fields stay physical), zero `RBP`, and invoke `kernel_main` via a SysV AMD64 `call` (so the pushed return address leaves `RSP % 16 == 8` at entry) with `UEFI_BOOT_MAGIC` in `rdi` and `BOOT_INFO_PHYS_ADDR` in `rsi`.

Failure modes: magic drift, version drift, and size drift each halt with a dedicated fault-class line via `boot_version_render_fatal()`. Structural field drift (e.g. rt_mmap entry with wrapping length) halts via the downstream validator with its own class-specific klog. See [boot-protocol-changelog.md](boot-protocol-changelog.md) for which version introduced each field.

## 5. Example: Native UEFI path

The canonical bootloader is [`src/boot/uefi/bootx64.c`](../../src/boot/uefi/bootx64.c). Follow the flow from `efi_main` through to `jump_to_kernel` for a concrete reference implementation. The last step runs from [`handoff.asm`](../../src/boot/uefi/handoff.asm), which the loader copies into one page below 4 GiB before ExitBootServices: it disables interrupts, moves to the reserved kernel boot stack, loads the loader's page tables, checks the direct map and calls the kernel, so the loader image itself may sit anywhere in memory. Firmware that hands off with five-level paging active (CR4.LA57) is refused before ExitBootServices with the reason on screen. The mirror struct at [`src/boot/uefi/boot_info_mirror.h`](../../src/boot/uefi/boot_info_mirror.h) is the bootloader-side view; it is regenerated by hand when the kernel header gains a field (the [ABI manifest and mirror drift checker](../../todo/01-boot-platform/TODO-01-boot-protocol-abi-handoff.md#3-full-bootloaderkernel-mirror-drift-checker) tooling catches any drift before build completes).

## 6. Compatibility Matrix for Alternate Adapters

| Adapter | Required payloads | Required capability flags | Required provenance fields | Supported |
|---|---|---|---|---|
| **Native UEFI (`BOOTX64.EFI`)** | All of `mmap`, `fb`, `uefi_runtime_services` | none (all v6+ features) | `boot_device_*`, `uefi_boot_*`, `timing.*`, `config` | ✅ Canonical |
| **Multiboot2 / GRUB legacy path** | (parser deleted) | (parser deleted) | (parser deleted) | ❌ Retired -- policy = `unsupported` per [`docs/boot/alt-boot.md`](alt-boot.md). Parser source (`src/kernel/multiboot2_parse.c`), header (`include/kernel/multiboot2.h`), 32-bit entry stub (`src/boot/entry.asm`), Multiboot2 header asm (`src/boot/multiboot2_header.asm`), and `src/boot/grub.cfg` were deleted under the [Alternate Boot Protocols TODO-08](../../todo/01-boot-platform/TODO-08-alternate-boot-protocols.md) deprecation gate. Re-opening requires restoring files from git history. |
| **PXE / HTTP boot** | `payload_descriptors[]` with `BOOT_PAYLOAD_NETWORK_CONFIG` | reserved for [Network PXE/HTTP boot](../../todo/01-boot-platform/TODO-25-network-pxe-http-boot.md) | [Network provenance section](../../todo/01-boot-platform/TODO-25-network-pxe-http-boot.md#6-boot_info-network-provenance) | ⬜ Planned; alternate adapters should target the [Alternate Boot Protocols](../../todo/01-boot-platform/TODO-08-alternate-boot-protocols.md) TODO for this path. |
| **Secure Launch (TrenchBoot / TXT / SKINIT)** | `payload_descriptors[]` with `BOOT_PAYLOAD_TPM_EVENT_LOG` | reserved for `drtm_entry_pcr` etc. (see [Attestation Report Export](../../todo/01-boot-platform/TODO-13-tpm-measured-boot-attestation.md#9-attestation-report-export)) | DRTM measurement metadata | ⬜ Planned; forward-compat fields are reserved in the attestation report. |
| **Warm kernel update (KHO-style)** | `payload_descriptors[]` preserving in-memory state | [Warm kernel update handoff ABI](../../todo/01-boot-platform/TODO-01-boot-protocol-abi-handoff.md#14-warm-kernel-update-handoff-abi) slot | KHO state region | ⬜ ABI reserved. |

Every adapter column above references the owning TODO by capability name and anchor link rather than numeric section reference. The matrix is deliberately short. Failure semantics differ by layer:

- **Header drift** (magic / version / size mismatch): the kernel halts via `boot_version_render_fatal` with a full observed-vs-expected diagnostic. No degraded path.
- **Payload drift** (overlapping / wrapping / unknown-required payload descriptors): the kernel halts via `boot_payload_validate` with a per-descriptor error class.
- **Optional field absence** (framebuffer, runtime services, USB state, TPM log, payloads): the kernel degrades per subsystem with a klog warning. The Multiboot2 row above is retired -- the parser was deleted under the alt-boot `unsupported` policy.

An adapter that populates every field in the [Section 4 Required table](#required-kernel-halts-via-phase-0-validator-if-wrong) (sealing `body_crc32c` with `_body_crc_pad = 0` as its final write and invoking `kernel_main` via a SysV AMD64 `call` from the aligned direct-map top `MM_HHDM_BASE + kstack_base + kstack_size` so `RSP % 16 == 8` at entry) while leaving only the optional fields zeroed is a supported degraded boot; the "fail closed" behavior is scoped to the required Phase 0 validators (header drift, body CRC-32C mismatch, stack geometry, decision record, unclassified caps bits, usable memory map, overlapping payloads) and NOT to the optional feature surface (framebuffer, runtime services, USB state, TPM log -- each degrades independently with a klog warning when its capability bit is set degraded).

## 7. See Also

- [`boot-info-fields.md`](boot-info-fields.md): per-field matrix (ownership, consumer, validator, version-added).
- [`boot-protocol-changelog.md`](boot-protocol-changelog.md): schema changelog keyed by `BOOT_INFO_VERSION`.
- TODO-01 domain index: [`todo/01-boot-platform/INDEX.md`](../../todo/01-boot-platform/INDEX.md) (implementation-tracking source of truth).
- [`tools/boot-info-manifest/`](../../tools/boot-info-manifest/): kernel + mirror manifest emitters and drift detector.

This protocol reference is stable: schema-layer changes bump `BOOT_INFO_VERSION` and get a changelog row; documentation-only edits (new examples, clarified prose) do NOT bump the version.
