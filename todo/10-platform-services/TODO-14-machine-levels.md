---
schema_version: 1
id: machine-levels
domain: 10-platform-services
status: active
title: "TODO-14 -- The System Fits the Machine"
---

# TODO-14 -- The System Fits the Machine

> **Goal:** Impossible OS measures the machine it runs on and spends accordingly, so a 1 GB board, a ten-year-old PC, a virtual machine and a new desktop each feel as quick as they can be, with the same programs, settings and files on all of them.

> [!NOTE]
> The operator's decision of 2026-12-23: three levels, Light, Balanced and Full, chosen from measurements and never from the name of a board. A level changes what things cost and never what a person can do. It is planned here and in Impossible SDK; the programs hear of it when the SDK has it ready.

## Inputs

- -> XREF: `03-memory-concurrency/TODO-03` §2 -- memory pressure, the signal for "short of memory"
- -> XREF: `02-kernel-core/TODO-26` §14, §18 -- heat, the power source, Energy Saver and the power plans; the level reads them and never sets them
- -> XREF: `08-graphics-ui/TODO-18` §13 -- the materials and their fallbacks to an opaque colour
- -> XREF: `10-platform-services/TODO-06` §7 -- reduced motion, a choice of the person that every level keeps
- -> XREF: `16-architecture-ports/TODO-04` §22 -- the budgets on 1 GB and 2 GB boards, which use the levels of this file
- `scripts/test-smoke-matrix.sh` -- the 512 MB legs that start today

## Outcome

- One place decides the level, and everything that has a cost reads it there
- The same program, setting and file works at every level
- A hot, full or unplugged machine slows its extras down before it slows the person down, and comes back without flicker
- Settings shows the level, the reason, and a way to fix one

## Implementation Order

| ⭐  | Order | Deliverable                                          | Depends On                                 | Status |
| --- | :---: | ---------------------------------------------------- | ------------------------------------------ | :----: |
| 💎  |   1   | §1 Measure the machine and choose its level          | --                                         |  [ ]   |
| 💎  |   2   | §2 One source for the level, and word of each change | §1                                         |  [ ]   |
| 💎  |   3   | §3 The system's own costs follow the level           | §2, `08-graphics-ui/TODO-18` §13           |  [ ]   |
| 💎  |   4   | §4 Step down under load, and back without flapping   | §2, §3, `03-memory-concurrency/TODO-03` §2 |  [ ]   |
| ⭐  |   5   | §5 The level in Settings                             | §2, §4, `09-desktop-shell/TODO-11` §2      |  [ ]   |
| 💎  |   6   | §6 The Light level proved on a 1 GB PC               | §3                                         |  [ ]   |

---

## 1. Measure the Machine and Choose Its Level

**Release:** later

> **Spawned-by:** root

**Requested-by:** cadence/oliver-grant 1798038581700869-b62139

**Design:** n/a -- it draws nothing new

The first start measures and the later ones read the result. A board, a brand or a processor name is never an input, so an old PC and a virtual machine are judged by the same rule as a Pi.

- [ ] Measure four things: memory the system can use, processor (cores and a short fixed workload), graphics (time to fill and blend one screen) and the system disk (small random reads); each with a time limit, all together under one second
- [ ] Measure after the desktop is up, at low priority, so the start is never slower for it; until there is a result the memory size alone chooses
- [ ] One pure function turns the four results into Light, Balanced or Full and the reason; the weakest result that matters decides, and its thresholds stand in one table with where each came from
- [ ] Keep the results and the level in the registry with the hardware they belong to; measure again when memory, processor, graphics or system disk changed, or when the person asks
- [ ] A failed or impossible measurement counts as unknown, is named in the log, and never chooses Full
- [ ] Add tests: a table of recorded machines (512 MB, 1 GB, old PC, virtual machine, new PC) with the level of each, every threshold from both sides, and an unknown in each place
- [ ] Commit: `"system: measure the machine and choose its level"`

**Test checkpoint:** the 512 MB leg reports Light with memory as the reason, a 4-processor 8 GB leg reports a higher one, and a second start measures nothing. Test on: WSL2 dev host (QEMU).

