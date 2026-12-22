# Focus Plan: the kernel, the critics' fixes, the desktop and the SDK (2026-12-09)

The operator's build order (direction of 2026-12-09): the higher-half kernel relocation, the sections its old ceiling held back, the first-use fixes the critics asked for, the Windows 11 desktop base, the SDK import and the UI framework engines. Every row is a section that lives in its own TODO file; this file only orders them. The boxes, titles, Needs and Items are written by `python3 scripts/todo-plan.py --sync`, and `--check` (lint Check 37) refuses a track that has drifted. Edit the order and the text between tables by hand; never tick a box here.

> **Builds first:** the run builds the open rows below before any other, in this order (operator, 2026-12-10). Adding a row here is enough: the sync pins it in the main [implementation plan](implementation-plan.md), and adds the review follow-ups of these sections after their parents by itself.

## 0. Done so far

The groundwork the relocation already shipped: the memory-map design, the walker conversion to the direct map, and the seven passes that kept the kernel image under the `0x800000` ceiling until the relocation could remove it.

| Done | Section       | Deliverable                                                                                       | Needs | Items |
| :--: | ------------- | ------------------------------------------------------------------------------------------------- | ----- | ----: |
| [x]  | `D02 T33 §1`  | Memory-Map Design + Canonical Layout Decision                                                     | none  |     9 |
| [x]  | `D02 T33 §9`  | VMM Walker Conversion -- Route Every Deref Through the HHDM Helper                                | none  |    14 |
| [x]  | `D02 T33 §10` | Tactical BSS Headroom -- Large Static Pools to Dynamic Allocation                                 | none  |     7 |
| [x]  | `D02 T33 §12` | Second Tactical BSS Reclamation Pass                                                              | none  |     7 |
| [x]  | `D02 T33 §13` | Third Tactical Reclamation Pass -- the Trigger Section 12 Named Has Fired                         | none  |     8 |
| [x]  | `D02 T33 §14` | Fourth Tactical Reclamation Pass -- Reclaim the Test-Only Statics                                 | none  |     8 |
| [x]  | `D02 T33 §15` | Fifth Tactical Reclamation Pass -- Convert the `pipes` Pool                                       | none  |     4 |
| [x]  | `D02 T33 §16` | Test-Side Residue of the Fourth Pass -- `s_cap_val`, the 36 KB Stack Locals, and the Scratch Cast | none  |     7 |
| [x]  | `D02 T33 §17` | Sixth Tactical Reclamation Pass -- the Shared Test `boot_info` Off `.bss`                         | none  |     4 |
| [x]  | `D02 T33 §18` | Seventh Tactical Reclamation Pass -- the Test Suite Table Off the Image                           | none  |     4 |

## 1. The kernel leaves the 0x800000 ceiling

The higher-half kernel relocation (operator, 2026-12-06): the kernel image moves into the top 2 GiB window, so it can grow without colliding with user space.

