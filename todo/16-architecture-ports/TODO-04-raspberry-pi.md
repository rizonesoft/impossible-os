---
schema_version: 1
id: raspberry-pi
domain: 16-architecture-ports
status: active
title: "TODO-04 -- Raspberry Pi 3, 4 and 5"
---

# TODO-04 -- Raspberry Pi 3, 4 and 5

> **Goal:** One image on a card turns a Raspberry Pi 4 or 5 into a full Impossible OS computer, with desktop, storage, network, sound and updates, and a Pi 3 into a basic one, with a table that says plainly what each board can do.

> [!NOTE]
> Asked for in [issue 13](https://github.com/rizonesoft/impossible-os/issues/13) and planned on the operator's word of 2026-12-22. It stands on the [abstraction layer](TODO-01-arch-abstraction-layer.md) and the [AArch64 port](TODO-02-aarch64-kernel-port.md): what every ARM machine needs is built there, and only what a Pi adds is built here.
>
> The operator's decision of 2026-12-23: the Pi 4 and 5 are fully supported; the Pi 3 is basic, if it works, and never holds up the other two. What only a Pi 3 needs is in §29, and no other section waits for it.

## Inputs

- -> XREF: `16-architecture-ports/TODO-01` §1-§5, `16-architecture-ports/TODO-02` §1-§8 and §10 -- the port this file extends
- `src/kernel/dtb.c`, `include/kernel/dtb.h` -- header check and node count of a device tree today
- `src/kernel/firmware_platform.c` -- the choice between ACPI and a device tree
- `src/boot/uefi/bootx64.c` -- the loader whose shared parts §2 moves out
- `raspberrypi/linux` branch `rpi-6.12.y`, `bcm2837.dtsi`, `bcm2711.dtsi`, `bcm2712.dtsi`, `rp1.dtsi` -- facts only: its code is GPL-2.0-only and is never copied
- QEMU `docs/system/arm/raspi.rst` -- what `raspi3b` and `raspi4b` model

## Outcome

- The same kernel file starts on the Pi 4 and 5 from one image, and on the Pi 3 when §29 is done
- Keyboard, mouse, storage, network and sound work without a manual step
- An update that fails brings the old system back by itself
- The site says what works on which board, from one table the tests read too

## Implementation Order

| ⭐  | Order | Deliverable                                                    | Depends On                                                                     | Status |
| --- | :---: | -------------------------------------------------------------- | ------------------------------------------------------------------------------ | :----: |
| 💎  |   1   | §1 Boards and support levels                                   | --                                                                             |  [ ]   |
| 💎  |   2   | §2 Pi loader: from the board's firmware to `boot_info`         | §1, `16-architecture-ports/TODO-02` §1, §2                                     |  [ ]   |
| 💎  |   3   | §3 Emulated Pi 4 in the build, CI and boot matrix              | §2, `16-architecture-ports/TODO-02` §10                                        |  [ ]   |
| 💎  |   4   | §4 Device tree as a source for the device manager              | §2                                                                             |  [ ]   |
| 💎  |   5   | §5 Interrupts: GIC-400                                         | §4, `16-architecture-ports/TODO-02` §3                                         |  [ ]   |
| 💎  |   6   | §6 Starting the cores: spin tables beside PSCI                 | §5, `16-architecture-ports/TODO-02` §6                                         |  [ ]   |
| ⭐  |   7   | §7 ARMv8.0 base, newer features found at run time              | §3, `16-architecture-ports/TODO-02` §8                                         |  [ ]   |
| ⭐  |   8   | §8 DMA without cache coherency, address limits, bounce buffers | §4, `04-drivers-hardware/TODO-04` §3                                           |  [ ]   |
| 💎  |   9   | §9 Firmware mailbox: board, memory, clocks, power              | §4, §8                                                                         |  [ ]   |
| 💎  |  10   | §10 First screen: the desktop on the firmware's framebuffer    | §9                                                                             |  [ ]   |
| 💎  |  11   | §11 SD card: controllers, speed, removal, power loss           | §8, §9, `04-drivers-hardware/TODO-13` §5                                       |  [ ]   |
| 💎  |  12   | §12 PCI Express of the Pi 4 and 5, NVMe on the Pi 5            | §5, §8, `04-drivers-hardware/TODO-01` §2, `04-drivers-hardware/TODO-08` §3, §5 |  [ ]   |
| 💎  |  13   | §13 RP1: the Pi 5's input and output chip                      | §12, `04-drivers-hardware/TODO-20` §7                                          |  [ ]   |
| 💎  |  14   | §14 USB: VL805, RP1's controllers                              | §12, §13, `04-drivers-hardware/TODO-10` §1, §5, §9                             |  [ ]   |
| 💎  |  15   | §15 Wired network: GENET, Cadence GEM                          | §8, §13, §14, `07-networking/TODO-01` §5, `04-drivers-hardware/TODO-10` §11    |  [ ]   |
| 💎  |  16   | §16 Wi-Fi: the boards' Broadcom and Cypress chips              | §11, `04-drivers-hardware/TODO-15` §1, §3                                      |  [ ]   |
| 💎  |  17   | §17 Bluetooth over the serial line                             | §9, §16, `04-drivers-hardware/TODO-16` §1                                      |  [ ]   |
| 💎  |  18   | §18 Own display output: HDMI modes, two screens, hot plug      | §10, `04-drivers-hardware/TODO-17` §1, §6                                      |  [ ]   |
| 💎  |  19   | §19 Graphics acceleration with V3D                             | §8, §18                                                                        |  [ ]   |
| 💎  |  20   | §20 Sound: HDMI and the audio jack                             | §8, §18, `04-drivers-hardware/TODO-18` §1                                      |  [ ]   |
| 💎  |  21   | §21 Clock, heat, fan, under-voltage, restart and shutdown      | §9, §13, `04-drivers-hardware/TODO-03` §2                                      |  [ ]   |
| ⭐  |  22   | §22 Memory and speed budgets on 1 GB and 2 GB                  | §3, §10, `10-platform-services/TODO-14` §6                                     |  [ ]   |
| 💎  |  23   | §23 The card image: build, first start, checksum, writing it   | §2, §11                                                                        |  [ ]   |
| ⭐  |  24   | §24 Updates that can go back                                   | §23                                                                            |  [ ]   |
| 💎  |  25   | §25 ARM64 Windows programs run natively                        | §7, `16-architecture-ports/TODO-02` §7, `10-platform-services/TODO-07` §7      |  [ ]   |
| 💎  |  26   | §26 x64 and x86 Windows programs by translation                | §25                                                                            |  [ ]   |
| 💎  |  27   | §27 Proof on real boards                                       | §6, §15, §21, §23                                                              |  [ ]   |
| 💎  |  28   | §28 Pages: supported boards, installing, limits                | §1, §23                                                                        |  [ ]   |
| ⭐  |  29   | §29 The Pi 3, basic                                            | §5, §6, §10, §11, §14, §15, §18, §19, §22, `04-drivers-hardware/TODO-10` §11   |  [ ]   |

---

## 1. Boards and Support Levels

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

Which boards count, and what "supported" promises for each, decided before any code so nobody guesses later. Order of work: Pi 4, then Pi 5, then Pi 3. The Pi 4 and 5 aim at "complete". The Pi 3 aims at "usable", is called basic, and holds up neither (operator, 2026-12-23).

- [ ] Write `docs/ports/raspberry-pi.json`: every model of the Pi 3, 4 and 5 families (Compute Modules and the 400, 500 and Zero 2 W named as in or out) with its SoC, memory sizes, stepping and board revision codes
- [ ] Define three levels: starts (serial and screen), usable (storage, keyboard, mouse, network), complete (sound, Wi-Fi, Bluetooth, own display output, updates); each level lists the sections that must be done
- [ ] The file gives each board its aim: complete for the Pi 4 and 5 families, usable for the Pi 3 family, which the table and the page call basic; a test fails when a section other than §29 names a Pi 3 as a condition of its own
- [ ] Generate the table on the docs page from that file, so the site, the loader's board check and the tests read one list
- [ ] Check each hardware fact this file relies on against the Arm manuals and the Raspberry Pi documents, and correct the section that states it
- [ ] Commit: `"docs: Raspberry Pi boards and support levels"`

**Test checkpoint:** the docs page shows the generated table, and an unknown board revision fails the table's test. Test on: WSL2 dev host.

## 2. The Pi Loader

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

The board's own firmware loads a 64-bit image from the first FAT partition. That image is a small loader of ours sharing code with the UEFI loader, so all three boards start one way. Community UEFI firmware stays a second test route for Pi 3 and 4, not the base, because its Pi 5 port is no longer maintained.

- [ ] Build `kernel8.img` from `src/boot/rpi/`: Linux arm64 image header, load address `0x200000`, position independent, clears its own `.bss`; `config.txt` sets `os_check=0` for the Pi 5
- [ ] First serial line before anything that can fail: PL011 or mini UART on the Pi 4, the three-pin UART10 at `0x107d001000` on Pi 5
- [ ] Trust nothing about the registers at entry that the loader cannot verify itself: no document states what the Pi 5 firmware leaves there, and §27 reads it on a board
- [ ] Go from EL2 to EL1 (and accept EL1), with caches and the MMU set up from a known state whatever the firmware left
- [ ] Move the file reading, boot.conf, kernel loading and checks both loaders need into shared sources under `src/boot/`; neither loader keeps a copy
- [ ] Read the device tree the firmware passes: memory, reserved ranges, initial file system, command line; refuse a tree that is not whole with a message on serial
- [ ] Hand over the same `boot_info`, with the device tree's address and the board revision; bump `BOOT_INFO_VERSION` in both headers if a field moves
- [ ] Add a fuzz target and seeds for the loader's device tree reading (`tools/fuzz/`)
- [ ] Commit: `"boot: Raspberry Pi loader"`

**Test checkpoint:** QEMU `raspi4b` reaches the kernel's first log line through `kernel8.img`; a cut-off device tree stops with its message. Test on: WSL2 dev host (QEMU).

## 3. The Emulated Pi in the Test Matrix

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

QEMU models the Pi 3 (`raspi3b`) and the Pi 4 (`raspi4b`), and has no Pi 5. The Pi 5's own parts are proved with recorded register fixtures until a board runs them (§27).

- [ ] `scripts/setup.sh` installs and version-checks `qemu-system-aarch64`; the CI image carries the same version
- [ ] Add a `raspi4b` leg to `scripts/test-smoke-matrix.sh`, and run the kernel suites on it; the `raspi3b` leg comes with §29
- [ ] CI builds the Pi image on every push that touches shared or ARM code
- [ ] Write down what each machine model lacks, next to the test that is skipped for it, so a green leg is never read as more than it proves
- [ ] Add a fixture kind for a device model in C: register reads and writes recorded from a document or a board, replayed under a driver
- [ ] Commit: `"test: emulated Raspberry Pi 4 in the matrix"`

**Test checkpoint:** the matrix prints the `raspi4b` leg, and a broken Pi loader turns CI red. Test on: WSL2 dev host (QEMU).

## 4. The Device Tree as a Source of Devices

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

No Pi describes itself through ACPI on its own firmware. `src/kernel/dtb.c` checks the header and counts nodes today; it reads no properties. `virt` and other ARM machines use the same code, so it holds nothing specific to the Pi.

- [ ] Read properties, `reg`, `ranges`, `dma-ranges`, `interrupts`, `interrupt-parent`, `interrupt-map`, `clocks`, `resets` and phandles, with every length checked against the block it lies in
- [ ] Translate a device's address through each bus above it, and give each device its memory and interrupt resources in the same shape ACPI and PCI devices have
- [ ] Match drivers on `compatible`, most specific first, and skip nodes whose `status` is not okay
- [ ] Set up the firmware platform choice so ACPI, device tree or both is one recorded decision (`src/kernel/firmware_platform.c`)
- [ ] Fuzz the property and address reading, with the boards' real trees as seeds; record their source and licence
- [ ] Add tests: overlapping ranges, a loop of phandles, a depth over the limit, a zero-length `reg`
- [ ] Commit: `"kernel: devices from the device tree"`

**Test checkpoint:** the suite reads the Pi 4's and Pi 5's trees and lists the same devices as `dtc` prints; the fuzz target runs clean for its time. Test on: WSL2 dev host (QEMU).

## 5. Interrupt Controllers of the Three Boards

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

Pi 4 and 5 have a GIC-400 (GICv2). Pi 3 has none: `bcm2836-l1-intc` per core and `bcm2836-armctrl-ic` for the devices. The general interface and GICv3 belong to `16-architecture-ports/TODO-02` §3, and the Pi 3's own controllers to §29.

- [ ] GICv2 back end: distributor, CPU interface, priorities, software interrupts between cores
- [ ] Chained controllers through one interface, for the PCI Express and RP1 controllers of §12 and §13
- [ ] Choose the back end from the device tree, never from the board's name
- [ ] Add tests: priority masking, an interrupt sent to one chosen core, a spurious interrupt, a disabled line that stays silent
- [ ] Commit: `"arch: GICv2 interrupt controller"`

**Test checkpoint:** timer, serial and between-core interrupts arrive on `raspi4b` and `virt` with both GIC versions. Test on: WSL2 dev host (QEMU).

## 6. Starting the Cores

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

The device trees of Pi 3 and 4 start their cores through a spin table; the Pi 5 uses PSCI. PSCI belongs to `16-architecture-ports/TODO-02` §6.

- [ ] Spin-table start: write the entry address to the release address the tree gives (the firmware's stub waits on `0xd8` to `0xf0`), clean it to memory (the waiting core has its caches off), then wake it
- [ ] Read each core's `enable-method`; one core with an unknown method is left off and named in the log, the others start
- [ ] A core that does not answer in time is reported and left out of the online mask
- [ ] Give the spin-table memory to the reserved list, so it is never handed out while a core still waits in it
- [ ] Commit: `"arch: spin-table core start"`

**Test checkpoint:** four cores online on `raspi4b`, and with one release address made wrong three start and the fourth is named. Test on: WSL2 dev host (QEMU).

## 7. One Kernel for ARMv8.0 and Newer

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

The Pi 3 and 4 cores are ARMv8.0, the Pi 5's is newer. One kernel is built for the oldest and finds the rest at run time; `16-architecture-ports/TODO-02` §9 cannot be proved on a Pi, as none has its newest features.

- [ ] Build the kernel and the programs for the ARMv8.0 base, and read the feature registers once per core; a feature counts only when every core has it
- [ ] Atomic operations use the newer single instructions where present and the exclusive pairs otherwise, patched once at start
- [ ] A build check disassembles the kernel and refuses an instruction newer than the base outside code marked for it
- [ ] AES and SHA in software that takes the same time for any key, for cores without the instructions; measure disk encryption and hashing with it on `raspi4b` and write the numbers down
- [ ] Apply the errata workarounds the A53, A72 and A76 need, chosen by core revision, each with its Arm document number
- [ ] Commit: `"arch: ARMv8.0 base with run-time features"`

**Test checkpoint:** the same kernel file boots on `cortex-a53`, `cortex-a72` and `cortex-a76`, and a newer instruction added by hand fails the build. Test on: WSL2 dev host (QEMU).

## 8. Device Memory That Is Not Coherent

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

On a PC a device sees what the processor wrote. On a Pi it may read old memory, and some devices reach only part of it. Every driver below depends on this, so it comes first. The bounce buffer manager belongs to `04-drivers-hardware/TODO-04` §3.

- [ ] Cache cleaning and invalidation by address range, rounded to the line size the core reports, in the DMA interface all drivers use
- [ ] Per-device limits and offsets from `dma-ranges` at start, never fixed in code: the Pi 4 firmware changes them by stepping (old DMA 1 GB, early PCI Express 3 GB)
- [ ] A buffer out of a device's reach goes through a bounce buffer
- [ ] Uncached memory for descriptor rings that processor and device share
- [ ] A debug mode that fills a buffer handed to a device and reports a processor that touches it before it comes back
- [ ] Go through the shared drivers (NVMe, xHCI, SDHCI) and make each use the interface; on x86-64 it costs nothing
- [ ] Add tests with a fake device that reads physical memory behind the cache, and one that reaches only the first GiB
- [ ] Commit: `"kernel: DMA for devices that are not coherent"`

**Test checkpoint:** the tests fail with the cleaning removed and pass with it; the x86-64 disk benchmark is within its usual spread. Test on: WSL2 dev host (QEMU).

## 9. The Firmware Mailbox

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

The board's firmware answers questions through a mailbox: what board this is, how much memory it has, clocks, power, temperature.

- [ ] Property calls with a time limit and one caller at a time; an answer that is short, late or an error is an error to the caller
- [ ] Board revision and serial number, memory split, and the clock, voltage and temperature readings
- [ ] Clock and power domains as the general interfaces the device tree refers to, so a driver asks for its clock without knowing the board
- [ ] Add tests with a recorded mailbox: a wrong size, a missing tag, no answer
- [ ] Commit: `"drivers: Raspberry Pi firmware mailbox"`

**Test checkpoint:** `raspi4b` prints its board, memory and clocks at start; a mailbox that never answers costs its time limit and nothing else. Test on: WSL2 dev host (QEMU).

## 10. First Screen and Console

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

The first picture uses the framebuffer the firmware sets up and draws in software, so a Pi is usable long before it has a graphics driver.

- [ ] Pi 5: its firmware gives only a fixed format at 640x480, 720p or 1080p, set in `config.txt`; find on a board how it is announced, and make §18 the way to a full-size picture
- [ ] Pi 4: ask for the framebuffer at the screen's own size; use the pitch, size and colour order that come back, never the ones asked for
- [ ] Early text before the desktop and the crash screen use it too
- [ ] Map it so writes combine, and copy with NEON
- [ ] No screen connected: start anyway, with serial and network
- [ ] Add a screenshot check to the emulated leg
- [ ] Commit: `"drivers: Raspberry Pi framebuffer"`

**Test checkpoint:** the desktop is on screen in `raspi4b`, and the screenshot matches the x86-64 one in layout. Test on: WSL2 dev host (QEMU).

## 11. The SD Card

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

The card is the system disk of most Pis. The general SDHCI driver belongs to `04-drivers-hardware/TODO-13` §5; here are the Pi 4's and 5's own controllers and what a system disk on a card needs.

- [ ] Pi 4 (`brcm,bcm2711-emmc2`) and Pi 5 (`brcm,bcm2712-sdhci`): variants of the SDHCI driver, with clock, voltage switch and tuning
- [ ] Step down to a slower mode after read errors and say so once, instead of failing the disk
- [ ] Card pulled out while running: writes stop with an error, the system says which disk is gone, and putting another card in is never mistaken for the first
- [ ] Order writes and flushes for a card that lies about its cache; run the file system's power-loss tests over a card model
- [ ] Discard freed blocks when the card supports it, and show the card's own wear report where it has one
- [ ] Measure reading, writing and small random access beside Raspberry Pi OS on the same card
- [ ] Commit: `"drivers: Raspberry Pi SD controllers"`

**Test checkpoint:** `raspi4b` starts from the card and passes the storage suites; the power-loss test finds a whole file system after every cut. Test on: WSL2 dev host (QEMU).

## 12. PCI Express and NVMe

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

The Pi 4 reaches its USB ports through PCI Express, the Pi 5 also its RP1 chip and an NVMe disk. QEMU's `raspi4b` delivers no message interrupts, so line interrupts must work as well.

- [ ] Controllers `bcm2711-pcie` and `bcm2712-pcie`: reset, link training with a time limit, windows out and in
- [ ] Configuration space the way these controllers offer it, behind the interface the PCI code already uses
- [ ] Message interrupts through the controller, and line interrupts where they do not arrive
- [ ] Bounce or limit devices to the part of memory the inbound window reaches
- [ ] NVMe on the Pi 5: start from it, with the slower link speed as the default and the faster one a setting
- [ ] Add fixtures for a link that never comes up and an empty slot
- [ ] Commit: `"drivers: Raspberry Pi PCI Express"`

**Test checkpoint:** `raspi4b` lists its bridge and the device behind it; a link that does not train is reported in under a second and start-up goes on. Test on: WSL2 dev host (QEMU).

## 13. RP1, the Pi 5's Input and Output Chip

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

On the Pi 5 the USB ports, network, pins and most small buses sit in RP1, a chip behind PCI Express. Nothing in this section can be emulated by QEMU, so it is built on fixtures.

- [ ] Find RP1 on the bus, map its window and make the device tree's children under it ordinary devices
- [ ] Its interrupt controller, chained through §5, with the acknowledge each level interrupt needs
- [ ] Clocks and resets behind the interfaces of §9
- [ ] Pins through the GPIO framework, which `04-drivers-hardware/TODO-20` §7 owns, for the Pi 4 and 5
- [ ] I2C, SPI and serial controllers of the 40-pin header on the Pi 4 and 5, so an attached board can be used by a program
- [ ] Commit: `"drivers: RP1"`

**Test checkpoint:** the fixtures show each RP1 child with the address and interrupt the device tree gives it, and a level interrupt fires once for each cause. Test on: WSL2 dev host (QEMU).

## 14. USB on the Three Boards

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

Keyboard, mouse and disks. The USB core, class drivers and hubs belong to `04-drivers-hardware/TODO-10` §1 onward; here are the controllers.

- [ ] Pi 4: xHCI behind PCI Express (VL805), with the firmware asked to load the chip's own code after a reset (mailbox tag `0x00030058`)
- [ ] Pi 5: the two DWC3 controllers in RP1, run as xHCI hosts without PCI
- [ ] The Pi 4 and 5 USB-C port: power only, and named so in the log
- [ ] Starting from a USB disk on Pi 4 and 5
- [ ] Add tests on `virt` with an emulated xHCI controller, a keyboard, a mouse and a disk attached
- [ ] Commit: `"drivers: Raspberry Pi USB controllers"`

**Test checkpoint:** type, click and copy a file from a USB disk on `virt`; the VL805 and RP1 paths pass their fixtures. Test on: WSL2 dev host (QEMU).

## 15. The Network Cable

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

The cable socket is a different chip on each board.

- [ ] Pi 4: GENET with its PHY, checksums in hardware, and rings from the uncached memory of §8
- [ ] Pi 5: Cadence GEM in RP1, sharing the PHY code
- [ ] The network address comes from the board, so it is the same after every start
- [ ] Cable out and in, half-speed links and a full receive ring recover without a restart
- [ ] Measure throughput and processor use beside Raspberry Pi OS on the same board
- [ ] Commit: `"drivers: Raspberry Pi wired network"`

**Test checkpoint:** GENET and GEM pass their fixtures, with a whole file received whose hash is right. Test on: WSL2 dev host (QEMU).

## 16. Wi-Fi

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

The Wi-Fi interface, scanning and joining belong to `04-drivers-hardware/TODO-15` §1, §3. Linux's `brcmfmac` driver is under the ISC licence, so it may be used here.

- [ ] Ship the chip firmware and regional file unmodified with their notice (`LICENCE.cypress` allows it for use with those chips); check each file's own entry first
- [ ] The settings files (`.txt`) are listed as GPL-2.0-only: ship them as separate files, never built into the kernel, or write our own from the board's documents
- [ ] SDIO on the second card controller, with the interrupt the chip raises on it
- [ ] Evaluate porting `brcmfmac` against writing our own, record the choice with its row in `src/libs/PROVENANCE.md`, and build it
- [ ] Radio channels and power follow the country the owner sets; none set means only what every country allows
- [ ] WPA2 and WPA3 in the chip where it can, in our code where it cannot
- [ ] Add fixtures for the chip's messages: a scan result with a length that lies, a lost event, a firmware crash that restarts the chip
- [ ] Commit: `"drivers: Raspberry Pi Wi-Fi"`

**Test checkpoint:** the message fixtures pass, and a chip that stops answering is restarted without taking the network code with it. Test on: WSL2 dev host (QEMU).

## 17. Bluetooth

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

The same chip speaks Bluetooth on a serial line. The Bluetooth stack belongs to `04-drivers-hardware/TODO-16` §1 onward.

- [ ] HCI over the serial controller with hardware flow control, as a transport beside USB
- [ ] Load the chip's Bluetooth code at start and raise the speed afterwards
- [ ] Say which serial controller is the console and which is Bluetooth on each board, and keep the console when both are wanted
- [ ] Share the antenna with Wi-Fi as the chip expects
- [ ] Commit: `"drivers: Raspberry Pi Bluetooth"`

**Test checkpoint:** the transport's fixtures pass: a load that fails half way leaves Bluetooth off and the console working. Test on: WSL2 dev host (QEMU).

## 18. Our Own Display Output

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

The firmware's framebuffer is one fixed picture. Our own output brings modes, a second screen and pulling the cable. The display interface and many screens belong to `04-drivers-hardware/TODO-17` §1, §6.

- [ ] The display pipeline of the Pi 4 and 5 (HVS, pixel valves, HDMI)
- [ ] Read the screen's EDID and offer its modes; fall back to a safe one when it cannot be read
- [ ] Take over from the firmware's picture without a black flash, and give it back to the crash screen
- [ ] Two screens on Pi 4 and 5, up to what the board's documents state
- [ ] Page flips on the vertical blank and the pointer on its own plane, so nothing tears
- [ ] Cable out and in, and a screen changed while running
- [ ] Colour range and depth from what the screen reports
- [ ] Commit: `"drivers: Raspberry Pi display output"`

**Test checkpoint:** fixtures of the pipeline show the registers each mode needs; a broken EDID still gives a picture. Test on: WSL2 dev host (QEMU).

## 19. Graphics Acceleration

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

The 3D unit is called V3D on the Pi 4 and 5 and is older and different on the Pi 3. Mesa's `v3d` and `v3dv` are under the MIT licence.

- [ ] Evaluate Mesa's `v3d` (OpenGL) and `v3dv` (Vulkan) on our kernel, record the choice and what it needs from us
- [ ] Kernel side: memory for the unit, its own page tables, a job queue, a time limit and a reset for a job that hangs
- [ ] One program can never read another's graphics memory: checked by a test, not assumed
- [ ] The compositor draws through it where it is faster, and keeps software drawing as the way back
- [ ] Measure frame times of the desktop with and without it
- [ ] Commit: `"drivers: V3D graphics"`

**Test checkpoint:** a job that never ends is stopped and the desktop goes on; frame times with acceleration are written down beside software drawing. Test on: WSL2 dev host (QEMU).

## 20. Sound

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

The audio interface belongs to `04-drivers-hardware/TODO-18` §1. Pi 3 and 4 have a jack; the Pi 5 has HDMI only.

- [ ] HDMI sound on the Pi 4 and 5, with the formats the screen reports
- [ ] The jack of the Pi 4 through the pulse-width controller, with noise shaping
- [ ] Pi 5: say there is no jack, and use USB, Bluetooth or HDMI
- [ ] Follow the screen: sound moves when the cable is pulled, as other audio devices do
- [ ] Add tests: no gap at a buffer's end, and no click at start and stop
- [ ] Commit: `"drivers: Raspberry Pi sound"`

**Test checkpoint:** the recorded output of a test tone has no gap; changing the output while playing does not stop the player. Test on: WSL2 dev host (QEMU).

## 21. Clock, Heat and Power

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- uses the shell's own notification, it designs nothing

A Pi slows itself down when hot, warns when its supply is weak, and on Pi 3 and 4 forgets the time when unplugged. The ordered shutdown belongs to `04-drivers-hardware/TODO-03` §2.

- [ ] Time without a clock chip: start from the last shutdown's time, never go backwards, and correct from the network before anything checks a certificate
- [ ] The Pi 5's clock through the mailbox (tags `0x00030087` and `0x00038087`), with its battery when one is fitted
- [ ] Processor speed follows load, and heat lowers it in steps before the firmware has to
- [ ] The Pi 5's fan follows temperature, quietly; a fan that stops is reported
- [ ] Weak supply: one plain notification that says what to do, and a line in the log each time it happens
- [ ] Restart and shutdown through the firmware, the hardware watchdog, and the Pi 5's power button
- [ ] Commit: `"drivers: Raspberry Pi clock, heat and power"`

**Test checkpoint:** with the recorded firmware answers, heat lowers the speed in steps and a weak supply gives one notification, not many; a start without network never shows a time before the last shutdown. Test on: WSL2 dev host (QEMU).

## 22. Memory and Speed on Small Boards

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

The smallest Pi 4 has 1 GB, and the desktop has to be pleasant there, so its use is a budget with a test and not a hope.

- [ ] Set budgets for the desktop at rest, for each program of ours and for start-up time, on 512 MB, 1 GB and 2 GB; write down how each was chosen
- [ ] Legs that fail when a budget is broken: ARM64 `virt` with 512 MB and 1 GB, and `raspi4b`, whose memory QEMU fixes at 2 GB
- [ ] The board runs at the level that `10-platform-services/TODO-14` measured and chose, with no list of boards; the Light level is proved on x86-64 first, in its §6
- [ ] Compressed memory before the page file on a card; the page file is off by default on SD
- [ ] Compare with Raspberry Pi OS and Windows 11 for ARM where it runs, on the same board
- [ ] Commit: `"test: memory and speed budgets on small boards"`

**Test checkpoint:** the 1 GB leg opens the desktop and three programs inside the budget, and the 512 MB leg starts and says which costs are lowered. Test on: WSL2 dev host (QEMU).

## 23. The Image You Write to a Card

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

The Pi's firmware files stay unmodified and may be passed on only for use on a Raspberry Pi, with their notice. So they go into an image of their own, never into the general one.

- [ ] `scripts/build-rpi-image.sh` makes one image for every supported board, the same bytes from the same sources
- [ ] Take the firmware files and device trees at a pinned version, unmodified, with their notices; rows in `src/libs/PROVENANCE.md` and `CREDITS.md`, and a check that the general image holds none of them
- [ ] First start grows the system partition to the card, survives a power cut in the middle, and makes the keys and names that must differ between machines
- [ ] Checksum and signature beside the download, and an entry the Raspberry Pi Imager can read
- [ ] Screen, keyboard layout, user and Wi-Fi can be set on the card before the first start
- [ ] The release workflow builds it, checks the card's partitions and files, starts the loader and kernel in `raspi4b`, and only then publishes; a Pi 3 result never blocks it
- [ ] Commit: `"build: Raspberry Pi card image"`

**Test checkpoint:** the loader and kernel read back from an image written to an empty card file start on `raspi4b`, and a power cut at any step of the first start is finished on the next. Test on: WSL2 dev host (QEMU).

## 24. Updates and Going Back

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

A board with no screen attached must come back by itself after an update that fails.

- [ ] Two sets of boot files chosen by `autoboot.txt`, and the firmware's one-time trial start (`tryboot`), which all models have
- [ ] A new system counts as good only after it has started, reached the desktop or the network, and said so
- [ ] The hardware watchdog brings a hung trial start back to the old set
- [ ] Firmware files on the card, and the start-up code in the Pi 4 and 5's own memory, are updated only when the owner asks, with the old version kept
- [ ] Add tests: power cut at each step of an update, and an update that never reaches the desktop. QEMU loads the kernel itself and has no `autoboot.txt` or `tryboot`, so a fixture of the firmware's choice plays that part
- [ ] Commit: `"boot: updates that go back by themselves"`

**Test checkpoint:** with the firmware fixture, an update that cannot start is back on the old system after one restart, without a person; §27 repeats it on the boards. Test on: WSL2 dev host (QEMU).

## 25. Windows Programs Built for ARM

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

Programs for Windows on ARM hold ARM64 code, so they need no translation, only our program loader and system libraries built for ARM64.

- [ ] The program loader accepts ARM64 programs on ARM64 and x64 on x86-64, and says which kind it refused
- [ ] The Windows ARM64 calling rules: `x18` holds the thread block, variable arguments, unwind data in `.pdata` and `.xdata`
- [ ] Our system libraries and the Impossible SDK's programs built for ARM64 (the SDK's own build is `impossible-sdk` `todo/09-platform/TODO-04-arm64.md`)
- [ ] ARM64EC and ARM64X files: read what they need and record what is supported
- [ ] Add tests: exceptions through frames of a real ARM64 compiler, and a program with a thread-local variable
- [ ] Commit: `"exec: ARM64 Windows programs"`

**Test checkpoint:** a console program and a window built by a stock ARM64 Windows compiler run on `raspi4b`, and an x64 program gets a plain message. Test on: WSL2 dev host (QEMU).

## 26. Windows Programs Built for PCs

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

Most Windows programs hold PC code, which an ARM core cannot run. This is what the request behind this file hopes for most, so its size is stated honestly: it is a project of its own.

- [ ] Evaluate Box64 and FEX (both MIT, both written for Linux processes) against a translator of ours: speed, memory on 2 GB, what each needs from the kernel, and memory ordering
- [ ] Measure two of them on an A72 with the same five programs before choosing
- [ ] Record the choice in `todo/answers.md` with what going back would cost
- [ ] File the work as a roadmap file of its own in this domain, with rows in the plan and the focus plan
- [ ] The supported-boards page says that PC programs do not run on a Pi, until they do
- [ ] Commit: `"todo: translation of PC programs on ARM"`

**Test checkpoint:** the measurements and the choice are recorded, the new file is in the plan, and the page states today's truth. Test on: WSL2 dev host (QEMU).

## 27. Proof on Real Boards

**Release:** later

> **Spawned-by:** root

**Needs:** bare-metal

**Design:** n/a -- it draws nothing new

Emulation proves the logic and not the hardware. This section holds only the checks that need a board; everything else is finished without one.

- [ ] Pi 4: start, desktop, keyboard, mouse, network, sound, restart and shutdown, and an hour under full load
- [ ] Pi 5: the same, with NVMe, the fan and the power button
- [ ] What only a board can show: the registers at entry, a start from the card through the firmware's own file choice, a failed update that the watchdog and `tryboot` bring back, and the budgets of §22 on a 1 GB Pi 4
- [ ] Power cut fifty times while writing, and the file system is whole each time
- [ ] Record register traces from each board and replace the fixtures that were written from documents
- [ ] A form and a script for owners who test for us: board, card, result and the log with nothing personal in it
- [ ] Commit: `"test: proof on Raspberry Pi boards"`

**Test checkpoint:** each board's list is ticked with its log kept, or the failure is filed in the section that owns it. Test on: Raspberry Pi 4 and 5.

## 28. Pages for Pi Owners

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- it draws nothing new

What an owner reads before and after writing a card.

- [ ] Supported boards, from the table of §1, with what works today and what does not
- [ ] Installing: what to buy, writing the card from Windows, macOS and Linux, the first start, what to do without a screen
- [ ] Limits in plain words: PC programs, what "basic" means for a Pi 3, no clock on Pi 3 and 4
- [ ] When it does not start: what each blink and each serial message means, and how to send us a log
- [ ] The roadmap page and the site's front page name the Raspberry Pi when the first board reaches "usable", not before
- [ ] Commit: `"docs: pages for Raspberry Pi owners"`

**Test checkpoint:** `python3 scripts/site/build.py --check` passes, and every statement of support on the pages comes from the table. Test on: WSL2 dev host (QEMU).

## 29. The Pi 3, Basic

**Release:** later

> **Spawned-by:** root

**Requested-by:** cadence/oliver-grant 1798038581700869-b62139

**Design:** n/a -- it draws nothing new

Everything that only a Pi 3 needs, last of all. "Basic" is a start, a screen, storage, keyboard and mouse, and the network cable, at the level the machine measures. A part that does not work out is named on the page of §28 as not supported, and no Pi 4 or 5 row waits for it.

- [ ] Interrupts: per-core timers and mailboxes for interrupts between cores, and the shared device controller chained behind them, through the interface of §5
- [ ] A `raspi3b` leg in `scripts/test-smoke-matrix.sh`: the loader's first line, the kernel suites, four cores from the spin table, and the desktop on screen
- [ ] Pi 3: the card sits on `brcm,bcm2835-sdhost`, which is not SDHCI and needs a driver of its own; its Arasan controller serves Wi-Fi
- [ ] USB: the DWC2 host controller as a second controller driver behind the USB core, with split transfers for slow devices behind its hub; a keyboard, a mouse and a disk in the test
- [ ] Network: the drivers for the USB chips LAN9514 (3B) and LAN7515 (3B+), each with a register fixture, as QEMU has neither; the leg downloads a file through QEMU's own USB network device and the driver of `04-drivers-hardware/TODO-10` §11
- [ ] Screen: the firmware's framebuffer with software drawing; its older display pipeline and 3D unit only if a measurement shows the desktop needs them
- [ ] On a real board when one is lent or given: the list of §27 at the basic level, within the budgets of §22 on 1 GB; the page of §28 says "not tried on a real board" until then
- [ ] Commit: `"arch: Raspberry Pi 3 at the basic level"`

**Test checkpoint:** on `raspi3b` the desktop opens three programs, and a file is copied from a USB disk and downloaded over the network. Test on: WSL2 dev host (QEMU).

---

## OS Comparison

| ⭐  | Feature                              | 🪟 Win11                     | 🐧 Linux                      | 🚀 Impossible OS          |
| --- | ------------------------------------ | ---------------------------- | ----------------------------- | ------------------------- |
| 💎  | Runs on Raspberry Pi 3, 4 and 5      | ❌ Community installers only | ✅ Raspberry Pi OS and others | ⬜ Planned -- §1-§23, §29 |
| 💎  | ARM64 Windows programs               | ✅ Native                    | ⚠️ Through Wine               | ⬜ Planned -- §25         |
| 💎  | PC programs on ARM                   | ✅ Prism translation         | ⚠️ Box64 or FEX with Wine     | ⬜ Planned -- §26 chooses |
| ⭐  | A failed update comes back by itself | ⚠️ Rollback by a person      | ⚠️ Depends on the image       | ⬜ Planned -- §24         |
| ⭐  | Memory budget tested on 1 GB         | ❌ 4 GB minimum              | ⚠️ Not tested as a limit      | ⬜ Planned -- §22         |

## Verification

- [ ] The matrix passes on `raspi4b`, and x86-64 is unchanged
- [ ] One image starts on a Pi 4 and a Pi 5 (§27), and on a Pi 3 only as far as §29 has shown
- [ ] The general image holds none of the Raspberry Pi firmware files
