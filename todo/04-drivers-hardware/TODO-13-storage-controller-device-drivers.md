---
schema_version: 1
id: storage-controller-device-drivers
domain: 04-drivers-hardware
status: active
title: "TODO-13 -- Storage Controller & Removable Media Drivers"
---

# TODO-13 -- Storage Controller & Removable Media Drivers

> **Goal:** Complete post-boot storage-controller coverage beyond the boot-critical NVMe/USB path: AHCI/SATA parity, ATA/ATAPI cleanup, VirtIO-blk production polish, SD/eMMC/SDHCI, USB card readers, optical/media devices, multipath identity, health reporting, and safe surprise removal. Filesystem semantics stay in `05-storage-filesystems`; this TODO owns the hardware block-device drivers.
> **Current state:** The tree has AHCI, ATA, NVMe, USB MSC, and a large VirtIO-blk implementation. Boot-critical NVMe and USB ownership moved to `01-boot-platform`. There is no single driver-domain owner for non-boot storage controller parity, removable card readers, optical devices, storage health, or block-device driver diagnostics.

## Inputs

- [`src/kernel/drivers/ahci/`](../../src/kernel/drivers/ahci/)
- [`src/kernel/drivers/ata.c`](../../src/kernel/drivers/ata.c)
- [`src/kernel/drivers/virtio/`](../../src/kernel/drivers/virtio/)
- [`src/kernel/drivers/blkdev.c`](../../src/kernel/drivers/blkdev.c)
- -> XREF: `../01-boot-platform/TODO-16-nvme-storage.md` -- boot-critical NVMe baseline
- -> XREF: `../01-boot-platform/TODO-17-xhci-usb-boot.md` -- boot-critical USB MSC baseline
- -> XREF: `TODO-01-pci-pcie-pnp-resource-manager.md` -- device enumeration, hot-plug, and resources
- -> XREF: `05-storage-filesystems` -- partitions and filesystems consume registered block devices

## Outcome

- Every storage controller registers through a common block-device driver contract.
- AHCI, ATA/ATAPI, VirtIO-blk, SD/eMMC, USB readers, and optical devices have explicit support boundaries.
- Storage health and removal state are visible to Device Manager, Registry, and logs.

## Implementation Order

| Priority  | Order | Deliverable                                         | Depends On      | Status |
| --------- | :---: | --------------------------------------------------- | --------------- | :----: |
| Parity    |   1   | Storage driver capability matrix                    | existing blkdev |  [ ]   |
| Parity    |   2   | AHCI/SATA parity completion                         | §1              |  [ ]   |
| Parity    |   3   | ATA/ATAPI and optical media path                    | §1              |  [ ]   |
| Parity    |   4   | VirtIO-blk production integration                   | §1, TODO-01     |  [ ]   |
| Parity    |   5   | SDHCI/eMMC/SD card driver                           | TODO-01         |  [ ]   |
| Parity    |   6   | USB card-reader and multi-LUN policy                | TODO-10         |  [ ]   |
| Parity    |   7   | Storage identity, health, and SMART/NVMe log bridge | §2-§6           |  [ ]   |
| Parity    |   8   | Surprise removal and media-change events            | §2-§6, TODO-01  |  [ ]   |
| Exclusive |   9   | Unified storage driver diagnostics report           | §7              |  [ ]   |
| Parity    |  10   | VM and bare-metal storage matrix                    | §1-§9           |  [ ]   |
| Parity    |  11   | VirtIO-blk offline state is total                   | §10             |  [ ]   |
| Parity    |  12   | The ATA boot probe times its reset                  | none            |  [ ]   |
| Parity    |  13   | One place decides every ATA wait and reset          | §12             |  [ ]   |

## 1. Storage Driver Capability Matrix

**Release:** 1

- [ ] Document which driver owns AHCI, ATA, ATAPI, NVMe advanced, VirtIO-blk, SDHCI/eMMC, USB MSC, and card readers.
- [ ] Define common `blkdev_driver_caps_t` flags.
- [ ] Commit: `"drivers/storage: capability matrix"`

## 2. AHCI/SATA Parity Completion

**Release:** 1

- [ ] Audit NCQ, hot-plug, port reset, error recovery, FIS receive, and MSI mode against existing AHCI files.
- [ ] A drive put back after it was taken out is seen again, and no connection change is handled in the interrupt
  - `ahci_irq_body` skips a port that is not active, so `ahci_hotplug_check` never sees the insertion and PxIS of that port stays set; removal also leaves `ncq_closed` at 1
  - A link that drops and comes back while removal stops the engine sends a cache flush from the interrupt, which can wait: it belongs in the thread as well
  - `ahci_hotplug_insert` waits up to 3 s for BSY and runs IDENTIFY in the interrupt: both belong in a thread, as the registry write already is (`ahci_tell_port`)
  - Done when a removal and an insertion fed to the interrupt handler over fixture registers leave the port active and `Event` at `Inserted`; found by the review of 02-kernel-core/TODO-14 section 14