| Done | Section       | Deliverable                                                                                    | Needs       | Items |
| :--: | ------------- | ---------------------------------------------------------------------------------------------- | ----------- | ----: |
| [x]  | `D02 T33 §2`  | Direct Map Construction (kernel still low)                                                     | none        |    14 |
| [x]  | `D02 T33 §3`  | Linker VMA/LMA Split + Higher-Half Jump                                                        | none        |    42 |
| [x]  | `D02 T33 §4`  | Descriptor Tables + Per-CPU at High Addresses + AP Path                                        | none        |    42 |
| [x]  | `D02 T33 §21` | Review follow-up: Descriptor Tables + Per-CPU at High Addresses + AP Path                      | none        |     9 |
| [x]  | `D02 T08 §22` | Every Processor Starts                                                                         | none        |    33 |
| [x]  | `D02 T08 §24` | Review follow-up: Every Processor Starts                                                       | none        |     4 |
| [x]  | `D02 T33 §23` | Private Process Memory and Its NT Calls                                                        | none        |    13 |
| [x]  | `D02 T33 §5`  | Bootloader / `boot_info` / Framebuffer High Handoff                                            | none        |    62 |
| [x]  | `D02 T33 §22` | Review follow-up: Bootloader / `boot_info` / Framebuffer High Handoff                          | none        |    61 |
| [x]  | `D02 T33 §24` | Review follow-up 2: Bootloader / `boot_info` / Framebuffer High Handoff                        | none        |     7 |
| [x]  | `D02 T33 §6`  | Per-Process PML4: Kernel High Shared, User Low Private                                         | none        |    89 |
| [x]  | `D02 T33 §25` | Review follow-up: Per-Process PML4: Kernel High Shared, User Low Private                       | none        |    41 |
| [x]  | `D02 T33 §27` | Review follow-up 2: Per-Process PML4: Kernel High Shared, User Low Private                     | none        |    18 |
| [x]  | `D02 T12 §34` | Per-service SSDT argument counts                                                               | none        |    59 |
| [x]  | `D02 T12 §35` | Review follow-up: Native signatures of the file services                                       | none        |    51 |
| [x]  | `D02 T12 §43` | Review follow-up 2: Native signatures of the file services                                     | none        |   107 |
| [x]  | `D05 T04 §17` | FAT32 Volume-Lock Hold Time -- No Blocking Disk I/O Under the `cli` `vol->lock`                | none        |    50 |
| [x]  | `D05 T04 §24` | FAT32 rename recovery when an entry write does not land                                        | none        |    50 |
| [x]  | `D02 T07 §20` | A Thread Never Starts or Resumes at Another's IRQL                                             | none        |    16 |
| [x]  | `D05 T04 §25` | FAT32 long names in every script                                                               | none        |    57 |
| [x]  | `D02 T12 §48` | File names in every script through the native calls                                            | none        |    78 |
| [x]  | `D02 T12 §49` | Volume facts from the volume: serial, sizes and file system name                               | none        |    49 |
| [x]  | `D02 T12 §51` | Review follow-up: Volume facts from the volume: serial, sizes and file system name             | none        |    75 |
| [x]  | `D02 T12 §52` | Review follow-up: The mount check trusts one read, and power off waits for a running hive save | none        |    19 |
| [x]  | `D02 T14 §17` | Hive Recovery Proves Each Copy Before It Writes                                                | none        |    42 |
| [x]  | `D02 T12 §14` | Registry Syscalls (Core CRUD)                                                                  | none        |    13 |
| [x]  | `D02 T14 §14` | Registry SMP Synchronization                                                                   | none        |    56 |
| [x]  | `D02 T35 §1`  | Registry Settings Survive a Restart                                                            | none        |    61 |
| [x]  | `D02 T14 §20` | Registry Writes That Belong Together                                                           | none        |    10 |
| [x]  | `D02 T14 §21` | Review follow-up: Registry SMP Synchronization                                                 | none        |     9 |
| [x]  | `D02 T35 §7`  | Two Alternating Registry Journals                                                              | none        |    41 |
| [x]  | `D02 T35 §9`  | Review follow-up: Two Alternating Registry Journals                                            | none        |    15 |
| [/]  | `D02 T35 §10` | The Cost of Saving and Loading a Hive                                                          | third-party |    51 |
| [ ]  | `D02 T35 §12` | Review follow-up: The Cost of Saving and Loading a Hive                                        | none        |     2 |
| [ ]  | `D02 T35 §11` | Review follow-up 2: Two Alternating Registry Journals                                          | none        |     6 |
| [ ]  | `D02 T35 §8`  | One-Shot Entropy Values Leave No Copy on the Disk                                              | none        |     5 |
| [/]  | `D05 T06 §1`  | Crash Safety: the Redo Journal and Metadata Checksums                                          | third-party |    20 |
| [ ]  | `D05 T06 §12` | IXFS Volume Basics                                                                             | none        |     9 |
| [ ]  | `D05 T06 §13` | Extents Past the Inode                                                                         | none        |     2 |
| [ ]  | `D05 T06 §14` | Block Reference Counts and Snapshots                                                           | none        |     2 |
| [ ]  | `D05 T06 §15` | Space a Crash Leaked                                                                           | none        |     2 |
| [ ]  | `D02 T14 §18` | Review follow-up: Hive Recovery Proves Each Copy Before It Writes                              | none        |    15 |
| [ ]  | `D05 T06 §3`  | Case-Insensitive Paths                                                                         | none        |    10 |
| [/]  | `D05 T04 §26` | One rule at the FAT32 sector cache for a write that fails                                      | third-party |    27 |
| [ ]  | `D05 T04 §28` | The FAT32 in-use mark is on the device before the first change                                 | none        |     5 |
| [x]  | `D02 T12 §44` | Review follow-up 3: Native signatures of the file services                                     | none        |   103 |
| [x]  | `D02 T12 §47` | Review follow-up 4: Native signatures of the file services                                     | none        |    47 |
| [ ]  | `D02 T12 §53` | Review follow-up 5: Native signatures of the file services                                     | none        |     6 |
| [/]  | `D05 T02 §8`  | NTFS damage, growth and recovery                                                               | none        |    27 |
| [ ]  | `D05 T04 §23` | A FAT32 node found by lookup stays that file until the VFS claims it                           | none        |     9 |
| [ ]  | `D02 T12 §45` | FAT32 chain trust: one repair rule and checked successors                                      | none        |     8 |
| [ ]  | `D02 T12 §46` | FAT32 write-path performance: growth, gaps and first clusters                                  | none        |    14 |
| [ ]  | `D05 T04 §27` | Names and paths as long as Windows allows                                                      | none        |    12 |
| [ ]  | `D05 T04 §19` | Create options: share access, file attributes and the create race                              | none        |     6 |
| [ ]  | `D05 T04 §20` | Byte-range locks the Windows way                                                               | none        |     3 |
| [ ]  | `D04 T13 §12` | The ATA Boot Probe Times Its Reset                                                             | none        |     2 |
| [ ]  | `D00 T11 §61` | The lane system is removed: main builds everything                                             | none        |    13 |
| [ ]  | `D02 T12 §41` | Review follow-up: Native signatures of thread and process creation                             | none        |     3 |
| [ ]  | `D02 T12 §42` | Review follow-up: Handle widths and the remaining native signatures                            | none        |     4 |
| [ ]  | `D02 T12 §36` | Review follow-up: NT service options accepted and ignored                                      | none        |     5 |
| [ ]  | `D02 T12 §37` | Review follow-up: Thread lifetime                                                              | none        |     5 |
| [ ]  | `D02 T12 §38` | Review follow-up: ALPC waits and timer expiry                                                  | none        |     4 |
| [ ]  | `D02 T12 §39` | Review follow-up: Costs of a native call and ring-3 checks                                     | none        |     7 |
| [ ]  | `D02 T12 §40` | Review follow-up: Costs of a registry query                                                    | none        |     5 |
| [ ]  | `D02 T12 §3`  | INT 0x2E Compatibility Path                                                                    | none        |     7 |
| [ ]  | `D02 T12 §6`  | NtCreateFile / NtOpenFile / NtClose / NtReadFile / NtWriteFile                                 | none        |    16 |
| [ ]  | `D02 T05 §1`  | OBJECT_HEADER and OBJECT_TYPE Infrastructure                                                   | none        |     8 |
| [ ]  | `D02 T05 §3`  | Per-Process Handle Table                                                                       | none        |    16 |
| [ ]  | `D02 T15 §4`  | ACCESS_TOKEN Object                                                                            | none        |    18 |
| [ ]  | `D02 T05 §9`  | NtClose / NtDuplicateObject / NtQueryObject                                                    | none        |     8 |
| [ ]  | `D02 T33 §20` | Review follow-up: Linker VMA/LMA Split + Higher-Half Jump                                      | none        |     3 |
| [ ]  | `D02 T33 §7`  | Retire the `0x800000` USER_BASE Ceiling + BSS Guard                                            | none        |    37 |
| [ ]  | `D02 T33 §19` | Page-Table Entries and CR3 as Distinct Types -- a Raw Cast Fails to Compile                    | none        |     6 |

