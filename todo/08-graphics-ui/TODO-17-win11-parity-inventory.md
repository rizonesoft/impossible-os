---
schema_version: 1
id: win11-parity-inventory
domain: 08-graphics-ui
status: active
title: "TODO-17 -- Windows 11 Parity Inventory"
---

# TODO-17 -- Windows 11 Parity Inventory

> **Validated:** 2026-11-14 | validate-todo-file clean (structure / IO table / XREF / test wiring)
> **Gap-audited:** 2026-11-14 | gap-audit + codex-gap-audit; 11 findings filed (§19 capture matrix and fixtures, boot and recovery screens, profile matrix, kept motion recordings)

> **Goal:** "The same thing, in the same place" becomes measurable. A machine-readable inventory in `docs/design/inventory/` lists every visible element of the Windows 11 interface (shell surfaces, Settings pages, File Explorer, common dialogs, Control Panel, system tools, inbox utilities, shortcuts, gestures, metrics and motion) as one record per element: its name, kind, parent, order, control type, position at a fixed capture profile, and its behaviour in our own words. Every interface section in the roadmap then cites inventory ids, every record is owned by exactly one section that builds it, and a coverage report shows how much of the reference Impossible OS implements. The inventory also records where Windows 11 is inconsistent with itself and the one rule Impossible OS ships instead.

> [!IMPORTANT]
> **Current state:** Measured 2026-11-14. No inventory, schema, capture tool or baseline exists. The design spec ([`docs/design/shell.md`](../../docs/design/shell.md), [`controls.md`](../../docs/design/controls.md), [`tokens.json`](../../docs/design/tokens.json)) describes the shell from memory and public measurements, not from a captured reference. The operator's host is Windows 11 Pro 26H2, build 26300.9818 (an Insider build), with Python 3.14 at `C:\Python314\python.exe`, reachable from WSL through interop. No reference virtual machine exists yet; its installation image is at `R:\11\win11.iso`. The sister project at `D:\Office` already runs this method for Microsoft 365 (schema, capture tool, baseline, coverage and ownership check); its design is the model, its code is not copied.

> [!NOTE]
> **The standard is pixel-perfect (owner direction, 2026-11-14).** Every geometry, colour, material and motion of the built interface matches the Windows 11 reference exactly, and only what is copyrighted is replaced by original work: icons, fonts, wallpaper, sounds and wording. Those replaced regions are the only pixels allowed to differ, and they must occupy the same rectangles: an icon the same size in the same place, text with the same metrics so every line breaks and ends where the reference does. §16 proves the structure and §18 proves the pixels.

> [!IMPORTANT]
> **Capture once (owner direction, 2026-11-14).** The capture campaign of §8 to §14 takes 100 percent of the reference in one pass: every record, every baseline row, and the screenshot of every surface in every state and profile. Every later comparison (§16, §17, §18) reads those stored captures and never starts the VM. The VM is started again only to capture something the campaign missed, recorded as a capture gap, never to compare an implementation against something already captured. The VM, its checkpoint and the capture tools (§2, §3) are kept after the campaign for that purpose and are never cleaned up.

> **Owner direction, 2026-11-14:** the inventory runs first in the plan and is wanted fast, so capture work is grouped: each of §8 to §14 covers one group of surfaces and is reviewed and pushed once. The Impossible OS interface is modelled 1:1 on Windows 11, leaving out anything copyrighted, and is made more consistent than the original wherever Windows 11 disagrees with itself. The inventory follows the Office inventory method, and nothing is skipped: a surface found during capture that no section below names gets a new section here, filed last.

## Inputs

- A clean Windows 11 reference virtual machine (§2): the capture source. Captures never run against the operator's daily desktop, because the shell's surfaces are singletons and hold personal data.
- Windows UI Automation (UIA): names, control types, automation ids, class names and bounding rectangles of every element.
- [`docs/design/shell.md`](../../docs/design/shell.md), [`docs/design/controls.md`](../../docs/design/controls.md), [`docs/design/tokens.json`](../../docs/design/tokens.json): the spec the inventory corrects in §17.
- [`scripts/test-tooling.sh`](../../scripts/test-tooling.sh): the pack the host tests of §1, §3 and §7 join as a nested suite.
- Legal boundary: the inventory records names, positions, types, ids, shortcuts and numbers, with behaviour written in our own words. It never commits Microsoft icons, screenshots, sounds, fonts, wallpaper or help text; screenshots stay outside the repository in `G:\11\ref-shots\` (§3), with only their hash manifest committed. The rule and its checker are §4.
- Vendor verdict: the capture tool is a new host script on the `comtypes` UIA bindings (MIT). The completeness baselines of §5 are read from the reference machine's own files and Registry, plus the control list of the WinUI Gallery (MIT; read its LICENSE file before importing). Nothing else is vendored.
- -> XREF: `TODO-07-ui-accessibility-automation-ime.md §1,§6` -- the semantic tree and automation transport that §16 reads to compare the built OS against the inventory
- -> XREF: `TODO-18-ui-framework-engines.md §1` -- the engines the inventoried surfaces are built on; §15 assigns records to them
- -> XREF: `TODO-19-fluent-component-library.md §1` -- the controls the inventory's control records are owned by
- -> XREF: `TODO-03-theme-system.md §9` -- the Fluent token corpus that §17 re-measures from captured values
- -> XREF: `D00 T05 §6,§9` -- reference screenshot comparison stays the pixel check; this inventory is the structural check beside it
- -> XREF: `D09 T11 §1,§3,§4` -- the Control Panel framework and the applets inventoried in §13

## Outcome

- `docs/design/inventory/schema.json` defines a record; `python3 scripts/inventory/check-inventory.py` validates every inventory file and refuses duplicates, orphans, missing sources and Microsoft text.
- `docs/design/inventory/<surface>/*.json` holds the records of each surface named in §8 to §14, one JSON object per line.
- `docs/design/inventory/REFERENCE.md` pins the reference build, the capture profile and every documented absence.
- `python3 scripts/inventory/inventory-report.py` writes `docs/design/inventory/COVERAGE.md`: records per surface and kind, dispositions, baseline completeness and implemented counts.
- `python3 scripts/inventory/inventory-report.py --owners --check` names every record no roadmap section owns, and every record two sections claim.
- `docs/design/inventory/expected.json` lists every surface, state and profile the one capture campaign must take, and `inventory-report.py --campaign --check` proves each has records and a shot.
- `docs/design/inventory/consistency.json` lists each place Windows 11 disagrees with itself and the single rule Impossible OS ships.

## Record Quick Reference

| Kind                                  | What it records                                                                          |
| ------------------------------------- | ---------------------------------------------------------------------------------------- |
| `surface`, `region`                   | A top-level surface (taskbar, Start, a window) and a named area inside it                |
| `page`, `group`, `setting`            | A Settings or dialog page, a heading under it, one control that holds a value            |
| `control`, `menu`, `menuItem`         | A control, a menu or flyout it opens, one entry of that menu                             |
| `dialog`, `dialogTab`                 | A dialog and one tab of a property sheet                                                 |
| `contextMenu`                         | A right-click menu, with the item kind that triggers it                                  |
| `shortcut`, `gesture`                 | A key chord or a pointer, touch or pen gesture and the command it runs                   |
| `metric`, `motion`, `sound`, `cursor` | A measured size, an animation's duration and curve, an event sound's role, a cursor role |
| `state`                               | A visual state of a control type (rest, hover, pressed, disabled, focused, selected)     |

## Implementation Order

| ⭐  | Order | Deliverable                                                                                 | Depends On                  | Status |
| --- | :---: | ------------------------------------------------------------------------------------------- | --------------------------- | :----: |
| 💎  |   1   | §1 Inventory Schema and Checker                                                             | --                          |  [x]   |
| 💎  |   2   | §2 Reference Build and Capture Profile                                                      | §1                          |  [x]   |
| 💎  |   3   | §3 UIA Capture Tool                                                                         | §1, §2, §4                  |  [x]   |
| 💎  |   4   | §4 Microsoft-Free Rule                                                                      | §1                          |  [x]   |
| 💎  |   5   | §5 Completeness Baselines                                                                   | §1, §2, §4                  |  [x]   |
| ⭐  |   6   | §6 Record Dispositions and Consistency Ledger                                               | §1                          |  [x]   |
| 💎  |   7   | §7 Coverage Report and Ownership Check                                                      | §1, §5, §6                  |  [x]   |
| 💎  |   8   | §8 Shell Surfaces Inventory: Desktop, Taskbar, Start and Flyouts                            | §3, §19, §20, §22           |  [x]   |
| 💎  |   9   | §9 Shell Surfaces Inventory: Windows, Session Screens and Overlays                          | §8                          |  [x]   |
| 💎  |  10   | §10 Settings Inventory: Frame, System, Devices, Network and Personalization                 | §3, §19, §20, §21, §23, §27 |  [ ]   |
| 💎  |  11   | §11 Settings Inventory: Apps, Accounts, Language, Gaming, Accessibility, Privacy and Update | §10                         |  [ ]   |
| 💎  |  12   | §12 File Explorer and Common Dialogs Inventory                                              | §9                          |  [ ]   |
| 💎  |  13   | §13 Control Panel, System Tools and Inbox Apps Inventory                                    | §12                         |  [ ]   |
| 💎  |  14   | §14 Shortcut, Gesture, Metric, Motion and State Catalogues                                  | §8, §10, §12                |  [ ]   |
| ⭐  |  15   | §15 Inventory-to-Roadmap Authoring                                                          | §6, §7, §14                 |  [ ]   |
| ⭐  |  16   | §16 Built-OS Layout Check                                                                   | §7, T07 §6                  |  [ ]   |
| ⭐  |  17   | §17 Design Spec Reconciliation                                                              | §8, §9, §14                 |  [ ]   |
| ⭐  |  18   | §18 Pixel Comparison Against Reference Screenshots                                          | §14, §16                    |  [ ]   |
| 💎  |  19   | §19 Capture Matrix and Profile Matrix                                                       | §2, §5                      |  [x]   |
| 💎  |  20   | §20 Capture Fixtures                                                                        | §2, §19                     |  [x]   |
| 💎  |  21   | §21 Device Stand-ins                                                                        | §2, §19                     |  [x]   |
| 💎  |  24   | §24 Reference Machine on the Host's Build                                                   | §2, §5, §19                 |  [x]   |
| 💎  |  22   | §22 Derived Reference Machines: Right-to-Left, Viewports and Two Displays                   | §2, §19                     |  [x]   |
| 💎  |  23   | §23 Service-State Fixtures: Update Source and Network Switch                                | §2, §19, §20                |  [x]   |
| 💎  |  25   | §25 Service-State Fixtures: Delivered Updates                                               | §2, §20, §23                |  [ ]   |
| 💎  |  26   | §26 Service-State Fixtures: Network Switch and Page States                                  | §2, §20, §23                |  [ ]   |
| 💎  |  27   | §27 Host Captures                                                                           | §2, §24                     |  [x]   |
| 💎  |  28   | §28 Recovery Branches: Reset This PC and Automatic Repair                                   | §9                          |  [ ]   |
| 💎  |  29   | §29 Host Captures: GPU Preferences and the Radio Flyouts                                    | §8, §27, §33                |  [ ]   |
| ⭐  |  30   | §30 Take turns with the SDK's test machine                                                  | §2, §24                     |  [ ]   |
| 💎  |  31   | §31 Build Guards of the Reference Machine                                                   | §2, §30                     |  [ ]   |
| 💎  |  32   | §32 Section 10's open findings -- 3 captures and 3 capture-speed items left                 | §10                         |  [ ]   |
| 💎  |  33   | §33 The Reference Moves to the Host's New Build                                             | §2, §24                     |  [ ]   |

> 💎 = parity work: it measures what Windows 11 already does.
> ⭐ = exclusive work: the consistency ledger, the 1:1 ownership proof and the built-OS check have no Windows or Linux counterpart.

---

## 1. Inventory Schema and Checker

> **Spawned-by:** root

**Design:** n/a -- a host tool and a data format, it draws nothing

The record format and the checker every later section writes against. One JSON object per line, so a diff shows one record.

- [x] Write `docs/design/inventory/schema.json` (JSON Schema 2020-12) for one record
  - Required: `id` (dotted, lower case, `win11.<surface>.<path>`), `surface`, `kind` (the kinds in Record Quick Reference), `label`, `order`, `source`, `capturedFrom`
  - Optional: `parent`, `controlType`, `uiaId`, `className`, `bounds` (`x`, `y`, `width`, `height` in pixels), `captureProfile`, `shortcut`, `itemCount`, `enabled`, `behaviour`, `openedBy`, `disposition`, `inconsistency`, `baselineId`, `baselineMissing`
  - `bounds` requires `captureProfile`; a `menuItem`, `setting`, `dialogTab` or `group` requires `parent`
  - Typed measurements: `measure` (value, unit, readBy) required on a `metric`, `motion` (duration, property, distance, curve) on a `motion`, plus `textMetrics` and `colours` (per theme)
  - `$defs/observation`: one element under another profile, in `<file>.<profile>.json`, keyed by id and profile and kept out of the canonical id, order and count rules (plan review)
  - Downstream fields: `measure.scaling`, `state`, `shortcutScope`, `overridable` for §14, `session` for §19, and `textMetrics` on an observation (completion review)
- [x] Report a conflict at every in-scope line of it, so `--surface` finds a clash with another surface from either side, and skip other surfaces' observation files unread (round and performance review)
- [x] Refuse `NaN`, `Infinity` and overflowing exponents as `non-finite` (round review)
- [x] Refuse a `--surface` that is a path rather than a folder name, name one peer and a count in each conflict message, and accept an observation that carries only `measure` or `textMetrics` (round 2)
- [x] Write `scripts/inventory/check-inventory.py` on the `jsonschema` package: validates every `docs/design/inventory/*/*.json` line, exits 1 naming file, line and rule on the first 50 failures
- [x] Refuse a duplicate `id`, a `parent` that names no record, a `parent` cycle, and an `order` used twice under one parent
- [x] Hold every `itemCount` against the number of child records present, so a file that lost a page, a control or a choice fails
- [x] Refuse a `source` outside the closed list
  - `uia:<build>`, `registry:<build>`, `file:<build>`, `hand:<build>` (a hand-recorded fact, for surfaces UIA cannot reach) and `baseline:<name>`
- [x] Add `--surface <name>` to check one folder (parents still resolve across the tree), and `--json` for a tool
- [x] Write `scripts/inventory/tests/test_check_inventory.py` (stdlib `unittest`): one failing fixture per rule and one passing file, wired into `scripts/test-tooling.sh` as a nested suite
- [x] Add the docs directive and an overview to `docs/design/inventory/index.md` so the folder builds on the site
- [x] Commit: `"inventory: record schema and checker"`

**Test checkpoint:** `python3 scripts/inventory/check-inventory.py` prints `inventory: 0 records, 0 errors` and exits 0 on the empty tree. Each failing fixture exits 1 and names its rule. `python3 scripts/site/build.py --check` passes.

> **Test runner:** N/A (host tooling) | validation: `python3 scripts/inventory/tests/test_check_inventory.py` (33 cases), nested suite `inventory_check` of `scripts/test-tooling.sh`

> **Notes:**
> - Shipped `docs/design/inventory/schema.json` and `scripts/inventory/check-inventory.py`: schema validation per JSON line, then whole-tree rules (duplicate id, orphan parent, cycle, repeated order, itemCount, observation id and profile).
> - Measurements are typed (`measure`, `motion`, `textMetrics`, `colours`), and per-profile captures live in `<file>.<profile>.json` observation files, both from the plan review, so §14 and §17 have a machine contract.
> - `baseline*.json` files are left to the baseline checks of §5; `disposition` (§6) and the label rules (§4) extend this same schema.
> - Overview page: `docs/design/inventory/index.md`.
> **Verified:** 2026-11-14 | commit `7986bb4b5` | 12/12 items | 33 tests OK, `check-inventory.py` clean, site `--check` OK
> **Quality reviewed:** 2026-11-14 | Codex 10x (plan, round 3x, performance 3x, completion 3x) | 0H+11M+1L fixed, 0 open | scope: N/A (host tooling, no kernel surface)

---

## 2. Reference Build and Capture Profile

> **Spawned-by:** root

**Design:** n/a -- pins the reference machine, it draws nothing

Positions only mean something against one fixed machine. This section builds that machine and writes down what it is.

> [!NOTE]
> **Decision, 2026-11-14:** the reference is a clean Hyper-V virtual machine, not the operator's desktop. The shell's surfaces are singletons that hold personal data (pins, recent files, notifications), and a capture that opens Start on a desktop in use disturbs it. Reversal cost: none, the tool takes the machine as a parameter. The installation image is in place: the operator put the Windows 11 ISO at `R:\11\win11.iso` on 2026-11-14 (7.2 GB). The VM, its disk and its checkpoints live in `R:\11\ios-win11-ref\`, beside the image (operator choice, 2026-11-14). The operator moved the whole store from `R:\11` to `D:\11` on 2026-11-19; the scripts default to `D:\11`.

- [x] Write `scripts/inventory/ref-vm.ps1`: creates the Generation 2 VM `ios-win11-ref` from the ISO with an unattended answer file
  - 4 vCPU, 4 GiB (operator decision 2026-11-14, so the host stays usable during captures), 80 GiB dynamic disk, TPM enabled, no network after setup
  - ISO: `D:\11\win11.iso`. VM path: `D:\11\ios-win11-ref\` (configuration, `disk.vhdx`, checkpoints); both are parameters with these defaults
  - The answer file makes one local account `ref` and declines every optional prompt
  - Two answer media: the install media (`autounattend.xml`, no secret) and the OOBE media (`oobe.xml` holding the `ref` password), made fresh from the DPAPI-protected password file for each run, readable only by the operator, detached and deleted afterwards (plan review)
  - The `ref` password is random, made on the host and kept as DPAPI `Export-Clixml` in the VM folder, never printed or committed; the guest's cached answer files are deleted before `clean` is taken
- [x] Take the checkpoint `pre-oobe` at the first setup page, only after a guest-side watcher reports the setup window up and two thumbnails 30 s apart match; a restore of it shows the same page (plan review)
- [x] Set the VM's display to 1920 by 1080 at 100 percent scaling, display language en-US, regional format en-US, dark mode off (the default), and take the checkpoint `clean`
- [x] Write `scripts/inventory/ref-run.ps1`: restores the `clean` checkpoint, copies the capture tool in through PowerShell Direct, runs one capture command, and copies the result out
  - The command runs as an interactive scheduled task in `ref`'s desktop session, never in the PowerShell Direct process, and the script waits for its exit code before copying out (plan review)
  - Proof: a restored-checkpoint run starts Notepad, reads its window through UI Automation and saves a screenshot
- [x] Record the reference in `docs/design/inventory/REFERENCE.md`
  - Edition, version, build and update revision read from the VM's Registry, and the date read
  - The capture profile `fhd-100`: 1920 by 1080, 100 percent, en-US, light theme, default accent, default taskbar alignment
- [x] Name the further profiles §14 uses (`fhd-100-dark`, `fhd-150`) in `REFERENCE.md` as entries of §19's profile matrix, which owns their values
- [x] State the rule in `REFERENCE.md`: every captured record carries the build in `capturedFrom`, and a capture from any other build is a new reference recorded there first
- [x] Add `ref-vm.ps1 -Verify`: exits 0 only when the VM and both checkpoints exist and every profile value holds, read inside the interactive session (effective resolution, DPI, theme, language)
- [x] `clean` shows the bare desktop with focus (first sign-in opens Start on 26300), and capture commands draw no window of their own; `-Verify` checks the foreground
- [x] Pin the reference identity in `docs/design/inventory/reference.json`; `-Verify`, `clean` and every `ref-run.ps1` refuse another build (review)
- [x] Review hardening: one run per VM (lock), `clean` replaced only after its successor passes, password media cleaned even when a step fails, a fresh `-Out` per run, accent and monitor count read back
- [x] Add `ref-vm.ps1 -Reclean`: takes `clean` again from `pre-oobe` without reinstalling, so a profile or probe change costs minutes, not an install
- [x] Run `ref-vm.ps1` against `R:\11\win11.iso` and record the edition and build it installs in `REFERENCE.md`
- [x] Commit: `"inventory: reference machine and capture profile"`

**Test checkpoint:** `powershell.exe -File scripts/inventory/ref-vm.ps1 -Verify` prints `ref-vm: ios-win11-ref ok, profile fhd-100` and exits 0. `REFERENCE.md` names one build. Platform: the operator's Windows host with Hyper-V.

> **Test runner:** N/A (Hyper-V host tooling, no kernel surface) | validation: `ref-vm.ps1 -Verify` exit 0 (`ok, profile fhd-100 (Windows 11 Professional 26H2 build 26300.9711)`), `ref-run.ps1 -Proof` exit 0 (Notepad via UI Automation, 39 descendants, screenshot)

> **Notes:**
> - Built `ios-win11-ref` (Windows 11 Pro 26H2, build 26300.9711) unattended from `R:\11\win11.iso`, with checkpoints `pre-oobe` and `clean`; the profile `fhd-100` is read back inside `ref`'s session.
> - Setup needs no keyboard: a SYSTEM watcher reports through Hyper-V key-value exchange, and the host's `ios-oobe-go` value tells it to run sysprep from the OOBE media. Typed keys landed in the setup page, and `msoobe`, `OOBEInProgress` and `ImageState` do not mark that page on 26300.
> - `ref-run.ps1` runs each command under a headless console in an interactive task and moves each tree as one zip over PowerShell Direct (`Copy-Item -ToSession` fails from the WSL share); it refuses a used `-Out`, a held VM and a guest that is not the build in `reference.json`.
> - Restores grant the VM read access again to the media in its own folder; `-Reclean` replays setup from `pre-oobe` in about 3 minutes, which §19's first-run replay reuses.
> - Canonical doc: [REFERENCE.md](../../docs/design/inventory/REFERENCE.md). The VM and tools are kept after capture for anything missed.
> **Verified:** 2026-11-14 | commit `a91202600` | 14/14 items | `ref-vm.ps1 -Verify` exit 0 (`ok, profile fhd-100`, build 26300.9711), `-Reclean` exit 0, `ref-run.ps1 -Proof` exit 0, negative paths (lock, missing ISO, bad checkpoint, missing credential, used `-Out`) checked live
> **Quality reviewed:** 2026-11-14 | Codex 22x (plan, round 7x, performance 7x, completion 7x) | 0H+20M fixed (one filed to §3), 1 rejected (PowerShell Direct deadline: no stall seen), 0 open | scope: N/A (Hyper-V host tooling, no kernel surface)

---

## 3. UIA Capture Tool

> **Spawned-by:** root

**Design:** n/a -- a host tool, it draws nothing

One tool walks a surface's UI Automation tree and writes records. It reads structure and never reads what a person typed or chose.

- [x] Provision the capture runtime offline, so `clean` holds Python and `comtypes` (filed by the §2 completion review)
  - `runtime.json` pins both by SHA-256; `ref-vm.ps1` fetches them once to `D:\11\runtime` and installs them into `C:\ios\python`; recorded in `src/libs/PROVENANCE.md` and `CREDITS.md`
- [x] Write the guest tool `scripts/inventory/capture-ui.py` on `comtypes`: it refuses with exit 2, naming the value, when any value of the capture profile does not hold
  - The profile lives once, in `docs/design/inventory/profiles.json`, which `ref-vm.ps1` reads too
- [x] Walk from the root element the surface module names and emit one record per element
  - Fields: `kind`, `label`, `parent`, `order`, `controlType`, `uiaId`, `className`, `shortcut`, `enabled`, `source: uia:<build>`; `bounds` relative to the surface's top left corner
- [x] Give each surface a module under `scripts/inventory/surfaces/<name>.py` with `open()`, `root()` and `close()`
- [x] Expand one level: each menu, flyout, combo box and split button, as `menuItem` records with `itemCount` on the opener, closed again with nothing chosen
- [x] Never record data: no edit text, no check box state, no row of an `ENVIRONMENT_LISTS` list, no live value named in `VALUES`
- [x] Walk until two passes agree, and publish nothing from a capture that did not (filed by the §3 plan review)
- [x] Add `--merge` to the host driver `scripts/inventory/capture.py`: hand-written fields carried by `id`, captured facts refreshed, unseen records dropped
  - A note that would land on an ambiguous id stops the merge (filed by the §3 plan review)
- [x] Run `check-inventory.py` on the result before writing it; a file that fails is not published
- [x] Save a screenshot per state and profile to `D:\11\ref-shots\<surface>\<state>.<profile>.png`, with `docs/design/inventory/shots.json` and `--verify-shots`
- [x] List elements UIA names no label for in `build/inventory/<surface>-unnamed.json` for a hand-written label
- [x] Write `scripts/inventory/tests/test_capture.py` against a recorded UIA tree and wire it into `scripts/test-tooling.sh`
- [x] Commit: `"inventory: UI Automation capture tool"`

> **Test runner:** N/A (host tooling) | validation: `python3 scripts/inventory/tests/test_capture.py` (78 cases), nested suite `inventory_capture` of `scripts/test-tooling.sh`, live `capture.py --surface notepad-smoke --file window --dry-run` in the reference VM
> **Notes:**
> - `capture-ui.py` (guest) reads every element through one UIA CacheRequest, splices unnamed hosting panes (XAML island bridges) so ids follow what a user sees, and records shortcuts from `AcceleratorKey`; tooltips, teaching tips, offscreen elements and prose are skipped.
> - The first open of a menu after launch differs from later opens (Notepad's File menu 18 px narrower, an extra Edit entry), so the tool walks until two passes agree (`settle`, at most 4) and a `--fixture` dump is kept only when walking it gives the same records; the dump visits exactly what the walk visits, bounded by `MAX_RECORDS`.
> - `capture.py` (host) holds one capture lock per run, stages the tool, runs it through `ref-run.ps1` within a deadline that always leaves ref-run room to turn the VM off (`-Stop` afterwards if it does not, or when the capture is interrupted: proven live, the VM off within 10 s), refuses an incomplete capture or a partial transfer (exit 3: runner exit, completeness and the record count all checked) before touching anything, merges by id, checks a scratch copy of the inventory and only then publishes records, screenshots and `shots.json`, all staged first and swapped in records last with each replaced file kept aside until the last swap and the swap journalled, so a failed or killed publication changes nothing (the next run rolls a journal back).
> - At a live 125 percent session (scaling changed in the guest, no sign-out) the real capture exits 2 with `profile fhd-100: scaling is 125, expected 100`: a fresh probe process reads the new DPI, so no sign-out is needed (2026-11-14).
> - Screenshots: the resting state is named after the file's root (`window.fhd-100.png`), and `shots.json` entries name their record file, so a capture replaces only its own file and profile's entries.
> - Notepad: 76 records in 3 walks, 8 screenshots, byte-identical across three VM sessions; that run's tree and records are the test fixtures, so the walk over the fixture must equal the live capture.
> - Page: `docs/design/inventory/index.md#how-is-a-surface-captured`.
> **Verified:** 2026-11-14 | commit `caf813fa0` | 13/13 items | 78 tests OK, live `capture.py --surface notepad-smoke --dry-run` 76 records byte-identical to the fixture, live 125 percent session refused with exit 2, live interrupt left the VM off
> **Quality reviewed:** 2026-11-14 | Codex 31x (plan, round 14x, performance 14x, completion, reconciliation) | 0H+27M+1L found, all fixed but one rejected (an incremental TreeWalker: one cross-process call per element), 0 open | scope: N/A (host tooling, no kernel surface)