- [ ] Add power-management callbacks for link state and suspend/resume.
- [ ] Commit: `"drivers/ahci: complete SATA parity path"`

## 3. ATA/ATAPI and Optical Media

**Release:** 1

- [ ] Support ATAPI inquiry/read for CD/DVD ISO media.
- [ ] Surface media-change events for optical drives.
- [x] ATA cache flush is a checked durability barrier: a FLUSH CACHE or write ending in ERR or DF fails and the ata0 blkdev registers a flush (`ata_command_result`, `ata_flush`; shipped by 02-kernel-core/TODO-12 section 44)
- [ ] An ATA transaction test runs through a fake register backend: a write paused after drive select, a contending flush, the upper LBA bits kept and the channel handed over on release
  - From 02-kernel-core/TODO-12 section 44's round (P3): `test_ata_channel_serializes` proves only that a held gate refuses; the driver writes real ports, so the interleaving needs a register indirection first.
- [ ] Commit: `"drivers: ATA and ATAPI media support"`
- [ ] Move IDE sectors with string port I/O (`rep insw`, `rep outsw`) instead of one `inw` a word, then with bus-master DMA where the controller has it
  - Measured 2026-12-15: booting from an IDE disk in QEMU takes 73 s on KVM and 5 s on TCG, since each word is a VM exit; VirtualBox guests with an IDE disk hit the same
- [ ] Boot the image from an IDE disk in the smoke matrix: no leg has one today, so the PIO driver never runs against a controller
  - Include one read left in its data phase, so the channel reset of `02-kernel-core/TODO-12` section 44 runs for real; done by hand on KVM and TCG on 2026-12-15

## 4. VirtIO-blk Production Integration

**Release:** 1

- [ ] Register VirtIO-blk through the central PnP driver model.
- [ ] Expose feature negotiation, queue count, flush/discard/zoned support, and health state.
- [ ] Gate VirtIO-blk registry exposure + tuning reads (`blk_init.c` Reg* calls) behind a post-`registry_init()` `SUBSYS_REGISTRY` hook -- they run in Phase 2 before the registry exists, losing HKLM exposure (consumer: `02-kernel-core/TODO-01 §4`).
- [ ] A resize of a VirtIO disk that has no interrupt is noticed: the disk's size is read again from time to time, or before an I/O past a limit.
  - A resize is told by the configuration interrupt alone. A test resizes a disk on the polled path, and one between the probe and the registration.
- [ ] A VirtIO disk follows each change of its configuration (`virtio_blk_handle_config_change()` and `virtio_blk_config_irq()` in `src/kernel/drivers/virtio/blk_core.c`)
  - A size that would not read twice alike is read again later, outside the interrupt, for a device that does not tell again.
  - A disk that asks for a reset takes no request until it is recovered.
  - A change of `min_io_size` or the alignment alone is taken too.
  - Tests: unstable reads and then a larger size; a request after the reset is asked for; a change of `min_io_size` alone.
- [ ] The probe of a disk whose `GET_ID` times out asks it for nothing more that is optional (`src/kernel/drivers/virtio/blk_init.c`, `GET_LIFETIME` and the zone report)
  - Test: a disk with `F_LIFETIME` that acknowledges its queue reset and completes nothing is never sent `GET_LIFETIME`, and holds up the next controller by one timeout.
- [ ] One deadline a request in every polling mode of `src/kernel/drivers/virtio/blk_io.c`, set when it is submitted
  - Today adaptive polling counts five million pauses, and the hybrid spin comes on top of the five-second wait.
  - Test: a spin window longer than the deadline does not put off recovery.
- [ ] No completion interrupt for a request that polls the ring, and no `virtio_irq_flags`, which nothing reads
- [ ] Commit: `"drivers/virtio-blk: PnP integration"`

## 5. SDHCI/eMMC/SD Card Driver

**Release:** 1

- [ ] Detect PCI SDHCI controllers and ACPI-enumerated eMMC devices.
- [ ] Implement command, data, ADMA2, voltage, card detect, and write-protect handling.
- [ ] Commit: `"drivers: SDHCI and eMMC block driver"`

## 6. USB Card Readers and Multi-LUN

**Release:** 1

- [ ] Ensure USB multi-LUN devices expose each card slot as a separate block device.
- [ ] Add media-change polling or interrupt-driven update where available.
- [ ] Commit: `"drivers: USB card reader multi-LUN policy"`

## 7. Storage Identity and Health

**Release:** 1

- [ ] Normalize serial/model/firmware/capacity across AHCI, NVMe, VirtIO, USB, SD, and ATAPI.
- [ ] Add SMART/NVMe health log bridge where hardware supports it.
- [ ] Commit: `"drivers/storage: identity and health API"`

## 8. Surprise Removal and Media Change

**Release:** 1