## 2. What the ceiling held back

Two sections the old `0x800000` ceiling held back. Build them fresh from their section text: the versions the worker lanes wrote on 2026-12-08 were dropped (operator, 2026-12-16, Q160), and so was the terminal (`D09 T08 §1`, phase 3). Section 11 then unparks the rest of the kernel queue the ceiling stalled.

| Done | Section       | Deliverable                                                          | Needs | Items |
| :--: | ------------- | -------------------------------------------------------------------- | ----- | ----: |
| [ ]  | `D01 T27 §9`  | Stable Ids for Discovered OS Entries                                 | none  |     4 |
| [ ]  | `D10 T07 §5`  | Base Relocations                                                     | none  |     9 |
| [ ]  | `D00 T06 §63` | Finished Kernel Code That Nothing Switches On Is Found and Scheduled | none  |     5 |
| [ ]  | `D00 T06 §62` | Every Deferred Item Found Without an Owner Gets One, or Is Done      | none  |     5 |
| [ ]  | `D02 T33 §11` | Unpark the Ceiling-Stalled Kernel Queue                              | none  |    11 |

## 3. What the critics hit first

The first-use fixes from the testers' complaints of 2026-12-08 (todo/answers.md Q118): keyboard and focus, the terminal, working window buttons, smooth mouse movement and window dragging (reported 2026-12-10) and the demo-image gate. The operator added two promises the same day: a frozen application never freezes anything else, and the window in use comes first without slowing background work; the scheduler sections are what the second one needs. Programs run on every processor from here on (operator, 2026-12-10): until then only the first one runs them, and the others handle small background jobs. The crash screen's own report goes just before the demo-image gate (operator, 2026-12-18), so a crash on a tester's machine leaves evidence. The demo-image gate closes the visible fixes before that work starts.