## 2. One Source for the Level, and Word of Each Change

**Release:** later

> **Spawned-by:** root

**Requested-by:** cadence/oliver-grant 1798038581700869-b62139

**Design:** n/a -- it draws nothing new

Programs ask Windows about power through settings with a GUID, and get the present value at once and every change after it. The level uses that same road, so it needs no new function and a program that does not know it loses nothing.

- [ ] A power setting `GUID_IMPOSSIBLE_MACHINE_LEVEL` with a 32-bit value: 0 Light, 1 Balanced, 2 Full
  - Agreed with Impossible SDK on 2026-12-23 (`impossible/apps` 1798040496689746-7c4130). It owns the GUID and the values, in `include/impossible/machine.h`, and the OS takes them with its pin; its side is `impossible-sdk` `todo/09-platform/TODO-06-machine-levels.md`
  - The SDK registers on every system and follows the system from the first value it gets, so the present value is sent at once, also to a program that starts later
  - A value above 2 or of another length is left alone by programs, so a fourth level can come later
- [ ] Both ways to register, each with its counterpart to unregister, and the present value first
  - `RegisterPowerSettingNotification` for windows and services, with its system call; it ticks the item in `08-graphics-ui/TODO-15` §25
  - `PowerSettingRegisterNotification` and `PowerSettingUnregisterNotification` for callbacks
- [ ] An ordinary Windows program follows too: animations and transparency have one effective value beside the stored one
  - `SystemParametersInfo` returns it when `08-graphics-ui/TODO-15` §22 builds it; the person's own setting is kept untouched
- [ ] The kernel holds the level once; drivers, the compositor and the shell read that copy, and none keeps its own
- [ ] Add tests: present value on registration, one message for one change, the latest value last when a change meets the registration, none after unregistering, a program that ends without unregistering, and one that may not set the level
- [ ] Commit: `"system: the machine level as a power setting"`

**Test checkpoint:** a test program hears Light at registration and Balanced after a change, exactly once each. Test on: WSL2 dev host (QEMU).

## 3. The System's Own Costs Follow the Level

**Release:** later

> **Spawned-by:** root

**Requested-by:** cadence/oliver-grant 1798038581700869-b62139

