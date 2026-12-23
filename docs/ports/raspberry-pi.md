<!-- docs: covers=todo/16-architecture-ports/TODO-04-raspberry-pi.md sources=src/kernel/dtb.c,src/kernel/firmware_platform.c reviewed=2026-12-23 order=4 -->
# Raspberry Pi 3, 4 and 5

## What is it?

This is the plan to run Impossible OS on the Raspberry Pi 3, 4 and 5 from one card image. The Pi 4 and 5 are to be fully supported. The Pi 3 is to be basic, if it works: a start, a screen, storage, keyboard, mouse and the network cable. Nothing of it runs today. It stands on two earlier pieces that have not started either: the [architecture abstraction layer](arch-abstraction-layer.md) and the [AArch64 kernel port](aarch64-kernel-port.md). It was asked for in [issue 13](https://github.com/rizonesoft/impossible-os/issues/13).

## How does it work?

**Today.** The kernel runs on x86-64 only. It can check the header of a device tree and count its nodes ([`src/kernel/dtb.c`](../../src/kernel/dtb.c)), and it can choose between ACPI and a device tree ([`src/kernel/firmware_platform.c`](../../src/kernel/firmware_platform.c)), but it does not read devices from the tree.

**Planned.** The board's own firmware loads a small loader of ours, which reads the device tree and starts the same ARM64 kernel on every board. Work goes in the order Pi 4, Pi 5, Pi 3, and the first two never wait for the third.

| Part | Pi 3 | Pi 4 | Pi 5 |
| --- | --- | --- | --- |
| Interrupts | Two Broadcom controllers | GIC-400 | GIC-400 |
| Starting the cores | Spin table | Spin table | PSCI |
| SD card | Broadcom `sdhost` | SDHCI (`emmc2`) | SDHCI |
| USB | DWC2 | VL805 behind PCI Express | Two controllers in RP1 |
| Network cable | USB network chip | GENET | Cadence GEM in RP1 |
| Emulated for tests | QEMU `raspi3b` | QEMU `raspi4b` | No QEMU machine: recorded fixtures, then a board |

```mermaid
flowchart LR
    FW[Board firmware] --> L[kernel8.img, our loader]
    L -->|boot_info and device tree| K[ARM64 kernel]
    K --> D[device manager]
    D --> S[SD card]
    D --> P[PCI Express]
    P --> U[USB, NVMe, RP1]
    K --> F[firmware framebuffer, desktop]
```

## What are its interfaces?

None exist yet. Planned are the loader image `kernel8.img`, the list of boards in `docs/ports/raspberry-pi.json`, device resources read from the device tree in the same shape as those from ACPI and PCI, and DMA calls that clean the cache for devices that do not see it.

## How do I use it?

There is nothing to install yet. When there is, it will be an image of its own to write to a card, separate from the general one, because the board's firmware files may be passed on only for use on a Raspberry Pi.

Windows programs built for ARM64 are planned to run directly. Programs built for PCs hold x86 code and need translation, which is a project of its own that has not been chosen yet.

## What is not implemented yet?

Everything on this page is planned.

- [Boards and Support Levels](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#1-boards-and-support-levels)
- [The Pi Loader](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#2-the-pi-loader)
- [The Emulated Pi in the Test Matrix](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#3-the-emulated-pi-in-the-test-matrix)
- [The Device Tree as a Source of Devices](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#4-the-device-tree-as-a-source-of-devices)
- [Interrupt Controllers of the Three Boards](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#5-interrupt-controllers-of-the-three-boards)
- [Starting the Cores](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#6-starting-the-cores)
- [One Kernel for ARMv8.0 and Newer](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#7-one-kernel-for-armv80-and-newer)
- [Device Memory That Is Not Coherent](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#8-device-memory-that-is-not-coherent)
- [The Firmware Mailbox](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#9-the-firmware-mailbox)
- [First Screen and Console](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#10-first-screen-and-console)
- [The SD Card](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#11-the-sd-card)
- [PCI Express and NVMe](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#12-pci-express-and-nvme)
- [RP1, the Pi 5's Input and Output Chip](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#13-rp1-the-pi-5s-input-and-output-chip)
- [USB on the Three Boards](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#14-usb-on-the-three-boards)
- [The Network Cable](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#15-the-network-cable)
- [Wi-Fi](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#16-wi-fi)
- [Bluetooth](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#17-bluetooth)
- [Our Own Display Output](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#18-our-own-display-output)
- [Graphics Acceleration](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#19-graphics-acceleration)
- [Sound](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#20-sound)
- [Clock, Heat and Power](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#21-clock-heat-and-power)
- [Memory and Speed on Small Boards](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#22-memory-and-speed-on-small-boards)
- [The Image You Write to a Card](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#23-the-image-you-write-to-a-card)
- [Updates and Going Back](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#24-updates-and-going-back)
- [Windows Programs Built for ARM](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#25-windows-programs-built-for-arm)
- [Windows Programs Built for PCs](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#26-windows-programs-built-for-pcs)
- [Proof on Real Boards](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#27-proof-on-real-boards)
- [Pages for Pi Owners](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#28-pages-for-pi-owners)
- [The Pi 3, Basic](../../todo/16-architecture-ports/TODO-04-raspberry-pi.md#29-the-pi-3-basic)

The Pi 5 cannot be emulated, so its own parts stay unproved until they run on a board.