| Done | Section       | Deliverable                                                                              | Needs | Items |
| :--: | ------------- | ---------------------------------------------------------------------------------------- | ----- | ----: |
| [x]  | `D06 T03 §1`  | Modifier Key Tracking                                                                    | none  |    10 |
| [ ]  | `D06 T03 §2`  | Key Event Struct + Dispatch Pipeline                                                     | none  |    50 |
| [ ]  | `D06 T03 §6`  | Review follow-up: Key Event Struct + Dispatch Pipeline                                   | none  |     6 |
| [ ]  | `D06 T03 §3`  | Focus Model and Tab Navigation                                                           | none  |     6 |
| [ ]  | `D06 T03 §5`  | Bare-Metal Input Bugs (Focus + Mouse)                                                    | none  |    12 |
| [ ]  | `D09 T08 §1`  | Terminal Cell Grid                                                                       | none  |    15 |
| [ ]  | `D08 T08 §1`  | Minimize / Maximize / Restore                                                            | none  |   114 |
| [ ]  | `D08 T08 §13` | Review follow-up: Minimize / Maximize / Restore                                          | none  |    12 |
| [ ]  | `D08 T08 §8`  | Compositor Performance                                                                   | none  |    13 |
| [ ]  | `D08 T08 §9`  | Desktop Responsiveness                                                                   | none  |     4 |
| [ ]  | `D08 T08 §11` | Frozen Apps Never Freeze Anything Else                                                   | none  |     6 |
| [ ]  | `D01 T24 §17` | The Crash Screen Writes Its Report to X: Itself                                          | none  |     8 |
| [ ]  | `D15 T04 §9`  | Demo Image Functional Gate (typed input, no placeholder controls)                        | none  |     5 |
| [ ]  | `D03 T06 §1`  | 40-Level Priority Queues + O(1) Bitmap Dequeue                                           | none  |   356 |
| [/]  | `D03 T06 §17` | Review follow-up: 40-Level Priority Queues + O(1) Bitmap Dequeue                         | none  |     9 |
| [ ]  | `D03 T06 §18` | Review follow-up: Cancellation-Safe Last-Handle Close and Process Termination Lifecycle  | none  |    16 |
| [ ]  | `D03 T06 §2`  | Dynamic Priority Aging                                                                   | none  |     6 |
| [ ]  | `D02 T08 §23` | Accurate Timer Calibration                                                               | none  |     7 |
| [ ]  | `D03 T06 §8`  | Scheduler Tick Calibration                                                               | none  |     5 |
| [ ]  | `D03 T06 §3`  | CFS vruntime + `prio_to_weight` Table                                                    | none  |     9 |
| [ ]  | `D03 T06 §15` | Wait/Wake Transaction Locking (Lost-Wakeup Class)                                        | none  |    12 |
| [ ]  | `D03 T06 §16` | Move XSAVE / FPU State Ownership from `struct task` to `struct thread`                   | none  |    19 |
| [/]  | `D03 T06 §19` | Review follow-up: Move XSAVE / FPU State Ownership from `struct task` to `struct thread` | none  |     1 |
| [ ]  | `D03 T06 §6`  | CPU Affinity                                                                             | none  |     6 |
| [ ]  | `D03 T07 §8`  | `READ_ONCE` / `WRITE_ONCE` Macros                                                        | none  |     7 |
| [ ]  | `D03 T07 §1`  | SMP-Safe Atomics Audit + `smp_mb` Barriers                                               | none  |    10 |
| [ ]  | `D03 T07 §9`  | CPU Feature Intersection at AP Bringup                                                   | none  |     7 |
| [ ]  | `D03 T07 §3`  | Per-CPU Run Queues                                                                       | none  |    17 |
| [ ]  | `D03 T07 §6`  | Per-CPU RCU Upgrade                                                                      | none  |     7 |
| [ ]  | `D03 T07 §4`  | Work-Stealing Load Balancer                                                              | none  |     6 |
| [ ]  | `D04 T02 §7`  | Interrupts Spread Across Processors                                                      | none  |     5 |
| [ ]  | `D08 T08 §12` | The Window in Use Comes First                                                            | none  |     6 |