**Test checkpoint:** `python3 scripts/inventory/capture.py --surface notepad-smoke --file window --dry-run` captures at least 40 records in the reference VM and `check-inventory.py` passes on them; with the display at 125 percent the same capture exits 2 with `profile fhd-100: scaling is 125, expected 100`. The fixture tests pass on Linux with no Windows present.

---

## 4. Microsoft-Free Rule

> **Spawned-by:** root

**Design:** n/a -- a repository rule and its checker, it draws nothing

The inventory holds facts. Names of controls, their order, their sizes and their shortcuts are facts; a sentence of explanation, an icon and a screenshot are someone's work.

- [x] Write the rule in `docs/design/inventory/index.md` ("What does it never hold?", the format page), linked from `REFERENCE.md`
  - Recorded: labels, positions, types, ids, shortcuts and measured numbers
  - Never recorded: help text, tooltips longer than a label, descriptions under a setting, icons, images, sounds, fonts and links to Microsoft
- [x] Every `behaviour` is written in our own words from using the control; the capture tool never fills it
- [x] Add to `check-inventory.py`: refuse a `label` longer than 80 characters (a sentence, not a name), any `http` link, and any `behaviour` that equals a `label`
- [x] Add `scripts/inventory/check-no-ms-assets.py`: refuses a staged image, sound, font or cursor file whose bytes match a file of the reference VM
  - The hash list `scripts/inventory/ms-hashes.txt` (SHA-256 and size only, no bytes) is made by `make-ms-hashes.ps1` through `ref-run.ps1` from the VM's `C:\Windows`, Program Files, ProgramData and inbox app packages, and committed, so the check runs in CI without the VM
- [x] Record replaced trade mark names in `docs/design/inventory/names.json`: the reference name, our name, and the reason
  - Microsoft Store, OneDrive, Copilot, Edge, Xbox, Microsoft account, Windows Hello, Windows Security
- [x] Add lint coverage: `scripts/lint.sh` Check 40 runs `check-inventory.py` and `check-no-ms-assets.py` on every lint
- [x] Judge the commit by its staged bytes: `--index` on both checkers under the commit gate, the whole tree on every other lint, so CI checks everything (filed by the §4 plan review)
- [x] Commit: `"inventory: facts only, no Microsoft text or assets"`

> **Test runner:** N/A (host tooling) | validation: `python3 scripts/inventory/tests/test_check_inventory.py` (70 cases), `python3 scripts/inventory/tests/test_check_no_ms_assets.py` (12 cases), nested suites `inventory_check` and `inventory_assets` of `scripts/test-tooling.sh`, lint Check 40
> **Notes:**
> - `check-inventory.py` refuses a label over 80 characters (`label is a sentence`), any http or https text in a record or observation (`link in record`) and a `behaviour` that repeats its label, and validates `names.json`; `--index` checks the staged inventory.
> - `check-no-ms-assets.py` hashes every image, sound, font and cursor type in `asset-types.txt` and refuses one on `ms-hashes.txt`; `--all` reads tracked files, `--index` the staged blobs and the staged hash and type lists, and an unreadable list exits 2.
> - `ms-hashes.txt` came from `make-ms-hashes.ps1` on build 26300.9711: 20,339 files under `C:\Windows`, Program Files, `C:\ProgramData` and every inbox app package, 8,113 distinct; the 19 folders only SYSTEM may list hold no interface assets. All 295 tracked assets pass.
> - `names.json` holds 12 replaced names (the eight above plus Windows Update, Windows Backup, Microsoft 365 and Microsoft Teams); lint Check 40 runs both checkers on every lint.
> - Rule page: `docs/design/inventory/index.md#what-does-it-never-hold`.
> **Verified:** 2026-11-14 | commit `3c6f13097` | 8/8 items | 70 + 12 tests OK, `bash scripts/lint.sh` 0 errors, Check 40 refused a planted 120-character label, 295 tracked assets clean against 8,113 reference hashes
> **Quality reviewed:** 2026-11-14 | Codex 7x (plan, round 2x, performance 2x, completion 2x) | 0H+3M fixed, 0 open | scope: N/A (host tooling, no kernel surface)

**Test checkpoint:** a fixture record with a 120-character label fails with `label is a sentence`; a fixture with a Microsoft link fails with `link in record`. `bash scripts/lint.sh` passes on the clean tree.

---

## 5. Completeness Baselines

> **Spawned-by:** root

**Design:** n/a -- reads the reference machine's own lists, it draws nothing

A capture proves what it saw. A baseline proves nothing was missed: an independent list of everything that should be there, read from the reference machine itself.

- [x] `settings` baseline from the Settings search index (1,468 rows)
- [x] `control-panel` baseline from the NameSpace CLSIDs and `System32\*.cpl` (59 rows)
- [x] `known-folders` baseline from FolderDescriptions (134 rows)
- [x] `start-apps` baseline from `Get-StartApps` on the clean VM (73 rows)
- [x] `controls` baseline from the WinUI Gallery at commit `6de91fec`, MIT notice in `CREDITS.md` (111 rows)
- [x] `classic-controls` baseline from the classes comctl32 6 registers in the session (28 rows)
- [x] `shell-commands` baseline from the `shell:` names and the four verb keys (155 rows)
- [x] Each file records its source and its reference build (`controls`: its pinned upstream commit); `check-inventory.py` accounts for every row (matched, absent in `REFERENCE.md`, pending or unmatched)
- [x] Commit: `"inventory: completeness baselines from the reference build"`

**Test checkpoint:** `python3 scripts/inventory/check-inventory.py --baselines` prints one line per baseline with its row count, and every count is above zero: `settings`, `control-panel`, `known-folders`, `start-apps`, `controls`, `classic-controls`, `shell-commands`.