**Design:** [`shell.md#materials`](../../docs/design/shell.md#materials)

What each level spends, in one table that the code and the page both read. Nothing a person can do is in it.

- [ ] Write the table: blur and shadows, animations, wallpaper and icon sizes kept in memory, glyph and file caches, background work (indexing, thumbnails, defragmenting), services started late; one row each, with its value at the three levels
- [ ] The compositor, the shell and the caches take their limits from that table; a limit written elsewhere is a test failure
- [ ] Light uses the opaque fallbacks the materials already have, so it looks designed and not broken
- [ ] One order of who decides, tested in every combination with the stored settings unchanged
  - First accessibility and the fallbacks a material must take (contrast theme, Energy Saver, a frame budget overrun): with reduced motion on, animations stay off at every level
  - Then what the person set: transparency turned on stays on at Light
  - Then the level's own value
- [ ] A test walks every program, setting and file type of ours at all three levels and finds the same list
- [ ] Commit: `"system: caches, effects and background work follow the machine level"`

**Test checkpoint:** the memory of the desktop at rest is lower at Light than at Full by the amount the table promises, and the list of what can be done is the same. Test on: WSL2 dev host (QEMU).

## 4. Step Down Under Load, and Back Without Flapping

**Release:** later

> **Spawned-by:** root

**Requested-by:** cadence/oliver-grant 1798038581700869-b62139

**Design:** n/a -- it draws nothing new

The chosen level is the ceiling. Heat, shortage of memory and the battery lower it for a while.

- [ ] Inputs through one interface; each says how far down it asks, and the lowest wins
  - The memory pressure level now; a thermal zone above its passive limit and Energy Saver on battery when `02-kernel-core/TODO-26` §14 and §18 build them, with fixtures until then
- [ ] Down at once, up only after the cause has been gone for a set time, one level at a time, and never above the ceiling; the times stand in the table of §3
- [ ] A change is spread out: caches shrink over several frames and no window flashes or is drawn anew for it
- [ ] A source that does not exist on this machine or stops answering asks for nothing, and the log says so
- [ ] Add tests with a clock and inputs of their own: a cause that comes and goes every second changes the level once, two causes that end in either order, a source that disappears while it asks
- [ ] Commit: `"system: step the machine level down under load and back"`

**Test checkpoint:** filled memory lowers the level within a second, freed memory brings it back once after the wait, and no frame in between is late for it. Test on: WSL2 dev host (QEMU).

## 5. The Level in Settings

**Release:** later

> **Spawned-by:** root

**Requested-by:** cadence/oliver-grant 1798038581700869-b62139

**Design:** [`shell.md#settings-and-control-panel-frame`](../../docs/design/shell.md#settings-and-control-panel-frame), [`controls.md#cards-and-settings-rows`](../../docs/design/controls.md#cards-and-settings-rows)

A person sees what the system chose and why, and can decide otherwise. The name on the page keeps it apart from the power plan, which also has a "Balanced".

- [ ] On the System page: the level now, the reason in one sentence ("Light, because this PC has 1 GB of memory"), and what was measured
- [ ] Choose: automatic, or one of the three fixed; a fixed level is kept across starts, and the page warns once when it is above what was measured
- [ ] While stepped down the page says so with the cause ("Balanced for now: the PC is hot"), also for a fixed level
- [ ] "Measure again" runs §1 and shows the result
- [ ] The same from the command line, read and set, for scripts and support
- [ ] Add tests: each state's text, a fixed level after a restart, keyboard use and the screen reader's names
- [ ] Commit: `"settings: show and choose the machine level"`

**Test checkpoint:** screenshots of the page at each level, automatic, fixed and stepped down, match their references. Test on: WSL2 dev host (QEMU).

## 6. The Light Level Proved on a 1 GB PC

**Release:** later

> **Spawned-by:** root

**Requested-by:** cadence/oliver-grant 1798038581700869-b62139

**Design:** n/a -- it draws nothing new

The Light level needs no Raspberry Pi to be proved: an x86-64 machine with 1 GB shows it now, long before the ARM port. `16-architecture-ports/TODO-04` §22 takes its budgets from here.

- [ ] A leg with 1 GB and 2 processors beside the 512 MB ones in `scripts/test-smoke-matrix.sh`: it starts the desktop at Light and opens three programs
- [ ] Budgets for that leg, each with how it was chosen: memory of the desktop at rest, start-up time, time to the first frame of a program; a broken budget fails the leg
- [ ] The same three programs do the same work on the 512 MB leg, slower at worst
- [ ] Give the scoreboard of `15-installer-release/TODO-04` §10 a 1 GB configuration beside a light Linux desktop; Windows 11 needs 4 GB, so all three are compared at 4 GB and up
- [ ] Commit: `"test: the Light level on a 1 GB machine"`

**Test checkpoint:** the 1 GB leg passes with its budgets, and a build that keeps the Full caches at Light fails it. Test on: WSL2 dev host (QEMU).

---

## OS Comparison

| ⭐  | Feature                                     | 🪟 Win11                                   | 🐧 Linux                         | 🚀 Impossible OS |
| --- | ------------------------------------------- | ------------------------------------------ | -------------------------------- | ---------------- |
| 💎  | Chooses its own costs from what it measures | ⚠️ Some effects, by memory and graphics    | ❌ The person picks a desktop    | ⬜ Planned -- §1 |
| 💎  | Tells programs, and tells them of a change  | ⚠️ Memory and power signals, one at a time | ⚠️ Pressure files, no one answer | ⬜ Planned -- §2 |
| 💎  | Steps down when hot or full, and back       | ⚠️ Energy Saver, on battery or by choice   | ⚠️ Power profiles                | ⬜ Planned -- §4 |
| ⭐  | Says which level and why                    | ❌                                         | ❌                               | ⬜ Planned -- §5 |

## Verification

- [ ] The same image starts at Light on 512 MB and 1 GB, and higher on a machine that measures better
- [ ] No setting, program or file type is missing at any level
- [ ] A person can fix the level, and it stays