## 4. The Windows 11 desktop base

The shell modelled on Windows 11 (Q122). Its art, wallpapers and cursors come from Impossible Brand: the brand import kind, the switch-over to the pack, then the pack's defaults (the Silk wallpaper pair and the Windows 11 cursor theme, with the Mac set selectable), operator 2026-12-12, Q145. After them come the system fonts from Impossible Fonts (operator, 2026-12-15, Q159): the import, the catalog, installing and removing as Windows does it, the viewer and the Settings page. The Fonts folder is in phase 7, behind the File Explorer view it needs.

| Done | Section       | Deliverable                                                                         | Needs      | Items |
| :--: | ------------- | ----------------------------------------------------------------------------------- | ---------- | ----: |
| [x]  | `D08 T03 §1`  | `theme_t` Struct                                                                    | none       |     5 |
| [x]  | `D08 T01 §1`  | Render-Target Allocator, Views, and Cached Layers                                   | none       |    12 |
| [x]  | `D08 T01 §2`  | Clip, Transform, and State Stack                                                    | none       |    18 |
| [x]  | `D08 T01 §19` | Physical acceptance of drawing state                                                | bare-metal |     2 |
| [x]  | `D08 T03 §2`  | `theme_get()` Singleton                                                             | none       |     6 |
| [x]  | `D08 T03 §10` | Readable foregrounds on custom accents                                              | none       |     4 |
| [x]  | `D08 T03 §11` | Registry value width and switch validation tests                                    | none       |     4 |
| [x]  | `D08 T04 §1`  | Core Tween Engine                                                                   | none       |    10 |
| [x]  | `D08 T07 §1`  | Semantic Node Tree, Roles, States, Values, and Action Descriptors                   | none       |    74 |
| [ ]  | `D08 T07 §7`  | Review follow-up: Semantic Node Tree, Roles, States, Values, and Action Descriptors | none       |    28 |
| [ ]  | `D09 T02 §1`  | Extension-to-App Mapping                                                            | none       |     7 |
| [/]  | `D08 T01 §11` | Icon and Cursor Contract for Impossible Brand                                       | none       |     9 |
| [ ]  | `D08 T01 §16` | Verified Icon Render and Install Pipeline on the Contract                           | operator   |    10 |
| [ ]  | `D08 T01 §17` | Compiler-Evaluated Brand Contract Inputs                                            | none       |     4 |
| [ ]  | `D08 T01 §12` | Brand Import Kind -- Explicit Resource Mappings                                     | none       |     5 |
| [ ]  | `D08 T01 §13` | Switch-over to the Brand Pack                                                       | none       |     8 |
| [ ]  | `D08 T01 §15` | Asset Loader and Packer Integrity                                                   | none       |     9 |
| [ ]  | `D08 T01 §14` | Adopt Redesigned Defaults from the Brand Pack                                       | none       |    11 |
| [ ]  | `D08 T01 §20` | Animated cursors                                                                    | none       |     7 |
| [ ]  | `D08 T01 §21` | Fonts Import Kind                                                                   | none       |     6 |
| [ ]  | `D08 T01 §22` | Image Sized by Its Content, With Every Font                                         | none       |     6 |
| [ ]  | `D08 T02 §1`  | Font Catalog, Enumeration, Install/Remove, and Default Stacks                       | none       |    10 |
| [ ]  | `D08 T02 §8`  | Font Catalog From the Pack Manifest                                                 | none       |     4 |
| [ ]  | `D08 T02 §9`  | Any Number of Fonts, the Same Boot Cost                                             | none       |     4 |
| [ ]  | `D08 T02 §10` | Font Name Resolution and Substitutes                                                | none       |     5 |
| [ ]  | `D08 T02 §2`  | Fallback Chains, Emoji, and Color-Font Support                                      | none       |     7 |
| [ ]  | `D08 T02 §11` | Selenium UI and Tellurium Mono Replace Selawik and Cascadia Code                    | none       |     4 |
| [ ]  | `D08 T02 §12` | Text Before the Font System: Boot, Crash and Recovery                               | none       |     3 |
| [ ]  | `D08 T02 §13` | User Fonts Are Read Outside the Kernel                                              | none       |     5 |
| [ ]  | `D08 T02 §14` | Install a Font for Me or for All Users                                              | none       |     6 |
| [ ]  | `D08 T02 §15` | An Install Is Whole or Refused                                                      | none       |     4 |
| [ ]  | `D08 T02 §16` | Remove a Font and Tell Open Programs                                                | none       |     5 |
| [ ]  | `D08 T02 §17` | Hide, Find and Restore Fonts                                                        | none       |     4 |
| [ ]  | `D08 T15 §1`  | Shadow SSDT Infrastructure (Table 1 Dispatch)                                       | none       |     7 |
| [ ]  | `D08 T15 §28` | Fonts That Programs Add                                                             | none       |     5 |
| [ ]  | `D08 T02 §18` | A New Pack Leaves the User's Fonts Alone                                            | none       |     3 |
| [ ]  | `D10 T03 §10` | Installed Fonts Survive a Slot Switch                                               | none       |     5 |
| [ ]  | `D09 T08 §9`  | Bismuth, the Raster Font Choice                                                     | none       |     3 |
| [ ]  | `D11 T13 §10` | Font Viewer                                                                         | none       |     4 |
| [ ]  | `D11 T13 §6`  | Font Viewer Details                                                                 | none       |     4 |
| [ ]  | `D09 T11 §1`  | CPL Framework                                                                       | none       |     5 |
| [ ]  | `D09 T11 §2`  | Control Panel Host App                                                              | none       |    10 |
| [ ]  | `D09 T11 §6`  | Fonts Page in Settings                                                              | none       |     5 |