> **Test runner:** N/A (host tooling) | validation: `python3 scripts/inventory/tests/test_baselines.py` (38 cases pass), `python3 scripts/inventory/tests/test_check_inventory.py` (95 cases pass), `python3 scripts/inventory/tests/test_capture.py` (81 cases pass), live `python3 scripts/inventory/baselines.py` on the reference VM, then `check-inventory.py --baselines` prints all seven with rows above zero.
> **Notes:**
> - `scripts/inventory/baselines.py` runs `guest/read-baselines.py` in the VM (fresh `clean`, capture lock), refuses a partial read or one from a build other than `reference.json`'s, imports the pinned Gallery list, checks all seven in a scratch inventory and swaps them in together through `capture.swap`.
> - `baseline_core.py` holds the row rule for each source, shared by the guest and the host tests; rows carry facts only, and the Microsoft source files never leave the VM.
> - The classic controls are found without a name list: every atom-table name that resolves under the comctl32 6 module and carries its side-by-side version prefix.
> - `check-inventory.py` validates each header and row, counts a match or a documented absence only when it comes from the reference build (older evidence is stale: reported, never counted, never an error, so a new build is reached by `reference.json`, `baselines.py`, then `--merge` captures), parses the absent table in `REFERENCE.md` (Baseline, Row, Build, Reason), and `--baselines` reports matched, absent, pending, unmatched and stale per baseline; a missing baseline is an error there.
> - A record of any surface may match a row; the owner surface answers for the rows still open. `--merge` carries a match and removes it only when its baseline no longer has the row.
> - A source is read whole or the read fails: an unknown settings element, a Gallery group without items, a directory listing or class lookup that fails, and a Gallery download past 60 s all publish nothing.
> - Fixed on the way: `capture_core.write_records` and `capture.swap` left a `.tmp` file behind when a rename failed, and `swap` removed its journal outside the rollback; fixed, with a failure at the commit point rolling back.
> - Docs: [Windows 11 Inventory](../../docs/design/inventory/index.md#how-is-completeness-proved).
> **Verified:** 2026-11-14 | commit `99c3a8e42` | 9/9 items | `check-inventory.py --baselines` prints all seven (2,028 rows, 0 errors), 38 + 95 + 81 tests OK, `test_todo_fence.py` 720 assertions OK, live `baselines.py` read byte-identical four times, `bash scripts/lint.sh` 0 errors
> **Quality reviewed:** 2026-11-14 | Codex 39x (plan, round 18x, performance 18x, completion, reconciliation) | 0H+19M+2L fixed, 1 red CI fixed (shared heading rule), 1M rejected with evidence (any surface may match a row), 0 open | scope: N/A (host tooling, no kernel surface)

---

## 6. Record Dispositions and Consistency Ledger

> **Spawned-by:** root

**Design:** n/a -- decisions about records, it draws nothing

Two decisions are made per record, once, and written on it: what we do with it, and which rule it follows where the original has two. Names and places stay 1:1 with Windows 11; where Windows 11 disagrees with itself, what sits behind the name is one design of ours (operator decisions 2026-11-14).

> [!TIP]
> Windows 11 ships two context menus, two settings programs, three generations of dialogs, four title bar heights and four sign-in enrolment wizards. The ledger is where Impossible OS does better: one rule per question, written down before anything is built.

- [x] `disposition` is required on every non-catalogue record: `build`, `equivalent`, `replaced` or `excluded` (with a `reason`); a fresh capture is checked with `--allow-undecided`, a commit is not
  - `equivalent` covers a Microsoft cloud service, account, store or assistant, and a surface on hardware that no stand-in and no host can show (an absent row of §19)
- [x] `replaced` is evidence-bound: its `inconsistency` names an entry with two or more captured variants, and the record is one of them or sits under one
- [x] Nothing is lost by replacing: `mergedInto` takes a replaced setting to a setting and a replaced page or dialog tab to a page, the target built
  - A target or a place is followed to its end: one that is replaced or excluded, sits under such a record, names no record, or leads back to itself is refused on the record that names it
  - A setting only the replaced home has keeps `build` and names its page or group in `placedUnder`; a built record under a replaced home with no place is refused, and so is a place that leads back to itself
  - `HAND_FIELDS` of `capture_core.py` carries `reason`, `mergedInto` and `placedUnder` across a re-capture
- [x] `docs/design/inventory/consistency.json`: entries of the schema's `$defs/ledgerEntry` with `id`, `kind` (`look`, `flow`, `home`), `question`, `variants`, `rule`, `reason`, and `design` on a `flow` or `home` entry
  - The checker resolves `design` to a heading under `docs/design/` by the site build's anchor rule; `--design-root` names the folder for a scratch copy, and `--index` reads the pages as staged and refuses `--design-root`
  - A `home` entry's `placement` maps a record of the replaced home to the built page that takes its settings with no page of their own; the checker requires both to be records and the page built
  - Entries are seeded with no variants; §8 to §13 fill them as each surface is captured
- [x] Seven `look` entries: `context-menus`, `dialog-generations`, `title-bars`, `control-metrics`, `dark-mode`, `keyboard-access`, `tool-frame` (management consoles stay separate tools in one frame)
- [x] The `home` entry `settings-home`: Settings is the one program and holds every setting; no Control Panel window is built, and its name and entry points open the matching page
  - The category map for a setting with no related-settings link is `placement`, filled by §13 from the captured categories, not written from memory
  - Placement, tools and other vendors' applets: [`shell.md#settings-and-control-panel-frame`](../../docs/design/shell.md#settings-and-control-panel-frame)
- [x] The `flow` entry `hello-enrolment`: one enrolment flow behind the four captured entry points, specified in [`shell.md#sign-in-method-enrolment`](../../docs/design/shell.md#sign-in-method-enrolment)
  - §8 to §13 add a `flow` entry wherever two captured flows answer one question; none is added on judgment alone
- [x] The checker refuses an `inconsistency` the ledger does not define and a ledger variant that names no record
- [x] The disposition rules (cloud-tied, absent hardware, names and places) are in `REFERENCE.md` under "Which records are not built as captured?"
- [x] Commit: `"inventory: dispositions and the consistency ledger"`

**Test checkpoint:** a fixture record without `disposition` fails; a fixture `inconsistency` naming an undefined ledger id fails; a fixture `replaced` record under a one-variant entry fails; a fixture `replaced` setting with no `mergedInto` fails, and several settings merged into one page fail. `consistency.json` holds at least the nine seeded entries and passes its own schema.

> **Test runner:** N/A (host tooling) | validation: `python3 scripts/inventory/tests/test_check_inventory.py` (123 cases pass), `python3 scripts/inventory/tests/test_capture.py` (81 cases pass), `python3 scripts/inventory/tests/test_baselines.py` (38 cases pass)
> **Notes:**
> - `check-inventory.py` reads `consistency.json`, validates each entry, and holds every record's disposition to the rules above; ledger faults are reported on a whole-tree check, record faults under the record's surface.
> - `capture.py` and `baselines.py` check their scratch copy with `--allow-undecided --design-root`, so a fresh capture publishes and an undecided record still cannot be committed.
> - Plan review changed the design: a merge target has the same role as what it replaces, and a setting with no Settings twin stays a built, owned record with `placedUnder`.
> - Downstream: §7 counts `replaced` apart and owns each `flow` and `home` entry; §13 marks Control Panel records; §18 skips what has no reference pixels.
> - Docs: [Windows 11 Inventory](../../docs/design/inventory/index.md#how-are-decisions-recorded).
> **Verified:** 2026-11-14 | commit `d3accfe3a` | 10/10 items | `check-inventory.py` 0 errors with the nine-entry ledger, 123 + 81 + 38 tests OK, 50,000 records check in 6.96 s (6.98 s before the section), `bash scripts/lint.sh` 0 errors
> **Quality reviewed:** 2026-11-14 | Codex 11x (plan, round 4x, performance 3x, completion, reconciliation 2x) | 0H+10M+0L fixed, 0 open | scope: N/A (host tooling, no kernel surface)

---

## 7. Coverage Report and Ownership Check

> **Spawned-by:** root

**Design:** n/a -- a report generator, it draws nothing

The report is the measure of progress, and the ownership check is the proof that nothing is ownerless and nothing is claimed twice.

- [x] `scripts/inventory/inventory-report.py` writes `docs/design/inventory/COVERAGE.md`
  - Records per surface and kind, dispositions per surface, each baseline's matched, absent, pending and unmatched rows, owned and implemented counts, ledger owners
- [x] Ownership: an `**Inventory:**` line owns the record ids, id prefixes and `ledger:<id>` tokens on it; the longest prefix wins, and a line with no token owns nothing
- [x] `--owners --check` lists every ownerless or doubly owned `build`/`equivalent` record and `flow`/`home` entry, and every token that owns nothing
  - `replaced`, `excluded` and catalogue records need no owner; `replaced` is counted apart
  - The two ledger entries got owners: `settings-home` in 09-desktop-shell/TODO-11 section 2, `hello-enrolment` in the new 09-desktop-shell/TODO-06 section 12
- [x] Implemented: the owning section is done in the plan (`todo-plan.py`, a graph built fresh per run) and carries both the Verified and the Quality reviewed stamp, so a Deferred close implements nothing
- [x] Lint Check 41 refuses a stale `COVERAGE.md`; at commit the staged report runs on a snapshot of the staged tree, its own code included
- [x] `--campaign --check` reconciles §19's `expected.json`: rows without records, shot or recording, absent rows without a reason, open baseline rows, captures left without a hand label
  - Row shape, which §19 writes: `{surface, state, profile, needs: [records|shot|recording], fixture?, source?: stand-in|host|absent, reason?}`; a missing matrix fails
- [x] `docs/design/inventory/authoring.json` seeded `{}`: the surface to owning-file map §15 fills; surfaces with records and no entry print as pending
- [x] `scripts/inventory/tests/test_report.py`: the three-record ownership fixture, prefix precedence, ledger owners, fenced lines, campaign rows, the Deferred rule
- [x] Commit: `"inventory: coverage report and 1:1 ownership check"`

**Test checkpoint:** on the fixture tree, `inventory-report.py --owners --check` exits 1 and prints exactly two lines, `no owner: win11.fixture.b` and `two owners: win11.fixture.c`. On the real tree `COVERAGE.md` regenerates byte-identically twice in a row.

> **Test runner:** `python3 scripts/inventory/tests/test_report.py` -- 15 tests OK (in `scripts/test-tooling.sh` as `inventory_report`); `python3 scripts/inventory/inventory-report.py --owners --check` exits 0 on the real tree.
> **Notes:**
> - Plan review 2026-11-16: 3 Medium (a Deferred close counted as implemented; a stale cache or an unstaged regeneration could pass the staleness check; the campaign check covered only a missing matrix), all fixed above.
> - Round 1, 2026-11-16: 5 Medium, all fixed: nested `- ## N.` headings now use the shared section walk; Check 41 runs the staged report on the staged snapshot (an unstaged edit or deletion no longer decides it); ownerless lookups use a set; the baseline summary is shared with `check-inventory.py` (`baseline_summary`) instead of validating twice; a null or blank absence reason fails.

> **Verified:** 2026-11-16 | commit `a6c0f65e8` | 9/9 items | 15 tests OK, `--owners --check` exit 0 on the real tree, `COVERAGE.md` byte-identical twice, lint Check 41 refuses a stale staged report
> **Quality reviewed:** 2026-11-16 | Codex 7x (plan, round 2x, performance 2x, completion 2x) | 0H+8M fixed, 0 open | scope: N/A (host tooling, no kernel surface)

---

## 8. Shell Surfaces Inventory: Desktop, Taskbar, Start and Flyouts

> **Spawned-by:** root

**Design:** n/a -- records the reference, draws nothing

**Needs:** operator

**Inventory:** writes the files under `docs/design/inventory/desktop/`, `taskbar/`, `start/` and `flyouts/` named in each item

One item is one surface: write its capture module, run it in the reference VM, hand-write the fields the tool cannot read, and commit that surface's file once `check-inventory.py --surface <name>` passes. The section is reviewed and pushed once, after its last surface (operator decision 2026-11-14: capture work is grouped so each group is one review).

- [x] Desktop Surface: writes `docs/design/inventory/desktop/desktop.json`
  - Captured on 26300.9974 by `scripts/inventory/surfaces/desktop.py` (304 records, 21 screenshots); the default icons on this build are the Recycle Bin, Microsoft Edge and the Spotlight "Learn about this picture" icon, the last two `equivalent`
  - Icon grid as `metric` records measured from the captured cells: cell 76 px wide, 70 px tall with one label line and 15 px per further line, row pitch 100, and the cell at large (106 by 118), medium (76 by 70) and small (76 by 54) icons
  - Read from screen pixels (UIA exposes none of it): artwork 72 by 84, 36 by 42 and 24 by 28 at the three sizes, the Recycle Bin caption's ink 62 wide, and hover and selection rectangles equal to the 76 by 70 cell
  - A long-named fixture file gives the label layout: it wraps within 67 px, shows 2 lines unselected and the whole name (5 lines) selected
  - Modern menus for the empty area, a file, a folder, a shortcut and the Recycle Bin, each with its icon row and every submenu's entries (View, Sort by, New, Open with, Share with, Compress to); Paste, Paste shortcut and Undo come from an Explorer copy and paste before the capture
  - Classic menus behind "Show more options" for the same five triggers, as `contextMenu` records `replaced` under the `context-menus` ledger entry; their submenus do not open under UI Automation, and the same submenus are recorded from the modern menus
  - Behaviours by hand: rubber-band selection, drag to move, Ctrl-drag copy, Alt-drag shortcut, Ctrl and wheel icon size, double-click to open, F2 rename, and the three drop tips ("Move to", "Copy to", "Create link in") as `cursor` records; auto arrange, align to grid and show desktop icons are the captured View entries
  - Owners: the window manager's Desktop Icons section, the desktop shell's Desktop Right-Click Menu section and the desktop icons' Icon Right-Click Context Menu section
- [x] Wallpaper fit modes: `win11.desktop.fit-modes` from the classic Desktop Background page (Settings' list is disabled unactivated); Span is a hand record; owner `TODO-09` §3
- [x] Taskbar: writes `docs/design/inventory/taskbar/taskbar.json` and `taskbar/secondary.json`
  - Captured on 26300.9974 by `scripts/inventory/surfaces/taskbar.py` and `taskbar-secondary.py`; the tray, clock, bell and show-desktop edge are the tray item's
  - Metrics at both alignments: bar 48, button 44, pitch 44, icon 24 (from pixels; UIA exposes no icon), the four search modes, indicators (active 16 by 3, running 6 by 3), thumbnail 216 by 153 and its 1.4 s delay (1398 ms), jump list 318, a full bar's 32 px buttons and the overflow button and flyout
  - Menus: the bar menu and the pinned, running and several-window jump lists; Recent and Tasks groups are hand records, since this machine fills neither
  - The row of previews for several windows is not exposed to UIA, so it is a hand state with the button states and behaviours
  - Second display on the two-display stand-in: its bar (72 px at 150 %) and the three button modes; pinned apps leave the second bar in the two "where open" modes
  - Owners: the taskbar roadmap's sections 1, 2, 3, 5, 6 and the new section 9 (every display), and the widget framework
- [x] System Tray and Overflow: writes `docs/design/inventory/taskbar/tray.json`
  - Captured on 26300.9974 by `scripts/inventory/surfaces/tray.py` (67 records): the order is the chevron, touch keyboard, input indicator, network, volume, clock, bell and show-desktop edge, each width a `metric`; the pen entry needs pen hardware: an `equivalent` record and an `absent` row of `expected.json`
  - On the stand-in laptop, `tray-laptop.json` (9 records): the battery button, named "Power", follows volume in the group
  - The hidden icons flyout (cell 40, padding 17), the input indicator flyout, the clock tooltip, the clock, network and volume menus (the bell shares the clock's), an app icon's menu as frame only, and the clock with seconds (as wide as its wider line, so it grows only when the time outgrows the date)
  - Icon states, privacy indicators, the clock's lines and date forms, and the drag between flyout and bar are hand records: the VM has no microphone, location or capture source
  - Owners: the tray icons, notification centre, taskbar clock, layout switching, Aero Peek and on-screen keyboard sections
- [x] Start Menu: writes `docs/design/inventory/start/start.json`
  - Captured on 26300.9974 by `scripts/inventory/surfaces/start.py` (145 records): the panel is 858 x 890 standing on the taskbar, at x 531 centred and x 0 aligned left; one scrolling list holds Pinned (8 x 2 tiles of 96 x 84, Show all grows it in place), Recommended (56 px rows) and All
  - This build has no pinned page dots and no layout choice in Start; its layout and recommendation switches are Settings pages, inventoried with Settings
  - All apps: the category, grid and list views (40 px rows, 53 px letter headings), the letter jump grid and its Back, and every app listed, folders opened (39 entries)
  - The bottom bar with all nine folder shortcuts in their order, the account card (`itemCount` 5) and the power menu (Lock, Shut down, Restart; `itemCount` 3), and the menus of a pinned tile, an all-apps entry, a recommended entry and the view button
  - Sleep is an `absent` row of `expected.json` (S3 is unusable on both machines); the update variants are section 25's `power-menu-update`; the corner radius is section 9's pixel read
  - Letter grid: 48 x 48 cells in 4 columns; grid columns and rows are `count` metrics
  - A folder made with the tile menu's Create a new app folder, opened: a panel titled Folder over a 4 by 3 grid; clicking the title renames it (an edit box UIA does not expose); the folder tile's menu holds only Move to front, Move left and Move right
  - With every switch off Recommended still holds Get Started, so it has no empty state
  - Drag (reorder, onto a tile, to the taskbar, out of the grid), type-to-search, keyboard regions and closing are hand records
  - `start-apps`: 38 rows matched by Start; OneDrive installs at first sign-in, after the baseline is read, so it carries `baselineMissing`; the other 35 rows are not in Start's list on this build and stay unmatched until the Windows Tools item in section 13 captures them
- [x] Search Flyout: writes `docs/design/inventory/start/search.json` (113 records; owners in `TODO-11-startmenu-tray-notifications.md` §3 and §8)
  - Capture the search surface before typing: the box, the filter row, recent searches as a frame, and the suggested apps row as a frame
    - Filter row: All, Apps, Documents, Web, Settings, Folders, Photos and the "more" list
  - Capture the results layout: the best match row, the category groups and their order, and the detail pane on the right with its action list for an app, a file, a folder and a setting
  - Capture the action list of each result kind as `menuItem` records
    - Open, Run as administrator, Open file location, Pin to Start, Pin to taskbar, Uninstall, Copy path
  - Record by hand the query behaviours: prefix and word matching, the calculation and unit answers, the filter prefixes typed as words, and what Enter, Ctrl-Shift-Enter and Tab do
  - Give web results, the highlights panel and cloud content the disposition decided under §6 and record them as frames only
  - Capture the search settings menu at the top right and its entries
  - Done when: `check-inventory.py --surface start` passes with `search.json` present; each of the four result kinds has its action list recorded with a matching `itemCount`.
- [x] Quick Settings: `flyouts/quick-settings.json` (95 records; Wi-Fi, Bluetooth, Mobile hotspot and Rotation lock are `equivalent` records) and `quick-settings-laptop.json` (78, stand-in); owners in `TODO-09-desktop-shell-features.md` §8 and §10
- [x] Notification Center, Calendar and Toast: `flyouts/notifications.json` (187) and `notifications-overflow.json` (58); owners in `TODO-11` §5, §6, §9, §10, `TODO-12` §3, `TODO-19` §8, `TODO-09` §7; motion in §14
- [x] Commit: `"inventory: shell surfaces inventory captured"` (one commit per surface file, the last one closes the section)

**Test checkpoint:** every surface item's own "Done when" line holds, `python3 scripts/inventory/check-inventory.py` exits 0 over the whole tree, and `inventory-report.py` lists every file this section names with a record count above zero. Platform: the reference VM for capture; the checker runs on Linux.

> **Verified:** 2026-11-17 | commit `c494e2b70` | 9/9 items | 384 tests OK, `check-inventory.py` 0 errors over 1176 records, `inventory-report.py --check` and `--owners --check` exit 0, the 11 files at 304, 103, 17, 67, 9, 145, 113, 95, 78, 187 and 58 records, Start and desktop recaptured live on 26300.9974
> **Quality reviewed:** 2026-11-17 | Codex 22x (plan, round 7x, performance 7x, completion, reconciliation 6x) | 0H+25M fixed (corner radius filed to §9, update power variants to §25, Sleep an absent row), 0 open | scope: N/A (host tooling, no kernel surface)

---

## 9. Shell Surfaces Inventory: Windows, Session Screens and Overlays

> **Spawned-by:** root

**Design:** n/a -- records the reference, draws nothing

**Inventory:** writes the files under `docs/design/inventory/window/`, `session/` and `flyouts/overlays.json` named in each item

**Needs:** bare-metal

One item is one surface: write its capture module, run it in the reference VM, hand-write the fields the tool cannot read, and commit that surface's file once `check-inventory.py --surface <name>` passes. The section is reviewed and pushed once, after its last surface (operator decision 2026-11-14: capture work is grouped so each group is one review).

- [x] Window Chrome and System Menu: `window/chrome.json`, both program generations' metrics with their ledger ids; `check-inventory.py --surface window` passes
- [x] Snap, Alt+Tab, Task View and Virtual Desktops: `window/switching.json` and its wide and tall observation files; `check-inventory.py --surface window --complete` passes
- [x] Lock, Sign-In and Secure Screens: `session/secure.json`, 89 hand records measured from host shots by `host-capture.py`; `check-inventory.py --surface session` passes
- [x] First-Run Setup: `session/setup.json`, 61 hand records on the local-account path in order; the getting-ready time is a `metric` (fade curves are §14's recorder); check passes
- [x] Boot, Stop and Recovery Screens: `session/boot.json`, 113 hand records from one walk from `clean`, proven 1:1 against a guest screenshot; check passes
  - One walk from `clean`, restored at its end and on a failed step, stands in for a checkpoint per path; the menu is also published as the capture matrix's `boot` shot
  - Reset this PC is captured to its first page, and Startup Repair is entered by hand: the reset branches and automatic repair's own entry are §28's
- [x] Shell Overlays: `flyouts/overlays.json` with its laptop, IME and dual files, every state with a shot; `check-inventory.py --surface flyouts` passes
- [/] Read the corner radius of a window, the Start panel, a flyout and a menu from the screen on real hardware into `chrome.json` (Needs: bare-metal)
  - The reference VM draws every corner square by Windows' own policy, so `chrome.json` holds Microsoft's published radii as hand records until this read
- [/] Capture the brightness indicator into `overlays-laptop.json` on a real laptop panel (Needs: bare-metal)
  - The stand-in's brightness keys (`standin.asl` WMI0: an ACPI-WMI method that raises Notify (LCD0, 0x86)) move the level as a laptop's keys do, but on QEMU's display path Windows shows no indicator; WMI, powercfg and the shell hook message move the level silently too
- [x] Recapture `session/secure` under shot names `setup.json` does not use: republished 2026-11-20 from the rebuilt VM; `--verify-shots` reports 0 shared
- [x] Commit: one commit per surface file; `inventory: boot, stop and recovery screens captured from the host` also republished `secure.json` and `setup.json`

**Test checkpoint:** every surface item's own "Done when" line holds, `python3 scripts/inventory/check-inventory.py` exits 0 over the whole tree, and each of the nine files the items write exists and holds at least one canonical record line, counted per path, not per surface (`window/chrome.json`, `window/switching.json`, `session/secure.json`, `session/setup.json`, `session/boot.json`, `flyouts/overlays.json`, `flyouts/overlays-laptop.json`, `flyouts/overlays-ime.json`, `flyouts/overlays-dual.json`), after every capture has published, with a record count above zero; `session/setup-network.json` and `session/update-screens.json` are checked at §26 and §25. Platform: the reference VM for capture; the checker runs on Linux.

> **Verified:** 2026-11-19 | commit `a3d17b0d8` | 7/9 items, the other 2 parked on bare metal by the section's Needs line | 251 tests OK, `check-inventory.py` 0 errors over 2838 records, `inventory-report.py --check` exit 0 and `--campaign` no longer lists session/boot, `session/boot.json` 113 records and 78 shots, captured live at 03:32 on 26300.9974; owners are §15's (97 boot records open in `--owners`)
> **Quality reviewed:** 2026-11-19 | Codex: plan, round to the 55-pass cap, performance after each round, completion, reconciliation 2x | every P1 and P2 fixed or rejected with evidence, 0 open; the completion gaps beyond this walk filed as §28 | scope: N/A (host tooling, no kernel surface)

---

## 10. Settings Inventory: Frame, System, Devices, Network and Personalization

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- records the reference, draws nothing

**Inventory:** writes the files under `docs/design/inventory/settings/` named in each item

One item is one surface: write its capture module, run it in the reference VM, hand-write the fields the tool cannot read, and commit that surface's file once `check-inventory.py --surface <name>` passes. The section is reviewed and pushed once, after its last surface (operator decision 2026-11-14: capture work is grouped so each group is one review).

- [ ] Settings Frame and Home: writes `docs/design/inventory/settings/frame.json`
  - Capture the Settings window: the navigation pane (account header, search box, the category list in order), the content area's maximum width, the breadcrumb title, and the back button
  - Capture the page templates as `metric` and `control` records
    - The settings card (icon, title, description slot, the control on the right), the expander card, the group heading, the link list at the page foot, and the "related settings" block
  - Capture each control form a card can end in
    - Toggle with its On or Off word, combo box, button, chevron to a sub-page, slider, radio list, link, and the info bar above a group
  - Capture the Home page: its cards as frames and which are cloud-tied
  - Capture settings search: the suggestion list, the results page, and the no-results state
  - Capture the narrow layout: at what width the navigation pane collapses to a button and how the page reflows
  - Record by hand the deep-link behaviour: a page opens directly from a link, and the back button's history
  - Write the per-page capture module the next twelve sections share, `surfaces/settings_page.py`
    - It opens a page by its deep-link name, scrolls it to the end, expands every expander, and records page, group, setting and choice records
  - Done when: `check-inventory.py --surface settings` passes; `frame.json` holds the eleven categories in order and one `control` record per card ending form.
- [ ] Settings: System, Part 1: writes `docs/design/inventory/settings/system-1.json`
  - Note: Each page is captured with §10's module: every group, every setting with its control type, every fixed choice of a list, every sub-page.
  - Display
    - Brightness, night light and its sub-page, colour profile, HDR, scale, resolution, orientation, advanced display, graphics
    - Multiple displays: the arrangement canvas, identify, detect, the mode list
  - Sound: output and input device lists as frames, volume, mono audio, the device properties sub-page, the volume mixer sub-page, troubleshoot links, and the classic sound link
  - Notifications
    - The master switch, do not disturb and its schedule sub-page, the priority notifications sub-page
    - The per-app list frame and the per-app sub-page's controls
  - Focus: session length, the four switches for what a session hides
  - Power and battery: power mode, screen and sleep timeouts, energy saver, battery usage chart frame, lid and power button choices
  - Storage: the usage breakdown frame, storage sense and its sub-page, cleanup recommendations, and advanced storage settings
    - Advanced sub-pages: disks and volumes, storage spaces, backup options, drive optimization
  - Nearby sharing and Multitasking: every switch and list, including the snap options expander and the Alt+Tab and desktop choices
  - Reconcile against the `settings` baseline: every baseline row under these pages is matched, documented absent or hardware-gated with the reason
  - Done when: `check-inventory.py --surface settings` passes; every page listed above exists as a `page` record whose `itemCount` equals its children, and no baseline row under these pages is unmatched.
- [ ] Settings: System, Part 2: writes `docs/design/inventory/settings/system-2.json`
  - Activation: state row, edition row, the change key and upgrade entries, with licensing given its disposition
  - Troubleshoot: recommended preference and the other troubleshooters list as a frame
  - Recovery: fix problems, reset this PC and each page of its wizard, advanced startup, go back
  - Projecting to this PC and Remote Desktop: every switch, list and the confirmation dialog
  - Clipboard: history, sync across devices (cloud-tied), clear data
  - Optional features: the installed list frame, the add dialog, the history page, and the classic features link
  - About: device specifications rows, Windows specifications rows, rename, the copy buttons, and the related links
  - For developers or Advanced: every group and switch the build offers (terminal default, file explorer options, virtual workspaces, sudo, long paths)
  - Reconcile against the `settings` baseline for these pages
  - Done when: `check-inventory.py --surface settings` passes; the reset wizard's pages are recorded in order under Recovery, and no baseline row under these pages is unmatched.
- [ ] Settings: Bluetooth and Devices: writes `docs/design/inventory/settings/devices.json`
  - The category page: the device tiles row as a frame, the Bluetooth switch, add device and each page of its dialog (the three device kinds)
  - Devices: the list frame, a device's card and menu, and the device discovery choices
  - Printers and scanners: the list frame, add device, a printer's page (queue, properties, preferences links), and the printing preference switches
  - Mobile devices, Cameras: every control, with phone linking given its disposition
  - Mouse: primary button, pointer speed, enhance precision, scroll choices, and the additional settings links
  - Touchpad: every gesture group (taps, scroll and zoom, three-finger, four-finger, advanced gestures) with each list's fixed choices
  - Pen, Touch, AutoPlay and USB: every switch and list
  - Reconcile against the `settings` baseline
    - A page absent on the VM because the hardware is absent is recorded as hardware-gated in `REFERENCE.md` and reached through its device stand-in of §21, or the host capture of §27 and §29 (`settings/host.json`) where none exists
  - Done when: `check-inventory.py --surface settings` passes; Touchpad, Pen and Touch are recorded as `equivalent` pages citing their `settings/devices` sibling and documented absent in `REFERENCE.md` (with fixed touchpad gesture choices explicitly unverified until a build-matched physical touchpad capture is available), and every hardware-gated page with a host capture is present in `settings/host.json`.
- [ ] Settings: Network and Internet: writes `docs/design/inventory/settings/network.json`
  - The category page: the status header (connection name, properties, data usage) and the list of pages
  - Wi-Fi: the switch, show available networks, manage known networks and a network's page, hardware properties, random hardware addresses
  - Ethernet: authentication, the network profile choice, metered connection, and the two assignment dialogs
    - IP assignment and its edit dialog: automatic and manual, both address families
    - DNS assignment and its edit dialog with the encryption choices
  - VPN: add a connection and every field of its dialog, the per-connection page, the two advanced switches
  - Mobile hotspot, Airplane mode, Proxy (automatic and manual groups and their dialogs), Dial-up
  - Advanced network settings
    - The adapter list frame and an adapter's expander, data usage, hardware and connection properties
    - Advanced sharing settings and its three profile groups, network reset
  - Reconcile against the `settings` baseline for these pages
  - Done when: `check-inventory.py --surface settings` passes; the IP and DNS edit dialogs are recorded as `dialog` records with every field, and no baseline row under these pages is unmatched.
- [ ] Settings: Personalization: writes `docs/design/inventory/settings/personalization.json`
  - The category page: the preview, the theme row as a frame
  - Background
    - The kind list (picture, solid colour, slideshow, and the cloud-tied kind), the recent images row, browse, the fit list
    - The colour grid and custom colour dialog, slideshow interval and shuffle
  - Colours
    - Mode (light, dark, custom with its two lists), transparency, accent (automatic or manual)
    - The accent grid's rows and columns, custom colour, the two "show accent on" switches
  - Themes: the theme grid frame, save, the four parts of a theme (background, colour, sounds, cursor), contrast themes link, desktop icon settings dialog
  - Lock screen: the kind list, the status app list, show picture on sign-in, screen timeout and screen saver links, and the screen saver dialog
  - Text input: the theme grid, the custom theme editor's tabs and controls
  - Start: the layout choice, each switch, and the Folders sub-page
  - Taskbar: taskbar items, system tray icons, other system tray icons, and taskbar behaviours with every list's fixed choices
  - Fonts and Device usage: the fonts page frame, a font family's page, and the usage switches with their disposition
  - Done when: `check-inventory.py --surface settings` passes; the accent grid is recorded as rows and columns counts, and the taskbar behaviours expander has every list's choices.
- [ ] Commit: `"inventory: settings inventory captured"` (one commit per surface file, the last one closes the section)

**Test checkpoint:** every surface item's own "Done when" line holds, `python3 scripts/inventory/check-inventory.py` exits 0 over the whole tree, and `inventory-report.py` lists every file this section names with a record count above zero. Platform: the reference VM for capture; the checker runs on Linux.

- [ ] Touchpad, pen and touch have no capture source
  - P2, plan pass at `7ce304048`, `docs/design/inventory/expected.json:178-180`
  - Recommendation: Align the section 10 acceptance criteria with the recorded absent cases. Publish the reason, equivalent disposition and captured Devices sibling for each. Keep gesture choices explicitly unverified unless a build-matched physical touchpad capture becomes available.
- [ ] Publishing successive VM variants can discard earlier records
  - P2, plan pass at `7ce304048`, `scripts/inventory/capture_core.py:898-901`
  - Recommendation: Give each variant a distinct publication target and state IDs, or assemble all required variant outputs before publishing system-1.json once. Verify that refreshing the dual-display evidence preserves the charging, discharging and saver records and annotations.
- [ ] Opening a choice list misses controls revealed by selecting a mode
  - P2, plan pass at `7ce304048`, `todo/08-graphics-ui/TODO-17-win11-parity-inventory.md:554-557`
  - Recommendation: Add explicit state transitions for conditional forms. Select Manual, exercise IPv4 and IPv6, and capture the DNS encryption controls before cancelling the dialogs. Exercise Custom colour mode separately. Check for the expected child fields in each state.
- [ ] Baseline verification can pass with an in-scope row missing
  - P2, plan pass at `7ce304048`, `scripts/inventory/check-inventory.py:545-559`
  - Recommendation: Define the section 10 baseline page IDs and compare their row IDs against current-build matches and documented absences. Make the scoped check name each uncovered row and fail if any remain. Verify it catches an omitted Proxy row while allowing unfinished section 11 rows.

> **Test runner:** N/A (host tooling and reference VM captures) | validation: `python3 scripts/inventory/tests/test_settings_page.py` (11 cases pass), `python3 scripts/inventory/tests/test_check_inventory.py` (144 cases pass), `python3 scripts/inventory/check-inventory.py --surface settings --baseline-pages settings:<61 section-10 pages>` (2,183 records, 0 errors), `python3 scripts/inventory/check-inventory.py --baselines` (9,391 records, 0 errors), `python3 scripts/inventory/capture.py --verify-shots` (591 shots, 0 missing/changed/shared)
> **Notes:**
> - Shared walker shipped at `scripts/inventory/surfaces/shared/settings_page.py` (staged automatically via `surfaces/shared/` and added to `sys.path` by `capture-ui.py`), with stateful unit tests in `scripts/inventory/tests/test_settings_page.py` covering Home-redirect rejection, post-place window reacquisition, COM failure propagation, ComboBox option collection and popup `esc` cleanup on failure, disabled ComboBox rejection, and scoped `--baseline-pages` verification.
> - Captured all six canonical Settings files live from `ios-win11-ref` on build `26300.9974` (`fhd-100`) with shared `kind: "setting"` mapping (292 `setting` records), shared 16 px description-subtitle omission, ancestor-preserving scroll-merged virtualized controls, neutralized machine names and power/storage readings, and cloud-only controls marked `equivalent`: `settings/frame.json` (329 records, 5 shots; `content-max-width` 1000 px failing loudly via `core.Incomplete` if unmeasured, exact adjacent-pixel `nav-collapse-width` 815 px, post-resize `narrow` bounds 720x820, neutralized `SystemHeroContentStack` / `Description` on Home and search-no-results, all 11 categories + Home in order, 5 template controls and 8 card-ending control forms, Enter search navigation documented as observed on 26300.9974), `settings/system-1.json` (593 records, 25 shots, 0 ambiguous; captured with `--prepare notifications:groups`, role-based Power Mode and Energy recommendations progress IDs, verified `Local storage` destination with unnamed volume `ListView` under `ENVIRONMENT_LISTS`, Backup OneDrive/Sync settings marked `equivalent`, Nearby sharing friendly-name neutralized, 25/25 pages/dialogs with `itemCount`), `settings/system-2.json` (226 records, 11 shots, 0 ambiguous; About/Projecting machine IDs masked in both JSON and PNG screenshots, Clipboard `Sync across your devices` marked `equivalent` while `Clipboard history` and `Clear clipboard data` stay `build`, Reset this PC wizard keeps only the build-matched `choose-an-option` page citing `session/boot.json` with later unobserved steps pending, Device Portal virtualized toggles preserved under their real group), `settings/devices.json` (235 records, 13 shots, 0 ambiguous; isolated `Add a device` chooser plus all three destination pages, live Printer detail page, Mouse and invariant OS AutoPlay ComboBox choices, Touchpad/Pen/Touch recorded as `equivalent` pages), `settings/network.json` (250 records, 13 shots, 0 ambiguous; captured with `--prepare lists:populated`, `win11.settings.network` bound to `AAA_SettingsPageGroupNetwork`, modal `ContentDialog` containers for Add VPN and Proxy dialogs, offline-VM Home redirects excluded), and `settings/personalization.json` (636 records, 13 shots, 0 ambiguous; `SuggestedColors` 6x9 grid, Taskbar behaviors selectors and checkboxes merged under `personalization-taskbar.taskbar-behaviors`, unnamed `Other system tray icons` `ListView` bound to `AAA_SystemSettings_DesktopTaskbar_SystemTrayAppList`, Windows spotlight choices marked `equivalent`, font-set-independent `personalization-fonts` page frame).
> - Stand-in variants (`settings-system-1-charging.py`, `settings-system-1-discharging.py`, `settings-system-1-saver.py`, `settings-system-1-dual.py`) each target distinct output files (`system-1-charging.json`, `system-1-discharging.json`, `system-1-saver.json`, `system-1-dual.json`) so refreshing any variant preserves all other variants' records and hand annotations; live QEMU stand-in execution in WSL was terminated by `/usr/bin/earlyoom` under tight WSL memory and remains runnable when host/WSL memory allows.
> - Scoped baseline enforcement in `scripts/inventory/check-inventory.py` runs automatically on `check-inventory.py --surface settings` and full/staged/scratch checks (and supports `--baseline-pages BASELINE:PAGE[,PAGE...]`) with explicit `baseline-pages-missing` validation for unassignable rows; all 787 in-scope `settings/baseline.json` rows across all 61 Section 10 pages plus `AAA_SettingsPageGroupNetwork` are reconciled (219 matched on build `26300.9974` including `AAA_SystemSettings_DesktopTaskbar_SystemTrayAppList` and `AAA_SettingsPageGroupNetwork`, 568 hardware/feature-flag/offline-VM-gated rows documented in `docs/design/inventory/REFERENCE.md`), leaving 0 unmatched in-scope rows while keeping unfinished §11 rows open.

- [/] Devices capture records only the selected Mouse choices
  - P2, plan pass at `4744e2a54`, `scripts/inventory/surfaces/settings-devices.py:87-88`
  - Recommendation: Enable fixed-choice collection on the applicable Devices scenes, pass their environment exclusions, and publish the results through `combo_choice_records`. Recapture and check the option labels under each Mouse selector.
- [/] The tray-app exclusion misses the live list
  - P2, plan pass at `4744e2a54`, `scripts/inventory/surfaces/settings-personalization.py:30-34`
  - Recommendation: Identify the live ListView within the Other system tray icons group using its structural context. Recapture both Taskbar scenes and verify that the list frame and Hidden icon menu remain while installed-app descendants are absent.
- [/] Subpage collection starts without confirming navigation
  - P2, plan pass at `4744e2a54`, `scripts/inventory/surfaces/shared/settings_page.py:667-676`
  - Recommendation: Require each navigation callback to wait for a destination-specific control before returning the new content root. Extend case 9 so the parent remains queryable until that control appears, and verify that a transition timeout produces an incomplete capture.

- [/] Advanced display record IDs depend on the monitor and adapter
  - P2, plan pass at `353d402d6`, `docs/design/inventory/settings/system-1.json:53-56`
  - Recommendation: Give the selected-display group and adapter description stable identities based on their roles within Display information. Recapture and verify that changing both hardware names leaves the IDs of the specification rows unchanged.
- [/] AutoPlay publishes registered application handlers as fixed choices
  - P2, plan pass at `353d402d6`, `scripts/inventory/surfaces/settings-devices.py:95-96`
  - Recommendation: Distinguish registered handler entries from invariant AutoPlay actions at capture time. Verify with an additional registered handler that the fixed actions remain present and the application name stays out of parity IDs and labels.
- [/] Add VPN records only the selected protocol and sign-in method
  - P2, plan pass at `353d402d6`, `scripts/inventory/surfaces/settings-network.py:99-100`
  - Recommendation: Collect the fixed choices from the VPN type and sign-in selectors within the isolated dialog root, cancel the dialog, and verify both option sets under their respective parents in network.json.

- [/] Add VPN omits the pre-shared key field
  - P2, plan pass at `1a0db826a`, `scripts/inventory/surfaces/settings-network.py:54-56`
  - Recommendation: Capture a distinct dialog state after selecting the pre-shared-key protocol, wait for its key input, and verify the published record includes that field. Cancel without entering a key or saving a connection.
- [/] Add a device captures the chooser and skips all three destination pages
  - P2, plan pass at `1a0db826a`, `scripts/inventory/surfaces/settings-devices.py:100-102`
  - Recommendation: Open each kind from a fresh chooser, wait for its discovery or hardware-unavailable state, capture the dialog controls while excluding discovered device names, and cancel. Verify that each chooser button maps to a published destination.

- [/] Add a device accepts the chooser as proof of navigation
  - P2, plan pass at `332b8d2c7`, `scripts/inventory/surfaces/settings-devices.py:88-93`
  - Recommendation: Wait for a visible discovery marker such as `SelectDeviceHeading` or the hardware-unavailable marker `DeviceDiscoveryCantConnectHeading`. Raise `core.Incomplete` on timeout and test a chooser that remains visible after the click.
- [/] Installed fonts and their count become parity IDs
  - P2, plan pass at `332b8d2c7`, `scripts/inventory/surfaces/settings-personalization.py:32-34`
  - Recommendation: Identify the installed-family cards by their structure under Available fonts and give the count a stable role. Preserve the search and filter controls. Verify that two different installed-font sets produce the same page-frame IDs, and capture the family detail as a separate scene on an eligible fixture.
- [/] A populated VPN profile has no capture scene
  - P2, plan pass at `332b8d2c7`, `scripts/inventory/surfaces/settings-network.py:115-121`
  - Recommendation: Use the populated `lists` fixture to open one synthetic profile, confirm a profile-specific control, and capture the per-connection page under a stable ID. Verify that the published page contains its controls and excludes the fixture's connection name from parity IDs.

- [/] Remote Desktop capture stops before the confirmation dialog
  - P2, plan pass at `4e652503a`, `scripts/inventory/surfaces/settings-system-2.py:43-44`
  - Recommendation: Add a scene that invokes the switch, waits for the confirmation dialog, captures its prompt and actions, then cancels. Verify that the switch retains its original state and that system-2.json includes the dialog.
- [/] Advanced network settings records two destinations only as links
  - P2, plan pass at `4e652503a`, `scripts/inventory/surfaces/settings-network.py:151-156`
  - Recommendation: Add a scene for each button, confirm arrival with a destination-specific marker, and capture the controls available on the reference VM. Leave the reset action untouched and verify that both page records have their own children.
- [/] The documented Network recapture command omits its required VPN fixture
  - P3, plan pass at `4e652503a`, `scripts/inventory/surfaces/settings-network.py:10-12`
  - Recommendation: Add `--prepare lists:populated` to the module's example command so it matches the successful capture invocation recorded in section 10.

- [/] The disk-list exclusion misses the live hardware list
  - P2, plan pass at `f6308a24f`, `scripts/inventory/surfaces/settings-system-1.py:71-73`
  - Recommendation: Match the observed disk-list automation ID and retain its frame. Verify that changing the disk model and disk number leaves the published page IDs identical.
- [/] Printer Rename and Pause IDs contain the queue instance GUID
  - P2, plan pass at `f6308a24f`, `scripts/inventory/surfaces/settings-devices.py:34-39`
  - Recommendation: Derive printer action IDs from their roles within the printer-detail page. Verify that two queue instance GUIDs produce identical Rename and Pause IDs, then refresh devices.json.
- [/] Backup options and Drive optimization end at the launch buttons
  - P2, plan pass at `f6308a24f`, `scripts/inventory/surfaces/settings-system-1.py:181-186`
  - Recommendation: Follow both launch buttons, confirm the destination page or classic window, and capture its controls. Check the two destination IDs and their child counts explicitly.
- [/] The dual-display scene cannot collect the display-mode list
  - P2, plan pass at `f6308a24f`, `scripts/inventory/surfaces/settings-system-1-dual.py:19-21`
  - Recommendation: Collect and publish the fixed display-mode choices in the stand-in scene, exclude physical monitor selectors, and verify the published mode selector has its observed menuItem children.

- [/] About card IDs change with hardware and disk usage
  - P2, plan pass at `0593df0e9`, `docs/design/inventory/settings/system-2.json:116-131`
  - Recommendation: Assign structural identities and neutral value labels to the About summary cards and their value children in the capture module. Verify identical ID sets across two hardware configurations and two disk-usage readings, then refresh the published records.
- [/] System Part 2 captures launch buttons in place of required destinations
  - P2, plan pass at `0593df0e9`, `scripts/inventory/surfaces/settings-system-2.py:91-104`
  - Recommendation: Add scenes that invoke both buttons and verify their destination markers. Capture the troubleshooter list as a frame and the optional-feature picker without installing anything. If the picker encounters elevation, record that observed gate against the picker itself.
- [/] Running the deferred power captures still omits their fixed choices
  - P2, plan pass at `0593df0e9`, `scripts/inventory/surfaces/settings-system-1-charging.py:19-23`
  - Recommendation: Wire fixed-choice collection and publication into the power variant scenes as in the dual-display module. Verify the expected option children under the applicable power selectors during the deferred capture.

- [/] Color profile and HDR stop at their launch buttons
  - P2, plan pass at `58afb86ac`, `scripts/inventory/surfaces/settings-system-1.py:200-210`
  - Recommendation: Follow both buttons, wait for a destination-specific marker, and publish each page’s observed controls. Reconcile the Color profile baseline row against the captured group and document any hardware limitation at the specific control it affects.
- [/] The activated-fixture plan leaves Background in Windows spotlight mode
  - P2, plan pass at `58afb86ac`, `todo/08-graphics-ui/TODO-17-win11-parity-inventory.md:1463-1465`
  - Recommendation: Add Picture, Solid colour and Slideshow to the activated-fixture work. Select each mode, verify its distinguishing controls, capture its choices or dialog, and restore the original background.
- [/] The About device-model subtitle changes identity on bare metal
  - P2, plan pass at `58afb86ac`, `scripts/inventory/surfaces/settings-system-2.py:39-53`
  - Recommendation: Identify the model subtitle by its position under the Rename this PC card and give it a stable device-model role. Scope summary-value matching to the four summary cards and compare full About-page IDs and labels across VM and physical-model fixtures.

- [/] The dual-display run never opens Taskbar behaviors
  - P2, plan pass at `dc13741e4`, `scripts/inventory/surfaces/settings-system-1-dual.py:24-27`
  - Recommendation: Add a Taskbar behaviors scene to the dual-display capture plan. Enable taskbars on all displays if needed, capture both selectors' fixed choices, and verify each selector has its own option children before closing the fixture item.
- [/] A populated notification sender still has no capture path
  - P2, plan pass at `dc13741e4`, `scripts/inventory/surfaces/settings-system-1.py:237-242`
  - Recommendation: Use notifications:groups for a sender-detail scene, open one synthetic sender, require a detail-specific destination marker, and verify the resulting page and controls while keeping sender names out of parity IDs.
- [/] Published labels include descriptions beneath settings
  - P2, plan pass at `dc13741e4`, `docs/design/inventory/settings/devices.json:128-133`
  - Recommendation: Identify description elements by their role and parent in the Settings capture. Preserve their geometry with a neutral role label where needed, regenerate the affected records and coverage, and verify that the actual setting and button labels survive.

- [/] Scrolling loses the notification sender list frame
  - P2, plan pass at `a519dea24`, `scripts/inventory/surfaces/shared/settings_page.py:439-446`
  - Recommendation: Capture the sender list frame while it is visible and retain its parent relationship when assembling the Notifications page. Verify on notifications:groups that the frame and per-app destination both exist and that individual senders stay out of the list inventory.
- [/] Priority notifications publishes the configured apps as parity IDs
  - P2, plan pass at `a519dea24`, `scripts/inventory/surfaces/settings-system-1.py:94-100`
  - Recommendation: Treat the allowed-apps ListView as an environment list. Preserve Add apps and the list frame, then compare captures with different allowed apps to verify identical parity IDs.
- [/] Color profile baseline entries remain marked absent after capture
  - P2, plan pass at `a519dea24`, `docs/design/inventory/REFERENCE.md:519-520`
  - Recommendation: Bind the two baseline IDs to their corresponding Color profile records, remove the stale absence entries, and verify that the scoped baseline report counts both as matched.

- [/] Both baseline variants of a captured Notifications control are marked absent
  - P2, plan pass at `d4a13642c`, `docs/design/inventory/REFERENCE.md:667-668`
  - Recommendation: Determine which variant applies on the reference build, bind it to the captured ComboBox, and retain the feature-gate explanation for the inactive variant. Verify the scoped report counts the active row as matched.
- [/] Desktop Icon Settings publishes the local account name as a parity ID
  - P2, plan pass at `d4a13642c`, `docs/design/inventory/settings/personalization.json:282`
  - Recommendation: Give the user-files preview item a stable identity and label in the Desktop Icon Settings capture. Recapture it and verify that two different account names produce the same record.
- [/] The dual-display Taskbar capture reintroduces installed tray apps
  - P2, plan pass at `d4a13642c`, `scripts/inventory/surfaces/settings-system-1-dual.py:17-29`
  - Recommendation: Share the Taskbar tray-list exclusion between both capture modules and apply it to the record walk and choice collection. Verify the dual scene retains the list frame and multi-display choices with a populated tray, while omitting its app entries.

- [/] Two visible Advanced storage destinations have no capture scene
  - P2, plan pass at `1780299d6`, `scripts/inventory/surfaces/settings-system-1.py:276-293`
  - Recommendation: Open both cards from Advanced storage settings, verify a destination-specific control on each, and capture their controls with drive names excluded. Reconcile the six save-location rows against the observed destination before retaining any absence.
- [/] Full-window captures publish the signed-in account name
  - P2, plan pass at `1780299d6`, `scripts/inventory/surfaces/shared/settings_page.py:94-100`
  - Recommendation: Add a shared value rule and neutral label for the UserName child scoped to the account button. Refresh the affected records and verify that two different account names produce the same ID and label.

- [ ] Free-space changes alter parity IDs
  - P2, plan pass at `ad8683c53`, `docs/design/inventory/settings/system-1.json:434-438`
  - Recommendation: Treat the ListView under Local storage as an environment list in the capture module. Retain its frame, regenerate the inventory, and verify that different volume labels and free-space readings produce the same parity IDs.
- [ ] The parent Storage page satisfies the destination check
  - P2, plan pass at `ad8683c53`, `scripts/inventory/surfaces/settings-system-1.py:293-296`
  - Recommendation: Require the destination’s `Local storage` group and its volume ListView before collecting records. Add a regression where the click leaves the parent visible with `Get help` present and verify that the scene reports an incomplete capture.

---

## 11. Settings Inventory: Apps, Accounts, Language, Gaming, Accessibility, Privacy and Update

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- records the reference, draws nothing

**Inventory:** writes the files under `docs/design/inventory/settings/` named in each item

One item is one surface: write its capture module, run it in the reference VM, hand-write the fields the tool cannot read, and commit that surface's file once `check-inventory.py --surface <name>` passes. The section is reviewed and pushed once, after its last surface (operator decision 2026-11-14: capture work is grouped so each group is one review).

- [ ] Settings: Apps: writes `docs/design/inventory/settings/apps.json`
  - Installed apps: search, filter and sort lists, the three view modes, an app's menu, and the advanced options page
    - Menu: advanced options, modify, uninstall
    - Advanced options: permissions, background, defaults, terminate, repair, reset
  - Advanced app settings: where to get apps, share across devices, app execution aliases frame, archive apps
  - Default apps: search by file type or link type, the app list frame, an app's page (its types), and the chooser dialog
  - Offline maps, Apps for websites, Video playback: every control, with maps given its disposition
  - Startup: the list frame, the per-app switch and its impact label, the sort list
  - Optional features link and the Resume page where the build offers it
  - Reconcile against the `settings` baseline for these pages
  - Done when: `check-inventory.py --surface settings` passes; the default app chooser is recorded as a `dialog`, and no baseline row under these pages is unmatched.
- [ ] Settings: Accounts: writes `docs/design/inventory/settings/accounts.json`
  - The category page and Your info: the picture choices (camera, browse), the account kind row, the cloud sign-in entry with its disposition
  - Sign-in options
    - Every method as a role (face, fingerprint, PIN, security key, password, picture password) with its set up, change and remove dialogs
    - The additional settings group: dynamic lock, restart apps, show account details, use sign-in info after update
  - Email and accounts, Family, Windows Backup, Access work or school: frames, with each cloud-tied page's disposition
  - Other users: add account and every page of its dialog (local account path), an account's expander (change type, remove), and kiosk setup
  - Passkeys and Linked devices where the build offers them
  - Record the change password, create PIN and remove account dialogs with every field and the button order
  - Reconcile against the `settings` baseline for these pages
  - Done when: `check-inventory.py --surface settings` passes; the local account creation path is recorded page by page, and every cloud-tied page has a `disposition` other than `build`.
- [ ] Settings: Time and Language: writes `docs/design/inventory/settings/time-language.json`
  - Date and time: set automatically, the time zone switch and list, sync now, calendars in the taskbar, and the change date and time dialog
    - The zone list is fixed and is recorded by zone id, not display text
  - Language and region
    - The display language list, preferred languages and a language's options page (language pack, speech, handwriting, keyboards)
    - Country or region, regional format and its change formats sub-page (calendar, first day, short and long date, short and long time)
  - Typing: touch keyboard, text suggestions, autocorrect, multilingual suggestions, typing insights, and advanced keyboard settings
    - Advanced: input method override, per-app input, the language bar, hot keys
  - Speech: language, microphone setup, voices list frame
  - Record the administrative language settings link and the classic dialog it opens as owned by §13
  - Record the format strings each regional choice produces as examples of the pattern, not text
  - Reconcile against the `settings` baseline for these pages
  - Done when: `check-inventory.py --surface settings` passes; the regional format sub-page has all six format lists, and no baseline row under these pages is unmatched.
- [ ] Settings: Gaming: writes `docs/design/inventory/settings/gaming.json`
  - Game Bar: the controller button switch and shortcut entry, with the overlay itself given its disposition
  - Captures: the save location, record what happened, frame rate, quality, audio and cursor choices
  - Game Mode: the switch and the graphics link
  - Record which of these pages depend on a Microsoft service and give each its disposition
  - Decide under §6 whether the category ships as Gaming or folds its two real settings (capture and game mode) into System, and record the decision in the ledger
  - Reconcile against the `settings` baseline for these pages
  - Done when: `check-inventory.py --surface settings` passes; every record under the category has a `disposition`, and the ledger holds the category decision.
- [ ] Settings: Accessibility: writes `docs/design/inventory/settings/accessibility.json`
  - Vision group, part 1
    - Text size (slider and preview), visual effects (scroll bars, transparency, animation, dismiss notifications after)
    - Mouse pointer and touch (style, colour, size, touch indicator), text cursor (indicator, size, colour, thickness)
  - Vision group, part 2
    - Magnifier (zoom, increment, view, the reading and smoothing choices), colour filters (the six filters and the preview)
    - Contrast themes (the four themes and the editor's eight colour slots), narrator (every group as settings; the voices as a frame)
  - Hearing group: audio (mono, flash screen choices), captions (style list and the style editor's tabs), live captions
  - Interaction group: speech, keyboard, mouse keys, eye control
    - Keyboard: sticky, filter and toggle keys with every sub-switch, on-screen keyboard, underline access keys, the print screen key choice
  - Record each feature's keyboard shortcut and whether the shortcut can be turned off
  - Reconcile against the `settings` baseline for these pages
  - Done when: `check-inventory.py --surface settings` passes; the contrast theme editor has eight colour slot records, and sticky, filter and toggle keys each have their sub-switches.
- [ ] Settings: Privacy and Security: writes `docs/design/inventory/settings/privacy.json`
  - Security group: the security app link, find my device, device encryption, and the developer entry, each with its disposition
  - Windows permissions group: general, speech, inking and typing, diagnostics and feedback, activity history, search permissions, searching Windows
    - Searching Windows: indexing mode, the excluded folders frame, the advanced indexing link
  - App permissions group: one page per capability, each with the same three-level shape
    - Shape: device switch, apps switch, per-app list frame, recent activity
    - Location, camera, microphone, voice activation, notifications, account info, contacts, calendar, phone calls, call history, email, tasks, messaging, radios, other devices, app diagnostics
    - Automatic file downloads, documents, downloads folder, music library, pictures, videos, file system, screenshot borders, screenshots and screen recording
  - Record the shared shape once as a template record and each capability as an instance, so the builder writes one page and a table
  - Give telemetry, advertising id and cloud-tied pages their disposition; record what Impossible OS shows instead (a plain statement that nothing is sent)
  - Reconcile against the `settings` baseline for these pages
  - Done when: `check-inventory.py --surface settings` passes; every capability page listed above exists as a record that names the template record as its `parent` pattern, and no baseline row under these pages is unmatched.
- [ ] Settings: Windows Update: writes `docs/design/inventory/settings/update.json`
  - The category page: the status header in each state, the main button, and the update row with its progress
    - States: up to date, checking, available, downloading, installing, restart required, failed, paused, each reached through the local update source of §19
  - Pause updates and its duration list, update history (the grouped list frame, uninstall updates link), and advanced options
    - Advanced: other products, get me up to date, metered download, restart notification, active hours and its dialog, optional updates
    - Advanced, continued: delivery optimization and its sub-page, recovery link, restart apps, configured policies
  - The insider programme page as excluded, with the reason
  - Record the restart prompts outside Settings: the tray icon state, the toast, and the power menu's update variants, as owned by §8
  - Map each record to the Impossible OS update service's own states under `D10 T03` and record gaps as follow-ups in §15
  - Reconcile against the `settings` baseline for these pages
  - Done when: `check-inventory.py --surface settings` passes; the status header has one `state` record per state listed, and `check-inventory.py --baselines` shows zero unmatched `settings` rows across §10 to §11.
- [ ] Commit: `"inventory: settings inventory captured"` (one commit per surface file, the last one closes the section)

**Test checkpoint:** every surface item's own "Done when" line holds, `python3 scripts/inventory/check-inventory.py` exits 0 over the whole tree, and `inventory-report.py` lists every file this section names with a record count above zero. Platform: the reference VM for capture; the checker runs on Linux.

---

## 12. File Explorer and Common Dialogs Inventory

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- records the reference, draws nothing

**Inventory:** writes the files under `docs/design/inventory/explorer/` and `dialogs/` named in each item

One item is one surface: write its capture module, run it in the reference VM, hand-write the fields the tool cannot read, and commit that surface's file once `check-inventory.py --surface <name>` passes. The section is reviewed and pushed once, after its last surface (operator decision 2026-11-14: capture work is grouped so each group is one review).

- [x] File Explorer Frame: `docs/design/inventory/explorer/frame.json` (969 records; every `known-folders` row matched or absent)
- [x] File Explorer Views and Columns: `docs/design/inventory/explorer/views.json` (725 records; 8 modes x 2 layouts measured with icon size, 5 folder kinds' columns)
  - Capture each view mode as `metric` records: cell size, icon size, label lines, spacing, and the compact view variant
    - Extra large, large, medium and small icons, list, details, tiles, content
  - Capture the details view: the header, the default columns per folder kind, and the "choose details" dialog
    - Header: sort arrow, filter drop-down, resize, reorder, size to fit
    - Folder kinds: general, documents, pictures, music, videos; the dialog is a frame over the `known-folders` and property baselines
  - Capture Sort, Group by and Filter menus with their fixed entries, and the group header row with its collapse arrow and count
  - Capture the selection model by hand: click, Ctrl-click, Shift-click, rubber band, item check boxes, select all, invert, and the focus rectangle against the selection fill
  - Capture each special view
    - Home (quick access, favourites, recent as frames), Gallery, This PC (the drive tile with its usage bar and the device groups), Network
    - Recycle Bin (its own columns and command bar), a search results view (its header, the search options menu), a library, a compressed folder, an empty folder
  - Capture in-place rename, the new-item placeholder name pattern, and the info tip's row shape
  - Capture the drag image and the drop highlight in the list and on the navigation pane
  - Done when: `check-inventory.py --surface explorer` passes; all eight view modes have their metrics, and the five folder kinds each have a default column list.
- [x] File Explorer Context Menus and Commands: `docs/design/inventory/explorer/menus.json` (990 records; 14 triggers x modern + classic, 21 baseline verbs matched, Share with an environment list)
  - Capture the modern context menu for each trigger
    - A file (document, image, archive, executable, shortcut), a folder, a drive, a removable drive, the folder background
    - A navigation pane entry, a library, a Recycle Bin item, several items at once
  - Capture the icon row at the top of the modern menu (cut, copy, rename, share, delete) and when each is present
  - Capture the classic menu behind "Show more options" for the same triggers, and record both under one ledger entry of §6 with the merged order Impossible OS ships
  - Capture the New menu, the Send to menu, the Open with submenu frame, and the right-drag menu (copy here, move here, create shortcuts here, cancel)
  - Record by hand the verb table: for each verb its label, access key, shortcut, default (bold) status, and the item kinds it applies to
  - Capture the "see more" menu of the command bar and its extras per folder kind
    - Menu: undo, pin to quick access, select all, select none, invert selection, properties, options
    - Extras: map network drive, eject, format, mount, extract all, empty Recycle Bin
  - Match every `shell-commands` baseline verb to a record or document it absent
  - Done when: `check-inventory.py --surface explorer` passes; each trigger has both its modern and classic `contextMenu` records carrying the same `inconsistency` id, and no `shell-commands` baseline row is unmatched.
- [x] File Explorer Dialogs: `docs/design/inventory/explorer/dialogs.json` (1133 records; 6 Properties sheets, 34 tabs, 29 View-tree settings)
  - Capture the Properties sheet for a file, a folder, a shortcut, a drive and several items: each tab with every control and the button row
    - Tabs: General, Shortcut, Security, Details, Previous Versions, Sharing, Customize, Tools, Hardware, Quota, Compatibility
  - Capture the dialogs the sheet opens: Advanced Attributes, Change Icon, the permissions editor and its advanced form, Remove Properties, the folder picture chooser
  - Capture Folder Options: the General, View and Search tabs, with the View tab's advanced settings tree recorded entry by entry (each is a fixed setting)
  - Capture the file operation dialog: the compact and detailed forms, the speed graph frame, pause and cancel, several operations stacked, and the taskbar progress it drives
  - Capture the conflict and error dialogs
    - Replace or skip, the compare chooser with its two columns, folder merge, "file in use", "access denied" with its elevation button
    - "Path too long", "not enough space", and the delete confirmations (to Recycle Bin, permanent, too large)
  - Capture the wizards: extract compressed folder, map network drive, add a network location, format, and the eject and "problem ejecting" messages
  - Capture Open with: the app list frame, the "always" and "just once" buttons, and the "choose another app" form
  - Done when: `check-inventory.py --surface explorer` passes; every property sheet tab is a `dialogTab` whose `itemCount` matches, and the Folder Options View tree has one `setting` per entry.
- [x] Common Dialogs: `docs/design/inventory/dialogs/common.json` (553 records; 31 dialogs, the Save dialog with an application's Encoding control, all seven message box button sets in order)
  - Capture the Open and Save dialogs
    - The embedded Explorer frame, the file name row, the type filter, the encoding or extra control slot, the button row
    - The overwrite prompt, and the multi-select and folder-pick variants
  - Capture the older dialogs still shipped
    - Browse for Folder (tree form), the classic colour dialog (basic grid, custom grid, the picker), the font dialog (three lists, effects, sample, script), Find and Replace, Page Setup
  - Capture the Print dialogs: the classic one (printer list frame, range, copies, the preferences button); Notepad's Print is measured as showing that same dialog, and the modern one moves to §13 (Photos' Print)
  - Capture the message box: the four icons as roles, the button sets, default button, the width rule for long text, and the sound each plays
    - Button sets: OK, OK Cancel, Yes No, Yes No Cancel, Retry Cancel, Abort Retry Ignore, Cancel Try Continue
  - Capture the task dialog: main instruction, content, command links, radio buttons, the verification check box, the expander, the footer, and the progress bar
  - Capture the credential prompt, the About dialog frame, and the "program not responding" and crash report dialogs
  - Record all dialog frames found under the dialog generations ledger entry of §6, with the one frame, margin scale and button order Impossible OS ships
  - Done when: `check-inventory.py --surface dialogs` passes; the seven message box button sets each have a record with their order, and every dialog carries the dialog generations `inconsistency` id.
- [x] Shared shot-store lock: `capture.held()` takes `/mnt/d/11/ref-shots.lock` with the checkout lock in all four publishers.
- [x] Commit: one commit per surface file, the last one closes the section

**Test checkpoint:** every surface item's own "Done when" line holds, `python3 scripts/inventory/check-inventory.py` exits 0 over the whole tree, and `inventory-report.py` lists every file this section names with a record count above zero. Platform: the reference VM for capture; the checker runs on Linux.

---

## 13. Control Panel, System Tools and Inbox Apps Inventory

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- records the reference, draws nothing

**Inventory:** writes the files under `docs/design/inventory/control-panel/`, `tools/` and `apps/` named in each item

One item is one surface: write its capture module, run it in the reference VM, hand-write the fields the tool cannot read, and commit that surface's file once `check-inventory.py --surface <name>` passes. The section is reviewed and pushed once, after its last surface (operator decision 2026-11-14: capture work is grouped so each group is one review).

- [ ] Control Panel Frame and Applet List: writes `docs/design/inventory/control-panel/frame.json`
  - Capture the Control Panel window: the address bar, the search box, "View by" (category, large icons, small icons), and the category layout (eight categories with their task links)
  - Capture the all-items list in icon view: every applet by canonical name, in order, matched to the `control-panel` baseline
  - Capture each category's second-level page: its headings and task links
  - Mark each applet page `replaced` under the `settings-home` ledger entry of §6, with `mergedInto` naming the Settings page of §10 to §11 that holds it; a setting with no Settings twin stays `build` with `placedUnder`
    - Record the Settings page whose "Related settings" link opens the applet: it is where a Control Panel-only setting lands
    - Fill `placement` of `settings-home`: each captured category record to the Settings page that takes its settings with no such link
  - Capture the Windows Tools folder: every entry by name, matched to the sections of §13 that inventory it
  - Capture the task pane links on the left of applet pages as a frame
  - Done when: `check-inventory.py --surface control-panel` passes; `check-inventory.py --baselines` shows zero unmatched `control-panel` rows, and every applet record carries `mergedInto`.
- [ ] Control Panel Property Sheets: writes `docs/design/inventory/control-panel/sheets.json`
  - Sound: Playback, Recording, Sounds, Communications tabs, a device's Properties sheet and each of its tabs, and the sound event list as event names
  - Mouse and Keyboard properties: every tab and control (buttons, pointers and the scheme list, pointer options, wheel, hardware; speed, hardware)
  - System Properties: Computer Name, Hardware, Advanced, System Protection, Remote, and the dialogs they open
    - Performance options with its three tabs and the visual effects list entry by entry
    - Virtual memory, user profiles, startup and recovery, environment variables and its editors
  - Power Options: the plan list, the plan's page, and the advanced settings tree entry by entry
  - Region and Date and Time: every tab, the customize format sheet's tabs, additional clocks, internet time
  - Every remaining applet with disposition `build`: the page or sheet, every tab, every control
    - Programs and Features, Windows Features, Default Programs, User Accounts, Credential Manager, Indexing Options, File History, Backup and Restore, Recovery, Internet Options, Devices and Printers, Fonts
    - Ease of Access Center, Network and Sharing Center, Firewall, Security and Maintenance, Storage Spaces, Work Folders, Speech Recognition, Colour Management, AutoPlay, Troubleshooting
  - Record each sheet's home under the Settings and Control Panel ledger entry of §6, as for the applets above
  - Split this section into one section per applet group if the record count passes 1,500, filing the new sections last in this file
  - Done when: `check-inventory.py --surface control-panel` passes; every applet of §13 with disposition `build` has at least one `dialog` or `page` record here, and each `dialogTab` has a matching `itemCount`.
- [ ] Task Manager: writes `docs/design/inventory/tools/task-manager.json`
  - Capture the frame: the navigation pane and its collapsed form, the title bar search box, the command bar per page, and the settings page
  - Processes: the three groups (apps, background, system), every available column, the context menu, expand to windows, and the command bar
    - The heat colouring levels and the status column icons are recorded as roles
    - Command bar: run new task, end task, efficiency mode
  - Performance: the resource list, each resource's graph frame and statistics rows, the graph's context menu, and the link to the resource monitor
    - Resources: CPU, memory, each disk, each network adapter, each GPU
    - Graph menu: logical processors, kernel times, summary view, copy
  - App history, Startup apps, Users: every column, context menu and command
  - Details: every available column (the full "select columns" list), the context menu, and the Services page with its columns and menu
    - Menu: priority, affinity dialog, analyse wait chain dialog, create dump, UAC virtualization, go to service
  - Settings: default start page, update speed, window management switches
  - Record the dialogs: run new task, end process confirmation, set affinity, and the summary and always-on-top forms
  - Done when: `check-inventory.py --surface tools` passes; each of the seven pages is a `page` record, and the Processes and Details column lists carry their `itemCount`.
- [ ] Management Consoles: writes `docs/design/inventory/tools/consoles.json`
  - Capture the console frame once: menu bar, toolbar, the scope tree, the result pane, the actions pane, the status bar, and the Action and View menus
  - Device Manager: the category tree as category names, the toolbar, the View menu modes, a device's context menu, and the device Properties sheet
    - Sheet tabs: General, Driver, Details and its property list, Events, Resources, Power Management
  - Disk Management: the volume list columns, the graphical view, every context menu, and each wizard and dialog
    - Graphical view: disk row, partition block, legend as roles. Menus: disk, partition, unallocated space
    - Wizards and dialogs: new simple volume, extend, shrink, change letter, format, initialize disk, convert, properties
  - Event Viewer: the tree, the event list columns, the detail pane's two tabs, the actions pane, filter and custom view dialogs with every field
  - Services: the list columns, the extended and standard tabs, a service's Properties sheet (General, Log On, Recovery, Dependencies), and the toolbar's control buttons
  - Task Scheduler: the tree, the task list, the detail tabs, and the create task dialog with each tab
    - Tabs: General, Triggers and the trigger editor, Actions and the action editor, Conditions, Settings
  - The remaining consoles: the tree, the list columns, and each Properties sheet
    - Computer Management, Local Users and Groups, Performance Monitor, Shared Folders, Local Security Policy, Group Policy editor, Certificates
  - Split into one section per console if the record count passes 1,500, filing the new sections last in this file
  - Done when: `check-inventory.py --surface tools` passes; the shared console frame is recorded once and each console names it as `parent` pattern; every wizard is recorded page by page with contiguous `order`.
- [ ] System Utilities: writes `docs/design/inventory/tools/utilities.json`
  - Registry Editor: menu bar and every menu, the address bar, the tree, the value list columns, the context menus, the five value editors, find, permissions, export and import, favourites
  - Resource Monitor: the five tabs, each table's columns, the graphs pane, and the filter check boxes
  - System Information: the tree's category names, the two-column list, find, and the File menu
  - System Configuration: the General, Boot, Services, Startup and Tools tabs with every control and the boot advanced options dialog
  - Disk Cleanup and Optimize Drives: the category list as entries, the buttons, the schedule dialog
  - The security app: its navigation list and each area's page as frames
    - The scanning engine gets its disposition; the firewall, account and device pages are recorded as settings
  - The smaller tools as frames with every tab and control
    - Character Map, the remote desktop client, the memory diagnostic, the reliability monitor, the system restore wizard, the graphics diagnostic tool
  - The command prompt and console host property sheet: Options, Font, Layout, Colours, Terminal tabs
  - Done when: `check-inventory.py --surface tools` passes; every Windows Tools entry of §13 resolves to a record in this section.
- [ ] Inbox Apps: Notepad, Calculator, Paint: writes `docs/design/inventory/apps/notepad.json`, `calculator.json`, `paint.json`
  - Notepad: the tab row, the menu bar and every menu entry with its shortcut, the editor area, the status bar, and the settings page
    - Status bar items: position, characters, zoom, line ending, encoding
    - Also the formatting bar where the build has one, the find and replace bar, go to, and the font page
  - Notepad dialogs and states: unsaved changes prompt, the unsaved tab indicator, session restore on start, the encoding and line ending choices on save, print and page setup
  - Calculator: the navigation menu's mode list, the display, the history and memory panes, always-on-top form
    - Modes: standard, scientific, graphing, programmer, date calculation, and every converter
  - Calculator key grids: every key of the standard, scientific and programmer grids in row and column order with its keyboard key
    - Programmer mode also has the word size, base and bit keypad controls
  - Paint: the menu, the toolbar groups in order, every tool and shape by name, the colour palette size, the canvas handles, the status bar, and the layers pane
    - Groups: selection, image, tools, brushes, shapes, size, colours, layers
  - Paint dialogs: resize and skew, image properties, edit colours, save formats list, and the assistant features with their disposition
  - Reconcile each app against the app TODO that will own it (`D11 T08`, `D11 T09`, `D10 T02`; `D09 T10` is now a pointer to `D11 T08`) and note in §15 where two files claim one app
  - Done when: `check-inventory.py --surface apps` passes; every menu has an `itemCount`, every calculator key has a `shortcut`, and the three files together name no record without a `disposition`.
- [ ] Inbox Apps: Capture, Media, Clock and Terminal: writes `docs/design/inventory/apps/snipping.json`, `media.json`, `clock.json`, `terminal.json`
  - Snipping Tool: the main window (new, mode list, delay list, record toggle), the editor's toolbar, and its settings page
    - Toolbar: pen, highlighter, eraser, ruler, crop, text actions, shapes, undo, redo, save, copy, share
  - Photos: the navigation list, the gallery grid, the viewer's toolbar and film strip, the info pane, and the editor's tabs with each control
    - Editor tabs: crop, adjust, filter as names, mark-up; cloud sources get their disposition
  - Photos' Print: the modern Print dialog (preview side, settings side, More settings), which Notepad does not show on the reference build (XREF: §12 Common Dialogs, the `print-modern` state record)
  - Media Player: the navigation list, the library views, the now playing page, the transport bar in order, the mini player, the equalizer, and the settings page
  - Clock: the five pages (focus sessions, timer, alarm, stopwatch, world clock), each page's cards and add or edit dialogs
  - Sound Recorder and Sticky Notes: the recording list, the waveform frame and transport; the note window's toolbar and the notes list, with sync given its disposition
  - Terminal: the tab row and its drop-down, the settings tree, the command palette, the search bar, and the pane commands
    - Settings tree: startup, interaction, appearance, colour schemes, rendering, actions, each profile's pages
  - Reconcile each app against its owning TODO (`D11 T12`, `D11 T11`, `D11 T06`, `D11 T13`, `D09 T08`) and note gaps in §15
  - Done when: `check-inventory.py --surface apps` passes; each app file has one `surface` record and every settings page under it is a `page` with a matching `itemCount`.
- [ ] Accessibility Tools: writes `docs/design/inventory/tools/accessibility.json`
  - Magnifier: the toolbar (zoom out, zoom in, the level, views list, reading controls, settings), the three views (full screen, lens, docked), and the lens size limits
  - On-Screen Keyboard: every key by row and column for the standard layout, the options dialog, the prediction bar, and the hover and scan modes
  - Narrator: the home window's links, and the command table (every command with its key chord) recorded as `shortcut` records
  - Voice access and live captions: the bar, its menu and settings, and the caption window's position choices
  - The accessibility flyout on the sign-in screen and in quick settings: the switch list
  - Record the system-wide effects each tool has on other surfaces as `behaviour` on the tool's record
    - The focus highlight, the text cursor indicator, colour filters applied at the compositor
  - Reconcile against `D10 T06 §1` to `§8` , `T07 §3` (the screen-reader hooks Narrator sits on) and `D11 T13 §4` (the On-Screen Keyboard), and note gaps in §15
  - Done when: `check-inventory.py --surface tools` passes; the on-screen keyboard has one record per key with a contiguous `order` per row, and every Narrator command has a `shortcut`.
- [ ] Windows Tools: writes `docs/design/inventory/tools/windows-tools.json`
  - Capture the Windows Tools folder window and every entry in it, each matched to its `start-apps` row (the 35 rows Start does not list on 26300.9974, among them Command Prompt, Run, Control Panel and the management consoles)
  - Done when: `check-inventory.py --surface tools` passes and `check-inventory.py --baselines` shows zero unmatched `start-apps` rows
- [ ] Commit: `"inventory: control panel, system tools and inbox apps inventory captured"` (one commit per surface file, the last one closes the section)

**Test checkpoint:** every surface item's own "Done when" line holds, `python3 scripts/inventory/check-inventory.py` exits 0 over the whole tree, and `inventory-report.py` lists every file this section names with a record count above zero. Platform: the reference VM for capture; the checker runs on Linux.

---

## 14. Shortcut, Gesture, Metric, Motion and State Catalogues

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- records the reference, draws nothing

**Inventory:** writes the files under `docs/design/inventory/input/` and `system/` named in each item

One item is one surface: write its capture module, run it in the reference VM, hand-write the fields the tool cannot read, and commit that surface's file once `check-inventory.py --surface <name>` passes. The section is reviewed and pushed once, after its last surface (operator decision 2026-11-14: capture work is grouped so each group is one review).

- [ ] Keyboard Shortcut Catalogue: writes `docs/design/inventory/input/shortcuts.json`
  - Note: No machine list of shortcuts exists, so this catalogue is recorded by hand and each chord is pressed once in the VM to confirm what it does.
  - Windows key chords: every letter, digit, arrow, punctuation and function key combination with the Windows key, alone and with Shift, Ctrl and Alt
  - Window management: Alt-Tab family, Alt-F4, Alt-Space, Alt-Esc, Ctrl-Alt-Tab, the snap chords, the virtual desktop chords
  - Text editing: caret movement, selection, clipboard, undo and redo, word and paragraph moves, and the delete variants, as the one table every text control follows
  - Dialogs and controls: Tab order, access keys, Enter and Esc defaults, F4, Space, arrow navigation in lists, trees, tabs, menus and grids, type-ahead find
  - File Explorer and the desktop: every chord of §12 collected into the table
  - Taskbar, Start and flyouts: focus cycling (Win-T, Win-B, Win-A, Win-N), Shift and Ctrl click variants, and the context menu key
  - Record each chord's scope (global, shell, window, control) and whether an app may override it
    - A chord two surfaces use for different things becomes a ledger entry of §6
  - Done when: `check-inventory.py --surface input` passes; no two `shortcut` records share a chord and scope, and every Windows key chord has a `behaviour`.
- [ ] Pointer, Touch and Pen Gesture Catalogue: writes `docs/design/inventory/input/gestures.json`
  - Mouse: click, double-click, right-click, middle-click, wheel and horizontal wheel, Ctrl-wheel zoom, drag threshold, hover time, and the extra buttons (back, forward)
    - Double-click time and distance thresholds are read from the system metrics
  - Touchpad: one, two, three and four finger taps, two-finger scroll and pinch, three and four finger swipes in each direction with their default actions
  - Touch: tap, press and hold (the ring and the menu), swipe from each screen edge, pan with inertia and the boundary bounce, pinch, and the hit-target size rule
  - Pen: tap, barrel button, eraser, hover, press and hold, and the pen menu as a frame
  - Drag and drop: modifier keys and the effect each selects, the drop cursors by role, spring-loaded folders and taskbar buttons, auto-scroll at edges, and Esc to cancel
  - Scrolling: lines per notch, the smooth scroll curve, the scroll bar's click-to-page and Shift-click-to-jump, the overlay scroll bar's reveal and collapse timing
  - Record each numeric threshold as a `metric` record with its source (the system metric or parameter name it was read from)
  - Done when: `check-inventory.py --surface input` passes; every threshold is a `metric` with a `source`, and each touchpad gesture names its default action.
- [ ] Metrics, Motion, Sound and Cursor Catalogue: writes `docs/design/inventory/system/metrics.json`, `motion.json`, `sounds.json`, `cursors.json`
  - Add `capture-ui.py --metrics`: reads every system metric and every system parameter that is a size, a time or a count, and writes one `metric` record each with the name it was read by
  - Record the system colour roles (the element names, not the values) and the type ramp: each named text style's size, weight and line height as measured from the reference surfaces
  - Record text metrics per type ramp style as numbers: ascent, descent, line gap, and the advance width of each printable ASCII character and of 20 fixed test strings, so a metric-compatible font can be proven to lay out identically
  - Add `scripts/inventory/measure-motion.py`: records a surface into the scratch directory and writes one `motion` record
    - It records at the display's refresh rate, tracks one edge of the moving element, and writes duration, distance and the nearest cubic curve
    - The recording is kept in `D:\11\ref-shots\motion\` with its frame timestamps and raw edge samples, hashed into `shots.json`, so a curve is re-fitted without the VM
  - Measure the motions
    - Window open, close, minimize, maximize and restore; Start, flyout and menu open and close; toast in and out; a notification card collapsing on dismissal; Task View and desktop switch
    - Hover and press on a button; the page transition in Settings; the tab switch underline; the progress ring's cycle
  - Record the sound events by name and role with their trigger; no sound file is recorded
    - Default beep, critical stop, exclamation, notification, device connect and disconnect, and the rest of the event list of §13
  - Record the cursor roles with hot spot and nominal size; no cursor file is recorded
    - Arrow, text, busy, working in background, the eight resize directions, move, link, unavailable, precision, pen, the drag effects
  - Record the elevation levels found: which surfaces cast a shadow, its extent and offset, per surface kind
  - Done when: `check-inventory.py --surface system` passes; each motion listed has a `motion` record with a duration between 50 and 1,000 milliseconds, and every motion has its recording and samples listed in `shots.json`.
- [ ] Visual States, Themes and Scale Variants: writes `docs/design/inventory/system/states.json` and per-profile bounds files
  - Add `capture-ui.py --profile <id>`: re-captures a surface under another profile and writes only `id` and `bounds` to `<surface>/<file>.<profile>.json`, so layout rules can be derived from the five scale points of §19
  - Re-capture the desktop, taskbar, Start, quick settings, window chrome, Settings frame and File Explorer frame under every scale profile of §19 (125 to 200 percent), and derive for each `metric` whether it scales, stays fixed or rounds
  - Add `scripts/inventory/sample-colours.py`: samples an element's fill, border and text colour in a given state from a screenshot in the scratch directory
    - It writes them as colour roles with their measured values in light and in dark
  - Record the state matrix for each control type of the `controls` baseline, in light, dark and all four contrast themes
    - States: rest, hover, pressed, disabled, focused (keyboard), selected, selected and hover
  - Record the focus visual: the two-ring rectangle, its thickness, offset and corner rule, and which surfaces still draw the older dotted rectangle (a ledger entry of §6)
  - Record the materials: which surfaces use the wallpaper-tinted backdrop, which use the blurred translucent one, and which are opaque
    - Also what each falls back to when transparency is off, on battery saver and in a contrast theme
  - Record the accent colour's uses: which elements take the accent, and the light and dark variants derived from it
  - Done when: `check-inventory.py --surface system` passes; every control type of the `controls` baseline has all seven states in light, dark and the four contrast themes, and each metric of the seven re-captured surfaces has a scaling class.
- [ ] Commit: `"inventory: shortcut, gesture, metric, motion and state catalogues captured"` (one commit per surface file, the last one closes the section)

**Test checkpoint:** every surface item's own "Done when" line holds, `python3 scripts/inventory/check-inventory.py` exits 0 over the whole tree, and `inventory-report.py` lists every file this section names with a record count above zero. Platform: the reference VM for capture; the checker runs on Linux.

---

## 15. Inventory-to-Roadmap Authoring

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- writes roadmap sections, it draws nothing

The step that turns records into precise work: every record ends up owned by exactly one roadmap section, written so an implementer with no other context can build it.

> [!WARNING]
> **Never create a second home.** Most surfaces already have a roadmap file (taskbar: `TODO-10`, Start and tray: `TODO-11`, window manager: `TODO-08`, file manager: `D09 T09`, control panel: `D09 T11`). A record is assigned to the existing section that covers it; a new section is filed only for records no section covers, with the next free number, body last, and an Implementation Order row.

- [ ] Write `scripts/inventory/author-sections.py --surface <name>`: lists the surface's records grouped by parent, the existing sections whose text names them, and the records no section names
- [ ] For each surface in the order of `authoring.json`, add an `**Inventory:** <id prefix>` line to each existing section that owns records
  - Correct the section's wording where it disagrees with the captured record: the reference wins over older wording, and a deliberate departure cites its ledger entry
- [ ] For uncovered records, draft one new section per coherent group of at most 10 checklist items in the owning file
  - Each item names one record id, the control from `TODO-19` it is built with, its position rule and its `behaviour`
- [ ] Generate each new section's item skeleton from the records (`author-sections.py --draft`), then rewrite it by hand: the script proposes, the author decides
- [ ] File the missing owners found during capture, each through `/create-todo` with a reciprocal XREF here
  - The Settings pages beyond the frame (`D09 T11 §2` owns the navigation frame and applet rows, not the System, Personalization and other pages), a consoles frame, the secure screens, first-run setup pages, and any inbox app with no file
  - From `session/boot.json` (reconciled 2026-11-18 against `D01 T14`, `T15`, `T22`, `D08 T13`, `D01 T07`, `D10 T04`, `D02 T28`): no owner for the firmware logo, the Restarting screen, the recovery page tree, the repair progress and failure screens, Startup Settings, and the black stop layout
    - Natural owners: firmware logo and Restarting in `D08 T13`; the recovery pages and repair screens in `D01 T22 §7`; Startup Settings in `D08 T13 §5`; the stop layout in `D02 T28`, whose screen is blue with detail
    - Partial: the Safe mode build line is not in `D08 T13 §5`'s corner marks; the boot menu's options page maps to `D01 T07` hotkeys, not a page
    - Differs: `D08 T13 §1` centres the logo at 40% and the spinner at 70% of the height, where the capture measures 50% and 78%
    - Differs: `D08 T13 §5` draws red corner marks and starts no desktop, where Windows draws white marks over a Safe mode desktop
    - Each difference takes a parity decision, or a ledger entry, when its records are assigned
- [ ] Resolve any double ownership the capture finds (the 2026-11-14 audit moved the apps that had two homes into `11-apps` and left pointers behind)
  - Name one owner per app and turn the other into an XREF, never by deleting shipped work
- [ ] Run `python3 scripts/todo-plan.py --sync` and rebuild the todo-graph cache after each surface, and commit one surface per commit
- [ ] Finish when `inventory-report.py --owners --check` exits 0
- [ ] Commit: `"todo: every inventory record owned by one section"`

**Test checkpoint:** `python3 scripts/inventory/inventory-report.py --owners --check` exits 0 with `owners: N records, 0 without owner, 0 with two owners`. `bash scripts/lint.sh` passes, including Checks 22, 23, 30 and 37.

---

## 16. Built-OS Layout Check

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- a comparison tool, it draws nothing

The inventory measures the reference; this measures Impossible OS against it, so "1:1" is a number and a regression is a failing test.

- [ ] Write `scripts/inventory/layout-check.py`: boots the image under QEMU at 1920 by 1080 and reads the automation tree through the transport of `TODO-07 §6`
  - Each element maps to an inventory record by the `inventoryId` its automation node carries (`TODO-07 §1`)
- [ ] Compare per record: present, order under its parent, control type, label, and bounds with no tolerance: a `metric` record and an element's bounds match the reference to the pixel at each capture profile
- [ ] Skip a record whose `disposition` is `excluded`, and compare an `equivalent` on presence and position only
- [ ] Apply the consistency ledger: a record with an `inconsistency` id is compared against the ledger's `rule` value, not the captured variant
- [ ] Write the result to `build/inventory/layout-report.json` and print `layout: N matched, M differ, K missing` with the first 20 differences
- [ ] Add the check to the smoke matrix as an advisory leg, blocking only for the surfaces listed in `docs/design/inventory/enforced.json`
  - Create `enforced.json` empty here; a surface is appended once every record it holds is owned and built
- [ ] Write a fixture test: a recorded automation tree with one moved control must report exactly one difference
- [ ] Commit: `"inventory: built-OS layout check against the reference"`

**Test checkpoint:** on the fixture, `layout-check.py --tree fixture.json` prints `layout: 11 matched, 1 differ, 0 missing` and exits 1. On the built image the command completes and writes `build/inventory/layout-report.json`. Test on: QEMU TCG and KVM.

---

## 17. Design Spec Reconciliation

**Release:** later

> **Spawned-by:** root

**Design:** [`shell.md#taskbar`](../../docs/design/shell.md#taskbar), [`shell.md#start-menu`](../../docs/design/shell.md#start-menu), [`shell.md#window-chrome`](../../docs/design/shell.md#window-chrome), [`controls.md#which-rules-apply-to-every-control`](../../docs/design/controls.md#which-rules-apply-to-every-control)

The spec was written before the reference was measured. This section makes it agree with the inventory, and makes the ledger's rules the spec's rules.

- [ ] Write `scripts/inventory/spec-diff.py`: lists every size, radius, spacing, type and motion token in `docs/design/tokens.json` that differs from its `metric` or `motion` record
  - The token to record map lives in `docs/design/inventory/token-map.json`
- [ ] Correct `tokens.json` where it differs from the reference and no ledger rule says otherwise; regenerate `include/desktop/theme_tokens.h` with `scripts/site/gen_theme_header.py`
  - The `material` tokens are not corrected toward the reference: the ledger entry `glass-material` makes the fill ours
- [ ] Rewrite each section of `docs/design/shell.md` whose measurements changed, citing the inventory record ids beside each number
- [ ] Add to `docs/design/controls.md` every control of the `controls` baseline it lacks, with its measurements and state matrix from §14
- [ ] Add a "Consistency rules" section to `docs/design/index.md` generated from `consistency.json`, so each rule is published once
- [ ] Record the one existing deliberate departure (the frostier glass) as a ledger entry or remove it
  - Owner direction of 2026-11-14: the shell is 1:1 except where it is made more consistent
- [ ] Make lint Check 30 run `spec-diff.py --check` so a token cannot drift from the reference again
- [ ] Commit: `"design: spec measured from the Windows 11 inventory"`

**Test checkpoint:** `python3 scripts/inventory/spec-diff.py --check` prints `spec: 0 tokens differ from the reference` and exits 0. `python3 scripts/site/build.py --check` passes and `include/desktop/theme_tokens.h` is regenerated with no hand edit.

---


## 18. Pixel Comparison Against Reference Screenshots

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- a comparison tool, it draws nothing

The layout check proves every element is in the right place. This proves the pixels: the built surface is compared with a screenshot of the reference, and only the replaced copyrighted regions and the fill of a glass surface may differ.

- [ ] Read the reference screenshots §3 saved during the campaign, through `shots.json`; never start the VM
  - A surface or state with no shot is a capture gap filed in `REFERENCE.md`, not a reason to capture during a comparison
  - The screenshots are Microsoft's pixels: they stay outside the repository; `check-no-ms-assets.py` of §4 refuses them
- [ ] Write `scripts/inventory/pixel-check.py --surface <name>`: renders the same surface and state in Impossible OS under the headless compositor at the same profile and compares it with the reference screenshot
- [ ] Build the mask from the inventory: regions whose record is an icon, an image, a wallpaper area or a text run are masked; every other pixel is compared
- [ ] Same shape, own fill: the interior of a glass surface (`docs/design/shell.md#materials`, ledger entry `glass-material`) is masked, and its rectangle, corner radius, border, text and icons are compared with the reference like any other
  - The masked fill is compared with our own render of the same material over the same backdrop, at most 2 per channel, so the glass cannot drift from `tokens.json` either
- [ ] Unmasked pixels must be equal: no geometry tolerance, exact colour for solid fills, and a difference of at most 2 per channel inside blurred backdrop and shadow areas
- [ ] Masked text regions are compared by their ink box: same origin, same advance width and same line count as the reference, using the text metrics recorded in §14
- [ ] Masked icon and image regions are compared by rectangle only: same position and size
- [ ] Skip every region whose record is `replaced` or `equivalent`, or carries `placedUnder` (it is compared by size only, at its new place): it has no reference pixels to match, and §16's layout check holds it to its design instead
- [ ] Output `build/inventory/pixel-report.json` and `pixel: N surfaces, M differ` with, per differing surface, the count of differing pixels and their bounding boxes; write a difference image to the scratch directory, never to the repository
- [ ] Wire it beside the layout check: advisory until a surface is fully built, then blocking for the surfaces listed in `docs/design/inventory/enforced.json`
- [ ] Commit: `"inventory: pixel comparison against reference screenshots"`

**Test checkpoint:** with a fixture reference and a fixture render that differ by one pixel outside any mask, `pixel-check.py --fixture` prints `pixel: 1 surfaces, 1 differ` and exits 1; the same pair differing only inside a text mask with equal ink boxes exits 0. Platform: reference screenshots from the campaign store; the comparison runs on Linux against QEMU TCG and never starts the VM.

---

## 19. Capture Matrix and Profile Matrix

> **Spawned-by:** §2 (split)

**Design:** n/a -- prepares the reference machine and its expected captures, it draws nothing

Capture once only works if the campaign knows, before it starts, every surface, state and profile it must take, and the VM can actually show each one. This section writes that list and the profiles each entry is taken under; §22 adds the profiles that need a changed machine, §20 builds the fixtures that make each entry reachable, §21 covers the hardware-gated entries with stand-ins and §27 with host captures.

- [x] `docs/design/inventory/expected.json`: the capture matrix, reconciled by `--campaign --check`, which also refuses an unknown profile
- [x] The live profile matrix (scaling to 175, dark, four contrast themes, text 150) in `profiles.json` and `REFERENCE.md`, applied by `guest/set-profile.ps1` in `-Verify -Profile` and `capture.py --profile`
- [x] Commit: `"inventory: capture matrix and profile matrix"`

**Test checkpoint:** `python3 scripts/inventory/inventory-report.py --campaign --check` against a fixture tree fails naming the row when one whole surface is deleted, and again when one state of one profile is deleted; `ref-vm.ps1 -Verify -Profile live` reports every live profile of the matrix.

> **Verified:** 2026-11-16 | commit `58f2a3fe3` | 3/3 items | 85 capture and 17 report tests OK; `ref-vm.ps1 -Verify -Profile live` passes all nine live profiles then `fhd-100`; a Notepad capture under `fhd-100-dark` passes
> **Quality reviewed:** 2026-11-16 | Codex 6x (round 2x, performance 2x, completion 2x) | 1H+1M fixed, 0 open | scope: N/A (host and guest tooling, no kernel surface)

---

## 20. Capture Fixtures

> **Spawned-by:** section 19 (split)

**Design:** n/a -- guest fixture scripts, it draws nothing

The states a capture must reach without real user data: fictional list payloads and deterministic notifications, each a guest script that `capture.py --prepare` runs before the walk. The setup replay is §9's (from §2's `pre-oobe`); controlled service states are §23's.

- [x] The fixture runner: `fixtures/<name>.ps1` with `-Variant` and `-State`, `capture.py --prepare`, `fixtures/run.py --twice`, and the campaign check naming a row whose fixture is missing
- [x] Synthetic list fixtures (`lists`): files, apps, printers, VPNs and users, empty, populated and overflowing
- [x] Notification fixtures (`notifications`): three senders, long text, `groups` and `overflow`
- [x] Commit: `"inventory: capture fixtures"`

**Test checkpoint:** `fixtures/run.py --twice` runs each fixture variant twice on a restored `clean` checkpoint and prints the same non-empty state both times; `inventory-report.py --campaign --check` names a row whose fixture has no script.

> **Verified:** 2026-11-16 | commit `562a8fa3d` | 4/4 items | 90 capture and 18 report tests OK; `fixtures/run.py --twice all` passes all five variants on the VM; screenshots show the sample entries in Installed apps, Printers & scanners, VPN, Other users, the notification centre and an empty File Explorer folder
> **Quality reviewed:** 2026-11-16 | Codex 5x (round 2x, performance, completion 2x) | 0H+1M fixed, 0 open | scope: N/A (host and guest tooling, no kernel surface)

---

## 21. Device Stand-ins

> **Spawned-by:** section 19 (split)

**Design:** n/a -- prepares hardware-gated captures, it draws nothing

No physical laptop is used (operator decision 2026-11-14): a hardware-gated surface is shown by a stand-in device on a copy of the reference disk, or recorded absent and designed as ours. The host captures are §27's.

- [x] Derive the stand-in machine: the clean reference disk booted under QEMU with an ACPI AC adapter, battery, lid and display backlight, running jobs in ref's session
- [x] Prove a stand-in for each hardware-gated surface (battery charging, discharging and saver, brightness, lid, touchpad, pen, touch, rotation and tablet posture)
  - Each proven stand-in names its variant and proof in `stand-ins.json`; each `stand-in` row of `expected.json` names a proven one
- [x] Record every surface that no stand-in can show (fingerprint and face enrolment, and each stand-in above that fails its proof) as an absent row naming its nearest sibling, a page the campaign captures
  - §6 gives such a surface the `equivalent` disposition and it is designed as ours; nothing waits on hardware
  - Proven: battery charging, discharging and saver, brightness, lid; absent with a sibling: touch, pen, touchpad, rotation, tablet posture (virtio-win's multitouch driver fails with code 10; no emulated pen, precision touchpad, orientation sensor or slate indicator has a Windows driver)
- [x] Commit: `"inventory: device stand-ins"`

**Test checkpoint:** `inventory-report.py --campaign --check` names every `stand-in` row whose stand-in is unproven and every absent row without a sibling; each proof is a screenshot from `standin/prove.py`, taken once the page shows its marker element, and kept only when the device facts the guest reads afterwards meet the stand-in's expectations.

> **Verified:** 2026-11-16 | commit `b091b94ca` | 4/4 items | 105 capture and 20 report tests OK; `standin/prove.py` proves all five stand-ins live (448 s, three variants), screenshots show Power & battery charging, discharging and at 15 percent with Energy saver on, and the Brightness slider
> **Quality reviewed:** 2026-11-16 | Codex 8x (round 3x, performance 2x, completion 3x) | 1H+6M fixed, 0 open | scope: N/A (host and guest tooling, no kernel surface)

---

## 22. Derived Reference Machines: Right-to-Left, Viewports and Two Displays

> **Spawned-by:** section 19 (split)

**Design:** n/a -- prepares the reference machine, it draws nothing

The profiles that a setting in `ref`'s session cannot reach: another display language, another video mode and a second display. A language or video mode is a checkpoint derived from `clean` (`ref-vm.ps1 -Derive`); two displays run on the stand-in machine, since Hyper-V gives a VM one (decision: `todo/answers.md` Q45). All are checked by `ref-vm.ps1 -Verify` like the live profiles.

- [x] Add `fhd-100-rtl` (Arabic display language, the language pack installed over a network adapter that exists only while it installs) for every frame surface
- [x] Add a 2560 by 1080 wide and a 1080 by 1920 tall viewport for snap layouts, and `qhd-200`: 2560 by 1440 at 200 percent, for every frame surface
- [x] Define the multi-display topology: two displays at different scales, then the primary swapped, on the stand-in machine's `dual` variant, with the session type recorded on each record
  - Evidence for all three taskbar button modes on the second display is required before §8 closes
- [x] Commit: `"inventory: derived reference machines"`

**Test checkpoint:** `ref-vm.ps1 -Verify -Profile all` reports the right-to-left, wide, tall and two-display profiles beside the live ones.

> **Test runner:** `python3 -m unittest test_capture test_check_inventory` in `scripts/inventory/tests` (the `Displays` class and the session refusals); `powershell.exe -File scripts\inventory\ref-vm.ps1 -Verify -Profile all` passes every profile (2026-11-16).

> **Verified:** 2026-11-16 | commit `ce1aec017` | 4/4 items | 300 inventory tests OK; `ref-vm.ps1 -Verify -Profile all` passes the live profiles, `qhd-200`, `fhd-100-rtl`, `wide-100` and `tall-100` on their checkpoints and both two-display profiles on the stand-in (six of six repeat runs); `standin/prove.py` proves all five stand-ins on the rebuilt disk
> **Quality reviewed:** 2026-11-16 | Codex 4x (round 2x, performance 1x, completion 1x) | 1M fixed, 2M rejected (a failed derive is discarded by the next restore; each dual profile is verified from a fresh boot as captured), 0 open | scope: N/A (host and guest tooling, no kernel surface)

---

## 23. Service-State Fixtures: Update Source and Network Switch

> **Spawned-by:** section 20 (split)

**Design:** n/a -- prepares the reference machine's service states, it draws nothing

Windows Update and network pages show states the offline reference VM never reaches by itself. This section makes the update source local and reaches the states a scan alone produces, through §20's fixture runner, without the VM reaching the internet and without any update being delivered. The states that need a delivered update are [§25](#25-service-state-fixtures-delivered-updates); the network and page states are [§26](#26-service-state-fixtures-network-switch-and-page-states).

- [x] `fixtures/services.ps1` points Windows Update at a local port for one scan: a port that holds the connection open (`update-checking`) or one nothing listens on (`update-failed`), then removes the policy so the page shows no managed-by line
- [x] Commit: `"inventory: service-state fixtures"`

**Test checkpoint:** `fixtures/run.py --twice services:update-checking services:update-failed` leaves the same state twice; UI Automation and a screenshot of Settings > Windows Update show "Checking for updates..." and "Error encountered" with Retry. A Settings row is captured by its surface's walker, which the surface's own section adds.

> **Verified:** 2026-11-16 | commit `023b09b93` | 2/2 items | 312 inventory tests OK; `fixtures/run.py --twice services:update-checking services:update-failed` passes on the VM, the fixture confirming 'Checking for updates' and 'Error encountered' on the page with the policy removed; a copy expecting the wrong status refuses
> **Quality reviewed:** 2026-11-16 | Codex 4x (round 2x, performance 1x, completion 1x) | 1M fixed, 0 open | scope: N/A (guest fixture tooling, no kernel surface)

---

## 24. Reference Machine on the Host's Build

> **Spawned-by:** section 21 (split)

**Design:** n/a -- prepares hardware-gated captures, it draws nothing

The host captures (§27) must share the reference VM's build, so the VM follows the operator's host build from its first setup page on.

- [x] Move the reference VM to the host's build, 26300.9974 (KB5132061, which the host applies at its pending restart), before any host capture
  - `update-iso.ps1` puts the update into the install image and the VM is rebuilt from it; §2's `reference.json`, the derived profiles, the stand-in disk, §4's `ms-hashes.txt` and §5's baselines are taken again on it
- [x] Commit: `"inventory: reference machine on the host's build 26300.9974"`

**Test checkpoint:** `ref-vm.ps1 -Verify -Profile all` passes every profile at the build `reference.json` names, and that build is the one the host's installed cumulative update gives.

> **Test runner:** `python3 -m unittest discover -s scripts/inventory/tests` (316 OK) | validation: `ref-vm.ps1 -Verify -Profile all` exit 0 at 26300.9974
>
> **Verified:** 2026-11-16 | commit `abb79c054` | 2/2 items | `ref-vm.ps1 -Verify -Profile all` passes all 18 profiles at 26300.9974; `standin/prove.py` proves the five stand-ins on the new disk; `ms-hashes.txt` regenerated (20,151 files, 8,133 distinct) and `check-no-ms-assets.py --all` finds 0 copied; seven baselines re-read; the `update-iso.ps1` reuse path rebuilt the ISO with label `ESD_ISO` and the verified ISO's 983 files; the lock, manifest, label and `Remove-RefVm` tests each fail against the old code
> **Quality reviewed:** 2026-11-16 | Codex 10x (round 3x, performance 3x, completion 4x) | 7M 1L fixed, 0 open | scope: N/A (Hyper-V host tooling, no kernel surface)

---

## 25. Service-State Fixtures: Delivered Updates

**Release:** later

> **Spawned-by:** section 23 (split)

**Design:** n/a -- prepares the reference machine's service states, it draws nothing

Downloading, installing and restart required need an update Windows actually receives. The update comes from Microsoft over the temporary network §22's language derive uses, never from a local imitation of an update server, and each state is kept as a checkpoint so a capture restores it offline.

- [ ] Derive checkpoints for `update-downloading`, `update-installing` and `update-restart-required` from a genuine Microsoft update received over the temporary network, removed before the checkpoint is taken
- [ ] `services.ps1` names each variant and restores its checkpoint, so `expected.json`'s rows resolve
- [ ] Capture Start's power menu in `update-restart-required` (`start/power-menu-update`): section 8 recorded Lock, Shut down and Restart only, with no update pending
- [ ] Capture the "working on updates" screens before and after the restart from `update-restart-required` into `session/update-screens.json`
  - Its own file, so §9's `boot.json` is never merged over (moved from §9, which records the other boot screens)
- [ ] Commit: `"inventory: delivered update states"`

**Test checkpoint:** `ref-vm.ps1 -Verify` restores each update checkpoint with no network adapter and Settings > Windows Update shows its state; `session/update-screens.json` passes `check-inventory.py --surface session` and holds the pre-restart and post-restart screens, each with a shot.

---

## 26. Service-State Fixtures: Network Switch and Page States

**Release:** later

> **Spawned-by:** section 23 (split)

**Design:** n/a -- prepares the reference machine's service states, it draws nothing

The network states need a network the host switches per checkpoint, with no route to the internet; the page states need a Settings page caught while it loads, times out, rejects a value or loses its network.

- [ ] Add a host-only switch that `ref-run.ps1` connects per run, and the `network-on`, `network-authentication-failed` (802.1X required with no authenticator) and `network-discovery-failed` variants
- [ ] Add the `page-loading`, `page-timeout`, `page-validation-error` and `page-disconnected` variants, each named by the Settings page it shows
- [ ] Capture First-Run Setup's network branch from `pre-oobe` with `network-on` into `session/setup-network.json`
  - Its own file, so §9's `setup.json` is never merged over (moved from §9, which records the local-account branch)
  - Branch-qualified shot names (`network-<page>`), so no §9 shot is replaced; `capture.py --verify-shots` passes after it publishes
- [ ] Commit: `"inventory: network and page states"`

**Test checkpoint:** `fixtures/run.py --twice` leaves the same state twice for every variant; a screenshot shows each state; `session/setup-network.json` passes `check-inventory.py --surface session` and holds the page ids of the expected network-branch path the module names, in order, through its terminal page, the first page that needs the internet (the account sign-in or the connectivity retry, whichever this build shows), each with a shot; the network has no internet route, so the branch ends there by design and the cloud pages past it are designed as ours under §6.

---

## 27. Host Captures

> **Spawned-by:** section 24 (split)

**Needs:** operator

**Design:** n/a -- prepares hardware-gated captures, it draws nothing

What the VM cannot show and the operator's Windows host has, captured on the host at the reference build §24 put the VM on.

- [x] Host pages captured: Bluetooth, Camera, Graphics and Wi-Fi in `settings/host.json` (83 records, 4 shots, `hand:26300.9974`)
  - `operator-capture.py` drives `operator-host.ps1` on the operator's session: the profile's theme and accent for the capture only, restored in a finally block, each page maximized on the 1920x1080, 96 dpi monitor
  - A device, app or adapter list keeps its first entry as an `Entry` template; the account header, machine name, taskbar and each entry's own texts are blanked in the shots
  - Its differences from the profile (three monitors, en-ZA format, the wallpaper tint in Mica) are stated on the surface record
- [x] Shots retaken through the window capture: republished 2026-11-20 from an unattended run on the host at 26300.9974; records unchanged
- [x] Commit: `"inventory: host captures"`

**Test checkpoint:** the `settings` `host` rows bluetooth, camera, graphics and wifi of `expected.json` have records and a screenshot taken on the host at the build `reference.json` names.

> **Test runner:** `python3 -m pytest -q scripts/inventory/tests/test_operator_capture.py` (62 passed) | validation: `inventory-report.py --campaign --check` reports no settings/bluetooth, camera, graphics or wifi row
>
> **Verified:** 2026-11-20 | commit `a2c2d9a51` | 3/3 items | 83 records and 4 shots published from an unattended operator-host run at 26300.9974; `capture.py --verify-shots` 0 missing, changed or shared; 62 tests pass
> **Quality reviewed:** 2026-11-20 | Codex 64 passes (pass cap 33 reached; final wave: round, performance 5x, completion 4x) | final wave 2H+3M fixed (unplaced text mask, shot bound to its tree, stalled scroll, Wi-Fi read after the restore, oversized page refused up front), 3M rejected (broadcast deadline under SMTO_ABORTIFHUNG, lock over local redaction, scroll settle wait that realizes virtualized rows), 0 open | scope: N/A (host tooling, no kernel surface)

- -> XREF: §29 -- the host captures this section does not cover: the GPU preference states of the Graphics page and the Quick Settings Wi-Fi and Bluetooth flyouts (item: "Graphics GPU preferences captured" in §29)
- -> XREF: §12 -- publication and swap recovery into the shared shot store still run without a store-wide lock across checkouts (item: "Shared shot-store lock" in §12)

---

## 28. Recovery Branches: Reset This PC and Automatic Repair

**Release:** later

> **Spawned-by:** section 9 (review)

**Design:** n/a -- records the reference, draws nothing

**Inventory:** writes `docs/design/inventory/session/boot.json` (the recovery records §9 captured, extended)

> **User impact:** a user who resets a PC or whose PC fails to boot twice meets recovery pages no record describes, so ours would be built from a guess past Reset this PC's first page.

§9's walk captures Reset this PC to its first page and reaches the repair failure page through Startup Repair chosen by hand. This section walks what follows each choice and the path a failed boot takes on its own. It re-covers none of §9's pages: a page both paths show is one record, reused by id once the shots prove it is the same.

- [ ] Walk Reset this PC's Keep my files branch to its last page before a reset starts; each page a `page` with its choices
- [ ] Walk the Remove everything branch the same way, stopping before any reset starts
- [ ] Capture automatic repair's own entry: boots that fail twice from a restorable checkpoint, each page it shows recorded
- [ ] Take a checkpoint at each branch point, so each branch is captured from its own restore
- [ ] Commit: `"inventory: recovery branches captured"`

**Test checkpoint:** `check-inventory.py --surface session` passes; each branch page and each of the automatic entry's pages has a `page` record in `session/boot.json` and a `session` state of its own in `shots.json`, whose PNG `capture.py --verify-shots` confirms; no reset or repair has changed the restored VM.

---

## 29. Host Captures: GPU Preferences and the Radio Flyouts

**Release:** later

> **Spawned-by:** section 27 (review)

**Needs:** operator

**Design:** n/a -- records the reference, draws nothing

**Inventory:** writes `docs/design/inventory/settings/host-gpu.json` and `docs/design/inventory/flyouts/host.json`

> **User impact:** a user choosing which GPU an app runs on, or picking a network or a Bluetooth device from Quick Settings, meets surfaces the inventory has only as a guess: §27 captured the Graphics page closed, and the flyouts were recorded absent although the host has both radios.

§27 captured the four Settings pages on the operator's host. This section captures, with the same host tooling, what those pages and the shell show behind one more click; it re-covers none of §27's records.

> **State (2026-12-23):** all four states are captured raw on the host, none is published. They were read at build 26300.10253 and the reference is 26300.9974, and records of two builds never mix, so publishing waits for [the reference to move](#33-the-reference-moves-to-the-hosts-new-build). The raw run is the private folder `operator-20261223-041016-raw` beside the other captures: a UI Automation tree and a shot for each state, and a copy with every network, device, app and account name blanked.
> - Graphics: Advanced graphics settings holds one switch, hardware-accelerated GPU scheduling. An app's card holds a GPU preference list (let Windows decide, power saving, high performance), a windowed-games switch and a reset button.
> - The host was left in its own dark theme, so the Graphics states match `fhd-100-dark`, not `fhd-100`. The flyouts were read on the main monitor, dark at 150%, which no profile describes yet.

- [ ] Graphics GPU preferences captured: Advanced graphics settings expanded (`graphics-advanced`) and the first app's options open (`graphics-app-options`), each with its choices recorded; or the host's lack of a GPU choice recorded as observed
- [ ] GPU states published to their own record file, `settings/host-gpu.json`: a §27 retake replaces `settings/host.json` whole and would drop them (filed from section 27 plan pass, 2026-11-20)
  - Done when a four-page §27 retake leaves both GPU states with their records and shots
- [ ] Quick Settings Wi-Fi and Bluetooth flyouts captured on the host (`flyouts/quick-settings-wifi`, `flyouts/quick-settings-bluetooth`), every network and device name blanked as in §27
  - Replaces §8's `absent-wifi` and `absent-bluetooth` equivalent records in `flyouts/quick-settings.json` with the captured tiles
- [x] Campaign rows matched to records by state: `inventory-report.py --campaign` accepts a row's `records` need only from a file named for the state or an id that holds it
  - `record` in a row names the start of records the id says otherwise (`setup-local-account`); `test_a_row_is_met_only_by_records_of_its_state` has the four shots without their records
- [x] Host polling deadlines measured on a `Stopwatch` instead of the wall clock, so a clock change cannot stretch a wait (filed from section 27 performance review); `Wait-Until` and the KVP wait of `ref-common.ps1` too
- [ ] Commit: `"inventory: host captures, GPU preferences and radio flyouts"`

**Test checkpoint:** each of the four states has its own records: the GPU choices (or the recorded observation that the host offers none) in `settings/host-gpu.json` for graphics-advanced and graphics-app-options, still there after a §27 retake, and the Wi-Fi network list and Bluetooth device list tiles in `flyouts/host.json`; with the state-matched campaign check, `inventory-report.py --campaign --check` reports none of the four rows, and `check-inventory.py` passes.

---

## 30. Take turns with the SDK's test machine

**Release:** later

> **Spawned-by:** root (operator request, 2026-11-24)

**Design:** n/a -- host tooling, it draws nothing

> **User impact:** two 4 GB virtual machines started at once leave the host short of memory, and a capture of the reference then runs slowly, times out or fails.

Impossible SDK has its own Hyper-V machine, `ui-test-win11`, in `G:\11\ui-test-win11`. It shares no disk, checkpoint, lock or password with `ios-win11-ref`, and it does not start while `ios-win11-ref` is anything but Off. Its jobs queue under `bosun run --ns Bosun.VM --slots 1`. Our scripts never start, stop, change or delete it, or anything in its folder.

The place is the one `bosun run --ns Bosun.VM --slots 1 --max-wait 360 -- <command>` gives (Bosun `8d5f318` or later). The command is a holder, `cmd.exe /d /c set BOSUN_& sort >nul`: it prints the place Bosun gave and then reads its standard input, a pipe the script holds, until the script ends for any reason. The script itself is not started again under `bosun run`: that would pass `-Command` through a second round of Windows PowerShell 5.1 quoting, and a run killed by its caller would leave its child holding the VM lock, which `-Stop` could then not take over (todo/answers.md Q63).

- [x] `Enter-RefTurn` in `ref-common.ps1` takes the place before the VM starts: called by `Restore-RefCheckpoint` (not with `-NoStart`) and by `Start-RefVm`, the only code that starts the VM
  - A test refuses `Start-VM`, `Restore-VMSnapshot`, `Resume-VM`, `Restart-VM` and `Start-VM` through CIM anywhere else under `scripts/inventory`, so a new script cannot forget it. It is for a script that forgets, not for one shaped so that the check reads it wrong (a closing brace moved off the first column).
  - `ref-vm.ps1`'s resume of a build whose VM is already running takes a free place but does not wait for one: the SDK's machine does not start while this one is on, so a wait would only keep the memory from the job that has the place.
  - Rejected (performance pass, P2): a deadline around a Hyper-V call that does not return. Every step of these scripts makes such calls and did before this section; while one hangs the VM's memory is not known to be free, so holding the place is right, and the callers' deadlines end the run.
  - Rejected (round, P2): a run killed in the moment a hung Bosun has taken the place and not yet started the holder. Between the two Bosun only writes its record and sets three variables (`src/app.cpp:722-736`), it takes two accidents in those milliseconds, and later runs start after their 360 seconds all the same.
  - Rejected (performance pass, P2): a deadline on finding `bosun.exe`. Only a dead network folder on PATH could delay it, PATH holds none, and every command of these scripts is found the same way.
  - Rejected (performance pass, P2): a run killed while it queues leaves Bosun waiting. It holds no place, starts nothing and ends within its 360 seconds; the callers' deadlines are longer than the queue's.
  - The VM lock is taken first and is unchanged: a second run is refused at once (exit 4), never queued.
  - `-Stop` never queues, by the operator's words. It restores a checkpoint and turns the VM off at once; it runs after a killed capture, whose VM may still be running, so waiting would hold the host's memory longer. Rejected on that ground: the plan pass's P2 that the restore should wait for a place.
- [x] Inventory is never refused: after 360 seconds it starts anyway; with no Bosun, or one that fails or does not answer within 380 seconds, it runs directly and says so; `--or-skip` is never passed
- [x] A script already inside the queue passes straight through, its own children too (`BOSUN_SLOT`, `BOSUN_NS` and `WSLENV` as Bosun gave them), and every exit code is the script's own
- [x] `capture.py` and `host-capture.py` allow the whole bounded wait more than before (380 seconds and 30 to end a hung Bosun), for the reference machine only; a test holds their constant against `ref-common.ps1`
  - Rejected (performance pass, P2): arming the deadline only once the place is taken. The operator asked for the wait to be added to the timeouts; the deadline is the last resort behind every bound of `ref-run.ps1`'s own.
- [x] A script given `ui-test-win11` as `-Name`, or a path inside a folder of that name, refuses with exit 2 before it changes anything (plan pass, P1: `ref-vm.ps1 -Rebuild` would have deleted it)
  - A `-Name` with a wildcard refuses too: Hyper-V's cmdlets expand it and the VM lock does not, so it named a VM whose lock it did not hold. `ref-host.ps1` refuses a step whose file would lie outside its output folder.
  - Rejected (round, P2): refusing device names. `NUL.png` is an ordinary file on this host (written and read back on 10.0.26300, 2026-11-25).
  - Rejected (completion pass, P1): a junction that leads into the SDK's folder. Nothing in either project makes one and `D:\11` holds none (checked 2026-11-25); the check guards against a wrong argument, not against a folder made to hide another.
- [x] `REFERENCE.md` says that inventory takes turns, how long it waits and what happens then
- [x] Commit: `"inventory: take turns with the SDK's test machine"` (357668b57)

**Test checkpoint:** on the Windows host, with the place held by a dummy job: `ref-run.ps1` waits and goes on when the place frees; held longer than a short test wait, it goes on anyway; with Bosun off the PATH it runs directly; run inside `bosun run --ns` it does not wait for itself; exit codes 2, 3, 4 and a script's own code come back unchanged; `-Stop` answers while the place is held; a killed run frees the place. The VM cmdlets are stubs in these tests and the queue has a name of its own, so no machine starts and no SDK job is delayed. Each test fails on the commit before.

> **Test runner:** `python3 scripts/inventory/tests/test_turns.py` (32 tests: 4 source checks anywhere, 28 cases that need Windows PowerShell and Bosun) | nested suite `inventory_turns` of `scripts/test-tooling.sh`
>
> **Notes:**
> - `Enter-RefTurn` and `Exit-RefTurn` in `ref-common.ps1` hold Bosun's place through `cmd.exe /d /c set BOSUN_& sort >nul`; `Start-RefVm` and `Restore-RefCheckpoint` are the only code that starts the VM
> - `update-iso.ps1` frees the place before it builds the ISO and `derive.ps1` before it converts the disk, since the VM is off by then
> - All waits of one script share one budget of 380 s; a start asks again unless the script holds a place, and once the budget is spent it asks for 1 s (5 s for a silent Bosun)
> - Every script ends in `Stop-RefRun` from a `finally` of its own: the VM off, then the place freed, whatever its teardown does, and off by Hyper-V's own word: after a restore that failed for want of memory (a real run, 2026-11-25) `Get-VM` read Off for seconds while the VM was Saved, which holds the SDK's machine back; inside a job that holds the place no Bosun is asked
> - A VM that a killed run left on is turned off before the wait, so it gives its 4 GB back
> - Build guards of `ref-vm.ps1` that the passes found missing before this section are filed as §31
> - Windows PowerShell started under PowerShell 7 lost `Get-FileHash` (`update-iso.ps1`); `ref-common.ps1` imports its own edition's modules by their folder and leaves the shell's module path alone
> - The run goes on without a place when Bosun is absent, fails or stays silent for 380 s; `Resolve-RefTarget` refuses the SDK's machine, and its folder in any path argument (a test holds the list complete), and makes each path the full one it checked
> - A job that itself started on Bosun's timeout (slot -1) passes any inner queue straight through: Bosun's own rule, kept
> - Canonical doc: `docs/design/inventory/REFERENCE.md`, the section on sharing the host with the SDK's test machine

---

## 31. Build Guards of the Reference Machine

**Release:** later

> **Spawned-by:** section 30 (review)

**Design:** n/a -- host tooling, it draws nothing

> **User impact:** a wrong `-Name` or `-VmPath` can cost the reference machine its password or its disk, and building it again takes hours.

`ref-vm.ps1` trusts the pair of `-Name` and `-VmPath` it is given. A build under a name no VM has writes a new random password over `ref.clixml` in the folder before it makes a VM, and `-Rebuild` deletes `disk.vhdx`, `Virtual Hard Disks`, `Virtual Machines` and `Snapshots` in the folder whoever's they are. A first guard (a lock per folder and a check of the owner's configuration folder) was written and removed in §30: it did not cover a promotion half done, a folder below another machine's, or two paths with one lock name. Decide by what is there, not by which VM is registered where.

- [ ] A build never writes over a `ref.clixml`: it is made exclusively, and only a `-Rebuild` of the VM whose credential it is may replace it (a build under a mistyped name, a promotion half done, and two builds in one new folder all refuse)
- [ ] `-Rebuild` deletes only files of the VM it removes: no disk another VM's chain uses, whichever folder it lies in
- [ ] A resumed build whose `-VmPath` is not its own folder refuses before it writes a log or turns the VM off
- [ ] Commit: `"inventory: ref-vm builds only over its own machine"`

**Test checkpoint:** over stubbed Hyper-V cmdlets and real files: a mistyped `-Name` with the reference's folder exits 2 with the credential byte for byte as it was; the same with the VM moved away and the credential still there; a rebuild given a folder inside another VM's folder exits 2 with the sentinel disk intact; a resume with the other machine's folder exits 2 with no log line and no VM stop. Each fails on the commit before.

---

## 32. Section 10's open findings

**Release:** later

> **Spawned-by:** section 10 (review)

**Design:** n/a -- records the reference, draws nothing

> **User impact:** The three environment- or fixture-gated Settings captures below (QEMU stand-in power/dual-display states, adapter-backed Ethernet IP/DNS dialogs, and activated-VM Text input custom theme editor) stay pending until captured on eligible fixtures.

Section 10 (Settings Inventory: Frame, System, Devices, Network and Personalization) fixed all four code-level round-6 findings in `acb77b6e3` and tracks the remaining three environment/fixture-gated captures here so Section 10 can land cleanly without blocking on worker-unavailable QEMU, §26 network-switch, or activated-VM fixtures.

- [ ] Required stand-in captures are still missing (`charging`, `discharging`, `saver`, `dual`)
  - P2, round pass at `7151a15ec`, `todo/08-graphics-ui/TODO-17-win11-parity-inventory.md:601`
  - Recommendation: Complete the four stand-in captures on a host/orchestrator run with sufficient RAM (outside WSL `earlyoom` and worker no-QEMU limits) and check each required state against its published records and matching screenshot.
- [ ] An adapter-backed run still cannot capture either Ethernet assignment dialog
  - P2, round pass at `7151a15ec`, `scripts/inventory/surfaces/settings-network.py:96-112`
  - Recommendation: Once the §26 live network-switch fixture is available, register both Ethernet Edit actions, capture the manual address-family and DNS encryption controls on an adapter-backed fixture, then cancel each dialog.
- [ ] Activation-gated Personalization sub-surfaces (`Background` Picture/Solid color/Slideshow branches, `Text input > Add custom theme` editor, `Fonts` representative family detail page, and `Colors > Custom` mode)
  - P2, plan passes at `7151a15ec`, `332b8d2c7`, and `58afb86ac`, `scripts/inventory/surfaces/settings-personalization.py:88-131`
  - Recommendation: On an activated build-matched fixture (where Background mode selector, Text input custom theme button, Fonts family cards, and Colors Custom mode are enabled), select Picture (fit list), Solid color (picker and custom-colour dialog), and Slideshow (interval and shuffle) and restore the original background; open the Text input custom theme editor and a representative Font family detail page; and capture Custom colour mode, then cancel/restore.


- [ ] One ancestor-aware UI Automation walk per viewport collects selectors and controls together
  - P2, closing performance pass at `0687277c3`, `scripts/inventory/surfaces/shared/settings_page.py:579-582`
  - `read_enabled_combo_choices` and `collect_viewport_controls` each walk the same root; keep the popup-subtree read per enabled selector.
- [ ] A selector measured once in a scene is not opened again
  - P2, closing performance pass at `0687277c3`, `scripts/inventory/surfaces/shared/settings_page.py:612-624`
  - Keep measured selector identities (with ancestor identity) for the scene, invalidated when a callback changes the page.
- [ ] Subpage callbacks stop after navigation and leave the one destination sweep to `page_scene`
  - P2, closing performance pass at `0687277c3`, `scripts/inventory/surfaces/shared/settings_page.py:994-1000`
  - The Advanced sharing and Text input callbacks verify the destination marker instead of sweeping it themselves.
---

## 33. The Reference Moves to the Host's New Build

**Release:** later

> **Spawned-by:** root

**Design:** n/a -- prepares captures, it draws nothing

> **User impact:** none today. Without it nothing new can be captured on the host, so the GPU choices and the Wi-Fi and Bluetooth lists stay a guess.

The host updated itself from 26300.9974 to 26300.10253 (seen 2026-12-23). The host captures and the reference VM must share one build, so the reference follows it, as §24 did for the build before. The check that refuses a mixed build stays as it is.

- [ ] The install image holds the host's build at that time: `update-iso.ps1` with that build's cumulative update, about two and a half hours
- [ ] The reference VM is rebuilt from that image and `ref-vm.ps1 -Verify -Profile all` passes; `reference.json` and `REFERENCE.md` name the build
- [ ] The baselines and `ms-hashes.txt` are read again, and every record of the older build is captured again or reported as stale, never relabelled
- [ ] A profile for the host's main monitor, dark at 150%, so its flyout captures have one to be checked against
- [ ] The raw host run of 2026-12-23 is published by section 29 if the host is still on 26300.10253 then; if not, its four states are captured again
- [ ] Commit: `"inventory: reference machine on the host's new build"`

**Test checkpoint:** `ref-vm.ps1 -Verify -Profile all` exits 0 at the build `reference.json` names, that build is the host's, and `check-inventory.py` counts no record of another build as current.

---

## OS Comparison

| ⭐  | Feature                                 | 🪟 Win11                   | 🐧 Linux             | 🚀 Impossible OS     |
| --- | --------------------------------------- | -------------------------- | -------------------- | -------------------- |
| 💎  | Machine-readable UI tree                | ✅ UI Automation           | ✅ AT-SPI            | ⬜ Planned in T07 §1 |
| 💎  | Published design measurements           | ⚠️ Partial design docs     | ⚠️ GNOME HIG, prose  | ⬜ Planned in §17    |
| ⭐  | Every element inventoried as data       | ❌ None                    | ❌ None              | ⬜ Planned in §8-§14 |
| ⭐  | Every element owned by one work item    | ❌ None                    | ❌ None              | ⬜ Planned in §15    |
| ⭐  | One rule where the original has several | ❌ Two menus, two settings | ⚠️ Varies by toolkit | ✅ Nine-entry ledger |
| ⭐  | Built shell checked against a reference | ❌ None                    | ❌ None              | ⬜ Planned in §16    |

> **After §1-§7:** the method exists and can measure anything. **After §8-§14:** the whole Windows 11 interface is data. **After §15-§17:** every element has an owner, the spec is measured, and the built OS is checked against the reference on every boot matrix run.

---

## Unit Tests

> Host-side tests, not kernel tests: `scripts/inventory/tests/` (stdlib `unittest`), wired into `scripts/test-tooling.sh` as a nested suite so CI runs them. No kernel test category is needed.

- [x] Create `scripts/inventory/tests/test_check_inventory.py` with:
  - A valid three-record file passes and prints `3 records, 0 errors`
  - A duplicate `id`, an orphan `parent`, a `parent` cycle, a repeated `order`, a wrong `itemCount`, a `bounds` without `captureProfile` and an unknown `source` each exit 1 naming the rule
  - A label of 81 characters, a link, a missing `disposition` and an undefined `inconsistency` id each exit 1
  - Done across §1, §4, §5 and §6: 123 cases
- [x] Create `scripts/inventory/tests/test_capture.py` (§3)
- [x] Create `scripts/inventory/tests/test_baselines.py` (§5)
- [ ] Create `scripts/inventory/tests/test_report.py` and `test_layout_check.py` with the fixtures named in §7 and §16
- [ ] Register the suite in `scripts/test-tooling.sh` and add its paths to the scoped-pack triggers
- [ ] Commit: `"test: inventory tooling suite"`

---

## Verification

- [ ] `python3 scripts/inventory/check-inventory.py` exits 0 over the whole inventory and prints the total record count
- [ ] `python3 scripts/inventory/check-inventory.py --baselines` shows zero unmatched rows for all seven baselines
- [ ] `python3 scripts/inventory/inventory-report.py --owners --check` exits 0
- [ ] `docs/design/inventory/COVERAGE.md` regenerates byte-identically, and `python3 scripts/site/build.py --check` passes
- [ ] `git grep -n -i -E 'microsoft\.com|learn\.microsoft' -- docs/design/inventory` prints nothing
- [ ] `bash scripts/test-tooling.sh --quiet` passes with the inventory suite listed
- [ ] `python3 scripts/inventory/layout-check.py` runs on QEMU TCG and KVM and writes its report; WHPX, VirtualBox and bare metal are not needed, the tool reads the automation tree and no hardware

**Test runner:** N/A (host tooling, no kernel or user-mode suite) | validation: `scripts/inventory/tests/` as a nested suite of `scripts/test-tooling.sh`