- [ ] Mark devices removed before dispatching new I/O.
- [ ] Unblock pending I/O with deterministic errors.
- [ ] Notify VFS and Device Manager.
- [ ] Commit: `"drivers/storage: surprise removal handling"`

## 9. Diagnostics Report

**Release:** 1

- [ ] Add `storage-devices` shell output and BlackBox storage inventory.
- [ ] Include queue mode, interrupt mode, health, media, and last error.
- [ ] Commit: `"drivers/storage: diagnostics report"`

## 10. Tests

**Release:** 1

- [ ] QEMU matrix: AHCI disk, IDE CD-ROM, VirtIO-blk, USB card reader fixture, SDHCI where supported.
- [ ] Bare-metal: SATA SSD, NVMe SSD, SD reader, USB card reader.
- [ ] Commit: `"test: storage controller driver matrix"`

## 11. VirtIO-blk Offline State Is Total

**Release:** 1

> **Spawned-by:** root

> Origin: the review of 01-boot-platform TODO-03 section 25 (Q95). Since 2026-12-03 an offline device refuses every read before the prefetch layer is consulted.

-> XREF: `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md` §22 (a timed-out request's memory while its device cannot be stopped)

**Design:** n/a -- driver internals, nothing drawn.

- [ ] Drop the prefetch and merge buffers when `virtio_blk_take_offline` runs, so no layer holds data for an offline device.
- [ ] A driver test seam that takes a stand-in device offline and asserts a cached and an uncached read both fail, without touching the live C: device.
- [ ] Commit: `"virtio: an offline device holds no cached data"`

**Test checkpoint:** `make test-storage` passes with the offline-read test.

---

## 12. The ATA Boot Probe Times Its Reset

**Release:** 1

> **Spawned-by:** section 3 (split)

> **User impact:** on a machine with an IDE disk and no ACPI PM timer, the disk can be missing after a boot.

**Design:** n/a -- driver internals, nothing drawn.

- [ ] The boot probe's reset is timed, or no status is read after it: `ata_init` ignores `ata_soft_reset` failing for want of a counter
  - Found by Astra 2026-12-16 (P2, `src/kernel/drivers/ata.c` `ata_init`). With no ACPI PM timer before `mono_clock_init`, SRST is released without its 5 us hold and status is read inside the 2 ms after it, so a real disk can be missed.
  - Use the loader's calibrated TSC rate when there is no PM timer, or probe later. Tests cover `ata_init` with no counter and with one that stops.
- [ ] Commit: `"ata: the boot probe times its reset before it reads a status"`

**Test checkpoint:** `make test-storage` passes, with `ata_init` run against no counter and a counter that stops.

---

## 13. One Place Decides Every ATA Wait and Reset

**Release:** 1

> **Spawned-by:** root

> **User impact:** an IDE disk that fails or is pulled out can hold up every other request to that channel for as long as 5 seconds each time.

Section 47 of `02-kernel-core/TODO-12` had five performance findings in a row on `src/kernel/drivers/ata.c`, each a way out of a wait that the fix before it had not covered. Each is fixed, but the rules still stand in six loops.

-> XREF: `todo/02-kernel-core/TODO-12-native-api-ssdt.md` §47 (the fixes so far)

**Design:** n/a -- driver internals, nothing drawn.

- [ ] One function takes the phase of a command, the status read and the time left, and says: read again, done, or failed, with the state the channel is left in
- [ ] Every loop that reads the status goes through it, the boot probe and the reset included, and nothing else sets `s_ata_channel_state`
- [ ] A test walks every phase with every kind of status (busy, ready, data asked for, error with and without data, 0, 0xFF) and checks the answer, the next state and the reads spent
- [ ] A bus left floating (0xFF) that stays so is told from a busy disk by the other task file registers, so a disk that is gone does not cost each command its whole time
- [ ] A write or a flush the disk is still busy with keeps its time to end, and the time others wait for the channel meanwhile is bounded and logged
- [ ] A transfer names its direction: `ata_transfer` takes a null read buffer for a write and would send WRITE SECTORS; it refuses anything but one buffer, with a test that no command is sent (P3 from §47)
- [ ] Commit: `"ata: one function decides every wait and reset"`

**Test checkpoint:** `make test-storage` passes with the table test, and it fails for each row whose answer is changed.

---

## OS Comparison

| Priority  | Feature               | Windows              | Linux          | Impossible OS |
| --------- | --------------------- | -------------------- | -------------- | ------------- |
| Parity    | AHCI/SATA             | storahci             | libata/ahci    | TODO-13 §2    |
| Parity    | SD/eMMC               | sdstor               | sdhci/mmc      | TODO-13 §5    |
| Parity    | Storage health        | Storage Spaces/SMART | smartctl/sysfs | TODO-13 §7    |
| Exclusive | Unified driver report | scattered tools      | sysfs/dmesg    | TODO-13 §9    |