## 5. The SDK comes in

The Impossible SDK imported and wired. Its own engine and glyph work is tracked in the SDK's plan; this row completes when the import lands here.

| Done | Section       | Deliverable                               | Needs | Items |
| :--: | ------------- | ----------------------------------------- | ----- | ----: |
| [ ]  | `D11 T15 §24` | Copy Lists Take Everything a Source Needs | none  |     7 |
| [ ]  | `D11 T15 §1`  | Import Impossible SDK                     | none  |     6 |

## 6. The programs come in

Calculator, Minesweeper, Sudoku and Screensavers in full, source and tests (operator, 2026-12-22), kept in step by a check that moves the pins. Then what a PE program needs to run. Opening them on the desktop is `D11 T15 §26`, which waits for the window functions and the interface engines.

| Done | Section       | Deliverable                        | Needs | Items |
| :--: | ------------- | ---------------------------------- | ----- | ----: |
| [ ]  | `D11 T15 §25` | Imports Stay in Step by Themselves | none  |     7 |
| [ ]  | `D11 T09 §7`  | Import Calculator                  | none  |     4 |
| [ ]  | `D11 T15 §12` | Import Minesweeper                 | none  |     4 |
| [ ]  | `D11 T15 §19` | Import Sudoku                      | none  |     4 |
| [ ]  | `D10 T05 §7`  | Import Screensavers                | none  |     4 |
| [ ]  | `D10 T07 §6`  | Import Resolution                  | none  |     8 |
| [ ]  | `D10 T07 §7`  | PE Execution                       | none  |    11 |

## 7. The UI framework engines

The engines on the SDK. Sections moved to the SDK (Q123) show as such here.

| Done | Section       | Deliverable                                 | Needs | Items |
| :--: | ------------- | ------------------------------------------- | ----- | ----: |
| [ ]  | `D08 T18 §1`  | Element Tree and Property System            | none  |     2 |
| [ ]  | `D08 T18 §2`  | Layout Engine: Measure and Arrange          | none  |     2 |
| [ ]  | `D08 T18 §3`  | Layout Panels                               | none  |     2 |
| [ ]  | `D08 T18 §4`  | Scrolling and Virtualization Engine         | none  |     8 |
| [ ]  | `D08 T18 §5`  | Style, Template and Visual State Engine     | none  |     2 |
| [ ]  | `D08 T18 §6`  | Theme Resource Resolution                   | none  |     2 |
| [ ]  | `D08 T18 §7`  | Routed Input, Focus and Keyboard Navigation | none  |     2 |
| [ ]  | `D08 T18 §8`  | Pointer, Touch and Gesture Recognition      | none  |     8 |
| [ ]  | `D08 T18 §9`  | Command Engine                              | none  |     8 |
| [ ]  | `D08 T18 §10` | Data Binding and Observable Collections     | none  |     8 |
| [ ]  | `D08 T18 §11` | UI Markup Compiler                          | none  |     2 |
| [ ]  | `D08 T18 §12` | Composition Visual Tree                     | none  |     2 |
| [ ]  | `D08 T18 §13` | Backdrop Materials Engine                   | none  |     8 |
| [ ]  | `D08 T18 §14` | Popup, Flyout and Light-Dismiss Layer       | none  |     9 |
| [ ]  | `D08 T18 §15` | Navigation Framework                        | none  |     8 |
| [ ]  | `D08 T18 §16` | Settings Platform                           | none  |     9 |
| [ ]  | `D08 T18 §17` | Shell Namespace Engine                      | none  |     9 |
| [ ]  | `D08 T18 §18` | Property and Column System                  | none  |     8 |
| [ ]  | `D08 T18 §19` | Shell Extension Points                      | none  |     9 |
| [ ]  | `D08 T18 §20` | App Model and Activation                    | none  |     9 |
| [ ]  | `D08 T18 §21` | Resource and Localization Engine            | none  |     8 |
| [ ]  | `D08 T18 §22` | Shell Process Model and Crash Recovery      | none  |     8 |
| [ ]  | `D08 T18 §23` | Shell Data Stores                           | none  |     8 |
| [ ]  | `D08 T18 §24` | Automation Peers and Inventory Ids          | none  |     8 |

## 8. The desktop in the picture

The Start menu, taskbar, desktop icons and File Explorer of the [interactive mockup](https://impossibleos.co/design/), as specified in [the shell specification](../docs/design/shell.md) (operator, 2026-12-10).

| Done | Section       | Deliverable                                | Needs | Items |
| :--: | ------------- | ------------------------------------------ | ----- | ----: |
| [ ]  | `D08 T08 §2`  | Window Decorations                         | none  |    11 |
| [ ]  | `D08 T09 §3`  | Wallpaper Engine                           | none  |     9 |
| [ ]  | `D08 T08 §4`  | Desktop Icons                              | none  |     9 |
| [ ]  | `D06 T06 §2`  | Special Folder Icons (Always Present)      | none  |     8 |
| [ ]  | `D08 T10 §1`  | Taskbar Window List                        | none  |    12 |
| [ ]  | `D08 T10 §5`  | Pinned Apps                                | none  |    10 |
| [ ]  | `D08 T04 §2`  | Easing Functions                           | none  |     9 |
| [ ]  | `D08 T04 §3`  | Global Animation Manager                   | none  |    12 |
| [ ]  | `D08 T11 §1`  | Start Menu Data Loading                    | none  |     9 |
| [ ]  | `D08 T11 §2`  | Start Menu Interaction                     | none  |    10 |
| [ ]  | `D08 T11 §3`  | Start Menu Search                          | none  |     6 |
| [ ]  | `D08 T11 §8`  | Search Filters, Result Actions and Options | none  |     5 |
| [ ]  | `D08 T11 §4`  | System Tray Icons                          | none  |    10 |
| [x]  | `D08 T12 §1`  | Kernel Time API                            | none  |    22 |
| [ ]  | `D08 T12 §2`  | Time Formatting                            | none  |     6 |
| [ ]  | `D08 T12 §5`  | Timezone Database                          | none  |     8 |
| [ ]  | `D08 T12 §3`  | Taskbar Clock                              | none  |     9 |
| [ ]  | `D09 T09 §1`  | Core Layout                                | none  |    12 |
| [ ]  | `D09 T09 §2`  | Sidebar                                    | none  |     6 |
| [ ]  | `D09 T09 §3`  | View Modes                                 | none  |     9 |
| [ ]  | `D09 T09 §9`  | Fonts Folder                               | none  |     6 |
| [ ]  | `D08 T08 §10` | Smoother Than Windows and Linux, Measured  | none  |     6 |

## 9. Memory faster than Windows and Linux

Memory is used only when touched, a full PC makes room, compresses and then uses the page file, keeping the window in use quick, and only when both are full is an allocation refused, instead of killing a program, and copying a process is nearly free (operator, 2026-12-11). It waits for phase 3, whose idle processors do the clearing, and is measured against Linux on the same machine: the benchmark comes first, so each later section records what it gained (operator, 2026-12-15, who also added the per-processor caches, 2 MiB pages and compaction).

| Done | Section       | Deliverable                                                                                   | Needs | Items |
| :--: | ------------- | --------------------------------------------------------------------------------------------- | ----- | ----: |
| [ ]  | `D03 T03 §19` | Memory Benchmark Against Linux on the Same Machine                                            | none  |     4 |
| [x]  | `D03 T01 §1`  | `mprotect` / `NtProtectVirtualMemory`                                                         | none  |    56 |
| [ ]  | `D03 T01 §17` | Private-Memory Protection Under Concurrent Dispatch                                           | none  |    10 |
| [ ]  | `D03 T01 §3`  | Demand Paging -- MEM_RESERVE / MEM_COMMIT                                                     | none  |    15 |
| [ ]  | `D03 T01 §15` | Commit Charge Tracking + Enforcement                                                          | none  |     6 |
| [ ]  | `D03 T01 §14` | NtLockVirtualMemory / mlock -- Pin Pages in RAM                                               | none  |     6 |
| [ ]  | `D03 T03 §2`  | Memory Pressure Notifications                                                                 | none  |    74 |
| [ ]  | `D03 T04 §1`  | Pagefile Manager + Swap Metadata Foundation                                                   | none  |    12 |
| [ ]  | `D03 T04 §2`  | Working-Set Tracking + Lock-Aware Residency Rules                                             | none  |     8 |
| [ ]  | `D03 T04 §3`  | Background Reclaim + Modified-Page Writer                                                     | none  |     8 |
| [ ]  | `D03 T04 §4`  | Lazy File-Backed Pager + Soft/Hard Fault Resolution                                           | none  |     8 |
| [ ]  | `D03 T04 §5`  | Replacement Policy + Refault Tracking                                                         | none  |    10 |
| [x]  | `D03 T03 §1`  | Growable Kernel Heap + SMP Spinlock                                                           | none  |    35 |
| [ ]  | `D03 T03 §16` | Growable Heap Follow-up: SMP Publisher Race, PMM Bound, Boot-Cap Regression                   | none  |    59 |
| [ ]  | `D03 T03 §17` | Review follow-up: Growable Heap Follow-up: SMP Publisher Race, PMM Bound, Boot-Cap Regression | none  |     3 |
| [ ]  | `D03 T03 §4`  | SLAB Allocator + Lock-Free Per-CPU Fast Path                                                  | none  |    10 |
| [ ]  | `D03 T03 §18` | Per-Processor Free-Page Caches                                                                | none  |     5 |
| [ ]  | `D03 T03 §3`  | vmalloc -- Virtual Contiguous Allocator                                                       | none  |     8 |
| [ ]  | `D03 T05 §2`  | Huge Pages (2 MiB)                                                                            | none  |     7 |
| [ ]  | `D03 T05 §12` | Physical Memory Compaction                                                                    | none  |     5 |
| [ ]  | `D03 T05 §8`  | Compressed Memory (zRAM-style)                                                                | none  |    11 |
| [ ]  | `D03 T05 §1`  | COW `fork()`                                                                                  | none  |    13 |

<!-- track: end sha256=4e6e846e071a01efb59a9ba19e61988c718231e98d8b283645ee2196b2014463 -->
